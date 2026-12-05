# Plan WP-93b: Vocal-Fry Subharmonic Rescue, Pitch-Min Consistency & Attack Confirmation

**Branch:** `feat/package-wp93-pitch-octave-stability` (continue on top of `026ca6a`)
**Dependencies:** WP-93 (`026ca6a`), `tests/pitch_octave_stability_test.c`
**Scope:** Fix the four remaining causes of Vocal-Fry octave/double-octave drops and `Pitch Min` unvoiced dropouts observed on `Nicolas Vocal Fry On Off 2.wav`, `Nicolas Vocal Fry On Off 3.wav`, `Nicolas Vocal Fry on attacks.wav`, and live `Min = 40 Hz` / `61 Hz` usage.

---

## 0. Step-0 Diagnosis on `026ca6a` (Measured on New Datasets)

Probed `src/analysis/pl_pitch_detect.c` (`026ca6a`) against the 3 new recordings at `40..1200 Hz` and `61..1200 Hz`:

| File | `40..1200` (`jump0 / jumpGap / drops1-3 / out`) | `61..1200` (`jump0 / jumpGap / drops1-3 / out`) | Primary Failure Mechanism |
|---|---|---|---|
| `datasets/Nicolas Vocal Fry On Off 2.wav` | `4 / 3 / 8 / 11` | `3 / 2 / 6 / 10` | At `min=61`: 117 Hz drops to ~58 Hz (`< 61 Hz`) → **12 frames `unvoiced`**, wipes `stableValid`, snaps to `68 Hz` (`H1/H2=0.336`) |
| `datasets/Nicolas Vocal Fry On Off 3.wav` | `8 / 1 / 10 / 41` | `7 / 1 / 8 / 40` | Post-pause `470.7 Hz` spike (`rising` unconfirmed), `307 -> 77.9 Hz` (`-23.8 st`), and 10-frame loud fry-onset noise (`rms=0.15`) wipes `stableValid` → `69 Hz` (`H1/H2=0.10..0.12`) |
| `datasets/Nicolas Vocal Fry on attacks.wav` | `6 / 1 / 8 / 15` | `3 / 1 / 5 / 11` | `169 -> 54.8 Hz` (`-19.5 st`, period-3 skipped by `cand >= 60` & `-1450..-950 ct`), `101 -> 48.8 Hz` (`< 60`), and post-pause fry attack `82.8 Hz` (`H1/H2=0.001..0.072`) |

### Root Causes in `026ca6a`
1. **`Pitch Min` kills fry-modulated fundamentals to `unvoiced` (`110 Hz + fry` at `Pitch Min = 61 Hz`):**
   `pl_analyse_window` searches down to `25 Hz`, picks the fry subharmonic `55..59 Hz`, and `pl_analyse_frame` (`cand < lo`) rejects the whole frame as `voiced = 0` *before* checking if `2*cand` (`110..118 Hz`) is inside `[lo, hi]`.
2. **Mid-phrase Fry guard (`026ca6a`) is restricted to `cand >= 60 Hz` and `-1` octave only:**
   Live period-3 (`54.8 Hz` on `169 Hz`) and period-4 (`~41 Hz` on `165 Hz` at `Min = 40 Hz`) drops bypass the guard completely and overwrite `stableF0`.
3. **Stateless / Post-pause Fry & Loud Fry-Onset Noise (`stableValid == 0`):**
   - `unvoicedRun >= 6` (`32 ms`) wipes `stableValid` even when `rmsShort` is still loud (`0.13..0.22`) during a brief aperiodic fry-onset burst (`VFOO2`, `VFOO3`, `VFAttack`).
   - When fry starts right on a note attack (`VFAttack 3.50s` at `82.8 Hz`, `VFOO3 3.57s` at `69.1 Hz`), `H1/H2` is `0.001..0.345` (vs `2.16..34.0` for real low sung vowels `A/E/U` and `0.41..0.76` with `oddRatio >= 0.82` for synthetic E-Bass `BT1..BT8`), yet no check promotes it when `stableValid == 0`.
4. **Missing marginal attack confirmation (`Track D2`):**
   Frame 1 out of silence/pause still snaps immediately even at marginal confidence (`0.72..0.77`), causing `470.7 Hz` (`VFOO3`) and `~330 Hz` (`E4` in live screenshot) spikes.

