# Implementation Plan — Package B: 5-String E-Bass Tracking, PSOLA Bass & Anti-Aliasing, and Unified Engine Parameters

- **Branch:** `feat/package-b-bass-tracking` (branched from `main` at `e47ad1a`, post-Package A)
- **Target Use Cases:**
  1. **5-string E-Bass** (B0 = 30.87 Hz, E1 = 41.20 Hz, A1 = 55.00 Hz, D2 = 73.42 Hz, G2 = 98.00 Hz) in `FREE` mode pitched up **+12 or +24 semitones** (clean tracking, no audible attack glide, band-limited up-pitch for downstream plugins such as distortion).
  2. Experimental **`MIDI_POLY`** (Snap to Note / Follow Input) with E-Bass without attack glide or octave-up errors.
  3. Experimental **`Input 2` (`REFERENCE` mode)**: voice on Input 1 following a 5-string E-Bass on Input 2.
  4. **Consistent shared parameters across all three engines:** `glideMs` and factor-snap must work consistently on Phase Vocoder, PSOLA, and Pitch-Sync FFT; `pitchMinHz` / `pitchMaxHz` must actively shape the pitch-detection analysis path (without touching the main audio path).
- **Reference Audit:** `docs/DSP_AUDIT_2026-11-26.md`
- **Mandatory Rules (`AGENTS.md`):**
  - **Measure first, then change:** Run Step 0 baseline benchmark BEFORE editing any DSP/analysis code.
  - **Scope is scope:** Implement ONLY Package B items listed below. Do NOT touch Package C items (NN formant wiring in `src/dsp/pl_lpc.c`, `PL_LPC_HISTORY`, LPC cold-start gain, 128-sample PDC latency offset for PSOLA/PSYNC, or pre-existing `psync_mod` / `psola_shift` / `psola_mix` failures).
  - **Do NOT add or modify parameters in `src/core/pl_params.c`:** No new UI slider, no range or default changes (`params_contract`, `ui_param_coverage`, `parameters_doc_up_to_date` must remain untouched and green).
  - **Analysis-only pre-filtering:** All pitch-detection filters (18 Hz HPF, `Pitch Max`-coupled LPF) operate exclusively inside `pl_pitch_detect.c` on the analysis copy — the main audio path MUST remain 100 % untouched.
  - **Realtime rules:** Zero allocations, zero locks, zero logs, zero file I/O in the audio thread.
  - **Layering rules:** `src/core`, `src/dsp`, `src/analysis`, `src/midi` must remain pure C11 without JUCE/C++ includes (`core_include_hygiene` must stay green).
  - **Compiler flags:** No `-march=native`, no `-ffast-math`.
  - **Test gates & golden baselines:** `ab_null`, `offline_render`, and `instance_render` MUST remain bit-identical. Never relax T2 (14–16 kHz, 1.2554 dB). If ANY golden/baseline file changes unexpectedly, STOP and report the exact file and delta to the user before updating or committing.
  - **No `git push`** without explicit user approval.

---

## Success Criteria

1. **5-String E-Bass Pitch Detection (`pl_pitch_detect`):**
   - Synthetic 5-string bass (B0 = 30.87 Hz, E1 = 41.20 Hz, A1 = 55.00 Hz, D2 = 73.42 Hz, G2 = 98.00 Hz) with weak fundamental, dominant 2nd/3rd harmonics during attack, pick/fret transient noise, and sub-20 Hz pickup thump: steady error ≤ ±10 cents, octave-up error rate < 2 %.
   - Legato bass transitions (`B0 → E1 → A1 → E1`, continuous voiced envelope with pluck attacks, no silence gap): convergence ≤ 120 ms per transition, no sustained octave-up lock, no multi-frame attack glide.
   - `Pitch Max` actively filters high-frequency fret/pick noise on the analysis path while leaving the main audio output bit-identical.
2. **PSOLA Bass Range & Up-Pitch Quality (`pl_psola`):**
   - `PL_PSOLA_MIN_HZ` lowered from `60.0` to `25.0` Hz while keeping `PL_PSOLA_REF_HZ = 130.0` (nominal latency remains unchanged at 738 samples = 15.4 ms @ 48 kHz so vocal latency and all latency tests stay identical).
   - B0 (30.87 Hz) and E1 (41.20 Hz) in `FREE` mode at +12 st and +24 st render at the correct target pitch (≤ ±15 cents) without 60-ms attack period glide.
   - Up-pitch anti-aliasing LPF (`factor > 1.02`) clearly attenuates folded aliasing at +12 st and +24 st on harmonic-rich bass while keeping `psola_alias` (3 kHz sine @ factor 2.0, SNR > 100 dB) and `psola_voice` S10 (unity-gain passthrough `< 1e-6`) fully green.
3. **Shared Engine Parameter Consistency (`glideMs` + Snap):**
   - `glideMs` works smoothly in the `log2` pitch domain on **all three engines** (Phase Vocoder, PSOLA, Pitch-Sync FFT), with `0 ms` producing immediate factor changes.
   - `pl_voice_pool_snap_voice_factor()`, `note_on`, `hold_note`, `takeover_note` (when `glideMs <= 0`), and `pl_voice_pool_get_smoothed_factor()` operate consistently across all three engines.
   - `REFERENCE` mode (Input 1 vocal following Input 2 E-Bass) and `MIDI_POLY` (Snap to Note) track bass cleanly without attack glide.
4. **No Regressions & Full QA:**
   - All previously passing `ctest` suites stay green, especially: `detection` (D1–D7), `deep_pitch` (V1/V2/V5), `attack` (A1–A5), `psola_voice`, `psola_motor`, `psola_vibrato` (V1–V4), `psola_alias` (A1–A3), `psola_formant`, `psola_formant_switch`, `psync` (P1–P14), `reference`, `reference_mode`, `reference_note`, `reference_poly`, `ab_null`, `offline_render`, `instance_render`, `core_include_hygiene`, `params_contract`, `ui_param_coverage`, `parameters_doc_up_to_date`.
   - New dedicated test target `tests/bass_tracking_test.c` registered in `tests/CMakeLists.txt` (Label `core`, RT-Guard = 0).
   - Package A realtime performance preserved (no regressions in `pl_pitch_detect` or PSOLA/PSYNC callback time).
   - ASan/UBSan and TSan (`PL_RACE_STRESS=1` on `param_race`) clean; `make` and `make buildnn` build cleanly.

