# Plan WP-97: Switchable Pitch Detectors (`YIN`, `YIN Fast`, `MPM/NSDF`) + Separate Input 1 / Input 2 (Sidechain) Detection Tabs

**Branch:** `feat/package-wp97-switchable-pitch-detectors` (branch off `main`)
**Dependencies:** WP-95 (`Detection Profile` & `Level Gate`), WP-96 / WP-96b / WP-96c (`Auto Detector Sync`, `Wet Attack Swell`, Bass subharmonic guard), WP-88b (`pl_rfft` SIMD Real-FFT), WP-94 (`hosts/dpf` Preset System)
**Revision (Option A — User Approved):** Keep legacy forward-anchored `YIN` as the **bit-identical default** (`PL_DETECT_ALGO_YIN = 0`) and expose backward-anchored YIN as **`YIN Fast`** (`PL_DETECT_ALGO_YIN_FAST = 1`) alongside **`MPM`** (`PL_DETECT_ALGO_MPM = 2`). Reason: replacing default `YIN` in-place caused real regressions on vocal consonant bursts (`OS2`: 48 ms unvoiced gap + onset + 7 glitch frames) and WSOLA+AGC staccato dynamics (`S2b`: `3.82 dB` dip vs. `1.81 dB` on `main`), plus `BP8` and `psola_formant_switch S2`. Offering all three choices preserves **100 % bit-identity** on all existing audio baselines and test gates while giving players full access to `YIN Fast` (electric bass) and `MPM` (low CPU / fast riffs / whistle).

**Scope:** Turn PitchLab's pitch analysis into a switchable multi-detector architecture (analogous to the switchable pitch motors) with independent detection settings for **Input 1 (Main)** and **Input 2 (Sidechain)**:
1. **`YIN` (`0`, Default — 100 % bit-identical to `main`):** Unchanged legacy forward-anchored YIN/CMNDF. Maximum stability on vocal plosives/consonant bursts, staccato chords, and legacy sessions. Zero baseline or threshold changes anywhere!
2. **`YIN Fast` (`1`, Backward-Anchored YIN):** Anchors the reference window on the newest `W` samples (`w[tauMax .. W + tauMax - 1]`) instead of the oldest `W` samples (`w[0 .. W - 1]`). Zero extra FFT cost, zero extra memory; cuts real bass latency by **16.5 ms** (`39.1 -> 22.6 ms`), cuts raw bass glitches in half (`102 -> 50`), and eliminates all 24 raw glitches on `Bass High Notes.wav` (`24 -> 0`).
3. **`MPM` (`2`, McLeod Pitch Method / Type-II NSDF):** Uses only **1 SIMD Real-FFT** per window (~30–36 % less core CPU than YIN) with a 3-tier adaptive newest-anchored window (`256 / 512 / 1024` samples) and relative Key-Maximum peak picking (`kCutoff` mapped monotonically from `pitchThreshold`, hitting `0.900` at default `0.15`). Delivers the fastest real riff/high-note lock (`19.4 ms` avg, `0` bad first-frames on `Bass Small Riff 1`, `36.1 ms` on `220 -> 440 Hz` step) and cleanest Whistle stability. *(Note: `BACF` / Cycfi-Q 1-bit autocorrelation was evaluated in Phase 0 and deliberately **rejected** based on measured real-audio data — see § 0.)*
4. **Separate Input 1 (Main) and Input 2 (Sidechain) Detection Configuration:** Append **6 new host parameters** (total `64 -> 70`) so vocal on Input 1 (`YIN` + `Vocal` + `60..1200 Hz` + `-66 dBFS`) and electric bass on Input 2 (`YIN Fast` / `MPM` + `Bass` + `25..600 Hz` + `-36 dBFS`) run simultaneously without fighting over shared range/profile/gate parameters.
5. **Detector-Aware `Detector Sync = Auto`:** Extend `pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz)` with measured optima for all three detectors (`35 / 54 / 52 ms` for `YIN`, `28 / 40 / 44 ms` for `YIN Fast`, `24 / 44 / 36 ms` for `MPM`; in `Sidechain` mode use `max(main, sidechain)`), lowering live Auto Sync latency by **8–16 ms** when using `YIN Fast` or `MPM`.
6. **DPF UI Two-Sub-Tab Detection Deck (`Input 1 (Main)` | `Input 2 (Sidechain)`):** Clean sub-tab switcher inside the `Detection` deck with per-input Quick-Presets (`Vocal`, `Bass`, `Whistle`, `Full`), Detector selector (`YIN` | `YIN Fast` | `MPM`), Profile selector (`Vocal` | `Bass`), Pitch Min/Max, Level Gate, and dynamic threshold labeling (`YIN Threshold` vs. `MPM Sensitivity`).

---

## 0. Phase 0 Offline Evaluation Summary (Pre-Measured Evidence in `tmp/`)

Measured across all **12 monophonic Bass WAVs** (`Bass` Quick-Preset: `25..600 Hz`, `-36 dBFS`, `Resp = 0.60`), **7 Vocal/Fry WAVs** (`Vocal`: `60..1200 Hz`, `-66 dBFS`), **3 Whistle WAVs** (`350..4000 Hz`, `-54 dBFS`), and synthetic step/pluck probes (`tmp/wp97_bench.c`, `tmp/wp97_bench2.c`, `tmp/wp97_verify.c`, `tmp/wp97_sync_sweep.c`):

### 0.1 Detector Comparison

