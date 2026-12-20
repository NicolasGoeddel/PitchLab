# PLAN — Audit Package C: DSP Correctness, Timing & 96-kHz Hardening

**Source:** [AUDIT.md](../AUDIT.md) — Package C (`P0.5`, `P0.8`, `P1.2`, `P1.7`, `P2.3`, `P2.5`, `P2.6` whistle part)  
**Goal:** Fix the harmonic-peak double-multiplication bug in `pl_formant`, remove hardcoded 48-kHz assumptions across 5 core DSP modules, make dry-delay and beatbox-percussion alignment exact at arbitrary latencies and sample rates (up to 96/192 kHz), make octave-jump / pause-reset behavior block-size-invariant, close audio-click / stale-mask / NaN-UB bugs in `pl_psync`, `pl_transient_bypass`, `pl_humanize`, and `pl_pitch_detect`, and prove everything with a new Multi-SR + Variable-Block-Size + Alignment test suite.  
**Estimated Effort:** M–L · **Regression Risk:** Medium  
**Approved Design Decisions (pre-verified by measurement in `tmp/p05/`):**
1. **`P0.5` — Option P0.5-A:** Fix `j = prevB + 1` in `pl_formant.c` AND recalibrate Cepstrum-LPC error-driven attack thresholds (`PL_LPC_CEPS_ERR_LO_DB = 1.4`, `PL_LPC_CEPS_ERR_HI_DB = 4.0`) + switch `FH1c` to `fit_scale()`. Zero Golden-file changes (`offline_render`, `instance_render`, `ab_null` remain 100% bit-identical).
2. **`P1.2` Beatbox-GRU at > 50 kHz:** Scale hop size time-consistently (`256` @ 88.2/96 kHz → exact `375 frames/s`) and cap the 40-band filterbank accumulation at `24 kHz` (bins > 24 kHz inherit band 39 mask).
3. **`P1.2` Formant-NN at > 54 kHz:** Automatically fall back to the 96-kHz-scaled Cepstrum-LPC path when `sampleRate > 54000 Hz` (without overwriting the host parameter), and gray out NN choices in the DPF UI with a clear hint.
4. **`P1.2` LPC Order at 96 kHz:** Keep `PL_LPC_ORDER = 64` fixed; scale analysis/short windows, Cepstrum FFT, SpecWarp FFT, update hop, and Formant-Shift IR taps time-consistently with sample rate (`1×` at ≤ 54 kHz → bit-identical at 44.1/48 kHz).
5. **`P1.7` Stereo-LPC:** Production always calls LPC mono (`1 ch`); fix `nChannels == 2` in `pl_lpc.c` as defensive API hygiene via mono-sum analysis without changing the mono path.
6. **`P2.3` Pause Reset — Option O2:** Call `pl_poly_swap_set_detected_f0_ex()` only on actual detector frames (`produced != 0`) and set `PL_POLY_UNVOICED_RESET_FRAMES = 2` (`2 × 5.33 ms = 10.7 ms`, matching current 128-sample PipeWire feel, now invariant across block sizes 32..2048).

---

## 0. Strict Scope Lock

Implement **exclusively** tasks **C1 through C8** below.

**Explicitly OUT OF SCOPE for Package C (reserved for Packages D & E):**
- No changes to `src/core/pl_harmony.c` (`P2.6` DP-backtrack fallback belongs to Package D)
- No changes to `src/core/pl_chord_detect.c`, `src/midi/pl_midi_delay.c`, `src/midi/pl_midi_out.c`, `src/dsp/pl_freeze.c`, `src/dsp/pl_wsola.c` CPU optimizations (`P1.3`, `P1.6`, `P2.1`, `P2.2`, `P2.7` belong to Package D)
- No removal of dead modules (`pl_factor_*`, `pitch_shifter_codec.c`, `pl_output_gate.c`, `pl_router.c`) or `PLST` state format changes (Package E)
- No modifications to `tests/baseline/*` Golden files (all existing Golden/A/B-Null references remain bit-identical!)
- No modification to `datasets/`, `third_party/`, or `engine_stability` T2 threshold
- No `git push`, no version bump, no `-march=native` / `-ffast-math`
- All temporary scratch/measurement code (if any) goes into `tmp/` only and must not be committed.

**Hard Invariants:**
- At `44.1 / 48 kHz` with default settings (`Formant Off` / `Classic LPC`), `offline_render`, `instance_render`, and `ab_null` remain **100% bit-identical** to `tests/baseline/*`.
- Audio-thread RT rules remain strictly enforced (zero allocations, zero locks, zero logs, zero NaN/denormal propagation).
- All own C/C++ targets build with **0 compiler warnings** under `-Wall -Wextra` in both `NN=1` and `NN=0` builds.

---

## C1 — Formant Peak Correction & Cepstrum-LPC Attack Recalibration (`P0.5`, Option P0.5-A)

### Problem
1. In `src/dsp/pl_formant.c:576-599` (Step 5b, `PL_FORMANT_ANCHOR_ENABLE`), the first loop multiplies `env[0..k1]` (inclusive of `k1`), the middle loop starts again at `j = prevB` (`k1`), and the tail loop starts again at `j = prevB` (`kLast`). Every detected harmonic peak bin is multiplied by `r²` instead of `r` (up to ±36 dB overshoot; measured 2.3–4.0 dB sharp spikes on every harmonic peak).
2. Fixing `r² → r` cleans up the envelope dramatically (`formant_test` P2 +12 st drops from `439 ct → 154 ct`; harmonic peak error drops from `1.3–3.7 dB → 0.00 dB`), which reduces the spurious peak-jitter delta `ceps->lastErrDb` in `src/dsp/pl_lpc.c` (originally tuned on the buggy `r²` envelope in WP-111). Without recalibration, `AS1-WSOLA-Cepstrum` rises from `+1.81 dB` to `+3.25 dB` at `t = 30 ms`.
3. In `tests/formant_humanize_test.c:349-356` (`FH1c`), `peak_hz()` performs a 3-bin parabolic peak fit on `pl_formant_estimate()` which previously relied on the buggy `r²` spike to pull onto a single bin (`0.929`); with the clean envelope, the global envelope fit `fit_scale()` is exact (`0.920` and `1.080`), while single-bin `peak_hz()` lands at `0.947` (`0.002` outside `0.945`).

