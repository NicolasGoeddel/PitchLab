# PLAN — Cepstrum LPC Flutter, Low-Band Crackle & 1-Block Delay Alignment Fix

**Trigger:** Audible low-frequency flutter / crackle (`< 2 kHz` inter-harmonic noise floor elevation + sub-fundamental rumble) in all LPC-backed pitch engines (PSOLA, WSOLA, Pitch-Sync FFT, Multi-Res FFT), even in Free mode at `0 st` offset, most severe on 4th-octave vocals (`C#4–D4` and `G#4–A4`, reproduced on `datasets/Nicolas Vocal 4. octave long note.wav`).  
**Goal:** Eliminate the self-sustaining `Cepstrum LPC` oscillation, window-leakage `f0` misfires, `450 Hz` cutoff cliff, and 1-block (`128`-sample) analysis/synthesis timestamp offset with **0 samples extra latency**, **0 % extra steady-state CPU**, **0 new parameters**, and **100 % bit-identical** preservation of Classic LPC, Formant-NN, Phase Vocoder, and all `tests/baseline/*` Golden files.  
**Estimated Effort:** S–M · **Regression Risk:** Low (all changes strictly scoped to the `Cepstrum LPC` path + `PL_LpcShared` detector `f0` forwarding; verified in `tmp/ceps_fix_bench/` across 9 existing regression suites + 8 real WAVs + G3–G5 synthetic sweep).

---

## 0. Root Cause Summary & Pre-Verified Measurement Evidence

Measurements on `datasets/Nicolas Vocal 4. octave long note.wav` (48 kHz, mono) and synthetic harmonic vowels (`G3..G5`) isolated four interacting defects exclusively in the `Cepstrum LPC` path (`src/dsp/pl_lpc.c`):

1. **Low-bin sidelobe misfire in `lpc_ceps_refine_acf()` (`pl_lpc.c:385-405`):**
   - `Cepstrum LPC` ignores PitchLab's pitch detector (`eng->detF0` / `eng->detVoiced`) and scans `rawMag[k]` from 60 Hz upward for the very first local peak `>= 0.04 * rawMagMax`.
   - Both the 2048-sample analysis window (`hamming`) and the 1024-sample short windows (`hammingShort0`/`hammingShortLA`) have a `0.08` Hamming edge pedestal. The resulting spectral leakage sidelobes at `70–120 Hz` are amplified by ~`+25 dB` when `invPreH[k]` undoes the 50 Hz pre-emphasis, causing `bFirst` to falsely trigger at bins `3–5` (`70–117 Hz`) instead of the true vocal fundamental (`D4 ≈ 300 Hz`, `G#4–A4 ≈ 415–440 Hz`).
   - On held `D4` (`4.5–6.5 s`), `bFirst` flipped **604 times in 750 blocks (80.5%)** between `117 Hz` and `305 Hz`.
2. **Hard `450 Hz` cutoff cliff (`PL_LPC_CEPS_MAX_F0_HZ = 450.0f`, `pl_lpc.c:194,402`):**
   - Above `450 Hz` (`A4–A#4` and higher), `f0Est` drops discontinuously to `0.0f`, snapping `peakWin` from `10` bins down to `3` and `lifterLen` from `81` up to `256` — collapsing the cepstral envelope into deep inter-harmonic valleys.
3. **Self-sustaining `LONG ↔ SHORT` window & `1.5 ms` fast-smoothing limit cycle (`pl_lpc.c:899-930, 1170-1183`):**
   - Switching from 2048-sample (`LONG`) to 1024-sample (`SHORT`) doubles mainlobe width, creating a `~2.5–3.0 dB` static bias between `envNewDb` and `envCurDb` even on stationary tones.
   - Without hysteresis or re-anchoring on `SHORT → LONG`, every return to `LONG` spikes `lastErrDb` above `PL_LPC_CEPS_ERR_LO_DB = 1.4 dB`, immediately bouncing back to `SHORT` and collapsing smoothing `tauMs` from `30 ms` to `1.5 ms` (`max|da| = 0.16..0.44` vs `0.0001` when clean).
   - Even with fixed external `f0 = 370 Hz` (`F#4`), the `0.08` pedestal on the long Hamming window beats against the `128`-sample (`375 Hz`) hop at `5 Hz`, inflating `max|da|` by **490×** (`0.078` vs `0.00016` with a zero-pedestal Hann long window).
