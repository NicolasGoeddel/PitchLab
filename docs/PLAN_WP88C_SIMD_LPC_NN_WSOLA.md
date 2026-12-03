# WP-88c — Portable C11 SIMD for LPC, Formant-NN, and WSOLA

## Measured Baseline (Step 0 — Profiling on `main` + `WP-88a`/`WP-88b`)

Measured with `tmp/prof_wp88c.c` (Release `-O3 -DNDEBUG`, 48 kHz, Quantum 128 =
`2667 µs` budget, 8 active voices, `PL_ENABLE_FORMANT_NN=ON`, no `-march=native`,
no `-ffast-math`):

### Full 8-Voice Instance Mean / Max (`Q128 = 2667 µs`)

| Scenario (8 voices) | Mean | Max |
|---|---|---|
| `Multi-Res 4096 OS=4x Form=Off` | `285 µs` (`10.7 %`) | `1045 µs` |
| `Multi-Res 4096 OS=4x Form=Pres Classic` | `523 µs` (`19.6 %`) | `1631 µs` |
| `Multi-Res 4096 OS=4x Form=Pres NN` | `644 µs` (`24.1 %`) | `1045 µs` |
| `Multi-Res 4096 OS=4x Form=Pres NN + BB` | `660 µs` (`24.8 %`) | `1273 µs` |
| `Multi-Res 4096 OS=8x Form=Pres NN + BB` | `973 µs` (`36.5 %`) | `1614 µs` |
| `WSOLA 8v Form=Off` | `185 µs` (`6.9 %`) | `432 µs` |
| `WSOLA 8v Form=Pres Classic` | `386 µs` (`14.5 %`) | `693 µs` |
| `WSOLA 8v Form=Pres NN + BB` | `515 µs` (`19.3 %`) | `742 µs` |
| `PSOLA 8v Form=Pres NN` | `427 µs` (`16.0 %`) | `643 µs` |

### Exact Per-Component Breakdown (scaled to 8 voices × 128 samples)

| Component | Measured | Share of `Multi-Res 4096/4x NN` | Bottleneck Root Cause |
|---|---:|---:|---|
| `pl_formant_nn_predict` (8×) | **`130.8 µs`** | **20.3 %** | `fnn_dense` loops `for j / for i` over row-major `w[i*nOut+j]` (strided scalar loads, zero SIMD) + 2,560 scalar `tanhf()` calls/block |
| `pl_lpc_shared_process` (1×, ord=64) | **`93.4 µs`** | **14.5 %** | `lpc_shared_autocorrelation` runs 65 × 2048 = 133,120 scalar `double` MACs every 128 samples |
| `pl_lpc_synthesize` Classic (8×, ord=64 IIR) | **`51.7 µs`** | **8.0 %** | 64-tap `double` dot product per sample using backwards `& PL_LPC_STATE_MASK` ring indexing (zero SIMD) |
| `pl_lpc_analyze` (8×, ord=64 FIR) | **`40.5 µs`** | **6.3 %** | 64-tap `double` dot product per sample using backwards `& PL_LPC_STATE_MASK` ring indexing (zero SIMD) |
| **Subtotal scalar Formant LPC + NN** | **`316.4 µs`** | **49.1 %** | Nearly **half** of total 8-voice `Multi-Res 4096/4x NN` CPU! |
| `pl_wsola_voice_process` (8×) | **`129.4 µs`** | — | `wsola_find_best_start` Stage 1 runs 396 × 120 masked ring-buffer correlation steps per grain × 8 voices + per-sample `log2`/`exp2` even at steady factor |

## Goal & Expected Speedup

Extend PitchLab's own pure-C11 SIMD layer ([`src/dsp/pl_simd_math.h`](../src/dsp/pl_simd_math.h) /
[`src/dsp/pl_simd_math.c`](../src/dsp/pl_simd_math.c)) with four allocation-free,
portable SIMD primitives (runtime AVX2+FMA dispatch via `__attribute__((target("avx2,fma")))`,
SSE2 baseline, portable scalar fallback) and wire them into `pl_formant_nn.c`,
`pl_lpc.c`, and `pl_wsola.c`:

