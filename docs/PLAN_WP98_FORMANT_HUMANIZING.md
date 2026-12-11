# Plan WP-98: Per-Voice Formant Humanizing & 16-Voice Humanizer Upgrade

**Branch:** `feat/package-wp98-formant-humanizing` (branch off `main`)
**Dependencies:** WP-82 (`pl_humanize`), WP-60/90/90b (`pl_formant`, `sparta_pitch_shift`), WP-61/62/88c (`pl_lpc`, `pl_fft`, `pl_simd_math`), WP-94 (`hosts/dpf` Preset System)
**Enables:** WP-99 (*Multi-Voice Free "Fixed Stack" & Unison-Chorus*, 1–16 voices without pitch detection)

**Scope & User-Approved Design Decisions:**
1. **Per-Voice Formant Spread (`0..12 %`, Default `0 %`):** Append **1 new host parameter** strictly at the end of `PL_ParamId` (`70 -> 71`, `PL_PARAM_HUMANIZE_FORMANT_SPREAD` / `"humanizeFormantSpread"`), scaled by master `Humanize` (`humanizeAmount`). At default `0 %` (or `Humanize = 0 %`), every engine executes the **100 % bit-identical** legacy path.
2. **All Voices Treated Equally (No Voice-0 Anchor):** Unlike micro-timing (where voice 0 stays tighter for chord punch), **all voices `0..15` receive equal, symmetric formant spread** around `0 %` (the user uses `Dry/Wet` when they want the unaltered original vocal). A deterministic 16-voice symmetric base grid ensures balanced `[-1, +1]` coverage for every active voice count (`N = 2, 3, 4, 8, 16`) plus subtle per-onset jitter (`±25 %`) on note/chord triggers, smoothed cleanly over `30 ms` (no slow mid-note formant wobble).
3. **Pitch-Detection-Free & 0 ms Extra Latency:** Formant spread is multiplicative (`beta = 1.0 + pct / 100.0`), which is naturally scale-invariant across low and high vocal registers (a `±4 %` shift equals `±68 ct` on F1, F2, and F3 regardless of F0). It requires **no pitch detection** and adds **0 ms latency**, making it directly compatible with WP-99 *Multi-Voice Free / Unison-Chorus*.
4. **All 5 Pitch Motors Covered (when `Formant Mode == Preserve`):**
   - **Phase Vocoder (`VOCODER`):** Linear interpolation of the already-computed Cepstrum synthesis envelope `gFormantSynEnv` at fractional bin `k / beta` into a preallocated `gFormantWarpedEnv` buffer (~`0.38 µs/128-sample frame`, `0.1 %` CPU @ 8v / `0.2 %` @ 16v). Existing frame energy conservation (`anaEnergy / e1`) preserves exact loudness.
   - **All 4 LPC Engines (`PSOLA`, `PSYNC`, `WSOLA`, `MULTIRES`):** Fast **`SpecWarp512` → Standard SIMD IIR** path inside `PL_Lpc` (~`5.57 µs/frame` = **`1.7 %` CPU @ 8v / `3.3 %` @ 16v**, **6.7× faster** than the existing 512-tap FIR `lpc_build_ir` which took `22.4 %` @ 16v!). Mathematically guaranteed strictly stable via Wiener-Khinchin/Levinson-Durbin, continuous through `beta = 1.0` with **zero IIR↔FIR switching clicks**, and composes cleanly with `Formant Lock < 100 %`.
   - When `Formant Mode == Off (Ignore)`, formant processing remains completely bypassed (`0 %` extra CPU); the DPF UI displays a subtle muted hint if `Formant Spread > 0 %` while `Formant Mode != Preserve`.
