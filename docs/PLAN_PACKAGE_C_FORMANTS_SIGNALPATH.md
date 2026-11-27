# Implementation Plan — Package C: Formant Preservation, Signal-Path Integrity, MIDI Note-On Hygiene & +4-Octave Range

- **Target branch:** `feat/package-c-formants-signalpath` (branched from `main` at `f07bb6a`)
- **Audit reference:** `docs/DSP_AUDIT_2026-11-26.md` (Section 3 — Formant Preservation & Signal Path) plus user-confirmed follow-ups from live testing
- **Primary goals:**
  1. **Fix backwards NN formant wiring (`bewahren (NN)`):** Whiten input with the **source** envelope `A_src(z)` and synthesize with the delay-aligned **NN target** envelope `1 / A_nn(z)` (both shared and unshared LPC paths), and clamp the NN's `factor` feature to its safe training range `[0.25, 4.0]`.
  2. **Eliminate LPC cold-start & transient clipping (`PSOLA Preserve` / `PSYNC Preserve`):** Fix the unstable `gCoef * nSamples > 1.0` cold-start step, delay-align `rmsIn` with `rmsOut` via the LPC history ring, gate silence gain updates, increase `PL_LPC_HISTORY` from `32` to `256` (covering long Pitch-Sync windows & 96 kHz), and fix down-pitch `formantShift < 1.0` + identity FIR bypass.
  3. **Fix 128-sample reported latency offset for PSOLA & Pitch-Sync FFT:** Include `PL_POLY_FRAME_SIZE` (128 samples) in `poly_latency()` and `pool->primeSamples` so Dry/Wet blending has 0-sample phase error (no comb filtering) and DAW PDC is exact — while keeping internal `lpcDelay` unchanged.
  4. **Eliminate soft/noisy MIDI Note-On "puff / click":** Cleanly reset stale voice DSP buffers (`psola`, `psolaLpc`, `psync`, `psyncLpc`, `lpc`, `outFIFO`) on `IDLE -> PRIMING/ACTIVE` and `STEALING -> ACTIVE` transitions without adding warm-up lag when `lpcShared` is already running.
  5. **Raise internal upper pitch-factor clamp from `4.0` (+2 octaves) to `16.0` (+4 octaves):** Enable pitching a 5-string E-Bass (B0 = 30.9 Hz) up 3–4 octaves in `MIDI_POLY`, `MIDI_MONO`, and `REFERENCE` modes, keeping the lower clamp at `0.25` (−2 octaves) and `pitchSemitones` UI range unchanged (`-24..+24`).

---

## 0. Mandatory Guardrails & Scope Boundaries

1. **No unauthorized scope expansion:**
   - Do **NOT** implement WSOLA (reserved for Package D).
   - Do **NOT** add or remove plugin parameters in `src/core/pl_params.c` (no new UI controls, no `pitchSemitones` range change, no Live-Mode checkbox).
   - Do **NOT** touch `tests/engine_stability_test.c` T2 threshold (`1.2554 dB`).
   - Do **NOT** use `-ffast-math` or `-march=native`.
   - Do **NOT** run `git push`.
   - Do **NOT** commit, modify, or delete any file inside `./datasets/` (private user recordings, gitignored) or `tmp/` (disposable benchmarks, gitignored).
2. **Real-time audio-thread rules (`AGENTS.md`):**
   - Zero heap allocations (`malloc`/`calloc`/`realloc`/`free`), zero locks, zero file I/O, zero logging in `process()` / `pl_voice_pool_note_on()` / `pl_voice_pool_tick()`.
   - Every new or touched C path must pass `pl_rt_guard` with `0` violations.
3. **Reference/golden integrity:**
   - `ab_null`, `offline_render`, and `instance_render` (Phase Vocoder / default path) must remain **100 % passing and bit-identical** — do NOT regenerate any golden files.
   - Updating exact equality assertions in tests whose documented contract intentionally changes (specifically `psola_motor` latency `738 -> 866`, and `midi_in`/`semitones`/`factor_chain` upper clamp `4.0 -> 16.0`) is expected and explicitly listed below. Never loosen acoustic quality thresholds to force a pass.
4. **Measure BEFORE editing (mandatory `AGENTS.md` rule):**
   - Step 0 MUST produce quantitative baseline measurements on both real audio (`./datasets/`) and synthetic test signals **before** modifying any file under `src/`.
