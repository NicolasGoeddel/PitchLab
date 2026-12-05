# Plan WP-93: Pitch Detection Octave Stability & Artistic Vocal-Fry Immunity

**Branch:** `feat/package-wp93-pitch-octave-stability` (branch off `main`)
**Dependencies:** WP-62 (`minHz`/`maxHz`/`resp`), WP-86 (`pl_analyse_high` up to 4 kHz), `pl_poly_engine` (`PL_POLY_OCTAVE_JUMP_SEMIS` / `onset`)
**Scope:** Eliminate sporadic octave/duodecim jumps on consonants, held vowels (both at `maxHz = 1200 Hz` and `maxHz > 1200 Hz`), quiet release tails, and artistic vocal fry added onto sung notes — via systematic ablation in `tmp/` followed by clean C11 integration in `src/analysis/pl_pitch_detect.c` and deterministic unit tests.

---

## 0. Problem & Step-0 Measured Evidence

Live vocal use and offline analysis across `datasets/Nicolas*.wav` (including newly recorded `Nicolas Vocal Fry On Off.wav`, `Nicolas German Vocal Line 1.wav`, and `Nicolas German Vocal Line 2.wav`) reveal six interacting root causes in `src/analysis/pl_pitch_detect.c`.

### Step-0 Baseline Measurements (Measured via `tmp/pitch_probe_nicolas`, `tmp/pitch_diag_runner`, `tmp/fry_vs_bass_probe`)

