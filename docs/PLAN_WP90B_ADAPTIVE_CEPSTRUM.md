# Plan WP-90b: Pitch-Adaptive Cepstrum Lifter & O(N) Sliding Peak Window

**Branch:** `feat/package-wp90b-adaptive-cepstrum` (branch off `main`)
**Dependencies:** WP-60 (`pl_formant`), WP-89 (`DpfVizStage` Vocoder Cepstrum UI), WP-90 (Phase Vocoder Formant Preserve Cleanup)
**Scope:** Automatic pitch-adaptive cepstrum envelope smoothing in `pl_formant` (no new host parameters, graceful `f0 = 0` fallback) + preallocated O(N) sliding max-filter + wiring in `sparta_pitch_shift`, `pl_poly_engine`, and `DpfVizStage`.

---

## 0. Problem & Step-0 Measured Evidence

### Root Cause
`pl_formant` (`src/dsp/pl_formant.{h,c}`) currently uses fixed time/frequency geometry:
- `PL_FORMANT_LIFTER_TIME_SEC = 256 / 48000 = 5.3333 ms` (corresponds to `1 / 0.005333 = 187.5 Hz`)
- `PL_FORMANT_PEAK_WIN_HZ = 6 * 48000 / 4096 = 70.3125 Hz` (total sliding max-filter width `140.625 Hz`)

This works well for baritone/bass voices up to ~C3–D3 (`f0 <= ~140 Hz`), where harmonic spacing is narrower than the `140.6 Hz` peak window and fundamental period `1/f0 > 5.33 ms`.

For higher vocals (`C4 = 262 Hz`, `E4 = 330 Hz`, `G4 = 392 Hz`, `Head Voice ~500 Hz`), the harmonic spacing far exceeds `140.6 Hz` and `1/f0 << 5.33 ms`. Consequently:
1. The `±70.3 Hz` max-filter leaves wide empty valleys between harmonics.
2. Pitch ripple passes straight through the 5.33 ms cepstrum lifter, carving **30–99 dB notches** into both the `env[]` formant curve and `peakEnv[]` harmonic-prominence reference.
3. The DPF `Spectrum & Formant` analyzer (`DpfVizStage`) visibly shows jagged harmonic teeth instead of a smooth vocal-tract envelope on C4/G4 voices.

### Step-0 Measurements (Before Implementation)

#### Real Vocal WAVs (`tmp/proto_wp90b.c`, `N = 4096`, `48 kHz`, real `pl_pitch_detect` `f0`)
Max inter-harmonic valley dip in `pl_formant_estimate()` output (`Fixed = 5.333 ms / ±70.3 Hz` vs `Adapt = min(5.333 ms, 0.75/f0) / max(70.3 Hz, 0.55*f0)`):

| WAV | Detected `f0` | Fixed `maxDip` | Adaptive `maxDip` | Adaptive `(lifter / peakWin)` |
|---|---:|---:|---:|---|
| `datasets/Nicolas Chest Voice.wav` | 243.3 Hz | 13.3 dB | **4.2 dB** | 3.08 ms / ±134 Hz |
| `datasets/Nicolas E4 Grace.wav` | 288.1 Hz | 27.0 dB | **3.0 dB** | 2.60 ms / ±158 Hz |
| `datasets/Nicolas Vowel A (D2 to A4).wav` | 321.1 Hz | 32.5 dB | **3.2 dB** | 2.34 ms / ±177 Hz |
| `datasets/Nicolas G4 Many Overtones.wav` | 406.4 Hz | 32.0 dB | **3.2 dB** | 1.85 ms / ±224 Hz |
| `datasets/Nicolas Head Voice.wav` | 498.9 Hz | 43.7 dB | **1.4 dB** | 1.50 ms / ±274 Hz |

#### Synthetic Lorentz Vowel (`tmp/proto_wp90b_e2e.c`, Formants `700 / 1200 Hz`, `bw = 100 Hz`, `N = 4096`, `48 kHz`)

| Pitch | `f0` | Fixed `(256 / 6)` `maxDip` | Adaptive `(lifterLen / peakWin)` | Adaptive `maxDip` |
|---|---:|---:|---|---:|
| C3 | 130.81 Hz | 1.48 dB | `(256 / 6)` (unchanged) | **1.45 dB** |
| C4 | 261.63 Hz | 30.88 dB | `(138 / 12)` | **0.00 dB** |
| G4 | 392.00 Hz | 76.94 dB | `(92 / 18)` | **0.00 dB** |
| C5 | 523.25 Hz | 89.96 dB | `(69 / 25)` | **0.00 dB** |
| A5 | 880.00 Hz | 99.14 dB | `(41 / 41)` | **0.00 dB** |

