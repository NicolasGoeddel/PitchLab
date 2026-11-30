# Package I (Step 1) Implementation Plan — DPF Host Adapter (`hosts/dpf`) with CLAP/LV2/VST3/Standalone & Dear ImGui Shell

- **Target branch:** `feat/package-i-dpf-adapter` (branched from `main` at `1a29249`)
- **Roadmap / Audit reference:** `AGENTS.md` (`PL_WITH_DPF` / WP-70), `docs/DSP_AUDIT_2026-11-26.md` (§5 Backlog), `docs/UI/UI_DESIGN_CONTEXT.md`
- **Scope (STRICT — Step 1 ONLY):**
  - Build a clean, production-grade **DISTRHO Plugin Framework (DPF)** adapter under `hosts/dpf/` directly wrapping our existing pure-C11 core (`pl_instance`, `pl_params`) with **CLAP**, **LV2**, **VST3**, and **Standalone (JACK/Native)** output formats.
  - Include a **minimal, functional Dear ImGui shell UI** (via DPF/DGL + Dear ImGui) proving the OpenGL + Dear ImGui + resizable-window + bidirectional parameter/telemetry pipeline end-to-end — **do NOT** build the full custom Pitch-Roll/Waterfall/X-Ray graphics from `docs/UI/pitchlab_ui_prototype_dpf_nanovg_konzept.html` yet (that is **Step 2 / Package I.2**, once the DPF host adapter is verified rock-solid in the DAW!).
  - **Parallel coexistence:** Keep the existing JUCE build (`PL_WITH_JUCE=ON`, `make`, `make buildnn`, `make test`, `make testnn`) **100 % intact and green**! Do NOT delete or break `src/PluginProcessor.*` or `src/gui/*`.
  - **Zero changes to C11 Core DSP / Parameter Contract:** `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/` remain pure C11 with zero DPF/JUCE includes. `PL_PARAM_COUNT = 35` and `tests/baseline/params_golden.txt` remain UNCHANGED; `ab_null`, `offline_render`, `instance_render` remain 100 % bit-identical.
  - **Working tree caution:** Uncommitted local ML fixes (`ml/src/pitchlab_ml/*.py`), trained models (`models/formant/Nicolas*.json`, `src/dsp/pl_formant_weights.h`), and `docs/UI/` may exist in the workspace — do NOT touch, revert, or stage them unless explicitly instructed; commit ONLY Package I files! Do NOT run `git push`.

---

## Architecture Overview

```text
hosts/dpf/
├── CMakeLists.txt              # DPF + Dear ImGui targets (CLAP, LV2, VST3, JACK/Standalone)
├── DistrhoPluginInfo.h         # Plugin metadata, 2-in/2-out, MIDI In+Out, Latency, State, Resizable ImGui UI
├── PitchLabDpfPlugin.hpp/.cpp  # Thin DPF::Plugin wrapper around PL_Instance + PL_ParamDesc
├── PitchLabDpfUI.hpp/.cpp      # Minimal Dear ImGui shell UI (live telemetry header + grouped 35 params + Phase-Lock)
└── DpfTelemetryBridge.hpp      # Lock-free atomic snapshot + analyzer ring buffer shared between Plugin & UI
```

---

## Deliverable I.1 — Third-Party Dependencies (`DPF` + `Dear ImGui`) & CMake Wiring

