# WP-109 — Piano-Roll Vertical Zoom (Discrete Octave Steps & Auto-Fit)

## Context & Goal

Add vertical zoom control and an automatic **Fit-to-View** mode to the DPF
`Pitch & Piano` visualization tab
([`hosts/dpf/DpfVizStage.hpp`](../hosts/dpf/DpfVizStage.hpp),
[`hosts/dpf/DpfVizStage.cpp`](../hosts/dpf/DpfVizStage.cpp)), persisted as a
host-readable UI-only DPF state key (`uiPitchZoom`).

Currently `drawPitch()` derives the visible semitone count solely from the
stage height at a fixed `kWhiteKeyPx = 16.0f` (~1.6 octaves at the default
1140×800 window, ~4 octaves with a collapsed deck) over the full `C1..C8`
(`24..108`, 84 semitones / 7 octaves) range. High vocals, choir voicings, and
whistle tracking up to C8 cannot be viewed together without scrolling, and the
keyboard/timeline alignment drifts slightly because white keys are spaced
uniformly while the timeline is linear in semitones.

**What this package delivers (zero DSP changes, 0 ms latency impact, 0 % audio CPU, 0 new host parameters):**

1. **Compact Zoom Stepper + Fit Toggle in the `Pitch & Piano` stage header:**
   - Placed on the right side of the header, directly to the left of the four
     existing layer pills (`In 1`, `In 2`, `MIDI`, `Voices`):
     `[ − ] [ readout ] [ + ]  [ Fit ]`.
   - Fits cleanly even at the minimum window width (`760 px`, `narrow == true`)
     without overlapping the tab buttons.
   - Five discrete fixed octave steps plus Auto-Fit (`PitchZoomMode`, values `0..5`):
     - `0`: `Fit` (Auto-Fit — **default** for new instances)
     - `1`: `1 Oct` (12 semitones)
     - `2`: `2 Oct` (24 semitones)
     - `3`: `3 Oct` (36 semitones)
     - `4`: `4 Oct` (48 semitones)
     - `5`: `Full` (84 semitones = 7 octaves, `C1..C8`)
   - **`Ctrl + MouseWheel`** over the Piano-Roll steps through the discrete
     octave levels anchored on the hovered pitch under the cursor.
   - **`−` / `+` buttons** step through the discrete levels anchored on the
     vertical center of the view. When triggered while `Fit` is active, they
     disengage `Fit` and jump to the next narrower (`+`) or wider (`−`)
     discrete step relative to the current live span.
2. **Live Auto-Fit Mode (`Fit`) with Min/Max Safeguards & Asymmetric Damping:**
   - Scans the visible 6-second history window (`n = min(histCount_, 360)`)
     across all **currently enabled** layers (`showPitchIn1_`, `showPitchIn2_`,
     `showPitchMidi_`, `showPitchVoices_`). Disabled layers are ignored, and
     the `Pitch Min/Max` detector-bound overlay lines are deliberately excluded.
   - Safeguards against extreme zoom states:
     - **Vertical padding:** `±2.5` semitones above the highest and below the
       lowest visible note.
     - **Minimum visible span (no over-zoom on a single note):**
       `minSpan = clamp(max(12.0, trr.h / 16.0), 12.0, maxSpan)` — at least 1
       octave (`12` semitones) and at most `16 px/semitone` (~27 px per white
       key) on tall windows.
     - **Maximum visible span (readability floor in `Fit` only):**
       `maxSpan = clamp(floor(trr.h / 1.0), 12.0, 84.0)` — guarantees **at least
       `1.0 px` per semitone** in `Fit` mode (e.g., on a compact 760×640 window
       with `trr.h ≈ 48 px`, `Fit` caps at 48 semitones = 4 octaves and centers
       on the active notes; on a default 1140×800 window with `trr.h ≈ 168 px`,
       all 7 octaves fit cleanly). Fixed manual steps (`1..4 Oct`, `Full`) are
       **not** capped by this pixel floor and always display their full
       selected octave span.
     - **Asymmetric per-edge damping (no pumping):**
       - Expanding outward to catch new notes: fast (`tau = 0.12 s`).
       - Contracting inward after old extremes scroll off: slow (`tau = 0.80 s`)
         with a `0.50`-semitone inward deadband against vibrato chatter.
       - Startup (no notes seen yet): rests calmly on `C3..C5` (`48..72`,
         clamped to `[minSpan, maxSpan]`). First active note snaps cleanly into
         frame; subsequent changes glide smoothly.
       - Silence (> 6 s empty history): holds the last viewport instead of
         jumping back to `C3..C5`.
     - **Manual disengagement:** Mouse wheel (without `Ctrl`), timeline vertical
       drag, or scrollbar drag while `Fit` is active immediately turns `Fit`
       off, locks onto the nearest discrete octave step around the current
       center note, and applies the manual scroll seamlessly.
3. **Continuous Piano Keyboard + Timeline Alignment & Label Thinning:**
   - Render both the timeline and the clickable piano keyboard from the same
     continuous `[pitchViewLo_, pitchViewHi_]` semitone coordinates (clipped to
     `kbdMin..kbdMax`), so every pitch trace aligns 1:1 with its piano key and
     Auto-Fit glides smoothly without integer-semitone stepping.
   - Thin octave labels (`C1..C8`) automatically when zoomed out to 4–7 octaves
     so labels never overlap on either the keyboard or the timeline margin.
