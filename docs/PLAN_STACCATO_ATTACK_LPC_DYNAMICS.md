# Package S Implementation Plan — Staccato Attack Dynamics, LPC Gain Windup Fix & Clean Transient Bypass

- **Target branch:** `feat/staccato-attack-lpc-dynamics` (branched from `main` at `2a28366`)
- **Reference datasets (private in `./datasets/`, gitignored — NEVER commit, modify, or delete):**
  - `datasets/Nicolas Bah Staccato.wav`
  - `datasets/Nicolas Bah Legato.wav`
  - `datasets/Nicolas Bah Staccato Legato.wav`
  - Regression guard datasets: `datasets/Nicolas Beatbox HiHat and some hums.wav`, `datasets/Nicolas Amazing Grace.wav`, `datasets/Nicolas Melisma.wav`, `datasets/Bass Deep Slap.wav`
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first (Step 0), then edit.** Save baseline measurements into `tmp/pkg_s_before.txt` before modifying `src/`.
  - **Strict scope:** Fix ONLY the three measured staccato attack/dynamics defects below (S.1–S.3). Do NOT add new host parameters, do NOT change `src/core/pl_params.c` or `tests/baseline/params_golden.txt`, do NOT retrain the NN model, do NOT alter `ab_null` / `offline_render` / `instance_render` golden files (Phase Vocoder path is untouched!), and do NOT run `git push`.
  - Keep existing regression suites (`package_d` `D4a/D4b/D9/D10`, `package_c` `C1..C7`, `lpc`, `formant_nn`, `wsola`, `ab_null`, `offline_render`, `instance_render`) green without loosening their thresholds.

---

## Measured Root Causes (Verified on `Nicolas Bah Staccato.wav` / `Legato.wav` / `Staccato Legato.wav`, 4v WSOLA `C2/C3/E3/G3`, `PRESERVE` & `PRESERVE_NN`)

1. **LPC Gain Normalizer (`gainCur`) Windup in Staccato Pauses & Syllable Tails (`src/dsp/pl_lpc.c` lines 1690–1721, 1822–1827):**
   - The pause-freeze threshold in `pl_lpc_synthesize()` is `1.0e-5` (`-100 dBFS`), which is ~`300×` below real microphone room noise (`0.002..0.005` ≈ `-50 dBFS`). Consequently, `gainCur` **never freezes** during staccato pauses.
   - Worse, `l->rmsOut` is updated at the **end** of `pl_lpc_synthesize()` (line 1825, *after* `target = rmsInRef / l->rmsOut` was computed at line 1700), and `target` is clamped up to `16.0` (`+24 dB`).
   - On every staccato onset after a brief pause (`rmsInRef` jumps to `0.22` while `l->rmsOut` is still near the `0.004` pause floor), `target` spikes to `16.0`, ratcheting `gainCur` up to `+7 .. +10 dB` (and `+25.7 dB` on decaying tails!).
   - Measured result on `Nicolas Bah Staccato.wav`: 2nd & 3rd `"Bah"` attacks slam continuously into the soft-clipper (`outPk = 0.966`, `+6.9 .. +10.3 dB` over input RMS!), even on a single `C2` voice without `AUTO_AGC`, whereas `Nicolas Bah Legato.wav` (no pauses) stays clean at `-3.1 dB`.
   - When `C2` (`factor ≈ 0.35`, naturally louder in NN low-end) drives the sum into the soft-clipper ceiling, the loud `65 Hz` bass wave compresses and buries the upper triad (`C3, E3, G3`).

2. **Transient Bypass Cue B Hijacks Voiced Staccato Attacks (`src/dsp/pl_transient_bypass.c` lines 219–228):**
   - Cue B currently triggers on `fullRms > 3.2f * refSlow && (hfRatio > 0.35f || fullRms > 5.0f * refSlow)`.
   - Because of the unguarded `|| fullRms > 5.0f * refSlow` escape hatch, **every voiced staccato vocal onset** (`"Bah"`, `"Ah"`, `"Mmm"`) after a pause jumps `25×..75×` above `refSlow` and triggers Cue B **despite low `hfRatio`**, replacing the entire 4-voice chord with dry mono solo voice for `25–45 ms` at every attack!
   - Instead of an immediate 4-voice "wall of sound" following the voice envelope, the chord fades in *after* the `"B"`!

