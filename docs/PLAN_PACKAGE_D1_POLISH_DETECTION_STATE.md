# Implementation Plan — Package D.1: State-Restore UI Fix, Factor-1.0 Smoothness & Melisma/G4 Pitch Detection

- **Target branch:** `feat/package-d-wsola-transient-bypass` (on top of Package D commits `3ee6b68..a685ee3`)
- **Context:** Live user testing of Package D uncovered four concrete, reproducible defects:
  1. **Stuck UI ComboBoxes after DAW state restore** (`engineMotor`, `formantMode`, `pitchSource` snap back / refuse UI clicks after a plugin update adds choices, until moved externally from the DAW).
  2. **Audible "plops / blubbering" when crossing pitch factor `1.0`** (e.g., `Snap to Note` singing E3 while holding MIDI E3 — natural voice vibrato repeatedly crosses `0.999 ↔ 1.001`), plus a hard PSOLA anti-aliasing switch at `factor = 1.02`.
  3. **Fast, wide vibrato (`datasets/Nicolas Melisma.wav`)** causes brief false `unvoiced` dropouts despite constant singing volume.
  4. **`G4` (`392 Hz`) with shifting overtones (`datasets/Nicolas G4 Many Overtones.wav`)** triggers false `±1` octave jumps (root cause: B.1 bass subharmonic & `tau0/2` guards currently run up to `1200 Hz` instead of bass frequencies).

---

## 0. Mandatory Guardrails & Scope Boundaries

1. **No unauthorized scope expansion:**
   - Do **NOT** implement Phase Vocoder Phase-Locking (Package E) or Multi-Resolution FFT (Package F).
   - Do **NOT** add or remove plugin parameters in `src/core/pl_params.c` (no new user calibration knobs — Melisma & G4 fixes MUST be 100 % automatic!).
   - Do **NOT** touch `tests/engine_stability_test.c` T2 threshold (`1.2554 dB`), `-ffast-math`, or `-march=native`.
   - Do **NOT** run `git push`.
   - Do **NOT** commit, modify, or delete any file inside `./datasets/` (private user recordings, gitignored) or `tmp/` (disposable benchmarks, gitignored).
2. **Real-time audio-thread rules (`AGENTS.md`):**
   - Pure C11 under `src/dsp/` and `src/analysis/`; zero heap allocations, locks, file I/O, or logging in `process()`.
   - Every new or touched C path MUST pass `pl_rt_guard` with `0` violations.
3. **Reference/golden integrity:**
   - `ab_null`, `offline_render`, `instance_render`, and `params` MUST remain **100 % passing and bit-identical** (NO golden file changes in D.1!).
   - All existing bass/detection tests (`detection`, `deep_pitch`, `bass_tracking`, `psola_voice`, `wsola`, `package_d`, `state_host`) MUST remain green (never loosen existing thresholds).
4. **Measure BEFORE editing (mandatory `AGENTS.md` rule):**
   - Step 0 MUST measure exact BEFORE numbers on `datasets/Nicolas Melisma.wav`, `datasets/Nicolas G4 Many Overtones.wav`, existing bass WAVs in `./datasets/`, and synthetic factor-`1.0` vibrato crossings BEFORE modifying any file under `src/`.

---

## Step 0 — Baseline Measurements (`tmp/pkg_d1_bench.c`, NO `src/` edits yet)

Build and run `tmp/pkg_d1_bench.c` linked against `build-test` (`libpl_analysis.a`, `libpl_dsp.a`, etc.) to record BEFORE numbers across four probes:

1. **B1 — `datasets/Nicolas Melisma.wav` (`pitchMin = 70 Hz`, `pitchMax = 1200 Hz`, default `gate = 0.70`, `thr = 0.15`):**
   - Feed the full 48 kHz mono WAV through `PL_PitchDetector` in 128-sample blocks.
   - Measure over active singing blocks (`blockRms > 0.02`):
     - `activeBlocks`, `voicedBlocks`, `voicedPct (%)`
     - `dropoutCount` (transitions `voiced -> unvoiced -> voiced` while `blockRms > 0.02`)
     - `maxDropoutMs`, `minConfWhileActive`, and `octaveJumpCount` (consecutive voiced jumps `> 9 st`).
