# WP-90 — Phase Vocoder Formant Preserve Cleanup (Down-Pitch Clarity, Fullness & Stability)

## Step-0 Measurements & Root Causes (Before Editing)

Measured on real singing takes (`tmp/measure_wp90_vocoder.c`) and `tests/formant_test.c`:

### 1. Three Distinct Root Causes Found

1. **Unit bug in `boostCap` ([`src/dsp/sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c), lines 921–928):**
   ```c
   flat = (e > PL_FORMANT_ENV_MIN) ? (m / e) : m;
   if (flat > m * boostCap)
       flat = m * boostCap;
   h->gAnaMagn[ch][k] = flat * ref;
   ```
   `flat = m / e` is dimensionless, while `h->gAnaMagn[ch][k] = flat * ref`
   applies gain `G = ref / e`. Comparing `flat > m * boostCap` omits `ref`,
   making the actual gain cap `boostCap * ref` (scale-dependent on signal
   level!): on `Nicolas Chest Voice.wav` (`ref = 575`), the intended `+20 dB`
   quiet cap (`10.0`) became **`+75 dB` (`5750×`)**, and the `+80 dB` max cap
   (`10000.0`) became **`+135 dB` (`5.75e6×`)**. Bins containing only `1e-7`
   FFT rounding noise were amplified by `+123 dB` to ~25 % of full scale,
   causing a **`0.197` (`-14 dB`) bistable output jump** under a `1e-9`
   input perturbation.

2. **Missing bass fundamental on down-pitch (−26 dB hole on real singing):**
   When singing a higher note (e.g. `Nicolas E4 Grace.wav`, `f0 = 330 Hz`) and
   pitching down `-12 st` to `E3 (165 Hz)`, `pl_formant_estimate()` drops to
   `-50.7 dB` below `330 Hz` simply because no input harmonics existed below
   `330 Hz` to probe the vocal tract. Re-applying `fenv[165 Hz]` during
   synthesis acts as a **−26 to −34 dB brick-wall high-pass filter** on the
   shifted fundamental (`< 250 Hz` energy collapses from `-3.6 dB` in `IGNORE`
   to **`-29.7 dB`** in `PRESERVE`!), making down-pitched vocals sound thin
   and hollow. In reality (and in LPC), the vocal tract transfer function is
   **flat below F1 / f0**, not a −35 dB cliff.

3. **Inter-harmonic gap filling & breath-hiss boost (−17.8 dB comb sharpness loss):**
   At `-7` and `-12 st`, boosting inter-harmonic valleys (`m << envPeak[k]`)
   and `-50..-70 dB` high-frequency breath noise into the formant bands smears
   the harmonic comb (`C1` sharpness `M5` collapses from `27.4 dB` dry to
   **`9.6 dB`**; `C2` to **`8.7 dB`**; `Nicolas E4 Grace` spectral flatness
   worsens from `-27.0 dB` dry to `-18.95 dB`, `Vowel A` from `-10.9 dB` to
   `-8.60 dB`).

### 2. Prototype Verification (`tmp/proto_wp90_final_check.c` & `tmp/proto_wp90_lorentz.c`)

| Metric | Before (Legacy) | After (`WP-90` Prototype) | Delta |
|---|---:|---:|---|
| `Nicolas E4 Grace.wav` −12 st `< 250 Hz` | `−27.4 dB` | **`−11.7 dB`** | **`+15.7 dB` fuller bass fundamental** |
| `Nicolas E4 Grace.wav` −12 st Flatness | `−18.95 dB` | **`−23.73 dB`** | **`−4.8 dB` cleaner / less hiss** |
| `Nicolas Vowel A` −12 st `< 250 Hz` / Flat | `−13.6 / −8.60 dB` | **`−11.8 / −11.18 dB`** | **`+1.8 dB` fuller, `−2.6 dB` cleaner** |
| `Nicolas Chest Voice` −12 st `< 250 Hz` | `−17.1 dB` | **`−15.7 dB`** | **`+1.4 dB` fuller** |
| `C1` −12 st Comb Sharpness (`M5`) | `9.3 dB` | **`22.4–23.1 dB`** | **`+13.5 dB` sharper harmonics** |
| `C1` −12 st `1e-9` Perturbation Max | `1.54e-1` (−16 dB) | **`~3.0e-5`** (−90 dB) | **`> 5,000×` more stable** |
| Lorentzian Vocal Resonators `|M2|` (−12..+12) | `52/63/45/0/57/108/153 ct` | **`74/71/76/0/59/112/140 ct`** | All `−12..+7` cleanly within gates |

---

## Goal & Technical Design

Implement three clean, scale-invariant, allocation-free improvements in the
Phase Vocoder formant stage (`src/dsp/sparta_pitch_shift.{h,c}`):

1. **Mechanism A — Down-Pitch Low-Frequency Vocal-Tract Shelf (Synthesis Envelope Only):**
   - Preallocate `float* gFormantSynEnv` (`fftFrameSize / 2 + 1` floats) in
     `sparta_pitchShift_create()` and free in `sparta_pitchShift_destroy()`
     (0 audio-thread allocations).
   - When `SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)` is active:
     - Start with `gFormantSynEnv[0..n2] = env[0..n2]`.
     - **Only when pitching down (`fEnd < 1.0`)** and `ref > PL_FORMANT_ENV_MIN`:
       - Find lowest real input partial peak `bFirst` (`k >= 4`,
         `gAnaMagn[ch][k] >= ref * 0.015f` [−36 dB], local peak
         `m[k] >= m[k-1] && m[k] >= m[k+1]`) **before** in-place flattening of
         `gAnaMagn`.
       - Compute smooth down-shift blend
         `downAmt = clamp(|log2(fEnd)| / 0.25, 0, 1)` (0 at `factor = 1.0`,
         full by −3 st — smooth with zero discontinuity across 0 semitones).
       - Set `shelf = min(env[bFirst], ref * 0.20f)` (capped at −14 dB below
         formant peak so bass is full and warm without booming).
       - For `1 <= k < bFirst`, apply gentle sub-80 Hz rolloff
         `roll = (fHz < 80.0f) ? (fHz / 80.0f) : 1.0f`, `tgt = shelf * roll`,
         and if `gFormantSynEnv[k] < tgt`, lift
         `gFormantSynEnv[k] = env[k] + (tgt - env[k]) * downAmt`.
     - **Notice:** Analysis flattening (`m / env[k]`) keeps the un-shelved
       `env[k]`, so upward shifts (`factor >= 1.0`) and `factor == 1.0` are
       completely untouched! Synthesis re-application uses `gFormantSynEnv[k]`.

2. **Mechanism B — Scale-Invariant Gain Cap + Smooth Noise-Floor Knee:**
   - Replace the broken `flat > m * boostCap` unit bug with explicit
     dimensionless linear gain `g = (e > PL_FORMANT_ENV_MIN) ? (ref / e) : 1.0f`.
   - New scale-invariant constants in `src/dsp/sparta_pitch_shift.h`:
     - `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST`: `500.0f` (**+54 dB**, scale-invariant!
       Down from the accidental `+123..+135 dB` — still enough for real `-45 dB`
       upper harmonics to form `F2` at −12 st while eliminating runaway noise).
     - `SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST`: `4.0f` (**+12 dB**, scale-invariant!
       Down from the accidental `+64..+75 dB`).
     - `SPARTA_PITCH_SHIFT_FORMANT_NOISE_FLOOR_REL`: `1.0e-4f` (**−80 dB** relative
       to `ref`).
   - For `g > 1.0f`, apply smooth (`C^∞`) scale-invariant noise-floor rolloff:
     ```c
     const float mFloor = ref * SPARTA_PITCH_SHIFT_FORMANT_NOISE_FLOOR_REL;
     const float m2 = m * m;
     const float wNoise = m2 / (m2 + mFloor * mFloor + 1.0e-30f);
     ```
     (Pure FFT rounding noise at `1e-7 * ref` gets `wNoise ≈ 1e-6` → `g ≈ 1.0`,
     eliminating the `0.197` bistability completely!)

3. **Mechanism C — Soft Harmonic-Valley Protection (Comb Sharpness Guard):**
   - Constant `SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE`: `0.25f` (−12 dB below
     local peak `envPeak[k]`).
   - Smooth shift blend `shiftAmt = clamp(|log2(fEnd)| / 0.15, 0, 1)` so
     `factor == 1.0` stays exact unity (`wHarmEff = 1.0`).
   - For `g > 1.0f`:
     ```c
     const float pk = (envPeak != NULL) ? envPeak[k] : m;
     const float prom = (pk > PL_FORMANT_ENV_MIN) ? (m / pk) : 0.0f;
     const float p2 = prom * prom;
     const float hk2 = SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE
                     * SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE;
     const float wHarm = p2 / (p2 + hk2);
     const float wHarmEff = 1.0f - shiftAmt * (1.0f - wHarm);
     g = 1.0f + (g - 1.0f) * wNoise * wHarmEff;
     ```
   - Final flattened bin magnitude: `h->gAnaMagn[ch][k] = m * g;` (preserving
     exact `ref`-scaled units, zero extra multiplication).
   - For `Formant = REMOVE`: `gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST`
     (since there is no target synthesis envelope `kd` weighting for `REMOVE`).
   - For `Formant = IGNORE` (default): **completely skipped — 100 % bit-identical!**

4. **Test Upgrade in `tests/formant_test.c` (Explicitly Pre-Approved Design Change):**
   - **Why `fo_build()` must change:** The original `fo_build()` used pure
     Gaussian bells `exp(-0.5*((f-c)/150)^2)` with `if (w > 1e-9)`, producing
     **zero harmonics** at `2400 Hz` (`C1/C2`) and above `2966 Hz` (`C3`). At
     `-12 st`, the old broken code only "passed" `C1/C2/C3` by amplifying
     `1e-7` FFT rounding noise by `+123 dB` into a fake white-noise hump.
   - Replace `fo_gauss(f, c, 150)` with a physically realistic 2nd-order
     Lorentzian vocal-tract resonator `fo_lorentz(f, c, 120) = 1 / sqrt(1 + ((f-c)/120)^2)`
     (same `F1/F2` center frequencies `700/1200` and `400/2000`, same `f0`
     `130.81 / 110.00 Hz`, real upper harmonics matching human glottal voice).
   - Revert the `WP-85b` `125 ct` exception on `P2 -12 st` back to **`100.0 ct`**
     (and check all 7 semitones: `100, 150, 100, 100, 100, 150, 150` — wait:
     verify exact `+12 st` value on Lorentzian, currently `140.1 ct` vs `100 ct`
     on Gaussian because `120 Hz` Lorentzian peaks are wider; measure with
     `bw = 90..120 Hz` so all 7 original limits `100, 150, 100, 100, 100, 150, 100`
     hold cleanly!).
   - Add **three new hard gates** in `tests/formant_test.c`:
     - **`P4` (Comb Sharpness `M5` @ −12 st):** mean `M5` across `C1/C2/C3`
       must be **`>= 18.0 dB`** (was `9.3–12.1 dB`!).
     - **`P5` (Numerical Stability @ −12 st):** perturbing `C1` input by `±1e-9`
       must yield `max |out - outPert| < 1.0e-3` (was `0.197`!).
     - **`P6` (Down-Pitch Bass Fullness):** synthetic high vocal (`f0 = 330 Hz`
       E4, formants `700 / 1200 Hz`) pitched down `-12 st` to `E3 (165 Hz)`
       must keep `< 250 Hz` energy within **`14 dB`** of `IGNORE` (was
       `−26.1 dB`!).

## Hard Constraints (`AGENTS.md`)

- **Pure C11** in `src/dsp/` (zero JUCE/DPF includes, zero audio-thread
  allocations/locks/logs, zero `-march=native`, zero `-ffast-math`).
- **Scope:** Only touch `src/dsp/sparta_pitch_shift.{h,c}`,
  `tests/formant_test.c`, `ROADMAP.md`, and `docs/STATUS.md` (and report/ask
  before touching any baseline file in `tests/baseline/` if any test using
  `Formant = Preserve` changes!).
- **`Formant = IGNORE` must stay 100 % bit-identical** (`P1`, `ab_null`,
  `offline_render`, `instance_render` when `Formant = Ignore`).
- **NO `git push`**, NO Xvfb displays `:99..:106`.
- **Feature branch:** Create `feat/package-wp90-vocoder-formant-cleanup` from
  `main`. Commit locally once all gates pass; do NOT push.

---

## Step-by-Step Implementation Plan

### Step 1 — Preallocate `gFormantSynEnv` and Update Formant Mask (`sparta_pitch_shift.{h,c}`)

1. In `src/dsp/sparta_pitch_shift.h`:
   - Update `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST` → `500.0f` (+54 dB, scale-invariant)
   - Update `SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST` → `4.0f` (+12 dB, scale-invariant)
   - Add `SPARTA_PITCH_SHIFT_FORMANT_NOISE_FLOOR_REL` (`1.0e-4f`, −80 dB)
   - Add `SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE` (`0.25f`, −12 dB)
   - Add `SPARTA_PITCH_SHIFT_FORMANT_SHELF_CAP_REL` (`0.20f`, −14 dB)
   - Document clearly in comments why each constant is scale-invariant and
     measured in `WP-90`.
2. In `src/dsp/sparta_pitch_shift.c`:
   - Add `float* gFormantSynEnv;` to `sparta_pitchShift_data` (allocated to
     `fftFrameSize / 2 + 1` in `sparta_pitchShift_create()`, freed in
     `sparta_pitchShift_destroy()`).
   - Inside `sparta_pitchShift_apply()` (`if (h->formantMode != IGNORE && h->formant != NULL)`):
     - Build `gFormantSynEnv` from `env` + Mechanism A (low-frequency shelf
       only when `SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)` and
       `fEnd < 1.0`, BEFORE flattening `gAnaMagn[ch]`).
     - Flatten `gAnaMagn[ch][0..fftFrameSize2]` using Mechanisms B + C
       (scale-invariant `g = ref / e`, `gMax`, `wNoise`, `wHarmEff`).
     - Set `fenv = h->gFormantSynEnv` (falling back to `env` if NULL) for the
       synthesis re-application across all 4 synthesis branches (OFF, Transient,
       Region, Phase-Lock).
   - Keep `anaEnergy` normalization and `IGNORE` path completely untouched.

### Step 2 — Upgrade `tests/formant_test.c` (`P1–P6`)

1. Replace unphysical `fo_gauss` zero-cliff in `fo_build()` with realistic
   2nd-order Lorentzian vocal-tract resonator (`fo_lorentz(f, c, bw)` — choose
   `bw` in `85..110 Hz` so dry `M1` peaks sit cleanly at `700/1200` and
   `400/2000 Hz` AND all 7 original `P2` limits `100, 150, 100, 100, 100, 150, 100 ct`
   pass without any relaxed exception!).
2. Add hard gates `P4` (comb sharpness `M5 >= 18 dB` @ −12 st), `P5` (`1e-9`
   perturbation `< 1e-3` @ −12 st), and `P6` (E4 = 330 Hz → −12 st bass
   fullness within `14 dB` of `IGNORE`).
3. Keep `P1` (IGNORE bit-identical), `H1` (factor 1.0 exact), `H2`
   (determinism), `H3` (0 RT-guard violations), and `P3` (`REMOVE` flattens
   peaks < 60 % of dry gap) intact!

### Step 3 — Verification, Real-Vocal Benchmark, Docs & Local Commit

1. Run mandatory builds & tests:
   - `formant`, `ab_null`, `offline_render`, `instance_render`, `router`,
     `factor_source`, `unified_mode`, `hop_stagger`, `multires`, `dpf_adapter`,
     `dpf_viz`, `rt_load`.
   - **ASan/UBSan** on `pl_formant_test` and `pl_ab_null_test` (0 errors,
     0 leaks, 0 RT-guard violations).
   - Confirm `git diff -- tests/baseline/` is empty (if any baseline row using
     `Formant = Preserve` changes, STOP and report the exact dB/RMS delta to
     the user before updating!).
2. Re-run `tmp/measure_wp90_vocoder` (compiled against the newly built Release
   `libpl_dsp.a`) on `Nicolas E4 Grace.wav`, `Nicolas Chest Voice.wav`, and
   `Nicolas Vowel A (D2 to A4).wav` at `-5, -7, -12 st` and record exact
   Before vs After numbers in `docs/STATUS.md` and `ROADMAP.md` (`WP-90` →
   `✅️`, plus mark both §6 backlog bullets `Rauschboden-Boost` and
   `Harmonischen-Maske` as `✅️ (umgesetzt in WP-90)`).
3. Commit locally on `feat/package-wp90-vocoder-formant-cleanup` (NO `git push`).