5. **16-Voice Humanizer Upgrade (`PL_HUMANIZE_MAX_VOICES: 8 -> 16`):** Upgrade `pl_humanize` and `PL_UiState` humanizer arrays from `8` to `16` voices (`uint16_t activeMask`) now so WP-99 (*Multi-Voice Free / Unison-Chorus* up to 16 voices) and 16-voice MIDI Poly work seamlessly without touching `pl_humanize` again.

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/` MUST be pure C11 (no C++, no JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O. All FFT plans and scratch buffers preallocated in `create()`/`prepare()`.
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, or existing audio goldens (`tests/baseline/ab_null*`, `offline_render*`, `instance_render*`, `staccato_dynamics*`).
- **Xvfb:** NEVER touch displays `:99..:106` (user's live DAW). Use e.g. `:95` for headless UI screenshots.
- No `git push`.

---

## 0. Phase-0 Empirical Evaluation Summary (Pre-Measured in `tmp/wp98_bench*.c`)

Benchmarked at `48 kHz`, `128-sample` frames (`2667 µs` real-time budget), `LPC order = 64` (PitchLab default), `-O2`:

### 0.1 CPU Cost per 128-Sample Frame (1 / 8 / 16 Voices)

| Synthesis Path | 1 Voice | 8 Voices (% of 1 core) | 16 Voices (% of 1 core) | Notes |
|---|---:|---:|---:|---|
| `pl_lpc` Standard SIMD IIR (`beta = 1.0` baseline) | `1.30–1.94 µs` | `10.4–15.5 µs` (`0.4–0.6 %`) | `20.8–31.0 µs` (`0.8–1.2 %`) | Bit-identical default bypass |
| **`SpecWarp512` + Standard SIMD IIR (Selected)** | **`5.57 µs`** | **`44.5 µs` (`1.7 %`)** | **`89.1 µs` (`3.3 %`)** | **6.7× faster than FIR; guaranteed stable; zero topology switch** |
| Per-sample Bilinear Warped IIR *(rejected)* | `17.66 µs` | `141.3 µs` (`5.3 %`) | `282.5 µs` (`10.6 %`) | Serial 64-stage allpass dependency prevents SIMD |
| Existing `pl_lpc` 512-tap FIR (`lpc_build_ir`) *(rejected for spread)* | `37.36 µs` | `298.9 µs` (`11.2 %`) | `597.8 µs` (`22.4 %`) | Too heavy for 8–16 polyphonic voices; kept only for legacy `Formant Lock < 100 %` |
| **Phase Vocoder `gFormantSynEnv(k / beta)` (2049 bins)** | **`0.38 µs`** *(amortized over 1024-samp hop)* | **`3.0 µs` (`0.1 %`)** | **`6.0 µs` (`0.2 %`)** | Practically free |

### 0.2 Formant Shift Accuracy (`SpecWarp512` & Phase Vocoder Cepstrum)

Measured on synthetic vocal formants `/a/` (`730 / 1090 / 2440 Hz`) and `/i/` (`270 / 2290 / 3010 Hz`):
- **`SpecWarp512` (`order = 64`):**
  - `/a/` F1 (`754.0 Hz`) & F3 (`2407.5 Hz`): `0.02–0.9 %` peak shift error across `beta = -12 %, -5 %, 0 %, +5 %, +12 %`.
  - `/i/` F2 (`2287.0 Hz`): `0.08–0.27 %` peak shift error across `beta = -12 %..+12 %`.
  - Continuity at `beta = 1.0`: `max |aOut - aIn| = 0.0025`, `gain = 1.003 (+0.03 dB)`.
  - Gain-matching note: because clamping `spec[N2]` flat above Nyquist at `beta < 1` slightly lifts the Levinson prediction error (`+4.7 dB` at `-12 %`), normalize the innovation gain by `sqrt(err * avgOrigSpec / avgWarpSpec)` so flat-residual output power stays `0.0 dB` across all `beta` before `pl_lpc`'s built-in RMS follower runs.
- **Phase Vocoder Cepstrum (`N = 4096`, `48 kHz`):**
  - `/a/` F1/F2/F3 track target `beta * F_m` within `~1 bin` (`11.7 Hz`) across `beta = 0.88..1.12`.

---

## 1. Pure-C11 Humanizer Upgrade: `src/dsp/pl_humanize.{h,c}`

### 1.1 16-Voice Expansion & Parameter Struct
In `src/dsp/pl_humanize.h`:
- Change `#define PL_HUMANIZE_MAX_VOICES ( 16 )` (matches `PL_MAX_VOICES`).
- Extend `PL_HumanizeParams` (append field at end):
  ```c
  typedef struct {
      float amount;           /* 0..1   (Master; 0 = bit-identischer Bypass) */
      float timingMs;         /* 0..30  ms maximaler Stimmen-Versatz         */
      float detuneCents;      /* 0..30  ct organischer Drift/Detune           */
      float scoop;            /* 0..1   Tiefe des Onset-Scoops               */
      float dynamics;         /* 0..1   dezente Pegelvariation je Stimme      */
      float formantSpreadPct; /* 0..12  % Pro-Stimme-Formantspreizung (WP-98) */
  } PL_HumanizeParams;
  ```
- Change `activeMask` parameter of `pl_humanize_tick_frame`:
  ```c
  void pl_humanize_tick_frame(PL_Humanize* h, int nSamples, uint16_t activeMask);
  ```
- Add per-voice formant scale getter:
  ```c
  /* Multiplikativer Formant-Faktor je Stimme (1.0 bei Bypass oder Spread = 0). */
  float pl_humanize_voice_formant_scale(const PL_Humanize* h, int voice);
  ```
- Extend telemetry readout (NULL-safe 3rd pointer; arrays hold `PL_HUMANIZE_MAX_VOICES` = `16` floats):
  ```c
  void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents,
                                 float* outDelayMs, float* outFormantPct);
  ```