### Implementation
1. **`src/dsp/pl_formant.c`:**
   - Line 584: change `for (j = prevB; j <= k; j++)` → `for (j = prevB + 1; j <= k; j++)`.
   - Line 597: change `for (j = prevB; j <= n2; j++)` → `for (j = prevB + 1; j <= n2; j++)`.
2. **`src/dsp/pl_lpc.c`:**
   - Lines 186–187 (and matching comment in lines 44): update `PL_LPC_CEPS_ERR_LO_DB` from `1.8` to `1.4` and `PL_LPC_CEPS_ERR_HI_DB` from `5.0` to `4.0` (pre-verified to improve `AS1-WSOLA-Cepstrum` to `+0.82 dB`, `SF3` centroid from `+5.9 st` to `+4.8 st`, and `HA5` onsets).
3. **`tests/formant_humanize_test.c`:**
   - In `FH1c` (`:349-356`), verify Phase Vocoder formant scaling via `fit_scale(a, c, start)` and `fit_scale(a, d, start)` within `±0.025` (matching `FH2d` in the same file; keep `F1/F2 peak_hz` printed as `INFO` for diagnostics, and keep `FH1a`, `FH1b`, `FH1d`, `FH1e`, `FH1f` unchanged).

### Acceptance Criteria
- Direct harmonic-peak envelope error in `pl_formant_estimate()` is `0.00 dB` (no `r²` double multiplication).
- `pl_formant_test`, `pl_lpc_attack_sweep_test` (`AS1-WSOLA-Cepstrum <= +1.5 dB`), `pl_lpc_speech_formant_test`, `pl_lpc_cepstrum_test`, `pl_hard_attack_deep_pitch_test`, `pl_formant_humanize_test`, `pl_staccato_dynamics_test`, `pl_offline_render_test`, `pl_instance_render_test`, and `pl_ab_null_test` all pass.

---

## C2 — Dynamic Dry-Delay Ring & Beatbox Percussion Lookahead Alignment (`P0.8`)

### Problem
1. `PL_MIX_MAX_LATENCY` in `src/dsp/pl_mix.h:54` is hardcoded to `16512` (max delay `16511`). Even at 48 kHz, `16384-FFT + Beatbox` (`17536`) or `PSYNC 200 ms` (`~21185`) exceeds this cap; at 96 kHz, `16384 + Beatbox + Lookahead` reaches `19200` and `PSYNC 200 ms` exceeds `42000`. The dry path silently clamps to `16511` → comb filtering / slapback echo in Dry/Wet mix.
2. In `src/dsp/pl_poly_engine.c:3483-3501`, `bbPercRing` delays percussion by `poly_motor_delay(eng)` **without** `+ eng->lpcLookSamples` (unlike `pl_transient_bypass` at line 3523), so with Formant Lookahead enabled, beatbox drums arrive `6.67 ms` before the vocals. Additionally, `PL_BB_PERC_RING_SIZE` is fixed at `32768`, which is too small for `96 kHz + PSYNC 200 ms + Lookahead`.

### Implementation
1. **`src/dsp/pl_mix.h` & `src/dsp/pl_mix.c`:**
   - Keep `#define PL_MIX_MAX_LATENCY 16512` in `pl_mix.h` as the minimum baseline capacity (for API compatibility), and add `int ringCap;` to `struct PL_Mix`.
   - In `pl_mix_create()`: initialize `ringCap = 0`, `dryRing = NULL` (or allocate initial `PL_MIX_MAX_LATENCY` with `ringCap = PL_MIX_MAX_LATENCY`).
   - In `pl_mix_prepare(m, sampleRate, nChannels, maxBlock, latencySamples)`:
     - Compute required capacity:
       ```c
       int need = PL_MIX_MAX_LATENCY;
       int srNeed = 128 + 16384 + (int)(0.26 * sampleRate + 0.5) + 4096;
       if (srNeed > need) need = srNeed;
       if (latencySamples + 4096 > need) need = latencySamples + 4096;
       ```
       (Covers 16384-FFT + Beatbox + Lookahead + Detector-Sync + PSYNC 200 ms up to 192 kHz.)
     - Reallocate `m->dryRing` (via `calloc`, freeing old buffer) whenever `m->dryRing == NULL || need > m->ringCap`, and update `m->ringCap = need`.
   - Update `mix_clamp_latency(const PL_Mix* m, int latencySamples)`, `mix_tap_index(const PL_Mix* m, int delay)`, `pl_mix_reset()`, `pl_mix_set_latency()`, and `pl_mix_push()` to wrap/clamp using `m->ringCap` (never hardcoded `PL_MIX_MAX_LATENCY`).
   - Note: `pl_mix_set_latency()` may be called from a non-audio thread; store `ringCap` before audio starts (only changed in `prepare()`, never in audio thread) or store `_Atomic int ringCap` so `pl_mix_set_latency()` clamps safely against `ringCap - 1` with zero TSan race.