---

## Step 0 — Baseline Measurement (BEFORE any code changes)

Create a disposable benchmark/diagnostic program in `tmp/bass_pkg_b_bench.c` (do NOT commit anything in `tmp/`; it is gitignored throwaway material per `AGENTS.md`).

Build and run it against a Release core-only build:

```sh
cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=OFF
cmake --build build-core --parallel
cc -O3 -std=c11 -Isrc/core -Isrc/dsp -Isrc/analysis -Isrc/midi \
  tmp/bass_pkg_b_bench.c \
  build-core/libpl_instance.a build-core/libpl_engine.a build-core/libpl_midi.a \
  build-core/libpl_analysis.a build-core/libpl_dsp.a build-core/libpl_fft.a \
  build-core/libpl_params.a -lm -o tmp/bass_pkg_b_bench
./tmp/bass_pkg_b_bench
```

*(Note the `build-core/libpl_fft.a` library introduced in Package A!)*

### Required Baseline Scenarios (`tmp/bass_pkg_b_bench.c`, 48 kHz, deterministic xorshift32 seed)

Use a deterministic electric-bass synthesizer helper `fill_ebass(...)` that models realistic 5-string bass physics:
- Weak fundamental + stronger 2nd & 3rd harmonics during the pluck attack (e.g., `a1 = 0.35`, `a2 = 0.85`, `a3 = 0.60`, plus harmonics `k = 4..12` decaying faster after the first 40 ms).
- Short 15-ms broadband pick/fret attack transient burst.
- Sub-20 Hz pickup thump (`12 Hz` damped impulse at pluck onset, decaying over ~60 ms).
- Pluck amplitude envelope: fast 3-ms rise to 1.0, exponential decay toward 0.25 over 0.5 s (so legato transitions have realistic pluck amplitude jumps without dropping to silence).

Measure and print exact BEFORE numbers for:

| Scenario | Description | Metrics to Record |
|---|---|---|
| **B1** | `pl_pitch_detect` on 5-string bass: B0 (30.87), E1 (41.20), A1 (55.00), D2 (73.42), G2 (98.00 Hz), 1.5 s each | Mean cents error (last 0.8 s), octave-error %, time to first correct lock ±25 ct (ms) |
| **B2** | `pl_pitch_detect` on legato sequence `B0 → E1 → A1 → E1` (0.6 s per note, no silence gap) | Convergence time per transition (ms), wrong-octave frames in first 100 ms after each pluck |
| **B3** | `Pitch Max` pre-filter test: 55 Hz bass + strong 2.5 kHz fret buzz, `pitchMaxHz = 1200` vs `500` | Voiced %, octave-error %, and `FREE` main audio `max|diff|` between `pitchMaxHz=1200` and `500` |
| **B4** | `PL_Instance` `FREE` mode, PSOLA motor on B0 (30.87 Hz) and E1 (41.20 Hz) at `+12 st` and `+24 st` | Steady output f0 error (cents), attack pitch overshoot in first 100 ms, and aliasing level (dB) on a 55 Hz harmonic-rich bass (harmonics up to 16 kHz) at `+12 st` and `+24 st` |
| **B5** | `MIDI_POLY` (Snap to Note, PSOLA, E1→A1 legato) and `REFERENCE` (Input 1 = 165 Hz vocal, Input 2 = 41.2 Hz E1 bass, PSOLA) | Output pitch error (cents) and attack convergence time (ms) |
| **B6** | `glideMs` consistency across Phase Vocoder, PSOLA, and Pitch-Sync FFT (`1.0 → 2.0` step at `glideMs = 0` and `glideMs = 150`) | `smoothed_factor` after 1 block (at `0 ms`) and after 50 ms / 150 ms (at `150 ms`) |
| **B7** | Timing guard (Release `-O3`, Block 128, 3 s): `pl_pitch_detect` on 55 Hz bass & PSOLA 8 voices @ `+24 st` | Mean µs, max µs, deadline misses (budget 2666.7 µs) |

Save the exact BEFORE numbers for direct table-for-table comparison in Step 5 (`docs/STATUS.md`).

---

## Step 1 — Pitch Detector E-Bass Hardening (`src/analysis/pl_pitch_detect.{h,c}`)

### Background & Pitfalls to Watch
Inspect `src/analysis/pl_pitch_detect.{h,c}` and the existing detection tests (`tests/detection_test.c` D1–D7, `tests/deep_pitch_test.c` V1/V2/V5) carefully before editing. Pay special attention to three subtle constraints:
1. **`detection` D7 (`Tracking`):** Feeds a **constant-amplitude** sine wave stepping `110 → 165 Hz` and asserts `slow (resp=4.0) > fast (resp=0.2) * 1.5`. Therefore, legato onset reset MUST NOT trigger on a constant-amplitude frequency step without an amplitude onset!
2. **`detection` D6 (`Suchbereich`):** Feeds a **30 Hz** sine with `pitchMinHz = 40` and asserts `voiced == 0`. Do NOT truncate `tauMaxLong` right at `fMinHz` in a way that tricks YIN into locking onto the 60 Hz 2nd harmonic of an out-of-range 30 Hz signal; keep the `[fMinHz, fMaxHz]` range check authoritative!
3. **`detection` D2 (0 % octave errors on pure sines & sawtooths 55..1100 Hz) & `deep_pitch` V5 (45 Hz + 25 Hz 60 % AM vocal fry):** On a pure periodic signal, `cmndf(T) ≈ cmndf(2*T) ≈ 0`. Never prefer `2*tau0` (or the long-path subharmonic) unless its valley is **strictly deeper / strictly higher confidence by a clear margin** — never on ties!

### Exact Changes

#### 1a. Analysis-Only 18 Hz Highpass Filter (DC & Pickup-Thump Blocker)
- In `struct PL_PitchDetector`: add 2nd-order Butterworth HPF coefficients and state in `double`:
  - `double hpfB0, hpfB1, hpfB2, hpfA1, hpfA2;`
  - `double hpfZ1, hpfZ2;` (Direct Form II Transposed — numerically rock-solid at `18 Hz / 12 kHz`).