- **`pl_formant_nn_predict` (8×):** `~131 µs` → `~15–20 µs` (**~7–9× faster**)
- **`pl_lpc_shared_process` (1×):** `~93 µs` → `~12–18 µs` (**~5–7× faster**)
- **`pl_lpc_analyze` + `pl_lpc_synthesize` Classic (8×):** `~92 µs` → `~22–32 µs` (**~3–4× faster**)
- **`pl_wsola_voice_process` (8×):** `~129 µs` → `~30–45 µs` (**~3–4× faster**)
- **Combined 8-voice impact:**
  - `Multi-Res 8v 4096/4x NN+BB`: `~660 µs` (`24.8 %`) → `~400 µs` (`~15 %`)
  - `Multi-Res 8v 4096/8x NN+BB`: `~973 µs` (`36.5 %`) → `~710 µs` (`~26.6 %`)
  - `WSOLA 8v Form=Pres NN+BB`: `~515 µs` (`19.3 %`) → `~170 µs` (`~6.4 %`)
  - `PSOLA 8v Form=Pres NN`: `~427 µs` (`16.0 %`) → `~170 µs` (`~6.4 %`)

No audible change, no parameter/UI/latency change, zero allocations on the
audio thread, full IEEE-754 `double` precision preserved for all LPC math.

## Hard Constraints (`AGENTS.md`)

- **Pure C11 + x86 intrinsics only** in `src/dsp/` (zero JUCE/DPF/third-party
  dependencies, zero C++).
- **NO `-march=native`, NO `-ffast-math`!** AVX2+FMA functions use
  `__attribute__((target("avx2,fma")))` + runtime CPUID dispatch (`pl_simd_active_isa()`),
  matching `WP-88a` and `WP-88b`.
- **Scope is scope:** Only touch `src/dsp/pl_simd_math.{h,c}`,
  `src/dsp/pl_formant_nn.c`, `src/dsp/pl_lpc.c`, `src/dsp/pl_wsola.c`,
  `tests/simd_math_test.c`, `ROADMAP.md`, and `docs/STATUS.md` (plus baseline
  files **only** if a measured golden delta actually occurs — and report the
  exact delta and ask/inform explicitly before committing if any golden changes!).
  Do **NOT** touch `third_party/`, `datasets/`, `hosts/`, or `src/core/`.
- **No `git push`**, no Xvfb displays `:99..:106`, no threshold tuning.
- **Feature branch:** Create `feat/package-wp88c-simd-lpc-nn-wsola` from `main`
  (after `WP-89` is merged, or current `main`). Commit locally when all gates
  pass; do NOT push.

---

## Step-by-Step Implementation Plan

### Step 1 — Four New SIMD Primitives in `src/dsp/pl_simd_math.{h,c}`

All four primitives follow the exact same ISA dispatch pattern already in
`pl_simd_math.c` (`pl_simd_active_isa()` honoring `pl_simd_force_isa_for_test()`),
so all three paths (`SCALAR`, `SSE2`, `AVX2`) are compiled and individually
verified by `tests/simd_math_test.c`:

