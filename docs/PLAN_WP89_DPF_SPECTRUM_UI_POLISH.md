# WP-89 — DPF Spectrum & Formant UI Polish

## Context & Goal

Three focused, self-contained UI improvements in the DPF `Spectrum & Formant`
visualization stage ([`hosts/dpf/DpfVizStage.hpp`](../hosts/dpf/DpfVizStage.hpp)
and [`hosts/dpf/DpfVizStage.cpp`](../hosts/dpf/DpfVizStage.cpp)), with **zero
changes to audio-thread DSP, zero new parameters, zero latency changes, and
zero audio-thread CPU overhead**:

1. **Fix sticky Multi-Res split line drag** (`DpfVizStage.cpp:1335-1386`):
   Currently `ImGui::InvisibleButton("##split", ...)` sets `splitDragging_ = true`
   on `ImGui::IsItemActivated()`, and checks `ImGui::IsItemDeactivatedAfterEdit()`
   to clear it. Because `ImGui::InvisibleButton` never calls
   `ImGui::MarkItemEdited()`, `IsItemDeactivatedAfterEdit()` is **always `false`**,
   so the split line remains permanently glued to the mouse cursor after the first
   click and `vizEndEdit()` is never called. In addition, `vizSetParam()` is
   currently called twice per frame while dragging.
2. **Fade `Src-k64` / `NN-k64` cleanly when `activeVoices == 0`**
   (`DpfVizStage.cpp:425-524`):
   Because idle voices are skipped (`Prime-on-Activate`), `pl_lpc_shared` stops
   updating when `ui.activeVoices == 0` (e.g., `MIDI Poly` / `MIDI Mono` /
   `MIDI Chord` with no keys held). If the user still sings into the mic
   (`ui.voiced != 0 && ui.f0 > 0`), `computeSpectra()` currently keeps fetching
   the frozen last vowel's `srcK`/`nnK` and re-calibrates it against the live
   spectrum, producing a floating ghost curve. Requiring `ui.activeVoices > 0`
   ensures both curves fade cleanly to the floor whenever no voice is active.
3. **Display Cepstrum formant envelope on `Phase Vocoder` (`motor == 0`) on the
   UI thread (0 % audio CPU)** (`DpfVizStage.hpp`, `DpfVizStage.cpp`):
   When `Phase Vocoder` (`motor == 0`) runs with `Formant = Preserve` (1) or
   `Remove` (2), the engine uses `pl_formant` (cepstrum), not LPC, so the
   analyzer currently shows no formant curve at all. `DpfVizStage` already
   computes a 2048-point Hann-windowed `pl_rfft_forward` of the input ring on
   the UI thread. Reusing a UI-thread `PL_Formant*` (`pl_formant_create(kFftSize, 1)`)
   runs `pl_formant_estimate()` directly on `|specIn[b]|` (~29 µs/frame on the
   UI thread, **0 % audio CPU**) and plots the live cepstrum envelope in dBFS
   through the existing `envSrcSm_` smoothing/fade path.

## Hard Constraints (`AGENTS.md`)