Settings tested: `(61..1200 Hz)` (user's live vocal settings), `(25..1200 Hz)` (default), and `(25..4000 Hz)` (`Pitch Max` raised).
Metrics: `jump0` = consecutive voiced jump `>= 8.5 st`, `jumpGap` = jump across `<= 12` unvoiced frames, `drops1-3` = 1–3 frame unvoiced dropouts mid-phrase, `out` = frames deviating `>= 8.5 st` from local 200 ms median.

#### A. New Datasets at User Settings (`minHz = 61`, `maxHz = 1200`)
| File | Duration | `jump0` | `jumpGap` | `drops1-3` | `out` | Observed Behaviour |
|---|---:|---:|---:|---:|---:|---|
| `datasets/Nicolas Vocal Fry On Off.wav` | 8.22 s | **6** | 0 | 0 | 0 | Clean 165 Hz drops to ~81 Hz (`-12 st`) on all 3 artistic vocal-fry segments |
| `datasets/Nicolas German Vocal Line 1.wav` | 10.84 s | **5** | **2** | **6** | **21** | Fry/creak dips (`168->82->160`, `148->74->149`), `winUltra` 866 Hz spike (`t=0.53s`) |
| `datasets/Nicolas German Vocal Line 2.wav` | 23.01 s | **7** | **2** | **10** | **21** | Stale `winLong` attack spikes (`352 Hz`, `100 Hz`), tail `winUltra` (`214->419 Hz`), creak (`117->63->125`) |

#### B. Existing Vocal & Whistle Datasets (`25..1200 Hz` vs `25..4000 Hz`)
| File | `25..1200` (`jump0 / jumpGap / out`) | `25..4000` (`jump0 / jumpGap / out`) | Key Mechanism |
|---|---|---|---|
| `datasets/Nicolas Amazing Grace.wav` | `0 / 0 / 0` | **`16 / 0 / 121`** | `[HIGH]` overwrites 99.8 % confident `261 Hz` with `527 Hz` (already at `maxHz = 1500`: `14 / 0 / 102`) |
| `datasets/Nicolas E4 Grace.wav` | `0 / 0 / 0` | **`54 / 0 / 159`** | `pl_update_analysis_lpf` opens 12-kHz LPF to 5 kHz → half-sample lag error `36.49` pushes `cm[36] > 0.15` → skips to `164.4 Hz` |
| `datasets/Nicolas G4 Many Overtones.wav` | `0 / 0 / 2` | **`21 / 0 / 64`** | Same LPF widening + `[HIGH]` hijack (`396 <-> 196 / 781 Hz`, starts at `maxHz = 1500`) |
| `datasets/Nicolas Bah Staccato Legato.wav` | **`2 / 0 / 6`** | `2 / 0 / 4` | Consonant attack locks `2*f0` (`557 Hz`) with `cm0=0.222, cm2=0.231`; `rising=1` snaps immediately |
| `datasets/Nicolas Bah Staccato.wav` | **`1 / 1 / 5`** | `1 / 1 / 5` | `winUltra` locks `565 Hz` for 3 frames in quiet tail (`rms=0.016`) → `octPending` snaps |
| `datasets/Nicolas Chest Voice.wav` | **`1 / 0 / 5`** | `2 / 0 / 11` | Attack starts at `138.9 Hz` (`>= 100 Hz`, so `tau0/2` skipped), snaps `+12 st` at `fr=5` |
| `datasets/Nicolas Vocal Riff.wav` | **`8 / 4 / 39`** | `10 / 4 / 67` | `oddRatio` misses at `0.051 < 0.055` (`cm2=0.003` vs `cm0=0.018`!), fast slide `octPending` flip |
| `datasets/Nicolas Vowel A (D2 to A4).wav` | **`5 / 4 / 14`** | `4 / 3 / 12` | `25 Hz` tail lock + `1200 Hz` (`3*f0`) attack snap fights `400 Hz` for 3 frames |
| `datasets/Nicolas Vowel E (D2 to A4).wav` | **`8 / 2 / 25`** | **`16 / 2 / 45`** | `winLong` (`45.4 Hz, c=0.76`) overrides `win` (`91.4 Hz, c=0.97`!), plus `380 -> 190 Hz` (no `tau0/2` `>= 100 Hz`) |
| `datasets/Nicolas Vowel O (D2 to A4).wav` | **`9 / 0 / 37`** | `14 / 0 / 47` | `cm2=0.242` misses `0.24` cliff; tail `2*f0` (`379 -> 757 Hz`) |
| `datasets/Nicolas Whistle*.wav` | *(above 1200 Hz)* | `10–11 / 0–1 / 19–49` | Whistle fade-out drops `[HIGH]` (`subRatio >= 0.08`) → falls to 12-kHz `f0/2` alias |

#### C. Spectral & CMNDF Separation: Artistic Vocal Fry vs Real Low Singing (`tmp/fry_vs_bass_probe`)
| Signal | `f0` Range | `cmndf(tau0/2)` | `H1 / H2` (`mag(f) / mag(2f)`) | `oddRatio` (`hypot(H1,H3)/H2`) |
|---|---|---|---|---|
| Real sung low vowels (`Vowel A/E/U`) | 73–101 Hz | `1.15 .. 1.80` | **`2.16 .. 34.0`** | `2.24 .. 34.4` |
| Brief creak/fry in melody (`GVL1` 2.38s, 5.79s) | 70–82 Hz | `0.34 .. 0.59` | **`0.031 .. 0.096`** | `0.043 .. 0.219` |
| Sustained artistic fry (`Vocal Fry On Off`) | 78–82 Hz (on 165 Hz) | `0.85 .. 1.04` (edges `0.35..0.55`) | **`0.15 .. 0.388`** (2 transition frames `0.425, 0.500`) | `1.12 .. 1.67` |
| Pure low Vocal Fry (`Nicolas Vocal Fry.wav`) | 49–62 Hz | `0.41 .. 0.74` | `0.044 .. 0.345` | `0.071 .. 0.730` |
| Synthetic E-Bass (`fill_ebass` in `bass_tracking_test.c`) | 31–98 Hz | `> 0.6` | `0.41 .. 0.76` | `0.82 .. 1.05` |

---

## 1. Strict Guardrails & Regression Invariants

- **No new host parameters** in this package (keep 59 host parameters; `src/core/pl_params.{c,h}`, `docs/PARAMETERS.md`, and `tests/baseline/params_golden.txt` stay untouched).
- **Pure C11 in `src/analysis/` and `src/dsp/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero `malloc`/`calloc`/`free`, zero locks, zero logging, zero file I/O in `pl_pitch_detect_process()` or any helper called from it. Note: `pl_goertzel_mag()` is already allocation-free and small (`O(W)`).
- **No `-march=native`, no `-ffast-math`.**
- **Do NOT touch `third_party/`, `datasets/`, `tests/baseline/*`, or Xvfb displays `:99..:106`.**
- **All existing `ctest -L core` tests MUST PASS** with unmodified thresholds, especially:
  - `detection` (`D1..D5`: sawtooth/sine `< 1 %` octave error, `220 -> 440 Hz` convergence `< 100 ms`)
  - `deep_pitch` (`V1..V5`: `30/40/55/80 Hz` sines `±10 ct`, `110 -> 40 Hz` convergence `<= 150 ms`)
  - `bass_tracking` (`BT1..BT8`: 5-string E-Bass `B0/E1/A1` weak fundamental, legato `B0->E1->A1->E1`)
  - `high_pitch` (`HP1..HP6`: `1350..3950 Hz`, `C6->C5` & `G2->breath->C6` at `maxHz = 2638/4000`)
  - `package_d`, `package_e`, `midi_out2`, `reference`, `reference_mode`, `offline_render`, `instance_render`, `analysis_load`, `p7_lifecycle`
- **No `git push`.** Commit locally on `feat/package-wp93-pitch-octave-stability` only.

---

## 2. Step-1 Ablation Benchmark Harness (`tmp/wp93_ablate.c`)

Before modifying `src/analysis/pl_pitch_detect.c`, build a single fast benchmark harness in `tmp/wp93_ablate.c` (compiling an experimental copy `tmp/pl_pitch_detect_exp.c` + `tools/pl_wav.c` + `build-core/libpl_fft.a`) so every proposed Track (A–F) can be toggled via `#define` flags, measured individually AND in combination, and checked against BOTH real datasets and synthetic edge cases in `< 2 s`.

The harness MUST measure and print:
1. **User Vocal Suite (`61..1200 Hz`):**
   - `Vocal Fry On Off.wav`: fraction of voiced frames holding the sung pitch (`130..200 Hz`) vs dropping to fry (`< 115 Hz`), while also verifying `Vocal Fry.wav` (pure fry) and `Slide from Vocal Fry to Head Voice.wav` still track sensibly.
   - `German Vocal Line 1.wav`, `German Vocal Line 2.wav`: `jump0`, `jumpGap`, `drops1-3`, `out`, `voiced%`.
   - `Bah Legato.wav`, `Bah Staccato Legato.wav`, `Bah Staccato.wav`, `Chest Voice.wav`, `Amazing Grace.wav`, `E4 Grace.wav`, `G4 Many Overtones.wav`, `Head Voice.wav`, `Melisma.wav`, `Vocal Riff.wav`, `Vowel A/E/I/O/U (D2 to A4).wav`.
2. **High-Pitch Vocal & Whistle Suite (`25..4000 Hz`):**
   - `Amazing Grace.wav`, `E4 Grace.wav`, `G4 Many Overtones.wav`, `Vowel E/I/O` (must NOT regress vs `1200 Hz`!).
   - `Whistle.wav`, `Whistle Glide.wav`, `Whistle Fast Riff.wav`.
3. **Synthetic Regression Checks inside the harness (or run real `ctest` targets):**
   - `220 -> 440 Hz` and `440 -> 220 Hz` convergence time (`< 100 ms`).
   - `110 -> 40 Hz` sine convergence (`<= 150 ms`).
   - Synthetic E-Bass (`fill_ebass` at `B0=30.87`, `E1=41.2`, `A1=55`, plus `A2 -> A1` legato step) -> 0 octave-up locks.
   - Synthetic `C6` (`1046.5 Hz`) & `G2 -> breath -> C6` at `maxHz = 2638 / 4000`.

---

## 3. Solution Tracks to Prototype & Evaluate (A–F)

Each Track targets a specific, verified defect. Prototype and ablate each Track cleanly with `#ifdef WP93_TRACK_X` in `tmp/pl_pitch_detect_exp.c`.

### Track A — Decouple 12-kHz Pre-Filter & Protect Clean Vocals from `[HIGH]` Takeover (`maxHz > 1200 Hz`)
1. **Cap 12-kHz Pre-LPF at `PL_F_MAX_HZ` (`1200 Hz`):**
   - In `pl_pitch_detect_process()` / `pl_update_analysis_lpf()`, pass `fminf(curMax, (float)PL_F_MAX_HZ)` to `pl_update_analysis_lpf()`.
   - Rationale: The 12-kHz path never detects above `1200 Hz`; widening its LPF to `5040 Hz` only admits `2.6–5 kHz` harmonics that amplify half-sample discretization errors (`330 Hz` = `36.49` samples @ 12 kHz → `cm[36] > 0.15` → skips to `164.4 Hz`). At `maxHz <= 1200`, this is **100 % bit-identical**.
2. **Guard `[HIGH]` Takeover on Confident 12-kHz Vocals:**
   - In the `else if (f0H > cand * 1.80)` branch (`pl_analyse_frame`), only allow `[HIGH]` to overwrite an already-voiced 12-kHz candidate when **either**:
     - `subRatio < 0.025 && cH >= 0.90` (genuine missing-subharmonic whistle alias like `C6 -> C5` where energy below `0.72 * f0H` is truly near zero), **OR**
     - `confidence < 0.90 && subRatio < 0.06 && cH >= 0.88` (do NOT overwrite a `0.95..0.998` confident `261 Hz` vowel with `527 Hz`!).
   - Also test **Whistle-tail continuity**: when `d->stableValid && d->stableF0 > PL_F_MAX_HZ * 0.95` and `f0H` is near `d->stableF0` (`|12 * log2(f0H / d->stableF0)| < 3.0`) with `cH >= 0.78 && subRatio < 0.18`, keep `[HIGH]` active instead of abruptly falling back to `S` (`f0/2` alias) during whistle fade-outs, while still respecting `rH >= 0.08 * d->rmsSlow` and `rmsGate`.

### Track B — Smooth & Bidirectional Octave Verification in `pl_analyse_window`
Replace hard cliffs in `pl_analyse_window` (`src/analysis/pl_pitch_detect.c` lines 919–1006) with continuous / symmetric evidence:
1. **B1 — Extend `tau0 / 2` Check Above `100 Hz` + Spectral Fundamental Check:**
   - Remove the arbitrary `(fsDec / tau0) < 100.0` restriction; run `tauH = tau0 / 2` search for **all** `tau0 >= 2 * tauMin` (guarded by `fH <= hiHz`).
   - Keep the existing clean-valley condition (`cmH < thr * 1.5 && cmH < 0.25 && !(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH) && cmH <= cm0Cur * 2.5`) — test whether widening `cmH` slightly when `nearPrevHalf` (when `prevF0` is within `4.5 st` of `fH`, e.g. `cmH < 0.35 && cmH <= cm0Cur * 3.0`) recovers half-sample drops like `380 -> 190 Hz` in `Vowel E` and `330 -> 164 Hz`.
   - **Spectral anti-subharmonic guard (`H1/H2` & `oddRatio`):** When `tauH` is a local minimum with `cmH < 0.55`, measure `mag1 = pl_goertzel_mag(..., fLow)`, `mag2 = pl_goertzel_mag(..., 2*fLow)`, `mag3 = pl_goertzel_mag(..., 3*fLow)` (`oddR = hypot(mag1, mag3) / (mag2 + 1e-12)`, `h1h2 = mag1 / (mag2 + 1e-12)`). If `oddR < 0.22` (or `h1h2 < 0.12 && oddR < 0.30`), `fLow` has almost no fundamental/3rd harmonic (typical of brief vocal creak `GVL1` and `45 Hz` false locks in `Vowel E`, whereas `BT1` E-Bass has `oddR > 0.80` and `cmH > 0.60`!), so switch `tau0 = tauH`.
2. **B2 — Smooth `2 * tau0` (`odd` Check) Thresholds:**
   - Remove the hard `0.055` / `0.24` / `thr` cliffs:
     - **Clean-2tau0 override:** If `cm2 < 0.5 * cm0Cur && cm2 < 0.08` and `oddRatio >= 0.025` (still 25× above pure raster-alias noise `~0.001`!), switch to `tau2` (fixes `Vocal Riff fr=2114` where `cm2 = 0.003` vs `cm0 = 0.018` failed at `oddRatio = 0.051`).
     - **Near-previous continuity:** When `nearPrev` is true (`prevF0` near `fHalf`), relax `cm2` bound to `cm2 < 0.30 && cm2 < cm0Cur * 1.75` with `oddRatio >= 0.035`.
     - **Unthresholded attack recovery (`!nearPrev`):** When `cm0Cur >= thr` (so `tau0` was only the global min during a consonant/attack transient like `Bah Staccato Legato fr=491` with `cm0=0.222, cm2=0.231`), allow switching to `tau2` if `cm2 <= cm0Cur * 1.25 && oddRatio >= 0.15`.

### Track C — Short vs Long Window Arbitration (`win` vs `winLong`)
1. **Never Throw Away a High-Confidence `55..100 Hz` Short Candidate for a Weak `winLong`:**
   - Currently (`lines 1356–1382`), if `shortOK && f0S < 100.0`, `else if (longOK)` unconditionally picks `f0L` (causing `Vowel E fr=129..131` to replace `91.4 Hz @ c=0.970` with `45.4 Hz @ c=0.761`).
   - Fix: When `shortOK` is true (even for `55..100 Hz`), prefer `f0S` unless `longOK && f0L < f0S * 0.65 && cL > cS + 0.035` (or `cS < 0.85 && cL > cS + 0.02`). And if `f0L` is ~`0.5 * f0S` (`ratio ~ 2.0`), verify `H1(f0L) / H2(f0S) >= 0.25` before letting `winLong` halve `f0S`!
2. **Prevent Stale-Buffer `winLong` Onsets (`GVL2 fr=3451, 3782`):**
   - When `!shortOK`, do NOT let `winLong` report a frequency `>= PL_LOW_SPLIT_HZ` (`>= 100 Hz`) on a rising/unvoiced transition if `rmsShort < 0.35 * rmsLong` or `rmsShort < 2.0 * rmsGate` (that energy is 43–85 ms stale from a syllable that already ended!). Keep `winLong` for `< PL_LOW_SPLIT_HZ` (`< 100 Hz`) and sustained tones.

### Track D — Dropout Grace Period & Soft Attack Confirmation (Consonant Immunity)
Replace binary `prevVoiced` amnesia with a short-gap counter `unvoicedRun`:
1. **D1 — Grace Period for Short Unvoiced Dropouts (`1..6 frames`, ~32 ms):**
   - Maintain `d->unvoicedRun` (increment on `!voiced`, reset to `0` on `voiced`).
   - Only perform a full phrase-reset (`stableValid = 0`, `medCount = 0`, `octPending = 0`, `onset = 1`) when `d->unvoicedRun >= 6` (or `>= 5..8`, ablate best value against `drops1-3` and `D3`/`BT2`) — NOT on a 1–3 frame consonant/breath dip!
   - When `1 <= unvoicedRun < graceFrames`, keep `stableValid`, `stableF0`, `medHist`, and `prevF0Hint` alive, and set `onset = 0` so `pl_poly_engine` does NOT bypass its octave guard!
2. **D2 — Marginal Attack Confirmation (`rising` after real pause):**
   - When a genuine pause ends (`unvoicedRun >= graceFrames`) and the first voiced frame has marginal confidence (`confidence < 0.84`) or sits near `tauMin` (`f0 >= 0.8 * hi`), test requiring **1 confirmation frame** (`attackPending`: hold `voiced = 0` for 5.3 ms until frame 2 agrees within `±4 st` OR `confidence >= 0.85`). Verify `D3`, `BT1`, `attack_test` / `staccato_dynamics` latencies stay within gate!

### Track E — Restrict `winUltra` (`16 ms`) & Harden `octPending` / `medHist`
1. **E1 — Restrict `winUltra` to Loud Active Glides:**
   - Change `rmsShort >= 2.0 * d->rmsGate` (`line 1299`) to `rmsShort >= 6.0 * d->rmsGate && (d->rmsSlow <= 0.0 || rmsShort >= 0.35 * d->rmsSlow)` so `winUltra` never fires on `-48 dBFS` release tails (`Bah Staccato fr=395`, `GVL2 fr=3638`).
   - Test raising `gateEff` from `gateVal - 0.12` (`0.58`) to `gateVal - 0.04` (or `gateVal`), and disallow `winUltra` from proposing an upward jump `> 7.0 st` over `stableF0` when `short` wasn't an `uncleanOctJump` (prevents `GVL1 fr=76` `866 Hz` spike).
2. **E2 — Harden `octPending` & Cover Harmonic Multiples (`2×, 3×, 4×`):**
   - Extend jump detection beyond `950..1450 cents`: detect any harmonic-multiple jump (`|cents| > 850` when ratio is near `2, 3, 4` or `1/2, 1/3, 1/4` within `±20 %`, or broadly `|cents| > 950` for mid-phrase continuity unless `pluckOnset`).
   - Test requiring `4` or `5` consecutive frames (`21–27 ms`, vs `3` = `16 ms`) before confirming an unrequested mid-phrase octave flip (`octPending`), and verify `D3` (`220->440 Hz < 100 ms`) and `V2` (`110->40 Hz <= 150 ms`) remain comfortably passing.

### Track F — Artistic Vocal-Fry-Aware Mid-Phrase Octave-Down Guard (`Vocal Fry On Off`)
- **Mechanism:** When `d->stableValid` is true (active phrase, no silence pause and no strong RMS pluck `rmsRatio < 1.5`) and `cand` jumps `~1 octave down` (`-1450 < cents < -950`, i.e. `cand ~ 0.5 * stableF0`), compute `magH1 = pl_goertzel_mag(ws, d->win, d->fsDec, cand)` and `magH2 = pl_goertzel_mag(ws, d->win, d->fsDec, 2.0 * cand)` (using `work` long window when `cand < 100 Hz` or `ws` when `>= 100 Hz` — actually `ws` 42.7 ms has ~3.5 periods even at `80 Hz`, or use `work` for `< 100 Hz` for sharper frequency resolution!).
- **Decision rule to ablate:**
  - If `magH1 / (magH2 + 1e-12) < fryRatioThr` (ablate `fryRatioThr` in `{0.42, 0.45, 0.48, 0.52}`, noting `Vocal Fry On Off` max is `0.388` in steady fry and `0.500` on 1 edge frame, while real low vowels `A/E/U` are `2.16..34.0`), classify the downward octave as **artistic vocal fry / period-doubling on top of `2 * cand`**:
    - Keep `cand *= 2.0`, reset `d->octPending = 0` (do NOT accumulate toward an octave-down snap!).
  - **Safety check:** Test BOTH:
    1. Real vocal `165 -> 82 Hz` octave step (`H1/H2 > 2.0`) → switches normally.
    2. `V2` (`110 -> 40 Hz` sine) → `H1/H2 >> 10` → switches normally.
    3. `BT2` E-Bass & synthetic `A2 (110 Hz) -> A1 (55 Hz)` E-Bass step (`fill_ebass` has `a1/a2 = 0.41..0.76`) → check whether `H1/H2 < 0.45` (or restricting fry guard to `cand >= 60 Hz` or `cmHalf < 1.15`) leaves E-Bass `A2 -> A1` completely intact! (Note: in `Vocal Fry On Off`, `cmHalf` is `0.35..1.04`, and `cand` is `~80 Hz >= 60 Hz`; in real `Vowel A/E/U` `cmHalf` is `1.15..1.80`, and in `fill_ebass` `H1/H2` rises past `0.45` within 30 ms!).

---

## 4. Implementation & Verification Workflow

1. **Step 1 — Harness & Baseline (`tmp/`):**
   - Write `tmp/wp93_ablate.c` + `tmp/pl_pitch_detect_exp.c` (copy of `src/analysis/pl_pitch_detect.c` with `#ifdef WP93_TRACK_*` switches).
   - Run baseline (`all tracks OFF`) and save exact numbers.
2. **Step 2 — Individual & Cumulative Ablation (`tmp/`):**
   - Measure each Track `A`, `B`, `C`, `D`, `E`, `F` individually and then combined (`A+B+C+D+E+F`), checking both real datasets and synthetic invariants (`D1..D5`, `V1..V5`, `BT1..BT8`, `HP1..HP6`).
   - Tune any soft threshold **only** if supported by a clear physical gap (never overfit to a single file). If any Track introduces a trade-off (e.g., latency vs attack stability, or E-Bass vs low vocal fry), document the exact numbers in the report.
3. **Step 3 — Integration into `src/analysis/pl_pitch_detect.c`:**
   - Apply the winning clean C11 implementation to `src/analysis/pl_pitch_detect.c` (and `pl_poly_engine.c` only if needed and justified by Step-2 measurements).
   - Keep code clean, well-commented (explaining the acoustic *why*), and free of duplication.
4. **Step 4 — Deterministic Unit Tests (`tests/`):**
   - Add deterministic tests in `tests/detection_test.c` (or a new `tests/pitch_octave_stability_test.c` wired in `tests/CMakeLists.txt` with label `core`, zero `datasets/` dependency) covering:
     - `OS1`: Held `E4 = 330 Hz` & `C4 = 261.6 Hz` with rich harmonics at `pitchMaxHz = 4000 Hz` (0 octave jumps)
     - `OS2`: Consonant transient + 1–2 frame unvoiced dropout mid-phrase (0 octave glitches, `onset` stays `0`)
     - `OS3`: H2-dominant vowel (`oddRatio ~ 0.045`, `cm2 << cm0`) stays on `f0`, not `2*f0`
     - `OS4`: Artistic vocal fry (period-2 amplitude/pulse modulation on `165 Hz` carrier with `H1/H2 ~ 0.30`) holds `165 Hz`, while a true `165 -> 82.5 Hz` vowel step (`H1/H2 > 1.5`) still tracks down to `82.5 Hz`
     - `OS5`: RT-Guard (`0` audio-thread allocations/locks).
5. **Step 5 — Full Verification:**
   - `cmake -S . -B build-core -DPL_WITH_JUCE=OFF && cmake --build build-core --parallel && ctest --test-dir build-core --output-on-failure`
   - `make test` (note known pre-existing failures only: `psync_mod`, `psola_shift`, `psola_mix`, `package_e`; zero new failures, `offline_render` and `instance_render` 100 % pass!)
   - `./scripts/ci.sh --fast` (ASan + TSan clean)
   - Re-run `tmp/wp93_ablate` against the final compiled `build-core/libpl_analysis.a` and include the full before/after table in the final report.
   - Do NOT merge or push; leave everything cleanly committed on `feat/package-wp93-pitch-octave-stability`.