4. **1-block (`nSamples = 128`) timestamp offset in `pl_lpc_synthesize()` (`pl_lpc.c:2971, 3008`):**
   - `pl_lpc_shared_process()` / `pl_lpc_analyze()` stores `aCur` at `histTime = t0`, whitens `[t0 .. t0 + nSamples - 1]`, and then increments `tAbs += nSamples`.
   - `pl_lpc_synthesize()` computes `tAna = tAbs - delay = (t0 + nSamples) - delay`, reading synthesis coefficients **one full block (`2.67 ms`) too early**. At `0 st` offset, any block-to-block jump in `A(z)` therefore pairs `1/A_{m+1}` against an `A_m` residual for 128 samples, injecting audible sub-2 kHz crackle even when the pitch motor is in unity bypass (`passMix = 1.0`).

### Pre-Verified Benchmark Results (`tmp/ceps_fix_bench/`)

| Test Case (48 kHz, Cepstrum LPC) | Baseline (`main`) | Proposed Fix (`exp4`) | Delta |
|---|---|---|---|
| `Nicolas Vocal 4. octave` — **D4 (0 st)** `<2 kHz HNR` | `23.5 dB` | **`36.4 dB`** (= dry) | **+12.9 dB** |
| `Nicolas Vocal 4. octave` — **D4 (0 st)** `<220 Hz` rumble | `-26.1 dB` | **`-40.7 dB`** (= dry) | **−14.6 dB** |
| `Nicolas Vocal 4. octave` — **A4 (0 st)** `<2 kHz HNR` | `20.9 dB` | **`40.9 dB`** (= dry) | **+20.0 dB** |
| `Nicolas Vocal 4. octave` — **A4 (0 st)** Lookahead ON HNR | `17.7 dB` | **`40.8 dB`** (= dry) | **+23.1 dB** |
| `Nicolas Vocal 4. octave` — **PSOLA −3 st** D4 / A4 HNR | `15.5 / 19.3 dB` | **`29.2 / 28.1 dB`** | **+13.7 / +8.8 dB** |
| `Nicolas Vocal 4. octave` — **WSOLA +3 st** D4 / A4 HNR | `23.2 / 23.2 dB` | **`37.7 / 38.9 dB`** | **+14.5 / +15.7 dB** |
| Synth vowel sweep `G3..G5` min HNR (**0 st** / **WSOLA +3 st**) | `18.7 / -4.8 dB` | **`39.9 / 35.4 dB`** | **+21.2 / +40.2 dB** |
| `Nicolas Vocal Glide up` (**WSOLA −5 st**) HNR / peak | `7.3 dB` / `0.74` | **`18.7 dB`** / **`0.60`** | **+11.4 dB** |
| `Nicolas German Vocal Line 1` (WSOLA 0 st) / `Line 2` (PSOLA 0 st) SNR | `+16.0 / +17.3 dB` | **`+22.1 / +22.9 dB`** | **+6.1 / +5.6 dB** |
| `Nicolas Bah Staccato` (WSOLA 0 st) peak | `0.966` | **`0.658`** | no limiter hit |
| Existing LPC regression suites (9 suites: `SF`, `AS`, `CL`, `I`, `HA`, `MS`, `S`, `FH`, `PC`) | 9/9 PASS | **9/9 PASS** (`SF3` 0ms=`0.46 dB`, LA=`0.41 dB`; `AS1`=`+1.32 dB`; `CL3`=`-11.9 dB`; `MS1 96k`=`0.03 dB`) | 0 regressions |

---

## 1. Strict Scope Lock

Implement **exclusively** Tasks **1 through 6** below.

**Allowed files to modify:**
- `src/dsp/pl_lpc.h`
- `src/dsp/pl_lpc.c`
- `src/dsp/pl_poly_engine.c`
- `tests/lpc_cepstrum_test.c`

**Explicitly OUT OF SCOPE:**
- **No changes** to `src/dsp/pl_psola.c`, `src/dsp/pl_wsola.c`, `src/dsp/pl_psync.c`, `src/dsp/pl_multires.c`, `src/dsp/pl_formant.c`, `src/dsp/pl_transient_bypass.c`, or `src/analysis/pl_pitch_detect.c`.
- **No changes** to `Classic LPC` (`cepstrumEnabled == 0`), `Formant-NN`, `Phase Vocoder`, or any host parameter / UI file (`src/core/pl_params.c`, `hosts/dpf/*`).
- **No modifications** to `tests/baseline/*` Golden files (all Golden/A/B-Null references must remain 100 % bit-identical).
- **No threshold tuning** on any existing test in `tests/`.
- **No changes** to `datasets/`, `third_party/`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (docs/status updates happen after review/merge).
- **No `git push`**, no version bump, no `-march=native` / `-ffast-math`. Any temporary helper files stay inside `tmp/` and must never be committed.

