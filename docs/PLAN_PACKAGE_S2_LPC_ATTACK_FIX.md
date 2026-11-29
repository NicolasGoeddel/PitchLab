# Package S.2 Implementation Plan — Eliminate +13 dB LPC/NN Formant Attack Bursts (Analytic Gain Normalization + Same-Block Fast Downward Attenuation)

- **Target branch:** `feat/package-s2-lpc-attack-fix` (branched from `main`)
- **Reference symptom (reproduced by user on `datasets/Nicolas Bah Staccato Legato.wav`):**
  - Exact setup: `WSOLA`, `SUM_1_OVER_SQRT_N`, `Formant Shift = 100 %`, `Formant Mix = 100 %`, `LPC Order = 64`, `Dry/Wet = 100 %`, `Formant Mode = Bewahren`, `Formant Model = Nicolas` (and `Default` / `Nativ`), `Beatbox Bypass = Nicolas` (also test `Aus`), `MIDI_POLY`, `Snap to Note`, held MIDI `C2` (`note 36`), `Confidence Gate = 0.7`, `CMNDF Threshold = 0.15`, `Pitch Min = 61 Hz`, `Pitch Max = 2000 Hz`, `Tracking = 1.0`.
  - **Observed defect:** With `Formant = Aus`, all 3 syllables (`Bah`, `Bah`, `Baaaaah`) start cleanly at steady level with zero overshoot. With `Formant = Bewahren` (especially `NN` models on down-pitched `C2`), **every syllable attack explodes by `+10 to +14 dB` into hard clipping for `~100–150 ms`**, then exponentially decays down to the steady vowel level!
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp/pl_lpc.c`, etc.) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first (Step 0), then edit.** Save reproducible Before measurements in `tmp/pkg_s2_before.txt` before touching `src/`.
  - **Strict scope:** Fix ONLY the LPC/NN attack level explosion inside `src/dsp/pl_lpc.c` (plus unit/regression tests and docs). Zero new host parameters (`PL_PARAM_COUNT = 35` unchanged), zero changes to `params_golden.txt`, zero changes to audio goldens (`ab_null`, `offline_render`, `instance_render` 100 % bit-identical!).
  - Do NOT touch `./datasets/`, do NOT commit `tmp/*` or `build*/*`, do NOT weaken any existing test thresholds, and do NOT run `git push`.

---

## Root Cause Analysis (Verified in `src/dsp/pl_lpc.c`)

Three compounding mechanisms in `pl_lpc_synthesize()` (`src/dsp/pl_lpc.c:1718-1985`) create the exact `+13 dB`, `120 ms`-decaying attack spike seen on the waveform:

1. **Missing Analytic Filter-Gain Normalization (`G_src / G_tgt`):**
   - `pl_lpc_analyze()` whitens the input using `A_src(z)` (reducing RMS by the source all-pole gain `G(k_src)`), while `pl_lpc_synthesize()` applies `1 / A_tgt(z)` (amplifying by `G(k_tgt)` — especially in the NN path where `k_tgt = k_nn` is predicted for down-pitched `C2` and has a completely different total resonant gain than `k_src`!).
   - Currently `l->bweGain` is hardcoded to `1.0` (`pl_lpc.c:1763, 1789, 591`). At down-pitch (`C2`), unscaled `1 / A_nn(z)` + De-Emphasis (`preAlpha = 0.9935`) is **`3× to 5×` (`+10 to +14 dB`) hotter** than the input!
2. **`onsetHoldLeft` (`30 ms`) & `edgeSteep` BLOCK Downward Gain Reduction (`pl_lpc.c:1855-1871`):**
   - When a syllable starts after a pause, `onsetHoldLeft = 30 ms` and `edgeSteep = 1` enter the guard branch, which ONLY adjusts `gainCur` **upward** (`if (gStart < 1.0 && target > gStart)`) and **completely skips downward attenuation** (`target < gStart`)!
   - Even worse: right as the syllable starts, `l->rmsOut` was decayed near `0` during the pause, so for the first few blocks `rmsInRef / rmsOut > 1.0` actively pulls `gainCur` **up toward `1.0`**, and then `onsetHoldLeft` **locks `gainCur` high** while the `+13 dB` burst clips for `30 ms`, followed by a slow `40–100 ms` decay (`gTau`) — producing the exact `~120 ms` exponential decay tail on every syllable!
3. **1-Block-Late Feedback & Floor at `0.25` (`-12 dB`):**
   - `pl_lpc_synthesize()` computes `gStart`/`gEnd` from **previous** blocks' `l->rmsOut` (lagging behind sudden plosive/vowel attacks by 20+ ms!), scales `out[ch][i]` with that stale gain, and only updates `l->rmsOut` *after* writing the clipped samples.
   - Furthermore, the gain floor `0.25` (`-12 dB`) cannot even pull down a `+14..+16 dB` resonance burst!

---

## Step 0 — Mandatory Baseline Measurement (`tmp/pkg_s2_bench.c`)

Build `tmp/pkg_s2_bench.c` (do NOT commit `tmp/`), reproducing Nicolas's **exact** setup on real datasets (`48 kHz`, Block `128`, Release, `NN=1`):
- **Case 1 (User's Exact Setup):** `datasets/Nicolas Bah Staccato Legato.wav` — `WSOLA`, `SUM_1_OVER_SQRT_N`, `MIDI_POLY`, `Snap to Note`, held `C2` (`note 36`), `Formant = Bewahren`, `LPC Order = 64`, `Formant Shift = 1.0`, `Formant Mix = 1.0`, `Pitch Min = 61`, `Pitch Max = 2000`, `Confidence = 0.7`, `Threshold = 0.15`, `Tracking = 1.0`:
  - Subcases:
    - `Formant = Aus` (clean reference!),
    - `Formant Model = Nativ` (`Beatbox = Aus` & `Beatbox = Nicolas`),
    - `Formant Model = Default` (`Beatbox = Aus` & `Beatbox = Nicolas`),
    - `Formant Model = Nicolas` (`Beatbox = Aus` & `Beatbox = Nicolas` — user's exact screenshot!).
  - Measure for **each of the 3 syllables** (`syl1`, `syl2`, `syl3` attack `0..120 ms` vs `syl3` steady body `300..900 ms`):
    - **Attack-to-Steady Overshoot (dB):** `20*log10(peak_attack / peak_steady)` and `20*log10(rms_attack_60ms / rms_steady)`!
    - **Clip hits (`|y| > 0.95`)** and **Global Peak (dBFS)**!
    - **First-40ms RMS vs Steady (dB)** (to prove we don't re-introduce Package F.1b's slow fade-in!).
- **Case 2:** `datasets/Nicolas Bah Staccato.wav` (same setup + `4v` chord `C2/C3/E3/G3`, `AUTO_AGC` & `SUM_1_OVER_SQRT_N`, `WSOLA` & `Multi-Res 4096`).
- **Case 3:** `datasets/Nicolas Bah Legato.wav` & `datasets/Nicolas Amazing Grace.wav` (steady-vowel & musical phrasing check, `-12 st` and `+7 st`).
- **Case 4:** Synthetic `"Hi"` (`60 ms` unvoiced + `140 ms` voiced vowel, `Multi-Res 4096`, `factor = 0.5`) — verify no slow fade-in regression!

Save full output to `tmp/pkg_s2_before.txt`.

---

## Deliverable S.2 — Clean, Zero-Lag Attack Control in `src/dsp/pl_lpc.c`

**File:** `src/dsp/pl_lpc.c` (keep all buffers preallocated in `struct PL_Lpc`, zero audio-thread malloc/free/locks!)

### Fix 1 — Analytic Reflection-Coefficient Gain Normalization (`G_src / G_tgt`)
Add a tiny pure-C11 helper (takes `< 0.1 µs` per 128-sample block, exact Levinson-Durbin theory):
```c
/* Exact prediction-error power ratio prod(1 - k[i]^2) for an order-p all-pole filter.
 * All-pole filter 1/A(z) has RMS gain proportional to 1 / sqrt(prod(1 - k[i]^2)). */
