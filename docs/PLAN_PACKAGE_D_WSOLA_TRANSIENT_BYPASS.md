# Implementation Plan — Package D: WSOLA Engine & Unvoiced-/Transient-Bypass

- **Target branch:** `feat/package-d-wsola-transient-bypass` (branched from `main` at `0d6adb2`)
- **Audit reference:** `docs/DSP_AUDIT_2026-11-26.md` (Package D — Time-Domain Quality & Consonant/Attack Preservation)
- **Primary goals:**
  1. **Add WSOLA (`PL_VOICE_MOTOR_WSOLA = 3`) as a 4th selectable engine (`"WSOLA"`):** Waveform-Similarity Overlap-Add time-scale modification + anti-aliased cubic resampling — pitch-detector independent, low inter-harmonic noise floor (solving PSOLA's noisy sidebands on `+12 st` vocals & bass), works cleanly down to 5-string E-Bass `B0` (`30.9 Hz`) AND on polyphonic chords, supports full LPC + NN formant preservation and all unified parameters (`glideMs`, snap, `0.25..16.0` range).
  2. **Add shared Unvoiced-/Transient-Bypass (`pl_transient_bypass`):** Automatically detects vocal fricatives/sibilants (`s, f, sh, h`) and sharp plosive/pick attacks (`t, k, p`, bass slap/pick) and smoothly crossfades the latency-aligned raw signal 1:1 into **PSOLA**, **WSOLA**, and **Pitch-Sync FFT** (after pitch shift & LPC formant synthesis) — rescuing consonants from time-domain smearing and LPC formant dips (`−22 dB` measured on real `Nicolas Vocal Riff.wav`) while leaving pitched vowels/notes 100 % pitched!

---

## 0. Mandatory Guardrails & Scope Boundaries

1. **No unauthorized scope expansion:**
   - Do **NOT** modify Phase Vocoder Phase-Locking (reserved for Package E) or implement Multi-Resolution FFT (reserved for Package F).
   - Do **NOT** touch `src/dsp/pl_psola.{h,c}` pitch-grain math (PSOLA stays intact as Choice `1` so users can A/B compare PSOLA vs. WSOLA directly!).
   - Do **NOT** add new UI parameters other than appending Choice index `3` (`"WSOLA"`) to existing `engineMotor` (`PL_PARAM_ENGINE_MOTOR`) — existing Choice indices `0` (`Phase Vocoder`), `1` (`PSOLA`), `2` (`Pitch-Sync FFT`) MUST remain unchanged!
   - Do **NOT** touch `tests/engine_stability_test.c` T2 threshold (`1.2554 dB`).
   - Do **NOT** use `-ffast-math` or `-march=native`.
   - Do **NOT** run `git push`.
   - Do **NOT** commit, modify, or delete any file inside `./datasets/` (private user recordings, gitignored) or `tmp/` (disposable benchmarks, gitignored).
2. **Real-time audio-thread rules (`AGENTS.md`):**
   - Pure C11 under `src/dsp/` and `src/core/`; zero JUCE/C++ dependencies; public symbols prefixed `pl_`.
   - Zero heap allocations, zero locks, zero file I/O, zero logging in `process()`.
   - Every new module (`pl_wsola`, `pl_transient_bypass`) MUST pass `pl_rt_guard` with `0` violations and receive its own `ctest` target in `tests/CMakeLists.txt` (Label `core`).
3. **Reference/golden integrity:**
   - `ab_null`, `offline_render`, and `instance_render` (Phase Vocoder / default path) MUST remain **100 % passing and bit-identical** — do NOT regenerate any audio golden files.
   - **Expected golden update (`tests/baseline/params_golden.txt`):** Line 22 (`engineMotor`) legitimately gains the new 4th choice (`Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA`, max `2 -> 3`). Document this single-line update explicitly in your final report to the user (per `AGENTS.md` golden-file rule).
4. **Measure BEFORE editing (mandatory `AGENTS.md` rule):**
   - Step 0 MUST produce quantitative baseline measurements on real `./datasets/` WAVs and synthetic signals **before** creating or modifying any file under `src/`.
5. **Pre-existing test baseline note (from `main` at `0d6adb2`):**
   - 3 pre-existing core test failures exist on `main`: `psync_mod` (1 case: `200 Hz / 1.00 / FM=1 / sin`), `psola_shift` (`S3 +0.43 dB`), `psola_mix` (`M2 1.8 dB`). Do NOT tune their thresholds; report exact before/after status transparently in `docs/STATUS.md`.

---

## Step 0 — Baseline Measurements (`tmp/pkg_d_bench.c`, NO `src/` edits yet)

Create `tmp/pkg_d_bench.c` linked against `build-test` (`libpl_instance.a`, `libpl_dsp.a`, etc. — and `build-test-nn` if testing NN) to measure the **BEFORE** state on both real recordings in `./datasets/` and synthetic signals:

1. **D0.1 — Inter-Harmonic Noise Floor ("Rauschsockel") & Polyphony Baseline:**
   - Synthetic 150 Hz harmonic vocal (`+12 st`) and 41.2 Hz (`E1`) / 30.9 Hz (`B0`) harmonic bass (`+12 st`) through **PSOLA (`IGNORE` & `PRESERVE`)** and **PSYNC 40 ms**:
     - Measure dominant pitch error (%), inter-harmonic noise floor (dB between harmonics `f_out * (k + 0.5)` relative to harmonic peaks), and RMS.
   - Real `./datasets/Bass Chords.wav`, `./datasets/Bass B0.wav`, `./datasets/Bass A1.wav`, `./datasets/Nicolas Chest Voice.wav` (`+12 st`, PSOLA `IGNORE` & `PRESERVE`):
     - Measure `maxPeak`, `clips (>= 0.965)`, `maxJump`, and inter-harmonic / spectral roughness metric.
2. **D0.2 — Consonant & Transient Preservation Baseline:**
   - Synthetic **Consonant + Vowel Staccato** (`30 ms` high-frequency `"t/s"` consonant burst + `220 ms` `160 Hz` vowel, repeated 3× with `-55 dBFS` room noise) through PSOLA (`IGNORE` & `PRESERVE`) and PSYNC (`IGNORE` & `PRESERVE`) at `+7 st`:
     - Measure consonant 30-ms RMS vs input (`dB`), vowel attack RMS (`dB`), vowel steady RMS (`dB`), and vowel pitch accuracy (%).
   - Real `./datasets/Nicolas Vocal Riff.wav`, `./datasets/Bass Deep Slap.wav`, `./datasets/Basse Fast Riff.wav` through `PL_Instance` (PSOLA `PRESERVE` & PSYNC `PRESERVE`, `+7 st` / `+12 st`, `pitchMin = 70 Hz` for vocals / `25 Hz` for bass):
     - Record `worst30msDip (dB)` on active segments (expect ~`−22 dB` around `5080 ms` on `Nicolas Vocal Riff.wav`!) and limiter clip counts on `Bass Deep Slap.wav` & `Basse Fast Riff.wav`.
3. **D0.3 — Real-Time CPU Baseline (48 kHz, 128-sample blocks = 2.67 ms budget):**
   - Measure `µs/block` and `% of 2.67 ms budget` for 1 voice and 4 voices of PSOLA (`IGNORE` & `PRESERVE`) and PSYNC (`IGNORE` & `PRESERVE`) as the reference target for WSOLA.

---

## Step 1 — Implement WSOLA Core Engine (`src/dsp/pl_wsola.h`, `src/dsp/pl_wsola.c`)

Add `src/dsp/pl_wsola.c` to `pl_dsp` in `CMakeLists.txt`. Design it cleanly in pure C11 mirroring `pl_psola.{h,c}`'s API ergonomics so integration into `PL_VoicePool` and `PL_PolyEngine` is straightforward.

### 1.1 Public API (`src/dsp/pl_wsola.h`)
- Constants:
  - `PL_WSOLA_MIN_FACTOR ( 0.25f )`
  - `PL_WSOLA_MAX_FACTOR ( 16.0f )`
  - Window / search geometry (scaled cleanly to `sampleRate`):
    - Grain window length `L = round(0.020 * sr)` (`960` samples @ 48 kHz = 20 ms), rounded to an even integer so `H_s = L / 2` (`480` samples = 10 ms) gives **exact Hann 50 % COLA (`w[i] + w[i + H_s] == 1.0`)**!
    - Search radius `W_search = round(0.0165 * sr)` (`792` samples @ 48 kHz = ±16.5 ms → total search span `33 ms`, covering full waveform periods down to **`30.3 Hz`**, i.e. 5-string bass `B0 = 30.87 Hz`!).
    - Nominal internal latency:
      ```c
      int pl_wsola_nominal_latency(double sampleRate);
      ```
      Defined strictly as `H_s + W_search` (`~26.5 ms`, `1272` samples @ 48 kHz; with `PL_POLY_FRAME_SIZE = 128`, total reported plugin latency is `1400` samples = `29.2 ms` @ 48 kHz — less than half of Pitch-Sync FFT 40 ms!).
- Functions (all RT-safe except `create`/`destroy`/`prepare`):
  - `PL_WsolaVoice* pl_wsola_voice_create(int nChannels, double sampleRate, int maxBlock);`
  - `void pl_wsola_voice_destroy(PL_WsolaVoice** v);`
  - `void pl_wsola_voice_prepare(PL_WsolaVoice* v, double sampleRate, int nChannels, int maxBlock);`
  - `void pl_wsola_voice_reset(PL_WsolaVoice* v);`
  - `int  pl_wsola_voice_latency(const PL_WsolaVoice* v);`
  - `void pl_wsola_voice_set_factor(PL_WsolaVoice* v, float factor);`
  - `void pl_wsola_voice_set_glide_ms(PL_WsolaVoice* v, float ms);`
  - `void pl_wsola_voice_reset_factor(PL_WsolaVoice* v, float factor);`
  - `float pl_wsola_voice_smoothed_factor(const PL_WsolaVoice* v);`
  - `void pl_wsola_voice_process(PL_WsolaVoice* v, const float* const* in, float* const* out, int nChannels, int nSamples);`

### 1.2 Algorithm Details (`src/dsp/pl_wsola.c`)
1. **Anti-Aliasing Pre-Filter (constant `O(nSamples)` cost even at `factor = 16.0`!):**
   - Apply a 4th-order (two cascaded 2nd-order Butterworth biquads) low-pass filter on the input before writing `inRing` whenever `factorCur > 1.02`, with cutoff `fc = clamp(0.42 * sr / factorCur, 200.0, 0.45 * sr)` (identical principle to `pl_psola.c`!).
   - Smoothly bypass the AA filter when `factorCur <= 1.0` (so `factor == 1.0` stays 100 % transparent and down-pitch preserves full bandwidth!).
2. **WSOLA Time-Scale Modification (TSM) Producer → Intermediate Ring (`tsmRing`):**
   - Maintain an input ring buffer `inRing` large enough to hold `>= 2 * (L + 2 * W_search) + maxBlock` (e.g., power-of-two `ringMask`, `>= 8192` samples @ 48 kHz, `>= 16384` @ 96 kHz).
   - Maintain a precomputed periodic Hann window `win[0..L-1]`: `win[i] = 0.5f * (1.0f - cosf(2*pi*i / L))` so `win[i] + win[i + H_s] == 1.0f` identically (zero division by `wsum`, zero edge blowup!).
   - Maintain an intermediate overlap-add buffer `tsmRing` (power-of-two size `>= 4096 + ceil(maxBlock * 16.0)` so even `factor = 16.0` with `maxBlock = 128` fits with huge headroom — e.g. `8192` samples = 32 KiB per voice!).
   - **Per-sample factor smoothing & resampler consumption:**
     - Push `nSamples` (anti-aliased if `factorCur > 1.02`) into `inRing`, advancing `inWritePos` (monotonic `int64_t`).
     - For each output sample `s = 0..nSamples-1`:
       - Advance `factorCur` with `glideMs` 1-pole smoothing (matching `pl_psola.c` / `sparta_pitch_shift.c`).
       - While `tsmReadyPos < tsmReadPos + 4.0` (ensure 4 samples available ahead of `tsmReadPos` for 4-point Cubic Hermite interpolation!):
         - Produce ONE WSOLA synthesis frame of hop `H_s` into `tsmRing` at `tsmWritePos`:
           - **Nominal analysis center/start:** Track a continuous floating-point analysis anchor `anaNominal` that advances by `H_s / factorCur` per produced TSM frame, AND gently phase-anchor / clamp `anaNominal` strictly inside `[inWritePos - nominalLatency - W_search, inWritePos - nominalLatency + W_search]` (actually even simpler: derive `anaNominal` directly from the exact input sample corresponding to `tsmWritePos` minus `nominalLatency` so **long-term latency drift is mathematically impossible — strictly `0` samples drift forever!**).
             - Let's verify the exact drift-free time-mapping formula:
               - At every output sample `s`, `inWritePos` increments by `1`, and `tsmReadPos` increments by `factorCur`.
               - Wait: at constant `factor`, `tsmWritePos - tsmReadPos` stays within `[0, H_s + 4]`.
               - What input timestamp corresponds to `tsmWritePos`? If we advance `anaPos` by `H_s / factorCur` per TSM frame, `anaPos` tracks `inWritePos - nominalLatency` closely; to guarantee **zero cumulative rounding drift** over hours of runtime AND **exact latency alignment** (`dry == wet` to `±1` sample!), compute:
                 - `targetAna = (double)(inWritePos - latency) + (tsmWritePos - tsmReadPos) / factorCur - (double)(L / 2)` (wait: carefully verify the exact sample offset with a unit impulse at `factor = 1.0` so that an impulse at `in[0]` appears at `out[pl_wsola_nominal_latency(sr)]` within `±1` sample!!).
                 - Verify this explicitly in `tests/wsola_test.c`!
           - **Natural continuation template `T`:** `nat = prevGrainStart + H_s` (the samples immediately continuing the previous grain's first half, i.e., `inRing[nat .. nat + H_s - 1]`).
           - **Two-stage Coarse-to-Fine Normalized Cross-Correlation (NCC):**
             - Search `delta ∈ [-W_search, +W_search]` around `nom = llround(targetAna)` (clamped so `[nom + delta, nom + delta + L - 1]` stays strictly inside available `inRing` history `[inWritePos - maxAvail, inWritePos - 1]` — never reading future/unwritten samples!).
             - If `fabs(factorCur - 1.0) < 1e-3`: choose `delta = 0` directly (exact transparent passthrough!).
             - Compute template energy `eT` (decimated by 4). If `eT < 1e-10f` (silence), choose `delta = 0`.
             - **Stage 1 (Coarse):** `delta` step = `4`, correlation sample step = `4` across `H_s` samples (`L_corr = H_s`), scoring:
               `score = dot / sqrtf(eT * eC + 1e-12f) - 0.01f * (deltaNorm * deltaNorm)`
               (the tiny `-0.01 * (delta/W)^2` tie-breaker prevents edge drift on pure sine/noise!).
             - **Stage 2 (Fine):** `delta ∈ [bestCoarse - 4, bestCoarse + 4]` at step `1`, correlation sample step = `2` (or `1`), selecting exact integer `bestDelta`!
           - **Exact 50 % Hann Overlap-Add:**
             - For `k = 0..H_s-1`: `tsmRing[(tsmWritePos + k) & tsmMask] = overlapTail[k] + win[k] * inRing[(bestStart + k) & inMask]`.
             - For `k = 0..H_s-1`: `overlapTail[k] = win[H_s + k] * inRing[(bestStart + H_s + k) & inMask]`.
             - `prevGrainStart = bestStart;`
             - `tsmWritePos += H_s;`
             - `tsmReadyPos = tsmWritePos;`
       - **4-Point Cubic Hermite (Catmull-Rom) Resampler:**
         - Read `y[-1], y[0], y[1], y[2]` from `tsmRing` around `floor(tsmReadPos)` with fractional part `t ∈ [0, 1)`:
           - Compute Catmull-Rom cubic interpolation → `sample`.
         - Apply `5 ms` post-reset fade-in (`fadeGain`, identical to `pl_psola.c` to prevent cold-start clicks) and denormal/NaN sanitization.
         - Advance `tsmReadPos += factorCur;`
3. **Verify `factor == 1.0` Transparency & Impulse Latency:**
   - At `factor == 1.0`, `nom` advances by `H_s` per frame, `delta = 0`, `win[k] + win[H_s + k] == 1.0`, cubic resampler samples exact integer positions → output equals input delayed by `pl_wsola_nominal_latency(sr)` to better than `-60 dB`!

---

## Step 2 — Integrate WSOLA as 4th Engine (`PL_VOICE_MOTOR_WSOLA = 3`)

1. **`src/dsp/pl_voice_pool.h` & `src/dsp/pl_voice_pool.c`:**
   - Add `PL_VOICE_MOTOR_WSOLA = 3` to `PL_VoiceMotor`.
   - Include `"pl_wsola.h"` and add `PL_WsolaVoice* wsola; PL_WsolaVoice* wsolaLpc;` to `PL_Voice`.
   - In `pl_voice_pool_set_motor()`: raise upper clamp to `PL_VOICE_MOTOR_WSOLA`.
   - In `pl_voice_pool_prepare()`:
     - Set `pool->primeSamples = PL_POLY_FRAME_SIZE + pl_wsola_nominal_latency(pool->sampleRate)` for `PL_VOICE_MOTOR_WSOLA`.
     - Create `vo->wsola` and `vo->wsolaLpc` (mono `nChannels = 1`, `PL_POLY_FRAME_SIZE`) ONLY when `pool->motor == PL_VOICE_MOTOR_WSOLA` (zero wasted RAM when another motor is active!).
     - Set `lpcDelay = pl_wsola_nominal_latency(pool->sampleRate)` (without `+128`, same exact rule as PSOLA & PSYNC!).
   - Destroy `vo->wsola` and `vo->wsolaLpc` in `pl_voice_pool_destroy()` and `pl_voice_pool_prepare()`.
   - Wire `vo->wsola` / `vo->wsolaLpc` in:
     - `pl_voice_pool_reset()`
     - `voice_reset_dsp_state()` (MIDI Note-On / Stealing clean reset!)
     - `voice_reset_all_factors()`
     - `pl_voice_pool_set_voice_factor()`
     - `pl_voice_pool_snap_voice_factor()`
     - `pl_voice_pool_set_glide_ms()`
     - `pl_voice_pool_voice_smoothed_factor()`
2. **`src/dsp/pl_poly_engine.h` & `src/dsp/pl_poly_engine.c`:**
   - Update `poly_latency()` for `PL_VOICE_MOTOR_WSOLA`: return `PL_POLY_FRAME_SIZE + pl_wsola_nominal_latency(eng->sampleRate)`.
   - Update `pl_poly_engine_set_motor()` upper clamp to `PL_VOICE_MOTOR_WSOLA`.
   - Shared LPC analysis (`eng->motor != PL_VOICE_MOTOR_VOCODER`) already activates automatically for WSOLA!
   - Add the `PL_VOICE_MOTOR_WSOLA` branch in `pl_poly_engine_process()` following the exact same proven structure as `PL_VOICE_MOTOR_PSOLA` (including Package A direct-path shutdown when `formantBlend == 0`, LPC `PRESERVE`/`PRESERVE_NN`/`REMOVE` with 20 ms blend, and `lpc_synthesize`).
3. **`src/dsp/pl_poly_swap.c` & `src/core/pl_instance.c`:**
   - Update all motor validity checks / clamps (`pl_poly_swap.c:570, 1089, 1116, 1124` and `pl_instance.c:849, 1404`) from `PL_VOICE_MOTOR_PSYNC` (`2`) to `PL_VOICE_MOTOR_WSOLA` (`3`).
4. **Parameter Descriptor, GUI, Golden & Docs:**
   - `src/core/pl_params.c`: append `"WSOLA"` to `kEngineMotorChoices` (`max = 3.0`, `nChoices = 4`, `def = 0.0` unchanged). Update description text.
   - `src/gui/PluginEditor.cpp`: update `motorBox` tooltip to explain WSOLA alongside Phase Vocoder, PSOLA, and Pitch-Sync FFT (keep `psyncWindowSlider` enabled only for index `2`).
   - `tests/params_test.c`: add `"WSOLA"` to `motorChoices` (`4` entries).
   - `tests/baseline/params_golden.txt`: update line 22 (`engineMotor` max `2 -> 3`, choices add `, WSOLA`).
   - `docs/PARAMETERS.md` & `docs/SIGNAL_PATHS.md`: document Choice `3 = WSOLA` and its signal path (LPC/NN formant preservation + transient bypass).

---

## Step 3 — Implement Shared Unvoiced- & Transient-Bypass (`src/dsp/pl_transient_bypass.{h,c}`)

Add `src/dsp/pl_transient_bypass.c` to `pl_dsp` in `CMakeLists.txt`.

### 3.1 Architecture & Zero-Latency-Mismatch Guarantee
- Runs **once per 128-sample frame** inside `PL_PolyEngine` (`src/dsp/pl_poly_engine.c`) for **PSOLA**, **WSOLA**, and **Pitch-Sync FFT** (NEVER for Phase Vocoder, keeping `ab_null`/`offline_render`/`instance_render` 100 % bit-identical!).
- Exposes a clean toggle API on `PL_PolyEngine`:
  ```c
  void pl_poly_engine_set_transient_bypass(PL_PolyEngine* eng, int enabled);
  int  pl_poly_engine_get_transient_bypass(const PL_PolyEngine* eng);
  ```
  Default = **`1` (enabled)**! (Allows clean A/B measurement in benchmarks/tests and future UI wiring if desired.)
- **Preallocated shared delay ring (in `PL_TransientBypass`, allocated in `prepare()`, zero RT alloc):**
  - `rawRing[PL_TB_MAX_DELAY]` (power-of-two `>= 32768` samples = 128 KiB, covers even 200 ms PSYNC @ 96 kHz!) stores the mono input `eng->inFIFO[0]`.
  - `maskRing[PL_TB_MAX_DELAY]` (matching ring of `float` or 1-per-block + sample smoothing) stores the target bypass gate `[0.0f .. 1.0f]`!
  - Because `motorDelay >= 738` samples (~15 ms), reading `maskRing` at `motorDelay - preFadeSamples` (`preFade = 2 ms`) gives **free 2-ms lookahead** so the smooth `4 ms` crossfade is ALREADY at `1.0` the instant the transient/consonant arrives in `rawDelayed[0..127]`!

### 3.2 Dual-Cue Acoustic Detector (Zero False Triggers on Steady Tones, Bass, or Chords!)
Compute per 128-sample frame on `eng->inFIFO[0]` (`O(128)`, zero FFT, zero alloc):
1. **1st-order High-Pass Filter (`fc ≈ 2200 Hz`):** splits frame into `hf` (high-frequency content) and `full` (total signal):
   - `fullRms` = RMS of `in[0..127]`
   - `hfRms`   = RMS of `hp(in)[0..127]`
   - `hfRatio = hfRms / (fullRms + 1e-9f)`
   - `zcr`     = zero-crossing rate of `in[0..127]` (`crossings / 128.0f`, scaled to `sr / 48000.0f`)
2. **Cue A — Unvoiced Fricative / Sibilant (`s`, `sh`, `f`, `h`, breath):**
   - Trigger when:
     - `fullRms > 0.004f` (~−48 dBFS, ignore quiet room noise!)
     - `hfRatio > 0.65f` (dominant energy above 2.2 kHz!)
     - `zcr > 0.14f * (48000.0f / (float)sr)` (mean frequency > ~3.3 kHz!)
     - `!detVoiced` (not a strongly pitched periodic note)
   - Notice: A pitched vowel, E-Bass note, or guitar chord has dominant energy below 2.2 kHz (`hfRatio << 0.65`) and low ZCR, so Cue A **NEVER** fires on vowels, bass, or chords — even in `FIXED_A4` tests where `detVoiced == 0`!
3. **Cue B — Hard Transient / Plosive / Pick-Slap Onset (`t`, `k`, `p`, bass slap/pick):**
   - Track a fast envelope (`tau ≈ 3 ms` per frame → `fastRms = fullRms`) and a slower background envelope (`tau ≈ 60 ms`, updated smoothly from `fullRms`, initialized cleanly on silence).
   - Trigger a short **`14 ms` transient hold** (`holdLeft`) when:
     - `fullRms > 0.015f` (~−36 dBFS)
     - `fullRms > 3.2f * slowRms` (sharp onset > +10 dB above recent level!) **AND** (`hfRatio > 0.35f` OR `fullRms > 5.0f * slowRms`)
   - Once `holdLeft` counts down (`14 ms`), Cue B drops back to `0` automatically — so the pitched vowel/bass note body right behind the attack is **100 % pitched**!
   - Cooldown (`~40 ms` after hold expires before re-triggering) prevents rapid chatter on vibrato/tremolo.
4. **Output Crossfade in `pl_poly_engine.c`:**
   - Run `pl_transient_bypass_push()` ONCE per 128-sample hop (for PSOLA / WSOLA / PSYNC), producing `rawDelayed[0..127]` and smoothed `bypassEnv[0..127]` (`4 ms` attack / `8 ms` release, clamped `[0.0f, 1.0f]`).
   - Inside each active voice, AFTER the motor + LPC formant synthesis produces `eng->voiceFrame[0][0..127]`:
     - Only apply when `enabled` AND `fabsf(vo->factor - 1.0f) > 1e-3f` AND `anyBypass > 0`:
       ```c
       eng->voiceFrame[0][j] = (1.0f - b) * eng->voiceFrame[0][j] + b * rawDelayed[j];
       ```
     - **CRITICAL CHECK:** Because this happens AFTER `pl_lpc_synthesize`, it rescues consonants BOTH from time-domain grain smearing AND from LPC formant-filter dips (`−22 dB` on `Nicolas Vocal Riff.wav`) AND prevents slap-transient clipping!
     - **CRITICAL CHECK ON `pl_lpc.c`:** During `bypass > 0.5`, `pl_lpc` still runs continuously in the background (with smooth delay-aligned gain from Package C), so when `bypass` crossfades back to `0.0` at the vowel start, `pl_lpc` is already warm and aligned!

---

## Step 4 — Automated Unit & Integration Tests (`tests/wsola_test.c`, `tests/package_d_test.c`, `tests/CMakeLists.txt`)

Register BOTH new executables in `tests/CMakeLists.txt` with `LABELS "core"` and `pl_add_rt_guard(...)`:

1. **`tests/wsola_test.c` (`wsola` — standalone unit test for `pl_wsola`):**
   - `W1` — Factor `1.0` transparency (`diff RMS < −50 dB` vs delayed input) & exact nominal latency (`impulse peak == pl_wsola_nominal_latency(sr) ± 1` sample at 44.1, 48, and 96 kHz).
   - `W2` — Pitch accuracy across `0.5×` (`-12 st`), `1.5×` (`+7 st`), `2.0×` (`+12 st`), `4.0×` (`+24 st`), and `16.0×` (`+48 st`) on synthetic `150 Hz` vowel and `30.9 Hz` (`B0`) harmonic bass (`error <= 1.5 %`).
   - `W3` — Inter-harmonic noise floor on `+12 st` vocal (`150 Hz → 300 Hz`): verify clean harmonic structure (significantly lower inter-harmonic floor than unaligned grains, `<= −35 dB` relative to fundamental/harmonics) and finite output.
   - `W4` — Polyphonic chord (`A2 + C#3 + E3` triad, `+7 st`): verify all 3 shifted target frequencies are present with clean harmonic peaks (no pitch-detector dependency!).
   - `W5` — Anti-aliasing stopband rejection at `factor = 4.0`: 10 kHz tone attenuated by `>= 25 dB` relative to 1 kHz passband tone.
   - `W6` — `glideMs`, `reset_factor` (snap), and `pl_rt_guard` = `0` violations.

2. **`tests/package_d_test.c` (`package_d` — end-to-end integration test for WSOLA + Transient-Bypass):**
   - `D1` — `PL_Instance` motor switching (`0 Vocoder -> 1 PSOLA -> 2 PSYNC -> 3 WSOLA -> 0 Vocoder`) via `PL_PARAM_ENGINE_MOTOR`: verify `pl_instance_get_motor() == 3`, `pl_instance_latency() == 128 + pl_wsola_nominal_latency(sr)`, 0-sample (`<= 1`) Dry/Wet impulse alignment, click-free swap, `0` RT-Guard violations.
   - `D2` — WSOLA + Formant Preservation (`IGNORE`, `PRESERVE`, and `PRESERVE_NN` under `#if PL_ENABLE_FORMANT_NN`): verify preserved formant band energy (`> +3 dB` vs shifted band), finite output, zero limiter clipping on bursty signal.
   - `D3` — WSOLA `+4 octaves` (`B0 30.9 Hz → MIDI 71 493.9 Hz` in `MIDI_POLY`) & MIDI Note-On clean re-triggering (`muted-retrig` leakage `< 1e-4`).
   - `D4` — **Unvoiced-/Transient-Bypass (`pl_transient_bypass` + `PL_PolyEngine`):**
     - On synthetic **30 ms `"s/t"` fricative consonant + 220 ms 160 Hz vowel** at `+7 st` across **PSOLA**, **WSOLA**, and **PSYNC** (`IGNORE` and `PRESERVE`):
       - Compare Bypass ON vs Bypass OFF: verify Bypass ON preserves consonant level within `±4 dB` of input (improving clearly over Bypass OFF in `PRESERVE`!), AND verify steady vowel body remains 100 % pitched to `160 * 2^(7/12) = 239.7 Hz` (`bypass == 0.0` during steady vowel!).
     - On steady harmonic tone & steady triad chord (with `detVoiced == 0`): verify `bypass` does **NOT** false-trigger (`bypass == 0.0`, pitch stays shifted!).
   - `D5` — **Real-time CPU check & RT-Guard:** Run 4 voices of WSOLA (`IGNORE` and `PRESERVE`) with `pl_rt_guard` active → `0` violations, and print `µs/block` (`%` of 2.67 ms budget) for 1 and 4 voices.

---

## Step 5 — Post-Change Benchmark on Real `./datasets/`, Full QA, Documentation & Commits

1. **Re-run `tmp/pkg_d_bench.c` (same exact benchmark from Step 0 + WSOLA + Bypass ON vs OFF)** on real `./datasets/` WAVs (`Bass B0`, `Bass A1`, `Bass Deep Slap`, `Basse Fast Riff`, `Bass Chords`, `Nicolas Chest Voice`, `Nicolas Vocal Riff`) and synthetic probes; record complete **Before vs. After** tables!
   - Specifically verify:
     - WSOLA vs PSOLA inter-harmonic noise floor on `+12 st` vocals & bass, and polyphonic `Bass Chords.wav` quality.
     - `Nicolas Vocal Riff.wav` `worst30msDip` at `5030–5090 ms` with Transient-Bypass ON vs OFF (`−22 dB` → dramatically improved!).
     - `Bass Deep Slap.wav` & `Basse Fast Riff.wav` limiter clips & crisp attack with WSOLA and Transient-Bypass.
     - 1-voice & 4-voice WSOLA CPU time (`µs/block`, `% of 2.67 ms` 128-sample budget @ 48 kHz).
2. **Run full verification suite:**
   - `make test` (`PL_ENABLE_FORMANT_NN=OFF`) — verify `params`, `wsola`, `package_d`, `package_c`, `psola_motor`, `poly`, `ab_null`, `offline_render`, `instance_render` all **PASS**!
   - `make testnn` (`PL_ENABLE_FORMANT_NN=ON`) — verify `package_d` D2 NN + `formant_nn` + `package_c` all **PASS**!
   - Core-only build (`-DPL_WITH_JUCE=OFF`): configure + build + `ctest -L core`.
   - Full plugin builds: `make` (`NN=0`) AND `make buildnn` (`NN=1`) — verify VST3, LV2, Standalone build cleanly!
   - Sanitizers:
     - **ASan + UBSan** on `wsola`, `package_d`, `package_c`, `params`, `psola_motor`, `poly`, `poly_attack`, `instance`.
     - **TSan** on `wsola`, `package_d`, `poly`, `instance`.
3. **Update documentation:**
   - `docs/STATUS.md`: Package D summary with real `./datasets/` & synthetic Before/After tables, WSOLA latency (`1400` samples = `29.2 ms` @ 48 kHz), CPU measurements, and full test/sanitizer summary.
   - `docs/DSP_AUDIT_2026-11-26.md`: mark **Paket D** as `✅ umgesetzt auf feat/package-d-wsola-transient-bypass`.
   - `docs/PARAMETERS.md`: update `engineMotor` Choices (`0..3`: Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA).
   - `docs/SIGNAL_PATHS.md`: add WSOLA & Unvoiced-/Transient-Bypass to the engine routing diagram.
4. **Clean local commits on `feat/package-d-wsola-transient-bypass` (NO `git push`!):**
   - Logical commits (e.g., `dsp(wsola): add WSOLA time-domain pitch-shift engine + unit tests`, `dsp,core,gui: integrate WSOLA as 4th engine motor (choice 3)`, `dsp(poly): add delay-aligned unvoiced/transient bypass for PSOLA/WSOLA/PSYNC`, `tests,docs: add Package D integration suite and update docs`).
   - Verify `git status` is clean (`datasets/` untouched, `tmp/` and `build*/` ignored).

---

## Success Criteria Checklist

- [ ] Step 0 baseline measured on real `./datasets/` audio & synthetic probes BEFORE any `src/` edit.
- [ ] `pl_wsola` compiles as pure C11 with `0` RT-Guard violations, exact nominal latency (`±1` sample), transparent `factor = 1.0`, anti-aliased resampling up to `factor = 16.0`, and clean polyphonic chord shifting.
- [ ] WSOLA selectable as Choice `3` (`"WSOLA"`) in `engineMotor` (existing `0/1/2` unchanged), with full LPC + NN formant preservation, `glideMs`, snap, and 0-sample Dry/Wet alignment.
- [ ] Unvoiced-/Transient-Bypass rescues fricatives/consonants (`s, t, k, p`) and sharp attacks on PSOLA, WSOLA, and Pitch-Sync FFT without false-triggering on steady vowels, bass notes, or chords.
- [ ] 4 voices of WSOLA fit comfortably inside the 128-sample (`2.67 ms`) real-time budget at 48 kHz.
- [ ] `ab_null`, `offline_render`, `instance_render` remain 100 % bit-identical (no audio golden regenerated); `params_golden.txt` single-line `engineMotor` update explicitly reported.
- [ ] `make test`, `make testnn`, Core-only build, `make`, `make buildnn`, ASan/UBSan, and TSan all clean; `datasets/` untouched; nothing pushed.