**Hard Invariants:**
- Pure C11 in `src/dsp/`, zero allocations/locks/logs in the audio path (RT-Guard = 0 violations).
- All `Classic LPC`, `Formant-NN`, and `Formant = Off` paths remain **100 % bit-identical**.
- Zero extra latency on any motor, zero compiler warnings under `-Wall -Wextra` in both `NN=1` and `NN=0` builds.

---

## 2. Implementation Tasks

### Task 1 — Forward Pitch-Detector `f0` & `voiced` to `Cepstrum LPC` + Hardened Fallback

#### 1.1 `src/dsp/pl_lpc.h`
Add two O(1), RT-safe setters right below `pl_lpc_shared_set_allow_low_shelf()`:
```c
/* Inform PL_LpcShared / PL_Lpc of the external pitch detector's source f0
 * and voicing state for Cepstrum LPC pitch-adaptive geometry and low-shelf
 * placement. Audio-thread safe, O(1), no allocation. Cleared on reset(). */
void pl_lpc_shared_set_source_f0(PL_LpcShared* s, double f0Hz, int voiced);
void pl_lpc_set_source_f0(PL_Lpc* l, double f0Hz, int voiced);
```

#### 1.2 `src/dsp/pl_poly_engine.c`
In `poly_process_frame()` right after `pl_lpc_shared_set_allow_low_shelf(lpcShared, allowShelf);` (around line 3615):
```c
if (eng->detSeen) {
    pl_lpc_shared_set_source_f0(lpcShared,
                                (double)eng->detF0,
                                eng->detVoiced ? 1 : 0);
}
```
*(When `eng->detSeen == 0`, e.g. direct unit tests that never feed `set_detected_f0()`, `extF0Valid` stays `0` and the hardened internal fallback runs automatically.)*

#### 1.3 `src/dsp/pl_lpc.c`
1. Add fields `double extF0Hz; int extVoiced; int extF0Valid;` to both `struct PL_Lpc` and `struct PL_LpcShared`.
   - Zero all three fields in `pl_lpc_reset()` and `pl_lpc_shared_reset()`.
   - Implement `pl_lpc_shared_set_source_f0()` and `pl_lpc_set_source_f0()`:
     ```c
     s->extF0Hz    = (isfinite(f0Hz) && f0Hz > 0.0) ? f0Hz : 0.0;
     s->extVoiced  = (voiced != 0) ? 1 : 0;
     s->extF0Valid = 1;
     ```
2. Replace `PL_LPC_CEPS_MAX_F0_HZ` (`450.0f`) with the hardened fallback constants (and update the central DSP constants comment block at lines 39–48):
   ```c
   #define PL_LPC_CEPS_FALLBACK_RAW_REL ( 0.10f )
   #define PL_LPC_CEPS_FALLBACK_PRE_REL ( 0.015f )
   #define PL_LPC_CEPS_FALLBACK_MAX_F0  ( 1000.0f )
   ```
3. Extend `lpc_autocorr_tail()` and `lpc_ceps_refine_acf()` to accept `(int extF0Valid, double extF0Hz, int extVoiced)` and pass them from `lpc_autocorrelation()` and `lpc_shared_autocorrelation()`.
4. Inside `lpc_ceps_refine_acf()`:
   - While computing `w->rawMag[k]`, also track the pre-emphasized FFT magnitude peak `fdMagMax` across `k >= 2`:
     ```c
     const float fm = sqrtf(re * re + im * im);
     const float rm = fm * w->invPreH[k];
     w->rawMag[k] = rm;
     if (k >= 2 && rm > rawMagMax) rawMagMax = rm;
     if (k >= 2 && fm > fdMagMax)  fdMagMax  = fm;
     ```
   - Determine `f0Est` and `bFirst`:
     - **If `extF0Valid != 0`:**
       - If `extVoiced && isfinite(extF0Hz) && extF0Hz >= 40.0`:
         - `f0Est = (float)extF0Hz;` *(No 450 Hz cliff — `pl_formant_set_f0()` already clamps smoothly up to ~1 kHz via `PL_FORMANT_ADAPT_LIFTER_MIN_SEC` and `PL_FORMANT_ADAPT_PEAK_MAX_HZ`.)*
         - `bFirst = (int)lround(extF0Hz / df);` clamped to `[2, n2 - 1]`.
       - Else (unvoiced sibilant / fricative / breath):
         - `f0Est = 0.0f;` (fixed smooth geometry, never collapses lifter on `/s/` or `/sh/`).
         - `bFirst = -1;` (skip low-shelf cap on unvoiced sounds).
     - **Else (`extF0Valid == 0`, standalone fallback):**
       - Scan `k = 2 .. n2 - 1` (`k * df >= 60.0`) for the first local peak satisfying **both** `w->rawMag[k] >= rawMagMax * PL_LPC_CEPS_FALLBACK_RAW_REL` **and** `w->rawMag[k] * w->preH[k] >= fdMagMax * PL_LPC_CEPS_FALLBACK_PRE_REL`.
       - `f0Est = (bFirst > 0) ? (float)((double)bFirst * df) : 0.0f;`
       - If `f0Est > PL_LPC_CEPS_FALLBACK_MAX_F0`, set `f0Est = 0.0f; bFirst = -1;`.
   - Call `pl_formant_set_f0(w->formant, f0Est);`.