- **Scope is scope:** Only touch DPF UI visualization, its new headless unit
  test, `tests/CMakeLists.txt`, `ROADMAP.md`, and `docs/STATUS.md`. Do **NOT**
  modify `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, `third_party/`,
  `datasets/`, `tests/baseline/*`, or any parameter descriptor/golden file.
- **No audio-thread changes:** `PitchLabDpfPlugin.cpp` and `DpfTelemetryBridge.hpp`
  require no changes. Zero audio-thread allocations, locks, or added CPU.
- **No `-march=native`, no `-ffast-math`.**
- **No `git push`, no `rm -rf`, no touching Xvfb displays `:99..:106`** (the new
  test must run 100 % headlessly with `ImGui::CreateContext()` — zero X11,
  zero Xvfb, zero OpenGL context!).
- **Feature branch:** Create and work on `feat/package-wp89-dpf-spectrum-polish`
  from `main` (`7eb4244`). Commit locally when all gates pass; do NOT push.

---

## Step-by-Step Implementation Plan

### Step 0 — Baseline Verification (Measure / Confirm Before Editing)

1. Checkout a new branch `feat/package-wp89-dpf-spectrum-polish` from `main`.
2. Confirm clean DPF test build before changes:
   ```bash
   cmake -S . -B build-dpf -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_BUILD_TESTS=ON
   cmake --build build-dpf --parallel --target pl_dpf_adapter_test
   ctest --test-dir build-dpf -R dpf_adapter --output-on-failure
   ```

### Step 1 — Multi-Res Split Line Drag Fix (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

1. Add private helper `void cancelSplitDrag(DpfVizHost& host);` to `DpfVizStage`:
   ```cpp
   void DpfVizStage::cancelSplitDrag(DpfVizHost& host)
   {
       if (splitDragging_)
       {
           splitDragging_ = false;
           host.vizEndEdit(PL_PARAM_MULTIRES_SPLIT_HZ);
       }
   }
   ```
2. In `DpfVizStage::draw()` (`DpfVizStage.cpp:1774`):
   - Before the `switch (tab_)`, if `tab_ != TabSpectrum`, call
     `cancelSplitDrag(host);` so switching tabs mid-drag never leaves an open
     host edit gesture or stuck drag state.
3. In `DpfVizStage::drawSpectrum()` (`DpfVizStage.cpp:1222-1386`):
   - Hoist `const int motor = static_cast<int>(host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);`
     once near the top of `drawSpectrum()` (removing the duplicate `motor`
     declarations at lines 1271 and 1335).
   - Replace lines 1336-1386 with:
     ```cpp
     if (motor == 4)
     {
         const float split = host.vizParam(PL_PARAM_MULTIRES_SPLIT_HZ);
         const float x = freqToX(split, r);
         const float bx0 = freqToX(split * 0.96f, r);
         const float bx1 = freqToX(split * 1.04f, r);
         dl->AddRectFilled(ImVec2(bx0, r.y), ImVec2(bx1, r.y + r.h),
                           ac(t.cyan, 0.07f));
         dl->AddLine(ImVec2(x, r.y), ImVec2(x, r.y + r.h), ac(t.cyan, 0.95f), 1.6f);
         dl->AddTriangleFilled(ImVec2(x, r.y), ImVec2(x - 5.0f, r.y - 7.0f),
                               ImVec2(x + 5.0f, r.y - 7.0f), t.cyan);

         ImGui::PushID("splitLine");
         ImGui::SetCursorScreenPos(ImVec2(x - 8.0f, r.y));
         ImGui::InvisibleButton("##split", ImVec2(16.0f, r.h));
         const bool hovered   = ImGui::IsItemHovered();
         const bool active    = ImGui::IsItemActive();
         const bool mouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
         if (hovered || active || splitDragging_)
             ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
         if (ImGui::IsItemActivated() && !splitDragging_)
         {
             splitDragging_ = true;
             host.vizBeginEdit(PL_PARAM_MULTIRES_SPLIT_HZ);
         }
         if (splitDragging_)
         {
             if (!active || !mouseDown || ImGui::IsItemDeactivated())
             {
                 cancelSplitDrag(host);
             }
             else
             {
                 const float mx = ImGui::GetIO().MousePos.x;
                 const float hz = xToFreq(mx, r);
                 host.vizSetParam(PL_PARAM_MULTIRES_SPLIT_HZ,
                                  clampf(hz, 400.0f, 4000.0f));
             }
         }
         ImGui::PopID();

         char txt[64];
         std::snprintf(txt, sizeof(txt), "Split %.0f Hz (drag)", split);
         badge(dl, ImVec2(x + 8.0f, r.y + r.h - 22.0f), txt, t.cyan,
               ac(t.cyan, 0.14f), ac(t.cyan, 0.55f), 17.0f);
     }
     else
     {
         cancelSplitDrag(host);
     }
     ```
   - Verify: `vizBeginEdit` and `vizEndEdit` are strictly paired (1:1);
     `vizSetParam` is called at most once per frame while dragging; releasing the
     mouse button (inside or outside the plot) immediately releases the line.

### Step 2 — `activeVoices == 0` Fade + UI-Thread Cepstrum Envelope (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

1. In `hosts/dpf/DpfVizStage.hpp`:
   - Forward-declare `struct PL_Formant;` in the global namespace (next to
     `class DpfTelemetryBridge;`).
   - Add private helper declaration `void ensureCepFormant(double sr);`.
   - Add private members:
     ```cpp
     PL_Formant* cepFormant_ = nullptr;
     double cepFormantSr_ = -1.0;
     int    lastEnvMotor_ = -1;
     ```
   - Add test-only inspection hooks behind `#if defined(PL_DPF_TEST_HOOKS) && PL_DPF_TEST_HOOKS`:
     ```cpp
     bool   testIsSplitDragging() const { return splitDragging_; }
     bool   testSrcEnvelopeVisible() const { return envelopeVisible(envSrcSm_); }
     bool   testNnEnvelopeVisible() const { return nnSmInit_ && envelopeVisible(envNnSm_); }
     const float* testEnvSrcSm() const { return envSrcSm_; }
     const float* testSpecInSm() const { return specInSm_; }
     static constexpr int testFftSize() { return kFftSize; }
     static constexpr int testBins() { return kBins; }
     ```

2. In `hosts/dpf/DpfVizStage.cpp`:
   - Add `#include "pl_formant.h"` (already linked via `pl_core` -> `pl_dsp`).
   - In `~DpfVizStage()`: destroy `cepFormant_` with `pl_formant_destroy(&cepFormant_);`.
   - Implement `ensureCepFormant(double sr)`:
     ```cpp
     void DpfVizStage::ensureCepFormant(double sr)
     {
         if (cepFormant_ == nullptr)
         {
             cepFormant_ = pl_formant_create(kFftSize, 1);
             cepFormantSr_ = -1.0;
         }
         if (cepFormant_ != nullptr && sr != cepFormantSr_)
         {
             pl_formant_set_sample_rate(cepFormant_, static_cast<float>(sr));
             cepFormantSr_ = sr;
         }
     }
     ```
   - In `computeSpectra()` (`DpfVizStage.cpp:394-525`):
     - Compute `float magIn[kBins];` and `float magInMax = 0.0f;` inside the
       existing `for (int b = 0; b < kBins; ++b)` magnitude loop so `std::abs(specIn[b])`
       is computed only once:
       ```cpp
       const float norm = static_cast<float>(kFftSize) * 0.25f;
       float magIn[kBins];
       float magInMax = 0.0f;
       for (int b = 0; b < kBins; ++b)
       {
           const float mIn = std::abs(specIn[b]);
           magIn[b] = mIn;
           if (mIn > magInMax)
               magInMax = mIn;
           specInDb_[b] = static_cast<float>(20.0 * std::log10(
               std::max(mIn / norm, 1e-6f)));
           specOutDb_[b] = static_cast<float>(20.0 * std::log10(
               std::max(std::abs(specOut[b]) / norm, 1e-6f)));
       }
       ```
     - Determine active motor and formant mode:
       ```cpp
       const int motor = static_cast<int>(
           host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);
       const bool isVocoder = (motor == 0);
       if (lastEnvMotor_ >= 0 && ((lastEnvMotor_ == 0) != isVocoder))
       {
           envSmoothInit_ = false;
           nnSmInit_ = false;
       }
       lastEnvMotor_ = motor;
       ```
     - Inside `if (tab_ == TabSpectrum)`:
       - `const int fmode = static_cast<int>(host.vizParam(PL_PARAM_FORMANT_MODE) + 0.5f);`
       - `const int fmodel = static_cast<int>(host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);`
       - `const bool nnCurveAllowed = !isVocoder && (fmode == 1 && fmodel > 0);`
       - `if (!nnCurveAllowed) nnSmInit_ = false;`
       - Track `bool nnValid = false;` alongside `bool envValid = false;`.
       - **If `isVocoder` (`motor == 0`, Phase Vocoder -> Cepstrum):**
         - Active when `fmode != 0 && showSrcK_ && (ui.activeVoices > 0) && (magInMax / norm > 1.0e-4f)`
           (> −80 dBFS, so silence fades out cleanly, while both voiced singing
           and non-pitched / polyphonic inputs in `FREE` mode work just like the
           DSP engine; releasing all MIDI keys sets `activeVoices == 0` and
           fades cleanly out).
         - Call `ensureCepFormant(sr);`
         - If `cepFormant_ != nullptr`:
           - `pl_formant_estimate(cepFormant_, 0, magIn);`
           - `const float* env = pl_formant_envelope(cepFormant_, 0);`
           - Convert to dBFS with the exact same `norm`:
             ```cpp
             if (env != nullptr)
             {
                 for (int b = 0; b < kBins; ++b)
                 {
                     const float db = static_cast<float>(20.0 * std::log10(
                         std::max(env[b] / norm, 1e-6f)));
                     envSrcRawDb_[b] = clampf(db, kDbMin, kDbMax);
                 }
                 envValid = true;
             }
             ```
         - Smooth `envSrcRawDb_` -> `envSrcSm_` using the existing `envSmoothInit_`
           / `alpha` 1-pole smoother.
       - **Else (`!isVocoder`, LPC motors `PSOLA` / `Pitch-Sync` / `WSOLA` / `Multi-Res`):**
         - Require `const bool voiceActive = (ui.voiced != 0) && (ui.f0 > 0.0f) && (ui.activeVoices > 0);`
         - When `voiceActive && fmode != 0 && (showSrcK_ || showNnK_)`: keep the
           existing `tel->getFormantDiag(...)` + `computeLpcEnvelopeDb(...)` +
           offset calibration + smoothing logic unchanged.
     - Decay logic after `if (tab_ == TabSpectrum)`:
       - If `!envValid`: decay `envSrcSm_[b]` toward `kDbMin` with `alpha`.
       - If `!nnValid`: decay `envNnSm_[b]` toward `kDbMin` with `alpha`
         (so switching off NN or switching to Vocoder also cleanly decays
         `envNnSm_` to floor and keeps `allAtFloor()` consistent).

3. In `drawStageHeader()` (`DpfVizStage.cpp:703-750`):
   - Read `motor = static_cast<int>(host.vizParam(PL_PARAM_ENGINE_MOTOR) + 0.5f);`
     and `const bool isVocoder = (motor == 0);`.
   - Set third legend label dynamically:
     `const char* const legend[4] = { "In", "Out", isVocoder ? "Cepstrum" : "Src-k64", "NN-k64" };`
   - Mute `legendCol[2]` (`ac(t.cyan, 0.35f)`) when `fmode == 0` (`Ignore`).
   - Mute `legendCol[3]` (`ac(t.violet, 0.35f)`) when `isVocoder || !(fmode == 1 && fmodel > 0)`.
   - Keep all four pills clickable and layout stable.

4. In `drawSpectrum()` (`DpfVizStage.cpp:1314-1331`):
   - Gate `NN-k64` curve drawing on `motor != 0` as well:
     ```cpp
     if (showSrcK_ && envelopeVisible(envSrcSm_))
         drawSpectrumCurve(dl, envSrcSm_, specCurveBin0_,
                           specCurveBin1_, specCurveFrac_, r,
                           ac(t.textSecond, 0.85f), 1.3f, false);
     if (showNnK_ && nnSmInit_ && motor != 0 && fmode == 1 && fmodel > 0
         && envelopeVisible(envNnSm_))
         drawSpectrumCurve(dl, envNnSm_, specCurveBin0_,
                           specCurveBin1_, specCurveFrac_, r,
                           ac(t.violet, 0.95f), 1.6f, false);
     ```

### Step 3 — Headless Unit Test `tests/dpf_viz_test.cpp` (V1–V3)

Add a new headless C++ test target `pl_dpf_viz_test` inside the existing
`if(PL_WITH_DPF)` block in `tests/CMakeLists.txt` (Label `core`, runs in
`ctest` without X11, Xvfb, or OpenGL context):

- Sources:
  - `dpf_viz_test.cpp`
  - `${CMAKE_SOURCE_DIR}/hosts/dpf/DpfVizStage.cpp`
  - `${CMAKE_SOURCE_DIR}/hosts/dpf/DpfUiStyle.cpp`
- Compile definitions: `PL_DPF_TEST_HOOKS=1`
- Include directories: `${CMAKE_SOURCE_DIR}/hosts/dpf`
- Link libraries: `pl_imgui pl_core OpenGL::GL m Threads::Threads`
- Test harness setup:
  - `ImGui::CreateContext()`, `io.DisplaySize = ImVec2(1280.0f, 720.0f)`,
    `io.Fonts->AddFontDefault()`, `unsigned char* px; int w, h; io.Fonts->GetTexDataAsRGBA32(&px, &w, &h);`.
  - Helper `renderFrame(stage, host, mousePos, mouseDown, dt)` that updates
    `io.DeltaTime`, `io.MousePos`, `io.MouseDown[0]`, calls `ImGui::NewFrame()`,
    opens a fullscreen borderless `ImGui::Begin("##viztest", ...)`, calls
    `stage.draw(host, ImVec2(0, 0), ImVec2(1280, 720), dt)`, `ImGui::End()`,
    `ImGui::Render()`.
  - Mock `DpfVizHost` storing parameter array (`PL_PARAM_COUNT`), counting
    `beginEditCount`, `endEditCount`, `setParamCountPerFrame`, and exposing a
    real `DpfTelemetryBridge` bound to a real `PL_Instance`.
- Test cases:
  - **V1 — Multi-Res Split Line Drag & Release:**
    - Set `PL_PARAM_ENGINE_MOTOR = 4` (Multi-Res), `PL_PARAM_MULTIRES_SPLIT_HZ = 1200.0f`,
      `tab = TabSpectrum`.
    - Render 1 neutral frame to establish layout. Compute the exact pixel X of
      the 1200 Hz split line (`r = {10+42, 48+14, 1260-60, 662-54}`, log scale
      `40..16000 Hz`).
    - Press left mouse button on the split line -> verify `testIsSplitDragging() == true`,
      `beginEditCount == 1`, `endEditCount == 0`.
    - Drag horizontally across 5 frames to a target X (~2400 Hz) -> verify
      `PL_PARAM_MULTIRES_SPLIT_HZ` moves cleanly toward ~2400 Hz (within
      `[1800, 3200]` Hz) and `setParamCountPerFrame <= 1` on every frame.
    - Release left mouse button -> verify `testIsSplitDragging() == false` and
      `endEditCount == 1`.
    - Move mouse to a completely different X (~500 Hz) for 5 frames with mouse
      released -> verify `PL_PARAM_MULTIRES_SPLIT_HZ` is **strictly unchanged**
      (proves the sticky-cursor bug is gone!).
    - Start a second drag and switch `motor` from `4` to `0` mid-drag -> verify
      `testIsSplitDragging() == false` and `endEditCount == 2`.
    - Start a third drag (`motor = 4`) and switch `tab` from `TabSpectrum` to
      `TabPitch` mid-drag -> verify `testIsSplitDragging() == false` and
      `endEditCount == 3`.
  - **V2 — `Src-k64` & `NN-k64` Fade when `activeVoices == 0`:**
    - Prepare a real `PL_Instance` (`48000 Hz`, block `256`), set
      `PL_PARAM_ENGINE_MOTOR = 3` (WSOLA), `PL_PARAM_FORMANT_MODE = 1`
      (Preserve), `PL_PARAM_FORMANT_MODEL = 1` (Default NN, if compiled with
      `PL_ENABLE_FORMANT_NN`; always test `Src-k64`, and test `NN-k64` whenever
      `PL_ENABLE_FORMANT_NN` is active), `PL_PARAM_PITCH_SOURCE = 3` (MIDI Poly),
      `PL_PARAM_DRY_WET = 100`.
    - Synthesize a realistic voiced vowel-like harmonic signal (`f0 = 220 Hz`,
      strong formant resonance around `750 Hz`) and push through
      `pl_instance_process()` + `telemetry.pushAnalysis(...)` with a MIDI
      Note-On (note 64) active -> render `TabSpectrum` frames -> verify
      `ui.activeVoices >= 1`, `ui.voiced != 0`, `testSrcEnvelopeVisible() == true`
      (and `testNnEnvelopeVisible() == true` if NN enabled).
    - Send MIDI Note-Off (and All-Notes-Off / drain release until
      `ui.activeVoices == 0`) while **continuing to feed the exact same voiced
      220 Hz singing signal** (`ui.voiced != 0 && ui.f0 > 0`) and pushing to
      telemetry -> render `TabSpectrum` frames for ~1.5 s of `dt` (e.g. 90
      frames at `dt = 1/60`) -> verify `testSrcEnvelopeVisible() == false` AND
      `testNnEnvelopeVisible() == false`!
    - Switch `PL_PARAM_PITCH_SOURCE = 0` (`FREE` mode, `activeVoices == 1`) with
      the same voiced signal -> render frames -> verify
      `testSrcEnvelopeVisible() == true` again!
  - **V3 — Phase Vocoder Cepstrum Envelope (UI Thread, 0 % Audio CPU):**
    - Configure `PL_PARAM_ENGINE_MOTOR = 0` (Phase Vocoder),
      `PL_PARAM_PITCH_SOURCE = 0` (`FREE`), `PL_PARAM_FORMANT_MODE = 1`
      (Preserve), `PL_PARAM_FORMANT_MODEL = 1`.
    - Feed the voiced 220 Hz vowel-like signal (formant peak around 800 Hz,
      attenuated highs around 4000 Hz) through `PL_Instance` + `telemetry` ->
      render `TabSpectrum` frames:
      - Verify `testSrcEnvelopeVisible() == true`.
      - Verify `testNnEnvelopeVisible() == false` (no NN curve on Vocoder!).
      - Check formant peak tracking on `testEnvSrcSm()`: bin near 800 Hz is
        finite, > −45 dBFS, > 12 dB higher than bin near 4000 Hz, and within
        12 dB of `testSpecInSm()` at the 800 Hz harmonic peak.
    - Switch `PL_PARAM_FORMANT_MODE = 2` (`Remove`) -> render frames -> verify
      `testSrcEnvelopeVisible() == true` (Remove also estimates the cepstrum
      envelope).
    - Switch `PL_PARAM_FORMANT_MODE = 0` (`Ignore`) -> render 90 frames ->
      verify `testSrcEnvelopeVisible() == false`.
    - Switch back to `PL_PARAM_FORMANT_MODE = 1` (`Preserve`), feed silence
      (`0.0f`) -> render 90 frames -> verify `testSrcEnvelopeVisible() == false`.
    - Switch `PL_PARAM_PITCH_SOURCE = 3` (`MIDI Poly`, no note held ->
      `activeVoices == 0`) with live 220 Hz signal -> render 90 frames ->
      verify `testSrcEnvelopeVisible() == false`.

### Step 4 — Verification, Docs & Local Commit

1. **Mandatory builds & tests:**
   - DPF build + tests (with `PL_ENABLE_FORMANT_NN=ON` if weights header exists,
     else default):
     ```bash
     cmake -S . -B build-dpf -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_BUILD_TESTS=ON
     cmake --build build-dpf --parallel
     ctest --test-dir build-dpf -R "dpf_adapter|dpf_viz" --output-on-failure
     ```
   - ASan/UBSan run of `pl_dpf_viz_test` (in `build-dpf-asan`):
     ```bash
     cmake -S . -B build-dpf-asan -DCMAKE_BUILD_TYPE=Debug -DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_BUILD_TESTS=ON \
       -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
       -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
       -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
     cmake --build build-dpf-asan --parallel --target pl_dpf_viz_test
     ctest --test-dir build-dpf-asan -R dpf_viz --output-on-failure
     ```
   - Standard core + JUCE build/test sanity (`make` or `build-core` + `build-test`
     matching project standard):
     - Confirm `git diff -- tests/baseline/` is **completely empty** (zero
       baseline or DSP changes).
2. **Documentation updates:**
   - Update [`ROADMAP.md`](../ROADMAP.md):
     - Add `WP-89 — DPF Spectrum & Formant UI Polish ✅️` to §5/§8.
     - Mark the backlog entry `Cepstrum-Formanthülle im Spectrum & Formant-Analyzer`
       in §6 as `✅️ (umgesetzt in WP-89)`.
   - Update [`docs/STATUS.md`](STATUS.md) with a concise `WP-89` entry
     documenting the three fixes, measured test gates (`V1–V3`, `DPF1–DPF13`,
     ASan/UBSan), and confirming zero DSP/audio-thread/baseline changes.
3. **Local commit (NO `git push`):**
   - Commit cleanly on `feat/package-wp89-dpf-spectrum-polish`.
   - Report back in German following `AGENTS.md` (effect first, mechanism second,
     exact test results, ending with „Was heißt das für dich?“).