2. **B2 — `datasets/Nicolas G4 Many Overtones.wav` (`pitchMin = 70 Hz`, `pitchMax = 1200 Hz`, target `G4 ≈ 392 Hz`):**
   - Feed the full WAV through `PL_PitchDetector` in 128-sample blocks.
   - Measure over active blocks (`blockRms > 0.02`):
     - `inBandPct` (% of voiced frames within `392 Hz ± 1.5 st`, i.e., `360..428 Hz`)
     - `octUpFrames` (`f0 > 550 Hz`) and `octDownFrames` (`f0 < 270 Hz`)
     - `minF0`, `maxF0`, `voicedPct`.
3. **B3 — Regression Check on Existing Bass & Vocal WAVs (`./datasets/`):**
   - Run `PL_PitchDetector` (`pitchMin = 25 Hz` for bass, `70 Hz` for vocals) on `Bass B0.wav` (`30.9 Hz`), `Bass E1.wav` (`41.2 Hz`), `Bass A1.wav` (`55.0 Hz`), `Bass Slow Riff.wav`, `Nicolas Chest Voice.wav`:
     - Verify `Bass A1` has `0` false `27.5 Hz` tail halvings and `Bass B0`/`E1` track accurately (must NOT regress after D.1!).
4. **B4 — Factor-`1.0` Vibrato Crossing Plops (WSOLA & PSOLA):**
   - Feed a continuous `164.8 Hz` (`E3`) harmonic vocal tone through `PL_WsolaVoice` and `PL_PsolaVoice` (and `PL_PolyEngine` with `TransientBypass ON`) while modulating pitch factor sinusoidally `factor(t) = 1.0 + 0.015 * sin(2 * pi * 6.0 * t)` (`±26 cents` at `6 Hz`, crossing `1.000` 12×/sec, plus a second test `1.0 + 0.04 * sin(...)` crossing `1.02`!).
   - Measure `maxJump` (`max |y[n] - y[n-1]|`), `maxJumpRatio` (`maxJump / rms`), and high-frequency click energy (`> 6 kHz` energy ratio) during steady modulation — confirm visible click/plop spikes at the `1.0` and `1.02` crossings BEFORE the fix!

---

## Step 1 — Fix Stuck UI ComboBoxes After DAW State Restore (`src/PluginProcessor.cpp`, `tests/state_host_test.cpp`)

### 1.1 Exact Root Cause
- In `src/PluginProcessor.cpp:487–502` (`PluginProcessor::setStateInformation`), when loading the `PITCHLAB_STATE` binary blob:
  ```cpp
  if (auto* p = parameters.getParameter(d->id)) {
      const auto& range = p->getNormalisableRange();
      p->setValueNotifyingHost(range.convertTo0to1(st.param[i]));
  }
  ```
- Calling `setValueNotifyingHost()` **inside `setStateInformation()`** violates JUCE/VST3/LV2 host semantics: the host (e.g., Carla / DAW) is currently restoring state and may hold an older cached normalized value/range for Choice parameters whose choice count grew (`engineMotor`, `formantMode`, `pitchSource` — all non-automatable!). Host notifications during state restore trigger feedback loops or leave `APVTS` / `ValueTree` / `ComboBoxAttachment` fighting the host until the user manually moves the parameter from outside the plugin UI.

