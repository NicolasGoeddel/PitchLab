# Implementation Plan — Package WP-85: Hop-Burst Staggering, Real-FFT Cepstrum & Peak-Aware DSP Meter

- **Base branch:** `main` (at `8192770` + plan commit). Create feature branch `feat/package-wp85-hop-stagger-rfft`.
- **Step-0 Baseline Measurements (ALREADY MEASURED on 48 kHz, Quantum 128 = `2667 us` deadline, Release `-O3`, `tmp/bench_wp85_blocks.c`):**

| Scenario (48 kHz, Quantum 128 = 2667 us) | Mean | p50 | p95 | MAX (% budget) | >100 % |
|---|---:|---:|---:|---:|---:|
| `Multi-Res 4v FFT=4096 OS=4x Formant=Off` | 236 us (8.8 %) | 234 us | 1084 us | 1125 us (42.2 %) | 0/512 |
| `Multi-Res 4v FFT=4096 OS=4x Formant=Pres` | 378 us (14.2 %) | 372 us | 1271 us | 1329 us (49.8 %) | 0/512 |
| `Multi-Res 8v FFT=4096 OS=4x Formant=Off` | 460 us (17.2 %) | 438 us | 2145 us | **3040 us (114.0 %)** | **1/512** |
| `Multi-Res 8v FFT=4096 OS=4x Formant=Pres` | 649 us (24.3 %) | 621 us | 2390 us | **2898 us (108.7 %)** | **3/512** |
| `Vocoder 8v FFT=2048 OS=4x Formant=Off` | 260 us (9.7 %) | 45 us | 970 us | 1243 us (46.6 %) | 0/512 |
| `Vocoder 8v FFT=2048 OS=4x Formant=Pres` | 367 us (13.8 %) | 44 us | 1376 us | **1759 us (66.0 %)** | 0/512 |
| `Vocoder 8v FFT=4096 OS=4x Formant=Off` | 245 us (9.2 %) | 44 us | 1722 us | **1792 us (67.2 %)** | 0/512 |
| `Vocoder 8v FFT=4096 OS=4x Formant=Pres` | 359 us (13.5 %) | 44 us | 2631 us | **2853 us (107.0 %)** | **11/512** |

- **Root Cause Proven:**
  1. **Hop-Burst (4.8x - 7.9x Peak/Mean ratio):** Every voice `v = 0..7` initializes `gRover = inFifoLatency`, so ALL active voices fire their FFT hops in the EXACT same 128-sample block while 3-7 intermediate blocks sit near idle (`44 us`).
  2. **Complex FFT on Real Cepstrum (`src/dsp/pl_formant.c`):** `pl_formant_estimate()` runs two full complex FFTs (`pl_fft_backward` + `pl_fft_forward`) on a real, even-symmetric log-magnitude spectrum! Switching `pl_formant.c` to `pl_rfft` cuts cepstrum FFT CPU nearly in half.
  3. **Slow DSP Meter Attack (`hosts/dpf/PitchLabDpfPlugin.cpp:664`):** A 50 ms EMA attack hides 107 % single-block deadline bursts as "~25-53 %", misleading the user about Xrun headroom.

- **Hard Constraints (`AGENTS.md`):**
  - Pure C11 in `src/dsp/` and `src/core/`. Zero allocations/locks/logs in audio path.
  - **ZERO latency change** (exact `fftFrameSize` sample latency preserved to 0 samples for every staggered voice — proven below!).
  - **ZERO parameter-contract changes** (`PL_PARAM_COUNT` stays `56`; `tests/baseline/params_golden.txt` MUST NOT change!).
  - **`ab_null` MUST remain 100 % bit-identical** (Voice 0 keeps `hopPhaseOffset = 0` and `sparta_pitch_shift.c` keeps its existing `pl_fft`!).
  - **Explicit Golden Policy (`offline_render` / `instance_render`):** Mono scenarios (`mono_unity`, `mono_seven`, `free`) MUST remain **100 % bit-identical**. Multi-voice poly scenarios (`poly_midi`, `mix_drywet`) have voices `1..7` on staggered STFT hop phases; if their bit-hashes change while RMS/Peak stay equivalent (inaudible, `< 0.1 dB`), regenerate ONLY those poly baselines via `PL_UPDATE_BASELINES=1` and **explicitly report the exact changed golden files and RMS/Peak deltas** in the final summary (never silently!).
  - Do NOT touch `third_party/DPF/` or `datasets/`. No `git push`.