4. **DPF Session State Persistence (`uiPitchZoom`):**
   - Persist `pitchZoomMode_` (`0..5`, default `"0"` = `Fit`) as host-readable
     DPF state index `8` (`"uiPitchZoom"`), alongside `uiStageTab`, `uiDeckTab`,
     `uiDeckCollapsed`, `uiWidth`, `uiHeight`.
   - Zero impact on the 82 host parameters, presets, or audio thread.

---

## Hard Constraints (`AGENTS.md`)

- **Scope is scope:** Touch ONLY:
  - `hosts/dpf/DpfVizStage.hpp`
  - `hosts/dpf/DpfVizStage.cpp`
  - `hosts/dpf/PitchLabDpfPlugin.hpp`
  - `hosts/dpf/PitchLabDpfPlugin.cpp`
  - `hosts/dpf/PitchLabDpfUI.hpp`
  - `hosts/dpf/PitchLabDpfUI.cpp`
  - `tests/dpf_viz_test.cpp`
  - `tests/dpf_adapter_test.cpp`
- **Do NOT touch:** `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`,
  `third_party/`, `datasets/`, `tests/baseline/*`, `docs/PARAMETERS.md`,
  `ROADMAP.md`, `docs/STATUS.md`, `OPEN_TOPICS.md`, or `build-dg/`.
- **No audio-thread changes:** `run()`, `processCore()`, and `serviceLoop()`
  must remain completely untouched. `setState("uiPitchZoom", ...)` must NOT
  call `requestServiceWake()`.
- **No `-march=native`, no `-ffast-math`.**
- **No `git push`, no `rm -rf`, no touching Xvfb displays `:99..:106`.**
  All new tests in `dpf_viz_test.cpp` run 100 % headlessly with
  `ImGui::CreateContext()` (no X11, no OpenGL context).
- **Feature branch:** Branch `feat/wp109-piano-roll-zoom` from `main`
  (`51a8fde`). Commit locally when all gates pass; do NOT push and do NOT
  merge into `main`.

---

## Step-by-Step Implementation Plan

### Step 0 — Branch & Baseline Check

1. Create and switch to the feature branch from `main` (`51a8fde`):
   ```bash
   git checkout -b feat/wp109-piano-roll-zoom
   ```
2. Verify the existing DPF test suite is green before making edits:
   ```bash
   make test-dpf
   ```

---

### Step 1 — Zoom State, Pure Fit-to-View Helpers & Test Hooks (`hosts/dpf/DpfVizStage.hpp`)

1. Add the public zoom enum, constants, accessors, and pure static helpers to
   `DpfVizStage`:
   ```cpp
   enum PitchZoomMode
   {
       PitchZoomFit = 0,
       PitchZoom1Oct,
       PitchZoom2Oct,
       PitchZoom3Oct,
       PitchZoom4Oct,
       PitchZoomFull,
       PitchZoomCount
   };

   static constexpr float kPitchFullLo   = 24.0f; /* C1 */
   static constexpr float kPitchFullHi   = 108.0f; /* C8 */
   static constexpr float kPitchFullSpan = kPitchFullHi - kPitchFullLo; /* 84 */

   int  pitchZoomMode() const { return pitchZoomMode_; }
   void setPitchZoomMode(int mode);

   static float pitchZoomSpanSemis(int mode);
   static int   nearestPitchZoomStep(float spanSemis);

   struct PitchFitTarget
   {
       bool  valid;
       float loMidi;
       float hiMidi;
       float minSpan;
       float maxSpan;
   };
   static PitchFitTarget computePitchFitTarget(bool hasData,
                                               float dataMinMidi,
                                               float dataMaxMidi,
                                               bool hasLiveData,
                                               float liveCenterMidi,
                                               float timelineHeightPx,
                                               float currentLo,
                                               float currentHi);

   static void stepPitchFitViewport(float targetLo, float targetHi,
                                    float minSpan, float maxSpan,
                                    float dt,
                                    float* ioLo, float* ioHi);
   ```
2. Add private helper declarations and member state in `DpfVizStage`:
   ```cpp
   void stepPitchZoom(int dir, float anchorNorm01);
   void disengagePitchFit();
   void syncPitchScrollFromView();
   void applyPitchScrollToView();
   ```
   Member fields (replacing/extending `pitchScroll_` block):
   ```cpp
   int   pitchZoomMode_        = PitchZoomFit;
   float pitchViewLo_          = 48.0f; /* C3 initial startup viewport */
   float pitchViewHi_          = 72.0f; /* C5 initial startup viewport */
   bool  pitchFitInitialized_  = false;
   float pitchScroll_          = 0.40f; /* synchronized with pitchViewLo_ */
   float pitchDragStartY_      = 0.0f;
   float pitchDragStartLo_     = 48.0f;
   ```
   *(Note: storing `pitchDragStartLo_` in semitones instead of normalized scroll
   makes 1:1 vertical drag-to-scroll exact even if the zoom just disengaged from
   `Fit`.)*