3. **Coherent N-Voice Bypass Summing & `AUTO_AGC` Post-Attack Dip (`src/dsp/pl_poly_engine.c` lines 1209–1279, 2108–2118):**
   - Currently, `pl_transient_bypass` blends `tbRaw` into **each individual voice's** `voiceFrame` *before* voice summing and *before* `AUTO_AGC`.
   - When `tbEnv > 0` across `N` active voices, all `N` voices output identical in-phase `tbRaw`, summing coherently by `N×` instead of `sqrt(N)×` (`+6 dB` surge for 4 voices, `+12 dB` for 16 voices!).
   - `AUTO_AGC` sees that artificial surge during the attack, immediately pulls `agcGain` down by **`-7.1 dB`** right as the vowel begins (`t = 100 ms`), and then takes `100–150 ms` to slowly fade back up (`-7.1 → -6.4 → -3.5 → -2.6 dB`).

---

## Step 0 — Baseline Measurement (MANDATORY before editing `src/`)

Build `tmp/pkg_s_bench.c` (do NOT commit `tmp/`), testing the exact user setup (`48 kHz`, block `128`, `WSOLA`, `MIDI_POLY`, `Snap to Note`, held chord `C2 (36), C3 (48), E3 (52), G3 (55)`, both `PRESERVE` (LPC) and `PRESERVE_NN`, both `AUTO_AGC` and `SUM_1_OVER_N`) on:
1. `datasets/Nicolas Bah Staccato.wav`
2. `datasets/Nicolas Bah Legato.wav`
3. `datasets/Nicolas Bah Staccato Legato.wav`
4. `datasets/Nicolas Beatbox HiHat and some hums.wav` (verify unvoiced HiHat crispness & NN unvoiced gate are NOT regressed!)

Record for each run:
- Overall `outRms / inRms` (dB), `maxPeak`, count of samples hitting soft-clipper (`> 0.95`).
- Per-syllable attack envelope trace (`0..150 ms` after each `"Bah"` onset in `15 ms` bins): check both **attack overshoot** (max `outRms/inRms` dB) and **attack fade-in lag / dip** (min `outRms/inRms` dB during the first `120 ms` of the vowel!).
- Per-voice balance (`C2` vs `C3/E3/G3` RMS in dB, and `< 220 Hz / > 220 Hz` ratio).
- `tbEnv` trigger count on `Bah Staccato` (should drop to near 0 on voiced `"Bah"`!) vs `Beatbox HiHat` (should remain high on HiHats!).

Save output to `tmp/pkg_s_before.txt`.

---

## Deliverable S.1 — Eliminate LPC Gain Normalizer Windup on Staccato Pauses & Attacks

**Files:** `src/dsp/pl_lpc.c`, `src/dsp/pl_lpc.h` (if constants defined there)

