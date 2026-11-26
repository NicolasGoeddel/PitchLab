# Implementation Plan — Package A: Realtime Performance & 128-Sample Stability

- **Branch:** `perf/package-a-psync-realtime`
- **Target Use Case:** Pitch-Sync FFT (`PL_VOICE_MOTOR_PSYNC`) with Formant Preservation (`bewahren` / `bewahren (NN)`) and 4–8 active voices during multi-octave pitch glides on PipeWire at **48 kHz / 128-sample buffers** (2666.67 µs deadline) with **zero xruns**.
- **Reference Audit:** `docs/DSP_AUDIT_2026-11-26.md`
- **Mandatory Rules:** Follow `AGENTS.md` strictly:
  - **Measure first, then change** (Step 0 baseline benchmark BEFORE editing any DSP code).
  - **Scope is scope:** Implement ONLY Package A items listed below. Do NOT touch E-Bass pitch detection thresholds, PSOLA 60 Hz limit (Package B), NN formant filter wiring, or PSOLA/PSYNC reported latency (Package C).
  - **Realtime rules:** Zero allocations, zero locks, zero logs, zero file I/O in the audio thread.
  - **Layering rules:** `src/core`, `src/dsp`, `src/analysis`, `src/midi` must remain pure C11 without JUCE/C++ includes (`core_include_hygiene` must stay green).
  - **Compiler flags:** No `-march=native`, no `-ffast-math`.
  - **Test gates:** `ab_null` MUST remain bit-identical (do NOT alter `pl_fft_forward`/`pl_fft_backward` or `sparta_pitch_shift.c`'s FFT behavior). Never relax T2 (14–16 kHz, 1.2554 dB).
  - **No `git push`** without explicit user approval. If any golden/baseline file changes, report the exact file and delta explicitly before committing.

---

## Success Criteria

1. **Performance (48 kHz, Stereo, Block 128, 2667 µs budget):**
   - Pitch-Sync FFT + Formant Preserve, **4 voices**, multi-octave pitch glide (65 Hz ↔ 660 Hz): mean < 35 % of budget (< 930 µs), max < 80 % of budget (< 2130 µs), **0 deadline misses**.
   - Pitch-Sync FFT + Formant Preserve, **8 voices**, multi-octave pitch glide: dramatic reduction vs. baseline (target > 4× faster mean and > 6× lower peak).
   - Pitch detector (`pl_pitch_detect`) on 55 Hz bass signal at Block 128: max callback spike < 150 µs (down from ~500–1500 µs).
2. **Audio Quality & Determinism:**
   - All existing `ctest` suites green (`make test` and `make testnn`), including `ab_null` (bit-identical), `psync` (P1–P13), `psola_formant_switch`, `poly`, `mixer`, `detection`, `deep_pitch`, `load_profile`, `rt_guard`, `core_include_hygiene`, `ui_param_coverage`, `parameters_doc_up_to_date`.
   - New unit tests added for every new C module/API (`rfft` and bidirectional PSYNC formant switch).
   - ASan/UBSan and TSan (including `PL_RACE_STRESS=1` on `param_race`) clean with 0 errors and 0 data races.
   - Both `make` (Release) and `make buildnn` (Release with `PL_ENABLE_FORMANT_NN=ON`) build cleanly.

---

## Step 0 — Baseline Measurement (BEFORE any code changes)

Create a disposable benchmark program in `tmp/perf_pkg_a_bench.c` (do NOT commit `tmp/` files; per `AGENTS.md`, `tmp/` is gitignored throwaway material).

Compile it against `pl_core` (Release `-O3`) using a fast core-only build:

```sh
cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=OFF
cmake --build build-core --parallel
cc -O3 -std=c11 -Isrc/core -Isrc/dsp -Isrc/analysis -Isrc/midi \
  tmp/perf_pkg_a_bench.c \
  build-core/libpl_instance.a build-core/libpl_engine.a build-core/libpl_midi.a \
  build-core/libpl_analysis.a build-core/libpl_dsp.a build-core/libpl_params.a \
  -lm -o tmp/perf_pkg_a_bench
./tmp/perf_pkg_a_bench
```

*(Note: After Step 5 extracts `pl_fft` into its own static library, append `build-core/libpl_fft.a` before `-lm` when re-running the benchmark in Step 6.)*

Measure `CLOCK_MONOTONIC` per-block processing times (mean µs, p99 µs, max µs, % of deadline, deadline miss count) over 3 seconds of audio (after 1 s warmup) at 48 kHz Stereo for:

| Scenario | Motor | Formant | Voices | Block | Input Signal |
|---|---|---|---:|---:|---|
| S1 | Pitch-Sync FFT | `bewahren` | 4 | 128 | Harmonic voice gliding 65 Hz → 660 Hz → 65 Hz |
| S2 | Pitch-Sync FFT | `bewahren` | 4 | 256 | Harmonic voice gliding 65 Hz → 660 Hz → 65 Hz |
| S3 | Pitch-Sync FFT | `bewahren` | 8 | 128 | Harmonic voice gliding 65 Hz → 660 Hz → 65 Hz |
| S4 | Pitch-Sync FFT | `aus` | 4 | 128 | Harmonic voice gliding 65 Hz → 660 Hz → 65 Hz |
| S5 | PSOLA | `bewahren` | 8 | 128 | Harmonic voice 137 Hz |
| S6 | Phase Vocoder (4096/4) | `aus` | 8 | 128 | Harmonic voice 137 Hz |
| S7 | `pl_pitch_detect` standalone | — | — | 128 | 55 Hz bass sawtooth (forces long YIN path) |

Save the exact BEFORE numbers so they can be compared table-for-table in Step 6 (`docs/STATUS.md`).

---

## Step 1 — True Mono-Internal Voice Engines (Eliminate 2× Stereo Duplication)

### Background
PitchLab is explicitly mono-internal (`README.md`: `in[0]` is duplicated onto `inFIFO[0]` and `inFIFO[1]`). Currently, every per-voice engine and `PL_LpcShared` is allocated and run with `nChannels = 2` on stereo tracks, computing identical audio twice before stereo allpass decorrelation and Equal-Power panning happen in `pl_voice_pool_voice_sample()`. Worse, `pl_lpc_shared_process()` runs `kCur` smoothing twice per update when `nChannels == 2`.

### Exact Changes
1. **`src/dsp/pl_voice_pool.c` (`pl_voice_pool_prepare`):**
   - Keep `pool->nChannels = nChannels` (1 or 2) for stereo panning (`panGain[0..1]`), stereo allpass state (`apX1[0..1]`, `apY1[0..1]`), and `PL_Mix`.
   - Create/prepare ALL mono-internal DSP components with **`1` channel** instead of `nChannels`:
     - `pool->lpcShared = pl_lpc_shared_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE);`
     - `sparta_pitchShift_create(&vo->engine, 1, pool->fftSize, pool->osamp, (float)pool->sampleRate);`
     - `vo->psync = pl_psync_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE, pool->psyncWindowMs);`
     - `vo->psyncLpc = pl_psync_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE, pool->psyncWindowMs);`
     - `vo->psola = pl_psola_voice_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE);`
     - `vo->psolaLpc = pl_psola_voice_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE);`
     - `vo->lpc = pl_lpc_create(1, pool->sampleRate, PL_POLY_FRAME_SIZE);`
2. **`src/dsp/pl_poly_engine.c` (`pl_poly_engine_process`):**
   - Keep the in-place raw input snapshot intact (`raw[0]`, `inValid`), and write mono `inFIFO[0][eng->fifoIdx] = raw[0]` (if `inValid & 1u`, else fallback if only `ch == 1` was valid — preserve exact behavior when `in[0] != NULL`).
   - In the sample output summation loop (around line 988):
     Pass `vo->outFIFO[0][eng->fifoIdx]` (mono voice output) into `pl_voice_pool_voice_sample(eng->pool, v, ch, vo->outFIFO[0][eng->fifoIdx])` for each output channel `ch = 0..nCh-1`.
   - In the 128-sample frame block (around lines 1070–1674):
     - Call `pl_lpc_shared_process(lpcShared, sin, 1, PL_POLY_FRAME_SIZE)` with `sin[0] = eng->inFIFO[0]` and `nChannels = 1`.
     - In PSOLA, PSYNC, and Phase Vocoder branches: pass `1` channel everywhere (`pin[0] = eng->inFIFO[0]`, `pout[0] = eng->voiceFrame[0]`, `lpcIn[0] = eng->inFIFO[0]`, `resid[0] = vo->lpcResid[0]`, `resPin[0] = vo->lpcResid[0]`, `resPout[0] = vo->lpcOut[0]`, `synIn[0] = vo->lpcOut[0]`, `synOut[0] = vo->lpcResid[0]`, `sparta_pitchShift_apply(vo->engine, vo->factor, PL_POLY_FRAME_SIZE, eng->inFIFO[0], eng->voiceFrame[0])`).
     - Copy only channel 0 into `vo->outFIFO[0]`: `memcpy(vo->outFIFO[0], eng->voiceFrame[0], PL_POLY_FRAME_SIZE * sizeof(float));` (also zero `vo->outFIFO[1]` or keep `vo->outFIFO` mono-only in `pl_voice_pool.h` if nothing else reads `outFIFO[1]` — check all references to `outFIFO` across `src/` and `tests/` first!).
   - Verify `pl_mix` still receives `nChannels` (1 or 2) and outputs proper stereo dry + panned stereo wet!

### Verification for Step 1
- Build and run `ctest --test-dir build-test --output-on-failure`.
- Verify `ab_null`, `offline_render`, `instance_render`, `poly`, `mixer`, `unified_mode`, `psync`, `psola_formant_switch`, `lpc_shared` are ALL green.
- Check carefully: if any stereo LPC test shows a minor difference because `lpc_shared` previously smoothed `kCur` twice per update on stereo, document it clearly; Phase Vocoder / `ab_null` / `offline_render` / `instance_render` MUST remain 100 % bit-identical.

---

## Step 2 — Real-to-Complex FFT (`pl_rfft_*`) + `pl_psync.c` Hot-Loop & Hysteresis Fix

### 2a. Add `pl_rfft_*` API in `src/dsp/pl_fft.h` and `src/dsp/pl_fft.c`
- **CRITICAL:** Do NOT modify the behavior of existing `pl_fft_create/destroy/forward/backward` so `ab_null` remains bit-identical.
- Add real-to-complex FFT functions backed by vendored `third_party/kissfft/kiss_fftr.h` (already compiled in `CMakeLists.txt` via `third_party/kissfft/kiss_fftr.c`):
  ```c
  int  pl_rfft_create(void** h, int N);
  void pl_rfft_destroy(void** h);
  void pl_rfft_forward(void* h, const float* td, float_complex* fd);
  void pl_rfft_backward(void* h, const float_complex* fd, float* td);
  ```
- Requirements:
  - `N` must be even and `>= 2`.
  - `pl_rfft_forward`: takes `N` real floats, writes `N/2 + 1` complex bins (unnormalized, matching `kiss_fftr`).
  - `pl_rfft_backward`: takes `N/2 + 1` complex bins, writes `N` real floats scaled by `1.0f / (float)N` (matching `pl_fft_backward` normalization).
  - Verify `sizeof(kiss_fft_cpx) == sizeof(float_complex)` and `sizeof(kiss_fft_scalar) == sizeof(float)` with `_Static_assert`.
- Add unit test `tests/rfft_test.c` + register in `tests/CMakeLists.txt` (Label `core`, with `pl_add_rt_guard`):
  - Test roundtrip `rfft_forward` → `rfft_backward` for N = 64, 128, 256, 512, 1024, 2048, 4096 (max error < 1e-5).
  - Test numerical agreement between `pl_rfft_forward` and `pl_fft_forward` on a multi-tone real signal (bins `0..N/2`, max error < 1e-4).
  - Test RT-Guard: 0 allocations during `forward`/`backward`.

### 2b. Switch `src/dsp/pl_psync.c` to `pl_rfft_*`
- Replace `pl_fft_create/destroy/forward/backward` in `pl_psync.c` with `pl_rfft_*`.
- Change `p->td` from `float_complex*` (`Nfft`) to `float*` (`Nfft`).
- Change `p->fd` and `p->syn` from `Nfft` complex elements to `Nfft / 2 + 1` complex elements.
- Remove the Hermitian symmetry loop (`for (k = 1; k < half; ++k) p->syn[Ncur - k] = ...`) — `kiss_fftri` expects only `0..half`! Keep DC (`syn[0]`) and Nyquist (`syn[half]`) imaginary parts zeroed (`cmplxf(crealf(...), 0.0f)`).

### 2c. Optimize `psync_run_frame()` Hot Loops in `src/dsp/pl_psync.c`
1. **Eliminate per-sample `cos()` in Hann window:**
   - Replace `0.5f - 0.5f * (float)cos(2.0 * PL_PSYNC_PI * (double)i / (double)L)` with a double-precision 2-mul Chebyshev/oscillator recurrence initialized once per frame:
     ```c
     const double dth = 2.0 * PL_PSYNC_PI / (double)L;
     const double k2 = 2.0 * cos(dth);
     double c0 = 1.0;        /* cos(0) */
     double c1 = cos(dth);   /* cos(dth) */
     ```
     For `i = 0..L-1`: `w = (float)(0.5 - 0.5 * c0)`, then `double c2 = k2 * c1 - c0; c0 = c1; c1 = c2;`. (At `L <= 16384`, double recurrence drift is `< 1e-11`, bit-accurate to float!)
2. **Eliminate zero-padding work (`i >= L`) and inner-loop `% ringSize`:**
   - Input windowing loop runs ONLY `i = 0..L-1`:
     Compute initial read pointer `rp = (int)(((long long)q->cin - Ncur) % p->ringSize); if (rp < 0) rp += p->ringSize;` ONCE, then increment `if (++rp >= p->ringSize) rp = 0;` per sample!
   - Zero-pad tail with `if (L < Ncur) memset(p->td + L, 0, (size_t)(Ncur - L) * sizeof(float));`.
   - OLA output loop runs ONLY `i = 0..L-1` (since `w == 0` for `i >= L`!):
     Compute initial write position `pos = (int)(frameStart % p->ringSize); if (pos < 0) pos += p->ringSize;` ONCE, then increment `if (++pos >= p->ringSize) pos = 0;` per sample!
3. **Eliminate duplicate `cos`/`sin` and redundant work in the bin loop (`k = 1..half-1`):**
   - Clear `p->syn` with `memset(p->syn, 0, (size_t)(half + 1) * sizeof(float_complex));`.
   - Precompute `const double omegaStep = 2.0 * PL_PSYNC_PI / (double)Ncur;` and `const double hopD = (double)hop;` outside the loop.
   - Inside the loop:
     - Use `float` `sqrtf` / `atan2f` for `mag` and `phase` (keep `pp->sumPhase[k]` accumulation in `double` with `psync_wrap_pi` — note: wrap `pp->sumPhase[k]` to `[-pi, pi)` too so `cosf((float)synPhase)` stays high-precision over long runs!).
     - Compute `const float cs = cosf((float)synPhase);` and `const float sn = sinf((float)synPhase);` **ONCE** per bin, then reuse `(cs, sn)` for both `i0` and `i1`!
     - If `mag <= 1.0e-12f`, still update `lastPhase`/`sumPhase` (for phase continuity) or skip the `cosf`/`sinf` splat to `p->syn`.

### 2d. Fix FFT-Size Down-Switch Hysteresis in `src/dsp/pl_psync.c` (`psync_choose_level`)
- **Problem:** During upward pitch glides (e.g., 80 Hz → 800 Hz), `hop = 0.5 * P` drops immediately to ~30 samples while `PL_PSYNC_DOWN_HOLD_MS = 200 ms` holds `Nfft = 2048` for 200 ms, causing a massive CPU spike (~8× larger FFT at ~10× higher frame rate).
- **Fix in `psync_choose_level()`:**
  - Going UP (`pick > p->curLevel`): immediate (unchanged).
  - Going DOWN by **2 or more levels** (`pick <= p->curLevel - 2`, e.g., `Nfft = 2048` when `L <= 512`): switch down **immediately** (`p->downHoldSince = -1; return pick;`). Vibrato never spans 2 FFT octaves!
  - Going DOWN by **1 level** (`pick == p->curLevel - 1`):
    - If `L <= (p->fftSetN[pick] * 3) / 4` (i.e. `L <= 0.75 * smallerNfft`, ~5 semitones clear of the boundary — well outside ±10 % vibrato!), switch down **immediately** (`p->downHoldSince = -1; return pick;`).
    - Otherwise (within 25 % of threshold, e.g., vibrato around `L = 512`), keep the existing `PL_PSYNC_DOWN_HOLD_MS` (200 ms) hold timer!
- **Also optimize `psync_clear_pipe()`:**
  - When clearing a pipe for crossfade (`psync_start_crossfade`), only zero `lastPhase`/`sumPhase` up to `p->fftSetN[newLevel] / 2 + 1` (not `p->Nfft / 2 + 1` if smaller). Keep `acc`/`norm` zeroed over `ringSize` to guarantee zero stale samples.

### Verification for Step 2
- Run `rfft_test` and `psync` (`ctest -R "rfft|psync" --output-on-failure`).
- Confirm ALL `psync` checks P1–P13 pass, especially:
  - P1/P6 pitch accuracy, P3/P10 latency, P7/P8 formant band ratio, P9 formant switch,
  - **P12** click-free size switch (`rNew <= 2.5`),
  - **P13** ±5 % and ±10 % vibrato hysteresis (`h5 <= 2`, `h10 <= 2`).

---

## Step 3 — Pause Idle Direct Path When Formant Mode Is Settled (PSYNC & PSOLA)

### Background
In `src/dsp/pl_poly_engine.c`, both `vo->psync` (direct path `P(x)`) and `vo->psyncLpc` (formant path `P(e)`) run every 128-sample frame whenever formant mode is active, even after the 20-ms blend finishes (`formantBlend == 0.0f`), wasting 50 % of PSYNC CPU. The exact same happens in PSOLA (`vo->psola` + `vo->psolaLpc`).

### Exact Changes
1. **`src/dsp/pl_voice_pool.h` and `src/dsp/pl_voice_pool.c`:**
   - Add three lightweight state fields to `PL_Voice`:
     ```c
     int directWarm;    /* warm-up samples for direct path when switching Formant ON -> OFF */
     int directWasRun;  /* 1 = direct path ran on previous frame */
     int directHasRun;  /* 1 = direct path has ever run since reset */
     ```
   - Initialize/reset them to `0` in `pl_voice_pool_create`, `pl_voice_pool_prepare`, `pl_voice_pool_reset`, and when `changed` triggers in `pl_voice_pool_set_formant_mode` (wait: in `set_formant_mode`, do NOT wipe `formantBlend` to `1.0f` abruptly if switching `PRESERVE -> IGNORE` — let the smooth transition run! Check how `psola_formant_switch` tests `IGNORE -> PRESERVE -> IGNORE` first!).
   - **Important Check:** Read `tests/psola_formant_switch_test.c` BEFORE editing `pl_voice_pool_set_formant_mode` and `pl_poly_engine.c`! Note lines 589–595 of `pl_voice_pool.c`: currently `changed` resets `formantBlend = 1.0f` and `formantWarm = 0`!
     - If the user switches `PRESERVE -> IGNORE` (`modeActive` becomes `0`) and `set_formant_mode` immediately forces `formantBlend = 1.0f`, then if `vo->psync` was paused while in `PRESERVE`, `vo->psync` would have stale/empty buffers!
     - Instead, when switching `PRESERVE -> IGNORE` (`!modeActive` while `formantBlend < 1.0f`), keep `formantBlend` at `0.0f` and trigger `directWarm = latency` (just like `formantWarm = 200 ms` on `IGNORE -> PRESERVE`): run BOTH paths during `directWarm` + 20 ms fade (`0.0 -> 1.0`), then turn off `lpcRun` once `formantBlend >= 1.0f`!
     - Only reset `formantWarm`/`warmInRms`/`warmPathRms`/`removeGain` when entering a *different active* formant mode (e.g. `IGNORE -> PRESERVE`, `PRESERVE -> REMOVE`, `PRESERVE -> PRESERVE_NN`) while leaving `formantBlend` continuous for smooth crossfading!
2. **`src/dsp/pl_poly_engine.c` (PSYNC branch lines 1429–1660, and PSOLA branch lines 1130–1428):**
   - Compute `modePreserve`, `modeRemove`, `modeActive` and the blend state machine **BEFORE** calling `pl_psync_process(vo->psync, ...)` / `pl_psola_voice_process(vo->psola, ...)`.
   - Determine `int directRun = (!modeActive) || (vo->formantBlend > 0.0f) || (vo->formantWarm > 0) || (vo->directWarm > 0);`
     - Notice: in steady Formant ON (`modeActive && vo->formantBlend <= 0.0f && vo->formantWarm <= 0 && vo->directWarm == 0`), **`directRun == 0`**!
     - When `directRun == 0`: skip `pl_psync_process(vo->psync, ...)` (or `pl_psola_voice_process(vo->psola, ...)`) completely! Copy `gain * blendSrc[0][j]` directly into `eng->voiceFrame[0][j]`!
     - In `modeRemove` (`entfernen`) when `directRun == 0`: compute `dirRms` from the input frame `poly_frame_rms(eng->inFIFO[0], PL_POLY_FRAME_SIZE)` (so remove-mode AGC still tracks input loudness without running a second pitch engine!).
     - When `directRun` transitions `0 -> 1` (`directRun && !vo->directWasRun && vo->directHasRun`): reset `vo->psync` (or `vo->psola`), set `vo->directWarm = pl_psync_nominal_latency(eng->psyncWindowMs, eng->sampleRate)` (or `pl_psola_nominal_latency(eng->sampleRate)`), and hold `btgt = 0.0f` while `vo->directWarm > 0` (decrementing by `PL_POLY_FRAME_SIZE` each frame) before ramping `btgt = 1.0f` over 20 ms!
   - Update `vo->directWasRun = directRun; if (directRun) vo->directHasRun = 1;`.

### Verification for Step 3
- Run `psync` (P7–P11) and `psola_formant_switch`.
- Add a new check (e.g., `P14` in `tests/psync_test.c`) testing bidirectional switching **`IGNORE -> PRESERVE -> IGNORE`** in PSYNC:
  - Verify click ratio `<= 3.0`, dip `>= -5.0 dB`, finite output, RT-Guard = 0 allocations, and confirm that during settled `PRESERVE` the direct path is skipped.

---

## Step 4 — LPC Hot-Loop Cleanup & Audio-Thread Hygiene

### 4a. `src/dsp/pl_lpc.c` — Zero-Allocation Hot-Loop Speedups (Bit-Identical Math)
1. **Precompute Hamming Window:**
   - Add `double hamming[PL_LPC_WIN_SAMPLES];` to `PL_Lpc` and `PL_LpcShared` (or a single `static double g_lpcHamming[PL_LPC_WIN_SAMPLES]` initialized in `prepare()` — better: per-struct member in `PL_Lpc` and `PL_LpcShared` filled in `prepare()` so there is zero global mutable state / zero TSan race!).
   - Replace `0.54 - 0.46 * cos(...)` inside `lpc_autocorrelation()` and `lpc_shared_autocorrelation()` with `l->hamming[i]` / `s->hamming[i]`.
   - Also replace `(winPos + i) % n` inside that loop with a two-part split loop (`winPos..n-1`, then `0..winPos-1`) to eliminate modulo per sample.
2. **Circular Delay Lines for `invState` and `fwdState`:**
   - Replace the `for (kk = l->order; kk > 1; --kk) state[kk-1] = state[kk-2];` shift loop in `pl_lpc_analyze()` and `pl_lpc_synthesize()` with a power-of-two ring buffer (`PL_LPC_RING = 64` or `128`, index masked with `& (PL_LPC_RING - 1)`), eliminating 64 `double` memory writes per sample per voice.
   - Verify `lpc_inverse`, `lpc_jitter`, `lpc_shared`, `psola_formant`, `psola_mix`, `psync` remain green (and `lpc_inverse` stays at ≤ −90 dB).

### 4b. Remove UI Diagnostics & NN Inference from the Audio Thread
1. **Move diagnostic NN inference off the audio thread (keep C/CMake visibility clean!):**
   - **Problem:** `PluginProcessor::processBlock()` calls `publishFormantDiag()` → `pl_instance_get_formant_diag()` → `pl_voice_pool_get_formant_diag()` on EVERY audio callback, running `pl_formant_nn_predict()` (65→64→64→64→64 MLP) on the audio thread!
   - **Important CMake constraint:** `PL_ENABLE_FORMANT_NN` is a `PRIVATE` compile definition on `pl_dsp` (`CMakeLists.txt:190`). Do **NOT** `#include "pl_formant_nn.h"` in `PluginProcessor.cpp`! Keep the NN call encapsulated inside `pl_dsp` / `pl_instance`.
   - **Fix:**
     - Add an `std::atomic<bool> editorVisible { false };` flag on `PluginProcessor` (set `true` in `PluginEditor` constructor, `false` in `PluginEditor` destructor) so `pushAnalyzer()` and `publishFormantDiag()` are **completely skipped** on the audio thread when the plugin window is closed!
     - On the **audio thread** (`publishFormantDiag()`): call a lightweight, pure-copy C helper (e.g. `pl_instance_get_formant_src_diag(instance, kSrc, 64, &factor, &lpcTime, &lpcActive)`) that ONLY copies the 64 `srcK` floats + `factor` + `lpcTime` + `lpcActive` into the seqlock — **NEVER** calls `pl_formant_nn_predict()`!
     - On the **UI/Message thread** (`PluginProcessor::readFormantDiag()`, called at 15 Hz by `SpectrumAnalyzer::analyse()`): read the seqlock snapshot (`kSrc`, `factor`, `lpcTime`, `lpcActive`) and, if `lpcActive`, call a **UI-thread-only** C helper inside `pl_instance` → `pl_voice_pool` (which keeps the existing `diagNn` state under `#if PL_ENABLE_FORMANT_NN` inside `pl_dsp`) to compute `kNn[64]`. Because `diagNn` is then accessed ONLY from the Message/UI thread (`prepareToPlay` and `readFormantDiag`), there is zero audio-thread overhead and zero data race!
     - Keep `pl_instance_get_formant_diag()` working (or update any unit test calling it) if existing tests call it directly.
2. **Do NOT run LPC in Phase Vocoder (`src/dsp/pl_poly_engine.c` lines 1086–1115):**
   - Add `eng->motor != PL_VOICE_MOTOR_VOCODER` to the guard around `pl_lpc_shared_process(...)` in `pl_poly_engine.c`! The Phase Vocoder uses Cepstrum (`pl_formant.c`), never LPC, and `SpectrumAnalyzer` already renders the Cepstrum curve on the UI thread. Running order-64 LPC on the audio thread in Phase Vocoder is pure waste.

### Verification for Step 4
- Build both `make` and `make buildnn`.
- Run `make test`, `make testnn`, `state_host`, `ui_param_coverage`.
- Verify under TSan that `PluginProcessor` / `pl_instance` has 0 data races.

---

## Step 5 — Eliminate Bass YIN Callback Spikes via Real-FFT Cross-Correlation

### Background
In `src/analysis/pl_pitch_detect.c`, `pl_analyse_window()` computes YIN's difference function via a naive $O(W \cdot \tau_{\max})$ double loop. For any pitch < 100 Hz (every low E-Bass note) or unvoiced frame, both short (`512 × 219`) and long (`1024 × 480`) windows run synchronously in a single audio callback (> 600,000 double ops = ~0.5–1.5 ms spike on a 2.67 ms 128-sample budget).

### Exact Changes
1. **`CMakeLists.txt`:**
   - Extract `pl_fft` as a small static library (`src/dsp/pl_fft.c`, `third_party/kissfft/kiss_fft.c`, `third_party/kissfft/kiss_fftr.c`), give it `target_include_directories(pl_fft PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft)`, link `m`, and link `pl_fft` `PUBLIC` into BOTH `pl_dsp` and `pl_analysis` (pure C11, zero circular dependencies, passes `core_include_hygiene`, and all existing test targets automatically inherit `pl_fft`).
2. **`src/analysis/pl_pitch_detect.c`:**
   - Preallocate two real-FFT handles in `pl_pitch_detect_prepare()` (freed in `destroy()`):
     - Short path: `fftShort` of size `1024` (covers `W + tauMax = 512 + 219 = 731 <= 1024`).
     - Long path: `fftLong` of size `2048` (covers `W + tauMaxLong = 1024 + 480 = 1504 <= 2048`).
     - Preallocate float scratch buffers `fftBufA[2048]`, `fftBufB[2048]`, `float_complex fftSpecA[1025]`, `fftSpecB[1025]`, and `double prefixSq[2049]` in `PL_PitchDetector`.
   - In `pl_analyse_window()`:
     - Compute `prefixSq[0] = 0.0; prefixSq[i+1] = prefixSq[i] + (double)w[i] * (double)w[i]` for `i = 0 .. W + tauMax - 1`.
     - Energy of reference window: `E0 = prefixSq[W]`.
     - Energy of shifted window at lag `tau`: `Etau = prefixSq[W + tau] - prefixSq[tau]`.
     - Cross-correlation `r[tau] = sum_{j=0}^{W-1} w[j] * w[j + tau]` via `pl_rfft`:
       - `fftBufA[0..W-1] = w[0..W-1]`, zero-pad `W..Nfft-1`.
       - `fftBufB[0..W+tauMax-1] = w[0..W+tauMax-1]`, zero-pad `W+tauMax..Nfft-1`.
       - `pl_rfft_forward(fft, fftBufA, fftSpecA)` and `pl_rfft_forward(fft, fftBufB, fftSpecB)`.
       - Multiply `conj(fftSpecA[k]) * fftSpecB[k]` into `fftSpecA[k]` for `k = 0..Nfft/2`.
       - `pl_rfft_backward(fft, fftSpecA, fftBufA)` → `fftBufA[tau]` is `r[tau]`!
     - `d->diff[tau] = E0 + Etau - 2.0 * (double)fftBufA[tau]`; clamp negative rounding noise (`if (d->diff[tau] < 0.0) d->diff[tau] = 0.0;`).
     - Keep CMNDF, threshold search, parabolic interpolation, smoothing, and octave protection **100 % identical**!
   - **Edge case:** Check `sampleRate` up to 96 kHz (at 96 kHz, `decim = 8`, `fsDec = 12000`, so `tauMaxLong = 480` stays identical! Still guard `Nfft` as smallest power-of-two `>= W + tauMax` in `prepare()` so arbitrary sample rates like 44.1 kHz / 88.2 kHz / 192 kHz never overflow!).

### Verification for Step 5
- Run `detection`, `deep_pitch`, `detection_bench`, `analysis_load`, `midi_out`, `midi_out2`, `reference`, `reference_mode`, `instance`, `instance_render`, `offline_render`, `load_profile`, `rt_guard`.
- Check whether `instance_render` / `offline_render` hashes change due to float FFT rounding in `d(tau)` (if F0 differs by < 0.01 cents on a single boundary frame): if a golden hash shifts by an inaudible rounding epsilon, measure RMS/Peak delta and report it explicitly per `AGENTS.md` before updating any baseline!

---

## Step 6 — Post-Optimization Benchmark, Full QA & Documentation

1. Re-run `tmp/perf_pkg_a_bench.c` on ALL 7 scenarios (S1–S7) and build a clear BEFORE vs. AFTER table.
2. Run the full verification matrix:
   - `make test` (Release, `NN=0`, all core + ref tests including `ab_null` bit-identical!)
   - `make testnn` (Release, `NN=1`)
   - `make` and `make buildnn` (verify VST3, LV2, Standalone artifacts build cleanly)
   - Core-only build: `cmake -S . -B build-core -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON && cmake --build build-core --parallel && ctest --test-dir build-core -L core --output-on-failure`
   - ASan/UBSan run on touched tests (`rfft`, `psync`, `psola_formant_switch`, `poly`, `detection`, `deep_pitch`, `lifecycle`, `lpc_shared`, `lpc_inverse`)
   - TSan run on `param_race` (`PL_RACE_STRESS=1`), `load_profile`, `lifecycle`, `poly`
3. Update `docs/STATUS.md` with a concise entry documenting:
   - What changed in Package A,
   - The BEFORE vs. AFTER benchmark table (mean, p99, max µs, % of 128-sample budget, deadline misses),
   - Exact test & sanitizer results,
   - Any golden/baseline changes (with exact delta and justification; **inform user before committing** if any baseline file changed).
4. Commit clean logical commits on branch `perf/package-a-psync-realtime` (do NOT push, do NOT commit `build*/` or `tmp/`).

---

## Notes for the Implementing Model

- **Read before editing:** Always inspect the exact lines of a file before editing (`tests/psola_formant_switch_test.c`, `src/dsp/pl_poly_engine.c`, `src/dsp/pl_psync.c`, `src/dsp/pl_lpc.c`, `src/analysis/pl_pitch_detect.c`).
- **One step at a time:** Verify `ctest` after each step (1 → 2 → 3 → 4 → 5) so any regression is isolated immediately.
- **Do not over-scope:** Leave E-Bass detection tuning, PSOLA 60 Hz limit, NN formant wiring, and PSOLA/PSYNC 128-sample latency offset for Packages B and C.
- **Keep `ab_null` bit-identical:** Never touch `pl_fft_forward`/`pl_fft_backward` or `sparta_pitch_shift.c`'s math.
- **User communication language:** Keep all user-facing messages in German per the user's instruction, following `AGENTS.md` (effect first, plain language, end with „Was heißt das für dich?“).