#### O(N) Sliding Max-Filter Verification (`tmp/proto_wp90b_e2e.c`)
Preallocated monotonic deque (`int maxDeque[n2 + 1]`) verified **0 mismatches** (100 % bit-exact) against the naive nested loop across `W in {1, 6, 15, 30, 256, 2049}` including negative and `NaN` inputs.

---

## 1. Strict Guardrails & Non-Goals

- **No new host parameters:** Automatic pitch-adaptation with graceful `f0 = 0` fallback (user decision). Do NOT touch `src/core/pl_params.{c,h}`, `docs/PARAMETERS.md`, or `tests/baseline/params_golden.txt`.
- **Pure C11 in `src/dsp/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero allocations, zero locks, zero logging in `pl_formant_set_f0()`, `pl_formant_estimate()`, `sparta_pitchShift_setDetectedF0()`, and `pl_poly_engine_process()`.
- **No `-march=native`, no `-ffast-math`.**
- **Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.**
- **Baseline golden invariant:** `Formant = Ignore` and `f0 <= 0` paths remain **100 % bit-identical**. All existing golden files (`tests/baseline/*`) MUST remain untouched. If any golden test deviates, **STOP** and report the exact delta before changing any baseline file.
- **No `git push`.** Commit locally on `feat/package-wp90b-adaptive-cepstrum` only.

---

## 2. Detailed Implementation Design

### 2.1 Adaptive Geometry & API in `src/dsp/pl_formant.h`

Add four documented constants right after `PL_FORMANT_PEAK_WIN_HZ`:

```c
/**
 * Pitch-adaptive Cepstrum-Geometrie (WP-90b):
 * Bei Grundtoenen oberhalb ~140 Hz sind die Teilton-Luecken breiter als
 * +-70,3 Hz und die Periode kuerzer als 5,33 ms. Lifter und Max-Filter
 * folgen dann automatisch dem Grundton f0:
 *   lifterSec = clamp(min(PL_FORMANT_LIFTER_TIME_SEC, 0.75 / f0),
 *                     PL_FORMANT_ADAPT_LIFTER_MIN_SEC, ...)
 *   peakWinHz = clamp(max(PL_FORMANT_PEAK_WIN_HZ, 0.55 * f0),
 *                     ..., PL_FORMANT_ADAPT_PEAK_MAX_HZ)
 * Fuer f0 <= 0 (unvoiced, Akkorde, ohne Detektor) und tiefe Stimmen
 * (<= ~127 Hz) bleibt die feste Geometrie bit-identisch aktiv.
 */
#define PL_FORMANT_ADAPT_LIFTER_PERIOD   ( 0.75f )
#define PL_FORMANT_ADAPT_LIFTER_MIN_SEC  ( 36.0f / 48000.0f )  /* 0.75 ms (~1 kHz) */
#define PL_FORMANT_ADAPT_PEAK_RATIO      ( 0.55f )
#define PL_FORMANT_ADAPT_PEAK_MAX_HZ     ( 500.0f )
```

Add two public functions after `pl_formant_set_sample_rate()`:

```c
/**
 * Setzt den erkannten Grundton f0 in Hz fuer die pitch-adaptive
 * Cepstrum-Geometrie (WP-90b). Werte <= 0 oder nicht-endlich stellen die
 * feste Geometrie (5,333 ms / +-70,3 Hz) wieder her.
 * Allokationsfrei, deterministisch, im Audio-Thread aufrufbar (O(1) wenn
 * lifterLen unveraendert bleibt).
 */
void pl_formant_set_f0(PL_Formant* f, float f0Hz);