3. Under `#if defined(PL_DPF_TEST_HOOKS) && PL_DPF_TEST_HOOKS`, add lightweight
   inspection/injection hooks for headless tests:
   ```cpp
   float testPitchViewLo() const { return pitchViewLo_; }
   float testPitchViewHi() const { return pitchViewHi_; }
   bool  testPitchFitInitialized() const { return pitchFitInitialized_; }
   void  testSetPitchLayers(bool in1, bool in2, bool midi, bool voices)
   {
       showPitchIn1_ = in1;
       showPitchIn2_ = in2;
       showPitchMidi_ = midi;
       showPitchVoices_ = voices;
   }
   void  testPushPitchSample(float inF0, bool voiced,
                             float refF0, bool refActive,
                             int midiNote0, float voiceOutMidi0,
                             float a4 = 440.0f);
   ```
   *(Implement `testPushPitchSample` inside `#if defined(PL_DPF_TEST_HOOKS)` in
   `DpfVizStage.cpp` so tests can populate `hist_` cleanly without needing an
   audio ring or `PL_Instance` for pure Pitch-Roll geometry checks.)*

---

### Step 2 — Pure Zoom & Auto-Fit Logic (`hosts/dpf/DpfVizStage.cpp`)

Implement the static helpers and viewport methods in `DpfVizStage.cpp`:

1. **`pitchZoomSpanSemis(int mode)`**:
   - `PitchZoom1Oct -> 12.0f`
   - `PitchZoom2Oct -> 24.0f`
   - `PitchZoom3Oct -> 36.0f`
   - `PitchZoom4Oct -> 48.0f`
   - `PitchZoomFull -> kPitchFullSpan` (`84.0f`)
   - Default/fallback (`PitchZoomFit` or out-of-range) -> `24.0f`.

2. **`nearestPitchZoomStep(float spanSemis)`**:
   - Compare `std::fabs(spanSemis - pitchZoomSpanSemis(m))` across
     `m = PitchZoom1Oct .. PitchZoomFull` and return the closest `m`.

3. **`computePitchFitTarget(...)`**:
   - Constants:
     - `constexpr float kFitPadSemis = 2.5f;`
     - `constexpr float kFitMinSpanSemis = 12.0f;`
     - `constexpr float kFitMaxPxPerSemi = 16.0f;`
     - `constexpr float kFitMinPxPerSemi = 1.0f;`
   - Compute `h = std::max(1.0f, timelineHeightPx)`.
   - `maxSpan = clampf(std::floor(h / kFitMinPxPerSemi), kFitMinSpanSemis, kPitchFullSpan)`.
   - `minSpan = clampf(std::max(kFitMinSpanSemis, h / kFitMaxPxPerSemi), kFitMinSpanSemis, maxSpan)`.
   - If `!hasData`:
     - Keep current center `center = 0.5f * (currentLo + currentHi)` and
       `span = clampf(currentHi - currentLo, minSpan, maxSpan)`.
     - `lo = clampf(center - 0.5f * span, kPitchFullLo, kPitchFullHi - span)`.
     - Return `{ false, lo, lo + span, minSpan, maxSpan }`.
   - If `hasData`:
     - `dMin = clampf(dataMinMidi, kPitchFullLo, kPitchFullHi)`
     - `dMax = clampf(dataMaxMidi, dMin, kPitchFullHi)`
     - `wantSpan = (dMax - dMin) + 2.0f * kFitPadSemis`
     - `span = clampf(wantSpan, minSpan, maxSpan)`
     - `center = (wantSpan > maxSpan && hasLiveData) ? clampf(liveCenterMidi, kPitchFullLo, kPitchFullHi) : 0.5f * (dMin + dMax)`
     - `lo = clampf(center - 0.5f * span, kPitchFullLo, kPitchFullHi - span)`
     - Return `{ true, lo, lo + span, minSpan, maxSpan }`.

4. **`stepPitchFitViewport(targetLo, targetHi, minSpan, maxSpan, dt, ioLo, ioHi)`**:
   - Constants:
     - `constexpr float kFitExpandTauSec = 0.12f;`
     - `constexpr float kFitShrinkTauSec = 0.80f;`
     - `constexpr float kFitDeadbandSemis = 0.50f;`
   - `const float safeDt = clampf(dt, 0.0f, 0.25f);`
   - `const float aExpand = (safeDt > 0.0f) ? (1.0f - std::exp(-safeDt / kFitExpandTauSec)) : 0.0f;`
   - `const float aShrink = (safeDt > 0.0f) ? (1.0f - std::exp(-safeDt / kFitShrinkTauSec)) : 0.0f;`
   - Per-edge asymmetric update:
     - Lower edge `lo = *ioLo`:
       - If `targetLo < lo`: `lo += (targetLo - lo) * aExpand;` (expanding down — fast)
       - Else if `targetLo - lo > kFitDeadbandSemis`: `lo += (targetLo - lo) * aShrink;` (shrinking up — calm)
     - Upper edge `hi = *ioHi`:
       - If `targetHi > hi`: `hi += (targetHi - hi) * aExpand;` (expanding up — fast)
       - Else if `hi - targetHi > kFitDeadbandSemis`: `hi += (targetHi - hi) * aShrink;` (shrinking down — calm)
   - Enforce invariants on every frame:
     - Clamp `lo = clampf(lo, kPitchFullLo, kPitchFullHi - minSpan)` and `hi = clampf(hi, kPitchFullLo + minSpan, kPitchFullHi)`.
     - If `hi - lo > maxSpan`:
       - Pull back toward target center `tc = 0.5f * (targetLo + targetHi)`:
         `lo = clampf(tc - 0.5f * maxSpan, kPitchFullLo, kPitchFullHi - maxSpan);`
         `hi = lo + maxSpan;`
     - Else if `hi - lo < minSpan`:
       - Expand around current center `cc = 0.5f * (lo + hi)`:
         `lo = clampf(cc - 0.5f * minSpan, kPitchFullLo, kPitchFullHi - minSpan);`
         `hi = lo + minSpan;`
   - Store `*ioLo = lo; *ioHi = hi;`.

