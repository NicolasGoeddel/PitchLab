# WP-86 — High-Pitch & Whistle Detection up to 4 kHz

## Measured Baseline & Prototype Verification (Step 0)

### Current Detector Baseline (`tmp/measure_wp86_whistle.c`, `pitchMaxHz = 2000`)

| Recording (48 kHz) | Ground-Truth Range | Current Match (≤ 50 ct) | > 1200 Hz Match | Octave-Down Errors |
|---|---|---:|---:|---:|
| `datasets/Nicolas Whistle.wav` | 520 … 3605 Hz | `25.6 %` (`278/1086`) | **`0 / 749` (`0.0 %`)** | `255` (−1 oct), `204` (−2 oct) |
| `datasets/Nicolas Whistle Glide.wav` | 375 … 2929 Hz | `52.7 %` (`861/1634`) | **`17 / 728` (`2.3 %`)** | `272` (−1 oct), `169` (−2 oct) |
| `datasets/Nicolas Whistle Fast Riff.wav` | 328 … 2415 Hz | `42.0 %` (`658/1565`) | **`16 / 402` (`4.0 %`)** | `288` (−1 oct) |

**Root causes confirmed in [`src/analysis/pl_pitch_detect.c`](../src/analysis/pl_pitch_detect.c):**
1. `PL_F_MAX_HZ = 1200.0` is hardcoded in `tauMin` (`floor(12000/1200) = 10` samples) and in the hard rejection `f0 <= PL_F_MAX_HZ * 1.1` (`1320 Hz`).
2. `PL_PARAM_PITCH_MAX_HZ` is currently capped at `2000.0 Hz` in `src/core/pl_params.c` (whistles reach `3605 Hz`).
3. At `fsDec = 12 kHz`, a `3600 Hz` whistle only has `3.33` samples per period, so 12-kHz YIN suffers severe lag discretization and locks onto false subharmonics (`f0/2`, `f0/3`, `f0/4`).

### Prototype Verification (`tmp/proto_wp86_v2.c`, Dedicated 48-kHz High-Pitch YIN + Sub-Fundamental Energy Guard)

| Recording | Result with High-Pitch Path (`pitchMaxHz = 4000`) |
|---|---|
| `datasets/Nicolas Whistle.wav` | `97.1 %` overall · **`99.9 %` (`695/696`) above 1200 Hz** |
| `datasets/Nicolas Whistle Glide.wav` | `98.0 %` overall · **`98.2 %` (`700/713`) above 1200 Hz** |
| `datasets/Nicolas Whistle Fast Riff.wav` | **`95.4 %` (`353/370`) above 1200 Hz** (`17` oct errors across 1380 frames) |
| `Nicolas Head Voice.wav` | **`0 / 480`** false high jumps |
| `Nicolas Melisma.wav` | **`0 / 1376`** false high jumps |
| `Nicolas Amazing Grace.wav` | **`0 / 1818`** false high jumps |
| `Nicolas Chest Voice.wav` | **`0 / 745`** false high jumps |
| `Bass E1.wav` / `Bass Fast Riff.wav` | **`0 / 460`** and **`0 / 3206`** false high jumps |
| `Nicolas G4 Many Overtones.wav` | `3 / 1194` isolated single-frame spikes (absorbed to `0` by `octPending` + `Median-5`) |

---

## Goal & Architectural Design

1. **Extend `PL_PARAM_PITCH_MAX_HZ` range from `500..2000 Hz` to `500..4000 Hz`**
   (default stays **`1200.0 Hz`** — zero behavior change for all existing
   presets, vocal/bass paths, and render goldens).
2. **Keep `fMaxHz <= 1200 Hz` 100 % bit-identical** in
   [`src/analysis/pl_pitch_detect.c`](../src/analysis/pl_pitch_detect.c): when
   `hi <= PL_F_MAX_HZ`, the new high-pitch YIN path does **not** run at all
   (`0.0 %` extra FFT CPU, zero diff on `D1–D5`, `bass_tracking`,
   `offline_render`, `instance_render`, `router`, `factor_source`).