| Detector | Bass FULL `same/gap/out/wrg` | Bass RAW `same/out/wrg` | `High Notes` FULL/RAW | `Deep Slap` FULL/RAW | `Riff 1` avg ms (bad1st) | Bass `V%` (dropouts) | Vocal `same/out` (`Fry3`) | Step `220->440` / `A2->A1` | Core CPU (µs/frame) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **`YIN`** (legacy default) | `10 / 10 / 114 / 2` | `102 / 232 / 6` | `0 / 24` | `1 / 10` | `39.1 ms (3)` | `72.3 % (32)` | `11 / 121 (152)` | `73.5 / 68.1 ms` | `26.2 µs` |
| **`YIN Fast`** (backward) | **`9 / 7 / 103 / 0`** | **`50 / 187 / 0`** | **`0 / 0`** | **`0 / 6`** | **`22.6 ms (1)`** | `68.7 %` (**29**) | **`10 / 97 (126)`** | `57.5 / 36.1 ms` | `26.3 µs` |
| **`MPM`** (256/512/1024) | `14 / 9 / 113 / 0` | `47 / 211 / 0` | `3 / 5` | `3 / 10` | **`19.4 ms (0)`** | `69.9 % (30)` | `15 / 104 (143)` | **`36.1`** / `41.5 ms` | **`16.8–20.0 µs`** |
| **BACF-Q (low hyst 0.08)** *(rejected)* | `42 / 13 / 297 / 68` | `114 / 362 / 63` | `7 / 14` | `7 / 8` | `60.5 ms (4)` | — | `19 / 153 (119)` | — | `18.3 µs` |
| **BACF-Q (high hyst 0.30 + guard)** *(rejected)* | `10 / 6 / 82 / 0` | `49 / 134 / 3` | `0 / 2` | `4 / 10` | `40.2 ms (0)` | **`47.2 % (104!)`** | `6 / 78` | `36.1 / 57.5 ms` | `18.3 µs` |

- **Why `YIN` stays Default alongside `YIN Fast`:** Each has distinct real-world strengths: `YIN` bridges hard 26 ms vocal consonant bursts without dropping (`OS2 = 0/0/0`) and keeps staccato WSOLA+AGC level even (`S2b = 1.81 dB`), whereas `YIN Fast` eliminates all 24 raw `Bass High Notes` glitches and cuts real bass detection latency by `16.5 ms`.
- **Why `MPM` (`kCutoff = 0.90`, `256/512/1024`) is included:** 1 FFT instead of 2 (~30–36 % lower CPU), fastest riff & high-note attack lock (`19.4 ms`, `0` badFirst; `36.1 ms` on `220->440`), `0/0` errors on `B0..G2`, and cleanest Whistle (`7` outliers vs. `21–23` for YIN).
- **Why `BACF` is NOT included:** 1-bit quantization hits an unresolvable electric-bass trade-off (low hysteresis → `Bass E1` octaves 63–89 frames; high hysteresis → `Voiced%` collapses to `47–54 %` with `> 100` dropouts and `119–137 ms` low-note latency), while SIMD-FFT MPM is faster anyway.

### 0.2 Measured End-to-End WSOLA `Detector Sync = Auto` Optima (`tmp/wp97_sync_sweep.c`)

Measured with `PL_PolyEngine` (`WSOLA`, `29.2 ms` base latency, `Target Note` C3/C4) across `sync = 0, 30, 32, 34, 36, 38, 40, 44, 52 ms`:

| Recording | **`YIN`** (WP-96b optimum) `>0.75 / >1.5 / mean` | **`YIN Fast`** optimum | **`MPM`** optimum |
|---|---|---|---|
| `Bass Small Riff 1.wav` (`Bass`, `25 Hz`) | `54 ms`: `1 / 1 / 0.125 st` | **`40 ms`**: `4 / 2 / 0.141 st` | **`44 ms`**: **`2 / 1 / 0.128 st`** |
| `Bass Slow Riff.wav` (`Bass`, `25 Hz`) | `54 ms`: `24 / 3 / 0.157 st` | **`40 ms`**: `26 / 0 / 0.159 st` | **`44 ms`**: **`9 / 0 / 0.142 st`** |
| `Nicolas Vocal Riff.wav` (`Vocal`, `60 Hz`) | `52 ms`: `214 / 62 / 0.496 st` | **`44 ms`**: **`193 / 64 / 0.483 st`** | **`36 ms`**: **`179 / 64 / 0.474 st`** |

Derived single-source-of-truth formula `pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz)`:
- **`PL_DETECT_ALGO_YIN` (`0`, legacy default — identical to WP-96b):**
  - `minHz >= 250.0f` → **`35.0f ms`**
  - `profile == PL_DETECT_PROFILE_BASS || minHz < 55.0f` → **`54.0f ms`**
  - otherwise (`Vocal`, `55..250 Hz`) → **`52.0f ms`**
- **`PL_DETECT_ALGO_YIN_FAST` (`1`, backward-anchored):**
  - `minHz >= 250.0f` → **`28.0f ms`** (`0 ms` extra on WSOLA)
  - `profile == PL_DETECT_PROFILE_BASS || minHz < 55.0f` → **`40.0f ms`** (`-14 ms` vs. `YIN`, only `+10.8 ms` on WSOLA)
  - otherwise (`Vocal`, `55..250 Hz`) → **`44.0f ms`** (`-8 ms` vs. `YIN`)
- **`PL_DETECT_ALGO_MPM` (`2`, adaptive 256/512/1024 NSDF):**
  - `minHz >= 250.0f` → **`24.0f ms`** (`0 ms` extra on WSOLA)
  - `profile == PL_DETECT_PROFILE_BASS || minHz < 55.0f` → **`44.0f ms`** (`-10 ms` vs. `YIN`)
  - otherwise (`Vocal`, `55..250 Hz`) → **`36.0f ms`** (`-16 ms` vs. `YIN`, only `+6.8 ms` on WSOLA!)

---

## 1. Strict Guardrails