2. **`src/dsp/pl_poly_engine.c`:**
   - Replace fixed `PL_BB_PERC_RING_SIZE` with dynamic per-engine `int bbPercRingSize;` and `int bbPercRingMask;` (always power-of-2, minimum `32768`).
   - When allocating `eng->bbPercRing` (in `prepare()`/beatbox setup): compute `int maxDelay = poly_motor_delay(eng) + eng->lpcLookSamples + PL_POLY_FRAME_SIZE + 64;` (also at least `32768`), set `size = poly_next_pow2(maxDelay)`, allocate/reallocate `eng->bbPercRing` to `size`, and zero it in `reset()`.
   - In `pl_poly_engine.c:3484`: change `int motorDelay = poly_motor_delay(eng);` to `int motorDelay = poly_motor_delay(eng) + eng->lpcLookSamples;`, clamped to `eng->bbPercRingSize - PL_POLY_FRAME_SIZE - 4`, and index using `eng->bbPercRingMask`.

### Acceptance Criteria
- Impulse alignment in Dry/Wet (`50%`) is within `±1` sample across `44.1 / 48 / 88.2 / 96 kHz`, including `16384-FFT + Beatbox + Lookahead` and `PSYNC 200 ms`.
- Beatbox percussion impulse with `Formant Lookahead = ON` aligns within `±1` sample to the vocal path and `pl_instance_latency()` at both `48 kHz` and `96 kHz`.

---

## C3 — Systemic 96-kHz Hardening Across 5 Core DSP Modules (`P1.2`)

### Problem
At 88.2/96 kHz:
1. **`pl_lpc.c`:** `lpc_ceps_refine_acf` starts searching peaks at fixed bin `k = 3` (`140.6 Hz` @ 96 kHz → skips male fundamentals 80–135 Hz and hollows out the fundamental with the -9 dB shelf!). Analysis window (`2048`), adaptive short window (`1024`), SpecWarp FFT (`512`), update hop (`128`), and Formant-Shift IR (`512`) all shrink to half duration.
2. **`pl_formant_nn.c` / `pl_lpc.c`:** 48-kHz Formant-NN weights (trained on `k1..k64` over 0–24 kHz) are blindly applied to 96-kHz `k1..k64` (0–48 kHz) → hallucinated formant shifts.
3. **`pl_beatbox_sep.c`:** GRU runs at `750 frames/s` (hop `128` @ 96 kHz = halved temporal memory vs `375 frames/s` training rate) and dumps all bins from `24..48 kHz` into Band 39.
4. **`pl_pitch_detect.c`:** Fixed 64-tap decimation FIR has poor stopband attenuation for 8×/16× decimation (96/192 kHz); `decimHigh > 1` uses an unfiltered boxcar average.
5. **`pl_voice_char.c`:** Breath noise loses ~9 dB at 96 kHz due to unscaled white-noise spectral density + 1-sample pre-emphasis differentiator (`1.0f / 0.45f` hardcoded for 48 kHz).

### Implementation
#### 3.1 `src/dsp/pl_lpc.c` (and `src/dsp/pl_lpc.h` / `src/dsp/pl_voice_pool.c` / DPF UI)
- Keep `PL_LPC_ORDER = 64` unchanged.
- Add sample-rate scale helper:
  ```c
  static int lpc_sr_scale(double sampleRate)
  {
      if (sampleRate > 108000.0) return 4;
      if (sampleRate > 54000.0)  return 2;
      return 1;
  }
  ```
  *(At `44.1 kHz` and `48 kHz`, `srScale == 1` → **100% bit-identical** to current behavior!)*
- Dynamic time-consistent sizes stored in `PL_Lpc` and `PL_LpcShared` (allocated once in `create()`/`prepare()`, freed in `destroy()`, zero audio-thread allocations):
  - `winLen = PL_LPC_WIN_SAMPLES * srScale` (`2048` / `4096` / `8192`)
  - `shortWin = PL_LPC_CEPS_SHORT_WIN * srScale` (`1024` / `2048` / `4096`)
  - `updSamples = PL_LPC_UPDATE_SAMPLES * srScale` (`128` / `256` / `512` → keeps exact `2.67 ms` update cadence and `682 ms` history depth at 96 kHz!)
  - `irTaps = PL_LPC_IR_TAPS * srScale` (`512` / `1024` / `2048`, `irScratch = irTaps * 4 + 4`, Hann fade-out `32 * srScale`)
  - `warpFftN = PL_LPC_WARP_FFT_N * srScale` (`512` / `1024` / `2048`)
  - `PL_LpcCepsWork`: allocate `preH`, `invPreH`, `td`, `fd`, `rawMag`, `env`, `envCurDb`, `envNewDb`, `rfft`, and `formant` sized to `winLen` (and update `pl_lpc_shared_prepare` / `pl_lpc_prepare` to rebuild them when `winLen` or `sampleRate` changes).
  - Replace all hardcoded `PL_LPC_WIN_SAMPLES`, `PL_LPC_CEPS_SHORT_WIN`, `PL_LPC_UPDATE_SAMPLES`, `PL_LPC_IR_TAPS`, `PL_LPC_WARP_FFT_N` inside runtime functions (`lpc_window_fill`, `lpc_autocorr_tail`, `lpc_ceps_refine_acf`, `lpc_smooth_reflection*`, `lpc_spec_warp`, `lpc_build_ir`, `pl_lpc_shared_process`, `pl_lpc_analyze`, `pl_lpc_synthesize`, `pl_lpc_window_full`, `pl_lpc_shared_window_full`, etc.) with the struct's dynamic fields!
  - **Double-check `onsetAge` cap (`pl_lpc.c:758`) and `kOnsetBoostLeft` decrement (`:1575, :2429`)** to use `winLen` and `updSamples`.
- **Fix fundamental-peak search in `lpc_ceps_refine_acf` (`pl_lpc.c:335`):**
  - Start loop at `k = 2` (with `if ((double)k * df < 60.0) continue;`). Because `winLen = 4096` at 96 kHz (`df = 23.4375 Hz`), `k = 3` is `70.3 Hz`, `k = 4` is `93.75 Hz`, etc. — male voices (80–135 Hz) are reliably found at every SR.