3. **Add a preallocated high-rate YIN branch (`fsHigh ≈ 44.1..48 kHz`) active
   only when `fMaxHz > 1200 Hz`:**
   - Dedicated `highRing` fed continuously (one 120-Hz 2nd-order Butterworth
     HPF biquad per sample at `fsHigh`, ~0.5 µs/block, so raising `Pitch Max`
     live from `1200 → 4000 Hz` works immediately with zero priming glitch).
   - Window `winHigh = 512` samples (`10.67 ms` @ 48 kHz), lag range
     `tauMinHigh = max(2, floor(fsHigh / (hi * 1.15)))` (10 samples @ 48 kHz,
     4000 Hz) to `tauMaxHigh = ceil(fsHigh / 450.0)` (107 samples @ 48 kHz,
     covering `450..4400 Hz` with > 1 octave overlap with the 12-kHz path).
   - Single `nfftHigh = 1024` `pl_rfft` cross-correlation (runs at the exact
     same `5.33 ms` hop as the 12-kHz detector; ~2.6 µs via `WP-88b` SIMD FFT
     = **< 0.1 % CPU**!).
   - **Sub-fundamental energy invariant** computed directly from the already
     computed `fftSpecA` power spectrum (zero extra FFT, zero Goertzel loop):
     `subRatio = E(60 Hz .. 0.72 * f0H) / E(60 Hz .. min(6000 Hz, 0.45 * fsHigh))`.
     A genuine high pitch (whistle, flute, piccolo, soprano, violin) has near-zero
     energy strictly below `0.72 * f0H`, whereas a vocal/bass harmonic lock has
     massive energy below `0.72 * f0H`.
4. **Extend DPF `Pitch & Piano` vertical range from `C7` (MIDI 96, 2093 Hz) to
   `C8` (MIDI 108, 4186 Hz)** in [`hosts/dpf/DpfVizStage.cpp`](../hosts/dpf/DpfVizStage.cpp)
   (adjusting default `pitchScroll_` from `0.6667f` to `0.50f` so the initial
   visible vocal window stays centered around C3..C5 while letting users scroll
   up to C8 to watch whistles up to 4 kHz live).

## Hard Constraints (`AGENTS.md`)

- **Pure C11** in `src/analysis/` and `src/core/` (zero JUCE/DPF includes).
- **Zero audio-thread allocations/locks/logs:** All high-band buffers and
  `fftHigh` are preallocated in `pl_pitch_detect_prepare()` and freed in
  `pl_pitch_detect_destroy()`.
- **NO `-march=native`, NO `-ffast-math`, NO `git push`, NO touching
  `third_party/` or `datasets/`, NO Xvfb displays `:99..:106`.**
- **Parameter golden update:** `tests/baseline/params_golden.txt` changes ONLY
  the single line `pitchMaxHz` max from `2000` to `4000` (default `1200`, ID,
  step, target unchanged). `offline_render.txt`, `instance_render.txt`,
  `router`, and `factor_source` must remain **100 % unchanged** (`git diff`
  empty for them).
- **Feature branch:** Create `feat/package-wp86-high-pitch-whistle` from `main`.
  Commit locally once all gates pass; do NOT push.

---

## Step-by-Step Implementation Plan

### Step 1 — Parameter Descriptor, Golden & Docs (`pl_params.c`, `params_golden.txt`, `PARAMETERS.md`)

1. In [`src/core/pl_params.c`](../src/core/pl_params.c) (`[PL_PARAM_PITCH_MAX_HZ]`):
   - Change `max` from `2000.0` to `4000.0` (keep `min = 500.0`, `def = 1200.0`,
     `step = 1.0`, `automatable = 0`, `target = PL_TARGET_DETECTOR`).
2. Update [`tests/baseline/params_golden.txt`](../tests/baseline/params_golden.txt):
   - Line `pitchMaxHz`: `500	2000	1200` → `500	4000	1200`.
   - Confirm `pl_params_test` and `ui_param_coverage.py` pass (no parameter ID
     or choice index changes).
3. Update [`docs/PARAMETERS.md`](PARAMETERS.md):
   - Update `pitchMaxHz` range `500.0 … 2000.0` → `500.0 … 4000.0` and add one
     sentence noting the high-rate whistle/high-pitch path above 1200 Hz.

### Step 2 — High-Pitch YIN Path in `src/analysis/pl_pitch_detect.c`