- **Pure C11 in `src/analysis/`, `src/dsp/`, and `src/core/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero heap allocations, zero locks, zero logging in `pl_pitch_detect_process()` and `pl_instance_process()`. All new detector configuration fields (`detector` algorithm) MUST be lock-free atomic (`PL_ATOMIC_INT`), loaded once per analysis frame.
- **Zero extra heap allocations for `YIN Fast` & `MPM`:** Both MUST reuse the existing pre-allocated `fftUltra` (`>= 512`), `fftShort` (`>= 1024`), `fftLong` (`>= 2048`), `fftBufA`, `fftBufB`, `fftSpecA`, `fftSpecB`, `prefixSq`, `diff`, and `cmndf` buffers from `pl_pitch_detect_prepare()`.
- **No `-march=native`, no `-ffast-math`.**
- **Single latency authority:** `poly_latency(eng)` remains the ONLY latency calculation; `pl_instance_latency()` and `pl_mix` dry tap consume it exclusively.
- **Parameter contract (strictly append-only after WP-96b's 64 parameters → total **70** parameters):**
  NEVER reorder, rename, or change existing parameter IDs `0..63` or choice indices. Append strictly at indices `64..69` (right before `PL_PARAM_COUNT`):

  | Index | `PL_ParamId` | `id` | `label` | Type | Range / Choices | Default | Step | Auto | Unit | Target |
  |---:|---|---|---|---|---|---:|---:|---:|---|---|
  | 64 | `PL_PARAM_PITCH_DETECTOR` | `"pitchDetector"` | `"Pitch Detector"` | `CHOICE` | `{"YIN", "YIN Fast", "MPM"}` (`0..2`) | `0` (`YIN`) | `1` | `0` | `""` | `PL_TARGET_DETECTOR` |
  | 65 | `PL_PARAM_REF_PITCH_DETECTOR` | `"refPitchDetector"` | `"Sidechain Detector"` | `CHOICE` | `{"YIN", "YIN Fast", "MPM"}` (`0..2`) | `0` (`YIN`) | `1` | `0` | `""` | `PL_TARGET_DETECTOR` |
  | 66 | `PL_PARAM_REF_DETECTION_PROFILE` | `"refDetectionProfile"` | `"Sidechain Profile"` | `CHOICE` | `{"Vocal", "Bass"}` (`0..1`) | `0` (`Vocal`) | `1` | `0` | `""` | `PL_TARGET_DETECTOR` |
  | 67 | `PL_PARAM_REF_PITCH_MIN_HZ` | `"refPitchMinHz"` | `"Sidechain Pitch Min"` | `FLOAT` | `20.0..500.0` | `25.0` | `1.0` | `0` | `"Hz"` | `PL_TARGET_DETECTOR` |
  | 68 | `PL_PARAM_REF_PITCH_MAX_HZ` | `"refPitchMaxHz"` | `"Sidechain Pitch Max"` | `FLOAT` | `500.0..4000.0` | `1200.0` | `1.0` | `0` | `"Hz"` | `PL_TARGET_DETECTOR` |
  | 69 | `PL_PARAM_REF_LEVEL_GATE_DB` | `"refLevelGateDb"` | `"Sidechain Level Gate"` | `FLOAT` | `-66.0..-20.0` | `-66.0` | `0.5` | `1` | `"dBFS"` | `PL_TARGET_DETECTOR` |

  *(All 6 entries have `uiGroup = "Detection"`.)*
- **100 % Bit-Identity Invariant at Defaults (`YIN`, `Vocal`, `25..1200 Hz`, `-66.0 dBFS`):**
  - `ab_null`, `tests/baseline/offline_render.txt`, `tests/baseline/instance_render.txt`, and ALL existing test checksums (`router_test`, `instance_test`, `factor_source_test`, `pitch_octave_stability`, `staccato_dynamics`, `psola_formant_switch`, `latency_matrix`) MUST remain **100 % bit-identical and PASS with ZERO threshold or baseline changes**!
  - Verify **`git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **completely empty**!
  - Regenerate `docs/PARAMETERS.md` (`scripts/gen_parameters_doc.py`) and update `tests/baseline/params_golden.txt` (64 → 70 parameters; the ONLY baseline file allowed to change).
- **Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.**
- **Commit locally on `feat/package-wp97-switchable-pitch-detectors`; do NOT `git push`.**

---

## 2. Core Pitch Detector (`src/analysis/pl_pitch_detect.{h,c}`)

### 2.1 Public API (`src/analysis/pl_pitch_detect.h`)
Add detector algorithm constants, thread-safe atomic setter/getter, and update `pl_pitch_detect_nominal_sync_ms`:
```c
/* WP-97: Switchable pitch detection algorithm (lock-free atomic). */
#define PL_DETECT_ALGO_YIN      ( 0 ) /* Default: legacy forward-anchored YIN/CMNDF (bit-identical) */
#define PL_DETECT_ALGO_YIN_FAST ( 1 ) /* Backward-anchored YIN/CMNDF (low bass latency) */
#define PL_DETECT_ALGO_MPM      ( 2 ) /* McLeod Pitch Method (Type-II NSDF, 1 FFT) */

void pl_pitch_detect_setDetector(PL_PitchDetector* d, int detector);
int  pl_pitch_detect_getDetector(const PL_PitchDetector* d);

/* WP-97 (upgraded from WP-96b): Nominal lookahead sync target (ms) derived from
 * non-automatable detector geometry (algorithm + profile + Pitch Min).
 * Pure, allocation-free, deterministic. */
float pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz);
```

### 2.2 Struct & Prepare Safety (`src/analysis/pl_pitch_detect.c`)
- In `struct PL_PitchDetector`:
  - Add `PL_ATOMIC_INT detector;` (initialized to `PL_DETECT_ALGO_YIN` in `pl_pitch_detect_create()`).