- Design in `pl_pitch_detect_prepare()` at decimated rate `fsDec` (~12 kHz) with `fc = 18.0 Hz` (`Q = 1 / sqrt(2)`):
  - At 30.9 Hz (B0): attenuation is only ~0.46 dB; at 25 Hz: ~1.0 dB; at 10 Hz: ~10.6 dB; DC: −∞ dB.
- Zero `hpfZ1 = hpfZ2 = 0.0` in `pl_pitch_detect_reset()`.
- Apply inside `pl_pitch_detect_process()` to each decimated sample `y` (after `pl_fir_step` and decimation, before writing to `d->ring[]`).

#### 1b. Analysis-Only `Pitch Max`-Coupled Lowpass Filter
- In `struct PL_PitchDetector`: add 2nd-order Butterworth LPF coefficients and state in `double`:
  - `double lpfB0, lpfB1, lpfB2, lpfA1, lpfA2;`
  - `double lpfZ1, lpfZ2;`
  - `float  lpfLastMaxHz;`
- Helper `pl_update_analysis_lpf(PL_PitchDetector* d, float maxHz)`:
  - Cutoff: `double fc = 2.2 * (double)maxHz;` clamped to `[100.0, 0.42 * d->fsDec]`.
    - At `maxHz = 500 Hz` (slider minimum in `pl_params.c`): `fc = 1100 Hz` (removes pick click & fret buzz while preserving fundamentals + 2nd–5th+ harmonics of every bass note).
    - At default `maxHz = 1200 Hz`: `fc = 2640 Hz` (virtually flat across 55..1100 Hz for D1/D2: at 1100 Hz, attenuation is only −0.13 dB).
    - At `maxHz = 2000 Hz`: `fc = 4400 Hz`.
  - Pure scalar Butterworth biquad design (zero alloc, ~10 FLOPs). Store `d->lpfLastMaxHz = maxHz`.
- Call `pl_update_analysis_lpf(d, PL_ATOMIC_LOAD_RLX(&d->fMaxHz))` in `pl_pitch_detect_prepare()`.
- Zero `lpfZ1 = lpfZ2 = 0.0` in `pl_pitch_detect_reset()`.
- In `pl_pitch_detect_process()`: once per block (outside the per-sample loop!), check `float curMax = PL_ATOMIC_LOAD_RLX(&d->fMaxHz); if (fabsf(curMax - d->lpfLastMaxHz) > 0.5f) pl_update_analysis_lpf(d, curMax);`.
- Apply to each decimated sample `y` right after the 18 Hz HPF, before denormal flush and `d->ring[]` write.
- **Verify:** Main audio buffers in `pl_instance.c` never see these filters.

#### 1c. Active `Pitch Min` / `Pitch Max` Search Bounds
- Inside `pl_analyse_frame()`:
  - Read `const double lo = (double)PL_ATOMIC_LOAD_RLX(&d->fMinHz);` and `const double hi = (double)PL_ATOMIC_LOAD_RLX(&d->fMaxHz);`.
  - Compute active lower lag bound from `hi` (with a 15 % margin so boundary frequencies interpolate cleanly and still get checked against `[lo, hi]`):
    ```c
    int tauMinShortEff = d->tauMin;
    int tauMinLongEff  = d->tauMinLong;
    if (hi > 0.0 && hi < PL_F_MAX_HZ) {
        int tHi = (int)floor(d->fsDec / (hi * 1.15));
        if (tHi > tauMinShortEff && tHi < d->tauMax)
            tauMinShortEff = tHi;
        if (tHi > tauMinLongEff && tHi < d->tauMaxLong)
            tauMinLongEff = tHi;
    }
    ```
  - Pass `tauMinShortEff` to the short `pl_analyse_window` call and `tauMinLongEff` to the long call.
  - Keep `d->tauMaxLong` intact (down to 25 Hz) whenever the long path runs, so `detection` D6 (30 Hz input with `fMinHz = 40 Hz`) still detects 30 Hz and cleanly rejects it as unvoiced!
  - Long-path skip optimization: if `lo >= PL_LOW_SPLIT_HZ` (user explicitly set `Pitch Min >= 100 Hz`, e.g. soprano/lead vocal), skip the 85-ms long path whenever `shortOK` is true (and even if `!shortOK`, if `lo >= PL_LOW_SPLIT_HZ` the short path already covers down to 55 Hz, so skipping the long path saves CPU when `Pitch Min >= 100 Hz` — double-check against D6 where `minHz` is 20 and 40).

#### 1d. Subharmonic Verification Inside `pl_analyse_window` + Smart Short-vs-Long Bass Arbitration
1. **Inside `pl_analyse_window()` (after finding the first local minimum `tau0` below `threshold`):**
   - When the signal has a weak fundamental and strong 2nd (or 3rd) harmonic, `cmndf[tau0]` dips just below `0.15` (e.g., `0.08–0.14`) at `T/2`, while the true period `2 * tau0` dips much deeper (e.g., `0.01–0.04`).
   - Add a strictly guarded subharmonic check:
     - Only run when `tau <= tauMax` (a below-threshold candidate was found) **AND** `d->cmndf[tau0] > 0.025` (guards pure sines/sawtooths where `cmndf[tau0] < 0.01` — zero octave-down risk!).
     - Check harmonic multiples `m = 2` and `m = 3`:
       - Let `center = m * tau0`. If `center > tauMax`, stop.
       - Search `[loM .. hiM]` around `center` (±6 %, clamped to `[tauMin, tauMax]`) for the minimum `tauM` of `d->cmndf`.
       - Verify `tauM` is a true local minimum (or lowest in window), `d->cmndf[tauM] < thr`, **AND** `d->cmndf[tauM] < 0.70 * d->cmndf[tau0]` (strictly ≥ 30 % deeper valley!).
       - If both `m = 2` and `m = 3` qualify, pick the one with the lowest `d->cmndf` (preferring `m = 2` unless `m = 3` is even deeper by > 15 %). Update `tau0 = bestTau`.