/** Zuletzt gesetzter Grundton in Hz (0.0f = feste Geometrie). */
float pl_formant_get_f0(const PL_Formant* f);
```

### 2.2 Implementation in `src/dsp/pl_formant.c`

1. **Struct fields in `struct PL_Formant`:**
   - Add `float f0Hz;` (default `0.0f`).
   - Add `int* maxDeque;` (preallocated to `(size_t)(n2 + 1) * sizeof(int)` in `pl_formant_prepare()`, freed and nulled in `pl_formant_free_buffers()`).

2. **Geometry update helper `pl_formant_update_geometry(PL_Formant* f, int forceWeights)`:**
   - Determine `lifterSec` and `peakHz`:
     ```c
     float lifterSec = PL_FORMANT_LIFTER_TIME_SEC;
     float peakHz    = PL_FORMANT_PEAK_WIN_HZ;
     if (isfinite(f->f0Hz) && f->f0Hz > 0.0f) {
         const float adaptLifter = PL_FORMANT_ADAPT_LIFTER_PERIOD / f->f0Hz;
         const float adaptPeak   = PL_FORMANT_ADAPT_PEAK_RATIO * f->f0Hz;
         if (adaptLifter < lifterSec)
             lifterSec = adaptLifter;
         if (lifterSec < PL_FORMANT_ADAPT_LIFTER_MIN_SEC)
             lifterSec = PL_FORMANT_ADAPT_LIFTER_MIN_SEC;
         if (adaptPeak > peakHz)
             peakHz = adaptPeak;
         if (peakHz > PL_FORMANT_ADAPT_PEAK_MAX_HZ)
             peakHz = PL_FORMANT_ADAPT_PEAK_MAX_HZ;
     }
     ```
   - Compute `newLifterLen` using `lroundf(sr * lifterSec)` with existing clamps (`maxLifter = fftSize / PL_FORMANT_LIFTER_MAX_DIV`, `<= n2`, `>= PL_FORMANT_LIFTER_MIN` if `<= maxLifter`, `>= 1`).
   - Compute `newPeakWin` using `lroundf(peakHz * (float)f->fftSize / sr)` with existing clamps (`[1 .. maxPeakWin]` where `maxPeakWin = max(1, fftSize / 16)`).
   - **Fast path:** Always update `f->peakWin = newPeakWin`. Only update `f->lifterLen` and recompute `f->lifterW[0..newLifterLen]` if `forceWeights || newLifterLen != f->lifterLen`.
   - Call `pl_formant_update_geometry(f, 1)` in `pl_formant_prepare()` and `pl_formant_set_sample_rate()`.
   - Call `pl_formant_update_geometry(f, 0)` in `pl_formant_set_f0()` and `pl_formant_reset()`.

3. **`pl_formant_set_f0()` / `pl_formant_get_f0()` / `pl_formant_reset()`:**
   - `pl_formant_set_f0(f, f0Hz)`: sanitize `float clean = (isfinite(f0Hz) && f0Hz > 0.0f) ? f0Hz : 0.0f;`. If `clean == f->f0Hz`, return immediately (O(1) fast path!). Otherwise store `f->f0Hz = clean;` and call `pl_formant_update_geometry(f, 0)`.
   - `pl_formant_reset(f)`: also clear `f->f0Hz = 0.0f;` and call `pl_formant_update_geometry(f, 0);` so reset instances return cleanly to fixed geometry.

4. **O(N) Monotonic-Deque Sliding Max-Filter in `pl_formant_estimate()`:**
   - Replace the naive O(N·W) nested loop at lines 332–355 with the preallocated monotonic deque using `f->maxDeque` (with NULL guard falling back to naive only if `maxDeque == NULL`, though `prepare()` guarantees non-NULL):
     ```c
     static inline float pl_formant_clean_mag(float x)
     {
         return (x > 0.0f) ? x : 0.0f;
     }
     ```
     ```c
     const int W = (f->peakWin >= 1) ? f->peakWin : 1;
     int* const dq = f->maxDeque;
     int head = 0;
     int tail = 0;
     int r;
     const int initHi = (W < n2) ? W : n2;

     for (r = 0; r <= initHi; r++) {
         const float vr = pl_formant_clean_mag(mag[r]);
         while (head < tail && pl_formant_clean_mag(mag[dq[tail - 1]]) <= vr)
             tail--;
         dq[tail++] = r;
     }
     for (k = 0; k <= n2; k++) {
         const int hi = k + W;
         const int lo = k - W;
         float mx;

         if (k > 0 && hi <= n2) {
             const float vhi = pl_formant_clean_mag(mag[hi]);
             while (head < tail && pl_formant_clean_mag(mag[dq[tail - 1]]) <= vhi)
                 tail--;
             dq[tail++] = hi;
         }
         while (head < tail && dq[head] < lo)
             head++;
         mx = (head < tail) ? pl_formant_clean_mag(mag[dq[head]]) : 0.0f;
         env[k] = mx;
         if (f->peakEnv != NULL && f->peakEnv[ch] != NULL)
             f->peakEnv[ch][k] = mx;
     }
     ```
   - Complexity: strictly `<= 2*(n2 + 1)` comparisons regardless of `W` (at `W = 41`, ~30× fewer comparisons than naive; even at `W = 6`, ~6× fewer).
   - Numerics: 100 % bit-exact equivalent to the naive loop for all float inputs including `0.0f`, negative values, and `NaN`.

### 2.3 Engine Bridge in `src/dsp/sparta_pitch_shift.{h,c}`

- Declare in `src/dsp/sparta_pitch_shift.h` (next to `sparta_pitchShift_setFormantMode`):
  ```c
  /**
   * Uebergibt der internen Cepstrum-Formant-Stufe den erkannten Grundton f0
   * in Hz (WP-90b). Werte <= 0 aktivieren die feste Geometrie (Fallback).
   * Allokationsfrei, im Audio-Thread aufrufbar; bei FORMANT_IGNORE ohne Wirkung.
   */
  void sparta_pitchShift_setDetectedF0(void* hSmb, float f0Hz);
  ```
- Implement in `src/dsp/sparta_pitch_shift.c`:
  ```c
  void sparta_pitchShift_setDetectedF0(void* hSmb, float f0Hz)
  {
      sparta_pitchShift_data *h = (sparta_pitchShift_data*)(hSmb);
      if (h == NULL || h->formant == NULL)
          return;
      pl_formant_set_f0(h->formant, f0Hz);
  }
  ```
- In `sparta_pitchShift_reset(void* hSmb)`:
  Add `if (h->formant != NULL) pl_formant_set_f0(h->formant, 0.0f);` so reactivated voices start with clean fixed geometry until the next active frame provides `f0`.

### 2.4 Wiring in `src/dsp/pl_poly_engine.c`

In the Phase Vocoder voice branch (right before `sparta_pitchShift_apply(vo->engine, ...)` around line 2854):

```c
sparta_pitchShift_setDetectedF0(
    vo->engine,
    (eng->detVoiced && eng->detF0 > 0.0f) ? eng->detF0 : 0.0f);