- Implement setters/getters:
  - `pl_pitch_detect_setDetector(d, detector)`:
    - If `detector != PL_DETECT_ALGO_YIN_FAST && detector != PL_DETECT_ALGO_MPM`, map to `PL_DETECT_ALGO_YIN`.
    - Store via `PL_ATOMIC_STORE_INT(&d->detector, detector)`.
  - `pl_pitch_detect_getDetector(d)`: return `PL_DETECT_ALGO_YIN` if `d == NULL`, else `PL_ATOMIC_LOAD_INT(...)`.
- In `pl_pitch_detect_prepare()`:
  - Defensive guarantee for MPM's 256-sample fast window (`2 * 256 = 512`):
    ```c
    d->nfftUltra = pl_next_pow2(d->winUltra + d->tauMaxUltra);
    if (d->nfftUltra < 512)
        d->nfftUltra = 512;
    ```
  - All other FFT sizes already satisfy `nfftShort >= 1024` (`2 * 512`) and `nfftLong >= 2048` (`2 * 1024`). Zero new allocations required!

### 2.3 Legacy `YIN` (Unchanged) & Backward-Anchored `YIN Fast` (`pl_analyse_window`)
Parameterize `pl_analyse_window()` with `int backward` (`0` = `PL_DETECT_ALGO_YIN`, `1` = `PL_DETECT_ALGO_YIN_FAST`):
- **When `backward == 0` (`PL_DETECT_ALGO_YIN`):**
  - Execute the **exact** existing code path bit-for-bit (`E0 = prefixSq[W]`, `w[0..W-1]` in `fftBufA`, `fftBufA[tau]`, `Etau = prefixSq[W + tau] - prefixSq[tau]`, Goertzel on `w` for m=2,3 and `2*tau0`, and `w + tauMax` for WP-96c reverse bass guard). Zero floating-point order changes!
- **When `backward == 1` (`PL_DETECT_ALGO_YIN_FAST`):**
  - Anchor the reference window on the newest `W` samples (`wNew = w + tauMax`, length `W`, inside `w[0 .. W + tauMax - 1]`):
    1. `E0 = d->prefixSq[total] - d->prefixSq[tauMax];` and `rms = sqrt(E0 / (double)W);`
    2. Copy `wNew` (`w + tauMax`, length `W`) into `d->fftBufA` (zero-padded to `nfft`) and `w` (length `total`) into `d->fftBufB` (zero-padded to `nfft`). Same `pl_rfft_forward` / `conj(A)*B` / `pl_rfft_backward`.
    3. Difference function:
       ```c
       d->diff[0] = 0.0;
       for (tau = 1; tau <= tauMax; tau++) {
           const double Etau = d->prefixSq[total - tau] - d->prefixSq[tauMax - tau];
           double val = E0 + Etau - 2.0 * (double)d->fftBufA[tauMax - tau];
           if (val < 0.0)
               val = 0.0;
           d->diff[tau] = val;
       }
       ```
    4. All three Goertzel harmonic/subharmonic checks inside `pl_analyse_window()` pass `(wNew, W)`.

### 2.4 MPM / Type-II NSDF Core (`pl_analyse_window_mpm` in `src/analysis/pl_pitch_detect.c`)
Add `static void pl_analyse_window_mpm(PL_PitchDetector* d, const float* x, int N, int tauMin, int tauMax, double* outF0, double* outConf, double* outRms)`:
1. **Input:** `x[0..N-1]` are the newest `N` samples (`N` in `{256, 512, 1024}`). Clamp `tauMax <= N - 2`, `tauMin >= 2`.
2. **FFT selection (only 1 forward + 1 backward Real-FFT!):**
   - Pick `fftUltra` if `2 * N <= d->nfftUltra`, else `fftShort` if `2 * N <= d->nfftShort`, else `fftLong`.
3. **Energy & Type-II autocorrelation:**
   - Compute `prefixSq[0..N]` on `x`, `Etotal = prefixSq[N]`, `rms = sqrt(Etotal / (double)N)`. Early return `(0, 0, rms)` if `Etotal <= 1e-18`.
   - Copy `x[0..N-1]` to `fftBufA` (zero-pad `N..nfft-1`), run `pl_rfft_forward(fft, fftBufA, fftSpecA)`.
   - Power spectrum in-place: `fftSpecA[k] = cmplxf(ar*ar + ai*ai, 0.0f)` for `k = 0..nfft/2`.
   - Run `pl_rfft_backward(fft, fftSpecA, fftBufA)`.
4. **NSDF:**
   ```c
   double* nsdf = d->cmndf; /* preallocated, length >= tauMaxLong + 3 */
   nsdf[0] = 1.0;
   for (tau = 1; tau <= tauMax; tau++) {
       const double m = d->prefixSq[N - tau] + (Etotal - d->prefixSq[tau]);
       double v = (m > 1e-18) ? (2.0 * (double)d->fftBufA[tau] / m) : 0.0;
       if (v > 1.0) v = 1.0;
       if (v < -1.0) v = -1.0;
       nsdf[tau] = v;
   }
   ```
5. **McLeod Key-Maximum Peak Picking (stack-allocated `peakTau[128]`, `peakVal[128]`, 0 heap alloc):**
   - Skip initial positive lobe starting at `tau = 0`: advance `tau` while `tau <= tauMax && nsdf[tau] > 0.0`.
   - Scan positive lobes (`nsdf[tau] > 0.0`): find each lobe's peak `(bestT, bestV)`. If `bestT >= tauMin && bestT <= tauMax && nPeaks < 128`, refine `vRef` parabolically around `bestT` (`denom < -1e-12 && |delta| <= 1.0`), record `(bestT, vRef)`, and track global `nMax`.
   - Map `d->threshold` (`0.05..0.50`, default `0.15`) monotonically to MPM cutoff `kCutoff`:
     ```c
     const double thrParam = (double)PL_ATOMIC_LOAD_RLX(&d->threshold);
     double kCutoff = 1.0 - (2.0 / 3.0) * thrParam; /* 0.15 -> 0.900 exactly */
     if (kCutoff < 0.70) kCutoff = 0.70;
     if (kCutoff > 0.98) kCutoff = 0.98;
     ```
   - Pick the **first** key maximum (smallest `tau`) with `peakVal[i] >= kCutoff * nMax`.
   - Parabolically refine `tauRef` on `nsdf[chosenTau - 1 .. chosenTau + 1]`.
   - Return `*outF0 = (tauRef > 0.0 && isfinite(tauRef)) ? (d->fsDec / tauRef) : 0.0`, `*outConf = clamp(chosenVal, 0.0, 1.0)`, `*outRms = rms`.