5. **Viewport state transitions (`setPitchZoomMode`, `stepPitchZoom`, `disengagePitchFit`, `syncPitchScrollFromView`, `applyPitchScrollToView`)**:
   - `syncPitchScrollFromView()`:
     - `span = clampf(pitchViewHi_ - pitchViewLo_, 1.0f, kPitchFullSpan)`
     - `scrollSpan = kPitchFullSpan - span`
     - `pitchScroll_ = (scrollSpan > 1.0e-4f) ? clampf((pitchViewLo_ - kPitchFullLo) / scrollSpan, 0.0f, 1.0f) : 0.5f`
   - `applyPitchScrollToView()`:
     - For fixed mode `pitchZoomMode_ != PitchZoomFit`:
       `span = pitchZoomSpanSemis(pitchZoomMode_)`, `scrollSpan = std::max(0.0f, kPitchFullSpan - span)`,
       `pitchViewLo_ = kPitchFullLo + clampf(pitchScroll_, 0.0f, 1.0f) * scrollSpan`,
       `pitchViewHi_ = pitchViewLo_ + span`.
   - `setPitchZoomMode(int mode)`:
     - Clamp `mode` to `[0, PitchZoomCount - 1]`.
     - If `mode == pitchZoomMode_`: return.
     - `pitchZoomMode_ = mode;`
     - If `mode != PitchZoomFit`:
       - Keep current center `center = 0.5f * (pitchViewLo_ + pitchViewHi_)`.
       - `span = pitchZoomSpanSemis(mode)`.
       - `pitchViewLo_ = clampf(center - 0.5f * span, kPitchFullLo, kPitchFullHi - span)`.
       - `pitchViewHi_ = pitchViewLo_ + span`.
       - `syncPitchScrollFromView()`.
   - `disengagePitchFit()`:
     - If `pitchZoomMode_ != PitchZoomFit`: return.
     - `setPitchZoomMode(nearestPitchZoomStep(pitchViewHi_ - pitchViewLo_))`.
   - `stepPitchZoom(int dir, float anchorNorm01)`:
     - `dir > 0` = zoom in (fewer octaves), `dir < 0` = zoom out (more octaves).
     - `anchorNorm01 = clampf(anchorNorm01, 0.0f, 1.0f)`.
     - Compute `anchorMidi = pitchViewLo_ + anchorNorm01 * (pitchViewHi_ - pitchViewLo_)`.
     - Determine `targetMode`:
       - If `pitchZoomMode_ == PitchZoomFit`:
         - `const float curSpan = pitchViewHi_ - pitchViewLo_;`
         - If `dir > 0`: pick the largest `m` in `PitchZoom1Oct..PitchZoomFull`
           with `pitchZoomSpanSemis(m) < curSpan - 0.5f` (fallback `PitchZoom1Oct`).
         - If `dir < 0`: pick the smallest `m` in `PitchZoom1Oct..PitchZoomFull`
           with `pitchZoomSpanSemis(m) > curSpan + 0.5f` (fallback `PitchZoomFull`).
       - Else:
         - `targetMode = std::max<int>(PitchZoom1Oct, std::min<int>(PitchZoomFull, pitchZoomMode_ - dir))`.
     - `const float newSpan = pitchZoomSpanSemis(targetMode);`
     - `pitchZoomMode_ = targetMode;`
     - `pitchViewLo_ = clampf(anchorMidi - anchorNorm01 * newSpan, kPitchFullLo, kPitchFullHi - newSpan);`
     - `pitchViewHi_ = pitchViewLo_ + newSpan;`
     - `syncPitchScrollFromView();`

---

### Step 3 — Stage Header Controls (`DpfVizStage::drawStageHeader`, `tab_ == TabPitch`)

Update the `if (tab_ == TabPitch)` branch in `drawStageHeader()`
(`hosts/dpf/DpfVizStage.cpp:1090-1126`):

1. Measure the four existing layer pills (`In 1`, `In 2`, `MIDI`, `Voices`) to
   get `pillsW` (unchanged visual style).