sparta_pitchShift_apply(vo->engine, vo->factor,
                        PL_POLY_FRAME_SIZE,
                        (float*)voiceIn,
                        eng->voiceFrame[0]);
```

Notes:
- `eng->detF0` is already smoothed and octave-jump-protected in `pl_poly_engine_set_detected_f0_ex()`.
- When `eng->detVoiced == 0` (silence, unvoiced consonants, polyphonic chords without clear fundamental, or callers that never invoke `pl_poly_engine_set_detected_f0`), `0.0f` is passed -> bit-identical fixed geometry.
- `pl_multires.c` runs its internal vocoder instances with `SPARTA_PITCH_SHIFT_FORMANT_IGNORE` (Multi-Res uses LPC/NN for formants), so no change is needed in `pl_multires.c`.

### 2.5 UI Synchronization in `hosts/dpf/DpfVizStage.cpp`

In `DpfVizStage::computeSpectra()`, inside the `if (isVocoder)` -> `if (cepActive)` -> `if (cepFormant_ != nullptr)` block (around line 504), set the detected `f0` right before `pl_formant_estimate`:

```cpp
pl_formant_set_f0(cepFormant_,
                  (ui.voiced != 0 && ui.f0 > 0.0f) ? ui.f0 : 0.0f);
pl_formant_estimate(cepFormant_, 0, magIn);
```

This keeps the `Cepstrum` curve drawn in `Spectrum & Formant` 1:1 synchronized with the DSP engine on high vocals, with zero audio-thread CPU cost.

---

## 3. Verification & Acceptance Gates

### 3.1 Unit & Integration Tests (`tests/formant_test.c`)
Keep all existing checks `H1–H3`, `P1–P6` passing with zero threshold relaxations, and add **`P7` (WP-90b Adaptive Cepstrum & O(N) Max-Filter)**:

- **P7a — High-pitch smoothness:** Synthetic Lorentz vowels (`F1 = 700 Hz, F2 = 1200 Hz, bw = 100 Hz`, `N = 4096, 48 kHz`) at `f0 = 261.63 Hz (C4)`, `392.00 Hz (G4)`, `523.25 Hz (C5)`, and `880.00 Hz (A5)`:
  - With `pl_formant_set_f0(f, f0)`: max inter-harmonic valley dip (midpoints between harmonics `h = 1..5`, `fHi <= 3500 Hz`) MUST be **`< 3.0 dB`** (vs `> 25 dB` fixed).
  - Verify `pl_formant_lifter_len(f)` and `pl_formant_peak_win(f)` shrink/grow as expected and obey `PL_FORMANT_ADAPT_LIFTER_MIN_SEC` and `PL_FORMANT_ADAPT_PEAK_MAX_HZ` clamps at extreme `f0 = 3000 Hz`.
- **P7b — Fallback & low-pitch bit-identity:**
  - `pl_formant_set_f0(f, 0.0f)`, `pl_formant_set_f0(f, -200.0f)`, `pl_formant_set_f0(f, NAN)`, and `pl_formant_set_f0(f, 120.0f)` MUST produce **bit-identical** (`memcmp == 0`) `env[]` and `peakEnv[]` to a fresh untouched `PL_Formant` instance (`lifterLen = 256, peakWin = 6` at `4096/48k`).
  - Calling `pl_formant_set_f0(f, 400.0f)` then `pl_formant_reset(f)` MUST restore `pl_formant_get_f0(f) == 0.0f` and `lifterLen = 256, peakWin = 6`.
- **P7c — O(N) sliding max-filter bit-identity:**
  - Compare `pl_formant_peak_envelope()` against a local reference naive sliding-max loop across `f0 = 0 Hz (W = 6)`, `f0 = 392 Hz (W = 18)`, and `f0 = 880 Hz (W = 41)` on a test spectrum containing zeros, negative values, and `NaN`: **0 bit mismatches**.
- **P7d — End-to-end Vocoder Formant Preserve at G4 (`392 Hz`):**
  - Run `sparta_pitchShift` (`N = 4096, osamp = 4, 48 kHz, FORMANT_PRESERVE`) with `sparta_pitchShift_setDetectedF0(h, 392.0f)` on the 392-Hz Lorentz vowel at `-12 st` and `-7 st`:
    - Runs under `PL_RT_GUARD` (including `sparta_pitchShift_setDetectedF0` with pitch sweeps inside the guarded region) -> **0 allocations, 0 locks**.
    - All output samples finite, RMS within sane bounds, deterministic byte-identity across two independent runs.
    - Harmonic sharpness `M5 >= 18.0 dB` at `-12 st` (no smearing).
    - Also verify `sparta_pitchShift_reset(h)` resets `f0` to `0.0f` cleanly.

### 3.2 DPF Visualization Test (`tests/dpf_viz_test.cpp`)
- Extend `V3` (or add `V3b`): feed a 398-Hz harmonic tone (`G4`) into `DpfVizStage` in Phase Vocoder + `Formant = Preserve` mode with `ui.voiced = 1, ui.f0 = 398.0f`, and verify the drawn `Cepstrum` envelope stays smooth between `398 Hz` and `796 Hz` (valley dip `< 8.0 dB` at midpoint `~597 Hz`), while `V3` existing checks stay green.

### 3.3 Real-WAV Verification (Scratch in `tmp/`)
Run a quick verification binary in `tmp/verify_wp90b.c` (do NOT commit `tmp/`) on the 5 real vocal WAVs (`Chest Voice`, `E4 Grace`, `Vowel A`, `G4 Many Overtones`, `Head Voice`):
1. Confirm adaptive `pl_formant_estimate()` valley dips match Step-0 (`<= 5 dB` across all 5 WAVs vs `13–44 dB` fixed).
2. Confirm end-to-end Phase Vocoder `Formant = Preserve` at `-12 st` on `Nicolas E4 Grace.wav` and `Nicolas G4 Many Overtones.wav` produces finite, clean output and report before/after flatness and `<250 Hz` bass share in `docs/STATUS.md`.

### 3.4 Regression & Sanitizer Gate
- Core tests: `formant`, `ab_null`, `offline_render`, `instance_render`, `hop_stagger_test`, `package_e`, `multires`, `router`, `factor_source`, `load_profile`, `overload`.
- DPF build + tests: `make dpf` (Release) and `dpf_adapter`, `dpf_viz`.
- ASan + UBSan on `pl_formant_test` and `dpf_viz_test` (0 errors, 0 leaks, 0 RT-guard violations).
- Confirm `git diff -- tests/baseline/` is **completely empty**.

---

## 4. Documentation & Commit

1. Update `docs/STATUS.md` with a concise WP-90b entry including the before/after valley-dip & real-WAV table.
2. Update `ROADMAP.md`: mark `WP-90b` as `✅️` in the heading, §5 Feature-Fahrplan, and §8 Status table.
3. Commit locally on `feat/package-wp90b-adaptive-cepstrum` (no `git push`).