---

## 1. Zero-Latency Bit-Reversed Hop-Burst Staggering (`sparta_pitch_shift`, `pl_multires`, `pl_voice_pool`)

### 1.1 Exact Latency-Invariance Proof (Verify in Unit Test!)
In `src/dsp/sparta_pitch_shift.c`:
- `stepSize = fftFrameSize / osamp`, `inFifoLatency = fftFrameSize - stepSize`.
- For any `0 <= offset < stepSize`, initializing `gRover[ch] = inFifoLatency + offset`:
  - Input `x[0]` is written to `gInFIFO[inFifoLatency + offset]`.
  - First hop triggers at `t1 = stepSize - offset` (placing `x[0]` at `gOutputAccum[inFifoLatency + offset]`, then shifting left by `stepSize`).
  - After `osamp` hops (`t = fftFrameSize - offset`), `x[0]` has shifted left by `(osamp - 1) * stepSize = inFifoLatency` to `gOutputAccum[offset]` and is copied to `gOutFIFO[offset]`, while `gRover` wraps to `inFifoLatency`.
  - `gOutFIFO[offset]` is read out `offset` samples later at **`t = (fftFrameSize - offset) + offset = fftFrameSize`**!
  - **Exact `0.000`-sample latency difference** for every `offset` in `[0, stepSize - 1]`, and `gRover[ch] - inFifoLatency` stays strictly within `[0, stepSize - 1]` (zero out-of-bounds!).

### 1.2 `src/dsp/sparta_pitch_shift.{h,c}`
- Add `int hopPhaseOffset;` to `sparta_pitchShift_data` (default `0` in `sparta_pitchShift_create`, so standalone/voice-0 behavior is **100 % bit-identical**).
- Add public setter in `sparta_pitch_shift.h` / `sparta_pitch_shift.c`:
  ```c
  /* WP-85: Stagger initial STFT hop phase within [0, stepSize - 1].
   * Preserves exact fftFrameSize latency while spreading multi-voice FFT bursts
   * across audio blocks. Call on control thread (prepare/reset), not mid-audio. */
  void sparta_pitchShift_setHopPhaseOffset(void* const hSmb, int offsetSamples);
  ```
  - Clamps `offsetSamples` into `[0, h->stepSize - 1]` (or `0` if `stepSize <= 1`).
  - Stores `h->hopPhaseOffset = offsetSamples;` and sets `h->gRover[ch] = h->inFifoLatency + h->hopPhaseOffset;` for all channels.
- **CRITICAL:** Inside `sparta_pitchShift_reset(void* const hSmb)`:
  - Initialize `h->gRover[i] = h->inFifoLatency + h->hopPhaseOffset;` (NOT `h->inFifoLatency`!), so voice reactivations and resets **permanently preserve** the hop stagger and never resynchronize into a burst!

### 1.3 `src/dsp/pl_multires.{h,c}`
- Add public setter in `pl_multires.h` / `pl_multires.c`:
  ```c
  /* WP-85: Spread long-band and short-band STFT hop phases across voices. */
  void pl_multires_voice_set_hop_stagger(PL_MultiresVoice* v,
                                         int slotIndex, int nSlots);
  ```
- Use bit-reversed slot mapping for up to 8 slots:
  `static const int kBitRev8[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };`
  - Why bit-reversed?
    - 1 active voice (`v=0`): slot `0` -> offset `0` (**bit-identical!**).
    - 2 active voices (`v=0,1`): slots `0, 4` -> `0 %`, `50 %` of hop.
    - 4 active voices (`v=0..3`): slots `0, 4, 2, 6` -> `0 %, 25 %, 50 %, 75 %` (1 voice every 2nd block at `hop=1024`!).
    - 8 active voices (`v=0..7`): all 8 slots `0..7` -> `0, 128, 256, 384, 512, 640, 768, 896` (**exactly 1 voice per 128-sample block!**).
  - For `v->longEng`: `stepLong = v->fftLong / v->osamp`, `offLong = (slotPos * stepLong) / 8`.
  - For `v->shortEng`: `stepShort = v->fftShort / v->osamp`, `offShort = (((slotPos + 1) & 7) * stepShort) / 8` (except when `slotIndex == 0`: keep `offShort = 0` so voice 0 remains 100 % identical to single-voice baseline!).
  - Note: Check `v->shortDelay` (`v->fftLong - v->fftShort`) — since BOTH `longEng` and `shortEng` preserve their exact nominal latencies (`fftLong` and `fftShort`) to 0 samples, `shortDelay` remains 100 % exact!

