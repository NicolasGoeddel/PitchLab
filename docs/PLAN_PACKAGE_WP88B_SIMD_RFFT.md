# Implementation Plan — Package WP-88b: Portable Pure-C11 SIMD Power-of-2 Real-FFT (`pl_fft_simd`)

- **Base branch:** Branch off `main` AFTER `WP-88a` is merged (`feat/package-wp88b-simd-rfft`).
- **Motivation & Step-0 Baseline (`tmp/prof_vocoder_stages`, KissFFT scalar `pl_rfft`):**
  - `N = 1024`: `pl_rfft_forward = 6.88 us`, `pl_rfft_backward = 6.67 us` (`13.55 us` / pair)
  - `N = 2048`: `pl_rfft_forward = 11.77 us`, `pl_rfft_backward = 11.72 us` (`23.49 us` / pair)
  - `N = 4096`: `pl_rfft_forward = 28.20 us`, `pl_rfft_backward = 27.78 us` (`55.98 us` / pair)
  - All 5 hot engines in PitchLab (`sparta_pitch_shift`, `pl_multires`, `pl_formant`, `pl_psync`, `pl_beatbox_sep`, `pl_pitch_detect`) already go through `pl_rfft_create` / `pl_rfft_forward` / `pl_rfft_backward` with power-of-2 sizes (`64 <= N <= 16384`).
  - Replacing scalar KissFFT with a **100 % own pure-C11 Stockham Radix-4 / Radix-2 SIMD Real-FFT** (8-wide AVX2+FMA runtime dispatch, 4-wide SSE2 baseline, KissFFT fallback for non-power-of-2 or non-x86) accelerates the ENTIRE plugin at once under **100 % own AGPL-3.0-or-later license** with zero third-party dependencies!
- **Hard Constraints (`AGENTS.md` & `ROADMAP.md` §6):**
  - **NO `-march=native` and NO `-ffast-math`!** Use GCC/Clang `__attribute__((target("avx2,fma")))` + runtime `__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")`, universal x86-64 SSE2 baseline, and KissFFT fallback for non-x86 or non-power-of-2 `N`.
  - Exact same public API & scaling convention as existing `src/dsp/pl_fft.{h,c}`:
    - `pl_rfft_forward(h, td, fd)`: unnormalized real-to-complex DFT (`fd[0..N/2]`), `|SIMD - KissFFT| < 2e-5 * peak`.
    - `pl_rfft_backward(h, fd, td)`: inverse complex-to-real DFT scaled by **`1 / N`** (`td[0..N-1]`), `|SIMD - KissFFT| < 2e-5 * peak`.
  - Zero allocations, locks, or logs in `pl_rfft_forward` / `pl_rfft_backward` (all 32-byte-aligned scratch buffers & twiddle tables preallocated in `pl_rfft_create`, freed in `pl_rfft_destroy`).
  - Zero parameter-contract changes, zero latency changes, zero UI changes!
  - Dedicated unit test `tests/fft_simd_test.c` (label `core`).
  - Do NOT touch `third_party/` or `datasets/`. No `git push`.

---

## 1. Pure-C11 SIMD Real-FFT Architecture (`src/dsp/pl_fft_simd.{h,c}` + `src/dsp/pl_fft.c`)

Add `src/dsp/pl_fft_simd.h` and `src/dsp/pl_fft_simd.c` (added to `pl_fft` target in `CMakeLists.txt`).

### 1.1 Algorithm: Split-Complex (SoA) Stockham Radix-4 / Radix-2 on `M = N / 2`
Standard real-FFT reduction (`N` real floats -> `M = N / 2` complex numbers):
1. **Forward (`pl_rfft_forward`, real `td[0..N-1]` -> complex `fd[0..N/2]`):**
   - De-interleave `td[2*m]` into `reA[m]` and `td[2*m+1]` into `imA[m]` (`m = 0..M-1`) using SIMD shuffle/deinterleave (`_mm256_shuffle_ps` / `_mm_shuffle_ps`) -> **Struct-of-Arrays (SoA)** layout `(re[], im[])` where every SIMD butterfly loads 8 reals + 8 imags contiguously with **zero intra-register shuffles**!
   - Run **Stockham auto-sort Radix-4 complex FFT** of length `M = N / 2` (ping-pong between 32-byte-aligned `(reA, imA)` and `(reB, imB)`):
     - No bit-reversal permutation pass needed!
     - Use Radix-4 stages for factors of 4 (and 1 final/initial Radix-2 stage when `M` is an odd power of 2, e.g. `N = 2048 -> M = 1024 = 4^5` is pure Radix-4; `N = 4096 -> M = 2048 = 2 * 4^5` is 1 Radix-2 + 5 Radix-4!).
     - All twiddle factors `(wr, wi)` are precomputed in stage-contiguous flat arrays during `pl_rfft_create()` so inner loops stream linearly from L1 cache!
     - Inner butterfly uses **FMA** (`_mm256_fmadd_ps` / `_mm256_fmsub_ps`) on AVX2 and `_mm_mul_ps`/`_mm_add_ps` on SSE2.
   - **Real-FFT post-unpack (`M -> N/2 + 1`):**
     - Combine `Z[k]` and `conj(Z[M - k])` with precomputed half-spectrum twiddles `W_N^k = cos(2*pi*k/N) - j*sin(2*pi*k/N)` (vectorized!) to produce exact `fd[0..N/2]`, with `fd[0] = (re[0] + im[0], 0)` and `fd[N/2] = (re[0] - im[0], 0)`.