1. **`void pl_simd_dense_f32(const float* x, int nIn, const float* w, const float* b, int nOut, float* y, int applyTanh);`**
   - Computes `y[j] = b[j] + sum_{i=0}^{nIn-1} x[i] * w[(size_t)i * (size_t)nOut + (size_t)j]`
     (row-major `w[nIn][nOut]`, matching `pl_formant_nn.c`), and if `applyTanh != 0`,
     applies `tanhf(y[j])`.
   - **AVX2+FMA path (`__attribute__((target("avx2,fma")))`):**
     - Tile output columns `j0` in blocks of **64 floats** (8 YMM registers
       `acc0..acc7`) when `j0 + 64 <= nOut`:
       - Load `acc0..acc7` from `b[j0 .. j0+63]` once.
       - For `i = 0 .. nIn - 1`: broadcast `vx = _mm256_set1_ps(x[i])`, then run
         8 contiguous `_mm256_fmadd_ps(vx, _mm256_loadu_ps(wRow + 8*t), acc[t])`.
       - If `applyTanh`, apply `tanh_avx2` directly on `acc0..acc7` in registers.
       - Store `y[j0 .. j0+63]` once.
     - Handle remaining `8`-wide chunks (`j0 + 8 <= nOut`) in 1-YMM tiles, and
       any scalar tail (`j < nOut`) cleanly.
   - **SSE2 path (4-wide):**
     - Tile output columns in blocks of **16 floats** (4 XMM registers) with
       outer `for (i = 0; i < nIn; ++i)` and contiguous `_mm_loadu_ps`, plus
       4-wide chunk & scalar tail, followed by `tanh_sse2` when `applyTanh != 0`.
   - **Scalar path:**
     - Initialize `y[0..nOut-1]` from `b[0..nOut-1]`, outer `i`, inner `j`
       contiguous row-major loop, then `tanhf(y[j])` when `applyTanh != 0`.
   - **Vectorized `tanh` accuracy (`tanh_avx2` / `tanh_sse2`):**
     - Clamp `a = |x|` to `[0.0f, 9.0f]` (`tanh(9.0f) == 1.0f` in IEEE-754 float).
     - Small branch (`a < 0.5f`): odd polynomial
       `x * (1.0f + x2 * (-1.0f/3.0f + x2 * (2.0f/15.0f - x2 * (17.0f/315.0f))))`
       (max error `< 2e-7` for `|x| <= 0.5f`, exact `0.0f` at `0.0f`, zero
       cancellation!).
     - Large branch (`a >= 0.5f`): reuse existing `exp_avx2` / `exp_sse2` to
       compute `e = exp(-2.0f * a)`, `t = (1.0f - e) / (1.0f + e)`, restore sign
       bit of `x`.
     - Blend with `mask = (a < 0.5f)`. Handle NaN safely (`!isfinite` → `0.0f`
       for NaN, `±1.0f` for `±Inf`).
     - Required accuracy: `max |simd_tanh(x) - tanhf(x)| <= 2.0e-6f` over all
       `x in [-20, +20]` (and exact `±1.0f` for `|x| >= 9.5f`, `0.0f` at `0.0f`).

2. **`double pl_simd_dot_f64(const double* a, const double* b, int n);`**
   - Computes `sum_{i=0}^{n-1} a[i] * b[i]` in full IEEE-754 `double` precision.
   - **AVX2+FMA path (4-wide `double`, 4 accumulators = 16 doubles/iter):**
     - `acc0..acc3 = _mm256_setzero_pd()`, unrolled 16-wide loop with 4×
       `_mm256_fmadd_pd(_mm256_loadu_pd(...))` to saturate both FMA ports and hide
       4-cycle FMA latency, followed by 4-wide cleanup, horizontal sum, and
       scalar tail.
   - **SSE2 path (2-wide `double`, 2 accumulators = 4 doubles/iter):**
     - `_mm_add_pd(acc, _mm_mul_pd(...))` + tail.
   - **Scalar path:** plain `double` loop.
   - Null/non-positive `n` returns `0.0`.

3. **`void pl_simd_autocorr_f64(const double* x, int n, int maxLag, double* outAcf);`**
   - Computes `outAcf[k] = sum_{i=k}^{n-1} x[i] * x[i - k]` for `k = 0 .. maxLag`
     in full IEEE-754 `double` precision.
   - **AVX2+FMA path (4-wide `double` × 4-lag tiling):**
     - For `k = 0; k + 3 <= maxLag && k + 3 < n; k += 4`:
       - Compute prefix samples `i = k .. k + 2` for lags `k, k+1, k+2` in
         scalar `double`.
       - Loop `i = k + 3; i + 4 <= n; i += 4`: load `vx = _mm256_loadu_pd(x + i)`
         **once**, then FMA against `x + i - k`, `x + i - k - 1`, `x + i - k - 2`,
         `x + i - k - 3` into 4 YMM accumulators (`acc0..acc3`).
       - Horizontal-sum `acc0..acc3` + scalar tail `i .. n - 1` into `outAcf[k..k+3]`.
     - For any remaining lags `k <= maxLag`: compute via `pl_simd_dot_f64(x + k, x, n - k)`
       (or `0.0` if `k >= n`).
   - **SSE2 path (2-wide `double` × 2-lag tiling)** + remaining lags via SSE2 dot.
   - **Scalar path:** exact reference `double` loop.