### 1.4 `src/dsp/pl_voice_pool.c`
In `pl_voice_pool_prepare()` (around lines 596-635, right after creating `vo->engine`, `vo->multires`, and `vo->multiresLpc` for voice `v = 0..PL_MAX_VOICES-1`):
- Compute bit-reversed slot `slotPos = kBitRev8[v & 7]`.
- For `vo->engine`:
  - `step = pool->fftSize / pool->osamp;`
  - `sparta_pitchShift_setHopPhaseOffset(vo->engine, (slotPos * step) / PL_MAX_VOICES);`
- For `vo->multires`:
  - `pl_multires_voice_set_hop_stagger(vo->multires, v, PL_MAX_VOICES);`
- For `vo->multiresLpc` (if non-NULL):
  - `pl_multires_voice_set_hop_stagger(vo->multiresLpc, v, PL_MAX_VOICES);`

---

## 2. Real-FFT (`pl_rfft`) in Cepstrum Formant Estimator (`src/dsp/pl_formant.c`)

In `src/dsp/pl_formant.c`:
- Currently `f->hFFT` is a full complex FFT (`pl_fft_create(&f->hFFT, fftSize)`), and `pl_formant_estimate()` fills conjugate-symmetric complex buffer `a[0..N-1]` with real log-magnitudes (`imag = 0`), runs `pl_fft_backward(a -> b)` (complex IFFT of a real even sequence -> real even cepstrum!), lifters `b[0..lifterLen]` symmetrically, and runs `pl_fft_forward(b -> a)` (complex FFT of a real even sequence -> real even log-envelope!).
- **Replace with real FFT (`pl_rfft_create(&f->hRfft, fftSize)`):**
  - Preallocate `float* tdBuf` (`N` floats) and `float_complex* fdBuf` (`N/2 + 1` complexes) in `pl_formant_create()` (replace `bufA`/`bufB`, zero allocs in audio path!).
  - Step 1: Fill `fdBuf[k] = cmplxf(l, 0.0f)` for `k = 0..n2` (`fdBuf[0] = fdBuf[1]`, `fdBuf[n2]` real).
  - Step 2: `pl_rfft_backward(f->hRfft, fdBuf, tdBuf);` -> real cepstrum directly in `tdBuf[0..N-1]`! (Verify scaling convention of `pl_rfft_backward` vs `pl_fft_backward` in `src/dsp/pl_fft.c`! Both divide by `1/N` or check exact factor so the resulting `env[k]` matches `pl_fft` to `~1e-6`!)
  - Step 3: Lifter `tdBuf[1..lifterLen]` and `tdBuf[N-lifterLen..N-1]` symmetrically with `lifterW[k]`, zero `tdBuf[lifterLen+1 .. N-lifterLen-1]`.
  - Step 4: `pl_rfft_forward(f->hRfft, tdBuf, fdBuf);` -> log-envelope directly in `crealf(fdBuf[0..n2])`!
  - Step 5: Exact same `expf(l)`, de-slope `/ (float)k`, clamp, and peak-envelope computation!
- **Verify** against `tests/formant_test.c` AND verify cepstrum envelope matches the previous `pl_fft` implementation to `< 1e-5` relative error!

---

## 3. Peak-Aware DSP Meter in DPF Header (`hosts/dpf/PitchLabDpfPlugin.cpp`)

In `hosts/dpf/PitchLabDpfPlugin.cpp:662-668`:
- Currently:
  ```cpp
  const double tau = (instPct > dspLoadSmoothed_) ? 0.05 : 0.35;
  const float alpha = static_cast<float>(1.0 - std::exp(-budgetSec / tau));
  dspLoadSmoothed_ += (instPct - dspLoadSmoothed_) * alpha;
  ```