### 2.5 Frame Dispatch (`pl_analyse_frame` in `src/analysis/pl_pitch_detect.c`)
Load `const int algo = PL_ATOMIC_LOAD_INT(&d->detector);` once at the start of `pl_analyse_frame()`:
1. **Silence short-circuit & Goertzel window alignment (preserves 100 % bit-identity for `PL_DETECT_ALGO_YIN`):**
   - When `algo == PL_DETECT_ALGO_YIN`: compute `rmsLong` on `d->work[0 .. d->winLong - 1]` and keep the three Vocal-Fry Goertzel window pointers (`fromShortOnly ? d->work + (bufLen - win) : d->work`) **unchanged**.
   - When `algo == PL_DETECT_ALGO_YIN_FAST || algo == PL_DETECT_ALGO_MPM`: compute `rmsLong` on the newest `d->winLong` samples (`d->work + (d->bufLen - d->winLong)`), and in the three Vocal-Fry Goertzel blocks use `d->work + (d->bufLen - gN)` (newest `gN` samples).
2. **Algorithm dispatch:**
   - **`PL_DETECT_ALGO_YIN` (`backward = 0`) & `PL_DETECT_ALGO_YIN_FAST` (`backward = 1`):**
     Existing short (`d->win`), adaptive melisma ultra (`d->winUltra`), and long (`d->winLong`) schedule calling `pl_analyse_window(..., backward)`.
   - **`PL_DETECT_ALGO_MPM`:** 3-tier newest-anchored schedule (verified in Phase 0 as `MPM-Fast(256)`):
     1. **Fast 256-sample tier (`>= 115 Hz`):** Call `pl_analyse_window_mpm(d, d->work + (d->bufLen - 256), 256, tauMinShortEff, tauMax256, &f0U, &cU, &rU)` where `tauMax256 = (int)ceil(d->fsDec / 110.0)` (clamped `< 254`). Accept (`usedFast = 1`) if `cU >= gateVal && cU >= 0.82 && rU >= rmsGate && isfinite(f0U) && f0U >= 115.0 && f0U <= PL_F_MAX_HZ * 1.1`.
     2. **Short 512-sample tier (if `!usedFast`):** Call `pl_analyse_window_mpm(d, d->work + (d->bufLen - d->win), d->win, tauMinShortEff, d->tauMax, &f0S, &cS, &rS)`.
     3. **Melisma fallback (if `!shortOK && !usedFast` and `stableF0 >= 140 Hz || lo >= 140 Hz`):** Try 256-sample MPM against `gateVal`.
     4. **Long 1024-sample tier (if `lo < PL_LOW_SPLIT_HZ` and `(!(shortOK && f0S >= PL_LOW_SPLIT_HZ) || mayBeBassHarmonic)` where `mayBeBassHarmonic` also includes `|| usedFast` when `f0S <= 3.1 * PL_LOW_SPLIT_HZ`):** Call `pl_analyse_window_mpm(d, d->work + (d->bufLen - d->winLong), d->winLong, tauMinLongEff, d->tauMaxLong, &f0L, &cL, &rL)`.
3. **Shared post-processing:** All three detectors share the exact same short/long selection, WP-86 high-pitch whistle path (`pl_analyse_high`, untouched!), `[lo, hi]` range check, `Vocal`/`Bass` profile guards, octave continuity (`4/5` frames), Median-5, 1-pole smoothing, and MIDI/cents conversion.

### 2.6 Nominal Auto Sync Function (`pl_pitch_detect_nominal_sync_ms`)
```c
float pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz)
{
    if (!isfinite(minHz) || minHz <= 0.0f)
        minHz = (float)PL_F_MIN_HZ;
    if (detector == PL_DETECT_ALGO_YIN_FAST) {
        if (minHz >= 250.0f)
            return 28.0f;
        if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
            return 40.0f;
        return 44.0f;
    }
    if (detector == PL_DETECT_ALGO_MPM) {
        if (minHz >= 250.0f)
            return 24.0f;
        if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
            return 44.0f;
        return 36.0f;
    }
    /* Default: PL_DETECT_ALGO_YIN (legacy forward-anchored, exact WP-96b values) */
    if (minHz >= 250.0f)
        return 35.0f;
    if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
        return 54.0f;
    return 52.0f;
}
```

---

## 3. Parameter Descriptor, Core Instance & Sidechain Decoupling

### 3.1 `src/core/pl_params.{h,c}`
- Append the 6 new enum entries (`PL_PARAM_PITCH_DETECTOR`, `PL_PARAM_REF_PITCH_DETECTOR`, `PL_PARAM_REF_DETECTION_PROFILE`, `PL_PARAM_REF_PITCH_MIN_HZ`, `PL_PARAM_REF_PITCH_MAX_HZ`, `PL_PARAM_REF_LEVEL_GATE_DB`) right before `PL_PARAM_COUNT` (**70**).
- Add `static const char* const kPitchDetectorChoices[3] = { "YIN", "YIN Fast", "MPM" };` in `src/core/pl_params.c`.
- Add all 6 descriptor entries to `kParams[]` (matching the exact table in § 1) and `PL_TARGET_DETECTOR` to `kTargets[]`.