4. **`float pl_simd_dot_f32(const float* a, const float* b, int n);`**
   - Computes `sum_{i=0}^{n-1} a[i] * b[i]` in `float`.
   - **AVX2+FMA path (8-wide `float`, 2 accumulators = 16 floats/iter)** +
     8-wide cleanup + horizontal sum + scalar tail.
   - **SSE2 path (4-wide `float`, 2 accumulators = 8 floats/iter)** + tail.
   - **Scalar path:** plain `float` loop.

---

### Step 2 — Wire `pl_formant_nn.c` to `pl_simd_dense_f32`

In [`src/dsp/pl_formant_nn.c`](../src/dsp/pl_formant_nn.c):
- `#include "pl_simd_math.h"`.
- Replace `fnn_dense(...)` body with a direct call to
  `pl_simd_dense_f32(x, nIn, w, b, nOut, y, activate)` (or call
  `pl_simd_dense_f32` directly in the layer loop, eliminating the extra
  `bufA`/`bufB` copy by ping-ponging `const float* curIn` and `float* curOut`
  between `bufA` and `bufB`!).
- Preserve all input normalization, `log2f(factor)`, skip connection
  `zsrc[i] + delta[i]`, clamping to `±PL_FNN_K_MAX`, NaN guard, and
  time-based smoothing identically.

---

### Step 3 — Wire `pl_lpc.c` to `pl_simd_autocorr_f64` + Mirrored-Ring `pl_simd_dot_f64`

In [`src/dsp/pl_lpc.c`](../src/dsp/pl_lpc.c):
- `#include "pl_simd_math.h"`.
- **Autocorrelation (`lpc_autocorrelation` and `lpc_shared_autocorrelation`):**
  - Replace the nested `for (k = 0; k <= order; ++k) for (i = k; i < n; ++i)`
    loop with `pl_simd_autocorr_f64(l->tmp, n, l->order, l->acf)` (and
    `pl_simd_autocorr_f64(s->tmp, n, s->order, s->acf)` in the shared variant).
- **Mirrored double-length state buffers in `struct PL_Lpc`:**
  - Change:
    - `double invState[2][PL_LPC_STATE_RING];` → `double invState[2][2 * PL_LPC_STATE_RING];`
    - `double fwdState[2][PL_LPC_STATE_RING];` → `double fwdState[2][2 * PL_LPC_STATE_RING];`
    - `double irHist[2][PL_LPC_IR_TAPS];` → `double irHist[2][2 * PL_LPC_IR_TAPS];`
  - Existing `memset(l->invState[ch], 0, sizeof(l->invState[ch]))`,
    `memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]))`, and
    `memset(l->irHist[i], 0, sizeof(l->irHist[i]))` already clear the full
    doubled arrays automatically!
- **`pl_lpc_analyze()` inverse FIR (lines ~1667-1703):**
  - Before the sample loop, build reversed coefficient array once:
    ```c
    const int ord = l->order;
    double aRev[PL_LPC_ORDER];
    for (k = 0; k < ord; ++k)
        aRev[k] = l->aCur[ord - k];
    ```
  - Inside the sample loop:
    ```c
    const int base = pos + PL_LPC_STATE_RING - (ord - 1);
    e -= pl_simd_dot_f64(aRev, &l->invState[ch][base], ord);
    pos = (pos + 1) & PL_LPC_STATE_MASK;
    l->invState[ch][pos] = x;
    l->invState[ch][pos + PL_LPC_STATE_RING] = x;
    l->invPos[ch] = pos;
    ```
    (Index bounds proof: `0 <= pos <= 127`, `1 <= ord <= 64` ⇒
    `65 <= base <= 191` and `base + ord - 1 = pos + 128 <= 255 < 256`.)