---

### Task 2 — Zero-Pedestal Hann Windows for `Cepstrum LPC` (Classic LPC Untouched)

#### `src/dsp/pl_lpc.c`
1. **Long Cepstrum window (`hannLong` in `PL_LpcCepsWork`):**
   - Add `double* hannLong;` to `PL_LpcCepsWork`.
   - Allocate `(size_t)n` doubles via `calloc` in `lpc_ceps_create()` (include `w->hannLong == NULL` in the OOM check) and `free((*wp)->hannLong)` in `lpc_ceps_destroy()`.
   - Fill `w->hannLong[0..n-1]` in `lpc_ceps_create()` with the exact same 75%-peak asymmetric raised-cosine shape as `lpc_fill_hamming()`, **without** the `0.08` pedestal:
     ```c
     const int peak = (n * 3) / 4;
     for (k = 0; k < n; ++k) {
         double t;
         if (k <= peak)
             t = (peak > 0) ? ((double)k / (double)peak) : 1.0;
         else
             t = (n - 1 > peak) ? ((double)(n - 1 - k) / (double)(n - 1 - peak)) : 0.0;
         w->hannLong[k] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
     }
     ```
   - *(Note: `lpc_ceps_ensure()` already destroys and recreates `PL_LpcCepsWork` whenever `wantN` changes across sample rates, so `hannLong` scales automatically to 2048/4096/8192 at 48/96/192 kHz.)*
2. **Short Cepstrum windows (`lpc_fill_window_right()`):**
   - `hammingShort0` and `hammingShortLA` are exclusively used by `Cepstrum LPC` (verified: Classic LPC never reads them).
   - In `lpc_fill_window_right()` (line 1446), remove the `0.08` pedestal:
     ```c
     dst[totalN - winLen + i] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
     ```
3. **Keep `lpc_fill_hamming()` (`s->hamming` / `l->hamming`) 100 % UNCHANGED** so Classic LPC and Formant-NN remain bit-identical.

---

### Task 3 — Break the `LONG ↔ SHORT` Window & Fast-Smoothing Limit Cycle

#### `src/dsp/pl_lpc.c`
1. Add hysteresis constants (and document them in the central DSP constants comment block):
   ```c
   #define PL_LPC_CEPS_SHORT_ON_DB    ( 2.0 )
   #define PL_LPC_CEPS_SHORT_OFF_DB   ( 1.2 )
   #define PL_LPC_CEPS_SHORT_HOLD_UPD ( 8 )
   ```
   *(Since `updSamples` scales with `srScale`, `8` updates is consistently `21.3 ms` at 48, 96, and 192 kHz.)*
2. Add state fields to `PL_LpcCepsWork` (all zeroed in `lpc_ceps_reset()`):
   ```c
   int useShortWin;
   int shortHoldLeft;
   int winSwitchedToLong;
   int prevLifterLen;
   int prevPeakWin;
   int geomChanged;
   ```
3. In `lpc_ceps_refine_acf()`, immediately after `pl_formant_set_f0(w->formant, f0Est);`:
   ```c
   {
       const int curLifter = pl_formant_lifter_len(w->formant);
       const int curPeak   = pl_formant_peak_win(w->formant);
       w->geomChanged = (w->prevLifterLen > 0
                         && (curLifter != w->prevLifterLen
                             || curPeak != w->prevPeakWin)) ? 1 : 0;
       w->prevLifterLen = curLifter;
       w->prevPeakWin   = curPeak;
   }
   ```