### 1.2 Equal-Treatment Symmetric Formant Spread Algorithm (`src/dsp/pl_humanize.c`)
Add per-voice fields to `struct PL_HumanizeVoice`:
```c
float formantNorm;       /* [-1, +1] base slot + onset jitter */
float formantPctCur;     /* smoothed current shift in % ([-12, +12]) */
float lastFormantPct;    /* cached UI telemetry in % */
```

Symmetric, equal-treatment 16-voice base table (NO voice-0 anchor near `0`):
```c
static const float kFormantBase16[PL_HUMANIZE_MAX_VOICES] = {
    -0.750f, +0.750f, -0.250f, +0.250f,
    -1.000f, +1.000f, -0.500f, +0.500f,
    -0.875f, +0.875f, -0.375f, +0.375f,
    -0.625f, +0.625f, -0.125f, +0.125f
};
```
Properties verified in Phase 0:
- Every prefix of `N = 2, 4, 8, 16` voices has exact `mean = 0.000` and symmetric coverage of `[-1, +1]`.
- Voice `0` and Voice `1` immediately oppose each other (`-0.75` vs `+0.75`) for 2-voice Unison-Chorus.

Lifecycle & processing rules:
1. **`pl_humanize_create` & `pl_humanize_reset`:**
   - Initialize `hv->formantNorm = 0.75f * kFormantBase16[v];`, `hv->formantPctCur = 0.0f;`, `hv->lastFormantPct = 0.0f;`.
   - Why pre-seed `formantNorm`? In continuous modes without Note-On triggers (e.g. `Free`, future WP-99 *Multi-Voice Free / Unison-Chorus*), active voices immediately glide smoothly to their symmetric formant positions as soon as `Formant Spread > 0 %`!
2. **`pl_humanize_trigger_voice(h, voice)`:**
   - Update micro-timing base slot cleanly for 16 voices:
     - Keep `voice == 0` timing behavior unchanged (`frac *= 0.5f` for punchy timing); generalize `base = (float)(((voice * 5 + 1) % PL_HUMANIZE_MAX_VOICES)) / (float)(PL_HUMANIZE_MAX_VOICES - 1);` (coprime stride `5` hits all 16 slots evenly).
   - For formant spread (**all voices `0..15` treated equally**):
     - If `amount <= 1.0e-6f`: reset `v->formantPctCur = 0.0f; v->lastFormantPct = 0.0f;` (leave `v->formantNorm = 0.75f * kFormantBase16[voice]` ready).
     - Else: draw deterministic onset jitter:
       `v->formantNorm = hum_clampf(0.75f * kFormantBase16[voice] + 0.25f * hum_rng_signed(v), -1.0f, 1.0f);`
3. **`pl_humanize_tick_frame(h, nSamples, activeMask)`:**
   - Compute `fSpread = hum_clampf(h->params.formantSpreadPct, 0.0f, 12.0f) * amount;`.
   - On bypass (`amount <= 1.0e-6f`): zero `hv->formantPctCur = 0.0f; hv->lastFormantPct = 0.0f;` for all 16 voices.
   - Use the existing `tau = 30 ms` smoothing coefficient `cGain` (`PL_HUM_GAIN_TAU_S = 0.030f`):
     - If `(activeMask & (uint16_t)(1u << v)) == 0u`: set `hv->lastFormantPct = 0.0f;` and `continue;` (same as `lastTotalCents`/`lastDelayMs`).
     - If `fSpread <= 1.0e-4f`:
       smooth `hv->formantPctCur += cGain * (0.0f - hv->formantPctCur);` and snap to `0.0f` when `fabsf(hv->formantPctCur) < 1.0e-3f`.
     - Else:
       `const float fTarget = fSpread * hv->formantNorm;`
       `hv->formantPctCur += cGain * (fTarget - hv->formantPctCur);`
       `hv->formantPctCur = hum_clampf(hv->formantPctCur, -12.0f, 12.0f);`
     - Guard `!isfinite(hv->formantPctCur) -> 0.0f`, cache `hv->lastFormantPct = hv->formantPctCur;`.
4. **`pl_humanize_voice_formant_scale(h, voice)`:**
   - If `h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES`: return `1.0f`.
   - If `hum_amount(h) <= 1.0e-6f || hum_clampf(h->params.formantSpreadPct, 0.0f, 12.0f) <= 1.0e-4f`: return `1.0f` (**exact bit-identical bypass**).
   - `pct = h->v[voice].formantPctCur;`
   - If `!isfinite(pct) || fabsf(pct) < 1.0e-4f`: return `1.0f`.
   - Return `hum_clampf(1.0f + pct * 0.01f, 0.85f, 1.15f)`.