- Change attack to **instant peak capture** with smooth `450 ms` decay:
  ```cpp
  if (instPct >= dspLoadSmoothed_)
      dspLoadSmoothed_ = instPct;
  else
  {
      const float alpha = static_cast<float>(1.0 - std::exp(-budgetSec / 0.45));
      dspLoadSmoothed_ += (instPct - dspLoadSmoothed_) * alpha;
  }
  ```
- Effect: Single-block worst-case spikes (which actually cause PipeWire/JACK Xruns!) are immediately visible in the header `DSP` meter instead of being averaged away, while still remaining calm and readable (no flicker). Zero extra UI layout changes, zero screenshots required!

---

## 4. Verification, Benchmark Proof & Gates

1. **Unit tests:**
   - Add a dedicated **WP-85 latency-invariance & stagger test** (e.g. in `tests/hop_stagger_test.c`, registered in `tests/CMakeLists.txt` with label `core`):
     - **ST1 (Zero-sample latency invariance):** Impulse through `sparta_pitchShift` (`factor = 1.0`, `FFT = 2048/4096`, `OS = 4/8`) with `hopPhaseOffset = 0, 128, 256, 384, 511`: peak output sample lands at **exact index `fftFrameSize`** (`delta == 0` samples!) for EVERY offset, and `offset = 0` is bit-identical to default.
     - **ST2 (Reset persistence):** After `sparta_pitchShift_reset()`, `hopPhaseOffset` stays intact (impulse still lands at exact `fftFrameSize`, hop timing stays staggered).
     - **ST3 (Multi-Res latency invariance):** Impulse through `PL_MultiresVoice` (`FFT = 4096`, `OS = 4`) for all 8 bit-reversed slots `0..7` lands at exact `4096` samples with zero comb mismatch between low and high bands.
     - **ST4 (Real-FFT Formant accuracy):** `pl_formant_estimate()` produces smooth, finite, symmetric envelope matching reference peaks (`formant_test` green!).
2. **After-Measurement (run `tmp/bench_wp85_blocks.c` compiled against rebuilt Release `build-test`):**
   - Print the exact before vs. after comparison table for all 11 scenarios (Quantum 128, 48 kHz)!
   - Target gates:
     - `Multi-Res 8v FFT=4096 OS=4x Formant=Off`: MAX drops from **114.0 % (`3040 us`)** to **< 45 %** (0/512 over 100 %).
     - `Multi-Res 8v FFT=4096 OS=4x Formant=Pres`: MAX drops from **108.7 % (`2898 us`)** to **< 55 %** (0/512 over 100 %).
     - `Vocoder 8v FFT=2048 OS=4x Formant=Pres`: MAX drops from **66.0 % (`1759 us`)** to **< 30 %** (0/512 over 100 %).
     - `Vocoder 8v FFT=4096 OS=4x Formant=Pres`: MAX drops from **107.0 % (`2853 us`, 11 Xruns)** to **< 35 %** (0/512 over 100 %).
3. **Mandatory builds & tests:**
   - `make dpf` (Release)
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations)
   - `make` (JUCE Release)
   - Mandatory `ctest` block: `hop_stagger_test`, `formant`, `ab_null` (**bit-identical!**), `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `dpf_adapter`, `harmony_test`, `chord_detect`, `humanize_test`.
   - If `offline_render` or `instance_render` poly rows (`poly_midi` / `mix_drywet`) differ due to staggered hop phase on voices `1..7`:
     - Verify mono rows (`mono_unity`, `mono_seven`, `free`) are **100 % unchanged** and poly RMS/Peak delta is `< 0.1 dB` (inaudible).
     - Regenerate ONLY the affected baseline(s) and **explicitly list every changed baseline file and RMS/Peak delta** in the final report!
4. **Docs & commit:**
   - Update `ROADMAP.md` (`WP-85 ✅️` with before/after numbers) and `docs/STATUS.md`.
   - Commit locally on `feat/package-wp85-hop-stagger-rfft` (**NO `git push`**).