1. **Constants & Struct fields in `struct PL_PitchDetector`:**
   - Constants:
     - `#define PL_ANALYSIS_WIN_HIGH    ( 512 )` (`10.67 ms` @ 48 kHz)
     - `#define PL_F_HIGH_MIN_HZ        ( 450.0 )` (overlaps 12-kHz path `450..1200 Hz`)
     - `#define PL_F_HIGH_ABS_MAX_HZ    ( 4400.0 )` (`4000 * 1.1` margin)
   - Struct fields (all preallocated in `prepare()`, freed in `destroy()`):
     - `int decimHigh; double fsHigh; float highDecAcc; int highDecPhase;`
     - `int winHigh, tauMinHigh, tauMaxHigh, highBufLen, nfftHigh;`
     - `double hpfHighB0, hpfHighB1, hpfHighB2, hpfHighA1, hpfHighA2, hpfHighZ1, hpfHighZ2;`
     - `float* highRing; float* highWork; long long highCount;`
     - `void* fftHigh;`
     - `double* highDiff; double* highCmndf; double* highPowSpec;`
2. **Lifecycle (`prepare`, `reset`, `destroy`):**
   - `prepare(d, sampleRate)`:
     - `dH = (int)floor(sampleRate / 48000.0 + 0.5); if (dH < 1) dH = 1;`
     - `d->decimHigh = dH; d->fsHigh = sampleRate / (double)dH;`
     - `d->winHigh = PL_ANALYSIS_WIN_HIGH;`
     - `d->tauMinHigh = (int)floor(d->fsHigh / PL_F_HIGH_ABS_MAX_HZ); if (d->tauMinHigh < 2) d->tauMinHigh = 2;`
     - `d->tauMaxHigh = (int)ceil(d->fsHigh / PL_F_HIGH_MIN_HZ); if (d->tauMaxHigh <= d->tauMinHigh) d->tauMaxHigh = d->tauMinHigh + 1;`
     - `d->highBufLen = d->winHigh + d->tauMaxHigh + 2;`
     - `d->nfftHigh = pl_next_pow2(d->winHigh + d->tauMaxHigh);`
     - Ensure shared FFT scratch buffers (`fftBufA`, `fftBufB`, `fftSpecA`,
       `fftSpecB`, `prefixSq`) use `maxNfft = max(nfftLong, nfftShort, nfftHigh)`.
     - Allocate `fftHigh`, `highRing`, `highWork`, `highDiff`, `highCmndf`,
       `highPowSpec`.
     - Design 120-Hz 2nd-order Butterworth HPF on `d->fsHigh` (`fc = min(120.0, 0.40 * fsHigh)`).
   - `reset(d)`:
     - Clear `highDecAcc`, `highDecPhase`, `hpfHighZ1`, `hpfHighZ2`, `highCount`,
       `highRing`, `highWork`.
   - `destroy(d)`:
     - `pl_rfft_destroy(&(*d)->fftHigh)` and `free` all 5 high-band arrays.
3. **Sample Ingestion in `pl_pitch_detect_process()`:**
   - Keep the existing 12-kHz FIR + decimation + HPF/LPF loop completely
     untouched!
   - Alongside it, feed the high-rate stream (sanitized `x`):
     - If `d->decimHigh == 1`, pass `x` directly through the 120-Hz HPF biquad
       (Direct Form II Transposed with `1e-20` denormal flush) and store into
       `d->highRing[(int)(d->highCount % d->highBufLen)]`, `d->highCount++`.
     - If `d->decimHigh > 1` (88.2/96/192 kHz), average `decimHigh` samples into
       `highDecAcc`, then run the 120-Hz HPF biquad and store into `highRing`.
4. **High-Pitch Analysis Helper `pl_analyse_high()`:**
   - Given linearized `highWork[0 .. winHigh + tauMaxHigh - 1]`, `tauMinEff`,
     `tauMaxHigh`:
     - Prefix sum of squares → `E0`, `rmsHigh = sqrt(E0 / winHigh)`.
     - Zero-padded `pl_rfft_forward(d->fftHigh, ...)` on `bufA` (`winHigh`) and
       `bufB` (`winHigh + tauMaxHigh`).
     - Save `highPowSpec[k] = ar*ar + ai*ai` for `k = 0..half` **before**
       multiplying `specA[k] = conj(specA[k]) * specB[k]`.
     - `pl_rfft_backward(d->fftHigh, ...)` → `highDiff[1..tauMaxHigh]` →
       `highCmndf[1..tauMaxHigh]`.
     - Standard YIN first local minimum below `thr` (or global min in
       `[tauMinEff, tauMaxHigh]`) + parabolic interpolation on unnormalized
       `highDiff[tau0 - 1 .. tau0 + 1]` → `f0H = fsHigh / tauRef`,
       `cH = clamp(1 - highCmndf[tau0], 0, 1)`.
     - Compute `subRatio = E(60 Hz .. 0.72 * f0H) / E(60 Hz .. min(6000 Hz, 0.45 * fsHigh))`
       from `highPowSpec[]` (guard `eTot <= 1e-18 → subRatio = 1.0`).