4. Update `lpc_ceps_select_window()` (taking non-const `PL_LpcCepsWork* ceps`):
   - If `!cepstrumEnabled || ceps == NULL`: return `hamming` (Classic LPC bit-identical).
   - If `!ceps->envCurValid`: return `(ceps->hannLong != NULL) ? ceps->hannLong : hamming;`
   - Hysteresis state machine:
     ```c
     ceps->winSwitchedToLong = 0;
     if (!ceps->useShortWin) {
         if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_ON_DB) {
             ceps->useShortWin   = 1;
             ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
         }
     } else {
         if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_OFF_DB) {
             ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
         } else if (ceps->shortHoldLeft > 0) {
             ceps->shortHoldLeft--;
         }
         if (ceps->shortHoldLeft <= 0
             && ceps->lastErrDb < PL_LPC_CEPS_SHORT_OFF_DB) {
             ceps->useShortWin       = 0;
             ceps->winSwitchedToLong = 1;
         }
     }
     if (ceps->useShortWin)
         return lookaheadEnabled ? hammingShortLA : hammingShort0;
     return (ceps->hannLong != NULL) ? ceps->hannLong : hamming;
     ```
5. Update `lpc_smooth_reflection_ceps()`:
   - When `ceps->winSwitchedToLong != 0`, re-anchor `ceps->envCurDb` to `ceps->envNewDb`, clear `ceps->lastErrDb = 0.0` and `ceps->winSwitchedToLong = 0`, and use `effErr = 0.0` so the static window-width bias between `SHORT` and `LONG` never triggers a bounce back into `SHORT` or a `1.5 ms` smoothing spike (while `kCur` transitions smoothly at the steady `30 ms` time constant).
   - Otherwise, if `ceps->geomChanged && effErr < PL_LPC_CEPS_ERR_HI_DB`, damp the self-induced ±1-bin `peakWin`/`lifterLen` step error via `effErr *= 0.5;` (genuine large vowel/consonant jumps `>= 4.0 dB` stay completely undamped!).
   - Compute `t = (effErr - PL_LPC_CEPS_ERR_LO_DB) / (PL_LPC_CEPS_ERR_HI_DB - PL_LPC_CEPS_ERR_LO_DB);` and proceed identically with `tauMs`, `c`, `kCur`, and `envCurDb` smoothing.

---

### Task 4 — Exact 1-Block Timestamp Alignment in `pl_lpc_synthesize()` (`Cepstrum LPC`)

#### `src/dsp/pl_lpc.c`
In `pl_lpc_synthesize()` (lines 2969–3010):
- Determine whether `Cepstrum LPC` is active on the active analysis source:
  ```c
  const int cepsActive = (l->shared != NULL)
      ? (l->shared->cepstrumEnabled != 0)
      : (l->cepstrumEnabled != 0);
  const long long blkShift = cepsActive ? (long long)nSamples : 0LL;
  ```
- Apply `blkShift` in both the shared and unshared timestamp calculations:
  ```c
  /* Shared path: */
  tAna = pl_lpc_shared_time(l->shared) - blkShift - (long long)l->delay;
  /* Unshared path: */
  tAna = l->tAbs - blkShift - (long long)l->delay;
  ```
- **Why scoped to `cepsActive`:**
  - `pl_lpc_shared_process()` / `pl_lpc_analyze()` stamps `histTime = t0` and then advances `tAbs` to `t0 + nSamples`, so subtracting `nSamples` aligns `1/A(z)` to the exact sample where `A(z)` was applied (`+22.1 → +65.8 dB` on `delay = 738`, and `+33.7 → +40.9 dB` HNR on `A4 0 st`).
  - Keeping `blkShift = 0` for `Classic LPC` / `Formant-NN` guarantees **100 % bit-identical** preservation of all legacy Classic LPC tests (notably `staccato_dynamics_test` `S5-Pres-Att` on `Multi-Res 4096 −12 st`, which was calibrated to `pk = 0.860` under the legacy cadence and reaches `0.923 > 0.92` if shifted by 128 samples; Classic LPC already has 0 dB HNR loss on 4th-octave vocals).
  - Live switching `Classic ↔ Cepstrum` (`CL5`) remains click-free (`max|dy| = 0.0037`, identical to steady state) because `lpc_sync_history_cursor()` advances monotonically without rewinding.

---

### Task 5 — Regression Tests (`tests/lpc_cepstrum_test.c`)