5. **`pl_humanize_get_telemetry(h, outCents, outDelayMs, outFormantPct)`:**
   - Allow any of the three output pointers to be `NULL` safely. Loop `v = 0..PL_HUMANIZE_MAX_VOICES-1`.
   - When bypassed (`h == NULL || amount <= 1e-6f`), write `0.0f` to all non-NULL outputs.

---

## 2. Phase Vocoder Per-Voice Formant Scale: `src/dsp/sparta_pitch_shift.{h,c}`

### 2.1 API (`src/dsp/sparta_pitch_shift.h`)
Add:
```c
/* WP-98: Multiplikative Formant-Skalierung der Cepstrum-Huellkurve (nur bei
 * formantMode == PRESERVE). 1.0 = neutral (bit-identisch), >1 = heller/hoehere
 * Formanten, <1 = dunkler/tiefere Formanten. Bereich [0.5, 2.0]. */
void  sparta_pitchShift_setFormantScale(void* hSmb, float scale);
float sparta_pitchShift_getFormantScale(const void* hSmb);
```

### 2.2 Implementation (`src/dsp/sparta_pitch_shift.c`)
1. In `struct sparta_pitchShift_data`:
   - Add `float formantScale;` (initialized to `1.0f` in `sparta_pitchShift_create`; NOT reset in `sparta_pitchShift_reset` because it is a live parameter, matching `formantMode`).
   - Add `float* gFormantWarpedEnv;` (preallocated in `sparta_pitchShift_create` alongside `gFormantSynEnv` as `(fftFrameSize / 2 + 1) * sizeof(float)`, freed in `sparta_pitchShift_destroy`).
2. Setter/getter: clamp non-finite to `1.0f`, range `[0.5f, 2.0f]`.
3. In `sparta_pitchShift_apply`, right after `fenv` is assigned from `gFormantSynEnv` / `envNow` (around lines 1054–1069, BEFORE the 4 synthesis loops):
   ```c
   if (fenv != NULL && h->gFormantWarpedEnv != NULL
       && fabsf(h->formantScale - 1.0f) > 1.0e-4f) {
       const float invScale = 1.0f / h->formantScale;
       for (k = 0; k <= fftFrameSize2; k++) {
           const float pos = (float)k * invScale;
           if (pos <= 0.0f) {
               h->gFormantWarpedEnv[k] = fenv[0];
           } else if (pos >= (float)fftFrameSize2) {
               h->gFormantWarpedEnv[k] = fenv[fftFrameSize2];
           } else {
               const int b0 = (int)pos;
               const float fr = pos - (float)b0;
               h->gFormantWarpedEnv[k] =
                   fenv[b0] + (fenv[b0 + 1] - fenv[b0]) * fr;
           }
       }
       fenv = (const float*)h->gFormantWarpedEnv;
   }
   ```
   - **Zero edits** to any of the 4 synthesis branches (`PHASE_LOCK_OFF`, `isTransient`, `REGION`, `PHASE_LOCK_FULL`) — all 4 automatically consume `fenv`!
   - When `h->formantScale == 1.0f`, this block is completely skipped (**100 % bit-identical**).
   - Existing `anaEnergy / e1` level conservation (lines 1419–1445) automatically keeps the output loudness neutral across all formant shifts.

---

## 3. LPC Engines (`PSOLA`, `PSYNC`, `WSOLA`, `MULTIRES`): `src/dsp/pl_lpc.{h,c}`

### 3.1 API (`src/dsp/pl_lpc.h`)
Add:
```c
/* WP-98: Direkte, pitch-unabhaengige Formant-Skalierung (1.0 = neutral,
 * bit-identisch; z. B. 0.88..1.12 fuer Formant-Humanizing). Bereich [0.5, 2.0]. */
void   pl_lpc_set_formant_scale(PL_Lpc* l, double scale);
double pl_lpc_get_formant_scale(const PL_Lpc* l);
```

### 3.2 Implementation (`src/dsp/pl_lpc.c`) — `SpecWarp512` + Standard SIMD IIR
1. Include `"pl_fft.h"` in `src/dsp/pl_lpc.c` (already part of `pl_dsp` / `pl_fft`, pure C11).
2. Define `#define PL_LPC_WARP_FFT_N ( 512 )` and `#define PL_LPC_WARP_FFT_N2 ( PL_LPC_WARP_FFT_N / 2 )`.
3. In `struct PL_Lpc`:
   - Add `double formantScale;` (initialized to `1.0` in `pl_lpc_create`; NOT reset in `pl_lpc_reset`).
   - Add preallocated spectral-warp workspace (allocated ONLY in `pl_lpc_create`, freed in `pl_lpc_destroy`):
     ```c
     void*          warpRfft;                        /* 512-pt SIMD/Kiss RFFT */
     float          warpTd[PL_LPC_WARP_FFT_N];
     float_complex  warpFd[PL_LPC_WARP_FFT_N2 + 1];
     float          warpSpec[PL_LPC_WARP_FFT_N2 + 1];
     ```
     (Check `pl_rfft_create(&l->warpRfft, PL_LPC_WARP_FFT_N)` in `pl_lpc_create`; if it fails, `warpRfft == NULL` safely falls back to neutral.)