2. **In `pl_analyse_frame()` (short-path vs. long-path arbitration for bass):**
   - Previously, `if (!(shortOK && f0S >= PL_LOW_SPLIT_HZ))` completely skipped the long path whenever the short path locked onto `>= 100 Hz` (such as the 110 Hz 2nd harmonic of A1 = 55 Hz or the 123.6 Hz 3rd harmonic of E1 = 41.2 Hz!).
   - Replace with:
     ```c
     const int mayBeBassHarmonic = (lo < PL_LOW_SPLIT_HZ)
                                && shortOK
                                && (f0S >= PL_LOW_SPLIT_HZ)
                                && (f0S <= 3.1 * PL_LOW_SPLIT_HZ)
                                && (cS < 0.975);
     if (!(shortOK && f0S >= PL_LOW_SPLIT_HZ) || mayBeBassHarmonic) {
         pl_analyse_window(d, d->work, d->winLong,
                           tauMinLongEff, d->tauMaxLong, &f0L, &cL, &rL);
         haveLong = 1;
     }
     ```
   - Arbitration when `shortOK && f0S >= PL_LOW_SPLIT_HZ`:
     - If `longOK && f0L < PL_LOW_SPLIT_HZ`:
       - Compute `double ratio = f0S / f0L;`.
       - Check if `f0L` is a true subharmonic of `f0S` (`fabs(ratio - 2.0) < 0.16 || fabs(ratio - 3.0) < 0.22`) **AND** `cL > cS + 0.035` (strictly higher confidence in the long window — never overrides a clean 110 Hz or 220 Hz vocal/sine tone!).
       - If so, choose the long-path fundamental (`cand = f0L; confidence = cL; rms = rL; voiced = 1;`).
     - Otherwise keep the existing short-path priority (`cand = f0S; ...`) so vocal latency and D1–D5 remain untouched!

#### 1e. Onset / Legato Attack Reset (`PL_PitchResult.onset`)
- In `src/analysis/pl_pitch_detect.h`: add `int onset;` at the end of `PL_PitchResult` (`1` = new voiced attack or pluck onset on this frame, `0` = steady/continuation).
  - Verify all places in `src/` and `tests/` that construct or compare `PL_PitchResult` (none rely on fixed struct size, and `memset(&d->last, 0, sizeof(d->last))` initializes it to 0).
- In `struct PL_PitchDetector`: add `double rmsSlow;` (slow RMS envelope follower, zeroed in `pl_pitch_detect_reset()`).
- Inside `pl_analyse_frame()`:
  - In the silence-skip branch: decay `d->rmsSlow` toward `rmsShort` (or `0.0`) and set `d->last.onset = 0`.
  - On non-silent frames, compute `pluckOnset` BEFORE updating `d->rmsSlow`:
    - `const int rising = !d->prevVoiced;`
    - `int pluckOnset = 0;`
    - When `voiced && !rising && d->stableValid && d->rmsSlow > 0.0`:
      - Compute `double rmsRatio = rmsShort / d->rmsSlow;`
      - Compute `double jumpSemis = fabs(12.0 * pl_log2(cand / d->stableF0));`
      - If `rmsRatio >= 1.85 && rmsShort >= 4.0 * (double)d->rmsGate && jumpSemis >= 0.8 && confidence >= 0.80`:
        `pluckOnset = 1;`
    - Update `d->rmsSlow`: use a ~60 ms 1-pole envelope (`alphaRms = 1.0 - exp(-dt / 0.060)`): if `d->rmsSlow <= 0.0` or `rising || pluckOnset`, snap `d->rmsSlow = rmsShort`, else `d->rmsSlow += alphaRms * (rmsShort - d->rmsSlow)`.
  - When `rising || pluckOnset`:
    - Reset `d->octPending = 0; d->medPos = 0; d->medCount = 0; d->stableValid = 0;` so `smLog`, `fastLog`, and `medHist` snap directly to `log2(cand)` on this frame!
    - Set `d->last.onset = 1;` (otherwise `0`).
  - When `!voiced`: set `d->last.onset = 0;` and decay `d->rmsSlow += alphaRms * (rmsShort - d->rmsSlow)`.

### Verification for Step 1
- Build and run `detection`, `deep_pitch`, `reference`, `reference_mode`, `reference_note`, `reference_poly`, `midi_out2`, `midi_in`, `attack`.
- Confirm **D1–D7** (especially D2 0 % octave errors, D5 ≤ 1 Note-On, D6 30 Hz range check, D7 `slow > fast * 1.5`) and **V1/V2/V5** all PASS!
- Re-run `tmp/bass_pkg_b_bench` scenarios B1–B3 to confirm immediate improvement on 5-string bass detection & legato transitions.

---

## Step 2 — PSOLA 5-String Bass Support (25 Hz Floor), Period Snap & Up-Pitch Anti-Aliasing (`src/dsp/pl_psola.{h,c}`)

### Exact Changes

#### 2a. Lower `PL_PSOLA_MIN_HZ` from `60.0` to `25.0`
- In `src/dsp/pl_psola.h`:
  - Change `#define PL_PSOLA_MIN_HZ ( 60.0 )` to `#define PL_PSOLA_MIN_HZ ( 25.0 )`.
  - **Keep `#define PL_PSOLA_REF_HZ ( 130.0 )` UNCHANGED!**
    - `pl_psola_nominal_latency(48000)` remains `738` samples (15.4 ms).
    - Deep notes (< 65 Hz) naturally use the existing phase-coherent whole-period lookback (`aPos += floor((maxA - aPos) / p) * p`) with zero clicks and zero latency increase for vocals!
- Verify buffer sizes in `psola_alloc()`:
  - `maxPeriod = (int)(sampleRate / 25.0 + 0.5)` → `1920` samples @ 48 kHz.
  - `maxGrain = 8 * maxPeriod + 8` → `15,368` samples (still preallocated in `create()`/`prepare()`, zero RT allocations; since Package A made voices mono, memory per voice is small).
  - Double-check `psola_ring_at()` and `psola_read_in()` bounds at 25 Hz (`p = 1920`) and `factor = 0.25..4.0`: `inRingLen = targetDelay + maxGrain + 2 * maxBlock + 8` ≥ 16,370 samples, easily covering multiple 1920-sample periods.

#### 2b. Period Snap API + Automatic Large-Jump Period Snap (Fixes `FREE`-Mode Attack Glide)
- In `src/dsp/pl_psola.h`: declare:
  ```c
  void pl_psola_voice_snap_period(PL_PsolaVoice* v, float periodSamples);
  ```