Extend `tests/lpc_cepstrum_test.c` with four fully synthetic, deterministic, RT-guarded tests (`CL7`–`CL10`, zero dependency on `datasets/`):

1. **`CL7` — High-Voice Harmonic Sweep Stability (`D4`, `F#4`, `G#4`, `A4`, `A#4`, `F#5`):**
   - Generate clean harmonic vocal vowels (F1=730, F2=1090, F3=2440 Hz) at `293.7 Hz (D4)`, `370.0 Hz (F#4)`, `415.3 Hz (G#4)`, `440.0 Hz (A4)`, `466.2 Hz (A#4)`, and `740.0 Hz (F#5)`.
   - Run through `PL_Instance` with `Cepstrum LPC` on **PSOLA `0 st` (`LA=0` and `LA=1`)** and **WSOLA `+3 st`**.
   - Measure `< 2 kHz` inter-harmonic HNR (4096-pt Hann FFT, harmonic mask `±35 Hz` around `m * f0Out`) and `< 220 Hz` sub-fundamental noise ratio.
   - Assert:
     - Every frequency at PSOLA `0 st` (`LA=0` and `LA=1`): `HNR >= 34.0 dB` and `sub<220Hz <= -38.0 dB` (previously failed at `18.7–23.5 dB`).
     - Every frequency at WSOLA `+3 st`: `HNR >= 30.0 dB` (previously collapsed to `-4.8 dB` at `F#5` and `19.6 dB` at `F#4`).
     - All samples finite and bounded (`peak < 1.0`).
2. **`CL8` — Standalone `PL_Lpc` Delay-Aligned Inverse Cancellation (`delay = 738`):**
   - Feed stationary `370 Hz` and `440 Hz` synthetic vowels through `pl_lpc_analyze` → exact `738`-sample delay ring → `pl_lpc_synthesize` with `pl_lpc_set_cepstrum_enabled(l, 1)` and `pl_lpc_set_source_f0(l, f0, 1)`.
   - Assert steady-state waveform `SNR >= 55.0 dB` (previously `~22 dB`) and steady-state `max|da| < 0.005` (previously `0.44`).
3. **`CL9` — Unvoiced Safety & Hardened Standalone Fallback (`extF0Valid == 0`):**
   - Run standalone `PL_Lpc` (`extF0Valid == 0`, no `set_source_f0` call) on `370 Hz` and `466.2 Hz` vowels (`delay = 738`): assert `SNR >= 50.0 dB` and `max|da| < 0.01` (proves Hann windows + hardened fallback peak finder eliminate low-bin sidelobe locks and the 450 Hz cliff even without an external detector).
   - Run `PL_LpcShared` + `pl_lpc_shared_set_source_f0(s, 0.0, 0)` on broadband 4–10 kHz sibilant noise: assert finite, bounded, non-collapsed output.
4. **`CL10` — 96 kHz High-Voice Cepstrum Stability + RT-Guard + Determinism:**
   - Run `PL_Instance` at `96000 Hz` (PSOLA + Cepstrum LPC, `0 st`, `A4 = 440 Hz`) under `pl_rt_guard_enter/exit` twice.
   - Assert `0` RT-Guard violations, `< 2 kHz HNR >= 34.0 dB`, and bit-identical determinism (`memcmp == 0`).

---

## 3. Verification Gate (All Mandatory)

Run on feature branch `feat/cepstrum-lpc-flutter-fix`:

1. `make test NN=1` — all core tests pass (100% green, including updated `pl_lpc_cepstrum_test` `CL1..CL10`, `pl_lpc_speech_formant_test`, `pl_lpc_attack_sweep_test`, `pl_lpc_inverse_test`, `pl_hard_attack_deep_pitch_test`, `pl_multi_sr_block_test`, `pl_staccato_dynamics_test`, `pl_formant_humanize_test`, `pl_package_c_test`, `pl_offline_render_test`, `pl_instance_render_test`, `pl_ab_null_test`).
2. `make test NN=0` — all core tests pass, 0 compiler warnings on modified files.
3. `make test-dpf` — 3/3 pass under ASan/UBSan.
4. `./scripts/ci.sh` — full CI (core, test+DPF, ASan, TSan, slow `engine_stability`) exits `0` with `0` TSan reports.
5. `git diff --stat tests/baseline/` is **empty** (zero Golden-file modifications).
6. `git status` shows **only** the 4 allowed source/test files (no files from `tmp/`, `build*/`, or docs).