2. Define the compact zoom group directly to the left of the layer pills with a
   `10.0f` gap:
   - `minusW = 22.0f`, `readoutW = 48.0f`, `plusW = 22.0f`,
     `fitW = textWidth("Fit", 9.5f) + 14.0f` (`~32 px`).
   - `zoomW = minusW + 2.0f + readoutW + 2.0f + plusW + 4.0f + fitW`.
   - Place `zx = std::max(tabsEndX + 8.0f, right - pillsW - 10.0f - zoomW)`
     (compute `tabsEndX = x` right after the tab loop!).
3. Draw the zoom controls inside `ImGui::PushID("pitchZoom")`:
   - **`−` button**: `segButton(dl, "##zoomOut", ImVec2(zx, pos.y + 9.0f), ImVec2(minusW, 22.0f), "-", false, t.cyan, pitchZoomMode_ != PitchZoomFull, "Zoom out (more octaves, Ctrl+Wheel)")` -> calls `stepPitchZoom(-1, 0.5f)`.
   - **Readout box**: recessed `panel()` of size `(readoutW, 22.0f)` with
     centered `monoFont()` text (`9.5f`):
     - If `pitchZoomMode_ == PitchZoomFit`: format current span in octaves,
       e.g. `snprintf(buf, sizeof(buf), "%.1f Oct", (pitchViewHi_ - pitchViewLo_) / 12.0f)` in `t.textSecond`.
     - Else if `pitchZoomMode_ == PitchZoomFull`: `"Full"` in `t.text`.
     - Else: `"1 Oct"`, `"2 Oct"`, `"3 Oct"`, `"4 Oct"` in `t.text`.
   - **`+` button**: `segButton(dl, "##zoomIn", ImVec2(..., pos.y + 9.0f), ImVec2(plusW, 22.0f), "+", false, t.cyan, pitchZoomMode_ != PitchZoom1Oct, "Zoom in (fewer octaves, Ctrl+Wheel)")` -> calls `stepPitchZoom(+1, 0.5f)`.
   - **`Fit` pill**: `segButton(dl, "##fit", ImVec2(..., pos.y + 9.0f), ImVec2(fitW, 22.0f), "Fit", pitchZoomMode_ == PitchZoomFit, t.cyan, true, "Auto-Fit zoom & scroll to visible notes")`:
     - On click: if `pitchZoomMode_ == PitchZoomFit` call `disengagePitchFit()`;
       else set `pitchZoomMode_ = PitchZoomFit` (and leave `pitchFitInitialized_ = true`
       so re-engaging Fit glides smoothly from the current view).
4. Draw the existing muted hint `"6 s History · Clickable keyboard"` ONLY if
   `!narrow` and `zx - tw - 12.0f > tabsEndX + 8.0f`.
5. Draw the four layer pills (`In 1`, `In 2`, `MIDI`, `Voices`) at
   `lx = zx + zoomW + 10.0f` (unchanged behavior).

---

### Step 4 — Continuous Piano-Roll Viewport, Auto-Fit Pass & Aligned Keyboard (`DpfVizStage::drawPitch`)

Update `DpfVizStage::drawPitch()` (`hosts/dpf/DpfVizStage.cpp:1215-1760`):

1. **Compute geometry rects upfront** (`kbdMin/Max`, `tlMin/Max`, `sbMin/Max`,
   `trr`) BEFORE computing the zoom/fit viewport, so `trr.h` is already known!
   - `const float kbdW = clampf(size.x * 0.085f, 62.0f, 96.0f);`
   - `const float sbW = 9.0f;`
   - `trr = { tlMin.x + 30.0f, tlMin.y + 6.0f, (tlMax.x - 10.0f) - (tlMin.x + 30.0f), (tlMax.y - 8.0f) - (tlMin.y + 6.0f) };`

2. **Handle mouse wheel input (zoom with `Ctrl`, scroll without `Ctrl`):**
   - Keep the existing popup/modal/hover guard (`!ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(...) && ... && IsMouseHoveringRect(pos, pos + size)`).
   - When `io.MouseWheel != 0.0f`:
     - If `io.KeyCtrl`:
       - Anchor around cursor Y:
         `anchor = clampf((trr.y + trr.h - io.MousePos.y) / std::max(1.0f, trr.h), 0.0f, 1.0f)`.
       - `stepPitchZoom(io.MouseWheel > 0.0f ? +1 : -1, anchor)`.
     - Else (plain wheel scroll):
       - If `pitchZoomMode_ == PitchZoomFit`: call `disengagePitchFit()`.
       - Move `pitchViewLo_` by `io.MouseWheel * 4.0f` semitones, clamped to
         `[kPitchFullLo, kPitchFullHi - span]`, update `pitchViewHi_` and
         `syncPitchScrollFromView()`.