---

## 1. Strict Guardrails (Same as WP-93)
- Zero new host parameters (`pl_params`, `PARAMETERS.md`, `params_golden.txt` untouched).
- Pure C11, zero audio-thread allocations/locks/logs, RT-guard clean.
- No `-march=native` / `-ffast-math`, do NOT touch `datasets/`, `third_party/`, `tests/baseline/*`, Xvfb `:99..:106`.
- All existing `ctest -L core` tests MUST PASS unchanged (especially `detection`, `deep_pitch`, `bass_tracking` `BT1..BT8`, `high_pitch`, `package_d`, `pitch_octave_stability`, `offline_render`, `instance_render`).
- Note: Use `d->work` (`winLong = 1024`) instead of `ws` (`win = 512`) inside `pl_goertzel_mag` when evaluating frequencies `< 100 Hz` so `40..90 Hz` bins are cleanly resolved (still zero allocations, `O(1024)`).

---

## 2. Solution Tracks to Ablate in `tmp/wp93_ablate.c` (G–J)

Extend `tmp/wp93_ablate.c` to include `Vocal Fry On Off 2.wav`, `Vocal Fry On Off 3.wav`, `Vocal Fry on attacks.wav` (both `40..1200` and `61..1200`), plus synthetic `50 Hz` sine/sawtooth at `minHz = 61` (must stay `unvoiced`!) and `110 Hz + period-2 fry` at `minHz = 61` (must track `110 Hz`, 0 `unvoiced`!).

### Track G — `Pitch Min` Subharmonic Rescue (fixes `110 Hz + fry -> unvoiced` at `minHz = 61`)
When `voiced == 1` and `cand < lo`:
- Check `m in {2, 3, 4}` where `lo <= cand * m <= hi`:
  - Compute `magF1 = pl_goertzel_mag(d->work, d->winLong, d->fsDec, cand)` and `magFm = pl_goertzel_mag(d->work, d->winLong, d->fsDec, cand * m)`.
  - Rescue `cand = cand * m` (and re-evaluate `confidence` from `cmndf` around `tau0 / m` if needed) when:
    - `magF1 / (magFm + 1e-12) < 0.42` (subharmonic fry where `m * cand` dominates — e.g. `55 Hz` fry on `110 Hz`), **OR**
    - `d->stableValid && fabs(12.0 * pl_log2((cand * m) / d->stableF0)) < 4.5` and `d->cmndf[(int)(d->fsDec / (cand * m) + 0.5)] < 0.40`.
- Verify a genuine `50 Hz` sine or sawtooth (`H1/H2 = 2.0`) at `minHz = 61` still stays `unvoiced` (`voiced = 0`), while `VFOO2` (`t=2.54..2.61s`) no longer drops to 12 `unvoiced` frames!

### Track H — Extend Mid-Phrase Fry Guard to `25..120 Hz` & `-1 / -2 / -3` Octaves (`-24..-9.5 st`)
In the `if (d->stableValid)` Fry guard (`pl_analyse_frame`):
- Remove `cand >= 60.0`; instead allow `cand >= PL_F_MIN_HZ * 0.9`.
- Check harmonic divisors `m in {2, 3, 4}` where `ratio = d->stableF0 / cand` is near `m` (same `[1.9..2.1]`, `[2.7..3.3]`, `[3.6..4.4]` bands as `octPending`, or `[-1450..-950]` / `[-2100..-1700]` / `[-2600..-2200]` cents).
- Measure `magF1` (`cand`) vs `magFm` (`m * cand`) using `d->work, d->winLong` when `cand < 100.0` (else `ws, d->win`).
- Ablate threshold `0.42..0.52` (remember `VFOO` transition edges hit `0.425..0.500`, `VFOO2` hits `0.38..0.43`, while real low vocals are `>= 2.16` and `V2` 40 Hz sine is `inf`; check `E-Bass A2->A1` stays passing!). If `magF1 / (magFm + 1e-12) < thrFry` (and `rmsRatioFry < 1.5`), restore `cand *= (double)m` and reset `d->octPending = 0`.