- **Formant-NN safe fallback at `sampleRate > 54000.0`:**
  - Define `#define PL_FNN_MAX_SAFE_SR ( 54000.0 )` in `src/dsp/pl_lpc.h` (or `pl_formant_nn.h`).
  - In `src/dsp/pl_voice_pool.c` (where `formantModel` selects Classic vs NN vs Cepstrum) and `src/dsp/pl_lpc.c`:
    - When `nnEnabled != 0 && sampleRate > PL_FNN_MAX_SAFE_SR`: bypass `lpc_formant_nn_k` and activate the `cepstrumEnabled = 1` fallback path on both `lpcShared` and voice `PL_Lpc` instances (and also guard `pl_poly_swap_compute_formant_nn_diag()` so the Spectrum UI curve accurately reflects the Cepstrum fallback instead of hallucinated 48-kHz NN output!).
    - Do NOT alter the stored host parameter `PL_PARAM_FORMANT_MODEL` — switching back to 48 kHz restores the chosen NN model seamlessly.
  - **DPF UI notice (`hosts/dpf/PitchLabDpfUIControls.cpp`, `hosts/dpf/PitchLabDpfUIDeckCore.cpp`):**
    - In `drawCombo()` / `drawLabeledCombo()` for `PL_PARAM_FORMANT_MODEL`: when `vizSampleRate() > 54000.0`, render NN model items (`i > 0 && i != cepsIdx`) disabled (`ImGui::BeginDisabled(true)`) with suffix `" (<= 48 kHz)"`.
    - In `drawDeckFormant()` (`hosts/dpf/PitchLabDpfUIDeckCore.cpp`): when `motor != 0 && fMode == 1 && isNn && vizSampleRate() > 54000.0`, display a muted amber status line below the Formant Model combo: `"NN models require <= 48 kHz (using Cepstrum LPC)"`.
    - In `isParamActive()` (`hosts/dpf/PitchLabDpfUIControls.cpp:123-135`): when `isNn && vizSampleRate() > 54000.0`, allow `PL_PARAM_LPC_ORDER` (or reflect fallback state consistently).

#### 3.2 `src/dsp/pl_beatbox_sep.c`
- In `pl_beatbox_sep_create(double sampleRate, int hopSize)`:
  - `s->nFft = choose_fft_size(sampleRate);` (`1024` @ ≤ 50 kHz, `2048` @ > 50 kHz; for `> 100 kHz`, `4096` if desired — keep `choose_fft_size` consistent with `pl_beatbox_sep_nominal_latency()`!).
  - Scale default hop time-consistently with `nFft`: if caller passes `hopSize <= 0` or `hopSize == PL_BB_DEFAULT_HOP` (`128`), set `s->hopSize = PL_BB_DEFAULT_HOP * (s->nFft / 1024);` (`128` @ ≤ 50 kHz = 375 Hz, `256` @ 88.2/96 kHz = **375 Hz**, 8× COLA overlap, exact same `inFifoLatency + hopSize == nFft` latency!).
- In `struct PL_BeatboxSep`: add `int nActiveBins;`.
- In `init_band_filterbank(PL_BeatboxSep* s)`:
  - Compute `s->nActiveBins`: count only bins with `f <= fc[PL_BB_NUM_BANDS - 1] + 0.5 * (s->sampleRate / (double)s->nFft)` (capped at `s->nBins`). At `44.1 / 48 kHz`, `nActiveBins == s->nBins`.
  - Accumulate `bandSum[b0]` and `bandSum[b0 + 1]` **only** for `k < s->nActiveBins`. For `k >= s->nActiveBins`, still set `s->binBand0[k] = PL_BB_NUM_BANDS - 2; s->binW0[k] = 0.0f;` so the masking loop cleanly applies `mBand[39]` to ultrasonic bins without letting them pollute `bandMag[39]`.
- In `process_hop_frame(PL_BeatboxSep* s)`:
  - Accumulate `bandMag` only over `for (k = 0; k < s->nActiveBins; ++k)`.
  - Apply masks over all `for (k = 0; k < s->nBins; ++k)`.

#### 3.3 `src/analysis/pl_pitch_detect.c`
- Replace fixed `#define PL_FIR_TAPS ( 64 )` with `#define PL_FIR_MAX_TAPS ( 256 )` and dynamic `int firTaps;` in `PL_PitchDetector`.
  - In `pl_pitch_detect_prepare()`: set `d->firTaps = 16 * d->decim;` clamped to `[64, PL_FIR_MAX_TAPS]` (`64` at 44.1/48 kHz → **100% bit-identical**; `128` at 88.2/96 kHz; `256` at 192 kHz).
  - Update `pl_design_fir()`, `pl_fir_step()`, and `reset()` to use `d->firTaps`.
- High-pitch path decimation (`decimHigh > 1` at `88.2 / 96 / 192 kHz`):
  - Add a dedicated windowed-sinc low-pass FIR (`#define PL_HIGH_FIR_MAX_TAPS ( 64 )`, `float highFirCoef[PL_HIGH_FIR_MAX_TAPS]`, `float highFirHist[PL_HIGH_FIR_MAX_TAPS]`, `int highFirTaps`, `int highFirPos`) designed in `pl_pitch_detect_prepare()` when `d->decimHigh > 1` with cutoff `0.42 * d->fsHigh` and `highFirTaps = clamp(16 * d->decimHigh, 32, PL_HIGH_FIR_MAX_TAPS)`.
  - In `pl_pitch_detect_push()` (`:2424-2435`): when `d->decimHigh <= 1`, keep the exact existing path; when `d->decimHigh > 1`, push each sample into `highFirHist` and compute the FIR output every `decimHigh`-th sample (replacing the raw boxcar accumulator `highDecAcc / decimHigh`). Zero audio-thread allocations.