- In `src/dsp/pl_psola.c`:
  - Add `int periodJumpCount;` to `struct PL_PsolaVoice` (zeroed in `pl_psola_voice_reset()`).
  - Implement `pl_psola_voice_snap_period(PL_PsolaVoice* v, float periodSamples)`:
    - If `v == NULL || !isfinite((double)periodSamples) || periodSamples <= 0.0f`, return.
    - Clamp `p` to `[v->sampleRate / PL_PSOLA_MAX_HZ, (double)v->maxPeriod]`.
    - Set `v->periodTarget = p; v->periodCur = p; v->lastPeriod = p; v->perHist[0] = p; v->perPos = 1; v->perCount = 1; v->periodJumpCount = 0;`.
  - Inside `pl_psola_voice_process()` (Step 2, period smoothing):
    - Before the normal Median-5 + 60-ms 1-pole smoothing, check if `v->periodCur > 0.0`:
      - Compute `double octDiff = fabs(log2(v->periodTarget / v->periodCur));`
      - If `octDiff > 0.125` (> 1.5 semitones — far larger than natural vibrato which is ~±0.03 oct in `psola_vibrato` V1–V4!):
        - Increment `v->periodJumpCount`.
        - If `v->periodJumpCount >= 2` (2 consecutive 128-sample blocks = 5.3 ms confirms a real note change rather than a single detector glitch):
          - Snap `v->periodCur = v->periodTarget; v->lastPeriod = v->periodTarget; v->perHist[0] = v->periodTarget; v->perPos = 1; v->perCount = 1; v->periodJumpCount = 0;` and skip the slow 60-ms drag for this block!
      - Else: `v->periodJumpCount = 0;` and run the normal Median-5 + 60-ms 1-pole smoother unchanged.
  - **Check `psola_vibrato` V1–V4:** 150 Hz ±2 % vibrato has `max octDiff ≈ 0.029 << 0.125`, so vibrato smoothing is 100 % unaffected.

#### 2c. Up-Pitch Anti-Aliasing Lowpass Filter (`factorCur > 1.02`)
- **Goal:** When PSOLA resamples input grains at `factorCur > 1.0` (up to `4.0` = +24 st), any input frequency above `sampleRate / (2 * factorCur)` folds back as audible aliasing (especially harsh into downstream guitar/bass distortion).
- **Design (zero allocations in audio thread, zero impact on unity-gain or down-pitch):**
  - Add a parallel pre-filtered ring `float* aaRing[2]` of length `inRingLen` (allocated in `psola_alloc()`, freed in `pl_psola_voice_destroy()`, zeroed in `pl_psola_voice_reset()`).
  - Add a 4th-order Butterworth lowpass filter (2 cascaded `double`-precision Direct Form II Transposed biquads per channel) in `struct PL_PsolaVoice`:
    - Stage 1 `Q1 = 0.541196100146197` (`1 / (2 * cos(3*pi/8))`), Stage 2 `Q2 = 1.3065629648763766` (`1 / (2 * cos(pi/8))`).
    - Coefficients `aaB0[2], aaB1[2], aaB2[2], aaA1[2], aaA2[2]` and per-channel state `aaZ1[2][2], aaZ2[2][2]` (zeroed in `pl_psola_voice_reset()`).
    - Cached `double aaLastFactor;` (initialized to `0.0` in `reset()` so first block initializes cleanly).
  - Helper `psola_update_aa_filter(PL_PsolaVoice* v, double effFactor)`:
    - `if (effFactor < 1.0) effFactor = 1.0;`
    - `double fc = 0.42 * v->sampleRate / effFactor;`
    - Clamp `fc` to `[200.0, 0.45 * v->sampleRate]`.
    - Compute the two Butterworth biquads (standard bilinear transform, pure scalar ops, zero allocs). Store `v->aaLastFactor = effFactor`.
  - In `pl_psola_voice_process()`:
    - Move Step 2 (factor/period update) BEFORE writing `aaRing`, OR update `aaEffFactor` from `v->factorCur` (updating `v->factorCur` first ensures a fresh voice with `factorTarget = 4.0` immediately designs the filter for `4.0` on block 0!).
      - Wait: check if moving Step 2 before Step 1 changes anything in existing tests! In `pl_psola_voice_process()`, Step 1 only writes `inRing` and increments `writeAbs`; Step 2 only reads `periodTarget`/`factorTarget`/`nSamples` and updates `periodCur`/`factorCur` — they are completely independent! Updating `factorCur` before Step 1 is clean and ensures `aaRing` uses the current block's `factorCur` from sample 0!
    - If `fabs(aaEffFactor - v->aaLastFactor) > 0.01`, call `psola_update_aa_filter(v, aaEffFactor)` (where `aaEffFactor = (v->factorCur > 1.02) ? v->factorCur : 1.0`).
    - In Step 1 (input write loop):
      - Write `clean = psola_sanitize(raw)` into `v->inRing[ch][wIdx]`.
      - Run `clean` through the 2 cascaded biquads (with denormal flush `fabs(z) < 1e-20 ? 0.0 : z`) and write the filtered float into `v->aaRing[ch][wIdx]`.
      - Keeping `aaRing` continuously warm even at `factor <= 1.02` (~20 kHz LPF) guarantees zero discontinuity when `factor` sweeps across `1.02`!
    - Generalize `psola_ring_at` / `psola_read_in` to take `const float* ring` (passing `useAa ? v->aaRing[ch] : v->inRing[ch]`):
      - In Step 3 (grain synthesis): `const int useAa = (v->factorCur > 1.02);` → read from `v->aaRing[ch]` when `useAa`, else raw `v->inRing[ch]`.
      - In Step 4 (dry passthrough `passMix` at `factor ≈ 1.0`): ALWAYS read `dry` from raw `v->inRing[ch]`!
  - **Double-check existing tests:**
    - `psola_voice` S10 (unity gain `factor = 1.0`): reads raw `inRing` → 100 % bit-identical (`max|diff| < 1e-6`).
    - `psola_alias` (3 kHz sine at `factor = 2.0`): `fc = 0.42 * 48000 / 2.0 = 10,080 Hz` → 3 kHz attenuation is −0.0002 dB, zero harmonic distortion → SNR stays ~127 dB (`>> 100 dB`).
    - `psola_vibrato` (150 Hz sine at `factor = 2.0`): `150 Hz << 10,080 Hz` → completely flat, V1–V4 pass unchanged.
    - `psola_voice` S4 (burst latency): group delay of 4th-order Butterworth at 5–10 kHz is ~2–4 samples (~0.06 ms), well within burst latency tolerance.