- **`pl_lpc_synthesize()` forward IIR & `useIr` FIR (lines ~1926-2012):**
  - Before Pass 1:
    - If `!useIr`: build `double aRev[PL_LPC_ORDER]; for (k = 0; k < ord; ++k) aRev[k] = a[ord - k];`.
      Whenever `changed && !l->nnEnabled` updates `a[]` mid-block, refresh
      `aRev[0..ord-1]` right there.
    - If `useIr`: build `double irRev[PL_LPC_IR_TAPS]; for (k = 0; k < PL_LPC_IR_TAPS; ++k) irRev[k] = l->ir[PL_LPC_IR_TAPS - 1 - k];`.
  - In `!useIr` branch:
    ```c
    const int base = pos + PL_LPC_STATE_RING - (ord - 1);
    y += pl_simd_dot_f64(aRev, &l->fwdState[ch][base], ord);
    if (!isfinite(y) || fabs(y) > 1.0e6)
        y = 0.0;
    pos = (pos + 1) & PL_LPC_STATE_MASK;
    l->fwdState[ch][pos] = y;
    l->fwdState[ch][pos + PL_LPC_STATE_RING] = y;
    l->fwdPos[ch] = pos;
    ```
  - In `useIr` branch:
    ```c
    int idx = l->irPos;
    l->irHist[ch][idx] = e;
    l->irHist[ch][idx + PL_LPC_IR_TAPS] = e;
    acc = pl_simd_dot_f64(irRev, &l->irHist[ch][idx + 1], PL_LPC_IR_TAPS);
    ```
    (Index bounds proof: `0 <= idx <= 255` ⇒ `idx + 1 >= 1` and
    `idx + 256 <= 511 < 512`; `irHist[idx + 256] == e` pairs with
    `irRev[255] == l->ir[0]`.)

---

### Step 4 — Wire `pl_wsola.c` to Linearized SIMD Stage-1 Correlation + Glide Fast Path

In [`src/dsp/pl_wsola.c`](../src/dsp/pl_wsola.c):
- `#include "pl_simd_math.h"`.
- **Stage 1 in `wsola_find_best_start()` (lines ~388-411):**
  - Let `nT = (H + 3) / 4` (number of decimated template samples `k = 0, 4, 8, ... < H`),
    `nCand = (int)((hiD - dStart) / 4) + 1`, and `nTotal = nCand + nT - 1`.
  - When `nT > 0 && nT <= 512 && nTotal <= 2560` (covers every sample rate from
    8 kHz up to 192 kHz on the stack with zero heap allocation; larger exotic
    rates fall back to the existing ring-buffer loop):
    - Decimate template once:
      ```c
      float tpl[512];
      float cand[2560];
      double prefE[2561];
      int m;
      for (m = 0; m < nT; ++m)
          tpl[m] = ring[(nat + (long long)m * 4LL) & mask];
      prefE[0] = 0.0;
      for (m = 0; m < nTotal; ++m) {
          const float cv = ring[(nom + dStart + (long long)m * 4LL) & mask];
          cand[m] = cv;
          prefE[m + 1] = prefE[m] + (double)cv * (double)cv;
      }
      ```
    - Loop over candidates `m = 0 .. nCand - 1` (`d = dStart + 4 * m`):
      ```c
      const float dot = pl_simd_dot_f32(tpl, &cand[m], nT);
      const float eC  = (float)(prefE[m + nT] - prefE[m]);
      const float dn  = (float)(dStart + (long long)m * 4LL) * invW;
      const float score = dot / sqrtf(eT * eC + 1.0e-12f) - 0.01f * (dn * dn);
      ```
    - Note: `prefE` in `double` guarantees zero floating-point drift in `eC`,
      matching the scalar sum to `< 1e-6` while eliminating both the inner
      `& mask` ring lookups AND half the inner-loop FLOPs!