### Design
1. **Realistic Pause-Freeze Floor (`PL_LPC_GAIN_ACTIVE_RMS = 0.003`, ≈ `-50 dBFS`):**
   - Replace the `-100 dBFS` (`1.0e-5`) threshold in `pl_lpc_synthesize()` with `0.003` (matching `AUTO_AGC`'s `-50 dBFS` pause-freeze floor in `pl_poly_engine.c` — verify against `tests/lpc_test.c` and `tests/package_c_test.c` that no quiet test signal runs below `0.003` RMS; if any synthetic unit test runs quieter, check in Step 0!).
   - When `rmsInRef < PL_LPC_GAIN_ACTIVE_RMS || l->rmsOut < PL_LPC_GAIN_ACTIVE_RMS`:
     - **Freeze `l->gainCur`** (do NOT update toward silence ratios!).
     - Re-arm `l->onsetHoldLeft = (int)(0.030 * l->sampleRate)` (`30 ms`) and `l->coldLeft = (int)(0.200 * l->sampleRate)` so the next staccato onset waits `30 ms` for `rmsInRef` and `l->rmsOut` to both settle before updating `gainCur`.
2. **Prevent Same-Block Lag Mismatch & Sudden Onset/Decay Edge Windup:**
   - Track `double rmsInPrev` (previous block's `rmsInRef`) on `PL_Lpc` (reset to `0.0` on reset).
   - Detect rapid onset/decay edges even during fast staccato (when pauses don't fully drop below `0.003`):
     - If `l->rmsInPrev > 0.0` and (`rmsInRef > 2.2 * l->rmsInPrev` OR `rmsInRef < 0.45 * l->rmsInPrev`), arm a short edge hold (`onsetHoldLeft = max(onsetHoldLeft, 20 ms)`).
     - Also only update `gainCur` when the ratio is stable (not during a decaying tail where `rmsInRef` is falling steeply below `l->rmsOut` or vice versa).
   - Update `l->rmsOut` consistently (using the block's unscaled `yout` RMS `rBlock` with the same `20 ms` EMA as `rmsIn`, and guard against updating `gainCur` while `l->rmsOut` is still ramping up from silence during `onsetHoldLeft`).
3. **Sane Gain Clamp (`[0.25 .. 3.0]` instead of `[0.0625 .. 16.0]`):**
   - Clamp `target` and `l->gainCur` to **`[0.25 .. 3.0]`** (`-12 dB .. +9.5 dB`) instead of `16.0` (`+24 dB`).
   - Check in Step 0 & `lpc_test` / `package_c_test` / `package_d_test` that `[0.25 .. 3.0]` (or `[0.20 .. 3.5]` if any test needs slightly more) never clips genuine LPC level restoration while completely preventing `+10..+25 dB` overdrive!
4. **Slightly Snappier NN Voiced Attack Blend (check on Step 0):**
   - In `lpc_formant_nn_k()`, D.3 currently ramps `nnVoicedBlend` up with `15 ms` tau (down with `35 ms` tau). Verify on `Nicolas Bah Staccato Legato.wav` & `Nicolas Beatbox HiHat and some hums.wav` whether tightening rise tau slightly (e.g. `8–10 ms`, keeping fall at `35 ms`) improves attack clarity on `"Bah"` without regressing `D10-NN-Unvoiced` or HiHat `kDiff`!

---

## Deliverable S.2 — Restrict Transient Bypass Cue B to Genuine High-Frequency Transients (No Hijacking of Voiced `"Bah"` Attacks)

**Files:** `src/dsp/pl_transient_bypass.c`

### Design
1. In `pl_transient_bypass_push()` (lines 219–228), remove the unguarded `|| fullRms > 5.0f * refSlow` escape hatch in Cue B:
   - Require **genuine high-frequency energy** so low-frequency voiced labial/vowel onsets (`"Bah"`, `"Mah"`, `"Ah"`) are NEVER hijacked by dry mono bypass:
     ```c
     if (fullRms > 0.015f
         && fullRms > 3.2f * refSlow
         && hfRatio > 0.38f
         && (!detVoiced || hfRatio > 0.55f)) {
         tb->holdLeft     = tb->holdSamples;
         tb->cooldownLeft = tb->holdSamples + tb->cooldownSamples;
     }
     ```
2. Keep **Cue A** (unvoiced sibilants / fricatives / Beatbox HiHat: `fullRms > 0.002f && hfRatio > 0.65f && zcr > 0.14f * srScale ...`) completely intact so `s/sh/f/HiHat` bypass works identically!
3. Verify on `Nicolas Bah Staccato.wav` that voiced `"Bah"` attacks do **NOT** trigger Cue B (giving an immediate 4-voice chord wall from millisecond 0!), while `D4a` (consonant), `D4b` (steady triad), `Nicolas Beatbox HiHat and some hums.wav`, and `Bass Deep Slap.wav` stay crisp and green.

---

## Deliverable S.3 — Post-Mix Unity Transient Bypass & Clean `AUTO_AGC` Staccato Tracking

**Files:** `src/dsp/pl_poly_engine.c`

### Design
1. **Move Transient-Bypass Blend AFTER Voice Summing & Normalization (`AUTO_AGC` / `1/N` / `1/sqrt(N)`):**
   - Remove the per-voice `tbRaw` overwrite loop inside the voice loop (`for (v = 0; v < nV; v++)`, around line 2108 of `pl_poly_engine.c`) where all `N` voices received identical in-phase `tbRaw` (causing `N×` coherent boost and triggering `AUTO_AGC` to duck by `-7 dB`!).
   - Instead, store the 128-sample `tbRaw[PL_POLY_FRAME_SIZE]` and `tbEnv[PL_POLY_FRAME_SIZE]` (preallocated on `PL_PolyEngine`, zero audio-thread alloc!) and apply the blend **once per sample AFTER `wet[ch] *= norm`** (and before `pl_mix_mix_ch()`):
     ```c
     if (tbE > 0.0f && activeVoices > 0) {
         for (ch = 0; ch < nCh; ch++)
             wet[ch] = (1.0f - tbE) * wet[ch] + tbE * tbR;
     }
     ```
   - **Check latency alignment carefully!** Verify the exact sample delay between `tbRaw` and the summed `wet[ch]` (note that `eng->inFIFO` adds `PL_POLY_FRAME_SIZE = 128` samples before `vo->outFIFO` is read in the sample loop, so check whether `motorDelay` passed to `pl_transient_bypass_push()` needs the same offset or stays identical — verify with an impulse alignment test in `package_d` `D4a` and `package_s`!).
   - **Freeze `AUTO_AGC` whenever `tbE > 0.05f`:** Do not update `inRmsSlow / wetRmsSlow / agcGain` during bypass frames so consonants/hi-hats can never push `agcGain` off-target!
   - **Check `AUTO_AGC` onset hold after silence:** When `inRmsFast` crosses from silence (`<= actThrSq`) to active (`> actThrSq`), arm a short `20 ms` AGC hold (skip `agcGain` update while the first `20 ms` of WSOLA/LPC output reaches steady level) so staccato attacks never dip or slowly fade in, and `wet` follows the singer's input amplitude directly from millisecond 0!
   - **Phase Vocoder (`motor == PL_VOICE_MOTOR_VOCODER`) stays 100 % untouched** (`tbEnv == 0` always → `ab_null`, `offline_render`, `instance_render` stay **100 % bit-identical**!).

---

## Tests & Verification Gate

### New Regression Suite: `tests/staccato_dynamics_test.c` (register in `tests/CMakeLists.txt` with label `core`)
100 % synthetic, deterministic, headless C11, wrapped in `PL_RT_GUARD` (`0` violations):
- **S1 — Staccato LPC Gain Stability (No Pause Windup / No Clipping):** 4-syllable staccato voiced `"Bah"` pattern (`200 ms` voiced vocal harmonic burst + `220 ms` `-50 dBFS` room-noise pause, repeated 4×) through 4-voice WSOLA `C2/C3/E3/G3` (`PRESERVE` and `PRESERVE_NN` when `NN=1`) in both `AUTO_AGC` and `SUM_1_OVER_N`:
  - Zero soft-clipping (`maxPeak < 0.90` on `0.22` input RMS, vs `0.966` wall before fix!).
  - No progressive gain ratcheting across syllables (`|syl3Rms - syl1Rms| < 2.0 dB`, `outRms / inRms <= +3.0 dB`).
  - No `+25 dB` syllable-tail bloom.
- **S2 — Immediate Staccato Chord Wall (No Cue-B Hijack, No `-7 dB` Fade-In Dip):**
  - On voiced staccato attacks (`hfRatio < 0.25`), `tbEnv` stays `0.0` (Cue B does NOT fire on voiced `"Bah"`).
  - Output envelope reaches full chord level cleanly on the attack without a `-5 dB` post-attack dip/slow fade-in (`min(ratio[25..100ms]) >= mean(ratio[100..200ms]) - 2.5 dB`).
- **S3 — Unvoiced Sibilant Bypass Unity Gain Across 1 vs 4 vs 8 Voices:**
  - High-frequency sibilant/hi-hat burst (`> 3 kHz`) STILL triggers Cue A bypass cleanly, AND output level during bypass stays within `±1.0 dB` of dry input regardless of whether `1`, `4`, or `8` voices are held (proving no `N×` coherent boost!), AND `AUTO_AGC` does not duck the following vowel.
- **S4 — Real-Time Safety:** `pl_rt_guard_violation_count() == 0` across all S1–S3 runs.

### Required Existing Tests, Real-Dataset Verification & Builds
1. Re-run Step-0 benchmark (`tmp/pkg_s_bench`) on `Nicolas Bah Staccato.wav`, `Nicolas Bah Legato.wav`, `Nicolas Bah Staccato Legato.wav`, and `Nicolas Beatbox HiHat and some hums.wav` — document full Before/After table!
2. Targeted `ctest` (all must PASS): `staccato_dynamics`, `package_d` (`D1..D12`), `package_c` (`C1..C7`), `package_e` (`E1..E7`), `midi_expressivity`, `lpc`, `formant_nn`, `wsola`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `state_host`, `vst3_param_probe`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only build (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan on `pl_staccato_dynamics_test`, `pl_package_d_test`, `pl_package_c_test`.
6. Update `docs/STATUS.md` and `docs/DSP_AUDIT_2026-11-26.md`.
7. Clean local commits on `feat/staccato-attack-lpc-dynamics` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
