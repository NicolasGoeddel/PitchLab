# Plan WP-105: Targeted DSP Architecture & Code Cleanup (100 % Sound- & Bit-Identical)

**Branch:** `feat/package-wp105-dsp-refactoring` (branch off `main` AFTER `WP-104` is merged so the baseline is 105/105 green)
**Dependencies:** `main` (post-`WP-104`), `src/dsp/pl_poly_engine.c`, `src/dsp/pl_lpc.c`, `src/dsp/pl_lpc.h`, `src/core/pl_instance.c`
**Host Parameters:** **0 new parameters** (`82` unchanged).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Strict Sound-Neutrality Contract:** **ZERO DSP behavior change.** Every single constant, time constant, filter coefficient, threshold, and audio sample MUST remain **100 % bit-identical** (`ab_null`, `offline_render.txt`, `instance_render.txt`, `latency_matrix.txt`, `params_golden.txt`, `router` R3, and all 105 Core tests MUST pass with zero changes to test expectations or baselines).

---

## 0. Scope & Non-Goals

This is a **surgical, strictly behavior-preserving refactoring** of the three largest DSP/core files (`pl_poly_engine.c` ~4,151L, `pl_lpc.c` ~2,730L, `pl_instance.c` ~4,224L).

**Explicit Non-Goals (DO NOT TOUCH in WP-105):**
- **Do NOT alter any DSP constant, time constant, threshold, or smoothing curve.**
- **Do NOT fix the `snapNextEst` attack-sweep behavior in `pl_lpc.c`** (reserved for the dedicated next feature WP in `OPEN_TOPICS.md` §3 #2).
- **Do NOT change `pl_instance_state_save()` / `pl_instance_state_load()`** (`pitchSource` range `0..3` / `> 5u` is a separate tracked finding; leave untouched in this bit-identical cleanup).
- **Do NOT delete `src/core/pl_factor_source.*`, `src/core/pl_factor_chain.*`, or `src/midi/pl_factor_resolver.*`** — they have standalone unit tests (`factor_source`, `factor_chain`, `factor_resolver`). Only remove their dead, unread invocation inside `pl_instance.c`.
- **Do NOT touch `hosts/dpf/` or `src/gui/`** (DPF UI split is `WP-106`).
- **Keep pure C11 layer rules** (`core_include_hygiene` MUST pass; zero allocations/locks in audio path).

---

## 1. Stage 1: `src/dsp/pl_poly_engine.c` (~4,151L -> ~3,400L)

### 1.1 Deduplicate the 4× LPC Priming / Blend / Remove-Gain State Machine (~680 lines removed)

Currently `pl_poly_engine_process()` contains **4 nearly identical 220–247-line copies** of the LPC warm-up, direct-path pause/wake, crossfade ramp (`bramp`), and `useRemove` gain state machine:
- PSOLA: L2994–3240 (247 lines)
- PSYNC: L3241–3475 (235 lines)
- WSOLA: L3476–3696 (221 lines)
- MULTIRES: L3697–3918 (222 lines)

**Unification Design (100 % identical execution order and floating-point arithmetic):**
1. Define a tiny file-static operations struct:
   ```c
   typedef struct {
       void* directHandle;
       void* lpcHandle;
       int   nominalLatency;
       void (*reset)(void* h, float frameF);
       void (*processDirect)(void* h, const float* in, float* out,
                             float frameF, float period);
       void (*processLpc)(void* h, const float* resid, const float* refIn,
                          float* out, float frameF, float period);
   } PL_PolyMotorOps;
   ```
2. Implement 4 small static adapter triples (`motor_psola_*`, `motor_psync_*`, `motor_wsola_*`, `motor_multires_*`):
   - **PSOLA & PSYNC**: `processDirect` and `processLpc` call `*_set_period(h, period)`, `*_set_factor(h, frameF)`, `*_process(...)`.
   - **WSOLA (CRITICAL!)**: `processDirect` calls `pl_wsola_voice_set_factor` + `pl_wsola_voice_process`; **`processLpc` MUST call `pl_wsola_voice_process_with_ref(h, resPin, refIn, resPout, 1, PL_POLY_FRAME_SIZE)`** (passing `vIn` as correlation reference!).
   - **MULTIRES**: ignores `period`, calls `pl_multires_voice_set_factor` + `pl_multires_voice_process`.
   - `nominalLatency`: reuse existing `poly_motor_delay(eng)` (or motor-specific nominal latency — verify they match identically for all 4 motors!).
3. Extract **ONE** `static void poly_process_voice_lpc_motor(PL_PolyEngine* eng, PL_Voice* vo, const PL_PolyMotorOps* ops, const float* vIn, float frameF, float period)`:
   - Contains the exact single state machine (step 1: `modeActive`/`needLpc`/`pl_lpc_analyze`, step 2: `directRun`/wake-reset/`processDirect`, step 3: `formantWarm`/`directWarm`/`bramp`, step 4: `lpcRun`/wake-reset/`processLpc`/`pl_lpc_synthesize`/`useRemove`/`warmInRms`/`warmPathRms`, step 5: sample blend into `eng->voiceFrame[0]`).
   - Includes the `else` fallback when `vo->lpc == NULL || ops->lpcHandle == NULL` (runs `ops->processDirect` directly).
   - Remove the dead `(void)vo->warmInRms; (void)vo->warmPathRms;` lines from the old PSOLA/PSYNC branches.
   - Remove the no-op `pl_lpc_set_level_hold((PL_Lpc*)vo->lpc, 0);` call (see §2.2).

### 1.2 Decompose `pl_poly_engine_process()` (~1,738L -> ~150L orchestrator + 6 cohesive static helpers)
Split the remaining body of `pl_poly_engine_process()` into readable, single-purpose static helpers (keeping exact call order and arithmetic):
1. `poly_prepare_block_swell(PL_PolyEngine* eng, ...)` (L2277–2299)
2. `poly_update_block_counters(PL_PolyEngine* eng, int nSamples)` (L2317–2331)
3. `poly_step_block_humanize(PL_PolyEngine* eng, int nSamples)` (L2350–2407)
4. `poly_track_voice_factors(PL_PolyEngine* eng, ...)` (L2415–2544)
5. `poly_mix_sample_agc_swell(...)` (L2654–2812)
6. `poly_process_frame(PL_PolyEngine* eng, ...)` (L2818–3953: Beatbox/TB + X-Ray telemetry + shared LPC + per-voice motor dispatch + `prevFramePeak`)

### 1.3 Dead-Code Cleanup in `pl_poly_engine.c`
- Remove unused macros `PL_LIMIT_DB` (L51) and `PL_SQRT2` (L52).
- Remove unused local `float inSq = 0.0f;` (L2570) and `(void)inSq;` (L2781).
- Update stale comment at L112 referencing removed `pl_lpc_match_level`.

---

## 2. Stage 2: `src/dsp/pl_lpc.c` & `src/dsp/pl_lpc.h`

### 2.1 Consolidate & Document Central DSP Constants / Protection Layers
Create one clearly structured, well-commented **"DSP Constants & Protection Layers"** section near the top of `src/dsp/pl_lpc.c` (preserving EVERY numerical value identically — zero rounding changes!):
1. Analysis & Levinson stability (`PL_LPC_WNC`, `PL_LPC_EPS`, `PL_LPC_MAX_COEF`, reflection clamp `0.999`, min energy `1e-9`)
2. Cepstrum LPC (`PL_LPC_CEPS_*`, first-harmonic floor `60 Hz` / `0.04`, shelf floor `1e-4`)
3. Reflection smoothing & onset boost (`PL_LPC_KSMOOTH_*`, `PL_LPC_ONSET_BOOST_SEC`, `-55/-50 dBFS`, onset `0.004` / `3.5x`)
4. Adaptive symmetric + high-f0 BWE (`PL_LPC_BWE_BASE/MIN`, `f0 > 220 Hz`, WP-104 `0.05..0.19` ramp, `3 ms` down / `20 ms` up)
5. Formant Depth mix curve (`PL_LPC_MIX_CURVE_ALPHA = 0.025`, `20 ms` smooth)
6. SpecWarp512 (`PL_LPC_WARP_FFT_N`, floor `1e-6`, clamp `0.992`, gain `[0.35, 2.5]`, `25 ms` EMA, `bweGain [0.15, 4.0]`)
7. Formant-Shift FIR (`PL_LPC_IR_TAPS = 512`, `32`-tap Hann tail, `alpha [0.25, 4.0]`)
8. Tracking High-Pass (`PL_LPC_TRACK_RATIO = 0.85`, soft blend `|log2(f)| in [0.015, 0.060]`, `20 ms` blend, `2%` hysteresis)
9. Level Regulator & `burstGain` Limiter (quiet hysteresis `0.006/0.0005`, steep-edge `2.2x/0.45x`, cold-start `250 ms`, `40/100 ms` tau, `2.0x` burst ceiling with WP-104 `15 ms` `rmsInBurst`, `8`-sample drop ramp, `12 ms` recovery)
10. Formant NN (`9 ms / 35 ms` voiced blend, `gRatio [0.15, 3.0]`)

### 2.2 Remove Dead Fields, Unused Macros & Legacy API
First verify with `grep` across `src/`, `tests/`, `hosts/` that zero external callers exist before removing each item:
- Remove unused macro `PL_LPC_TRACK_OFF_LOG2` (L98).
- Remove write-only `aPrev` array from `PL_Lpc` (L323) and `PL_LpcShared` (L509) and its `memcpy` writes.
- Remove unused local `boostSamples` and unused parameter `blockRms` in `lpc_smooth_reflection()` (L584–609). *(Keep `*snapNextEst = 0;` untouched — reserved for the next WP!)*
- Remove unused `pl_lpc_match_level()` (declaration in `pl_lpc.h` L370, definition in `pl_lpc.c` L1567–1596).
- Remove unused `pl_lpc_set_level_hold()` / `l->levelHold` (only ever passed `0`, never `1` anywhere in repo — check `grep -rn pl_lpc_set_level_hold` first!).

### 2.3 Deduplicate Internal Helpers & Structure `pl_lpc_synthesize()`
Extract clean, bit-identical static helpers for repeated logic:
1. `lpc_fill_hamming(double* dst, int n)` (shared by `pl_lpc_shared_prepare` and `pl_lpc_prepare`).
2. `lpc_ceps_build_preemph_lut(PL_LpcCepsWork* w, double sr)` (shared by `lpc_ceps_create` and `lpc_ceps_update_sr`).
3. `lpc_compute_autocorr(...)` (shared by `lpc_autocorrelation` and `lpc_shared_autocorrelation`).
4. `lpc_sync_history_cursor(const long long* histTime, int histPos, int* cursor, long long want)` (shared by `lpc_sync_coefs` and `lpc_sync_coefs_shared`).
5. `lpc_damp_coefs(const double* aIn, double* aOut, int order, double gkBase)` (replaces 5 identical `gk *= gkBase` loops).
6. `lpc_update_input_rms(...)` (shared by `pl_lpc_shared_process` and `pl_lpc_analyze` unshared branch — includes WP-104's `rmsInBurst`).
7. `lpc_apply_nn_coefs(...)` (deduplicates shared vs unshared `#if PL_ENABLE_FORMANT_NN` block in `pl_lpc_synthesize`).
8. Break `pl_lpc_synthesize()` (~422 lines) into 4 logical static helpers: coefficient/NN/warp/IR prep, Pass 1 filtering, gain/burst regulation, and Pass 2 ramped scaling.

---

## 3. Stage 3: `src/core/pl_instance.c` (~4,224L)

### 3.1 Remove Dead Pre-WP-46 Mono Factor Pipeline from Audio Thread
Verify with `grep` that `activeValue` is never read anywhere in `src/core/pl_instance.c`:
- Remove dead struct members `srcFree`, `srcInput2`, `srcMidi`, `srcFixed`, `activeSource`, `activeValue`, `factorChain`, `resolver` from `struct PL_Instance` (L95–112) and their create/destroy/reset calls.
- Remove dead `select_factor_source()` (L1897–1909) and `update_factor_value()` (L1919–1946) calls from `pl_instance_process()` (L2520–2521).
- Simplify `mode_uses_poly_engine()` / `active_is_poly()` (always `1` for all 7 modes since WP-46) and clean up unreachable branch in `pl_instance_pending_channels()` (L3786–3789).
- *(Do NOT delete the standalone `pl_factor_source.c`, `pl_factor_chain.c`, `pl_factor_resolver.c` files or their headers/tests! Also keep `#include "pl_factor_resolver.h"` / `pl_factor_source.h` in `pl_instance.h` because `PL_MidiInEvent` and `PL_AnalysisFrame` are part of the public header contract.)*

### 3.2 Deduplicate Repeated Logic
1. `instance_forward_midi_expr(...)` — replaces 5 verbatim copies of the `MOD_WHEEL` / `CHANNEL_PRESSURE` / `POLY_AFTERTOUCH` forwarding loop (`freeMode`, `refPolyMode`, `harmonyChordMode`, `harmonyScaleMode`, `fixedStackMode`).
2. `instance_apply_harmony_grid(...)` — unifies ~120 lines duplicated between `harmonyChordMode` (L2850–3036) and `harmonyScaleMode` (L3037–3187).
3. `instance_clear_poly_keys(PL_Instance* s)` — replaces 4 copies of clearing `polyKeyDown[128]` / `polySustained[128]`.
4. `instance_run_poly_segment(...)` — replaces 2 copies of segment pointer setup in MIDI Poly/Mono.
5. `instance_reset_ui_humanize_atomics(PL_Instance* s)` — replaces 3 identical atomic reset loops (`create`, `prepare`, `process`).
6. Remove the redundant duplicate `apply_all_parameters()` / manual pre-sweep duplication in `pl_instance_prepare()` (verify `prepare` still applies every parameter identically before/after `apply_requests()`!).

### 3.3 Decompose `pl_instance_process()` (1,451L -> orchestrator + cohesive static helpers)
Split `pl_instance_process()` cleanly into:
1. `instance_select_in_events` (overflow prioritization + UI MIDI-In monitor)
2. `instance_run_detection` (Det1, Det2, RefTrack, `frame` fill, MIDI-Out/Delay push)
3. `instance_handle_mode_transitions` (Unison ceiling, Chord/Stack/Harmony/Free/MonoStack transitions)
4. Per-mode helpers (`_free`, `_ref`, `_harmony`, `_fixed_stack`, `_midi_poly_mono`)
5. `instance_emit_midi_out_and_panic`
6. `instance_publish_ui_telemetry`

---

## 4. Verification Gate (Definition of Done)

1. **Zero compiler warnings** on Core (`build-core`, `-DPL_WITH_JUCE=OFF`) and DPF (`make dpf`, `-DPL_ENABLE_FORMANT_NN=ON`).
2. **105/105 Core Tests PASS:** `ctest --test-dir build-core -L core --output-on-failure` -> **105/105 PASS**.
3. **100 % Bit-Identity Check:**
   - `ab_null`, `latency_matrix`, `offline_render`, `instance_render`, `router` (R3), `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `core_include_hygiene`, `ui_param_coverage.py` (82/82) -> **ALL PASS**.
   - `git diff -- tests/baseline/` MUST be empty.
4. **DPF + Formant NN + Sanitizers:**
   - `make dpf` + `dpf_adapter`, `dpf_presets`, `dpf_viz`, `formant_nn` (under ASan/UBSan) -> **ALL PASS**.
   - ASan/UBSan and TSan on `poly_portamento`, `voice_unison`, `harmony_test`, `psync_mod`, `package_d`, `staccato_dynamics`, `lpc_cepstrum` -> **0 errors / 0 leaks / 0 new data races**.