5. **Pre-existing test baseline note (from `main` at `f07bb6a`):**
   - On `main` (`f07bb6a`), 3 core tests currently fail prior to Package C:
     - `psync_mod` (4 failures: `f0 = 100/150/200/440 Hz`, `x = 1.00`, `FM = 1`, `sin`, `modDb = 1.46..4.02 dB` at `modHz = 1.0 Hz` — directly caused by `pl_lpc.c`'s unstable cold-start / unaligned gain drift!).
     - `psola_shift` (`S3` fails: `B900-1200: -108.06 -> -107.63 dB`, `+0.43 dB` vs `< -1.5 dB`).
     - `psola_mix` (`M2` fails: `mix 0 %` `+14.8 dB` vs `ohne Stufe` `+12.9 dB`, delta `1.9 dB` vs `< 1.0 dB`).
   - Re-check all 3 after Package C and report their exact before/after status clearly in `docs/STATUS.md` without threshold-tuning!

---

## Step 0 — Baseline Measurements (`tmp/pkg_c_bench.c`, NO `src/` edits yet)

Build a single standalone C benchmark in `tmp/pkg_c_bench.c` linked against `pl_core` + `pl_dsp` + `pl_analysis` + `pl_midi` (compile both with `PL_ENABLE_FORMANT_NN=ON` and `OFF`, or against `build-test-nn` so NN mode is active!) and run it on real WAV recordings in `./datasets/` plus synthetic probes.

> **Important:** Inspect `./datasets/` first (`ls -la datasets/`) to get exact filenames (48 kHz IEEE-Float mono WAVs: 5-string bass strings/riffs/slaps/slides + Nicolas's vocals & vowel sweeps). Write a tiny RIFF/IEEE-float WAV loader in `tmp/pkg_c_bench.c` (handle `fmt ` chunk format `3` = 32-bit float and `1` = 16-bit PCM).

Record ALL FIVE baseline sections in your notes (and final `docs/STATUS.md` table):

1. **B1 — NN Formant Wiring Direction (`bewahren (NN)` vs `bewahren` vs `aus`):**
   - Test on a real vocal recording (e.g., `Nicolas` vowel / chest voice in `./datasets/`) AND a synthetic 150 Hz harmonic vowel (F1 = 730 Hz, F2 = 1090 Hz, F3 = 2440 Hz) pitched by `+12 st` (`factor = 2.0`) through `PL_PolyEngine` (PSOLA motor, `formantMode = IGNORE / PRESERVE / PRESERVE_NN`) AND standalone `pl_lpc` (unshared mode).
   - Measure:
     - Spectral envelope / band energy ratio around F1/F2 vs shifted 2·F1/2·F2.
     - Log-spectral distance (or correlation) of the output envelope against the **NN target envelope `1/A_nn`** vs the **inverted envelope `A_nn/A_src`**!
     - Confirm the bug BEFORE: in shared mode output matches the inverted envelope; in unshared mode `PRESERVE_NN` collapses toward `IGNORE` (cancelled out).
2. **B2 — LPC Clipping & Level Stability on Real Audio (`./datasets/`):**
   - Run `PL_Instance` (PSOLA + `formantMode = PRESERVE` and PSYNC 40 ms + `formantMode = PRESERVE`, `+12 st`, `FREE`, `dryWet = 100 %`, `pitchMin = 25 Hz`) across at least 6 real recordings in `./datasets/` (e.g., `Bass B0`, `Bass A1`, `Basse Fast Riff`, `Bass Deep Slap`, `Nicolas Chest Voice`, `Nicolas Vocal Riff`).
   - Measure per file: `maxPeak`, `clips (> 0.95)`, `maxJump` (`max |y[n] - y[n-1]|`), `rmsOut / rmsIn` ratio.
   - Confirm baseline shows heavy clipping (e.g., `Bass Deep Slap` ~186 clips, `Nicolas Vocal Riff` ~304 clips) and verify `psync_mod` baseline numbers.
3. **B3 — Dry/Wet Latency Alignment (PSOLA & PSYNC):**
   - Feed a single unit impulse (after 100 ms of voiced steady tone so engines are active, or pure impulse into `PL_PolyEngine` with `dryWet = 0.0` vs `dryWet = 1.0`, `factor = 1.0`, `formantMode = IGNORE`) for Vocoder, PSOLA, and PSYNC (40 ms).
   - Measure sample index of peak for Dry (`dryWet = 0.0`) vs Wet (`dryWet = 1.0`) and `reportedLatency = pl_poly_engine_get_latency(eng)`.
   - Confirm baseline: Vocoder `wetPeak - dryPeak == 0`, while PSOLA and PSYNC show `wetPeak - dryPeak == +128` samples (`dry` is 128 samples early!).
4. **B4 — MIDI Note-On Puff / Click (`MIDI_POLY`):**
   - Feed continuous real bass (`Bass E1` or `Bass A1`) and real vocal (`Nicolas Chest Voice`) into `PL_PolyEngine` in `MIDI_POLY` (`PL_POLY_REF_FOLLOW_INPUT`), triggering a repeated sequence of 6 alternating MIDI Note-On / Note-Off events (e.g., Note 60 for 250 ms, Note-Off for 150 ms, Note 67 for 250 ms, Note-Off for 150 ms, ...), testing:
     - PSOLA (`IGNORE` and `PRESERVE`)
     - PSYNC (`IGNORE` and `PRESERVE`)
     - Phase Vocoder (`IGNORE`)
     - Plus a Voice-Stealing case (`maxVoices = 1`, Note 60 held → Note 67 steals it).
   - Measure in the **first 25 ms after each Note-On (from Note-On + latency to +25 ms)** and during the **priming/fade-in window**:
     - `maxJump` (`max |y[n] - y[n-1]|`), `onsetPeak / steadyRms` crest ratio, and stale-signal leakage during the first 10 ms after the fade opens when input amplitude is changed or muted right before Note-On!
5. **B5 — +4-Octave Range (`factor = 8.0` and `16.0`):**
   - Feed synthetic 31 Hz (`Bass B0`) harmonic tone and real `Bass B0` WAV through `PL_PolyEngine` (`MIDI_POLY`, `FOLLOW_INPUT`, MIDI Note 60 = 261.6 Hz → `factor ≈ 8.47`, and MIDI Note 71 = 493.9 Hz → `factor ≈ 16.0`) across Vocoder, PSOLA, PSYNC (`IGNORE`, `PRESERVE`, `PRESERVE_NN`).
   - Confirm baseline clamps output f0 at `4 × 30.9 ≈ 123.5 Hz` (MIDI 47) instead of reaching 261.6 Hz / 493.9 Hz.

---

## Step 1 — Fix Backwards NN Formant Wiring (`src/dsp/pl_lpc.h`, `src/dsp/pl_lpc.c`, `src/dsp/pl_formant_nn.c`)

### 1.1 Exact Root Cause
- In `src/dsp/pl_lpc.c`:
  - **Shared mode (`l->shared != NULL`, always used in `PL_PolyEngine` / plugin):**
    - `pl_lpc_analyze()` (lines 1290–1307) computes `lpc_formant_nn_k(l, l->shared->kCur, kTgt, nSamples)` → `aNn` and copies `aNn` into `l->aCur`, which is used by the **whitening (inverse) filter `A(z)`**!
    - Meanwhile `pl_lpc_synthesize()` → `lpc_apply_coefs_shared()` (lines 554, 1553) loads **unmodified source `s->aHist[l->sharedCoefIdx]`** for the **synthesis (forward) filter `1 / A(z)`**!
    - Result: `P(x · A_nn) / A_src` — completely inverted!
  - **Unshared mode (`l->shared == NULL`, standalone tests):**
    - `pl_lpc_analyze()` (lines 1335–1377) replaces `l->kCur` with `kTgt` BEFORE computing `aSm` and writing it to BOTH `l->aCur` and `l->aHist` — resulting in `P(x · A_nn) / A_nn` (the NN target cancels itself out!).

### 1.2 Required Changes
1. **Store reflection coefficient history `kHist` alongside `aHist`:**
   - In `PL_LpcShared` (`src/dsp/pl_lpc.c`): add `double kHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];` (written inside `pl_lpc_shared_process()` at the same `slot` as `aHist[slot]`, storing `s->kCur[1..s->order]`, and cleared in `pl_lpc_shared_reset()`).
   - In `PL_Lpc` (unshared path): store `kHist` alongside `aHist` (see Step 2.2 on allocating unshared history in `pl_lpc_create()` when `shared == NULL` to keep per-voice memory lean while staying 100 % RT-safe).
2. **Keep whitening (`pl_lpc_analyze`) strictly on the SOURCE envelope `A_src(z)`:**
   - Remove the NN prediction call from `pl_lpc_analyze()` in **both** the shared and unshared branches!
   - Shared mode whitening: always copy `l->shared->aCur` with per-voice `gammaCur * mixCur` pole damping (exactly as the non-NN shared branch already does).
   - Unshared mode whitening: always build `aSm` from the smoothed source `l->kCur`, store `aSm` into `aHist` and `l->kCur` into `kHist`, and apply `gammaCur * mixCur` pole damping for `l->aCur`.
3. **Run NN prediction in `pl_lpc_synthesize()` on the delay-aligned source `kSrc`:**
   - In `pl_lpc_synthesize()`, after syncing `l->sharedCoefIdx` (shared) or `l->coefIdx` (unshared) to `tAna = tNow - l->delay`:
     - Under `#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN`:
       - When `l->nnEnabled`:
         - Read `const double* kSrc` from `s->kHist[l->sharedCoefIdx]` (shared) or `l->kHist[l->coefIdx]` (unshared).
         - Run `lpc_formant_nn_k(l, kSrc, kTgt, nSamples)` (runs once per block, NOT per sample — identical CPU cost to before, sample-accurate time alignment with `tAna`!).
         - Convert `lpc_from_reflection(kTgt, aNn, l->order)` and apply per-voice `gammaCur * mixCur` pole damping into `l->aSyn` (used by the forward IIR filter `1 / A_nn(z)` and by `lpc_build_ir()` if `useIr` is active!).
         - Notice: `l->nn.smoothK` is updated inside `lpc_formant_nn_k()`, so `pl_lpc_nn_k()` continues to return the live NN target reflection coefficients for diagnostics!
       - When `!l->nnEnabled`: keep existing `lpc_apply_coefs_shared()` / `lpc_apply_coefs()` using `aHist` (`A_src`).
4. **Clamp `factor` inside `pl_formant_nn_predict()` (`src/dsp/pl_formant_nn.c`):**
   - Near line 95 (`log2f(factor)`), clamp `factor` to `[0.25f, 4.0f]` (`-2.0 .. +2.0` octaves) so when Step 5 raises engine `MAX_FACTOR` to `16.0`, the MLP input feature stays strictly inside its VocalSet training range (`[0.25, 4.0]`) and never extrapolates into unstable pole predictions.
   - Check `tests/formant_nn_test.c` to ensure all existing assertions still pass (and verify `factor <= 0` fallback still yields `0.0f` for the log2 feature).
5. **Verify GUI Formant Diagnostic (`pl_voice_pool_get_formant_diag` in `src/dsp/pl_voice_pool.c`):**
   - Confirm that the diagnostic curve for `PRESERVE_NN` computes `1 / A_nn(z)` from `pl_formant_nn_predict` (using clamped factor `[0.25, 4.0]`) and matches what `pl_lpc_synthesize()` now actually synthesizes!

---

## Step 2 — Fix LPC Cold-Start Clipping, Delay-Aligned `rmsIn`, `PL_LPC_HISTORY = 256` & Down-Pitch `formantShift` (`src/dsp/pl_lpc.h`, `src/dsp/pl_lpc.c`)

### 2.1 Exact Root Causes
1. **Unstable cold-start gain step (`pl_lpc.c:1586–1606`):**
   - `gCoef = 1.0 - exp(-1.0 / (gTau * l->sampleRate))` is multiplied linearly by `nSamples`: `gCoef * (double)nSamples`.
   - During cold-start (`gTau = 0.002 s`), at 48 kHz and `nSamples = 128`, `gCoef * 128 = 1.33 > 1.0`, causing sign-flipping overshoot / ringing!
2. **Unaligned `rmsIn` vs `rmsOut` + excessive `1024.0` (+60 dB) gain cap (`pl_lpc.c:1433, 1590–1606`):**
   - `rmsIn` is measured on the **current** input block (`tNow`), while `rmsOut` is measured on the **delayed** output block (`tNow - l->delay`, 15–63 ms earlier!).
   - Whenever a bass pluck or vocal note starts after silence/pause, `rmsIn` jumps immediately while `rmsOut` is still near zero (silence from 15–63 ms ago). `target = rmsIn / rmsOut` hits `1024.0` (+60 dB!), ramping `gainCur` way up BEFORE the note exits the pitch-shifter — slamming the arriving note straight into the `±0.966` limiter (up to 304 clips on real vocals, 186 clips on slap bass!).
   - This same mechanism also causes slow `1 Hz` amplitude drift on `psync_mod` (`FM = 1, x = 1.0, sin`).
3. **`PL_LPC_HISTORY = 32` too short (`pl_lpc.h:100`):**
   - `32 * 128 = 4096` samples (~85 ms @ 48 kHz, ~42.7 ms @ 96 kHz). Any Pitch-Sync window `>= 60 ms` @ 48 kHz or `>= 40 ms` @ 96 kHz (`delay = 6018`) exceeds the ring buffer and reads coefficients from the wrong timestamp!
4. **Wasteful & broken `formantShift < 1.0` on down-pitch (`pl_lpc.c:1486, 1570`):**
   - `pl_lpc_synthesize()` triggers the expensive 512-tap FIR path whenever `l->formantShift < 0.999` — even when `factor <= 1.0` (so `alpha = pow(factor, 1 - formantShift) <= 1.0`) — and then `lpc_build_ir()` clamps `alpha < 1.0` to `1.0`, spending huge CPU to compute an identity FIR!

### 2.2 Required Changes
1. **Increase `PL_LPC_HISTORY` from `32` to `256` (`src/dsp/pl_lpc.h`):**
   - `256 * 128 = 32,768` samples = 682 ms @ 48 kHz, 341 ms @ 96 kHz (covers even 200 ms Pitch-Sync windows at 96 kHz).
   - In `PL_LpcShared` (single instance per pool), store `aHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1]`, `kHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1]`, `rmsHist[PL_LPC_HISTORY]`, and `histTime[PL_LPC_HISTORY]`.
   - In `PL_Lpc`, only allocate unshared history buffers (`aHist`, `kHist`, `rmsHist`, `histTime`) in `pl_lpc_create()` when `shared == NULL` (freeing them in `pl_lpc_destroy()`), so 8 shared voices do NOT waste ~2 MiB of unused history arrays while keeping zero allocations in audio-thread calls!
   - Update `lpc_shared_sync` / `lpc_sync_coefs` loops to wrap modulo `PL_LPC_HISTORY` cleanly (and update `pl_lpc_reset` / `pl_lpc_shared_reset`).
2. **Delay-align `rmsIn` with `rmsOut`:**
   - Compute block RMS of the raw input signal in `pl_lpc_shared_process()` (shared mode) and `pl_lpc_analyze()` (unshared mode) and store the smoothed/block `rmsIn` into `rmsHist[slot]` alongside `aHist[slot]` and `kHist[slot]`.
   - In `pl_lpc_synthesize()`, read `rmsInRef = rmsHist[syncedIdx]` (at `tAna = tNow - l->delay` — the exact same audio moment as `rmsOut`!).
   - Use **block-RMS (or matched short-tau RMS)** consistently on both sides (`rmsInRef` and `rmsOut`): e.g., smooth `rmsIn` with a short 20 ms tau before writing `rmsHist[slot]` (matching the 20 ms tau on `rmsOut` in `pl_lpc_synthesize`), so during transients BOTH envelopes rise and fall at the **exact same sample**!
3. **Fix gain-smoothing math and safe bounds (`pl_lpc.c`):**
   - Replace `gCoef * (double)nSamples` with the exact block-exponential coefficient:
     ```c
     const double gBlock = 1.0 - exp(-(double)nSamples / (gTau * l->sampleRate));
     ```
     (guaranteed strictly in `(0.0, 1.0)` for all `nSamples >= 1`, `gTau > 0`, and all sample rates!).
   - Gate gain updates when `rmsOut < 1.0e-5` OR `rmsInRef < 1.0e-5`: do NOT ramp `gainCur` up during silence or while the pitch-shifter latency buffer is still filling with zeros! During initial silence (`coldLeft > 0` and `rmsOut < 1.0e-5`), keep `gainCur = 1.0` (do NOT consume `coldLeft` until real signal arrives, OR transition smoothly once `rmsOut >= 1.0e-5`).
   - Clamp `target` and `l->gainCur` to a safe physical range: **`[0.0625, 16.0]` (±24 dB)** instead of `[1/1024, 1024]` (±60 dB). Verify on `psola_formant`, `psola_formant_switch`, `psync` (P7–P9), `psync_mod`, and all `./datasets/` recordings that level matching stays within `±1.5 dB` with **zero clipping**! (If any legitimate steady-state test like `psola_formant_switch` needs > 16.0, measure and document why; in practice LPC synthesis matches input RMS within 1×–4× once whitening + synthesis are paired properly.)
   - Smoothly ramp `gainCur` across the block (`gPrev` → `gCur` linearly over `0..nSamples-1` when applying gain to `out[i]`) so even fast gain corrections never create block-boundary step discontinuities!
4. **Fix down-pitch `formantShift < 1.0` & identity FIR bypass (`pl_lpc.c`):**
   - Compute `alpha = pow(factor, 1.0 - l->formantShift)` clamped to `[0.25, 4.0]`.
   - Set `useIr = (l->formantShift < 0.999 && fabs(alpha - 1.0) > 1.0e-3)`!
     - When `factor == 1.0` or `formantShift >= 0.999`, `useIr == 0` → skips the expensive 512-tap FIR completely!
   - In `lpc_build_ir()`: remove the `if (alpha < 1.0) alpha = 1.0;` clamp! Support `alpha` in `[0.25, 4.0]`:
     - Compute `need = (int)ceil(alpha * (double)PL_LPC_IR_TAPS) + 2;` (for `alpha < 1.0`, `need <= PL_LPC_IR_TAPS + 2`, strictly inside `PL_LPC_IR_SCRATCH`).
     - Generate `need` samples of the IIR impulse response `h[0..need-1]`.
     - Resample `ir[n] = alpha * lerp(h, alpha * n)` for `n = 0..PL_LPC_IR_TAPS-1` (multiplying by `alpha` preserves passband energy for both `alpha < 1` and `alpha > 1`; apply gentle Hann taper on the last 32 taps so truncated long tails for `alpha < 1` don't ring!).
   - Verify `psola_shift` (and check whether down-pitch `factor = 0.5, formantShift = 0.0` moves the formant band downward by ~1 octave as expected!).

---

## Step 3 — 128-Sample Reported Latency Correction for PSOLA & Pitch-Sync FFT

### 3.1 Exact Root Cause
- `PL_PolyEngine` (`src/dsp/pl_poly_engine.c`) always accumulates `PL_POLY_FRAME_SIZE` (128 samples) in `inFIFO` and reads back out of `outFIFO` before mixing with the delayed Dry path (`PL_Mix`).
- `poly_latency()` (lines 194–203) currently returns:
  - Vocoder: `pl_latency_samples(fft)` = `PL_LATENCY_FRAME (128) + fft` (correct)
  - PSOLA: `pl_psola_nominal_latency(sr)` = `738` (missing `+128`!)
  - PSYNC: `pl_psync_nominal_latency(winMs, sr)` = `3009` (missing `+128`!)
- Consequence: Dry and Wet are misaligned by **128 samples (2.67 ms)** causing strong comb filtering at `Dry/Wet = 50 %`, and DAW Plugin Delay Compensation (PDC) is off by 128 samples.

### 3.2 Required Changes
1. **`src/dsp/pl_poly_engine.c` (`poly_latency()`):**
   - PSOLA: return `PL_POLY_FRAME_SIZE + pl_psola_nominal_latency(eng->sampleRate);` (`128 + 738 = 866` @ 48 kHz = 18.0 ms).
   - PSYNC: return `PL_POLY_FRAME_SIZE + pl_psync_nominal_latency(eng->psyncWindowMs, eng->sampleRate);` (`128 + 3009 = 3137` @ 40 ms / 48 kHz).
   - Vocoder: unchanged (`pl_latency_samples(fft)`).
2. **`src/dsp/pl_voice_pool.c` (`pl_voice_pool_prepare()`, lines 316–322):**
   - Update `pool->primeSamples` to match `poly_latency()`:
     - PSOLA: `PL_POLY_FRAME_SIZE + pl_psola_nominal_latency(pool->sampleRate)`
     - PSYNC: `PL_POLY_FRAME_SIZE + pl_psync_nominal_latency(pool->psyncWindowMs, pool->sampleRate)`
   - **CRITICAL — Do NOT add `+ PL_POLY_FRAME_SIZE` to `lpcDelay`!** Inside `pl_poly_engine_process()`, `pl_lpc_analyze()` and `pl_lpc_synthesize()` BOTH run inside the same 128-sample frame hop (`eng->inFIFO[0]` → `psolaLpc`/`psyncLpc` → `pl_lpc_synthesize`), so the delay between LPC analysis and synthesis is strictly the motor's internal delay (`pl_psola_nominal_latency` / `pl_psync_nominal_latency`), NOT `+ 128`!
3. **Update exact latency equality assertions in existing unit tests:**
   - `tests/psola_motor_test.c` (lines 161, 183, 225, 253): update expected `pl_instance_latency()` for PSOLA from `pl_psola_nominal_latency((double)PM_SR)` to `PL_LATENCY_FRAME + pl_psola_nominal_latency((double)PM_SR)` (`866`, which still satisfies `<= 0.020 * PM_SR = 960`!). Update the descriptive string on line 255 (`866` instead of `738`).
   - Verify `tests/psync_test.c` P10: P10 checks direct `pl_psync` (`impulse_latency == pl_psync_nominal_latency`, unchanged!) AND checks `psy_impulse_engine(440.0, 0) == psy_impulse_engine(440.0, 1)` (unchanged — both now equal `3137` = `pl_poly_engine_get_latency(eng)`!).
   - Verify `tests/psola_voice_test.c` (direct voice API, unchanged) and `tests/latency_matrix_test.c` (Vocoder only, unchanged).

---

## Step 4 — Fix Soft/Noisy MIDI Note-On "Puff / Click" (`src/dsp/pl_voice_pool.c`, `src/dsp/pl_poly_engine.c`)

### 4.1 Exact Root Cause
- When a previously-used voice (`vo->ranSinceReset == 1`) transitions `IDLE -> PRIMING` in `pl_voice_pool_note_on()` (`src/dsp/pl_voice_pool.c:787–825`), its DSP states (`vo->psola`, `vo->psolaLpc`, `vo->psync`, `vo->psyncLpc`, `vo->lpc`, `vo->outFIFO`) are **NOT reset**.
- Because PSOLA's `inRing` / `outAcc` / `wsum` holds up to 320 ms (`15,368` samples) of stale audio from the previous note while `primeSamples` is only 18 ms (`866` samples), stale grains + stale LPC IIR filter states + stale `gainCur` leak straight into the newly opened 10-ms fade-in — audible as a soft, noisy, inconsistent "puff / click" on almost every MIDI Note-On!
- Similarly, when `PL_VOICE_STEALING` finishes fading out (`vo->gain <= 0.0f` at `pl_voice_pool.c:1176–1186`) and activates `pendingNote`, neither the DSP buffers nor the smoothed pitch factor are reset cleanly, causing stale tail leakage and an unintended pitch glide from the stolen note.

### 4.2 Required Changes
1. **Verify all `*_reset()` functions are 100 % zero-allocation / RT-safe:**
   - Inspect `pl_psola_voice_reset()`, `pl_psync_reset()`, `pl_lpc_reset()`, and `sparta_pitchShift_reset()` before calling them in `pl_voice_pool.c`.
   - Confirm none of them call `malloc`/`calloc`/`free` or acquire locks.
2. **Add `voice_reset_dsp_state(PL_VoicePool* pool, PL_Voice* vo, float factor)` in `src/dsp/pl_voice_pool.c`:**
   - Zero `vo->outFIFO`, `vo->apX1`, `vo->apY1`.
   - Call `pl_psola_voice_reset` on `vo->psola` & `vo->psolaLpc` (if non-NULL).
   - Call `pl_psync_reset` on `vo->psync` & `vo->psyncLpc` (if non-NULL).
   - Call `pl_lpc_reset` on `vo->lpc` (if non-NULL) — clears `invState`, `fwdState`, `deState`, `trX`, `trY`, `irHist`, `gainCur = 1.0`, `rmsOut = 0.0`.
   - If `sparta_pitchShift_reset` is verified zero-alloc, call it on `vo->engine` (if non-NULL) as well — wait: verify `poly_attack_test` / `idle_skip_test` so Vocoder priming + reset behaves cleanly without double-delaying or breaking attack time!
   - Reset per-voice routing/warm flags cleanly:
     - `vo->directWasRun = 0; vo->lpcWasRun = 0; vo->directWarm = 0;`
     - `vo->removeGain = 0.0f; vo->warmInRms = 0.0f; vo->warmPathRms = 0.0f;`
     - Initialize `vo->formantBlend` immediately to match the active `pool->formantMode` (`0.0f` if `PRESERVE`/`PRESERVE_NN`/`REMOVE`, `1.0f` if `IGNORE`) and `vo->formantWarm = 0` when `pool->lpcShared` is already running, so Note-On starts directly on the requested path without a stale crossfade or 200 ms delay!
   - Call `voice_reset_all_factors(vo, factor)` so the new note starts on the exact target pitch with zero glide from the old note.
   - Re-apply current per-voice LPC configuration (`formantShift`, `formantMix`, `lpcOrder`, `nnEnabled`) if `pl_lpc_reset` clears any of those (verify `pl_lpc_reset` preserves config!).
3. **Call `voice_reset_dsp_state()` at both activation points in `pl_voice_pool.c`:**
   - In `pl_voice_pool_note_on()` when allocating an `IDLE` voice (`freeV >= 0`), keeping the existing `PL_VOICE_PRIMING` state transition for `ranSinceReset` so priming runs on **clean zeroed buffers** (zero stale leakage, existing `idle_skip` / `poly` / `poly_attack` state expectations preserved!).
   - In `pl_voice_pool_tick()` when `PL_VOICE_STEALING` reaches `vo->gain <= 0.0f` and switches to `pendingNote`: call `voice_reset_dsp_state(pool, vo, vo->factor)`. If `pool->primeSamples > 0`, transition through `PL_VOICE_PRIMING` (`vo->primeRemaining = pool->primeSamples;`) or short clean attack ramp so stolen voices also open cleanly without puffing! (Verify against `tests/poly_test.c` and `tests/poly_attack_test.c`!).
4. **Verify PSOLA cold-start fade on Note-On:**
   - Remember `pl_psola_voice_reset()` sets `v->fadeGain = 0.0` (5-ms fade-in). Combined with `PL_VOICE_PRIMING` (`primeSamples` = 18 ms) + `primeFadeInc` (10-ms fade-in), the voice output starts strictly from `0.0` with zero stale audio and ramps smoothly to `1.0` with zero click/puff!
   - Check `pl_poly_engine.c` for `PL_VOICE_PRIMING` in PSOLA/PSYNC + LPC: ensure `pl_lpc_shared_process()` runs whenever ANY voice is `ACTIVE`, `PRIMING`, `RELEASING`, or `STEALING` (already true if `activeCount > 0` — double-check!).

---

## Step 5 — Raise Internal Upper Pitch-Factor Clamp to `16.0` (+4 Octaves / +48 st)

### 5.1 Scope & Exact Constant Updates
Raise ONLY the **upper** internal pitch-factor clamp from `4.0` (+2 octaves) to **`16.0`** (+4 octaves). Keep the **lower** clamp at **`0.25`** (−2 octaves, so PSOLA's `maxGrain` buffer size does NOT grow!) and keep `PL_PARAM_PITCH_SEMITONES` UI range unchanged (`-24..+24`).

1. **DSP Engine Headers (`4.0` → `16.0`):**
   - `src/dsp/sparta_pitch_shift.h`: `SPARTA_PITCH_SHIFT_MAX_FACTOR` → `( 16.0 )`
   - `src/dsp/pl_psola.h`: `PL_PSOLA_MAX_FACTOR` → `( 16.0f )`
     - Verify `pl_psola.c` at `factor = 16.0`:
       - `ps = period / factor` is clamped `>= 1.0`, `maxGrains = 3 * nSamples + 32` (= 416 per 128-sample block; at 1200 Hz & `factor = 16`, `ps = 2.5` → 52 grains/block, well below 416).
       - Anti-aliasing filter cutoff `fc = 0.42 * sr / factor`: at 48 kHz & `factor = 16.0`, `fc = 1260 Hz` (well above the 200 Hz floor!).
       - Verify `pl_psola` grain read-step `step = factor = 16.0` stays strictly inside `inRing` bounds for all `L`!
   - `src/dsp/pl_psync.h`: `PL_PSYNC_MAX_FACTOR` → `( 16.0f )`
     - Verify `pl_psync.c` bin-splatting at `factor = 16.0`: `kOut = k * factor` skips cleanly when `kOut >= N/2` (no out-of-bounds array writes!).
   - `src/dsp/pitch_shifter_codec.h`: `PITCH_SHIFTER_MAX_SHIFT_FACTOR` → `( 16.0f )`
2. **MIDI & Reference Tracking Headers (`4.0f` → `16.0f`):**
   - `src/midi/pl_factor_resolver.h`: `PL_FACTOR_MAX` → `( 16.0f )` (applies automatically to `pl_factor_resolver.c`, `pl_factor_source.c`, `pl_factor_chain.c`).
   - `src/analysis/pl_reference_track.h`: `PL_REF_RATIO_MAX` → `( 16.0f )` (allows e.g. bass on Input 1 following a higher vocal on Input 2; verify `tests/reference_test.c` still passes!).
3. **Guards that MUST stay at `4.0` (DO NOT raise):**
   - `src/dsp/pl_formant_nn.c`: clamp `factor` input to `[0.25f, 4.0f]` (Step 1.2).
   - `src/dsp/pl_lpc.c:1488`: keep `if (alpha > 4.0) alpha = 4.0;` so `irScratch` (`PL_LPC_IR_TAPS * 4 + 4`) never overflows.
   - `src/dsp/sparta_pitch_shift.c:1217`: keep `if (s > 4.0f) s = 4.0f;` (Cepstrum formant gain cap, NOT pitch factor).
   - `src/core/pl_params.c`: keep `pitchSemitones` range `-24.0..+24.0` unchanged.
4. **Update existing unit tests that explicitly assert the old `4.0` upper clamp:**
   - `tests/midi_in_test.c` (`test_i6`): test high MIDI note exceeding +48 st (e.g., Note 125 vs Fixed A4 = 69 → +56 st → clamped to `16.0f`) and `pitch_shifter_setPitchShiftFactor(hPS, 20.0f)` → `16.0f`; lower clamp stays `0.25f`.
   - `tests/semitones_test.c` (`test_j2`, `test_j3`): verify `+24 -> 4.0`, `+48 -> 16.0`, `+60 -> 16.0` (clamp), `-24 -> 0.25`, `-40 -> 0.25` (clamp); `apply(2.0, +48) -> 16.0` (clamp).
   - `tests/factor_chain_test.c` (`test_k3_clamp`): `+30 + 30 = +60 st` → `clamped == 1`, `factor == 16.0f` (`PL_FACTOR_MAX`); lower clamp stays `0.25f`.

---

## Step 6 — Automated Synthetic Regression Tests (`tests/package_c_test.c` + `tests/CMakeLists.txt`)

Create a new test executable `pl_package_c_test` (`tests/package_c_test.c`), registered in `tests/CMakeLists.txt` with `LABELS "core"` and `pl_add_rt_guard(pl_package_c_test)`, using **100 % synthetic signals** (so CI runs cleanly without `./datasets/`):

- **`C1` — NN Formant Wiring Direction** (compiled conditionally under `#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN`; skipped gracefully with a clear info line when `NN=OFF`, and executed in `make testnn`):
  - Render a synthetic vowel (150 Hz harmonic series, F1 = 730 Hz, F2 = 1090 Hz) at `+12 st` through `PL_PolyEngine` (PSOLA, shared mode) AND standalone `pl_lpc` (unshared mode) for `IGNORE`, `PRESERVE`, and `PRESERVE_NN`.
  - Verify `PRESERVE_NN` output spectral envelope correlates significantly better with `1 / A_nn` than with `A_nn / A_src` (proving the filter chain is NOT backwards!), and in unshared mode `PRESERVE_NN` differs clearly from `IGNORE` (proving NN does NOT cancel itself out!).
  - Verify `pl_formant_nn_predict` with `factor = 16.0f` equals `factor = 4.0f` (clamped safely to training range, finite, stable poles).
- **`C2` — LPC Cold-Start Non-Clipping & Delay-Aligned Level Stability:**
  - Feed a bursty synthetic bass/vocal signal (500 ms silence → abrupt 400 ms pluck/vowel at peak `0.5` → 300 ms silence → abrupt 400 ms burst at peak `0.5`) through PSOLA + `PRESERVE` and PSYNC (40 ms) + `PRESERVE` at `+12 st`.
  - Assert: all finite, `maxPeak < 0.92` (zero limiter clipping!), `maxJump < 0.45`, steady-state RMS within `±3 dB` of input RMS.
- **`C3` — LPC Long-History (96 kHz / 80 ms Pitch-Sync Window) & Down-Pitch `formantShift`:**
  - Run `PL_PolyEngine` with PSYNC `windowMs = 80` at `sr = 96000 Hz` (`delay > 8000` samples!) + `PRESERVE`: verify finite output and preserved formant peak (proving `PL_LPC_HISTORY = 256` covers long delays without wrap-around!).
  - Run PSOLA + `PRESERVE` at `-12 st` (`factor = 0.5`) comparing `formantShift = 1.0` vs `formantShift = 0.0`: verify `formantShift = 0.0` shifts the formant band downward relative to `formantShift = 1.0` (proving `alpha < 1.0` works!).
- **`C4` — PSOLA & PSYNC 0-Sample Dry/Wet Impulse Alignment:**
  - For PSOLA and PSYNC (40 ms) in `PL_PolyEngine` (`factor = 1.0`, `formantMode = IGNORE`), compare impulse peak sample index at `dryWet = 0.0` vs `dryWet = 1.0` against `pl_poly_engine_get_latency(eng)`.
  - Assert `|wetPeak - dryPeak| <= 1` sample AND `dryPeak == pl_poly_engine_get_latency(eng)`!
- **`C5` — MIDI Note-On Clean Re-Triggering & Voice-Stealing (No Puff / Click):**
  - Run `PL_PolyEngine` in `MIDI_POLY` (`FOLLOW_INPUT`) with a 55 Hz synthetic bass signal across 6 repeated Note-On / Note-Off cycles (and a 1-voice stealing transition) for PSOLA (`IGNORE` + `PRESERVE`), PSYNC (`IGNORE` + `PRESERVE`), and Vocoder (`IGNORE`).
  - Also test muted-input-at-retrigger (loud note → Note-Off → silence input → Note-On): assert stale-buffer leakage peak `< 1e-4` (proving zero stale grains/LPC tail bleed through!).
  - For continuous-input Note-On cycles, assert no transient spike (`onsetPeak < 2.0 * steadyPeak` and `onsetMaxJump < 0.35`).
- **`C6` — +4-Octave Pitching (`factor = 16.0`) Across All 3 Engines:**
  - Feed a 31 Hz (`B0`) harmonic signal into `PL_PolyEngine` (`MIDI_POLY`, `FOLLOW_INPUT`, MIDI Note 71 = 493.9 Hz → `factor ≈ 15.93`) for Vocoder, PSOLA, and PSYNC (40 ms, plus `PRESERVE` and `PRESERVE_NN` when enabled).
  - Assert: all finite, dominant output spectral peak within `±3 %` of `493.9 Hz` (proving `> 4.0` up to `16.0` works end-to-end!), and `pl_rt_guard_violation_count() == 0`!

---

## Step 7 — Post-Change Benchmark, Full QA, Documentation & Commits

1. **Re-run `tmp/pkg_c_bench.c` (same exact benchmark from Step 0!)** on real `./datasets/` WAVs and synthetic probes; record the complete **Before vs. After** comparison for B1–B5.
2. **Run full verification suite:**
   - Standard tests (`PL_ENABLE_FORMANT_NN=OFF`): `make test` (note exact status of `psync_mod`, `psola_shift`, `psola_mix` — expect `psync_mod` to improve/pass; verify ALL other tests pass, including `ab_null`, `offline_render`, `instance_render`, `package_c`!).
   - NN tests (`PL_ENABLE_FORMANT_NN=ON`): `make testnn` (verify `formant_nn` and `package_c` C1 pass!).
   - Core-only build (`-DPL_WITH_JUCE=OFF`): configure + build + `ctest -L core`.
   - Full plugin builds: `make` (default) AND `make buildnn` (NN build).
   - Sanitizers on touched/new tests:
     - **ASan + UBSan** on `package_c`, `psola_motor`, `psola_formant`, `psola_formant_switch`, `psync`, `psync_mod`, `poly`, `poly_attack`, `idle_skip`, `midi_in`, `semitones`, `factor_chain`, `reference`, `formant_nn` (NN=ON).
     - **TSan** on `package_c`, `poly`, `psola_motor`, `instance`.
3. **Update documentation:**
   - `docs/STATUS.md`: concise Package C section with Before/After numbers from real `./datasets/` and synthetic benchmarks, updated latency numbers (`PSOLA = 866`, `PSYNC 40 ms = 3137` @ 48 kHz), and exact test/sanitizer summary.
   - `docs/DSP_AUDIT_2026-11-26.md`: mark **Paket C** as `✅ umgesetzt auf feat/package-c-formants-signalpath`.
   - `docs/PARAMETERS.md`: if internal factor clamp (`0.25..4.0`) is mentioned in prose, note the raised internal upper range (`0.25..16.0`, +4 octaves for `MIDI_POLY`/`MIDI_MONO`/`REFERENCE`) while keeping `pitchSemitones` documented as `-24..+24`.
4. **Clean local commits on `feat/package-c-formants-signalpath` (NO `git push`!):**
   - Group logically (e.g., Step 1 NN wiring, Step 2 LPC fixes, Step 3 latency fix, Step 4 MIDI Note-On fix, Step 5 +4-octave clamp, Step 6+7 tests & docs).
   - Verify `git status` is clean (`tmp/` and `datasets/` untracked/ignored, zero build artifacts staged).

---

## Success Criteria Checklist

- [ ] Step 0 baseline measured on real `./datasets/` audio & synthetic probes BEFORE any `src/` edit.
- [ ] `bewahren (NN)` whitens with `A_src` and synthesizes with delay-aligned `1 / A_nn` in both shared and unshared paths; NN `factor` feature clamped to `[0.25, 4.0]`.
- [ ] `PSOLA Preserve` & `PSYNC Preserve` have **0 limiter clips** (`maxPeak < 0.92`) on all tested real `./datasets/` bass and vocal recordings (down from up to 304 clips).
- [ ] `PL_LPC_HISTORY == 256` works cleanly at 96 kHz / 80 ms Pitch-Sync windows; `formantShift < 1.0` works on down-pitch and skips FIR when `alpha ≈ 1.0`.
- [ ] PSOLA (`866` @ 48 kHz) and PSYNC (`3137` @ 40 ms / 48 kHz) Dry/Wet impulse alignment error is `<= 1` sample (down from `128` samples).
- [ ] MIDI Note-On & Voice-Stealing produce zero stale-buffer leakage (`< 1e-4` on muted retrigger) and no noisy onset puff/click across all 3 engines + Formant Preserve.
- [ ] Internal pitch factor reaches `16.0` (+4 octaves) across Vocoder, PSOLA, PSYNC, `MIDI_POLY`, `MIDI_MONO`, and `REFERENCE` (verified on 31 Hz B0 → 494 Hz B4); lower clamp remains `0.25`.
- [ ] `ab_null`, `offline_render`, `instance_render` remain bit-identical without regenerating golden files.
- [ ] `pl_rt_guard` = `0` violations; ASan/UBSan & TSan clean; `make`, `make buildnn`, `make test`, `make testnn`, and core-only build green (with exact status of pre-existing `psync_mod`/`psola_shift`/`psola_mix` reported transparently).
- [ ] `datasets/` untouched; nothing pushed to remote.
