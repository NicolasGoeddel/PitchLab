# Implementation Plan — Package WP-88a: Portable Pure-C11 SIMD Math (`atan2f`, `sincosf`, `logf`, `expf`)

- **Base branch:** `main` (at `7e5b2f1` + plan commit). Create feature branch `feat/package-wp88a-simd-math`.
- **Step-0 Micro-Profile (ALREADY MEASURED on `build-dpf` Release `-O3`, `tmp/prof_vocoder_stages.c`):**
  - `N = 2048` single hop (no cepstrum = `49.91 us`, with cepstrum = `86.85 us`):
    - Analysis (`sqrtf` + `atan2f`): **14.39 us** (28.8 % without cepstrum / 16.6 % with)
    - Synthesis (`cosf` + `sinf`): **8.22 us** (16.5 % without / 9.5 % with)
    - Cepstrum (`pl_formant_estimate`, includes `logf` + `expf` + 2× `pl_rfft`): **36.94 us** (42.5 %!)
  - `N = 4096` single hop (no cepstrum = `107.69 us`, with cepstrum = `192.61 us`):
    - Analysis (`sqrtf` + `atan2f`): **28.27 us** (26.3 % without / 14.7 % with)
    - Synthesis (`cosf` + `sinf`): **16.03 us** (14.9 % without / 8.3 % with)
    - Cepstrum (`pl_formant_estimate`): **84.92 us** (44.1 %!)
- **Hard Constraints (`AGENTS.md` & `ROADMAP.md` §6):**
  - **100 % pure C11 + x86 intrinsics (our own AGPL-3.0-or-later code, ZERO third-party dependencies!).**
  - **NO `-march=native` and NO `-ffast-math`!** Portability is mandatory:
    - Runtime CPU dispatch using `__builtin_cpu_supports("avx2")` && `__builtin_cpu_supports("fma")` (GCC/Clang on x86-64) selecting `__attribute__((target("avx2,fma")))` 8-wide kernels at runtime!
    - Automatic 4-wide **SSE2** fallback (universal x86-64 ABI baseline, zero extra flags!).
    - Automatic portable **C11 scalar** fallback on non-x86 architectures (ARM, etc.).
  - Zero allocations, locks, or logs in the audio thread (all scratch arrays preallocated in `create`/`prepare`).
  - Zero parameter-contract changes (`tests/baseline/params_golden.txt` untouched!), zero latency changes, zero UI changes (no screenshots needed!).
  - Every new C file (`src/dsp/pl_simd_math.c`) gets a unit test (`tests/simd_math_test.c`, label `core`).
  - Do NOT touch `third_party/` or `datasets/`. No `git push`.

---

## 1. Pure-C11 SIMD Math Module: `src/dsp/pl_simd_math.{h,c}`

Add `src/dsp/pl_simd_math.h` and `src/dsp/pl_simd_math.c` (and add `pl_simd_math.c` to `pl_dsp` in `CMakeLists.txt`).

### 1.1 Public API (`src/dsp/pl_simd_math.h`)
```c
typedef enum {
    PL_SIMD_ISA_SCALAR = 0,
    PL_SIMD_ISA_SSE2   = 1,
    PL_SIMD_ISA_AVX2   = 2
} PL_SimdIsa;

/* Reports the active runtime-selected ISA (cached once via atomic init). */
PL_SimdIsa pl_simd_active_isa(void);

/* Batch cartesian -> polar for N/2+1 complex bins (interleaved re, im):
 *   outMag2x[k] = 2.0f * sqrtf(re^2 + im^2)
 *   outPhase[k] = atan2f(im, re) in [-pi, pi]
 * Non-finite inputs are sanitized to mag = 0, phase = 0. */
void pl_simd_cart_to_polar_2x(const float* interleavedReIm, int count,
                              float* outMag2x, float* outPhase);

/* Batch polar -> cartesian for N/2+1 bins:
 *   outInterleaved[2*k]   = mag[k] * cosf(phase[k])
 *   outInterleaved[2*k+1] = mag[k] * sinf(phase[k])
 * Handles arbitrarily large |phase[k]| (up to +-1e6 rad) cleanly via
 * Cody-Waite / quadrant range reduction before minimax polynomial! */
void pl_simd_polar_to_cart(const float* mag, const float* phase, int count,
                           float* outInterleavedReIm);

/* Batch log for formant cepstrum:
 *   v = (k > 0) ? (mag[k] * (float)k) : mag[k]
 *   outLog[k] = clamp(logf(max(v, minPos)), logMin, logMax)
 * Handles mag[k] <= 0 / NaN / Inf safely -> logMin. */
void pl_simd_formant_log_slope(const float* mag, int count,
                               float logMin, float logMax,
                               float* outLog);

/* Batch exp + de-slope for formant cepstrum:
 *   e = expf(clamp(logEnv[k], logMin, logMax))
 *   if (k > 0) e /= (float)k
 *   outEnv[k] = max(e, envMin)
 * Returns max(outEnv[0..count-1]). */
float pl_simd_formant_exp_unslope(const float* logEnv, int count,
                                  float logMin, float logMax, float envMin,
                                  float* outEnv);
```

