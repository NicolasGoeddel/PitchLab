# Implementation Plan — Package WP-85b: Fix `/16 -> /8` Stagger Bug & Switch `sparta_pitch_shift` to Real-FFT (`pl_rfft`)

- **Base branch:** Continue directly on `feat/package-wp85-hop-stagger-rfft` (at `3504b81` + this plan commit).
- **Step-0 Baseline Measurements on User's Exact Live Setting (`build-dpf` with `PL_ENABLE_FORMANT_NN=ON`, 8 voices, 48 kHz, Quantum 128 = `2667 us` budget, `tmp/bench_wp85_exact.c`):**

| Scenario (8v, 48 kHz, Q128 = 2667 us) | Mean | p50 | p95 | MAX (% budget) | >100 % |
|---|---:|---:|---:|---:|---:|
| `Vocoder 8v 2048 OS=8x Form=Off  Cls BB=Off` | 20.7 % (552 us) | 927 us | 1292 us | 58.9 % (1572 us) | 0 |
| `Vocoder 8v 2048 OS=8x Form=Pres NN  BB=NN`  | 29.5 % (786 us) | 1279 us | **1800 us (67.5 %)** | **106.6 % (2842 us)** | **1** |
| `Vocoder 8v 4096 OS=8x Form=Pres NN  BB=NN`  | 30.3 % (809 us) | 1301 us | **1874 us (70.3 %)** | **116.6 % (3111 us)** | **1** |
| `MultiRs 8v 2048 OS=8x Form=Off  Cls BB=Off` | **38.3 % (1022 us)** | 974 us | 1328 us | 63.3 % (1687 us) | 0 |
| `MultiRs 8v 2048 OS=8x Form=Pres NN  BB=NN`  | **52.1 % (1390 us)** | 1344 us | **1625 us (60.9 %)** | **135.0 % (3601 us)** | **1** |
| `MultiRs 8v 4096 OS=8x Form=Pres NN  BB=NN`  | **54.4 % (1452 us)** | 1390 us | **1823 us (68.4 %)** | **132.2 % (3524 us)** | **1** |

- **Two Root Causes Proven:**
  1. **Bug in `src/dsp/pl_voice_pool.c:616` (`/ PL_MAX_VOICES` = `/ 16` instead of `/ 8`):** `kPlVoiceHopBitRev8` yields `0..7`, so dividing by `16` packs all 8 voices into `[0 .. step/2)`. At `Vocoder FFT=2048 OS=8x` (`step = 256`), ALL 8 voices still fire in the exact same 128-sample block (zero staggering!).
  2. **Complex FFT (`pl_fft`) in `src/dsp/sparta_pitch_shift.c`:** All 8 voices (and 16 internal instances in `Multi-Res 8v`) run full complex-to-complex `pl_fft_forward` + `pl_fft_backward` on 100 % real audio, accounting for **74 %** of total CPU in `Multi-Res 8v OS=8x`.

- **Hard Constraints (`AGENTS.md`):**
  - Pure C11 in `src/dsp/`. Zero allocations/locks/logs in audio thread.
  - Zero parameter-contract changes (`tests/baseline/params_golden.txt` untouched!).
  - Zero extra latency (`ST1–ST4` exact `fftFrameSize` sample latency preserved!).
  - User has **explicitly approved** switching `sparta_pitch_shift.c` to `pl_rfft`, updating `tests/ab_null_test.c` to a strict float-rounding tolerance (`max |A-B| < 1e-4`, ~`-80..-100 dB`, inaudible) against the legacy complex SAF reference, and regenerating `offline_render.txt` / `instance_render.txt` (reporting exact RMS/Peak deltas).
  - Do NOT touch `third_party/` or `datasets/`. No `git push`.

---

## 1. Fix `/16 -> /8` Stagger Bug (`src/dsp/pl_voice_pool.c`)

In `src/dsp/pl_voice_pool.c:612-632`:
- Replace:
  ```c
  int off = (step > 0) ? (slotPos * step) / PL_MAX_VOICES : 0;
  if (v == 1 && step >= 1024)
      off = step / 2;
  ```
  with the clean 8-slot lattice (matching `pl_multires.c`!):
  ```c
  int off = (step > 0) ? (slotPos * step) / 8 : 0;
  ```
  *(For voices `8..15` if ever used beyond 8 voices, `v & 7` cycles cleanly or use a 16-slot bit-reversed table ONLY if `v >= 8` — e.g. `((v < 8) ? (slotPos * step) / 8 : ((slotPos * 2 + 1) * step) / 16)` so voices `0..7` ALWAYS span the full `[0 .. 7/8]` hop cleanly!)*
- Notice:
  - Voice `0` (`slotPos = 0`) -> `off = 0`.
  - Voice `1` (`slotPos = 4`) -> `off = step / 2` (**automatically** `0/50 %` for ALL `step`, keeping `unified_mode` TRANS green at `0.412` without any special-case hack!).
  - `Vocoder 2048 OS=8x` (`step = 256`): voices `0..7` split evenly `4 + 4` across both 128-sample blocks instead of `0 + 8`!
  - `Vocoder 2048 OS=4x` (`step = 512`): voices `0..7` split evenly `2 + 2 + 2 + 2` across all 4 blocks instead of `0 + 0 + 4 + 4`!
  - `Vocoder 4096 OS=4x` (`step = 1024`): voices `0..7` split `1` per block across all 8 blocks!

---

## 2. Switch `sparta_pitch_shift.c` from Complex `pl_fft` to Real `pl_rfft`