### 3.2 `src/core/pl_instance.c`
1. **Decouple Input 1 (`s->detector`) vs. Input 2 (`s->refDetector`):**
   - `PL_PARAM_PITCH_DETECTOR` → `pl_pitch_detect_setDetector(s->detector, (int)(value + 0.5f))` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_DETECTION_PROFILE` → ONLY `s->detector` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_PITCH_MIN_HZ` → ONLY `s->detector` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_PITCH_MAX_HZ` → ONLY `s->detector`.
   - `PL_PARAM_LEVEL_GATE_DB` → ONLY `s->detector`.
   - `PL_PARAM_REF_PITCH_DETECTOR` → ONLY `s->refDetector` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_REF_DETECTION_PROFILE` → ONLY `s->refDetector` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_REF_PITCH_MIN_HZ` → ONLY `s->refDetector` + `sync_auto_target_from_params(s)`.
   - `PL_PARAM_REF_PITCH_MAX_HZ` → ONLY `s->refDetector`.
   - `PL_PARAM_REF_LEVEL_GATE_DB` → ONLY `s->refDetector`.
   - **Shared (forwarded to BOTH `s->detector` and `s->refDetector`):** `PL_PARAM_A4`, `PL_PARAM_CONFIDENCE_GATE`, `PL_PARAM_PITCH_THRESHOLD`, `PL_PARAM_TRACKING_RESPONSIVENESS`.
2. **Update `sync_auto_target_from_params(PL_Instance* s)`:**
   ```c
   static void sync_auto_target_from_params(PL_Instance* s)
   {
       int src, det, prof;
       float minHz, targetMs;
       if (s->polySwap == NULL)
           return;
       src   = (int)(pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
       det   = (int)(pget(s, PL_PARAM_PITCH_DETECTOR) + 0.5f);
       prof  = (int)(pget(s, PL_PARAM_DETECTION_PROFILE) + 0.5f);
       minHz = pget(s, PL_PARAM_PITCH_MIN_HZ);
       targetMs = pl_pitch_detect_nominal_sync_ms(det, prof, minHz);
       if (src == PL_SRC_REFERENCE) {
           int rDet   = (int)(pget(s, PL_PARAM_REF_PITCH_DETECTOR) + 0.5f);
           int rProf  = (int)(pget(s, PL_PARAM_REF_DETECTION_PROFILE) + 0.5f);
           float rMin = pget(s, PL_PARAM_REF_PITCH_MIN_HZ);
           float rMs  = pl_pitch_detect_nominal_sync_ms(rDet, rProf, rMin);
           if (rMs > targetMs)
               targetMs = rMs;
       }
       pl_poly_swap_set_detector_sync_auto_ms(s->polySwap, targetMs);
   }
   ```
   Also call `sync_auto_target_from_params(s)` when `PL_PARAM_PITCH_SOURCE` changes (so entering/leaving `Sidechain` mode updates `max(main, ref)` cleanly!).
3. **Update `pl_instance_prepare()` `RESYNC` list:**
   Add `apply_parameter_from_params` calls for all 6 new parameters (`PL_PARAM_PITCH_DETECTOR` through `PL_PARAM_REF_LEVEL_GATE_DB`), and call `sync_auto_target_from_params(s)` after all detection params have been resynced!

---

## 4. DPF UI (`hosts/dpf/`), Factory Presets & JUCE Parity

### 4.1 DPF UI Detection Deck (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)
Add a pure-UI sub-tab state `int detSubTab_ = 0;` (`0 = Input 1 (Main)`, `1 = Input 2 (Sidechain)`) in `PitchLabDpfUI.hpp` (no host parameter needed).

In `DeckDetection` (`PitchLabDpfUI.cpp` around line 3180):
1. **Top of Card 1 (`##detA`, title `"Pitch Detection"` — remove hardcoded `"(YIN)"`!):**
   - **2-segment sub-tab bar** across full card width (`cw`):
     - Tab 0: `"Input 1 (Main)"`
     - Tab 1: `"Input 2 (Sidechain)"`
     *(Use `segButton` matching the existing cyan visual style; highlight active tab cleanly.)*
   - **4 Quick-Preset pills (`Vocal`, `Bass`, `Whistle`, `Full`)** right below the sub-tab bar — they apply cleanly to whichever input sub-tab is currently active (leaving the user's chosen detector untouched):
     - On **Input 1 (`detSubTab_ == 0`)**: sets `PL_PARAM_DETECTION_PROFILE`, `PL_PARAM_PITCH_MIN_HZ`, `PL_PARAM_PITCH_MAX_HZ`, `PL_PARAM_LEVEL_GATE_DB`, `PL_PARAM_CONFIDENCE_GATE`, `PL_PARAM_PITCH_THRESHOLD`, `PL_PARAM_TRACKING_RESPONSIVENESS`.
     - On **Input 2 (`detSubTab_ == 1`)**: sets `PL_PARAM_REF_DETECTION_PROFILE`, `PL_PARAM_REF_PITCH_MIN_HZ`, `PL_PARAM_REF_PITCH_MAX_HZ`, `PL_PARAM_REF_LEVEL_GATE_DB` (exact same Vocal/Bass/Whistle/Full profile/range/gate values — does NOT touch Input 1!).
   - **Controls inside Card 1 (`##detA`):**
     - If `detSubTab_ == 0` (**Input 1 Main**):
       1. `drawParamControl(PL_PARAM_PITCH_DETECTOR, t.cyan, cw);` (`YIN` | `YIN Fast` | `MPM`)
       2. `drawParamControl(PL_PARAM_DETECTION_PROFILE, t.cyan, cw);` (`Vocal` | `Bass`)
       3. `drawLabeledSlider("Tuning (A4)", PL_PARAM_A4, t.cyan, cw, "%.1f Hz");`
       4. `drawLabeledSlider("Pitch Min", PL_PARAM_PITCH_MIN_HZ, t.cyan, cw, "%.0f Hz");`
       5. `drawLabeledSlider("Pitch Max", PL_PARAM_PITCH_MAX_HZ, t.cyan, cw, "%.0f Hz");`
     - If `detSubTab_ == 1` (**Input 2 Sidechain**):
       1. `drawParamControl(PL_PARAM_REF_PITCH_DETECTOR, t.cyan, cw);` (`YIN` | `YIN Fast` | `MPM`)
       2. `drawParamControl(PL_PARAM_REF_DETECTION_PROFILE, t.cyan, cw);` (`Vocal` | `Bass`)
       3. `drawLabeledSlider("Pitch Min", PL_PARAM_REF_PITCH_MIN_HZ, t.cyan, cw, "%.0f Hz");`
       4. `drawLabeledSlider("Pitch Max", PL_PARAM_REF_PITCH_MAX_HZ, t.cyan, cw, "%.0f Hz");`
       5. Small `"Copy from Input 1"` action button (copies Main Detector, Profile, Pitch Min, Pitch Max, and Level Gate to Sidechain in one click).
2. **Card 2 (`##detB`, `"Gating & Tracking"`):**
   - **Level Gate** follows the active sub-tab:
     - If `detSubTab_ == 0`: `drawLabeledSlider("Level Gate", PL_PARAM_LEVEL_GATE_DB, t.cyan, cw, "%.1f dBFS");`
     - If `detSubTab_ == 1`: `drawLabeledSlider("Sidechain Level Gate", PL_PARAM_REF_LEVEL_GATE_DB, t.cyan, cw, "%.1f dBFS");`
   - **Shared Gating & Tracking controls** (visible on both sub-tabs; when `detSubTab_ == 1`, show a subtle `"Shared (Main & Sidechain)"` caption above them):
     - `Confidence Gate` (`PL_PARAM_CONFIDENCE_GATE`)
     - Dynamic threshold label: read active tab's detector (`detSubTab_ == 0 ? PL_PARAM_PITCH_DETECTOR : PL_PARAM_REF_PITCH_DETECTOR`):
       - If `PL_DETECT_ALGO_MPM`: `"MPM Sensitivity"`
       - Otherwise (`YIN` / `YIN Fast`): `"YIN Threshold"`
       *(Still bound to `PL_PARAM_PITCH_THRESHOLD`!)*
     - `Tracking Smoothing` (`PL_PARAM_TRACKING_RESPONSIVENESS`)
     - `Detector Sync` (`PL_PARAM_DETECTOR_SYNC_MODE`) + conditional `Sync Target` (`Manual`) or live Auto status readout (`Auto`, calling updated `pl_pitch_detect_nominal_sync_ms(det, prof, minHz)` — and taking `max(main, ref)` when `src == PL_SRC_REFERENCE`!)
     - `Wet Attack Swell` (`PL_PARAM_WET_ATTACK_SWELL_MS`)
3. **Tooltips, Condition Text, Help Modal & Layout:**
   - Add all 6 new parameters to `paramHelp()`, `paramConditionText()` (for `REF_*` params: `"Only active in Sidechain mode"`), `paramEnabled()` (keep editable in UI so users can pre-configure Sidechain before switching), `isStructural()`, and `DeckDetection` Help modal list.
   - Verify 760 px narrow window layout has zero overlapping controls!

### 4.2 Factory Presets (`hosts/dpf/DpfPresets.cpp`) & Plugin Parameter Count
- In `hosts/dpf/PitchLabDpfPlugin.cpp`: update `64 -> 70` comment.
- In `hosts/dpf/DpfPresets.cpp`:
  - Update factory preset `"Sidechain E-Bass +24st"` to also set `PL_PARAM_REF_PITCH_DETECTOR = 1.0` (`YIN Fast`), `PL_PARAM_REF_DETECTION_PROFILE = 1.0` (`Bass`), `PL_PARAM_REF_PITCH_MIN_HZ = 25.0`, `PL_PARAM_REF_PITCH_MAX_HZ = 600.0`, `PL_PARAM_REF_LEVEL_GATE_DB = -36.0`.
  - Legacy 64-parameter JSON preset files MUST continue loading cleanly with the 6 new parameters defaulting to their descriptor defaults (`YIN`, `YIN`, `Vocal`, `25 Hz`, `1200 Hz`, `-66 dBFS`).

### 4.3 JUCE Parity (`src/gui/PluginEditor.{h,cpp}`) & Contracts
- Bind the 6 new parameter IDs (`"pitchDetector"`, `"refPitchDetector"`, `"refDetectionProfile"`, `"refPitchMinHz"`, `"refPitchMaxHz"`, `"refLevelGateDb"`) in `src/gui/PluginEditor.{h,cpp}` following the exact WP-95/WP-96 pattern so `tests/ui_param_coverage.py` passes **70/70** and `-Wswitch` stays clean.
- Update `64 -> 70` in `tests/params_test.c`, `tests/dpf_adapter_test.cpp`, and `tests/dpf_presets_test.cpp` (add roundtrip + legacy sparse-JSON default checks for all 6 new parameters).
- Regenerate `docs/PARAMETERS.md` via `scripts/gen_parameters_doc.py`, update `tests/baseline/params_golden.txt`, and update `docs/SIGNAL_PATHS.md`.

---

## 5. Verification & Acceptance Gates

### 5.1 New & Updated Unit Tests
1. **New test target `pl_pitch_detectors_test` (`tests/pitch_detectors_test.c`, ctest `pitch_detectors`, Label `core`):**
   - **`PD1` — `YIN Fast` (backward-anchored) accuracy & low onset latency:** Synthetic plucks at `30.87 Hz` (weak fund), `41.20 Hz` (weak fund), `123.47 Hz`, `246.94 Hz`; verify pitch accuracy `< 15 ct`, `0` wrong-octave frames, and onset lock `< 72 ms` (B0) / `< 58 ms` (E1) / `< 25 ms` (B2) / `< 15 ms` (B3) — strictly faster than default `YIN`.
   - **`PD2` — `MPM` accuracy, 3-tier speed & threshold mapping:** Same synthetic suite with `PL_DETECT_ALGO_MPM`; verify pitch accuracy `< 15 ct`, `0` wrong-octave frames on weak-fundamental `B0`/`E1` at default `threshold = 0.15`, `220 -> 440 Hz` step lock `< 45 ms`, and monotonic response to `threshold` (`0.05..0.50`).
   - **`PD3` — Live lock-free `YIN <-> YIN Fast <-> MPM` switching under `PL_RT_CHECK`:** Cycle `pl_pitch_detect_setDetector()` through `0 -> 1 -> 2 -> 0` mid-stream every 10 blocks under RT-Alloc-Guard; verify `0` allocations/locks, `0` NaN/Inf, continuous valid pitch.
   - **`PD4` — Independent Input 1 (Main) & Input 2 (Sidechain) routing in `PL_Instance`:** Configure `PL_SRC_REFERENCE` with Input 1 = `Vocal` (`YIN`, `60..1200 Hz`, `-66 dBFS`) singing `220 Hz` and Input 2 = `Bass` (`MPM`, `25..600 Hz`, `-36 dBFS`) playing weak-fundamental `41.2 Hz` (`E1`). Verify Input 2 tracks `41.2 Hz` accurately (NOT blocked by Input 1's `60 Hz` Pitch Min!) while Input 1 tracks `220 Hz` simultaneously, and verify changing Input 2 parameters does NOT alter Input 1's detector state.
   - **`PD5` — High-pitch Whistle path (`> 1200 Hz`) works on all 3 detectors (`YIN`, `YIN Fast`, `MPM`):** Synthetic `2000 Hz` and `3200 Hz` tones with `Pitch Max = 4000 Hz`; all 3 algorithms lock within `< 20 ct`.
   - **`PD6` — `pl_pitch_detect_nominal_sync_ms(detector, profile, minHz)` & `Sidechain` max rule:** Verify all 9 table values (`YIN`: `35/54/52`, `YIN Fast`: `28/40/44`, `MPM`: `24/44/36`) and verify `PL_Instance` in `PL_SRC_REFERENCE` + `Auto` with `Main = MPM Vocal 60 Hz (36 ms)` and `Sidechain = MPM Bass 25 Hz (44 ms)` reports `44 ms` (`2112` samples @ 48 kHz on WSOLA).
2. **Update `tests/detector_sync_test.c` (`DS8..DS10`):**
   - Update `pl_pitch_detect_nominal_sync_ms` calls to 3-argument signature (`PL_DETECT_ALGO_YIN` keeps `52 / 54 / 35 ms` and `2496 / 2592` unchanged!).
   - Add live detector switching check in `DS10`: in `Auto` + `Vocal 60 Hz` WSOLA, switching `PL_PARAM_PITCH_DETECTOR` `YIN -> YIN Fast -> MPM` updates `pl_instance_latency()` cleanly via `pl_poly_swap` (`2496 -> 2112 -> 1728`).
3. **ALL existing tests (`detection`, `deep_pitch`, `bass_tracking`, `high_pitch`, `pitch_octave_stability` `OS1..OS8`/`BP1..BP9`, `staccato_dynamics` `S2b`, `psola_formant_switch` `S2`, `analysis_load`, `package_d`, `router`, `instance`, `factor_source`):**
   - ALL MUST PASS with **zero** threshold changes and **zero** audio-baseline changes!

### 5.2 Full Regression, Real-Audio & Sanitizer Gate
- **Core (`build-core`, `PL_WITH_JUCE=OFF`, `ctest -L core`):** Only the 4 documented pre-existing `main` failures (`psync_mod`, `psola_shift`, `psola_mix`, `package_e`); all detection, sync, staccato, psola_formant_switch, instance, state, router, params (`70/70`), `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (**70/70**), `offline_render`, `instance_render`, and `latency_matrix` tests PASS.
- **Strict Bit-Identity Check:**
  - `git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` MUST be **completely empty**!
  - Only `tests/baseline/params_golden.txt` changes in `tests/baseline/` (64 → 70 params).
- **Real-audio verification (in `tmp/`):** Re-verify on `datasets/`:
  - `YIN Fast`: `Bass High Notes.wav` = `0` full & `0` raw glitches, `Bass Small Riff 1.wav` avg `< 26 ms`, `Bass B0..G2` = `0` wrong frames, `Bass Deep Slap` = `0` full glitches.
  - `MPM`: `Bass Small Riff 1.wav` avg `< 22 ms` & `0` badFirst, `Bass B0..G2` = `0` wrong frames.
- **DPF (`make dpf` + `ctest` in `build-dpf-test`):** `dpf_adapter` (70 params), `dpf_presets` (70-param roundtrip + legacy 64-param load), `dpf_viz` **3/3 PASS**.
- **Sanitizers:** ASan/UBSan on `pl_pitch_detectors_test`, `pl_detector_sync_test`, `pl_pitch_octave_stability_test`, `pl_params_test`, `pl_state_test`, `pl_dpf_adapter_test`, `pl_dpf_presets_test`; TSan (`PL_RACE_STRESS=1`) on `pl_param_race_test` — 0 new errors, leaks, or data races.
- **Commit locally on `feat/package-wp97-switchable-pitch-detectors`; do NOT `git push`.**