2. **Backward (`pl_rfft_backward`, complex `fd[0..N/2]` -> real `td[0..N-1]` scaled by `1/N`):**
   - **Real-IFFT pre-pack (`N/2 + 1 -> M`):**
     - Exact inverse of unpack: reconstruct `Z[k]` for `k = 0..M-1` into SoA `(reA, imA)` (vectorized!).
   - Run **Stockham Radix-4 / Radix-2 inverse complex FFT** of length `M` (same butterflies with flipped twiddle sign / conjugated imaginary signs).
   - Interleave `(reOut[m], imOut[m])` multiplied by `scale = 1.0f / (float)N` (or `0.5f / (float)M` — verify exact `1/N` scaling!) directly into `td[2*m]`, `td[2*m+1]` using SIMD unpack/interleave!

### 1.2 Alignment & Fallback Hygiene
- Use portable aligned allocation helper (`posix_memalign` on POSIX / `_aligned_malloc` on Windows, or manual 32-byte alignment over `malloc` storing original pointer — manual 32-byte aligned wrapper is 100 % pure C11 portable with zero POSIX feature-test macro issues!).
- In `src/dsp/pl_fft.c`:
  - Inside `pl_rfft_create(h, N)`: if `N` is a power of 2 in `[64, 16384]` AND `pl_fft_simd_available()`, create the SIMD RFFT plan; otherwise fall back transparently to KissFFT `kiss_fftr`.
  - Keep `pl_fft_create` (complex FFT, if still used by any legacy test) untouched on KissFFT.

---

## 2. Verification, Benchmarks & Gates

1. **New C11 unit test (`tests/fft_simd_test.c`, registered in `tests/CMakeLists.txt` with label `core`):**
   - **FS1 (Forward accuracy vs KissFFT):** For `N = 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384`, compare `pl_rfft_forward` (both SSE2 and AVX2 paths!) against KissFFT on impulse, multi-sine, and deterministic noise. Gate: `max |SIMD - KissFFT| / peak < 2e-5` (expected `~1e-6`).
   - **FS2 (Backward accuracy vs KissFFT):** Same sizes `64..16384` on complex random/harmonic spectra, verify `max |SIMD - KissFFT| / peak < 2e-5` AND verify `1/N` roundtrip `backward(forward(x)) == x` to `< 2e-6`!
   - **FS3 (Edge cases):** All-zeros, DC-only, Nyquist-only, non-power-of-2 fallback (e.g. `N = 300`), odd/unaligned caller buffers (`td + 1`).
   - **FS4 (RT-guard):** 0 allocations inside `pl_rfft_forward` / `pl_rfft_backward`.
2. **Speedup Proof (Before vs. After):**
   - Run `tmp/prof_vocoder_stages` — target: `pl_rfft_forward` & `pl_rfft_backward` **>= 2.5x faster** than KissFFT at `N = 1024, 2048, 4096`!
   - Run `tmp/bench_wp85_exact` against rebuilt `build-dpf/libpl_*.a` and report the complete **WP-85b -> WP-88a -> WP-88b** CPU comparison table across all 12 `8v OS=8x` and `OS=4x` scenarios!
3. **Mandatory builds & full regression suite:**
   - `make dpf` (Release — confirm NO `-march=native`, NO `-ffast-math`).
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations).
   - `make` (JUCE Release).
   - Full `ctest` suite (`fft_simd_test`, `simd_math_test`, `hop_stagger_test`, `ab_null`, `formant`, `unified_mode`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `dpf_adapter`, `harmony_test`, `chord_detect`, `humanize_test`, `pitch_detect` tests, `beatbox` tests).
   - `params_golden.txt` untouched; if float ULP rounding shifts any audio/hash golden (`< 0.01 dB` RMS), verify RMS/Peak parity, update with WP-88b comments, and explicitly report every changed file & delta.
4. **Docs & commit:**
   - Update `ROADMAP.md` (`WP-88 ✅️` with final measured numbers) and `docs/STATUS.md`.
   - Commit locally on `feat/package-wp88b-simd-rfft` (**NO `git push`**).