### 1.2 Required Changes
1. **Update APVTS silently via `ValueTree` (`src/PluginProcessor.cpp:487–503`):**
   - Instead of calling `p->setValueNotifyingHost(...)` in a loop during `setStateInformation()`:
     - Build a clean `juce::ValueTree newState(parameters.state.getType())` (or copy `parameters.copyState()`, stripping any stale children) and set each `PARAM` child `id = d->id`, `value = clamped denormalized st.param[i]` (clamped strictly to `[d->min, d->max]`, rounded to int for `CHOICE`/`INT`/`BOOL`).
     - Call `parameters.replaceState(newState);` — in JUCE 8 APVTS, `replaceState()` atomically updates the `ValueTree`, calls `setValue()` (NOT `setValueNotifyingHost()`!) on every `RangedAudioParameter`, and synchronously notifies all `APVTS::Listener`s and UI `ComboBoxAttachment`s / `SliderAttachment`s without fighting the host!
     - Keep `const PL_ParamBlock block = currentParamBlock(); pl_instance_resync(instance, &block);` right after.
     - Do **NOT** call `setValueNotifyingHost()` anywhere inside `setStateInformation()`!
   - Also inspect the Legacy XML fallback path (`lines 545–553`): ensure `xml` values for `PL_PARAM_CHOICE` / `PL_PARAM_INT` / `PL_PARAM_BOOL` / `PL_PARAM_FLOAT` are clamped cleanly to `[d->min, d->max]` before `parameters.replaceState(...)` so out-of-range legacy XML values can never corrupt a `ComboBoxAttachment`!
2. **Verify `tests/state_host_test.cpp` & add `H7`:**
   - Confirm existing `H1..H6` all pass unchanged!
   - Add **`H7`** in `tests/state_host_test.cpp`: instantiate a `PluginProcessor`, attach real `juce::ComboBox` + `AudioProcessorValueTreeState::ComboBoxAttachment` controls for `engineMotor`, `formantMode`, and `pitchSource`, call `setStateInformation()` with a saved `PITCHLAB_STATE` blob (e.g. `engineMotor = 2`, `formantMode = 1`, `pitchSource = 3`), pump the JUCE MessageManager (`MessageManager::getInstance()->runDispatchLoopUntil(20)` if needed), verify all 3 ComboBoxes display the exact loaded indices, AND then programmatically change each ComboBox (`setSelectedItemIndex(3)` / `setSelectedItemIndex(0)`) and assert both the APVTS parameter and `pl_instance` accept the new UI selection without snapping back!

---

## Step 2 — Eliminate Factor-`1.0` Plops / "Blubbern" & Hard PSOLA Anti-Aliasing Switch

### 2.1 `src/dsp/pl_wsola.c` — Remove Hard `factor == 1.0` Phase-Snap
- In `wsola_find_best_start()` (line 368):
  - **Change:**
    ```c
    if (v->fresh)
        return nom;
    ```
    (Remove `|| fabs(v->factorCur - 1.0) < PL_WSOLA_UNITY_EPS`!)
  - **Why this is mathematically exact:**
    - When `factorCur == 1.0` from startup (`wsola_test` W1): `prevGrainStart` is aligned so `nat = prevGrainStart + H == nom`, which is evaluated inside `[loD, hiD]` at `d = 0` with `score = 1.000` (and zero penalty `dn = 0`) → `bestStart == nom` → **identical `-60+ dB` transparent passthrough!**
    - When crossing `1.0` dynamically during vibrato (`0.998 ↔ 1.002`): `nat = prevGrainStart + H` stays **100 % phase-continuous** with the previous grain (`NCC = 1.0` at `nat`), so there is **ZERO phase jump and ZERO plop!**
    - Note: Verify that `nat - nom` lies inside `[loD, hiD]` (if `prevGrainStart` drifted near an edge of `W_search`, `nat` is still within `±W_search` since `nom` barely moves at `factor ≈ 1.0`; if `eT < 1e-10f` silence, returning `nom` is silent anyway).