### 1.2 Algorithmic Accuracy Requirements (All Three Paths: Scalar, SSE2, AVX2+FMA)
1. **`atan2f` (vectorized):**
   - Octant reduction: compute `a = min(|x|, |y|)`, `b = max(|x|, |y|)`, `r = a / (b + 1e-30f)` in `[0, 1]`.
   - Degree-7 minimax odd polynomial for `atan(r)` on `[0, 1]` (or Remez coefficients accurate to `< 2e-6 rad`, e.g. `r * (c0 + r^2*(c1 + r^2*(c2 + r^2*c3)))` with 5–6 terms -> `< 5e-7 rad`!).
   - Reconstruct full `[-pi, pi]` quadrant cleanly using bit-masked sign/swap blends (`|y| > |x| -> pi/2 - z`, `x < 0 -> pi - z`, `y < 0 -> -z`).
   - Exact zero (`x == 0 && y == 0`) -> `0.0f`; non-finite -> `0.0f`.
2. **`sincosf` (vectorized):**
   - **Critical for Phase Vocoder:** `gSumPhase[ch][k]` can grow to large values (`±1e4 .. ±1e6 rad`) over long songs!
   - Perform accurate range reduction: `n = round(x * (2/pi))`, reduce `r = ((x - n * DP1) - n * DP2) - n * DP3` (3-term Cody-Waite split of `pi/2` so `r in [-pi/4, pi/4]` stays accurate to `< 1e-6` even at `|x| = 1e5`!).
   - Evaluate standard Cephes minimax `sin(r)` (degree 7 odd) and `cos(r)` (degree 6 even) simultaneously (zero branches!), then select/negate via `(int)n & 3` bit-masks -> **both `sin` and `cos` produced together in ~15 SIMD ops for 8 bins at once!**
3. **`logf` & `expf` (vectorized):**
   - `logf(x)`: IEEE-754 exponent/mantissa split (`frexp` via integer bit-shift `(bits >> 23) - 127`), normalize mantissa `m` to `[sqrt(0.5), sqrt(2)]`, degree-5/7 polynomial in `(m - 1)/(m + 1)` -> accurate to `< 1e-6`!
   - `expf(x)`: clamp `x` to `[logMin, logMax]` (well inside `[-87, +88]`), `k = round(x * log2(e))`, Cody-Waite `r = x - k * LN2_HI - k * LN2_LO`, degree-5 minimax polynomial for `exp(r)`, scale by `2^k` via IEEE-754 exponent bit-add `(k + 127) << 23` -> accurate to `< 1e-6` relative!
4. **Tail handling:** Any remaining `count % 8` (AVX2) or `count % 4` (SSE2) bins fall through cleanly to the scalar tail.
5. **Dispatch hygiene:** Cache the function-pointer table once (or `_Atomic int` init: `0 = uninit`, `1 = scalar`, `2 = sse2`, `3 = avx2`) using `__builtin_cpu_init()` + `__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")` on GCC/Clang x86-64. Never allocate, never lock!

---

## 2. Integrate Into Hot Loops (`sparta_pitch_shift.c` & `pl_formant.c`)

1. **`src/dsp/sparta_pitch_shift.c`:**
   - Preallocate two tiny scratch arrays per channel (or shared scratch inside `sparta_pitchShift_data` since `ch` loop is sequential, `fftFrameSize / 2 + 1` floats each): `float* gWorkPhase;` and `float* gWorkMag;` (allocated in `sparta_pitchShift_create`, freed in `destroy`, zero audio-thread allocs!).
   - **Analysis loop (lines 779-817):**
     - Call `pl_simd_cart_to_polar_2x((const float*)h->gFFTworksp_fd[ch], fftFrameSize2 + 1, h->gAnaMagn[ch], h->gWorkPhase);`
     - Then run the lightweight phase-diff / unwrap / true-freq loop directly over `h->gWorkPhase[k]` (pure linear float loop — no `sqrtf` or `atan2f`!).
   - **Synthesis loops (Phase-Lock Off, Transient Reset, Identity Phase-Lock, Region Phase-Lock):**
     - In each branch, write the final synthesis magnitude into `h->gWorkMag[k]` and final synthesis phase into `h->gWorkPhase[k]`, then call **one single batch** `pl_simd_polar_to_cart(h->gWorkMag, h->gWorkPhase, fftFrameSize2 + 1, (float*)h->gFFTworksp_fd[ch]);`!
     - Keep `gSumPhase[ch][k]` in `double` for long-term drift-free phase accumulation (wrap `acc` into `[-pi, pi]` or `[-1024*pi, 1024*pi]` if desired, or keep exact `acc` since Cody-Waite handles `|ph| <= 1e5` cleanly — wrapping `gSumPhase` modulo `2*pi` periodically is also good hygiene if checked against `ab_null`!).