static double lpc_pred_err_prod(const double* k, int order, double gammaMix)
{
    double prod = 1.0;
    double g2 = gammaMix * gammaMix;
    double gp = g2;
    int i;
    for (i = 1; i <= order; ++i) {
        double ki = k[i];
        /* Approximate pole-damping effect on reflection energy conservatively */
        double k2 = ki * ki * gp;
        if (k2 > 0.998) k2 = 0.998;
        prod *= (1.0 - k2);
        gp *= g2;
    }
    return (prod > 1.0e-9) ? prod : 1.0e-9;
}
```
- In `pl_lpc_synthesize()` (when `l->nnEnabled` produces `kTgt` from `kSrc = kHist[idx]`):
  - Compute `eSrc = lpc_pred_err_prod(kSrc, l->order, gkBase)` and `eTgt = lpc_pred_err_prod(kTgt, l->order, gkBase)`.
  - Analytic gain match: `l->bweGain = sqrt(eTgt / eSrc)` (because `G_src / G_tgt = sqrt(eTgt / eSrc)`!), clamped safely to `[0.15 .. 3.0]`!
  - *(Verify sign! If `kTgt` has sharper/higher-gain poles than `kSrc`, `1 - kTgt^2` is SMALLER, so `eTgt < eSrc`, so `sqrt(eTgt / eSrc) < 1.0`, which IMMEDIATELY attenuates the hotter NN filter to match `A_src`!)*
  - When `!l->nnEnabled` (classic LPC where `kTgt == kSrc`): `eTgt == eSrc` → `l->bweGain == 1.0` (unchanged!).

### Fix 2 — Same-Block Feed-Forward Unscaled Synthesis RMS (`0`-Block Delay!)
Instead of scaling `out[ch][i]` with a stale `gainCur` computed *before* filtering the current block:
1. Preallocate a small unscaled scratch buffer in `struct PL_Lpc` (`double* synBuf[2]` of size `maxBlock`, allocated in `pl_lpc_prepare()`, freed in `pl_lpc_destroy()` — zero audio-thread allocation!).
2. **Pass 1 (Filter current block into `synBuf`, measure exact unscaled `blockOutRms`):**
   - Run the existing Tracking-HPF + IIR/FIR forward filter + De-Emphasis + `bweGain` for `i = 0..nSamples-1`, writing unscaled `yout` into `l->synBuf[ch][i]` and accumulating `accOut += yout * yout` (for `ch == 0`).
   - Compute `blockOutRms = sqrt(accOut / (double)nSamples)`.
3. **Update `rmsOut` & `gainCur` BEFORE writing final `out[ch][i]` (using BOTH smooth `rmsOut` AND instantaneous `blockOutRms`!):**
   - Update smooth `l->rmsOut` (with `20 ms` EMA as before — AND fast upward snap if `blockOutRms > l->rmsOut`, e.g., `tau_rms_up = 4 ms`, `tau_rms_down = 20 ms`, so `l->rmsOut` NEVER lags behind a sudden attack burst!!).
   - Compute `rmsRefEff = fmax(rmsInRef, 1e-6)` and **two targets**:
     - `targetSmooth = rmsInRef / fmax(l->rmsOut, 1e-6)` (clamped to `[0.10 .. 3.0]`),
     - `targetInst   = rmsInRef / fmax(blockOutRms, 1e-6)` (clamped to `[0.10 .. 3.0]`),
     - Use `target = fmin(targetSmooth, targetInst)` whenever `blockOutRms > rmsInRef` (so a sudden 1-block burst is **immediately** capped by `targetInst` on the VERY SAME 2.67-ms block!).
   - **Asymmetric `gainCur` dynamics (FIXES the `onsetHoldLeft` bug!):**
     - **Downward (`target < gStart`) — ALWAYS ALLOWED, EVEN during `onsetHoldLeft` / `edgeSteep` / `!gainActive`!**
       - Whenever `blockOutRms > PL_LPC_GAIN_ACTIVE_RMS` and `rmsInRef > 0.0005` and `target < gStart`:
         - Pull `gainCur` down with **fast downward attack** (`tau_down = 5.0 ms`! And if `blockOutRms * gStart > 1.8 * rmsInRef`, immediately cap `gEnd` to at most `1.5 * targetInst` so even the very first 2.67-ms block CANNOT clip `+13 dB`!).
     - **Upward (`target > gStart`) — Keep Package S & F.1b protections intact:**
       - During `onsetHoldLeft > 0 || edgeSteep`: still NEVER boost above `1.0` (only allow gentle recovery `< 1.0 -> 1.0` with `30 ms` tau when `blockOutRms <= rmsInRef`, i.e., ONLY if the signal is actually quieter than the input, NEVER when `blockOutRms` is already loud!).
       - During steady active (`!onsetHoldLeft && !edgeSteep`): smooth upward `gTau = (coldLeft > 0) ? 0.040 : 0.100`, clamped to `[0.10 .. 3.0]`.
     - **Silence (`!gainActive`):** freeze `gainCur` as in Package S (and keep `coldLeft = 250 ms`, `onsetHoldLeft = 30 ms` for upward boost protection only!).
4. **Pass 2 (Apply smoothly ramped `gStart -> gEnd` across `nSamples`):**
   - `out[ch][i] = (float)(l->synBuf[ch][i] * gSample)` (with `isfinite` guard).
   - Because `gStart -> gEnd` ramps linearly sample-by-sample across the `128`-sample (`2.67 ms`) block, even a fast downward pull is **100 % click-free**!

### Also Check: `rmsHist` Fast Peak/Block Envelope (`pl_lpc_shared_process`)
- Check in Step 0 whether `rmsInRef` (`20 ms` EMA in `pl_lpc.c:808`) is slightly *under*-reporting on a sharp plosive `"B"` (causing over-attenuation) or slightly *lagging*!
- Notice in `pl_lpc.c:813`: `if (acc > 1.0e-5 && !(s->rmsIn > 1.0e-5)) s->rmsIn = acc;` already snaps from silence, and if we also make `s->rmsIn` rise quickly (`tau_in_up = 5 ms`, `tau_in_down = 20 ms`), `rmsInRef` accurately tracks real syllable attacks so `targetInst = rmsInRef / blockOutRms` reproduces the **exact natural attack envelope of the input** (matching the bottom & middle waveforms in Nicolas's screenshot!) without either exploding `+13 dB` OR squashing the natural attack!

---

## Tests & Verification Gate

1. **Re-run `tmp/pkg_s2_bench`** (`tmp/pkg_s2_after.txt`) on Nicolas's exact setup (`Bah Staccato Legato`, `C2`, `WSOLA`, `Nicolas` Formant Model + `Default` + `Nativ`, `Beatbox = Nicolas` & `Aus`, plus `Bah Staccato`, `Bah Legato`, `Amazing Grace`, synthetic `"Hi"`):
   - **Hard Acceptance Targets on `Nicolas Bah Staccato Legato.wav` (`WSOLA`, `C2`, `Formant Model = Nicolas`):**
     - Attack-to-steady peak overshoot on all 3 syllables: **<= `+3.5 dB`** (down from `~+13 dB`!).
     - Clip hits `|y| > 0.95`: **dropped by `>= 90 %`** (ideally `0`!).
     - Synthetic `"Hi"` (`Multi-Res 4096`, `factor = 0.5`, `PRESERVE`): first-40ms RMS ratio stays strong (`>= -2.5 dB`, no return of slow fade-in!).
2. **Add Regression Tests `S8` & `S9` to `tests/staccato_dynamics_test.c`:**
   - **S8 — Down-Pitch `C2` Staccato Attack Overshoot Guard (`WSOLA`, `Formant = Bewahren`, `Nativ` & `NN` when `NN=1`, `SUM_1_OVER_SQRT_N`):** Feed synthetic 3-syllable `Bah`-like staccato-legato burst (`165 Hz` shifted down to `65.4 Hz = C2`): assert attack peak vs steady-body peak overshoot `<= +4.0 dB` (no `+10..13 dB` burst!), `clipHits == 0`, `rt_viol == 0`!
   - **S9 — Formant Accuracy Preservation (`psola_formant` / `formant_nn`):** Confirm analytic gain normalization & fast downward attack control preserve vowel formant peaks accurately (only scales flat gain, zero spectral distortion!).
3. **Full Test & Build Gate:**
   - Targeted `ctest` (ALL PASS): `staccato_dynamics`, `package_h`, `beatbox_sep`, `formant_nn` (`NN=1`), `lpc_env`, `psola_formant`, `multires`, `package_f`, `package_e`, `package_d`, `package_c`, `midi_expressivity`, `wsola`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `state_host`, `vst3_param_probe`.
   - Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
   - `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
   - Core-only (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan (`staccato_dynamics`, `package_h`, `beatbox_sep`, `formant_nn`).
   - Update `docs/STATUS.md` and `docs/DSP_AUDIT_2026-11-26.md`.
   - Clean local commits on `feat/package-s2-lpc-attack-fix` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