4. Helper `static int lpc_spec_warp(PL_Lpc* l, const double* aIn, int order, double beta, double* aOut, double* outGain)`:
   - Zero `l->warpTd[0..511]`, set `l->warpTd[0] = 1.0f`, `l->warpTd[k] = (float)(-aIn[k])` for `k = 1..order`.
   - `pl_rfft_forward(l->warpRfft, l->warpTd, l->warpFd);`
   - Compute `spec[k] = 1.0f / (re*re + im*im + 1.0e-8f)` for `k = 0..256`, and accumulate `origSum` (with half weight on DC/Nyquist: `0.5*(spec[0]+spec[256]) + sum_{1..255} spec[k]`).
   - Linearly warp `S_w[k] = spec(k / beta)` into `l->warpFd[k] = cmplxf(val, 0.0f)` (clamped at `spec[256]` for `pos >= 256.0f`), accumulating `warpSum` identically.
   - `pl_rfft_backward(l->warpRfft, l->warpFd, l->warpTd);` (`pl_rfft_backward` already scales by `1/N`).
   - Extract autocorrelation `r[0..order] = (double)l->warpTd[0..order]`. Guard `!(r[0] > 1.0e-12)` -> return `0` (keep original `aIn`).
   - Apply white-noise floor `r[0] *= (1.0 + 1.0e-6)` and run Levinson-Durbin of length `order` (clamping `rc` to `[-0.995, +0.995]` -> **guaranteed strictly stable poles inside unit circle!**) into `aOut[1..order]`, tracking final prediction error `err`.
   - Energy-matched innovation gain:
     ```c
     double ratio = (warpSum > 1.0e-12 && origSum > 1.0e-12)
                        ? (origSum / warpSum) : 1.0;
     double g = sqrt((err > 1.0e-12 ? err : 1.0) * ratio);
     if (!isfinite(g)) g = 1.0;
     if (g < 0.25) g = 0.25;
     if (g > 4.0)  g = 4.0;
     *outGain = g;
     ```
     Return `1`.
5. Integration in `pl_lpc_synthesize` (around lines 1884–1965):
   - Add local `int useWarp = 0;`.
   - **Branch A (`l->formantShift < 0.999` — existing `Formant Lock < 100 %`):**
     Compose `double alpha = pow(fr, 1.0 - l->formantShift) * l->formantScale;` (clamped `[0.25, 4.0]`), call `lpc_build_ir(l, a, alpha); useIr = 1;`.
     (When `l->formantScale == 1.0`, identical to before!)
   - **Branch B (`l->formantShift >= 0.999 && fabs(l->formantScale - 1.0) > 1.0e-4 && l->warpRfft != NULL`):**
     ```c
     double aWarp[PL_LPC_ORDER + 1];
     double wGain = 1.0;
     if (lpc_spec_warp(l, a, l->order, l->formantScale, aWarp, &wGain)) {
         for (k = 1; k <= l->order; ++k)
             a[k] = aWarp[k];
         l->bweGain *= wGain;
         if (!isfinite(l->bweGain) || l->bweGain < 0.15) l->bweGain = 0.15;
         if (l->bweGain > 4.0) l->bweGain = 4.0;
         useWarp = 1;
     }
     ```
     Notice `useIr` stays **`0`**, so synthesis runs the **exact existing Standard SIMD IIR** with the same `fwdState` ring buffer (zero topology switch, zero clicks when sweeping `Formant Spread` from `0 %` upward)!
   - **CRITICAL Mid-Block Sync Guard (line 1957):**
     Change:
     ```c
     if (changed && !l->nnEnabled) {
     ```
     to:
     ```c
     if (changed && !l->nnEnabled && !useWarp) {
     ```
     Otherwise, when `l->delay % 128 != 0` (e.g. PSOLA/WSOLA/PSync), mid-block coefficient sync would overwrite `aRev` with unwarped `a` halfway through the 128-sample frame!
   - **Branch C (`l->formantShift >= 0.999 && fabs(l->formantScale - 1.0) <= 1.0e-4`):**
     Neither branch enters -> **100 % bit-identical legacy IIR path**.

---

## 4. Parameter Descriptor (`70 -> 71`) & Core Plumbing

### 4.1 Parameter Descriptor (`src/core/pl_params.{h,c}`)
Append **strictly at the end** of `PL_ParamId` (before `PL_PARAM_COUNT`, keeping indices `0..69` completely untouched):