### 2.2 `src/dsp/pl_psola.c` — Hysteresis for Unity Passthrough + Smooth Anti-Aliasing Ramp
1. **Eliminate `1.0` vibrato chatter (`pl_psola.c:742–758`):**
   - Currently `wantPass = (fabs(v->factorCur - 1.0) < 0.001) ? 1.0 : 0.0;` with `PL_PSOLA_PASS_TAU_MS = 2.0 ms`, toggling back and forth on every vibrato swing across `1.0`!
   - **Fix:** Add a simple `int unityHoldSamples;` counter to `PL_PsolaVoice` (reset to `0` in `reset()`):
     - Increment `unityHoldSamples += nSamples` ONLY when `fabs(v->factorTarget - 1.0) < 5.0e-4 && fabs(v->factorCur - 1.0) < 5.0e-4`; otherwise reset `unityHoldSamples = 0`.
     - Engage `wantPass = 1.0` ONLY once `unityHoldSamples >= (int)(0.040 * v->sampleRate)` (40 ms of steady unity — e.g., static `Pitch = 0.00 st`!), and exit `wantPass = 0.0` once `fabs(v->factorCur - 1.0) > 2.0e-3` (or `fabs(v->factorTarget - 1.0) > 2.0e-3`).
     - Increase `PL_PSOLA_PASS_TAU_MS` from `2.0` to `12.0` ms for a click-free crossfade when entering/leaving static unity.
     - **Check existing tests (`tests/psola_voice_test.c` S10/S11):** Verify S10 (static `factor = 1.0` transparency) and S11 (switch `1.0 <-> 1.5` click-free) both pass with huge margin!
2. **Smooth Anti-Aliasing transition (`pl_psola.c:726`):**
   - Currently `const float* srcRing = (f > 1.02) ? v->aaRing[ch] : v->inRing[ch];` switches hard without blending!
   - **Fix:** Compute smooth `aaMix` over `f ∈ [1.02, 1.08]` (exact same ramp already proven in `pl_wsola.c:516–520`!):
     - `f <= 1.02`: read `inRing` only (`aaMix = 0.0`)
     - `f >= 1.08`: read `aaRing` only (`aaMix = 1.0`)
     - `1.02 < f < 1.08`: blend `(1.0 - aaMix) * inSample + aaMix * aaSample`!

### 2.3 `src/dsp/pl_poly_engine.c` — Remove Hard `factor == 1.0` Gate on Transient Bypass
- Near line 1943, remove `&& fabsf(vo->factor - 1.0f) > 1.0e-3f` when applying `pl_transient_bypass`!
- At `factor == 1.0`, `voiceFrame` and `rawDelayed` are latency-aligned and identical, so removing this hard threshold eliminates any switching step around `factor == 1.0`.

---

## Step 3 — Fix Fast Melisma Vibrato Dropouts & G4 Overtone Octave Jumps (`src/analysis/pl_pitch_detect.c`)

### 3.1 Fix `G4` Overtone Octave Jumps (`pl_analyse_window`, lines 678–759)
1. **Restrict bass subharmonic pull (`2*tau0`, `3*tau0`, lines 686–722):**
   - This rule was designed for low E-Bass strings with weak fundamentals (`< 100 Hz`), NOT `G4 = 392 Hz` vocals!
   - Add a frequency bound: only consider subharmonic candidate `tauM` when its frequency `d->fsDec / (double)tauM <= 160.0` (i.e., `tauM >= (int)(d->fsDec / 160.0)`), so vocals above `160 Hz` are NEVER falsely pulled down an octave by overtone timbre shifts!
2. **Fix over-aggressive reverse `tau0 / 2` check (`lines 732–758`):**
   - Currently `minValH < 0.65` with `if (!(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH)) tau0 = tauH;` forces a `392 Hz` (`G4`) tone with `cm0 = 0.09` **up an octave to `784 Hz`** even when `784 Hz` only has `cmH = 0.25` (much worse than `392 Hz`!)!
   - **Fix:**
     - Restrict the `tau0 / 2` bass-halving guard strictly to low bass candidates where tail-halving (`55 -> 27.5 Hz`) occurs: **`d->fsDec / (double)tau0 < 100.0`** (i.e. `tau0 > (int)(d->fsDec / 100.0)`).
     - AND tighten the half-period acceptance condition so `tauH` MUST actually be a clean periodic valley (`cmH < thr * 1.5` and `cmH < 0.25`, instead of `< 0.65`!), and ONLY replace `tau0` with `tauH` when `!(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH)` AND `cmH <= cm0Cur * 2.5` (never throw away a clean fundamental for a dirty half-period!).
   - Verify on `datasets/Nicolas G4 Many Overtones.wav` (target: `0` octave jumps up or down!) AND on `datasets/Bass A1.wav` / `Bass B0.wav` / `Bass E1.wav` / `bass_tracking_test` BT9 (target: `0` `27.5 Hz` tail halvings!).