### Verification for Step 2
- Build and run `psola_voice`, `psola_motor`, `psola_vibrato`, `psola_alias`, `psola_formant`, `psola_formant_switch`, `psola_sweep`, `psola_eval`.
- Re-run `tmp/bass_pkg_b_bench` scenario B4 to verify 30.87 Hz & 41.20 Hz pitch accuracy, no attack period glide, and clear aliasing reduction at +12 st / +24 st.

---

## Step 3 — Consistent Shared Parameters Across All 3 Engines (`glideMs`, Unified Snap, Smoothed Factor & Onset Forwarding)

### Background
Currently:
- `pl_voice_pool_set_glide_ms()` only updates `vo->engine` (Phase Vocoder); PSOLA hardcodes `10 ms`, Pitch-Sync FFT ignores `glideMs` completely.
- `pl_voice_pool_snap_voice_factor()`, `note_on`, `hold_note`, and `takeover_note` only call `sparta_pitchShift_resetFactor(vo->engine, factor)` — leaving PSOLA and Pitch-Sync FFT unsnapped!
- `pl_voice_pool_get_smoothed_factor()` always reads `vo->engine`, even when PSOLA or Pitch-Sync FFT is the active motor!
- `pl_poly_engine.c` has a second 3-frame octave-jump confirmation filter (`PL_POLY_JUMP_CONFIRM_FRAMES = 3`) on top of `pl_pitch_detect.c`'s own 3-frame filter, doubling jump latency.

### Exact Changes

#### 3a. `glideMs` & `reset_factor` in `src/dsp/pl_psola.{h,c}`
- Add to `src/dsp/pl_psola.h`:
  ```c
  void pl_psola_voice_set_glide_ms(PL_PsolaVoice* v, float ms);
  void pl_psola_voice_reset_factor(PL_PsolaVoice* v, float factor);
  ```