| Index | Enum | ID | Label | Type | Min | Max | Default | Step | Automatable | Unit | Group | Target |
|---:|---|---|---|---|---:|---:|---:|---:|---:|---|---|---|
| 70 | `PL_PARAM_HUMANIZE_FORMANT_SPREAD` | `humanizeFormantSpread` | `Formant Spread` | `FLOAT` | `0.0` | `12.0` | **`0.0`** | `0.5` | `1` | `%` | `Humanize` | `PL_TARGET_POLY_ENGINE` |

Doc string: `"Per-voice formant spread in percent (0 = off, active when Formant Mode is Preserve)."`

Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py` and append the exact 1 matching line to `tests/baseline/params_golden.txt` (verify diff shows ONLY line 71 added!).

### 4.2 Voice Pool (`src/dsp/pl_voice_pool.{h,c}`)
Add per-voice formant scale setter (allocation-free, audio-thread safe):
```c
/* WP-98: Pro-Stimme-Formant-Skalierung (1.0 = neutral). Wirkt auf Vocoder
 * (Cepstrum) und alle LPC-Motoren (PSOLA/PSYNC/WSOLA/MULTIRES). */
void pl_voice_pool_set_voice_formant_scale(PL_VoicePool* pool, int voice,
                                           float scale);
```
Implementation:
- Validate `pool`, `voice` in `[0, pool->maxVoices - 1]`. Clamp `scale` to `[0.5f, 2.0f]` (`1.0f` if non-finite).
- If `vo->engine != NULL`: call `sparta_pitchShift_setFormantScale(vo->engine, scale);`
- If `vo->lpc != NULL`: call `pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, (double)scale);`
- In `pl_voice_pool_prepare` / `pl_voice_pool_reset`: ensure every voice starts at `1.0f`.

### 4.3 Poly Engine (`src/dsp/pl_poly_engine.{h,c}`) & Poly Swap (`src/dsp/pl_poly_swap.{h,c}`)
1. **`pl_poly_engine.{h,c}`:**
   - Add `_Atomic float humFormantSpreadPct;` to `PL_PolyEngine` (default `0.0f`).
   - In `pl_poly_engine_set_humanize`: store `p->formantSpreadPct` atomically (`0.0f` if `p == NULL`).
   - Update `pl_poly_engine_get_humanize_telemetry` signature to forward `float* outFormantPct` (NULL-safe, `PL_HUMANIZE_MAX_VOICES` = `16` entries).
   - In `pl_poly_engine_process`:
     - Read `hp.formantSpreadPct = PL_ATOMIC_LOAD_RLX(&eng->humFormantSpreadPct);`.
     - Widen `mask` from `uint8_t` to `uint16_t` (`mask |= (uint16_t)(1u << v);` for `v < nV && v < PL_HUMANIZE_MAX_VOICES`).
     - Inside the per-frame voice loop (right before dispatching to the active motor for voice `v`):
       ```c
       const float fScale = (humActive && hp.formantSpreadPct > 1.0e-4f)
           ? pl_humanize_voice_formant_scale(eng->humanize, v)
           : 1.0f;
       pl_voice_pool_set_voice_formant_scale(eng->pool, v, fScale);
       ```
       (Always setting `1.0f` when inactive guarantees zero stale per-voice formant offset if the user turns `Formant Spread` or `Humanize` back to `0 %`!)
2. **`pl_poly_swap.{h,c}`:**
   - Mirror `_Atomic float humFormantSpreadPct;` in `PL_PolySwap`, apply to newly built swap engines in `apply_state_to_engine`, forward in `pl_poly_swap_set_humanize` and `pl_poly_swap_get_humanize_telemetry(..., float* outFormantPct)`.

### 4.4 Instance (`src/core/pl_instance.{h,c}`)
1. In `src/core/pl_instance.h`:
   - `PL_UiState`: add `float voiceHumFormantPct[PL_HUMANIZE_MAX_VOICES];` right after `voiceHumDelayMs[PL_HUMANIZE_MAX_VOICES]`. (Both existing arrays automatically grow from `8` to `16` via `PL_HUMANIZE_MAX_VOICES`.)
2. In `src/core/pl_instance.c`:
   - Add `_Atomic float uiVoiceHumFormantPct[PL_HUMANIZE_MAX_VOICES];` to `PL_Instance`.
   - In `apply_humanize(s)`: populate `hp.formantSpreadPct = pget(s, PL_PARAM_HUMANIZE_FORMANT_SPREAD);`.
   - In `apply_parameter_from_params`: handle `case PL_PARAM_HUMANIZE_FORMANT_SPREAD:` alongside the other `PL_PARAM_HUMANIZE_*` cases (`apply_humanize(s)`).
   - In `pl_instance_prepare` / `resync`: include `PL_PARAM_HUMANIZE_FORMANT_SPREAD`.
   - In audio-thread telemetry publish & `pl_instance_get_ui`: copy `humFormantPct[0..PL_HUMANIZE_MAX_VOICES-1]` cleanly with relaxed atomics.

---

## 5. DPF UI, Factory Presets & JUCE Minimal Binding

### 5.1 DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`)
1. **Slider in `DeckHumanize` → `VOCAL CHARACTER` card:**
   - Add `drawLabeledSlider("Formant Spread", PL_PARAM_HUMANIZE_FORMANT_SPREAD, t.amber, cw, "%.1f %%");` directly below `Voice Dynamics`.
   - Update the footer hint dynamically:
     - If `values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f && values[PL_PARAM_HUMANIZE_FORMANT_SPREAD] > 0.05f && static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f) != 1`:
       display `"Formant Spread requires Formant Mode: Preserve"` in amber/warning tint so users immediately understand why it is silent when `Formant Mode = Off`.
     - Else keep `"0 ms extra latency · organic 1/f drift, vocal scoop & formant spread"`.