### 3.2 Fix Fast Melisma Vibrato `unvoiced` Dropouts (`pl_analyse_frame` / `pl_pitch_detect_prepare`)
1. **Preallocated Adaptive Ultra-Short Window (`N_ultra = 256` @ 12 kHz = `21.3 ms`):**
   - Preallocate `void* fftUltra` (`nfftUltra = 512`, `winUltra = 256`, `tauMaxUltra = floor(fsDec / 120.0)` ≈ 100) in `pl_pitch_detect_prepare()` and free in `pl_pitch_detect_destroy()` (ZERO RT allocations!).
   - In `pl_analyse_frame()`:
     - Normal path runs `pl_analyse_window` with `d->win` (`512` = `42.7 ms`) exactly as before (bit-identical on clean steady notes!).
     - **ONLY when `!shortOK`** (the 42.7 ms window dropped below `gate`) **AND** the signal is clearly active (`rmsShort >= 2.0 * (double)d->rmsGate`) **AND** either the previous tracked pitch was `>= 140 Hz` (`d->prevVoiced && d->stableValid && d->stableF0 >= 140.0`) OR `lo >= 140.0`:
       - Run `pl_analyse_window` on the latest `256 + tauMaxUltra + 2` samples of `d->work` (`win = 256` = `21.3 ms`, `tauMinShortEff .. tauMaxUltra`)!
       - Because `21.3 ms` is half as long, fast Arabic melisma vibrato (`6–8 Hz`, `±2–3 st`) sweeps only half as far across the window, keeping `cmndf` low and `confidence` high!
       - Accept `(f0U, cU, rU)` as `shortOK` when `cU >= gate` (or `cU >= gate - 0.12` when continuing an already-voiced loud note with `rmsShort >= 0.4 * d->rmsSlow`, providing clean hysteresis against brief 1–2 frame vibrato slope dips without letting unvoiced consonants trigger new voiced onsets!).
2. **Verify on `datasets/Nicolas Melisma.wav` + ALL existing tests:**
   - Confirm false `unvoiced` dropouts on `Nicolas Melisma.wav` drop dramatically (target: `>= 97–99 %` voiced continuity during active melisma, `0` audible glitches!) while `detection_test` (`D1–D5`), `deep_pitch_test`, `bass_tracking_test`, and `Nicolas Vocal Riff.wav` consonants remain cleanly detected!

---

## Step 4 — Regression Tests, Post-Change Benchmark, Full QA & Commits

1. **Add Automated Synthetic Regression Tests:**
   - In `tests/package_d_test.c` (append `D6`, `D7`, `D8` — 100 % synthetic, Label `core`, RT-Guard = 0):
     - **`D6` — Factor-`1.0` & `1.02` Vibrato Crossing Smoothness:** Modulate `factor(t) = 1.0 + 0.03 * sin(2*pi*6*t)` (`±50 cents`, crossing `1.000` and `1.020` 12×/sec) on a continuous `164.8 Hz` (`E3`) harmonic voice through **WSOLA** and **PSOLA** (`PL_PolyEngine` with `TransientBypass ON`): assert finite, low `maxJump` (`< 0.18` on `0.30` amp signal — no plops/clicks!), and `0` RT-Guard violations.
     - **`D7` — Fast Wide Melisma Vibrato Continuity:** Synthesize a `2.0 s` continuous vocal tone sweeping `260 Hz ± 2.5 semitones` at `7 Hz` (constant amplitude `0.25`) through `PL_PitchDetector` (`pitchMin = 70 Hz`, default `gate = 0.70`): assert `>= 98 %` voiced continuity after initial 60 ms onset and `0` mid-vibrato unvoiced dropouts!
     - **`D8` — `G4` (`392 Hz`) Shifting Overtones Octave Stability:** Synthesize a `2.0 s` `392 Hz` vocal tone whose 2nd harmonic (`784 Hz`) sweeps smoothly from `0.4×` to `2.2×` fundamental amplitude and 3rd harmonic (`1176 Hz`) from `0.2×` to `1.0×` through `PL_PitchDetector` (`pitchMin = 70 Hz`): assert `0` octave-up (`> 550 Hz`) and `0` octave-down (`< 270 Hz`) frames and `>= 98 %` frames within `392 Hz ± 1 st`!
   - In `tests/state_host_test.cpp`: add **`H7`** testing `setStateInformation()` with `PITCHLAB_STATE` blob + live `ComboBoxAttachment` (`engineMotor`, `formantMode`, `pitchSource`) + subsequent UI change acceptance!