3. **Update viewport for `PitchZoomFit` vs fixed step:**
   - Compute `const double a4Val = host.vizParam(PL_PARAM_A4);`
     `const double a4 = (a4Val > 0.0) ? a4Val : 440.0;`
   - `const int n = std::min(histCount_, 360);`
   - If `pitchZoomMode_ == PitchZoomFit`:
     - Scan `k = 0 .. n - 1` (`histAt(k)`) collecting `dataMin`, `dataMax` over
       enabled layers:
       - `showPitchIn1_` && `s.voiced && s.inF0 > 0.0f` -> `hzToMidi(s.inF0, a4)`
       - `showPitchIn2_` && `s.refActive && s.refF0 > 0.0f` -> `hzToMidi(s.refF0, a4)`
       - `showPitchMidi_` -> all `v` with `s.midiNote[v] >= 0` -> `(float)s.midiNote[v]`
       - `showPitchVoices_` -> all `v` with `s.voiceOutMidi[v] >= 0.0f` -> `s.voiceOutMidi[v]`
       - Clamp each finite MIDI value into `[kPitchFullLo, kPitchFullHi]` before
         updating `dataMin`/`dataMax`.
       - Also track `liveMin`, `liveMax` on `k == 0` (newest sample) for
         `hasLiveData` and `liveCenter = 0.5f * (liveMin + liveMax)`.
     - Call `const PitchFitTarget tgt = computePitchFitTarget(hasData, dataMin, dataMax, hasLiveData, liveCenter, trr.h, pitchViewLo_, pitchViewHi_);`
     - If `hasData && !pitchFitInitialized_`:
       - Snap cleanly to the first active signal:
         `pitchViewLo_ = tgt.loMidi; pitchViewHi_ = tgt.hiMidi; pitchFitInitialized_ = true;`
     - Else:
       - `stepPitchFitViewport(tgt.loMidi, tgt.hiMidi, tgt.minSpan, tgt.maxSpan, lastDt_, &pitchViewLo_, &pitchViewHi_);`
     - `syncPitchScrollFromView();`
   - Else (fixed mode `1..5`):
     - Ensure `span = pitchZoomSpanSemis(pitchZoomMode_)` is enforced:
       `pitchViewLo_ = clampf(pitchViewLo_, kPitchFullLo, kPitchFullHi - span);`
       `pitchViewHi_ = pitchViewLo_ + span;`
       `syncPitchScrollFromView();`

4. **Shared continuous coordinate helper:**
   - `const float viewLo = pitchViewLo_;`
   - `const float viewHi = pitchViewHi_;`
   - `const float viewSpan = std::max(1.0f, viewHi - viewLo);`
   - `auto midiValY = [&](float m) { return trr.y + (1.0f - (m - viewLo) / viewSpan) * trr.h; };`
   - `auto midiY = [&](double hz) { return midiValY(static_cast<float>(hzToMidi(hz, a4))); };`

5. **Continuous aligned piano keyboard (`kbdMin..kbdMax`) with label thinning:**
   - Helper for white-key lower/upper semitone offsets by pitch class `pc`:
     - `C (0)`: `(-0.5f, +1.0f)`
     - `D (2)`: `(-1.0f, +1.0f)`
     - `E (4)`: `(-1.0f, +0.5f)`
     - `F (5)`: `(-0.5f, +1.0f)`
     - `G (7)`: `(-1.0f, +1.0f)`
     - `A (9)`: `(-1.0f, +1.0f)`
     - `B (11)`: `(-1.0f, +0.5f)`
   - Clip keyboard drawing to `ImVec2(kbdMin.x + 1.0f, kbdMin.y + 1.0f)` ..
     `ImVec2(kbdMax.x - 1.0f, kbdMax.y - 1.0f)`.
   - Determine octave label stride from `const float octH = (12.0f / viewSpan) * trr.h;`:
     - `const int octLabelStride = (octH >= 16.0f) ? 1 : ((octH >= 9.0f) ? 2 : 3);`
   - Iterate `n` from `std::max(24, static_cast<int>(std::floor(viewLo)) - 2)` to
     `std::min(108, static_cast<int>(std::ceil(viewHi)) + 2)`:
     - Pass 1 (white keys): `y0 = midiValY(n + hiOff)`, `y1 = midiValY(n + loOff)`.
       Draw fill, top separator line, optional scale-root dot (only when
       `(y1 - y0) >= 7.0f`), and `C`-label when `n % 12 == 0` and
       `((n / 12) % octLabelStride == 0)` (note: `n = 24 -> C1`, `36 -> C2`,
       etc.; checking `((n / 12 - 1) % octLabelStride == 0)` or `((n / 12) % octLabelStride == 0)` ensures C2/C4/C6/C8 show cleanly at stride 2).
     - Pass 2 (black keys): for `!isWhiteKey(n)`, draw black key rect spanning
       `y0 = midiValY(n + 0.42f)` to `y1 = midiValY(n - 0.42f)` and width
       `0.62f * kbdW`.
   - Pop clip rect.
   - **Interactive clickable keyboard hit-test** (using the exact same mapping):
     - Convert `mp.y` to `const float hoverMidi = viewLo + (1.0f - (mp.y - trr.y) / std::max(1.0f, trr.h)) * viewSpan;`
     - First check if `mp.x < kbdMin.x + (kbdMax.x - kbdMin.x) * 0.62f`: test the
       nearest integer `ni = static_cast<int>(std::lround(hoverMidi))` (and
       neighbors `ni - 1`, `ni + 1`): if `!isWhiteKey(cand)` and
       `std::fabs(hoverMidi - cand) <= 0.45f`, select `clickedNote = cand`.
     - Otherwise find the white key in `[24..108]` whose `[n + loOff, n + hiOff]`
       contains `hoverMidi` (clamped to `[24, 108]`).
     - Keep the existing `previewHeldNote_` / `host.vizPreviewNote(...)` logic
       unchanged.