In `src/dsp/sparta_pitch_shift.c`:
1. **Buffers & FFT handle (`sparta_pitchShift_create` / `destroy`):**
   - Replace `pl_fft_create(&h->hFFT, fftFrameSize)` -> `pl_rfft_create(&h->hFFT, fftFrameSize)` and `pl_fft_destroy` -> `pl_rfft_destroy`.
   - Change `float_complex** gFFTworksp_td` -> `float** gFFTworksp_td` (`calloc2d(nCH, fftFrameSize, sizeof(float))` — half the memory!).
   - `float_complex** gFFTworksp_fd` only needs `fftFrameSize / 2 + 1` complex elements per channel (`calloc2d(nCH, fftFrameSize / 2 + 1, sizeof(float_complex))` — half the memory!).
2. **Forward FFT (around line 774):**
   ```c
   for (k = 0; k < h->fftFrameSize; k++)
       h->gFFTworksp_td[ch][k] = h->gInFIFO[ch][k] * h->window[k];
   pl_rfft_forward(h->hFFT, h->gFFTworksp_td[ch], h->gFFTworksp_fd[ch]);
   ```
   - `gFFTworksp_fd[ch][0 .. fftFrameSize2]` is **mathematically identical** to the positive half of `pl_fft_forward` (full complex real + imaginary = full magnitude + full phase -> Phase-Locking & Region-Locking work identically!).
3. **Backward IFFT (around lines 1303-1317) — EXACT MATHEMATICAL SCALING IDENTITY:**
   - Remove the old loop zeroing `fftFrameSize2 + 1 .. fftFrameSize - 1` (no longer exists!).
   - Because `magn = 2.0f * sqrtf(re^2 + im^2)` already carries the factor `2` for interior bins `1 .. N/2-1`, and `pl_rfft_backward` implicitly adds the conjugate negative frequencies (`2 * Re(X[k] * e^{+jwk})` for `1 <= k < N/2`, `1 * Re(X[k])` for `k = 0` and `k = N/2`):
     ```c
     /* Match exact one-sided complex IFFT scaling at DC & Nyquist, then 0.5x on output: */
     h->gFFTworksp_fd[ch][0] = cmplxf(2.0f * crealf(h->gFFTworksp_fd[ch][0]), 0.0f);
     h->gFFTworksp_fd[ch][fftFrameSize2] = cmplxf(2.0f * crealf(h->gFFTworksp_fd[ch][fftFrameSize2]), 0.0f);
     pl_rfft_backward(h->hFFT, h->gFFTworksp_fd[ch], h->gFFTworksp_td[ch]);
     ```
   - And in the OLA accumulation loop:
     ```c
     const float olaGain = 0.5f * h->olaScale * h->outputGain;
     for (k = 0; k < h->fftFrameSize; k++) {
         float val = h->gOutputAccum[ch][k]
                   + olaGain * h->window[k] * h->gFFTworksp_td[ch][k];
         if (fabsf(val) < 1e-30f)
             val = 0.0f;
         h->gOutputAccum[ch][k] = val;
     }
     ```
   - **Double-check:** At every bin `k = 0 .. N/2`, `0.5 * pl_rfft_backward` equals `crealf(pl_fft_backward(one-sided))` **identically** up to ~`1e-6` float rounding! Verify this directly in `ab_null` (expected max `|A - B|` ~`1e-6 .. 1e-5`, i.e. `-100 .. -120 dB`!).

---

## 3. Update `tests/ab_null_test.c` & Regenerate Affected Audio Goldens

1. **`tests/ab_null_test.c`:**
   - Measure actual `maxDiff` between `pl_rfft` PitchLab engine and legacy complex-FFT SAF reference across all `ab_null` cases.
   - Update `ab_null_test.c` criterion (with clear comment referencing WP-85b & `AGENTS.md`): pass when `!isnan` and `maxDiff <= 1.0e-4` (equivalently `< -80 dB` peak difference; verify actual measured `maxDiff` is `~1e-6 .. 2e-5` and report it!).
2. **`offline_render.txt` & `instance_render.txt`:**
   - Regenerate via `PL_UPDATE_BASELINES=1` if float rounding from `pl_rfft` changes bit-hashes; verify RMS & Peak deltas on EVERY scenario (`mono_unity`, `mono_seven`, `poly_midi`, `mix_drywet`, `free`, etc.) are inaudible (`< 0.05 dB` RMS) and report the exact deltas!
   - Confirm `tests/baseline/params_golden.txt` is **100 % unchanged**!

---

## 4. Verification & Before/After Benchmark (`build-dpf` with `FORMANT_NN=ON`)

1. Rebuild `build-dpf` (`make dpf`) AND `build-test`.
2. Re-run `tmp/bench_wp85_exact.c` linked against rebuilt `build-dpf/libpl_*.a` and report the full **before (`3504b81`) -> after** table for all 12 `8v OS=8x` and `OS=4x` scenarios (with `Formant NN + Beatbox NN` active!).
3. Run:
   - `make dpf` (Release)
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations)
   - `make` (JUCE Release)
   - `ctest --test-dir build-test -R "^(hop_stagger_test|formant|ab_null|offline_render|instance_render|staccato_dynamics|latency_matrix|unified_mode|params_contract|parameters_doc_up_to_date|ui_param_coverage|dpf_adapter|harmony_test|chord_detect|humanize_test)$" --output-on-failure`
4. Update `ROADMAP.md` (`WP-85 ✅️`) and `docs/STATUS.md` with the final `8v OS=8x` before/after numbers, commit locally on `feat/package-wp85-hop-stagger-rfft` (**NO `git push`**).