5. **Integration in `pl_analyse_frame()`:**
   - **Exact Bit-Identity Guard:** Read `hi = PL_ATOMIC_LOAD_RLX(&d->fMaxHz)`.
     - Only compute `rmsHigh` (and bypass silence skip if `rmsHigh >= rmsGate`)
       when `hi > PL_F_MAX_HZ && d->highCount >= (long long)d->highBufLen`.
     - When `hi <= PL_F_MAX_HZ`: **zero** high-band code executes; existing
       behavior is 100 % bit-identical!
   - When `hi > PL_F_MAX_HZ && d->highCount >= (long long)d->highBufLen`:
     - Linearize `d->highRing` into `d->highWork` (latest `highBufLen` samples,
       with `1e-20f` denormal flush).
     - Effective minimum lag:
       `tauMinHighEff = max(d->tauMinHigh, (int)floor(d->fsHigh / (hi * 1.15)))`.
       Clamp `tauMinHighEff` to `< d->tauMaxHigh`.
     - Run `pl_analyse_high(...)` → `f0H, cH, rH, subRatio`.
     - `highOK = (cH >= gateVal) && (rH >= rmsGate) && isfinite(f0H) && (f0H >= PL_F_HIGH_MIN_HZ) && (f0H <= hi * 1.1) && (f0H <= 0.45 * d->fsHigh) && (subRatio < 0.15)`.
     - Selection rule (applied to `(voiced, cand, confidence, rms)` **before**
       the `[lo, hi]` gate and before `octPending` / `Median-5` / 1-pole
       smoothing):
       ```c
       if (highOK) {
           int takeHigh = 0;
           if (!voiced) {
               if ((f0H > PL_F_MAX_HZ && subRatio < 0.15)
                   || (subRatio < 0.10 && cH >= 0.80))
                   takeHigh = 1;
           } else if (f0H > PL_F_MAX_HZ * 0.95) {
               if (subRatio < 0.08 && cH >= 0.88)
                   takeHigh = 1;
           } else if (f0H > cand * 1.80) {
               if (subRatio < 0.05 && cH >= 0.93 && cH > confidence + 0.02)
                   takeHigh = 1;
           }
           if (takeHigh) {
               cand = f0H;
               confidence = cH;
               rms = rH;
               voiced = 1;
           }
       }
       ```
     - Note on `setMinHz()`: remove the stale `maxHz > 1200.0f` special-case
       check on line 539 (already redundant with line 537 `maxHz <= minHz`).

### Step 3 — Extend DPF `Pitch & Piano` Range to `C8` (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

1. In [`hosts/dpf/DpfVizStage.cpp`](../hosts/dpf/DpfVizStage.cpp):
   - Line 890: `const int fullLo = 24, fullHi = 108;` (`C1` to `C8 = 4186 Hz`),
     updating the two comments (`C1..C8`).
2. In [`hosts/dpf/DpfVizStage.hpp`](../hosts/dpf/DpfVizStage.hpp):
   - Update comment `/* Vertical pitch-axis scroll (0 = C1, 1 = C8). */` and
     default `float pitchScroll_ = 0.50f;` (keeps initial visible vocal range
     centered on ~C3..C5).

### Step 4 — Automated Tests (`tests/high_pitch_test.c`, `tests/CMakeLists.txt`)

Add a new C11 test target `pl_high_pitch_test` (`ctest` name `high_pitch`,
Label `core`, linked with `pl_analysis`, `pl_fft`, `pl_dsp`, `m`, RT-guard
enabled) with **zero dependency on `datasets/`** (pure deterministic synthetic
signals + optional bonus check on real WAVs if present, or synthetic-only in
`ctest` plus real-WAV verification run in `tmp/`):