2. **Re-run `tmp/pkg_d1_bench.c` (same exact benchmark from Step 0!)** on `Nicolas Melisma.wav`, `Nicolas G4 Many Overtones.wav`, existing bass/vocal WAVs, and factor-`1.0` vibrato sweep — record the complete **Before vs. After** table!
3. **Run full verification suite:**
   - `make test` (`NN=0`) and `make testnn` (`NN=1`) — verify `state_host`, `detection`, `deep_pitch`, `bass_tracking`, `psola_voice`, `wsola`, `package_d`, `package_c`, `params`, `ab_null`, `offline_render`, `instance_render` all **PASS**!
   - Core-only build (`-DPL_WITH_JUCE=OFF -L core`).
   - Full plugin builds: `make` (`NN=0`) AND `make buildnn` (`NN=1`) — VST3, LV2, Standalone all green!
   - Sanitizers: **ASan/UBSan** on `detection`, `deep_pitch`, `bass_tracking`, `psola_voice`, `wsola`, `package_d`, `package_c`, `poly`; **TSan** on `package_d`, `wsola`, `detection`, `instance`.
4. **Update Documentation & Local Commits:**
   - Update `docs/STATUS.md` (add concise Package D.1 section with Before/After numbers on `Nicolas Melisma.wav`, `Nicolas G4 Many Overtones.wav`, bass WAVs, factor-`1.0` sweep, and `H7` state test).
   - Update `docs/DSP_AUDIT_2026-11-26.md` (note D.1 completed on `feat/package-d-wsola-transient-bypass`).
   - Clean local commits on `feat/package-d-wsola-transient-bypass` (NO `git push`!, `./datasets/` untouched, `tmp/` untracked).

---

## Success Criteria Checklist

- [ ] Step 0 baseline measured on `Nicolas Melisma.wav`, `Nicolas G4 Many Overtones.wav`, existing bass WAVs, and factor-`1.0` sweep BEFORE any `src/` edit.
- [ ] `setStateInformation()` updates APVTS silently via `ValueTree` (zero `setValueNotifyingHost()` during restore); `state_host` `H1–H7` PASS.
- [ ] WSOLA & PSOLA cross `factor = 1.0` and `1.02` during live vibrato with zero phase-jump plops or blubbering, while static `factor = 1.0` stays transparent (`wsola` W1 & `psola_voice` S10/S11 PASS).
- [ ] `datasets/Nicolas Melisma.wav` voiced continuity rises dramatically with no audible mid-vibrato unvoiced gaps (`D7 >= 98 %` synthetic).
- [ ] `datasets/Nicolas G4 Many Overtones.wav` has zero false octave jumps up or down (`D8 = 0` octave jumps synthetic), with zero regressions on `Bass B0`/`E1`/`A1` (`BT9` PASS).
- [ ] `ab_null`, `offline_render`, `instance_render`, `params` remain 100 % bit-identical (zero golden changes); `pl_rt_guard = 0`; ASan/UBSan & TSan clean; `make` & `make buildnn` green; `datasets/` untouched; nothing pushed.