2. **4 Humanize Quick-Presets (`kPresets[4][6]`):**
   - `Off`: `{ 0.0f, 12.0f, 10.0f, 35.0f, 30.0f, 0.0f }`
   - `Tight Studio`: `{ 40.0f, 8.0f, 6.0f, 20.0f, 20.0f, 2.0f }`
   - `Warm Choir`: `{ 65.0f, 15.0f, 11.0f, 40.0f, 35.0f, 3.5f }`
   - `Gospel Loose`: `{ 90.0f, 24.0f, 18.0f, 65.0f, 55.0f, 5.5f }`
   - Clicking a preset button also calls `setParamValue(PL_PARAM_HUMANIZE_FORMANT_SPREAD, kPresets[i][5]);`.
3. **2×4 Live Voice Telemetry Strip (CRITICAL — do NOT loop to 16!):**
   - Keep the grid strictly **2 rows × 4 columns (`i = 0..7`)** so the card never overflows vertically!
   - Show the live formant offset when active (`values[PL_PARAM_HUMANIZE_FORMANT_SPREAD] > 0.05f && on`):
     e.g. `V1 4.2ms -2.8%` (compact mono font `7.5f`–`8.0f`, or `V1 4.2ms` when `Formant Spread == 0 %` just like today).
   - Check compact card height (`compactCard`) so all 5 sliders in `VOCAL CHARACTER` fit comfortably without clipping at default and minimum window sizes (verify visually via headless screenshot on display `:95`!).
4. **Exhaustive Switch & Helper Sites in `PitchLabDpfUI.cpp`:**
   - Tooltip (`paramTooltip`): `"Spreads formant frequencies per voice (±%) for distinct choir timbres. Requires Formant Mode: Preserve."`
   - Value formatting (`formatParamValue`): `"%.1f %%"`
   - Deck parameter list (`paramsForDeckTab` / `DeckHumanize` reset list): include `PL_PARAM_HUMANIZE_FORMANT_SPREAD`.

### 5.2 Factory Presets (`hosts/dpf/DpfPresets.cpp`)
- Keep `Simple Mono Pitcher`, `Sidechain E-Bass +24st`, `MIDI Poly Synth` at default `0.0 %`.
- Set `MIDI Chord Big Choir` to `PL_PARAM_HUMANIZE_FORMANT_SPREAD = 3.5` and `Scale SATB & Beatbox` to `2.5` (both already use `Formant Mode = Preserve` and `Humanize > 0 %`). Update any matching expectation in `tests/dpf_presets_test.cpp` if factory presets are asserted explicitly.

### 5.3 JUCE Minimal Binding (`src/gui/PluginEditor.{h,cpp}`)
- Add `humanizeFormantSpreadLabel`, `humanizeFormantSpreadSlider`, `humanizeFormantSpreadAttachment` bound to `"humanizeFormantSpread"` so `tests/ui_param_coverage.py` stays **71/71 green**.

---

## 6. Tests & Verification Gates

### 6.1 Unit & Integration Tests
1. **Extend `tests/humanize_test.c`:**
   - Update `0xFFu` masks to `0xFFFFu` and `params(...)` helper with `formantSpreadPct`.
   - Add **`HM8` (16-Voice Coverage & Equal Voice-0 Formant Spread):** verify all 16 voices (`v = 0..15`) produce distinct timing/pitch/formant offsets; verify voice `0` receives non-zero formant offset (`|pct[0]| > 0.4 * spread`) just like voices `1..15`; verify `N = 2, 4, 8, 16` prefix symmetry (`|mean| < 0.35 * spread`).
   - Add **`HM9` (Formant Spread Bypass & Untriggered Free-Mode Convergence):** verify `formantSpreadPct == 0.0f` or `amount == 0.0f` returns exact `1.0f` for all 16 voices; verify activating `formantSpreadPct = 5.0f` WITHOUT calling `pl_humanize_trigger_voice` smoothly converges over ~100 ms to distinct per-voice scales in `[0.95, 1.05]` and smoothly returns to `1.0f` when turned back to `0 %`.
   - Add **`HM10` (Determinism & NaN/Inf Safety for Formant Spread):** identical runs are bit-identical on `pl_humanize_voice_formant_scale` and telemetry; extreme/NaN inputs clamp safely.