- In `struct PL_PsolaVoice`: add `double glideMs;` (default `(double)PL_PSOLA_FACTOR_TAU_MS` = `10.0` in `pl_psola_voice_create()`, preserved across `prepare()`/`reset()`!).
- `pl_psola_voice_set_glide_ms(v, ms)`: clamp `ms >= 0.0` (non-finite → `PL_PSOLA_FACTOR_TAU_MS`), store `v->glideMs`.
- `pl_psola_voice_reset_factor(v, factor)`: clamp `factor` to `[PL_PSOLA_MIN_FACTOR, PL_PSOLA_MAX_FACTOR]`, set BOTH `v->factorTarget = f` and `v->factorCur = f`.
- In `pl_psola_voice_process()` (factor smoothing):
  - If `v->fresh`: `v->factorCur = v->factorTarget;` (unchanged).
  - Else if `v->glideMs <= 0.0`: `v->factorCur = v->factorTarget;`
  - Else: smooth in `log2` domain (matching Phase Vocoder's musical pitch curve!):
    ```c
    const double fCoef = 1.0 - exp(-(double)nSamples
        / (v->glideMs * 0.001 * v->sampleRate));
    const double logCur = log2(v->factorCur);
    const double logTgt = log2(v->factorTarget);
    v->factorCur = exp2(logCur + (logTgt - logCur) * fCoef);
    ```

#### 3b. `glideMs`, `reset_factor` & `smoothed_factor` in `src/dsp/pl_psync.{h,c}`
- Add to `src/dsp/pl_psync.h`:
  ```c
  void  pl_psync_set_glide_ms(PL_Psync* p, float ms);
  void  pl_psync_reset_factor(PL_Psync* p, float factor);
  float pl_psync_smoothed_factor(const PL_Psync* p);
  ```
- In `struct PL_Psync`:
  - Replace single `double factor;` with `double factorTarget; double factorCur; double glideMs; int factorFresh;`.
  - Initialize in `pl_psync_create()`: `p->factorTarget = 1.0; p->factorCur = 1.0; p->glideMs = 0.0; p->factorFresh = 1;` (default `0.0 ms` keeps all standalone `psync_test` P1–P14 100 % unchanged!).
  - In `pl_psync_reset()`: keep `p->glideMs` intact, set `p->factorCur = p->factorTarget; p->factorFresh = 1;`.
  - `pl_psync_set_factor(p, factor)`: clamps to `[PL_PSYNC_MIN_FACTOR, PL_PSYNC_MAX_FACTOR]`, sets `p->factorTarget = f`; if `p->glideMs <= 0.0`, also sets `p->factorCur = f`.
  - `pl_psync_reset_factor(p, factor)`: clamps and sets BOTH `p->factorTarget = f; p->factorCur = f; p->factorFresh = 0;`.
  - `pl_psync_set_glide_ms(p, ms)`: clamps `ms >= 0.0`, stores `p->glideMs`; if `ms <= 0.0`, sets `p->factorCur = p->factorTarget`.
  - `pl_psync_smoothed_factor(p)`: returns `(p != NULL) ? (float)p->factorCur : 1.0f`.
  - In `pl_psync_process()` (at start of block, once per block before running frames):
    - If `p->factorFresh || p->glideMs <= 0.0`: `p->factorCur = p->factorTarget; p->factorFresh = 0;`
    - Else: smooth `p->factorCur` toward `p->factorTarget` in `log2` domain over `(double)nSamples / p->sr` with `tau = p->glideMs * 0.001`.
  - Inside `psync_run_frame()`: use `p->factorCur` everywhere `p->factor` was used!

#### 3c. Unified Voice-Pool Wiring (`src/dsp/pl_voice_pool.{h,c}`)
- Add internal helper `voice_reset_all_factors(PL_Voice* vo, float factor)`:
  ```c
  static void voice_reset_all_factors(PL_Voice* vo, float factor)
  {
      if (vo == NULL)
          return;
      if (vo->engine != NULL)
          sparta_pitchShift_resetFactor(vo->engine, factor);
      if (vo->psola != NULL)
          pl_psola_voice_reset_factor(vo->psola, factor);
      if (vo->psolaLpc != NULL)
          pl_psola_voice_reset_factor(vo->psolaLpc, factor);
      if (vo->psync != NULL)
          pl_psync_reset_factor((PL_Psync*)vo->psync, factor);
      if (vo->psyncLpc != NULL)
          pl_psync_reset_factor((PL_Psync*)vo->psyncLpc, factor);
  }
  ```
- Add internal helper `voice_apply_glide_ms(PL_Voice* vo, float ms)` that forwards `ms` to all five handles (`vo->engine`, `vo->psola`, `vo->psolaLpc`, `vo->psync`, `vo->psyncLpc`).
- Call `voice_apply_glide_ms(vo, pool->glideMs)` in `pl_voice_pool_prepare()` (after creating all handles) and in `pl_voice_pool_set_glide_ms()`.
- Call `voice_reset_all_factors(vo, factor)` in:
  - `pl_voice_pool_reset()` (with `1.0f`, also call `pl_psync_reset` on `vo->psync`/`vo->psyncLpc` if present!)
  - `pl_voice_pool_note_on()` (free voice start, replacing engine-only call)
  - `pl_voice_pool_hold_note()` (new/reused voice start, replacing engine-only call)
  - `pl_voice_pool_takeover_note()` (when `pool->glideMs <= 0.0f`, replacing engine-only call)
  - `pl_voice_pool_snap_voice_factor()` (replacing engine-only call)
- Update `pl_voice_pool_get_smoothed_factor(const PL_VoicePool* pool, int voice)`:
  - Dispatch on `pool->motor`:
    - `PL_VOICE_MOTOR_PSOLA`: if `vo->lpcWasRun && !vo->directWasRun && vo->psolaLpc != NULL` return `pl_psola_voice_smoothed_factor(vo->psolaLpc)`, else if `vo->psola != NULL` return `pl_psola_voice_smoothed_factor(vo->psola)`.
    - `PL_VOICE_MOTOR_PSYNC`: if `vo->lpcWasRun && !vo->directWasRun && vo->psyncLpc != NULL` return `pl_psync_smoothed_factor((const PL_Psync*)vo->psyncLpc)`, else if `vo->psync != NULL` return `pl_psync_smoothed_factor((const PL_Psync*)vo->psync)`.
    - Default (`PL_VOICE_MOTOR_VOCODER`): `sparta_pitchShift_getSmoothedFactor(vo->engine)`.
- Add `void pl_voice_pool_snap_voice_period(PL_VoicePool* pool, int voice, float periodSamples);` in `pl_voice_pool.{h,c}` that calls `pl_psola_voice_snap_period()` on `vo->psola` and `vo->psolaLpc`.

#### 3d. Double-Brake Reduction, Onset Forwarding & Restart Snap (`pl_poly_engine.{h,c}`, `pl_poly_swap.{h,c}`, `pl_instance.c`)
- In `src/dsp/pl_poly_engine.c`:
  - Reduce `PL_POLY_JUMP_CONFIRM_FRAMES` from `3` to `2`.
    - **Why 2 (not 1)?** `tests/attack_test.c` A4 directly injects a single `2 * C3` error frame into `pl_poly_engine_set_detected_f0()` without `PL_PitchDetector`. With `2`, a single outlier frame is STILL rejected (A4 passes!), while real confirmed jumps only wait 1 extra frame instead of 2!
  - Add `int periodSnap;` to `struct PL_PolyEngine` (zeroed in `reset()`).
  - Add `void pl_poly_engine_set_detected_f0_ex(PL_PolyEngine* eng, float f0, int voiced, int onset);` in `pl_poly_engine.{h,c}`, and keep `pl_poly_engine_set_detected_f0(eng, f0, voiced)` as a 1-line wrapper calling `_ex(eng, f0, voiced, 0)`.
    - Inside `_ex`: when `voiced && f0 > 0.0f`:
      - If `onset != 0`: bypass `detOctPend`, set `eng->attackSnap = 1; eng->periodSnap = 1;`!
      - If `!eng->detVoiced` (unvoiced → voiced): also set `eng->periodSnap = 1;` in addition to `eng->attackSnap = 1;`.
  - In `pl_poly_engine_process()`:
    - When `eng->periodSnap` is set and `eng->detVoiced && eng->detF0 > 0.0f`: compute `period = (float)(eng->sampleRate / (double)eng->detF0)` and call `pl_voice_pool_snap_voice_period(eng->pool, v, period)` for active voices (then clear `eng->periodSnap = 0`).
    - When waking a paused direct or LPC path (`!vo->directWasRun && vo->directHasRun` or `!vo->lpcWasRun && vo->lpcHasRun`) in both PSOLA and PSYNC branches: call `pl_psola_voice_reset_factor(..., vo->factor)` / `pl_psync_reset_factor(..., vo->factor)` right after reset so the woken path starts directly at `vo->factor` instead of gliding from `1.0`!
- In `src/dsp/pl_poly_swap.{h,c}`:
  - Add `void pl_poly_swap_set_detected_f0_ex(PL_PolySwap* s, float f0, int voiced, int onset);` forwarding to the active (and pending/fading if applicable) `PL_PolyEngine`, keeping `pl_poly_swap_set_detected_f0` as a wrapper with `onset = 0`.
- In `src/core/pl_instance.c`:
  - Add `int onset;` to `s->frame` (or local block state): reset `s->frame.onset = 0` at the start of each block; set `s->frame.onset = res.onset ? 1 : 0` inside `if (produced)` so an onset only triggers once!
  - Call `pl_poly_swap_set_detected_f0_ex(s->polySwap, s->frame.f0, s->frame.voiced, s->frame.onset)`.

### Verification for Step 3
- Build and run `attack`, `poly_attack`, `poly`, `free_mode`, `unified_mode`, `mono_play`, `psync`, `psola_voice`, `psola_motor`, `psola_vibrato`, `reference_mode`, `ab_null`, `offline_render`, `instance_render`.
- Re-run `tmp/bass_pkg_b_bench` scenarios B5–B6 to confirm `glideMs`, snap, `MIDI_POLY`, and `REFERENCE` (Input 2) all behave cleanly across all three motors.

---

## Step 4 — Dedicated Bass & Shared-Parameter Regression Test Suite (`tests/bass_tracking_test.c`)

Create `tests/bass_tracking_test.c` (pure C11, headless, no JUCE/SAF) and register it in `tests/CMakeLists.txt` with `pl_add_rt_guard(pl_bass_tracking_test)` and `LABELS "core"`.

Include deterministic, automated checks:
- **BT1 (5-String Bass Detection):** B0 (30.87 Hz), E1 (41.20 Hz), A1 (55.00 Hz), D2 (73.42 Hz), G2 (98.00 Hz) with weak fundamental + strong 2nd/3rd harmonics + 15-ms pick burst + 12-Hz pickup thump → mean steady error ≤ 10 cents, octave errors < 2 %.
- **BT2 (Legato Bass Transitions):** `B0 → E1 → A1 → E1` (no silence gap, pluck envelope) → each transition locks within ±30 cents in ≤ 120 ms with no sustained octave-up lock.
- **BT3 (`Pitch Max` Analysis Pre-Filter Isolation):** 55 Hz bass + strong 2.5 kHz buzz; `pitchMaxHz = 500` achieves clean tracking while `FREE` main audio output is bit-identical (`max|diff| == 0.0f`) between `pitchMaxHz = 500` and `1200`.
- **BT4 (PSOLA 5-String Bass `FREE` Mode):** B0 (30.87 Hz) and E1 (41.20 Hz) in `FREE` mode at `+12 st` and `+24 st` → steady output fundamental within ±15 cents, finite, plausible RMS.
- **BT5 (PSOLA Up-Pitch Anti-Aliasing & Unity Bit-Identity):**
  - 55 Hz harmonic-rich signal (harmonics up to 16 kHz) at `factor = 4.0` (+24 st): verify high-frequency foldback energy in the stopband/aliased region is clearly attenuated (compare energy of a 10 kHz tone shifted ×4 — which would fold to 8 kHz without AA — attenuated by ≥ 20 dB relative to a 1 kHz passband tone!).
  - `factor = 1.0` unity passthrough remains bit-identical (`max|out - in[-738]| < 1e-6`).
- **BT6 (Unified `glideMs` & Snap Across All 3 Engines):**
  - Test Phase Vocoder, PSOLA, and Pitch-Sync FFT in `PL_PolyEngine`:
    - `glideMs = 0`: `1.0 → 2.0` reaches `2.0 ± 0.02` within 1 block.
    - `glideMs = 150`: after 50 ms, `pl_poly_engine_voice_smoothed_factor()` is strictly between `1.15` and `1.75` (smoothly gliding) and converges toward `2.0` after 600 ms.
    - `pl_poly_engine_snap_factors()` snaps all three engines immediately to target (`±0.01`).
- **BT7 (`REFERENCE` / Input 2 Bass Tracking):** Input 1 = 165 Hz vocal tone, Input 2 = 41.2 Hz E1 bass (realistic weak-fundamental bass) + `+12 st` offset (target output = 82.4 Hz) → converges within ±25 cents without octave-up error.
- **BT8 (RT-Guard):** 0 allocations / 0 locks inside `pl_rt_guard_enter`/`exit` across all audio-thread loops above.

---

## Step 5 — Post-Change Benchmark, Full QA, Sanitizers & Documentation

1. **Re-run `tmp/bass_pkg_b_bench.c`** (identical binary/scenarios as Step 0) against the updated `build-core` Release build and compare BEFORE vs AFTER across B1–B7.
2. **Full Test & Build Verification:**
   - Standard tests: `make test`
   - NN tests: `make testnn`
   - Core-only build without JUCE:
     ```sh
     cmake -S . -B build-core-check -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON
     cmake --build build-core-check --parallel
     ctest --test-dir build-core-check -L core --output-on-failure
     ```
   - Release plugin builds (both standard and NN): `make` and `make buildnn`.
   - **Pre-existing Package C failures note:** `psync_mod`, `psola_shift`, and `psola_mix` were already failing on `main` (`d71d760` / `e47ad1a`) due to Package C formant/LPC issues. Confirm ZERO new failures and verify ALL other tests (especially `ab_null`, `offline_render`, `instance_render`, `detection`, `deep_pitch`, `attack`, `psola_voice`, `psola_vibrato`, `psola_alias`, `psync`, `bass_tracking`, `core_include_hygiene`, `params_contract`, `ui_param_coverage`, `parameters_doc_up_to_date`) PASS!
3. **Sanitizers (Debug, `-O1`, core tests):**
   - **ASan + UBSan:**
     ```sh
     cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON \
       -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
       -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
     cmake --build build-asan --parallel
     ctest --test-dir build-asan -R "bass_tracking|detection|deep_pitch|attack|psola_voice|psola_vibrato|psola_alias|psync|poly|reference" --output-on-failure
     ```
   - **TSan (including `param_race` stress):**
     ```sh
     cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON \
       -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1" \
       -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
     cmake --build build-tsan --parallel
     PL_RACE_STRESS=1 ctest --test-dir build-tsan -R "param_race|bass_tracking|detection|poly|reference" --output-on-failure
     ```
4. **Update `docs/STATUS.md`:** Append a concise Package B section with the BEFORE vs AFTER benchmark table (B1–B7) and QA summary (cleanly following Package A's format).
5. **Clean up & Commit:**
   - Remove temporary build dirs (`build-core`, `build-core-check`, `build-asan`, `build-tsan`) if untracked/not needed; NEVER commit `tmp/*` or `build*`.
   - Create clean, focused local commits on `feat/package-b-bass-tracking` (e.g., per step: detector hardening, PSOLA 25 Hz + AA + period snap, unified `glideMs`/snap/onset, `bass_tracking_test` + `docs/STATUS.md`).
   - **NEVER run `git push`.**
   - Summarize results to the user in **German** (following `AGENTS.md` communication rules: practical effect first, concise, clickable `file://` links, ending with **„Was heißt das für dich?“**).

---

## Notes for Execution Agent (Hydrogen)

- Read `AGENTS.md`, `docs/DSP_AUDIT_2026-11-26.md`, and this plan before touching code.
- If a test like `detection` D2/D5/D6/D7, `deep_pitch` V5, `attack` A4, `psola_vibrato`, or `psola_alias` fails during tuning, fix the underlying DSP logic — **never** relax test thresholds!
- Remember: `git` write operations may require sandbox bypass if `.git/` is read-only; keep build/test commands sandboxed.
- Report exact BEFORE vs AFTER numbers from `tmp/bass_pkg_b_bench.c` and exact commit hashes in your final German summary.