1. **Vendor / Submodule Setup (matching `third_party/JUCE` convention):**
   - Add **DISTRHO Plugin Framework (`DISTRHO/DPF`)** as a pinned git submodule at `third_party/DPF` (allow override via `-DDPF_PATH=...`, analogous to `-DJUCE_PATH=...`!).
   - Add **Dear ImGui (`ocornut/imgui`, pinned release tag e.g. `v1.91.x`)** as a pinned git submodule at `third_party/imgui` (or use `third_party/DPF-Widgets` if `ImGuiTopLevelWidget` is cleaner — verify whichever integrates most cleanly with DPF's `CMakeLists.txt` and `dpf_add_plugin()`!).
   - *Fallback note if network is restricted in sandbox:* check first whether `git submodule add` works (or notify user if submodule fetch requires network approval).
2. **CMake Integration (`CMakeLists.txt` + `hosts/dpf/CMakeLists.txt`):**
   - Replace the placeholder warning in root `CMakeLists.txt` (lines 55–60):
     - Keep `option(PL_WITH_DPF "DPF-Adapter bauen (CLAP/LV2/VST3/Standalone)" OFF)` (Default `OFF` so existing `make` / CI without DPF submodules never breaks!).
     - Add `set(PL_DPF_FORMATS "clap;lv2;vst3;jack" CACHE STRING "DPF plugin formats")` (matching DPF's `dpf_add_plugin(TARGETS ...)` names!).
     - When `PL_WITH_DPF=ON`:
       - Locate `DPF` at `${DPF_PATH}` (default `${CMAKE_CURRENT_SOURCE_DIR}/third_party/DPF`) and `imgui` at `${IMGUI_PATH}` (default `${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui`). If missing, emit a clear `FATAL_ERROR` telling the user to run `git submodule update --init --recursive` (or pass `-DDPF_PATH=...`).
       - `add_subdirectory(${DPF_PATH} ${CMAKE_BINARY_DIR}/dpf EXCLUDE_FROM_ALL)`
       - `add_subdirectory(hosts/dpf)`
   - Ensure **`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON`** configures and builds cleanly with **ZERO** JUCE dependency!
   - Link `pl_instance`, `pl_engine`, `pl_dsp`, `pl_analysis`, `pl_midi`, `pl_params`, `pl_fft` cleanly into the DPF plugin target.
   - Generate/pass `PL_BUILD_INFO` header (`pl_build_info.h`) to `hosts/dpf` just like JUCE so the UI displays exact version/commit info.
3. **Convenience `Makefile` Targets (without changing existing `make` / `make buildnn` / `make test`!):**
   - `make dpf`: configures `build-dpf` with `-DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON` and builds CLAP, LV2, VST3, Standalone.
   - `make install-dpf`: installs built DPF artifacts (`~/.clap/PitchLab.clap`, `~/.lv2/PitchLab.lv2` — note: use distinct bundle name or install cleanly without clobbering JUCE if user wants side-by-side comparison, e.g., ask or install `PitchLab.clap` + `PitchLab-DPF.lv2`? Better: keep `PitchLab.clap` standard and document exact paths in `README.md`!).
   - `make test-dpf`: builds & runs `dpf_adapter_test` + core C tests in `build-dpf-test`.

---

## Deliverable I.2 — `DistrhoPluginInfo.h` & `PitchLabDpfPlugin` (Audio, MIDI, Parameters, Latency, State)

**Files:** `hosts/dpf/DistrhoPluginInfo.h`, `hosts/dpf/PitchLabDpfPlugin.hpp`, `hosts/dpf/PitchLabDpfPlugin.cpp`, `hosts/dpf/DpfTelemetryBridge.hpp`

### 1. `DistrhoPluginInfo.h`
```cpp
#define DISTRHO_PLUGIN_BRAND          "PitchLab"
#define DISTRHO_PLUGIN_NAME           "PitchLab"
#define DISTRHO_PLUGIN_URI            "https://goeddel.net/plugins/pitchlab"
#define DISTRHO_PLUGIN_CLAP_ID        "net.goeddel.pitchlab"
#define DISTRHO_PLUGIN_CLAP_FEATURES  "audio-effect", "pitch-shifter", "utility"

#define DISTRHO_PLUGIN_HAS_UI         1
#define DISTRHO_PLUGIN_IS_RT_SAFE     1
#define DISTRHO_PLUGIN_NUM_INPUTS     2
#define DISTRHO_PLUGIN_NUM_OUTPUTS    2
#define DISTRHO_PLUGIN_WANT_MIDI_INPUT  1
#define DISTRHO_PLUGIN_WANT_MIDI_OUTPUT 1
#define DISTRHO_PLUGIN_WANT_LATENCY   1
#define DISTRHO_PLUGIN_WANT_STATE     1
#define DISTRHO_PLUGIN_WANT_FULL_STATE 1
#define DISTRHO_PLUGIN_WANT_DIRECT_ACCESS 1   /* allows DPF UI to read atomic telemetry directly (zero IPC overhead!) */
#define DISTRHO_UI_USER_RESIZABLE     1
#define DISTRHO_UI_DEFAULT_WIDTH      1100
#define DISTRHO_UI_DEFAULT_HEIGHT     720
```
*(Check DPF's exact macro for `DISTRHO_PLUGIN_WANT_DIRECT_ACCESS` and Dear ImGui integration in `third_party/DPF/distrho/DistrhoPluginInfo.h` — verify that `getPluginInstancePointer()` works across CLAP, LV2, VST3, and Standalone!)*

### 2. Parameters (`initParameter` — Single Source of Truth from `pl_params.c`)
- Parameter count passed to `Plugin(PL_PARAM_COUNT, 0 /*programs*/, kDpfStateCount /*states*/)`.
- In `initParameter(uint32_t index, Parameter& param)`:
  - Fetch `const PL_ParamDesc* d = pl_params_at((int)index);`
  - `param.symbol = d->id;`
  - `param.name   = d->label;`
  - `param.unit   = (d->unit != nullptr) ? d->unit : "";`
  - `param.ranges.min = (float)d->minVal;`
  - `param.ranges.max = (float)d->maxVal;`
  - `param.ranges.def = (float)d->defaultVal;`
  - `param.hints = 0;`
    - If `d->automatable`: `param.hints |= kParameterIsAutomatable;`
    - If `d->type == PL_PARAM_BOOL`: `param.hints |= kParameterIsBoolean | kParameterIsInteger;`
    - If `d->type == PL_PARAM_INT`: `param.hints |= kParameterIsInteger;`
    - If `d->type == PL_PARAM_CHOICE`:
      - `param.hints |= kParameterIsInteger;`
      - Populate `param.enumValues.count = d->choiceCount`, `param.enumValues.restrictedMode = true`, allocate `new ParameterEnumerationValue[d->choiceCount]` with `{ (float)i, d->choices[i] }` (DPF takes ownership and frees it!).
  - Notice: **0 fake MIDI-CC parameters** (`35` clean host parameters with real physical units & ranges in CLAP and LV2!).
- Store atomic parameter mirror `std::atomic<float> paramCache[PL_PARAM_COUNT]` initialized to `d->defaultVal` in constructor.
- `getParameterValue(uint32_t index)`: atomic relaxed load from `paramCache[index]`.
- `setParameterValue(uint32_t index, float value)`:
  - Clamp to `[minVal, maxVal]`, store into `paramCache[index]`, increment atomic `paramGen`,
  - Call `pl_instance_set_param(instance, (PL_ParamId)index, (double)value)` (lock-free, allocation-free, thread-safe!),
  - Notify background service thread via atomic flag / `cv.notify_one()` if a structural parameter changed!

### 3. Audio-Thread Hygiene (`run()` — ZERO Allocs, ZERO Locks, ZERO Service Calls!)
In `run(const float** inputs, float** outputs, uint32_t frames, const MidiEvent* midiEvents, uint32_t midiEventCount)`:
1. Handle `frames == 0` gracefully; handle chunks > `preparedMaxBlock` by looping in `<= preparedMaxBlock` sub-slices (preserving exact MIDI offsets!).
2. Build `PL_ParamBlock pb` on the stack from `paramCache[0..PL_PARAM_COUNT-1]` + `paramGen`, call `pl_instance_begin_block(instance, &pb)`.
3. Convert ALL DPF `MidiEvent`s (`size >= 1`, ignore SysEx `size > 4`) into stack array `PL_MidiInEvent inEv[PL_INSTANCE_MAX_IN_EVENTS]`:
   - `0x90` (vel > 0) → `PL_MIDIIN_NOTE_ON` (`note = d1, velocity = d2`)
   - `0x80` or (`0x90` with vel == 0) → `PL_MIDIIN_NOTE_OFF` (`note = d1`)
   - `0xB0` CC 1 → `PL_MIDIIN_MOD_WHEEL` (`value = d2`)
   - `0xB0` CC 64 → `PL_MIDIIN_SUSTAIN` (`value = d2`)
   - `0xB0` CC 120 or CC 123 → `PL_MIDIIN_ALL_NOTES_OFF`
   - `0xE0` Pitch Bend → `PL_MIDIIN_PITCH_BEND` (`value = (d2 << 7) | d1`, `0..16383`)
   - `0xD0` Channel Pressure → `PL_MIDIIN_CHANNEL_PRESSURE` (`value = d1`)
   - `0xA0` Poly Aftertouch → `PL_MIDIIN_POLY_AFTERTOUCH` (`note = d1, value = d2`)
   - Preserve exact `sampleOffset = (int)ev.frame`!
4. Call `pl_instance_process(instance, inputs, outputs, 2, 2, (int)frames, inEv, nIn, outEv, PL_INSTANCE_MAX_OUT_EVENTS, &nOut)`.
5. Translate every `PL_MidiOutEvent` into DPF `MidiEvent` and call `writeMidiEvent(mev)`:
   - Note-On (`0x90`), Note-Off (`0x80`), Pitch-Bend (`0xE0`, 14-bit `bend14 & 0x7F`, `(bend14 >> 7) & 0x7F`).
6. Push mono `inputs[0]` & `outputs[0]` into the lock-free `DpfTelemetryBridge` ring buffers (only when `uiVisible.load(relaxed)` is true — `0` overhead when closed!).
7. **NEVER** call `pl_instance_service()`, `malloc`, `free`, mutexes, or logging inside `run()`!

### 4. Control / Service Thread & Latency Reporting (Works Both Headless AND With UI!)
- **Lifecycle:**
  - `activate()` / `sampleRateChanged(double newSampleRate)` / `bufferSizeChanged(uint32_t newBufferSize)`:
    - Call `pl_instance_prepare(instance, sr, maxBlk, 2, 2, &currentBlock)` (protect control-thread-only access against the service thread with a control-thread mutex — NEVER touched by `run()`!).
    - Sync `pl_instance_set_phase_lock(instance, phaseLockMode)` (live default `1 = Phase-Lock`, matching JUCE live start!).
    - Immediately report `setLatency((uint32_t)pl_instance_latency(instance))`.
  - `deactivate()`: call `pl_instance_release(instance)`.
- **Dedicated Lightweight Service Thread (`serviceThread`):**
  - Runs at ~30 Hz (or immediately woken on structural parameter change), acquiring ONLY the control-thread mutex (never blocking audio!):
    - Calls `pl_instance_service(instance)` (executes `pl_poly_swap` builds, GC, latency updates),
    - Checks `int lat = pl_instance_latency(instance);` — if changed, calls `setLatency((uint32_t)lat)` (verify exact DPF thread-safety for `setLatency()` across CLAP/LV2/VST3; if DPF requires `setLatency()` inside `run()` or `parameterChanged`, adapt strictly to DPF's documented contract!).
  - Joined cleanly in `~PitchLabDpfPlugin()` before `pl_instance_destroy(&instance)`!
- **DPF States (`initState` / `setState` / `getState`):**
  - State key `"phaseLockMode"` (`"0"` / `"1"` / `"2"`, default `"1"` — keeps `Phase-Lock` persistent per DAW project without adding a host parameter!).
  - State key `"schemaVersion"` (`"1"` — future-proof for state migrations!).

---

## Deliverable I.3 — Minimal Dear ImGui Shell UI (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

Goal for Step 1: **Clean, rock-solid, resizable Dear ImGui window** that proves the complete UI stack (`DPF + DGL/OpenGL + Dear ImGui + Direct Telemetry + Bidirectional Parameters`) so Step 2 (the full Lab UI from `docs/UI/pitchlab_ui_prototype_dpf_nanovg_konzept.html`) drops straight in!

- **Window:** `1100 × 720` default, user-resizable (`min 800 × 520`), dark lab theme (`#0d1117` bg, `#161b22` cards, `#2dd4bf` cyan accent).
- **Top Status Bar (30 Hz from `PL_UiState` via `DpfTelemetryBridge`):**
  - Detected `f0` (Hz + Note name + Cents + Confidence bar + Voiced LED),
  - Active `Engine Motor` + exact live `Latency` (`smp` & `ms`) + active voice count (`N / maxVoices`) + active voice notes list,
  - `Input 2` reference status (`Active / Voiced / f0`),
  - Simple live Input/Output peak meter bar + `buildInfoText` footer.
- **5 Clean ImGui Tabs exposing ALL 35 Host Parameters + `Phase-Lock` + Multi-Res `Auto` Button:**
  - `Engine` (`engineMotor`, `fftSize`, `oversampling`, `phaseLockMode`, `psyncWindowMs`, `multiResShortFft`, `multiResSplitHz`, `Auto` button — greying out parameters that don't apply to the selected motor!),
  - `Formant & Beatbox` (`formantMode`, `formantModel`, `formantShiftRatio`, `formantMix`, `lpcOrder`, `beatboxBypass`),
  - `Pitch & Mix` (`pitchSource`, `pitchReference`, `fixedReferenceNote`, `pitchSemitones`, `glideMs`, `maxVoices`, `voiceMix`, `spread`, `dryWet`),
  - `MIDI & Expression` (`pitchWheelRange`, `velocityDepth`, `modDepthCents`, `aftertouchMode`, `midiOutEnabled`, `bendRange`, `velocityFloor`, `velocityCeiling`),
  - `Detection` (`a4`, `pitchMinHz`, `pitchMaxHz`, `confidenceGate`, `pitchThreshold`, `trackingResponsiveness`).
- **Bidirectional sync:**
  - User drags slider/combo in ImGui → calls `editParameter(id, true)` / `setParameterValue(id, val)` / `editParameter(id, false)`.
  - Host automation / preset load → DPF calls `parameterChanged(uint32_t index, float value)` → updates UI mirror immediately!

---

## Tests & Verification Gate

1. **New DPF Adapter Test (`tests/dpf_adapter_test.cpp`, built when `PL_WITH_DPF=ON`):**
   - **DPF1 — Parameter Contract Parity:** Instantiate `PitchLabDpfPlugin` directly (or via helper), verify all `35` parameters match `pl_params_at(0..34)` in `symbol`, `name`, `min`, `max`, `def`, `automatable`, and `enumValues` (`0` fake MIDI-CC parameters!).
   - **DPF2 — Audio + MIDI End-to-End (`Note-On`, `Pitch-Wheel`, `CC1 Mod-Wheel`, `Aftertouch`, `MIDI-Out`):** Feed voiced 220 Hz sine + MIDI Note-On `E4` + `Pitch-Wheel` + `CC1 = 127` through `run()` → verify pitched finite output, non-zero MIDI-Out event, and **0** `PL_RT_GUARD` audio-thread violations!
   - **DPF3 — Structural Swap & Exact Latency Reporting:** Switch `engineMotor` (`Phase Vocoder -> WSOLA -> Multi-Res FFT`) and `beatboxBypass` (`Aus -> Nativ -> Nicolas`), wait for service thread, verify reported `getLatency()` matches `pl_instance_latency()` exactly (`1400`, `2424`, `4224`, `5248` @ 48 kHz)!
   - **DPF4 — State Save/Restore (`phaseLockMode`) & Lifecycle (`activate/deactivate/sampleRateChanged`):** Clean shutdown with zero leaks under ASan/UBSan!
2. **Build Verification:**
   - **DPF-only build (`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON`):** CLAP (`PitchLab.clap`), LV2 (`PitchLab.lv2`), VST3 (`PitchLab.vst3`), and Standalone binary ALL build cleanly with zero JUCE dependency!
   - **LV2 / CLAP Sanity Check (if `lv2lint` / `clap-validator` / Standalone CLI available):** Run quick load/inspect check on the built `.clap` / `.lv2` / Standalone artifacts!
   - **Existing JUCE + Core Builds & Tests (100 % Regression-Free):**
     - `make` (`NN=0`) and `make buildnn` (`NN=1`) still PASS!
     - `make test` (`NN=0`) and `make testnn` (`NN=1`): only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted (`ab_null`, `offline_render`, `instance_render`, `beatbox_sep`, `staccato_dynamics`, `package_f`, `package_h` all PASS!).
     - Core-only (`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=OFF`) still PASS!
3. **Documentation & Commits:**
   - Update `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`, `README.md` (add `make dpf` / DPF submodule instructions).
   - Clean local commits on `feat/package-i-dpf-adapter` (ONLY Package I files + `.gitmodules` + `third_party/DPF` + `third_party/imgui` — do NOT commit uncommitted `ml/*.py`, `models/formant/Nicolas*.json`, `src/dsp/pl_formant_weights.h`, `docs/UI/`, `tmp/*`, `build*/*`, or `datasets/*`; NO `git push`).