6. **Timeline octave grid & traces:**
   - Iterate `firstC = ((static_cast<int>(std::ceil(viewLo)) + 11) / 12) * 12`
     (actually simpler: `for (int note = 24; note <= 108; note += 12)` and skip
     if `note < viewLo - 0.5f || note > viewHi + 0.5f`):
     - Always draw the horizontal grid line at `y = midiValY(static_cast<float>(note))`
       (when `y >= trr.y && y <= trr.y + trr.h`).
     - Draw the left-margin `C`-label at `(tlMin.x + 4.0f, y - 5.5f)` only when
       the label matches `octLabelStride` (matching the keyboard labels) and
       fits inside `[tlMin.y + 2.0f, tlMax.y - 10.0f]`.
   - All traces (Pitch Min/Max bounds, MIDI, In 2, In 1, Voices, Beatbox ticks)
     continue using `midiValY` / `midiY` inside the existing clip rect — no
     visual regressions.

7. **Timeline drag-to-scroll & scrollbar:**
   - **Timeline drag (`pitchTimelineDrag`)**:
     - On `IsItemActivated()`:
       - If `pitchZoomMode_ == PitchZoomFit`: call `disengagePitchFit()`.
       - Record `pitchDragStartY_ = io.MousePos.y;` and
         `pitchDragStartLo_ = pitchViewLo_;`.
     - While `IsItemActive()`:
       - `const float span = pitchZoomSpanSemis(pitchZoomMode_);`
       - `const float pxPerSemi = std::max(0.5f, trr.h / span);`
       - `const float dSemis = (io.MousePos.y - pitchDragStartY_) / pxPerSemi;`
       - `pitchViewLo_ = clampf(pitchDragStartLo_ + dSemis, kPitchFullLo, kPitchFullHi - span);`
       - `pitchViewHi_ = pitchViewLo_ + span;`
       - `syncPitchScrollFromView();`
   - **Scrollbar (`pitchScrollbar`)**:
     - `const float thumbH = std::max(24.0f, trackH * (viewSpan / kPitchFullSpan));`
     - `const float thumbY = sbMin.y + (trackH - thumbH) * (1.0f - clampf(pitchScroll_, 0.0f, 1.0f));`
     - On `IsItemActivated()` / `IsItemActive()`:
       - If `pitchZoomMode_ == PitchZoomFit`: call `disengagePitchFit()`.
       - Only move if `pitchZoomMode_ != PitchZoomFull` (i.e. `trackH > thumbH + 0.5f`):
         `const float rel = (io.MousePos.y - sbMin.y - thumbH * 0.5f) / std::max(1.0f, trackH - thumbH);`
         `pitchScroll_ = clampf(1.0f - rel, 0.0f, 1.0f);`
         `applyPitchScrollToView();`

---

### Step 5 — DPF State Persistence (`uiPitchZoom`)

1. **`hosts/dpf/PitchLabDpfPlugin.hpp`**:
   - Add getter:
     ```cpp
     int uiSavedPitchZoom() const noexcept
     {
         return uiPitchZoom_.load(std::memory_order_relaxed);
     }
     ```
   - Add member atomic:
     ```cpp
     std::atomic<int> uiPitchZoom_{0};      /* DpfVizStage::PitchZoomFit */
     ```
2. **`hosts/dpf/PitchLabDpfPlugin.cpp`**:
   - Constructor line 151: change `Plugin(PL_PARAM_COUNT, 0, 8)` to
     `Plugin(PL_PARAM_COUNT, 0, 9)`.
   - `initState`: add `case 8`:
     ```cpp
     case 8:
         state.key          = "uiPitchZoom";
         state.defaultValue = "0";
         state.label        = "UI Pitch Zoom";
         state.description  = "Piano-Roll vertical zoom (0 = Fit, 1..4 = 1..4 Oct, 5 = Full)";
         state.hints        = kStateIsHostReadable;
         break;
     ```
   - `getState`: add:
     ```cpp
     else if (std::strcmp(key, "uiPitchZoom") == 0)
         value = uiPitchZoom_.load(std::memory_order_relaxed);
     ```
   - `setState`: add (NO `requestServiceWake()`):
     ```cpp
     else if (std::strcmp(key, "uiPitchZoom") == 0)
         uiPitchZoom_.store(clampInt(parsed, 0, 5), std::memory_order_relaxed);
     ```
3. **`hosts/dpf/PitchLabDpfUI.hpp` & `hosts/dpf/PitchLabDpfUI.cpp`**:
   - Add `int savedPitchZoom_ = 0;` in `PitchLabDpfUI.hpp`.
   - In `applySavedUiState()`:
     ```cpp
     savedPitchZoom_ = clampi(plugin->uiSavedPitchZoom(), 0,
                              pldpf::DpfVizStage::PitchZoomCount - 1);
     viz_.setPitchZoomMode(savedPitchZoom_);
     ```
   - In `persistUiState()`:
     ```cpp
     const int pitchZoom = clampi(viz_.pitchZoomMode(), 0,
                                  pldpf::DpfVizStage::PitchZoomCount - 1);
     if (pitchZoom != savedPitchZoom_)
     {
         savedPitchZoom_ = pitchZoom;
         std::snprintf(buf, sizeof(buf), "%d", pitchZoom);
         setState("uiPitchZoom", buf);
     }
     ```
   - In `stateChanged()`:
     ```cpp
     else if (std::strcmp(key, "uiPitchZoom") == 0)
     {
         savedPitchZoom_ = clampi(parsed, 0,
                                  pldpf::DpfVizStage::PitchZoomCount - 1);
         viz_.setPitchZoomMode(savedPitchZoom_);
     }
     ```

