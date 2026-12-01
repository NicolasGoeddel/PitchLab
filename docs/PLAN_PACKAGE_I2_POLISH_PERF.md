# Implementation Plan — Package I.2 Polish: 60 Hz Frame Cap, Formant Envelope Fix & Unified UI Padding

- **Target branch:** `feat/package-i2-dpf-lab-ui` (continue directly on current HEAD `8f3b833`; do **not** create a new branch unless asked, do **not** push).
- **Scope:** Strictly UI-layer files under `hosts/dpf/` (`PitchLabDpfUI.{hpp,cpp}`, `DpfVizStage.{hpp,cpp}`, `DpfTelemetryBridge.hpp`, and `DpfUiStyle.{hpp,cpp}` if needed).
- **Hard constraints (`AGENTS.md`):**
  - **Zero changes** to `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, audio-thread logic, parameter descriptors, or golden files.
  - **Measure before editing (Step 0):** Record baseline FPS, UI CPU %, and before-screenshots in `tmp/i2_polish_before/` before modifying any source file.
  - **Do not commit** anything from `tmp/` or `build*/`.
  - Keep `make dpf`, `make test-dpf` (including ASan/UBSan), and `ctest -L core` green.

---

## Step 0 — Baseline Measurements & Before-Screenshots (MANDATORY BEFORE ANY CODE EDIT)

1. Build current `HEAD` with `make dpf`.
2. Measure baseline performance of `build-dpf/bin/PitchLab` (Standalone) over a 5-second window on:
   - **Case A:** Pitch & Piano tab (idle / no audio)
   - **Case B:** Spektrum & Formant tab with `Formant = Bewahren` (`Src-k64` + `NN-k64` toggled on)
   Record for both cases:
   - Process CPU % (e.g. `pidstat -p <pid> 1 5` or `/proc/<pid>/stat` delta over 5 s)
   - Measured render FPS (e.g. temporary env-gated counter `PL_DPF_PERF_LOG=1` or timestamp log to `tmp/i2_polish_before/perf_before.txt`, removed or kept strictly behind an opt-in env flag)
   - OpenGL renderer string (`glGetString(GL_RENDERER)`) so native GPU vs llvmpipe is documented clearly.
3. Capture baseline screenshots into `tmp/i2_polish_before/` at default window size (`1200x760` or current default) for:
   - `01_pitch_engine.png`
   - `02_spectrum_formant.png`
   - `03_waterfall.png`
   - `04_xray.png`
   - `05_deck_formant.png`
   - `06_deck_voices.png`
   - `07_deck_midi.png`
   - `08_deck_detection.png`

---

## Workstream 1 — 60 Hz Frame-Rate Cap & Elimination of Idle Busy-Spin

### Root Cause
- `PitchLabDpfUI::uiIdle()` (`hosts/dpf/PitchLabDpfUI.cpp:1883-1886`) calls `repaint()` unconditionally on every idle cycle.
- In DPF/Pugl on Linux/X11 (`PUGL_SWAP_INTERVAL = PUGL_DONT_CARE`), `repaint()` posts an immediate X11 `Expose` event, so `puglUpdate(world, timeout)` inside `Application::exec()` never sleeps — spinning at 100 % of a CPU core (hundreds/thousands of FPS).
- Meanwhile, `Application::exec(uint idleTimeInMs = 30)` defaults to a 30 ms timeout in Standalone, so simply throttling `uiIdle()` without a 16 ms Pugl timer would drop Standalone to ~33 Hz instead of the requested **60 Hz**.

### Exact Implementation (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)
1. Define a constant:
   ```cpp
   static constexpr double kTargetFps        = 60.0;
   static constexpr double kFrameIntervalSec = 1.0 / kTargetFps; // ~16.67 ms
   ```
2. Add a small nested `DGL_NAMESPACE::IdleCallback` member `FrameTimer` (registered in `PitchLabDpfUI` constructor via `addIdleCallback(&frameTimer_, 16)` and unregistered in destructor via `removeIdleCallback(&frameTimer_)`):
   - `FrameTimer::idleCallback()` calls `owner->requestThrottledRepaint()`.
   - This wakes `puglUpdate()` cleanly at ~60 Hz in Standalone while allowing the OS kernel to sleep between frames (zero busy-wait).
3. Replace unconditional `repaint()` in `PitchLabDpfUI::uiIdle()` with `requestThrottledRepaint()`:
   ```cpp
   void PitchLabDpfUI::requestThrottledRepaint()
   {
       const double now = nowSeconds();
       if (repaintScheduled_)
           return;
       if (now - lastRepaintTime_ >= kFrameIntervalSec)
       {
           lastRepaintTime_ = now;
           repaintScheduled_ = true;
           repaint();
       }
   }
   ```
   - In `onDisplay()`, clear `repaintScheduled_ = false;` and update `lastDisplayTime_ = nowSeconds();`.
   - Wait: guard against a host dropping an Expose event (e.g. minimized/hidden window): if `repaintScheduled_` has been `true` for `> 0.25 s`, reset `repaintScheduled_ = false` so the UI always recovers cleanly when un-minimized.
4. Keep mouse/keyboard interaction instant while staying capped at 60 Hz:
   - In `onMouse`, `onMotion`, `onScroll`, `onKeyboard`, `onCharacterInput`, and `parameterChanged`: call `requestThrottledRepaint()` (so if `>= 16.67 ms` elapsed since the last frame, repaint triggers immediately; otherwise the next 16 ms tick draws it, never exceeding 60 Hz).
5. **Do NOT** change `PitchLabDpfPlugin::serviceLoop()` or `run()`.

---

## Workstream 2 — Formant Envelope Math, Silence Decay & Visualization Performance

### Root Causes Found
Comparing `hosts/dpf/DpfVizStage.cpp` against the proven JUCE reference in `src/gui/SpectrumAnalyzer.cpp` (`lines 128–362`):
1. **Wrong Levinson step-up sign (`DpfVizStage.cpp:116`):** Used `+ k[i]` and `1 + sum a[m] e^{-jwm}` instead of `pl_lpc.c` / `SpectrumAnalyzer.cpp:135-156` convention `A(z) = 1 - sum a_j z^-j` (`next[j] = cur[j] - k[i-1] * cur[i-j]`, `work[j] = -cur[j]`).
2. **Missing De-Emphasis correction (`SpectrumAnalyzer.cpp:159-177`):** `kSrc` and `kNn` come from the pre-emphasized signal (`pre = pl_lpc_preemphasis_alpha(sr)`). Without subtracting `20 * log10(|1 - pre * e^{-jw}|)`, both curves tilt upwards at 2–16 kHz instead of tracking the vocal spectral rolloff.
3. **Wrong vertical calibration (`DpfVizStage.cpp:858-859`):** Independently normalizing each curve to `db - maxDb - 6.0f` pins both curves near `-6 dB` (25–30 dB above the real spectrum), destroys the `Src` vs `NN` level difference, and keeps them frozen at `-6 dB` during silence.
4. **Wrong `kNn` order (`pl_voice_pool.c:1792-1794`):** `nnK` has `12` coefficients (`PL_VP_NN_K_COUNT = 12`), whereas `srcK` has `64` (`nk`).
5. **Massive per-frame CPU waste:** `lpcDbAt()` runs the $O(n^2)$ 64-order step-up **322 times per frame** + `20,608` `cos/sin` calls instead of 2 FFTs! Plus `computeSpectra()` and `uploadWaterfallColumn()` re-run full 2048-pt FFTs even when no new audio arrived, and `drawSpectrumCurve()` / `uploadWaterfallColumn()` / `drawXray()` recompute `std::pow()` on every frame.

### Exact Implementation (`hosts/dpf/DpfTelemetryBridge.hpp`, `hosts/dpf/DpfVizStage.{hpp,cpp}`)

1. **Expose ring cursor (`hosts/dpf/DpfTelemetryBridge.hpp`):**
   - Add:
     ```cpp
     uint32_t writePosition() const noexcept
     {
         return writePos.load(std::memory_order_acquire);
     }
     ```
   - Zero change to `pushAnalysis()` / audio thread.

2. **Port `SpectrumAnalyzer.cpp`'s exact envelope math using `pl_rfft_forward` (`DpfVizStage.{hpp,cpp}`):**
   - Remove `lpcDbAt()` completely.
   - Include `"pl_lpc.h"` (verify `pl_lpc_preemphasis_alpha(double sr)` is declared there; it is pure C11).
   - Add a helper `computeLpcEnvelopeDb(const float* k, int order, double sr, float* outBinsDb)` producing `kBins = kFftSize / 2 + 1` bins:
     1. Run step-up **once** matching `SpectrumAnalyzer.cpp:137-150`:
        ```cpp
        float cur[65] = {}, nxt[65] = {};
        cur[0] = 1.0f;
        for (int i = 1; i <= order; ++i)
        {
            for (int j = 0; j <= order; ++j) nxt[j] = cur[j];
            nxt[i] = k[i - 1];
            for (int j = 1; j < i; ++j)
                nxt[j] = cur[j] - k[i - 1] * cur[i - j];
            std::memcpy(cur, nxt, sizeof(float) * static_cast<size_t>(order + 1));
        }
        ```
     2. Fill zero-padded `work[kFftSize]`: `work[0] = 1.0f; work[i] = -cur[i]` for `1..order`, rest `0.0f`.
     3. Run **one** `pl_rfft_forward(rfft_, work, spec)` (takes `< 5 µs`!).
     4. Apply cached De-Emphasis dB table `deemphDb_[b] = 20 * log10(|1 - pre * e^{-j 2π b / kFftSize}|)` (recomputed only when `sr` changes!):
        ```cpp
        const float mag = std::max(std::abs(spec[b]), 1.0e-12f);
        const float db  = -20.0f * std::log10(mag) - deemphDb_[b];
        outBinsDb[b]    = clampf(db, -120.0f, 60.0f);
        ```
   - Call with `order = std::min(nk, 64)` for `srcK` and `order = std::min(nk, 12)` for `nnK` (matching `SpectrumAnalyzer.cpp:283-285`).

3. **Shared dB calibration + framerate-independent smoothing + silence decay:**
   - Align spectrum FFT normalization in `computeSpectra()` to `kFftSize * 0.25f` (Hann coherent gain, matching `SpectrumAnalyzer.cpp:245`), and fix `drawSpectrumCurve()` bin mapping from `bins * 2` to `kFftSize`.
   - Calibrate both formant envelopes with **one shared offset** against `specInDb_` (matching `SpectrumAnalyzer.cpp:288-314`):
     ```cpp
     double sum = 0.0;
     int cnt = 0;
     for (int b = 1; b < kBins; ++b)
     {
         const float f = static_cast<float>(b) * static_cast<float>(sr)
                       / static_cast<float>(kFftSize);
         if (f < 100.0f || f > 5000.0f) continue;
         sum += static_cast<double>(specInDb_[b])
              - static_cast<double>(envSrcRawDb_[b]);
         ++cnt;
     }
     const float off = (cnt > 0) ? static_cast<float>(sum / cnt) : 0.0f;
     for (int b = 0; b < kBins; ++b)
     {
         envSrcRawDb_[b] += off;
         if (nnValid) envNnRawDb_[b] += off;
     }
     ```
   - Maintain smoothed display arrays `specInSm_`, `specOutSm_`, `envSrcSm_`, `envNnSm_` (initialized to `kDbMin = -90.0f`).
   - Use framerate-independent 1-pole smoothing `alpha = 1.0f - std::exp(-dt / 0.10f)` (`~100 ms` time constant, comparable to JUCE's `0.30` @ 15 Hz):
     - **Case 1 (new audio arrived, `writePos != lastSpecWritePos_`):** Compute `specInDb_`, `specOutDb_` and (when `tab_ == TabSpectrum && fmode != 0 && (showSrcK_ || showNnK_)`) compute `envSrcRawDb_` / `envNnRawDb_`, calibrate with `off`, and smooth `spec*Sm_` & `env*Sm_` toward raw values. Note: when live audio is silent (all-zero samples), `specInDb_` drops to `-90 dB`, so `off` drops automatically and both formant curves glide smoothly down to `-90 dB` with the spectrum!
     - **Case 2 (audio stopped / host paused, `writePos == lastSpecWritePos_` for `> 0.10 s`):** Skip FFTs completely! Smoothly decay `specInSm_`, `specOutSm_`, `envSrcSm_`, `envNnSm_` toward `kDbMin` (`-90 dB`) until all bins are within `0.1 dB` of `kDbMin` (then set `curvesAtFloor_ = true` and do zero work until new audio arrives!).
   - Render `envSrcSm_` and `envNnSm_` using the same cached `drawSpectrumCurve()` helper as `specInSm_` / `specOutSm_` (zero `lpcDbAt`, zero per-frame `std::pow`!).

4. **Precomputed LUTs & redundant work elimination in `DpfVizStage`:**
   - Precompute log-frequency LUTs (rebuilt only when `sr` changes):
     - `specCurveBin0_[281]`, `specCurveBin1_[281]`, `specCurveFrac_[281]` for `drawSpectrumCurve()`
     - `wfBin_[kWfH]` for `uploadWaterfallColumn()`
     - `xrayBandBin0_[40]`, `xrayBandBin1_[40]` for the 40-band X-Ray spectrum
   - In `drawWaterfall()`: only compute & upload a new waterfall column when **both** new audio has arrived (`writePos != lastWfWritePos_`) **and** at least `1.0f / 30.0f` (~33 ms) has elapsed since the previous column (keeps scroll speed natural at 60 Hz and halves waterfall FFT + `glTexSubImage2D` work). When audio stops (`writePos` unchanged), stop uploading redundant columns.
   - In `drawXray()`: reuse `computeSpectra()` only when `writePos` changed (same dirty check!).

---

## Workstream 3 — Unified Padding, Spacing & Alignment Polish

Define one coherent spacing scale at the top of `hosts/dpf/PitchLabDpfUI.cpp` (and mirror the stage constants in `hosts/dpf/DpfVizStage.cpp`):
```cpp
static constexpr float kOuterPad    = 10.0f; // window outer margin
static constexpr float kSectionGap  = 8.0f;  // vertical gap between the 5 main bands
static constexpr float kBandPadX    = 12.0f; // horizontal inner padding of header/quickbar/stage/deck
static constexpr float kBandPadY    = 8.0f;  // vertical inner padding of headers/bars
static constexpr float kCardPadX    = 14.0f; // horizontal inner padding inside deck cards
static constexpr float kCardPadY    = 10.0f; // vertical inner padding inside deck cards
```

### Exact Fixes per UI Region

#### 3.1 Top Header (`PitchLabDpfUI.cpp:571-660`, `1801`)
- Change `headerH` from `44.0f` to **`48.0f`**.
- Left & right inner inset: **`12.0f`** (`pos.x + 12.0f`, `rightX = pos.x + size.x - 12.0f`).
- Brand block: `PL` square (`28x28`) vertically centered at `pos.y + 10.0f`, `PitchLab` at `pos.y + 8.0f`, subtitle at `pos.y + 27.0f`.
- **Latency pill (currently colliding with top & bottom borders):**
  - Height **`32.0f`**, centered vertically at `p.y = pos.y + 8.0f`.
  - Width `max(latTxtW, latSubW) + 20.0f` (`10.0f` left/right padding inside the pill!).
  - `latTxt` (`10.5f`) at `p.y + 4.0f`, `latSub` (`9.0f`) at `p.y + 18.0f` (`4 px` top & bottom breathing room).
- **SR pill:**
  - Height **`24.0f`**, centered vertically at `p.y = pos.y + 12.0f`, width `textWidth + 20.0f`, text vertically centered (`p.y + 6.0f`).
- **SWAP flash badge:** Height `22.0f`, vertically centered at `pos.y + 13.0f`.
- **OUT meter & Build string:** Vertically centered inside `headerH = 48.0f` (OUT label at `pos.y + 9.0f`, meter bars at `pos.y + 23..29` and `pos.y + 31..37`; build version string centered vertically at `pos.y + 19.0f`).

#### 3.2 Signal Chain (`PitchLabDpfUI.cpp:665-859`, `1802`)
- Change `chainH` from `72.0f` to **`78.0f`**.
- Outer chain container padding: **`6.0f` on all 4 sides** (currently `1 px`, so cards hugged the outer border!):
  - `innerX = pos.x + 6.0f`, `innerW = size.x - 12.0f`, `gap = 6.0f`
  - `cardW = (innerW - 5.0f * gap) / 6.0f`, `cardH = size.y - 12.0f` (`66.0f`), `pmin.y = pos.y + 6.0f`.
- Inside each card:
  - Uniform **`10.0f`** left & right inner padding!
  - Clip rect inset by `10.0f` on the right (`ImVec2(pmin.x + 2.0f, pmin.y + 2.0f)` to `ImVec2(pmax.x - 10.0f, pmax.y - 4.0f)`) so text never hits the right card border!
  - For cards `1` and `4` (with the `AN`/`AUS` toggle badge), clip title row to `togMin.x - 6.0f` so title and toggle never collide.
  - Toggle badge inset **`10.0f`** from right and **`8.0f`** from top (`togMin = ImVec2(pmax.x - 10.0f - togSize.x, pmin.y + 8.0f)`).
  - Even vertical spacing inside `cardH = 66.0f`:
    - LED at `(pmin.x + 13.0f, pmin.y + 14.0f)`, title at `(pmin.x + 21.0f, pmin.y + 8.0f)`
    - Main value at `(pmin.x + 10.0f, pmin.y + 27.0f)`
    - Sub-line at `(pmin.x + 10.0f, pmin.y + 46.0f)` (leaves ~10 px clean bottom margin!).
- **Card 6 `VOICE_MIX` formatting (`PitchLabDpfUI.cpp:779-780`):** Format `PL_PARAM_VOICE_MIX` concisely (`0 -> "1/N"`, `1 -> "1/sqrt(N)"` or `"1/√N"`, `2 -> "Auto AGC"`) instead of raw `"SUM_1_OVER_SQRT_N"`, preventing horizontal crowding in Card 6.

#### 3.3 Visualization Stage (`DpfVizStage.cpp:363-456`, `461-500`, `735-967`, `972-1042`, `1047-1065`, `1263-1303`)
- **Stage header bar:**
  - Increase header band height from `30.0f` to **`40.0f`**.
  - Left tabs start at `pos.x + 12.0f`, `y = pos.y + 7.0f`, height `26.0f` (`7 px` top & `7 px` bottom padding!).
  - Right controls (`FFT Bins` segmented, legend pills `In`/`Out`/`Src-k64`/`NN-k64`, Waterfall source, hints) end at `right = pos.x + size.x - 12.0f`, vertically centered in the `40 px` header (`y = pos.y + 7.0f` for 26 px widgets, `pos.y + 9.0f` for 22 px pills, `pos.y + 14.0f` for text labels).
  - Draw subtle horizontal divider line across the stage at `pos.y + 40.0f` (`pos.x + 1.0f` to `pos.x + size.x - 1.0f`, `ac(t.border, 0.7f)`).
- **Stage content area (`DpfVizStage::draw()`):**
  - Change from `(pos.x + 2, pos.y + 30)` / `(size.x - 4, size.y - 34)` to uniform **`10.0f`** padding on left, right, top (below divider), and bottom:
    ```cpp
    const ImVec2 content(pos.x + 10.0f, pos.y + 48.0f);
    const ImVec2 csize(size.x - 20.0f, size.y - 58.0f);
    ```
- **Spectrum & Formant plot (`drawSpectrum`):**
  - Inner plot panel covers `content .. content + csize` directly (remove the `+2` hack).
  - Plot rectangle `r` inside `content`:
    - Left gutter: **`42.0f`** (`r.x = content.x + 42.0f`)
    - Top margin: **`14.0f`** (`r.y = content.y + 14.0f`) — gives `0 dB` label clean space at top!
    - Right margin: **`18.0f`** (`r.w = csize.x - 42.0f - 18.0f`) — keeps `16k` label clear of the right border!
    - Bottom reserve: **`40.0f`** (`r.h = csize.y - 14.0f - 40.0f`) — cleanly separates X-axis labels and HUD line!
  - **dB labels (`0`, `-18`, `-36`, `-54`, `-72`, `-90`):** Right-align using `textRight(dl, ImVec2(r.x - 8.0f, y - 5.0f), ...)` so every label sits cleanly inside the `42 px` gutter with `>= 8 px` clearance from both the left panel border and the plot area!
  - **X-axis labels (`50` .. `16k`):** Draw at `y = r.y + r.h + 6.0f`, clamping `x` so `16k` never overflows `content.x + csize.x - 6.0f`.
  - **Bottom HUD (`WSOLA · Zeitbereich · Analyzer 2048`):** Draw at `(r.x, content.y + csize.y - 17.0f)` — cleanly separated below the X-axis labels and `7 px` above the inner panel's bottom border!
- **Waterfall (`drawWaterfall`):**
  - Same clean inner panel (`content .. content + csize`) and left gutter **`46.0f`** (`r.x = content.x + 46.0f`, `r.y = content.y + 12.0f`, `r.w = csize.x - 58.0f`, `r.h = csize.y - 28.0f`), frequency labels right-aligned at `r.x - 8.0f`, colormap legend inset `12.0f` from right and `8.0f` from bottom.
- **Pitch & Piano (`drawPitch`) & Engine X-Ray (`drawXray`):**
  - Start directly at `content .. content + csize` (removing redundant `+4` / `+2` offsets that caused mismatch with Spectrum).
  - In `drawXray`: use uniform **`12.0f`** inner padding inside each of the 3 X-Ray columns (currently `8.0f` horizontally and `6.0f` vertically).

#### 3.4 Quick Control Bar (`PitchLabDpfUI.cpp:864-1014`, `1803`)
- Change `quickH` from `72.0f` to **`78.0f`**.
- **Fix asymmetric separator collision (`sep()`):**
  - Use uniform outer horizontal padding `kPadX = 12.0f` and symmetric separator gutter `kSepPad = 12.0f` on **both sides** of each vertical divider (`5 * 24.0f = 120.0f` total separator space):
    ```cpp
    const float kPadX = 12.0f;
    const float kSepPad = 12.0f;
    const float avail = size.x - 2.0f * kPadX - 5.0f * (2.0f * kSepPad);
    float x = pos.x + kPadX;
    auto sep = [&]() {
        const float sx = x + kSepPad;
        dl->AddLine(ImVec2(sx, pos.y + 10.0f), ImVec2(sx, pos.y + size.y - 10.0f),
                    t.border, 1.0f);
        x += 2.0f * kSepPad;
    };
    ```
  - Make column weights sum to **`1.00f`** (`0.20 + 0.15 + 0.16 + 0.18 + 0.16 + 0.15 = 1.00`) so all 6 columns span the bar symmetrically with `12 px` padding on BOTH left and right of every control and divider!
  - Remove the inconsistent `x + 3.0f / w - 6.0f` special-casing on `qbSource` and `qbFormant` — every column's label, segmented bar, combo box, and right-aligned model tag (`Nicolas`) align cleanly to `[x, x + w]`.
- **Vertical rhythm inside `quickH = 78.0f`:**
  - Label row at `y = pos.y + 10.0f` (`10 px` top padding instead of `3 px`!).
  - Control row at `ctrlY = pos.y + 34.0f`, `ctrlH = 28.0f` (`16 px` bottom margin!).
  - Knobs (`OFFSET` and `DRY/WET`): cap radius at `clampf(w * 0.16f, 15.0f, 18.0f)`, centered at `cy = ctrlY + ctrlH * 0.5f` (`pos.y + 48.0f`), leaving `>= 12 px` clear below the knob and `>= 10 px` clear below the label.

#### 3.5 Bottom Deck & Cards (`PitchLabDpfUI.cpp:517-566`, `1019-1383`)
- **Deck header & outer padding (`drawDeck`):**
  - Deck tab strip & utility buttons (`? Hilfe`, `Parameter-Matrix`) at `ty = pos.y + 8.0f` (`8 px` top padding instead of `3 px`!), left start `pos.x + 12.0f`, right end `pos.x + size.x - 12.0f`, height `26.0f`.
  - Subtle divider line at `pos.y + 41.0f` (`pos.x + 1.0f` to `pos.x + size.x - 1.0f`, `ac(t.border, 0.7f)`).
  - Deck card area: uniform **`12.0f`** left/right padding, **`10.0f`** top gap below divider, **`12.0f`** bottom margin:
    ```cpp
    const ImVec2 content(pos.x + 12.0f, pos.y + 50.0f);
    const ImVec2 csize(size.x - 24.0f, size.y - 62.0f);
    ```
  - Use `gap = 10.0f` between the left and right cards.
- **Unified Card Container (`beginCard`, applies to ALL 5 Deck tabs automatically!):**
  - `WindowPadding = ImVec2(14.0f, 10.0f)`.
  - Header row:
    - LED at `(wp.x + 14.0f + 3.5f, wp.y + 18.0f)`
    - Title at `(wp.x + 26.0f, wp.y + 10.0f)` (clipped to `wp.x + wsz.x - (hasBadge ? badgeW + 22.0f : 14.0f)`)
    - Right badge at `(wp.x + wsz.x - badgeW - 14.0f, wp.y + 9.0f)` (uniform `14 px` right inset!)
  - Subtle header separator inside the card at `wp.y + 34.0f` from `wp.x + 14.0f` to `wp.x + wsz.x - 14.0f` (`ac(t.border, 0.55f)`).
  - Body start cursor: `ImGui::SetCursorPos(ImVec2(14.0f, 42.0f))` — body text and controls align flush with the LED's left edge (`14 px`) and have `8 px` breathing space below the header divider.
  - **Eliminate magic widths (`w1 - 40`, `w1 - 34`, `w2 - 30`):** Add a helper `float cardContentWidth() const { return std::max(120.0f, ImGui::GetContentRegionAvail().x); }` and use it in every single Deck tab (`DeckEngine`, `DeckFormant`, `DeckVoices`, `DeckMidi`, `DeckDetection`) for controls AND `PushTextWrapPos(ImGui::GetCursorPosX() + cw)`. This guarantees identical `14 px` left and right inner margins across all 5 tabs and automatically respects scrollbars when the window is shrunk!
- **Stage vs Deck height budget (`buildUi`, lines 1819-1827):**
  - Adjust `deckPreferred` slightly if needed (`300 -> 310`) so the extra `~18 px` deck header/padding never introduces unnecessary scrollbars on the default window height (`760 px`) for any of the 5 tabs (verify all 5 tabs fit without scrollbars at default window size!).

---

## Step 4 — Verification Gate (After-Measurements, Visual Audit & Tests)

1. **Build & automated tests:**
   - `make dpf` (CLAP, LV2, VST3, Standalone)
   - `make test-dpf` (DPF1..DPF4 PASS, plus ASan/UBSan clean)
   - `ctest --test-dir build-test -L core --output-on-failure` (no regressions)
2. **After-measurements (same method as Step 0, saved to `tmp/i2_polish_after/perf_after.txt`):**
   - **Case A (Pitch tab idle):** FPS strictly `<= 62 Hz` (target ~60 Hz), CPU % dramatically reduced vs baseline (report exact before -> after numbers).
   - **Case B (Spectrum & Formant tab with `Src-k64` + `NN-k64`):** FPS `<= 62 Hz`, CPU % dramatically reduced vs baseline (report exact before -> after numbers).
3. **Functional formant-envelope verification (headless or audio-fed test):**
   - Feed a voiced vocal sample (e.g. `Nicolas Bah Staccato Legato.wav` or synthetic vowel) followed by 1 s of silence through the Standalone or a small test harness, and verify:
     1. During voice: `Src-k64` and `NN-k64` sit **directly around the input spectrum** (within a few dB across `100..5000 Hz`) and follow the vocal spectral rolloff (no upward high-frequency tilt!).
     2. During silence: both `Src-k64` and `NN-k64` smoothly decay down to the `-90 dB` floor instead of staying frozen at the top.
4. **After-screenshots (`tmp/i2_polish_after/`):**
   - Re-capture all 8 views (`01`..`08`, including Spectrum with live voice + Spectrum on silence) via Xvfb + ImageMagick and visually inspect every region against the checklist:
     - Top Header Latency pill has clear top/bottom margin.
     - Signal Chain cards have uniform 6 px outer + 10 px inner margins; Card 6 text does not clip.
     - Viz Stage tabs, `0..-90` dB labels, `50..16k` labels, and bottom HUD have clean margins with zero border collisions.
     - Quick Control Bar labels, segmented buttons, combos, knobs, and `Nicolas` tag have uniform 12 px clearance on BOTH sides of every vertical separator and clear top/bottom margins.
     - Deck tabs, cards, header badges, and parameter rows have uniform 12/14 px margins across all 5 tabs without clipping or unintended scrollbars at default window size.
5. **Commit cleanly** on `feat/package-i2-dpf-lab-ui` (`git status` clean, no `tmp/` files staged, no `git push`).