#### 3.4 `src/dsp/pl_voice_char.c` & `src/dsp/pl_voice_char.h`
- Add `float breathNorm;` to `struct PL_VoiceChar` (preserve it in `pl_voice_char_reset()` alongside `sr`, `preAlpha`, `tiltK`, `hp*`!).
- Add a small static helper `vc_compute_breath_rms(double sr, double preA, float hpB0, float hpB1, float hpB2, float hpA1, float hpA2)` called **only** in `pl_voice_char_prepare()`:
  - Numerically integrates `|H_hp(e^{jw}) * H_bpLp(e^{jw}) * (1 - preA * e^{-jw})|^2` over `K = 256` uniform points `w in [0, pi]` (multiplied by white-noise variance `1/3`), returning `sqrt(...)`.
  - In `pl_voice_char_prepare()`:
    - If `fabs(sr - 48000.0) < 1.0`: set `vc->breathNorm = 1.0f / 0.45f;` (**100% bit-identical** at 48 kHz!).
    - Otherwise: compute `rms48` (using 48 kHz filter params) and `rmsSr` (using `sr` filter params), and set `vc->breathNorm = (float)((rms48 / rmsSr) * (1.0 / 0.45));` (clamped safely to `[0.5f, 12.0f]`).
- In `pl_voice_char_process_residual()` (`:432`): replace `(1.0f / 0.45f)` with `vc->breathNorm`.

### Acceptance Criteria
- At `48 kHz`: `voice_char_test`, `beatbox_sep_test`, `detection_test`, `lpc_*` remain green (and untouched 48-kHz Golden tests stay bit-identical).
- At `96 kHz`:
  - Cepstrum-LPC preserves a 110 Hz male fundamental without a -9 dB hole.
  - Formant-NN cleanly falls back to Cepstrum-LPC (finite, smooth formants; UI shows disabled NN options + hint).
  - Beatbox-GRU runs at 375 Hz with clean vocal/percussion separation and exact `2048`-sample latency.
  - Pitch-Detect tracks 82 Hz–3200 Hz cleanly at 44.1 / 48 / 88.2 / 96 kHz with anti-aliased decimation.
  - Voice Character breath RMS at 96 kHz matches 48 kHz within `±1.5 dB`.

---

## C4 — Shared-LPC Fade-Out Unfreeze & Defensive Stereo-LPC Hygiene (`P1.7`)

### Problem
1. In `src/dsp/pl_poly_engine.c:3591`, the outer `if (modePreserve || modeRemove)` prevents the inner check `if (modePreserve || modeRemove || vv_vo->formantWarm != 0 || vv_vo->formantBlend < 1.0f)` from ever running after switching Formant `Preserve → Off`: `lpcShared` freezes immediately on the last vowel while voices continue fading out through LPC for 20 ms.
2. In `src/dsp/pl_lpc.c:1506-1568` (`pl_lpc_shared_process`) and `:2353-2424` (`pl_lpc_analyze`), if a standalone caller ever passes `nChannels == 2`, the `for (ch = 0; ch < nChannels; ++ch)` loop runs Levinson + reflection smoothing **twice** per update on the single shared `kCur`/`aCur` (halving the smoothing time and overwriting ch 0 with ch 1), while RMS/pause detection only inspects `in[0]`.

### Implementation
1. **`src/dsp/pl_poly_engine.c:3591-3613`:**
   - Remove the redundant outer `if (modePreserve || modeRemove)` wrapper (lines 3591 and 3613). Keep the inner loop checking `modePreserve || modeRemove || vv_vo->formantWarm != 0 || vv_vo->formantBlend < 1.0f` — when all voices are in `Off` with `formantWarm == 0 && formantBlend >= 1.0f`, `anyNeed == 0` so zero extra CPU is spent in steady-state `Off`!
2. **`src/dsp/pl_lpc.c` (defensive hygiene for `nChannels >= 2`; `nChannels == 1` stays bit-identical):**
   - For `blockRms`: when `nChannels == 1`, keep the exact existing loop over `in[0][i]`. When `nChannels >= 2 && in[1] != NULL`, compute `v = 0.5 * (v0 + v1)` per sample.
   - For coefficient estimation at `updLeft <= 0`: when `nChannels == 1`, keep the exact existing call on `ch = 0`. When `nChannels >= 2`, compute autocorrelation **once** from the mono-summed windowed signal `0.5 * (win[0] + win[1])` (add a tiny `lpc_window_fill_mono_sum()` helper) and run Levinson + reflection smoothing **once** per update!

### Acceptance Criteria
- Switching Formant `Preserve → Off` while a vowel changes keeps `lpcShared` updating throughout the 20-ms blend (`pl_lpc_shared_time` advances until all voices finish blending, then stops).
- Standalone `pl_lpc` unit test with `nChannels == 2` produces identical smoothing time constant to mono and responds to energy present only on channel 1.

---

## C5 — Block-Size-Invariant Octave Guard (`O2`: 10.7 ms) & `pl_psync` Stereo/Chunking (`P2.3`)

### Problem
1. `src/core/pl_instance.c:2947` calls `pl_poly_swap_set_detected_f0_ex()` on **every** host block, even when the pitch detector did not emit a new frame (`produced == 0`). Inside `src/dsp/pl_poly_engine.c:1554-1595`, `detOctPend` (threshold `2`) and `unvoicedRun` (threshold `4`) count per call (= per host block). At 128-sample blocks (`2.67 ms`), one 5.33-ms detector frame is fed twice → a single 1-frame octave glitch immediately passes `detOctPend >= 2` (octave guard defeated!), and `unvoicedRun` varies by 140× between 32@96kHz (`1.33 ms`) and 2048@44.1kHz (`186 ms`).
2. `src/dsp/pl_psync.c:810` silently truncates `if (nSamples > p->maxBlock) nSamples = p->maxBlock;` (leaving tail output samples unwritten/uninitialized), and lines `:964-966` clear `p->xfadeActive = 0` inside the channel loop (channel 0 turns off crossfading before channel 1 runs → hard click on right channel in stereo).