2. **`src/dsp/pl_formant.c`:**
   - Preallocate `float* logBuf` (`n2 + 1` floats) in `pl_formant_create()`.
   - Replace the scalar `logf(m * k)` loop (lines ~350-375) with `pl_simd_formant_log_slope(mag, n2 + 1, PL_FORMANT_LOG_MIN, PL_FORMANT_LOG_MAX, f->logBuf);` and copy `fdBuf[k] = cmplxf(f->logBuf[k], 0.0f)` (`fdBuf[0] = fdBuf[1]`).
   - Replace the scalar `expf(l) / k` loop (lines ~405-428) by extracting `crealf(fdBuf[k])` into `f->logBuf[k]` and calling `envMax = pl_simd_formant_exp_unslope(f->logBuf, n2 + 1, PL_FORMANT_LOG_MIN, PL_FORMANT_LOG_MAX, PL_FORMANT_ENV_MIN, env);`!

---

## 3. Verification, Benchmarks & Gates

1. **New C11 unit test (`tests/simd_math_test.c`, registered in `tests/CMakeLists.txt` with label `core`):**
   - **SM1 (`cart_to_polar_2x`):** Compare scalar, SSE2, and AVX2 against `libm` (`2*sqrtf`, `atan2f`) across 4096 vectors covering all 4 quadrants, axes (`x=0`, `y=0`), `0/0`, tiny (`1e-30`), huge (`1e10`), and `NaN`/`Inf`. Gate: `max |magErr| <= 2e-6 * max(1, mag)` and `max |phaseErr| <= 3e-6 rad`, finite output on NaN/Inf.
   - **SM2 (`polar_to_cart`):** Compare against `libm` (`cosf`, `sinf`) across `phase in [-10000, +10000]`. Gate: `max |err| <= 3e-6 * max(1, mag)`.
   - **SM3 (`formant_log_slope` & `formant_exp_unslope`):** Compare against `libm` (`logf`, `expf`) across `mag in [0, 1e4]` and `log in [-20, 20]` + edge clamping (`0, -1, NaN, Inf`). Gate: `max rel err <= 3e-6`.
   - **SM4 (ISA parity):** Explicitly verify `SSE2` and `AVX2` (when supported) agree with scalar to `< 2e-6` AND verify non-multiple-of-8 tail lengths (`count = 1, 3, 5, 7, 9, 17, 1025, 2049`).
   - **SM5 (RT-guard):** 0 allocations inside all batch calls.
2. **Existing regression suite:**
   - `make dpf` (Release — confirm NO `-march=native` / NO `-ffast-math` in compiler flags!).
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations).
   - `make` (JUCE Release).
   - Full `ctest` mandatory block: `simd_math_test`, `hop_stagger_test`, `ab_null` (RMS <= 5e-5 & Peak <= 5e-4), `formant`, `unified_mode`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `dpf_adapter`, `harmony_test`, `chord_detect`, `humanize_test`.
   - **Goldens:** `params_golden.txt` MUST stay untouched! If `offline_render.txt` / `instance_render.txt` or `router` R3 / `factor_source` S7 hashes shift by float ULP rounding (`< 0.01 dB` RMS!), verify RMS/Peak parity (`< 0.01 dB`), update only those affected hashes with WP-88a comments, and report every changed file + RMS/Peak delta explicitly!
3. **Before/After Benchmarks:**
   - Re-run `tmp/prof_vocoder_stages` (stage-by-stage µs for Analysis, Formant, Synthesis!).
   - Re-run `tmp/bench_wp85_exact` against rebuilt `build-dpf/libpl_*.a` and report the full `8v OS=8x` before (`f98c0db`) -> after (`WP-88a`) table!
4. **Docs & commit:**
   - Update `ROADMAP.md` (`WP-88a ✅️`) and `docs/STATUS.md` with measured numbers.
   - Commit locally on `feat/package-wp88a-simd-math` (**NO `git push`**).
