# Plan WP-108: Fix Formant Attack Sweep & Glottal-Pulse Transient-Bypass Click

**Branch:** `feat/package-wp108-formant-attack-sweep` (branch off `main`)
**Dependencies:** `main` (post-`WP-107`), `src/dsp/pl_lpc.c`, `src/dsp/pl_transient_bypass.c`
**Host Parameters:** **0 new parameters** (`82` unchanged; `src/core/pl_params.c`, `docs/PARAMETERS.md`, and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Extra CPU:** **~0 %** (pure control/window logic in existing loops, zero new allocations or FFTs).
**Audio Baselines:** `ab_null`, `offline_render.txt`, `instance_render.txt`, `latency_matrix.txt`, and `params_golden.txt` MUST remain **100 % bit-identical** (`git diff -- tests/baseline/` MUST be empty).
**Strict Rules:**
- **ZERO existing test thresholds may be relaxed.**
- **Do NOT touch** `datasets/`, `third_party/`, `tests/baseline/*`, `src/core/pl_params.c`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (coordination docs are updated on review/merge).
- Only modify: `src/dsp/pl_lpc.c`, `src/dsp/pl_transient_bypass.c`, `tests/CMakeLists.txt`, and add `tests/lpc_attack_sweep_test.c`.

---

## 0. Root-Cause Analysis & Phase-0 Empirical Evidence (`tmp/wp108_phase0/`)

Auditioning and measuring real vocal recordings (`datasets/Nicolas Vocal A2 hard attack.wav` — syllables *"Dah, Dah, Ah, Ah, Bah, Dah, Taa, Saa"* — plus *German Vocal Line 1*, *Bah Staccato*, and *Vocal Fry on attacks*) on time-domain engines (**WSOLA**, **PSOLA**, **Pitch-Sync FFT**) with `Formant = Preserve` (`+12 st` / `+19 st`, both `Classic LPC` and `Cepstrum LPC`) identified **four coupled root causes**:

### A. Formant Attack Sweep (`src/dsp/pl_lpc.c`)
1. **Pause microphone noise continuously flattens `kCur`:**
   - In real recordings, room/mic pause noise sits at `-67..-52 dBFS` (`rms ~ 0.00045..0.0026`).
   - `lpc_autocorrelation()` / `lpc_shared_autocorrelation()` only gates on `energy > 1.0e-9` (`~ -119 dBFS`), so pause noise continuously overwrites `kCur` toward a flat/bright filter before every vocal attack.
2. **Dead `snapNextEst` + slow onset smoothing + low-F0 glottal false-trigger:**
   - `lpc_onset_track_block()` sets `*snapNextEst = 1` after silence, but `lpc_smooth_reflection()` unconditionally resets `*snapNextEst = 0` on line 639 without ever using it.
   - Worse, Phase-0 ablation proved that **naive immediate snapping on the 1st 128-sample update after onset makes it worse (`+7.5 -> +8.0 dB`)**, because 94 % of the 2048-sample window is still pause noise! Waiting **`512` samples (`10.7 ms @ 48 kHz`)** until genuine attack energy enters the window before executing the snap eliminates the sweep cleanly.
   - `lpc_onset_track_block()` also compared single-block `blockRms > 3.5 * (*rmsPrevBlock)`. On steady low-F0 voices (`70..130 Hz`), a 2.67 ms glottal pulse legitimately exceeds the preceding trough block by `> 3.5x`, causing false onset triggers every period — which broke `lpc_jitter` (`J1/J2`) and `psync_mod` (`subharm`) whenever `PL_LPC_KSMOOTH_ONSET_MS` was lowered below `36 ms`. Comparing against the 20 ms smoothed envelope `rmsIn` instead eliminates false triggers on steady low-F0 vowels while reliably firing on true attacks.
   - Lowering `PL_LPC_KSMOOTH_ONSET_MS` from `36.0` to **`14.0 ms`** over **`80 ms`** (`PL_LPC_ONSET_BOOST_SEC = 0.080`) closes the filter swiftly while keeping `staccato_dynamics` (`S3a +1.03 dB <= 1.5 dB`, `S6 pk 0.900 < 0.92`) cleanly green.
3. **Symmetric Hamming window lag (`21.3 ms`):**
   - The `2048`-sample (`42.7 ms`) symmetric Hamming window puts its center of gravity `1024` samples (`21.3 ms`) in the past.
   - **Rejected approach (`C1`: synthesis-side history lookahead):** Reading `1/A(t + delta)` ahead of `A(t)` breaks exact whitening/synthesis pairing (`lpc_inverse` / transitions), causing `+4.62 dB` resonant attack overshoots on `"H" -> "i"` (`S5-Pres-Att` FAIL) and `+3.49 dB` on `"S" -> "Bah"` (`S3a` FAIL).
   - **Verified winning approach (`B`: right-weighted 75 %-peak asymmetric 2048 window):** Keeps `PL_LPC_WIN_SAMPLES = 2048` (full low-bass resolution) and keeps `analyze` & `synthesize` **100 % paired** (`lpc_inverse -90 dB`), shifts the window center of gravity from `21.3 ms` to `~12.8 ms` with `0 ms` extra latency and `0 %` extra CPU.

### B. Audible Hard Click on Deep Vocal Attacks (`src/dsp/pl_transient_bypass.c`)
4. **Unvoiced Cue-B false trigger on deep glottal pulses (`Ah1` at `+50.7 ms`):**
   - `pl_transient_bypass` runs continuously on WSOLA/PSOLA/PSYNC even when `Beatbox Bypass = Off`.
   - In Free mode (no pitch detector) or during the first ~50 ms of a hard/creaky deep vocal attack before pitch lock (`detVoiced == 0`), Cue B previously fired at `hfRatio > 0.38f`.
   - On `Ah1` (`+50.7 ms`), the first forceful A2 glottal pulse reaches `hfRatio = 0.41` (`zcr = 0.07`, pure low-frequency vowel), causing Cue B to inject **14 ms of raw un-pitched 1-octave-lower original audio (`0.596` vs pitched `0.22`, `+8.5 dB` double-spike click)** — verified bit-identical to the raw input (`|out - orig| == 0.0000`)!
   - Raising the Cue-B floor from `0.38f` to **`0.45f`** (keeping `(!detVoiced || hfRatio > 0.55f)`) eliminates the `Ah1` click completely (`peak 0.596 -> 0.458`, `max4ms 6.24 -> 1.88 dB` on Cepstrum / `8.05 -> 1.51 dB` on Classic), keeps real consonants intact (`Taa 0.63`, `Dah1 0.71`, `Saa 0.78..0.96`, *German Vocal Line 1*), and keeps both `staccato_dynamics` (`S5-Pres-Att`, `S2a`, `S3a`, `S3b`) and `package_d` (`D4a`, `D4b`) **100 % PASS**. *(Note: `0.50f`/`0.55f` pushed `S5-Pres-Att` to `pk = 0.966` -> FAIL; `0.45f` is the verified sweet spot.)*

### Phase-0 Summary Table (`Nicolas Vocal A2 hard attack.wav`, +12 st, 100 % Wet)

| Metric | Baseline (`main`) | WP-108 Spec | Phase Vocoder Ref |
|---|---:|---:|---:|
| **WSOLA Classic +12 st** `ex0-30 / ex30-120 / sweepPk` | `+7.55 / +9.36 / +12.40 dB` | **`+0.24 / +1.01 / +4.09 dB`** | `-0.45 / +0.86 / +3.19 dB` |
| **WSOLA Cepstrum +12 st** `ex0-30 / ex30-120 / sweepPk` | `+4.85 / +4.31 / +7.91 dB` | **`+0.08 / +0.57 / +4.93 dB`** | — |
| **PSOLA / PSYNC +12 st** `ex30-120` | `+9.35 / +9.70 dB` | **`+1.38 / +1.25 dB`** | — |
| **Synthetic `-58 dBFS` Noise → A2 "Ah"** `ex30-120 / settle` | `+6.58 dB / 120 ms` | **`+0.09 dB / 0 ms`** | — |
| **`Ah1` click peak / `max4ms`** (Classic / Cepstrum) | `0.596 (8.05 / 6.24 dB)` | **`0.462 / 0.458 (1.51 / 1.88 dB)`** | `0.242 (1.78 dB)` |
| **Consonants `Taa` / `Saa` 3–10 kHz** | `31.1 / 20.0 dB` | **`31.1 / 20.0 dB` (`0.0 dB` loss)** | — |
| **German Vocal Line 1** sibilants / peak | `15.8 dB / 0.81` | **`15.9 dB / 0.76`** | — |
| **All 14 existing LPC/Formant Core tests** | `14/14 PASS` | **`14/14 PASS` (0 threshold edits)** | — |

---

## 1. Exact Implementation Specification

### 1.1 `src/dsp/pl_lpc.c`

1. **Constants (lines ~112–141 and update top-of-file DSP constants overview comment §3):**
   ```c
   #define PL_LPC_KSMOOTH_MS        ( 50.0 )
   /* WP-108: Fast attack smoothing (14 ms over 80 ms) + qualified onset snap
    * after 10.7 ms (512 samples @ 48 kHz) once real attack energy enters the
    * analysis window, plus -46 dBFS pause-freeze against room-noise drift. */
   #define PL_LPC_KSMOOTH_ONSET_MS  ( 14.0 )
   #define PL_LPC_ONSET_BOOST_SEC   ( 0.080 )
   #define PL_LPC_PAUSE_FREEZE_RMS  ( 0.005 )
   #define PL_LPC_SNAP_DELAY_SEC    ( 512.0 / 48000.0 )
   ```

2. **Struct fields & resets:**
   - In `struct PL_Lpc` (next to `snapNextEst`): add:
     ```c
     double blockRmsCur;
     int    onsetAge;
     ```
     *(Note: `PL_Lpc` already has `double rmsInPeak;`.)*
   - In `struct PL_LpcShared` (next to `snapNextEst` and `rmsInBurst`): add:
     ```c
     double blockRmsCur;
     int    onsetAge;
     ```
     and next to `rmsInBurst`:
     ```c
     double rmsInPeak;
     ```
   - In `pl_lpc_shared_reset()`: initialize `s->rmsInPeak = 0.0;`, `s->blockRmsCur = 0.0;`, `s->onsetAge = -1;`.
   - In `pl_lpc_reset()`: initialize `l->blockRmsCur = 0.0;`, `l->onsetAge = -1;` (`l->rmsInPeak = 0.0;` is already there).

3. **Pause-Freeze helper (`lpc_is_paused`, placed near `lpc_onset_track_block`):**
   ```c
   /* WP-108: Freeze LPC reflection updates during silence/room-noise pauses so
    * microphone noise (-67..-52 dBFS) does not flatten kCur before the next
    * vocal onset. Never blocks the initial cold-start estimate (!kValid) and
    * preserves a -66 dBFS floor for quiet synthetic signals (rmsInPeak < 0.006). */
   static int lpc_is_paused(double blockRms, double rmsIn,
                            double rmsInPeak, int kValid)
   {
       const double gate = (rmsInPeak < 0.006) ? 0.0005 : PL_LPC_PAUSE_FREEZE_RMS;
       const double lvl  = (blockRms > rmsIn) ? blockRms : rmsIn;
       if (!kValid)
           return 0;
       return (lvl < gate) ? 1 : 0;
   }
   ```

4. **Updated onset detector (`lpc_onset_track_block`):**
   - Signature:
     ```c
     static void lpc_onset_track_block(double blockRms, double rmsIn,
                                       int nSamples, double sampleRate,
                                       int* kOnsetBoostLeft,
                                       double* rmsPrevBlock,
                                       int* wasQuiet, int* wasDeepSilence,
                                       int* snapNextEst, int* onsetAge)
     ```
   - Implementation:
     ```c
     {
         const int boostSamples = (int)(PL_LPC_ONSET_BOOST_SEC * sampleRate);

         if (blockRms < 0.0018) /* < -55 dBFS: deep silence */
             *wasDeepSilence = 1;
         if (rmsIn < PL_LPC_GAIN_ACTIVE_RMS) /* < -50 dBFS (20 ms EMA) */
             *wasQuiet = 1;

         if (blockRms >= 0.004) {
             if (*wasQuiet) {
                 if (*kOnsetBoostLeft < boostSamples)
                     *kOnsetBoostLeft = boostSamples;
                 *snapNextEst = 1;
                 *wasDeepSilence = 0;
                 *wasQuiet = 0;
                 *onsetAge = 0;
             } else if (rmsIn > 0.0 && blockRms > 3.5 * rmsIn) {
                 /* Compare against 20 ms EMA rmsIn (not single-block rmsPrevBlock)
                  * so steady 70..130 Hz glottal pulses do not re-trigger every period. */
                 if (*kOnsetBoostLeft < boostSamples)
                     *kOnsetBoostLeft = boostSamples;
                 *onsetAge = 0;
             } else if (*onsetAge >= 0 && *onsetAge < PL_LPC_WIN_SAMPLES * 2) {
                 *onsetAge += (nSamples > 0) ? nSamples : PL_LPC_UPDATE_SAMPLES;
             }
         } else {
             *onsetAge = -1;
         }
         *rmsPrevBlock = blockRms;
     }
     ```

5. **Qualified onset snap in `lpc_smooth_reflection()`:**
   - Signature: add `int onsetAge` parameter at the end.
   - Implementation:
     ```c
     static void lpc_smooth_reflection(double* kCur, int* kValid,
                                       const double* kNew, int order,
                                       double sampleRate,
                                       int* kOnsetBoostLeft, int* snapNextEst,
                                       int onsetAge)
     {
         double smoothMs = PL_LPC_KSMOOTH_MS;
         double c;
         int k2;

         if (!(*kValid)) {
             for (k2 = 0; k2 <= order; ++k2)
                 kCur[k2] = kNew[k2];
             *kValid = 1;
             *snapNextEst = 0;
             return;
         }

         if (*snapNextEst) {
             const int snapDelay = (int)(PL_LPC_SNAP_DELAY_SEC * sampleRate + 0.5);
             if (onsetAge >= snapDelay) {
                 for (k2 = 1; k2 <= order; ++k2)
                     kCur[k2] = kNew[k2];
                 *snapNextEst = 0;
                 return;
             }
             /* Keep snapNextEst armed until real attack energy fills the window;
              * fall through to fast onset smoothing in the meantime. */
         }

         if (*kOnsetBoostLeft > 0)
             smoothMs = PL_LPC_KSMOOTH_ONSET_MS;

         c = 1.0 - exp(-(double)PL_LPC_UPDATE_SAMPLES / (smoothMs * 0.001 * sampleRate));
         for (k2 = 1; k2 <= order; ++k2)
             kCur[k2] += (kNew[k2] - kCur[k2]) * c;
     }
     ```

6. **Right-weighted 75 %-peak asymmetric analysis window (`lpc_fill_hamming`):**
   - Replace the loop body in `lpc_fill_hamming(double* dst, int n)`:
     ```c
     /* WP-108: Right-weighted 75 %-peak raised-cosine window (Hamming 0.08
      * pedestal). Keeps full 2048-sample bass resolution and exact analyze/
      * synthesize pairing while shifting window center of gravity from ~21.3 ms
      * to ~12.8 ms behind the write head (0 ms extra latency, 0 % extra CPU). */
     static void lpc_fill_hamming(double* dst, int n)
     {
         const int peak = (n * 3) / 4;
         int i;
         for (i = 0; i < n; ++i) {
             double t;
             if (i <= peak)
                 t = (peak > 0) ? ((double)i / (double)peak) : 1.0;
             else
                 t = (n - 1 > peak) ? ((double)(n - 1 - i) / (double)(n - 1 - peak)) : 0.0;
             dst[i] = 0.08 + 0.92 * 0.5 * (1.0 - cos(PL_LPC_PI * t));
         }
     }
     ```

7. **Wire Pause-Freeze & updated calls in BOTH `pl_lpc_shared_process()` AND `pl_lpc_analyze()` (unshared branch):**
   - Immediately after updating `rmsInBurst`:
     - Update `rmsInPeak`: `if (blockRms > s->rmsInPeak) s->rmsInPeak = blockRms;` (and in unshared `pl_lpc_analyze`: `if (blockRms > l->rmsInPeak) l->rmsInPeak = blockRms;`).
     - Store `s->blockRmsCur = blockRms;` (or `l->blockRmsCur = blockRms;`).
     - Pass `s->rmsIn, nSamples` and `&s->onsetAge` (or `l->rmsIn, nSamples` and `&l->onsetAge`) to `lpc_onset_track_block(...)`.
   - Inside `if (updLeft <= 0)`:
     - Check `const int paused = lpc_is_paused(blockRmsCur, rmsIn, rmsInPeak, kValid);`.
     - If `!paused`, run the existing autocorrelation -> Levinson -> `lpc_smooth_reflection(..., onsetAge)` -> `lpc_from_reflection` loop as before.
     - Else (`paused != 0`), preserve `kCur` and `aCur` untouched and set `active = lastActive;`.
     - **Important:** Always run the tail of `if (updLeft <= 0)` unconditionally (decrement `kOnsetBoostLeft`, set `lastActive = active`, reset `updLeft = PL_LPC_UPDATE_SAMPLES`, and call `lpc_shared_store()` / `lpc_store_coefs()` so the timestamp ring stays continuous).

---

### 1.2 `src/dsp/pl_transient_bypass.c` (1-line surgical fix)

In `pl_transient_bypass_push()` (lines ~223–229), raise the unvoiced Cue-B high-frequency ratio floor from `0.38f` to **`0.45f`**:
```c
        /* Paket S.2 + WP-108: echte HF-Energie verlangen (> 0.45 statt 0.38),
         * damit tiefe Glottis-Attacks vor dem Pitch-Lock (z. B. A2 "Ah" mit
         * hfRatio ~ 0.41) keinen 14-ms-Rohsignal-Knacks ausloesen, waehrend
         * echte Plosive ("T"/"D", hfRatio >= 0.60) und S5 ("Hi") erhalten bleiben. */
        if (fullRms > 0.015f
            && fullRms > 3.2f * refSlow
            && hfRatio > 0.45f
            && (!detVoiced || hfRatio > 0.55f)) {
            tb->holdLeft     = tb->holdSamples;
            tb->cooldownLeft = tb->holdSamples + tb->cooldownSamples;
        }
```

---

### 1.3 New Regression Test: `tests/lpc_attack_sweep_test.c` & `tests/CMakeLists.txt`

Create `tests/lpc_attack_sweep_test.c` (100 % synthetic, deterministic, headless C11, RT-Guard verified, zero `datasets/` dependency) and register it in `tests/CMakeLists.txt` as `pl_lpc_attack_sweep_test` / `ctest` name `lpc_attack_sweep` (automatically gets `LABELS "core"` via the bottom loop in `tests/CMakeLists.txt`), linking `pl_instance`, `pl_dsp`, `pl_fft`, `m`, and `pl_add_rt_guard(pl_lpc_attack_sweep_test)`.

Required test cases (`AS1..AS5`):
- **`AS1` (WSOLA Classic & Cepstrum LPC `+12 st`, `-58 dBFS` noise pause → hard `110 Hz` "Ah" attack):**
  - Preceded by `500 ms` of `-58 dBFS` pink-ish noise, followed by a `600 ms` rich `110 Hz` "Ah" vowel (`F1=700, F2=1150, F3=2600 Hz`, 3 ms hard attack).
  - Measure latency-aligned HF/LF ratio (`2..10 kHz` vs `120..1200 Hz`) in 10 ms slices relative to steady-state `[250..500 ms]`.
  - Pass criteria (both Classic LPC and Cepstrum LPC): `ex30_120 <= +2.5 dB` and `sweepPk <= +4.0 dB` (old baseline failed dramatically at `+6.58 / +9.99 dB`), all samples finite, no clipping (`peak < 0.90`).
- **`AS2` (Multi-Motor Parity — PSOLA & Pitch-Sync FFT Classic LPC `+12 st`):**
  - Same synthetic A2 attack through PSOLA (`motor = 1`) and PSYNC (`motor = 2`): `ex30_120 <= +3.0 dB`, all finite.
- **`AS3` (No Cue-B Click on Deep Glottal Swell with `detVoiced = 0`):**
  - Feed `pl_transient_bypass_push()` with a synthetic `110 Hz` deep vocal attack that ramps from `-28 dBFS` to `-12 dBFS` with `hfRatio ~ 0.40..0.42` (`detVoiced = 0`): assert `activeBlocks == 0` and `maxEnv == 0.0f`.
- **`AS4` (Consonant Preservation — "T" plosive burst & "S" sibilant):**
  - Feed a high-frequency plosive burst (`hfRatio > 0.65`) and a 4–9 kHz `"S"` sibilant (`hfRatio > 0.85`): assert `pl_transient_bypass` triggers cleanly (`maxEnv > 0.9f`) and WSOLA Classic LPC `+12 st` preserves `"S"` 3–10 kHz energy within `±2.0 dB` of input.
- **`AS5` (Quiet-Signal Compatibility & RT-Guard):**
  - Feed a `-53 dBFS` (`rms ~ 0.0022`, `rmsInPeak < 0.006`) synthetic vowel into `PL_Lpc` under `pl_rt_guard_enter()` / `pl_rt_guard_exit()`: assert `pl_lpc_last_active() == 1` (not frozen by the `-46 dBFS` pause gate), finite non-zero output, and `0` RT-Guard violations.

---

## 2. Verification Gate (Definition of Done)

1. **Zero compiler warnings** on Release Core & DPF builds (`-Wall -Wextra`).
2. **100 % Core Test Suite PASS (`make test`):** `ctest --test-dir build-core -L core --output-on-failure` -> **108/108 PASS** (`0` failures; specifically including `lpc_attack_sweep`, `lpc_inverse`, `lpc_jitter`, `lpc_env`, `lpc_cepstrum`, `staccato_dynamics`, `psync_mod`, `package_d`, `psola_formant`, `psola_formant_switch`, `psola_mix`, `psola_shift`, `formant_humanize`, `formant_depth_shift`, `formant_nn`, `ab_null`, `latency_matrix`, `offline_render`, `instance_render`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `core_include_hygiene`).
3. **DPF Release Build & DPF Tests (`make` + `make test-dpf`):** all 4 artifacts (`CLAP`, `LV2`, `VST3`, `Standalone`) build cleanly, `dpf_adapter`, `dpf_presets`, `dpf_viz` **3/3 PASS** under ASan/UBSan.
4. **ASan/UBSan on modified paths:** run `lpc_attack_sweep`, `lpc_inverse`, `lpc_jitter`, `lpc_env`, `lpc_cepstrum`, `staccato_dynamics`, `psync_mod`, `package_d`, `psola_formant`, `formant_humanize`, `formant_nn` under `-fsanitize=address,undefined` -> **0 errors / 0 leaks**.
5. **TSan check:** `PL_RACE_STRESS=1` on `param_race` (or TSan build on `lpc_attack_sweep` / `staccato_dynamics`) -> **0 new data races**.
6. **Zero unintended diffs:**
   - `git diff -- tests/baseline/` MUST be empty.
   - `git diff -- src/core/pl_params.c docs/PARAMETERS.md` MUST be empty.
   - `git diff --stat` MUST contain ONLY `src/dsp/pl_lpc.c`, `src/dsp/pl_transient_bypass.c`, `tests/lpc_attack_sweep_test.c`, and `tests/CMakeLists.txt`.