### Track I — Loud-Gap Continuity & Stateless Low-Frequency Fry Attack Guard
1. **I1 (Loud-Gap Grace):** In `pl_analyse_frame`, when `!voiced` (`unvoicedRun` increments), do NOT reset `stableValid` after 6 frames if the signal is still loud (`rmsShort >= 0.25 * d->rmsSlow` and `rmsShort >= 4.0 * d->rmsGate`): allow a longer grace window (ablate `unvoicedRun < 24..32`, i.e., `~130–170 ms`) for loud fry-onset turbulence (`VFOO2`, `VFOO3 3.52..3.57s`, `VFAttack 3.46..3.50s`), while keeping `unvoicedRun < 6` (`32 ms`) for true quiet pauses/silence!
2. **I2 (Stateless Low-`f0` Fry Promotion on Attack/Hold `< 105 Hz`):**
   Even when `stableValid == 0` (fresh attack in `VFAttack 3.50s`, `VFOO3 3.57s`, `VFOO2 2.61s`), if `cand < 105.0` and `2.0 * cand <= hi`:
   - Measure `H1(cand)`, `H2(2*cand)`, `H3(3*cand)` on `d->work, d->winLong`.
   - Compute `h1h2 = H1 / (H2 + 1e-12)` and `oddR = hypot(H1, H3) / (H2 + 1e-12)`.
   - Notice our measurements:
     - `VFOO3 3.57s`: `h1h2 = 0.09..0.125`, `oddR = 0.28..0.32`
     - `VFAttack 3.50s`: `h1h2 = 0.001..0.072`, `oddR = 0.006..0.15`
     - `VFAttack 5.51s`: `h1h2 = 0.012..0.27`
     - `BT1..BT8` E-Bass (`fill_ebass`): `h1h2 >= 0.41`, `oddR >= 0.82`
     - Real low vowels (`Vowel A/E/U` 73–101 Hz): `h1h2 >= 2.16`
   - Ablate condition: `if (h1h2 < 0.35 && oddR < 0.72)` (and check `3*cand` too if `cand < 65` and `H3 > H2`), promote `cand` to `2 * cand` (or `3 * cand`)! Verify `Pure Vocal Fry.wav` behavior vs `VFAttack` / `VFOO2` / `VFOO3` and ensure `BT1..BT8`, `V1..V5`, `D1..D5` stay 100 % green.

### Track J — Marginal Attack Confirmation (`Track D2`, fixes `E4` & `470.7 Hz` post-pause spikes)
- When `rising == 1` (fresh phrase after pause) and `confidence < 0.84` (or `cand > 400.0 && confidence < 0.88`), hold `voiced = 0` for 1 frame (`attackPending = 1`, storing `attackPendingF0`) without resetting `unvoicedRun` to 0 yet, and emit `voiced = 1` on the next frame once `confidence >= 0.84` OR `|12 * log2(cand / attackPendingF0)| < 4.0`.
- Verify `D3`, `BT1..BT2`, `package_d` (`<= 80 ms`), and `attack_test` stay green!

---

## 3. Execution & Verification
1. Ablate `G`, `H`, `I1`, `I2`, `J` individually and combined in `tmp/wp93_ablate.c` (printing full table across ALL old + new datasets at `40..1200`, `61..1200`, `25..1200`, `25..4000`, plus all synthetic checks including `50 Hz` below `minHz=61` and `110 Hz + fry` at `minHz=61`).
2. Integrate the winning combination cleanly into `src/analysis/pl_pitch_detect.c`.
3. Add deterministic unit tests in `tests/pitch_octave_stability_test.c` (`OS6`: `110 Hz + period-2 fry` at `minHz = 61` holds `110 Hz` without `unvoiced`, while clean `50 Hz` sawtooth stays `unvoiced`; `OS7`: `165 Hz` + period-3/period-4 fry at `minHz = 40` holds `165 Hz`; `OS8`: attack fry & post-pause marginal spike).
4. Run `build-core`, `make test`, ASan/TSan, and final `tmp/wp93_ablate` against `build-core/libpl_analysis.a`. Commit locally on `feat/package-wp93-pitch-octave-stability` (no `git push`).