---

### Step 6 — Automated Tests (`tests/dpf_viz_test.cpp` & `tests/dpf_adapter_test.cpp`)

1. **`tests/dpf_adapter_test.cpp`** (around lines 1712–1818):
   - Update `expected[8]` -> `expected[9]` with `{ "uiPitchZoom", "0" }`.
   - Update loop bound `0..9`, check `initState(9)` is empty (State-Count == 9).
   - Add roundtrip & clamping assertions for `uiPitchZoom`:
     - `"3"` -> `"3"` and `plugin.uiSavedPitchZoom() == 3`
     - `"-2"` -> `"0"` (clamped to Fit)
     - `"99"` -> `"5"` (clamped to Full)
   - Confirm `PL_PARAM_COUNT == 82` remains unchanged.

2. **`tests/dpf_viz_test.cpp`** — add **V6 (`testV6PianoRollZoomAndFit()`)** and
   call it from `main()`:
   - **V6a — Pure Fit-to-View target math (`computePitchFitTarget`):**
     - Single held note (e.g. A4 = 69) on normal height (`168 px`): span clamped
       to `>= 12` semitones (`minSpan = 12`), centered on 69.
     - Single held note on tall height (`480 px`, collapsed deck): `minSpan`
       enforces `<= 16 px/semi` (`minSpan == 30` semitones), preventing giant keys.
     - Wide note spread (`C2..C7` = 60 semitones) on narrow height (`48 px`,
       compact 760×640 window): `maxSpan == 48` semitones (`>= 1.0 px/semi`!),
       centered on `liveCenterMidi` when live data is present.
     - Wide note spread (`C1..C8` = 84 semitones) on default height (`168 px`):
       fits all 84 semitones (`2.0 px/semi`).
     - Out-of-range pitch (MIDI 10 or MIDI 120) clamped cleanly to `[24, 108]`.
     - Empty history (`hasData == false`): holds `[currentLo, currentHi]`
       without jumping back to C3..C5.
   - **V6b — Asymmetric damping (`stepPitchFitViewport`):**
     - Expanding outward (e.g. jump up +24 semitones): covers `> 50 %` of the
       distance within `0.15 s` (fast attack).
     - Contracting inward (e.g. shrink -24 semitones): moves much slower than
       attack (`< 25 %` within `0.15 s`), and ignores `< 0.5` semitone inward
       jitter (deadband).
     - Never violates `[minSpan, maxSpan]` or `[24, 108]` on any step.
   - **V6c — Headless ImGui frame integration on `TabPitch`:**
     - Default mode is `PitchZoomFit`; startup viewport rests near `C3..C5`.
     - Push high whistle samples (e.g. `inF0 = 2093 Hz` = C7) and render frames:
       Auto-Fit frames C7 cleanly inside `[testPitchViewLo(), testPitchViewHi()]`.
     - Toggle `In 1` layer OFF and push `MIDI` note C2 (36) + `Voices` note C3 (48):
       Auto-Fit ignores disabled `In 1` and frames the visible MIDI/Voice notes.
     - Fixed manual step `PitchZoomFull` on a compact stage (`740 × 120` px)
       still shows all 84 semitones (`24..108`), unaffected by Fit's pixel floor.
     - Manual wheel scroll (without Ctrl) while in `Fit` disengages `Fit` into a
       fixed discrete step and moves the viewport.
     - `Ctrl + MouseWheel` up/down steps cleanly through `Full -> 4 -> 3 -> 2 -> 1`
       and back without crashes or NaN.
     - Clicking the `Fit` pill re-enables `PitchZoomFit`.

---

## Verification & Acceptance Gates

Run ALL of the following and verify zero warnings/failures:

```bash
# 1. Core + DPF tests (Release)
make test

# 2. DPF tests under ASan/UBSan (includes dpf_adapter + dpf_viz V1..V6)
make test-dpf

# 3. Full DPF release build (CLAP / LV2 / VST3 / Standalone)
make

# 4. Verify zero unintended changes to parameters / golden / DSP files
git status --short
git diff --stat
```

**Gate criteria:**
- `make test`: 100 % green (all core + DPF tests pass, `ui_param_coverage` 82/82).
- `make test-dpf`: 3/3 green under ASan/UBSan (`dpf_adapter`, `dpf_presets`, `dpf_viz` including V6a–V6c).
- `make`: clean build with 0 warnings in modified files; all 4 plugin formats
  built under `build-dpf/bin/`.
- `git diff --stat`: strictly limited to the 8 files listed under Hard Constraints.
- Commit locally on `feat/wp109-piano-roll-zoom` with a concise commit message.
  Do **NOT** `git push` and do **NOT** merge to `main`.