### Implementation
1. **`src/core/pl_instance.c` & `src/dsp/pl_poly_engine.c` (Option O2):**
   - In `src/dsp/pl_poly_engine.c:89`: change `#define PL_POLY_UNVOICED_RESET_FRAMES ( 4 )` → `#define PL_POLY_UNVOICED_RESET_FRAMES ( 2 )` (with updated comment: `2 × 5.33 ms = 10.7 ms` detector-frame-based pause reset, invariant across all host block sizes; `PL_POLY_JUMP_CONFIRM_FRAMES` remains `2` = `10.7 ms`, bypassed immediately at `0 ms` on detector attacks `onset != 0`).
   - In `src/core/pl_instance.c:2930-2949`:
     - Always call `pl_poly_swap_set_detector_driven(s->polySwap, detDriven);`.
     - Call `pl_poly_swap_set_detected_f0_ex(s->polySwap, polyDetF0, polyDetVoiced, detOnset);` **only when** `produced != 0` OR (`freezeFollowLive != 0` — note: when `freezeFollowLive` transitions to active, send it once or whenever `produced != 0` / `!s->freezeFollowDetSent` so `freezeFollowLive` immediately anchors `polyDetF0`/`polyDetVoiced = 1` without inflating frame counters!).
     - Reset `s->freezeFollowDetSent = 0` when `!freezeFollowLive` or on `prepare()`/`reset()`.
     - Note: Check if any existing test sends `detF0` at block sizes `> 256` where multiple detector frames could occur in one host block — `pl_pitch_detect_push()` currently reports `produced` once per call when `>= 1` hop occurred; if `nSamples >= 512` (2+ hops in one block), passing the actual `hopsProduced` count (or letting `pl_pitch_detect_push` return the number of frames produced in this block and forwarding or looping at `min(hops, 4)` when `hops > 1`) ensures `512`/`1024`/`2048`-sample host blocks also see exact `10.7 ms` timing!
     - **Important check:** Verify `pl_pitch_detect_push()`'s return value (does it return `0/1` or frame count?) and make `nSamples = 32, 64, 128, 256, 512, 1024, 2048` behave identically in time!
2. **`src/dsp/pl_psync.c`:**
   - Wrap the body of `pl_psync_process()` in a chunk loop whenever `nSamples > p->maxBlock` (processing slices of `chunk = min(rem, p->maxBlock)` with shifted `inCh[ch] = in[ch] + off`, `outCh[ch] = out[ch] + off`). Keep the fast path overhead at zero when `nSamples <= p->maxBlock`.
   - Before `for (ch = 0; ch < nChannels; ++ch)`: declare `int xfadeFinished = 0;`.
   - Inside the channel loop (`:964-966`): replace `p->xfadeActive = 0;` with `xfadeFinished = 1;`.
   - Immediately **after** the channel loop: `if (xfadeFinished) p->xfadeActive = 0;`.

### Acceptance Criteria
- A single 1-frame octave glitch is rejected identically at block sizes `32`, `64`, `128`, `256`, and `512` (and `detOctPend` confirms cleanly after 2 detector frames = `10.7 ms`).
- Pause reset clears `heldDetF0` after 2 unvoiced detector frames (`10.7 ms`) identically at block sizes `32`, `64`, `128`, `256`, and `512`.
- `pl_psync_process()` in stereo crossfades BOTH channels symmetrically (zero hard step on ch 1) and handles `nSamples = 4 * maxBlock` with full finite output across all samples.
- All existing pitch-tracking / attack / bass / staccato / render tests remain green.

---

## C6 — `pl_transient_bypass` Stale-Mask & Soft Enable + `pl_humanize` Click/Atomic/NaN Fixes (`P2.5`)

### Problem
1. `src/dsp/pl_transient_bypass.c:279-281` reads `maskRing[rMaskIdx]` **before** writing `maskRing[wIdx] = gate`. When `delay <= preFadeSamples` (including `delay == 0`), it reads a 32,768-sample-old stale mask! Furthermore, `:295` (`tb->enabled ? tb->env : 0.0f`) hard-cuts the envelope on toggle (audible click).
2. `src/dsp/pl_humanize.c`:
   - `hum_clampf` (`:126-131`) does not catch `NaN`, allowing `(int)ceilf(NaN)` UB (`:446`).
   - `pl_humanize_set_params()` (`:355-364`) copies a plain struct without synchronization.
   - Dropping `amount <= 1e-6f` (`:386, :551`) immediately snaps `tapCurSamp` from up to `30 ms` to `0.0f` and zeroes `delayFill` → loud click when automating Humanize down to `0%`.

### Implementation
1. **`src/dsp/pl_transient_bypass.c`:**
   - Move `tb->rawRing[wIdx] = x; tb->maskRing[wIdx] = gate;` **above** reading `rMaskIdx` (and clamp `rMaskIdx` so `delay - lookahead >= 0`, i.e., if `lookahead > delay`, clamp effective `lookahead = delay` so `rMaskIdx` never looks into the future of the ring!).
   - Replace the hard output cut `const float outE = tb->enabled ? tb->env : 0.0f;` with soft slewing:
     - `const float tgt = tb->enabled ? tb->maskRing[rMaskIdx] : 0.0f;`
     - Let `tb->env` slew smoothly toward `tgt` via `tb->atkInc` / `tb->relInc`, and write `outE = tb->env`. (When `tb->enabled == 0` in steady state, `tb->env == 0.0f` → identical zero output and `anyEnv == 0`; when toggled off mid-transient, it fades smoothly to 0 over the release ramp with zero click!)