- **Per-sample factor smoothing in `pl_wsola_voice_process_with_ref()` (lines ~496-509):**
  - Hoist `const double logTgt = log2(v->factorTarget);` once before the sample
    loop (only when `v->glideMs > 0.0`).
  - Inside the loop: if `v->fresh || v->glideMs <= 0.0 || fabs(v->factorCur - v->factorTarget) < 1.0e-12`,
    set `v->factorCur = v->factorTarget;` directly (eliminating 3,072 redundant
    `log2`/`exp2` calls per block across 8 steady voices!).

---

### Step 5 — Unit Tests, Benchmarks, Sanitizers & Gates

1. **Extend `tests/simd_math_test.c` (`SM6–SM9`):**
   - **SM6 (`pl_simd_dense_f32` + `tanh`):** Test all 3 ISAs (`SCALAR`, `SSE2`,
     `AVX2`) on real Formant-NN shapes (`65->64`, `64->128`, `128->64`, `64->64`)
     AND non-multiple-of-8 edge shapes (`13->19`, `1->1`, `7->65`, `0->64`),
     with both `applyTanh = 0` and `applyTanh = 1`, including large inputs
     `±20`, `0`, subnormals, and NaN/Inf guards. Assert `max |simd - ref| <= 3e-6f`
     (linear `<= 2e-5f` for large dot sums) and finite output.
   - **SM7 (`pl_simd_dot_f64`):** Test all 3 ISAs for lengths `0, 1, 3, 4, 7, 15, 16, 63, 64, 65, 256, 257`.
     Assert `max |simd - scalar| <= 1e-12`.
   - **SM8 (`pl_simd_autocorr_f64`):** Test all 3 ISAs on realistic 2048-sample
     windowed vocal signals (`maxLag = 64`, plus odd `maxLag = 1, 3, 5, 17`).
     Assert `max |simd[k] - scalar[k]| <= 1e-11 * (1 + |scalar[0]|)`.
   - **SM9 (`pl_simd_dot_f32`):** Test all 3 ISAs for lengths `0, 1, 7, 8, 15, 16, 120, 127, 257`.
     Assert `max |simd - scalar| <= 5e-5f`.
2. **Run all mandatory builds & tests:**
   - Core + tests (with `PL_ENABLE_FORMANT_NN=ON`, plus DPF build):
     - `simd_math`, `formant_nn`, `lpc_tracking`, `lpc_inverse`, `lpc_jitter`,
       `lpc_shared_debug`, `lpc_env`, `wsola`, `multires`, `dpf_adapter`,
       `dpf_viz`, `offline_render`, `instance_render`, `ab_null`, `router`,
       `factor_source`, `unified_mode`, `hop_stagger`, `fft_simd`, `rt_load`.
   - **ASan/UBSan** run on `simd_math`, `formant_nn`, `lpc_inverse`, `lpc_tracking`,
     `wsola`, `multires`, `dpf_adapter` (0 errors, 0 leaks, 0 RT-guard hits).
   - **Check compile flags:** Verify `pl_simd_math.c`, `pl_lpc.c`,
     `pl_formant_nn.c`, `pl_wsola.c` compile cleanly with `-Wall -Wextra`, NO
     `-march=native`, NO `-ffast-math`.
   - **Golden / baseline policy (`AGENTS.md`):**
     - Check `git diff -- tests/baseline/` after running `offline_render`,
       `instance_render`, `router`, `factor_source`.
     - Expect `offline_render` and `instance_render` to stay PASS (or if any
       tiny `~1e-6` float-rounding diff appears in a WSOLA/Formant-NN row,
       measure exact dB/RMS delta and **ask before updating any golden**!).
3. **Re-run `tmp/prof_wp88c` after implementation** (against the newly built
   Release `libpl_*.a`) and record exact Before vs After numbers for every
   component and 8-voice scenario in `docs/STATUS.md` and `ROADMAP.md` (`WP-88c`).
4. **Local commit (NO `git push`):**
   - Commit cleanly on `feat/package-wp88c-simd-lpc-nn-wsola`.
   - Report exact before/after profiling tables, all test gates, and any golden
     impact in German following `AGENTS.md`.