- **HP1 — Synthetic High-Pitch Sweep & Tones (48 kHz & 44.1 kHz & 96 kHz):**
  - Pure sine & flute-like (H1 + 0.15·H2) tones at `1350, 1800, 2400, 3100, 3600, 3950 Hz`
    with `pitchMaxHz = 4000`:
    - Assert voiced = 1, `|1200 * log2(f0 / trueHz)| <= 15 cents`, `0` octave
      errors, valid `midiNote` up to `B7 (107)`, `0` RT-guard violations.
  - Continuous upward & downward whistle glide `600 Hz → 3600 Hz → 600 Hz`
    (smooth crossing of the 1200 Hz crossover!):
    - Assert `>= 95 %` voiced frames within `±50 cents` and `0` octave drops.
  - Test at `44100 Hz`, `48000 Hz`, AND `96000 Hz` (verifies `decimHigh = 1`
    and `decimHigh = 2`!).
- **HP2 — Bit-Identity at Default `pitchMaxHz = 1200 Hz`:**
  - Verify `pitchMaxHz = 1200` rejects `1800 Hz` and `3000 Hz` (unvoiced or
    bounded `<= 1200 Hz`), and verify a `220 Hz` vocal harmonic signal yields
    **bit-identical** `f0`, `confidence`, `midiNote`, `cents` compared against
    `pitchMaxHz = 1200` baseline.
- **HP3 — Vocal & Bass Harmonic-Guard at `pitchMaxHz = 4000 Hz`:**
  - Rich sawtooth/formant-shaped vocal signals (`110 Hz`, `220 Hz`, `392 Hz G4`
    with strong 2nd–6th harmonics in `1300..3000 Hz`) and `41.2 Hz E1` bass
    with `pitchMaxHz = 4000`:
    - Assert `0` false jumps above `1200 Hz` and steady pitch within `±20 cents`
      of true fundamental!
- **HP4 — Breath-Noise / Low-Rumble Immunity:**
  - `2800 Hz` whistle (`0.08` amp) mixed with `60 Hz` mic rumble (`0.12` amp):
    - Assert `pitchMaxHz = 4000` still locks onto `2800 Hz` (`±25 cents`),
      proving the 120-Hz high-band HPF works!
- **HP5 — Real Whistle & Guard WAV Verification (`tmp/verify_wp86_wavs.c`):**
  - Run the real compiled `pl_pitch_detect` (NOT a prototype!) on all 3 real
    whistle WAVs (`datasets/Nicolas Whistle*.wav`) AND all 7 vocal/bass WAVs
    at `pitchMaxHz = 4000` and record exact measured metrics in `docs/STATUS.md`!
    Target gates on real WAVs:
    - `Nicolas Whistle.wav`: `> 1200 Hz` match `>= 95 %`
    - `Nicolas Whistle Glide.wav`: `> 1200 Hz` match `>= 95 %`
    - `Nicolas Whistle Fast Riff.wav`: `> 1200 Hz` match `>= 90 %`
    - Vocal/Bass guard WAVs (`Head Voice`, `Melisma`, `Amazing Grace`, `Chest Voice`,
      `G4 Many Overtones`, `Bass E1`, `Bass Fast Riff`): `0` false high-pitch
      locks (`<= 1` isolated frame allowed on `G4`).

### Step 5 — Mandatory Builds, Sanitizers, Docs & Local Commit

1. Build & test core + DPF + JUCE (if enabled):
   - `high_pitch`, `pitch_detect`, `bass_tracking`, `params`, `ui_param_coverage`
     (if JUCE/Python active), `dpf_adapter`, `dpf_viz`, `offline_render`,
     `instance_render`, `router`, `factor_source`, `analysis_load`, `rt_load`.
2. **ASan/UBSan** run on `pl_high_pitch_test`, `pl_pitch_detect_test`,
   `pl_bass_tracking_test`, `pl_dpf_viz_test` (0 errors, 0 leaks, 0 RT-guard
   hits).
3. Verify `git diff -- tests/baseline/` shows **ONLY** the 1-line `pitchMaxHz`
   max change (`2000 → 4000`) in `params_golden.txt` (zero changes in
   `offline_render.txt` or `instance_render.txt`).
4. Update `ROADMAP.md` (`WP-86` → `✅️` in §4, §5, §8) and `docs/STATUS.md` with
   the exact measured WAV + synthetic numbers and CPU check.
5. Commit locally on `feat/package-wp86-high-pitch-whistle` (NO `git push`).