2. **`src/dsp/pl_humanize.c`:**
   - In `hum_clampf(float v, float lo, float hi)`: add `if (!isfinite(v)) return lo;` at the top.
   - Thread-safe parameter handoff in `PL_Humanize`:
     - Store atomic mirror fields (`_Atomic float` for each float field in `PL_HumanizeParams` + `_Atomic uint32_t paramGen`) or a small C11 seqlock of `_Atomic float` fields (following Package B's TSan-clean pattern).
     - `pl_humanize_set_params()` writes the atomic mirror (clamping/sanitizing `!isfinite` inputs); `pl_humanize_trigger_voice()` and `pl_humanize_advance_block()` snapshot the mirror into `h->params` at entry when `paramGen` changed.
   - Click-free ramp-down when `amount <= 1.0e-6f`:
     - In `pl_humanize_advance_block()`: if `amount <= 1.0e-6f`:
       - For each voice `v`: if `!hv->wasActive` (already idle/cold at 0 delay), keep the immediate neutral state (bit-identical cold bypass!).
       - If `hv->wasActive != 0`: initiate/continue the smooth 25-ms tap crossfade to `0.0f` (`if (hv->tapCurSamp > 0.0f) { hv->tapOldSamp = hum_effective_delay_samp(hv); hv->tapCurSamp = 0.0f; hv->tapFade = 0.0f; }`), smoothly ramp `gainCur → 1.0f`, `formantPctCur → 0.0f`, `vc*Cur → 0.0f`, `staticCents/drift* → 0.0f`, and **only** set `hv->wasActive = 0; hv->delayFill = 0;` once `hv->tapFade >= 1.0f && hv->tapCurSamp == 0.0f && fabsf(hv->gainCur - 1.0f) < 1e-4f`!
     - In `pl_humanize_trigger_voice()`: if `amount <= 1.0e-6f && v->wasActive`, do NOT hard-snap `tapOldSamp/tapCurSamp/delayFill` to 0 — trigger the same smooth target `0.0f` ramp (only hard-reset if `!v->wasActive`).

### Acceptance Criteria
- `pl_transient_bypass` at `delay == 0` outputs the current frame's envelope (no 32,768-sample stale mask) and toggling `enabled` `1 → 0` mid-transient has bounded sample-to-sample delta (no step click).
- `pl_humanize` automating `amount` `1.0 → 0.0` while voices hold 15–30 ms micro-timing delay produces no click (smooth crossfade to 0 ms, then clean idle) and passes `NaN` parameters without UBSan/ASan issues.
- Existing `humanize_test`, `formant_humanize_test`, and `staccato_dynamics_test` remain green.

---

## C7 — Whistle-Path Silence Gate & Atomic Min/Max Hz (`P2.6`, Pitch-Detect Part Only)

### Problem
1. In `src/analysis/pl_pitch_detect.c:1668-1689`, the early silence gate checks only `rmsShort` and `rmsLong` (measured on the 12-kHz decimated signal after a 2.64-kHz low-pass filter). When `fMaxHz > 1200 Hz` (whistle path active), 3–4 kHz whistle tones are attenuated by 10–16+ dB before the gate → quiet whistles are dropped before `pl_analyse_high()` ever runs.
2. `pl_pitch_detect_setMinHz()` and `pl_pitch_detect_setMaxHz()` (`:769-801`) update two separate relaxed atomics (`fMinHz`, `fMaxHz`), allowing concurrent calls or audio-thread reads to observe `lo >= hi`.

### Implementation
1. **`src/analysis/pl_pitch_detect.c` (`fRangePacked` atomic):**
   - Replace the separate `_Atomic float fMinHz, fMaxHz;` with a single `_Atomic uint64_t fRangePacked;` storing `(uint64_t)bits(minHz) | ((uint64_t)bits(maxHz) << 32)` via `memcpy` bit-casting (`uint32_t` ↔ `float`).
   - Implement tiny helpers `pl_pd_load_range(const PL_PitchDetector* d, float* loOut, float* hiOut)` (single `memory_order_acquire` load + defensive `if (hi <= lo) hi = lo + 1.0f`) and CAS-loop updates in `pl_pitch_detect_setMinHz()` / `pl_pitch_detect_setMaxHz()` (`memory_order_acq_rel`) so `minHz < maxHz` is atomically guaranteed at all times.
2. **`src/analysis/pl_pitch_detect.c` (Whistle-path silence gate):**
   - Before the silence-skip check at `:1668`, load `lo, hi` via `pl_pd_load_range()`.
   - If `hi > (float)PL_F_MAX_HZ && d->highWork != NULL && d->winHigh > 0 && d->highBufLen >= d->winHigh`:
     - Copy the latest `d->winHigh` samples from the high-rate ring (or compute RMS directly over the last `d->winHigh` samples of `d->highRing`!) to get `rmsHigh`.
     - Guard the silence skip as: `if (rmsShort < rmsGate && rmsLong < rmsGate && (!highPathActive || rmsHigh < rmsGate))`!
   - When `hi <= PL_F_MAX_HZ` (default vocal/bass path `<= 1200 Hz`), `highPathActive == 0` → zero extra work and **100% bit-identical**!

### Acceptance Criteria
- A quiet 3200 Hz whistle (`-30 dBFS` with `Level Gate = -42 dBFS`, `Pitch Max = 4000 Hz`) is reliably detected as `voiced = 1, f0 ≈ 3200 Hz` across `44.1 / 48 / 88.2 / 96 kHz`.
- Concurrent `setMinHz` / `setMaxHz` stress under TSan produces 0 races and never observes `lo >= hi`.

---

## C8 — Multi-SR, Variable-Block-Size & Latency/Alignment Test Suite + Mandatory Gate

### New Test Target: `tests/multi_sr_block_test.c` (`pl_multi_sr_block_test`, CTest label `core`)
Add `pl_multi_sr_block_test` to `tests/CMakeLists.txt` (linked against `pl_instance`, `pl_rt_guard`, `-Wall -Wextra`, CTest label `core`) covering:
1. **MS1 — Multi-SR Matrix (`44100, 48000, 88200, 96000 Hz`) across all 5 motors:**
   - Finite output (0 NaN/Inf), non-zero RMS on pitched vocal input, 0 RT-Guard violations.
   - Cepstrum-LPC at `96 kHz` on a 110 Hz male vowel preserves fundamental energy (within `±4 dB` of 48 kHz; no -9 dB hole).
   - Formant-NN model selected at `96 kHz` executes cleanly via Cepstrum-LPC fallback (finite, bounded peak, no out-of-distribution distortion).
   - Beatbox Bypass (Native + NN if `PL_ENABLE_FORMANT_NN`) at `96 kHz` separates vocal vs percussion and maintains exact latency.
   - Voice Character breath noise RMS at `96 kHz` matches `48 kHz` within `±1.5 dB`.
2. **MS2 — Whistle Silence Gate & High-Path Decimation (`44.1 / 48 / 88.2 / 96 kHz`):**
   - Quiet 3200 Hz whistle (`-30 dBFS`, `Pitch Max = 4000 Hz`, `Level Gate = -42 dBFS`) is detected as voiced within `±15 ct` at all 4 sample rates.
3. **MS3 — Block-Size Invariance & Jitter (`32, 64, 100, 127, 128, 512, 1024` + jitter sequence):**
   - Octave-jump rejection (1-frame glitch rejected) and 10.7-ms pause-reset (`2` detector frames) match across block sizes `{32, 64, 128, 512}`.
   - Jittered block sizes `{33, 127, 64, 512, 17, 256}` on `PL_Instance` produce finite audio with 0 RT-Guard violations and matching RMS.
   - `pl_psync_process()` stereo crossfade symmetry (L and R identical on identical stereo input across a level change) + `nSamples > maxBlock` chunking (`nSamples = 4 * maxBlock`, no zero tail).
4. **MS4 — Click-Free Edge Cases (`pl_transient_bypass`, `pl_humanize`, `lpcShared` fade-out, Stereo-LPC):**
   - `pl_transient_bypass` at `delay = 0` reads current mask immediately; `enabled` `1 → 0` mid-transient has smooth release (no step jump).
   - `pl_humanize` ramping `amount` `1.0 → 0.0` at 20 ms micro-timing delay has no click (`max |y[i] - y[i-1]|` bounded) + `NaN` parameter safety.
   - `pl_poly_engine` `Preserve → Off` fade-out advances `lpcShared` time during the 20-ms blend and stops afterward.
   - Standalone `pl_lpc` with `nChannels == 2` responds to channel 1 energy and matches mono smoothing dynamics.
5. **MS5 — Latency & Alignment Matrix (`44.1 / 48 / 88.2 / 96 kHz`):**
   - Impulse alignment check for `pl_mix` Dry/Wet (`50%`) within `±1` sample across:
     - Vocoder `16384-FFT + Beatbox + Lookahead` @ 48 kHz & 96 kHz (`> 16512` samples!)
     - `PSYNC 200 ms` @ 48 kHz & 96 kHz (`> 21000 / > 42000` samples!)
     - `WSOLA + Beatbox + Formant Lookahead = ON` @ 48 kHz & 96 kHz (verifies `bbPercRing` includes `+ eng->lpcLookSamples` — single aligned impulse, zero double-hit!).

### Also check `tests/overload_test.c` (`O4`)
- Keep `O4` passing (and verify whether its RNG seed `^ block` stays intentional for fuzzing while `MS3` tests strict identical-input block-size invariance!).

### Mandatory Verification Gate (ALL must pass with 0 own warnings)
1. `make test` (`NN=1`, all CTest `core` + DPF tests green, **0 changes** to `tests/baseline/*`)
2. `make test NN=0` (clean build & all tests green with NN disabled)
3. `make test-dpf` (ASan/UBSan on `dpf_adapter`, `dpf_presets`, `dpf_viz` — verify new Formant-NN `> 54 kHz` UI behavior compiles cleanly and passes `dpf_viz` / `dpf_adapter`!)
4. `make` (Release build of all 4 DPF artifacts: CLAP, LV2, VST3, Standalone; 0 own warnings)
5. `./scripts/ci.sh` (full CI run: `step_core`, `step_full`, `step_asan` with `NN=1` & DPF, `step_tsan` with `NN=1` & DPF & `PL_RACE_STRESS=1`, `step_slow` with accepted T2)

---

## Checklist of Touched Files

- `src/dsp/pl_formant.c` (C1)
- `src/dsp/pl_lpc.h`, `src/dsp/pl_lpc.c` (C1, C3.1, C4)
- `src/dsp/pl_voice_pool.c` (C3.1 Formant-NN `> 54 kHz` fallback)
- `src/dsp/pl_poly_swap.c` (C3.1 Formant-NN diag fallback at `> 54 kHz`)
- `src/dsp/pl_mix.h`, `src/dsp/pl_mix.c` (C2)
- `src/dsp/pl_poly_engine.c` (C2, C4, C5)
- `src/dsp/pl_beatbox_sep.c` (C3.2)
- `src/analysis/pl_pitch_detect.c` (C3.3, C7)
- `src/dsp/pl_voice_char.h`, `src/dsp/pl_voice_char.c` (C3.4)
- `src/core/pl_instance.c` (C5)
- `src/dsp/pl_psync.c` (C5)
- `src/dsp/pl_transient_bypass.c` (C6)
- `src/dsp/pl_humanize.h`, `src/dsp/pl_humanize.c` (C6)
- `hosts/dpf/PitchLabDpfUIControls.cpp`, `hosts/dpf/PitchLabDpfUIDeckCore.cpp` (C3.1 UI hint/disable for Formant-NN at `> 54 kHz`)
- `tests/formant_humanize_test.c` (C1 `FH1c` envelope-fit)
- `tests/multi_sr_block_test.c`, `tests/CMakeLists.txt` (C8)