2. **New Test Target `tests/formant_humanize_test.c`** (register in `tests/CMakeLists.txt`, label `core`):
   - **`FH1` (Phase Vocoder Cepstrum Formant Scale):** synthetic vowel `/a/` (`730/1090/2440 Hz`, `F0 = 110 Hz`) at `pitchFactor = 1.0` (Unison!), `Formant Mode = Preserve`:
     - `scale = 1.0f` is **100 % bit-identical** to a fresh unaltered `sparta_pitchShift` instance.
     - `scale = 0.92f` shifts measured F1/F2/F3 down by `-8 % ± 2.5 %`; `scale = 1.08f` shifts up by `+8 % ± 2.5 %`; RMS stays within `±1.5 dB`.
   - **`FH2` (`PL_Lpc` `SpecWarp512` Accuracy, Stability & Bypass):**
     - `scale = 1.0` is **100 % bit-identical** to baseline `PL_Lpc`.
     - `scale = 0.92` and `1.08` shift vocal formants in the right direction (`±8 % ± 2.5 %`), `0` NaN/Inf, bounded peak, smooth click-free sweep `0.88 -> 1.00 -> 1.12` across `delay = 197` (non-multiple of 128 to exercise the mid-block sync guard!).
   - **`FH3` (All 5 Motors End-to-End in `PL_PolyEngine`):**
     - Run `PL_PolyEngine` on all 5 motors (`VOCODER`, `PSOLA`, `PSYNC`, `WSOLA`, `MULTIRES`) with 4 unison/chord voices, `Formant Mode = Preserve`:
       - `formantSpreadPct = 0 %` is **100 % bit-identical** to `Humanize = 0 %` (with timing/detune/scoop/dyn = 0).
       - `formantSpreadPct = 5 %` produces measurable, finite, NaN-free spectral difference vs `0 %`.
       - `Formant Mode = Off` with `formantSpreadPct = 5 %` remains **100 % bit-identical** to `0 %`.
   - **`FH4` (16-Voice Live-Smoke & RT-Alloc Check):**
     - Run 16 active voices across block sizes `1, 64, 128, 512` with `Formant Spread = 6 %` on both `VOCODER` and `WSOLA` (LPC); verify `0` NaN/Inf and `0` audio-thread allocations under `PL_RT_CHECK`.
3. **Update Existing Contract Tests:**
   - `tests/params_test.c`: expect `PL_PARAM_COUNT == 71` and verify `PL_PARAM_HUMANIZE_FORMANT_SPREAD` metadata (`0..12`, def `0`, step `0.5`, automatable `1`, target `PL_TARGET_POLY_ENGINE`).
   - `tests/dpf_adapter_test.cpp`: verify `voiceHumFormantPct[0..15]` is exact `0.0f` at bypass and non-zero for active voices when `Formant Spread > 0 %`; verify DPF parameter index 70 round-trip.

### 6.2 Mandatory Verification Checklist (Before Handoff / Review)
- [ ] Core build without JUCE (`cmake -S . -B build-core -DPL_WITH_JUCE=OFF && cmake --build build-core --parallel`) green.
- [ ] Core tests (`ctest --test-dir build-core -L core --output-on-failure`): `humanize`, `formant_humanize`, `params_contract`, `parameters_doc_up_to_date`, `offline_render`, `instance_render`, `staccato_dynamics` all **PASS** (zero audio golden changes; only the 4 pre-existing unrelated failures allowed if present).
- [ ] `python3 tests/ui_param_coverage.py` passes **71/71**.
- [ ] DPF build & tests (`make dpf && make test-dpf` + `dpf_presets` & `dpf_viz` in `build-dpf-test`) **PASS**.
- [ ] ASan/UBSan clean on `humanize_test`, `formant_humanize_test`, `params_test`, `dpf_adapter`.
- [ ] TSan clean on `humanize_test` & `formant_humanize_test`.
- [ ] Headless DPF UI screenshot on safe display `:95` (NEVER `:99..:106`!) verifying `Humanize` tab layout (`VOCAL CHARACTER` 5 sliders + 2×4 live voice strip + `Preserve` warning banner) with no clipping or overlap.
- [ ] Report exact `git diff tests/baseline/params_golden.txt` (1 appended line only).
