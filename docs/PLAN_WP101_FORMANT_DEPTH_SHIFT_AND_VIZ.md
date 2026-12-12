# Plan WP-101: Formant Depth & Shift — Non-Linear LPC Curve, Phase-Vocoder Wiring & Spectrum Analyzer Live Curves

**Branch:** `feat/package-wp101-formant-depth-shift-viz` (branch off `main`)
**Dependencies:** WP-60/90/90b (`pl_formant`, `sparta_pitch_shift`), WP-61/62/70a/99e (`pl_lpc`, `pl_voice_pool`), WP-89 (`DpfVizStage`), WP-98/99c (`humanizeFormantSpread`)
**Host Parameters:** **0 new parameters** (`82` unchanged; `src/core/pl_params.c` and `tests/baseline/params_golden.txt` MUST remain untouched).

---

## Scope & User-Approved Design Decisions

1. **Non-Linear LPC `Formant Depth` Curve (`α = 0.025`, empirically calibrated in Phase 0):**
   - Replace raw linear pole-radius scaling `a[k] * (gamma * mix)^k` in `src/dsp/pl_lpc.c` with the hyperbolic mapping:
     $$g(t) = \frac{t}{t + \alpha \cdot (1 - t)}, \qquad \alpha = 0.025$$
     exposed as a pure C11 helper `pl_lpc_mix_curve(double mix)` in `src/dsp/pl_lpc.h` so DSP and `DpfVizStage` share the exact same curve.
   - Smoothing (`tau = 20 ms`, `l->mixCur`) stays in the **slider domain `t`**, and `pl_lpc_mix_curve(l->mixCur)` is applied when computing `gkBase = l->gammaCur * mixEff` so live slider drags sound smooth across the full range.
   - Exact endpoints: `g(0.0) == 0.0` (neutral) and `g(1.0) == 1.0` (100 % bit-identical to all existing defaults and baselines).
2. **`pl_lpc_reset()` Bug Fix (User-Approved Scope Addition):**
   - `pl_lpc_reset()` currently overwrites `l->formantMix = 1.0;` (whereas `l->formantShift` is preserved across resets). Because `pl_instance_prepare()` calls `pl_poly_swap_reset()` at the end, presets or DAW startups with `Formant Depth < 100 %` silently reset to `100 %`.
   - Move `l->formantMix = 1.0;` initialization into `pl_lpc_prepare()` (next to `l->formantShift = 1.0;`), preserve `l->formantMix` in `pl_lpc_reset()`, and initialize `l->mixCur = l->formantMix;` in `pl_lpc_reset()`.
3. **Phase-Vocoder Wiring for `Formant Depth` & `Formant Shift`:**
   - Wire both `formantMix` (`Formant Depth`) and `formantShift` (`Formant Shift` / `Formant Lock`) from `pl_voice_pool` into every voice's `sparta_pitchShift` engine (both during voice creation and live setters).
   - **`Formant Depth` (`mix ∈ [0, 1]`):** Scale the Cepstrum envelope linearly in dB via `ref * expf(mix * logf(max(env[k] / ref, 1e-8f)))` in both analysis whitening and synthesis re-imprinting (`Preserve` and `Flatten`). At `mix >= 0.9999f`: exact zero-overhead bypass (100 % bit-identical). At `mix <= 1e-4f`: exact neutral (`g = 1.0f`, `fenv = NULL`, energy-norm skipped).
   - **`Formant Shift` (`ratio ∈ [0, 1]`):** Compose directly into the existing `gFormantWarpedEnv` warp factor in `Preserve` mode:
     $$\text{effScale} = \text{clamp}\!\left(\text{fEnd}^{1 - \text{ratio}} \cdot \text{formantScale},\ 0.25,\ 4.0\right)$$
     At `ratio >= 0.9999f` and `formantScale == 1.0f`: exact zero-overhead bypass (100 % bit-identical). Composes seamlessly with WP-98/99c `Formant Spread` (`formantScale`).
4. **Live `Spectrum & Formant` Analyzer — Two Curves + Multi-Voice Formant Corridor (`hosts/dpf/DpfVizStage.{hpp,cpp}`):**
   - **Curve 1 (Gray, `Src-k64` / `Cepstrum`):** Unchanged measured input formant envelope (original reference anchor).
   - **Curve 2 (Violet, 4th pill — `Target` / `NN-k64` when NN active):** Effective applied formant envelope in **all 5 engines** (LPC + Phase Vocoder) whenever `Formant Mode != Off`, reflecting `Formant Depth`, `Formant Shift`, and NN model (when active).
     - In `Preserve`: applies `Formant Depth` (LPC `pl_lpc_mix_curve(mix)` pole damping / Vocoder linear-in-dB scaling) and `Formant Shift` (`f' = f * factor^(1 - shift)`).
     - In `Flatten`: applies `Formant Depth` to show the remaining flattened envelope (`0 %` = equal to source, `100 %` = flat horizontal line; `Formant Shift` does not apply in `Flatten`).
   - **Multi-Voice Formant Corridor (Translucent Violet Ribbon):** Using already-available live telemetry (`ui.voiceFactor[v]`, `ui.voiceHumFormantPct[v]`, `ui.voiceState[v]`), compute the min/max effective warp factor `[α_min, α_max]` across all active voices (covering **both** Humanizer `Formant Spread` and polyphonic chords with `Formant Shift < 100 %`). When `α_max - α_min > 0.005f` (in `Preserve` mode and `Formant Depth > 0`), render a soft translucent violet ribbon (`~14 %` fill alpha, `~30 %` subtle edges) around the violet center curve; when single-voice/unspread, draw only the crisp single violet line. Strictly UI-thread (`60 Hz`), `0 %` audio-thread CPU, `0` new atomics.
5. **DPF UI Label & `Flatten` Gating Polish (`hosts/dpf/PitchLabDpfUI.cpp`):**
   - Rename the `DeckFormant` slider label `"Formant Amount"` → `"Formant Depth"` (paired with `"Formant Shift"`). Parameter IDs (`formantShiftRatio`, `formantMix`) stay untouched.
   - Disable/grey out `PL_PARAM_FORMANT_SHIFT` when `Formant Mode != Preserve` (`fMode != 1`), with disabled-reason text `"Only when Formant = Preserve"` (since `Flatten` has no re-imprinted target envelope to shift).

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/` MUST be pure C11 (no C++, no JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O.
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, `src/core/pl_params.c`, or existing audio goldens (`tests/baseline/*`).
- **Xvfb:** NEVER touch displays `:99..:106` (user's live DAW). Use `:95` for headless UI screenshots.
- No `git push`.

---

## 0. Phase-0 Empirical Calibration Summary (Pre-Measured in `tmp/wp101_phase0*.c`)

Measured at `48 kHz`, `LPC order = 64` (and verified at `order = 32`), on synthetic vowels `/a/`, `/i/` and real recordings `datasets/Nicolas Vowel {A,E,I,O,U} (D2 to A4).wav`:

### 0.1 End-to-End PSOLA + LPC Formant Effect vs. Slider Position (`0..100 %`)

Because `pl_lpc` applies pole-radius damping `(gamma * mixEff)^k` in **both** analysis (whitening) and synthesis (re-imprinting), the single-filter curve squares in `Preserve` mode, placing the 50 % audible midpoint at `m ≈ 0.976..0.980`. Comparing candidate `α` values for `g(t) = t / (t + α*(1 - t))`:

| Mode (`PSOLA + LPC`) | `α` | `0 %` | `20 %` | `40 %` | `50 %` | `60 %` | `80 %` | `100 %` | MAE vs ideal |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Preserve `+7 st` (linear baseline) | `1.000` | `0` | `<1` | `<2` | `2` | `3` | `4` | `100` | `~43 %` |
| Preserve `+7 st` | `0.015` | `0` | `21` | `53` | `65` | `75` | `89` | `100` | `10.6 %` |
| Preserve `+7 st` | `0.020` | `0` | `14` | `43` | `57` | `68` | `86` | `100` | `6.0 %` |
| **Preserve `+7 st` (Selected)** | **`0.025`** | **`0`** | **`10`** | **`36`** | **`50`** | **`62`** | **`83`** | **`100`** | **`3.9 %`** |
| **Preserve `+12 st` (Selected)** | **`0.025`** | **`0`** | **`14`** | **`40`** | **`53`** | **`65`** | **`84`** | **`100`** | **`3.6 %`** |
| **Preserve `-7 st` (Selected)** | **`0.025`** | **`0`** | **`10`** | **`36`** | **`50`** | **`62`** | **`83`** | **`100`** | **`3.8 %`** |
| **Flatten `0 st` (Selected)** | **`0.025`** | **`0`** | **`20`** | **`44`** | **`56`** | **`67`** | **`85`** | **`100`** | **`4.4 %`** |

### 0.2 Phase Vocoder Cepstrum Log-Scaling `(env / ref)^mix`
- Exact linear dB contrast: `t = 0 / 20 / 40 / 50 / 60 / 80 / 100 %` → `0.0 / 20.0 / 40.0 / 50.0 / 60.0 / 80.0 / 100.0 %` of full envelope std-dev (`13.35 dB` at `100 %`).
- Measured CPU cost (`2049` bins scalar `expf(mix * logf(r))`, `-O2`): **`10.8–11.5 µs` per hop** (`0.42 %` of 1 core @ 8 voices, `0.83 %` @ 16 voices at `FFT=4096, osamp=4`; `0.0 %` at default `mix == 1.0`).

---

## 1. Pure-C11 LPC Curve & Reset Fix: `src/dsp/pl_lpc.{h,c}`

### 1.1 Public Curve Constant & Helper (`src/dsp/pl_lpc.h`)
Add immediately next to `pl_lpc_set_formant_mix` / `pl_lpc_get_formant_mix`:
```c
/* WP-101: Hyperbolische Kennlinie fuer Formant Depth (Phase-0-kalibriert an
 * PSOLA+LPC Preserve/Flatten, MAE 3,6..4,4 %):
 *   g(t) = t / (t + alpha * (1 - t)),  alpha = 0.025.
 * Exakte Endpunkte: g(0) == 0.0 (neutral), g(1) == 1.0 (bit-identisch).
 * Gemeinsam genutzt von pl_lpc.c (Audio-Pfad) und DpfVizStage.cpp (Analyzer). */
#define PL_LPC_MIX_CURVE_ALPHA ( 0.025 )

double pl_lpc_mix_curve(double mix);
```

### 1.2 Implementation (`src/dsp/pl_lpc.c`)
1. Implement `pl_lpc_mix_curve(double mix)`:
   ```c
   double pl_lpc_mix_curve(double mix)
   {
       if (!isfinite(mix) || mix >= 1.0)
           return 1.0;
       if (mix <= 0.0)
           return 0.0;
       return mix / (mix + PL_LPC_MIX_CURVE_ALPHA * (1.0 - mix));
   }
   ```
2. **Fix `pl_lpc_reset()` preserving `l->formantMix`:**
   - In `pl_lpc_prepare()` (right next to `l->formantShift = 1.0;` around line 1129):
     ```c
     l->formantMix = 1.0;
     ```
   - In `pl_lpc_reset()` (around lines 1204–1205):
     - Remove `l->formantMix = 1.0;` (add comment matching line 1222: `/* formantMix und formantShift sind Parameter und werden hier NICHT zurueckgesetzt. */`).
     - Change `l->mixCur = 1.0;` → `l->mixCur = l->formantMix;` (clamp safely to `[0.0, 1.0]` if non-finite).
3. **Apply `pl_lpc_mix_curve(l->mixCur)` at all 5 pole-damping sites in `src/dsp/pl_lpc.c`:**
   - `lpc_apply_coefs_shared()` (~line 724):
     ```c
     const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
     gk = gkBase;
     ...
         gk *= gkBase;
     ```
   - `pl_lpc_analyze()` shared path (~line 1691):
     ```c
     const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
     ```
   - `pl_lpc_analyze()` unshared path (~line 1745):
     ```c
     const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
     gk = gkBase;
     ...
         gk *= gkBase;
     ```
   - `pl_lpc_synthesize()` shared NN path (~line 2076):
     ```c
     const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
     ```
   - `pl_lpc_synthesize()` unshared NN path (~line 2115):
     ```c
     const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
     ```
   - **Verify bit-identity at default `formantMix == 1.0`:** `pl_lpc_mix_curve(1.0)` returns literal `1.0`, so `l->gammaCur * 1.0` is bit-identical to the legacy expression.
   - **Keep smoothing (`l->mixCur` tracking `l->formantMix`, `tau = 20 ms`) in slider space `t`** so live drags smoothly glide in perceptual formant contrast.

---

## 2. Phase-Vocoder Wiring: `src/dsp/sparta_pitch_shift.{h,c}` & `src/dsp/pl_voice_pool.c`

### 2.1 Public API (`src/dsp/sparta_pitch_shift.h`)
Add right after `sparta_pitchShift_getFormantScale`:
```c
/* WP-101: Formant-Shift-Ratio im Phase Vocoder (nur bei PRESERVE).
 * 1.0 = Huelle bleibt stehen (bit-identisch), 0.0 = wandert mit der Tonhoehe.
 * Bereich [0.0, 1.0], komponiert multiplikativ mit formantScale. */
void  sparta_pitchShift_setFormantShift(void* hSmb, float ratio);
float sparta_pitchShift_getFormantShift(const void* hSmb);

/* WP-101: Praegestaerke (Formant Depth) im Phase Vocoder (PRESERVE & REMOVE).
 * 1.0 = volle Huelle (bit-identisch), 0.0 = neutral. Skaliert die
 * Cepstrum-Huelle linear in dB: ref * (env / ref)^mix. Bereich [0.0, 1.0]. */
void  sparta_pitchShift_setFormantMix(void* hSmb, float mix);
float sparta_pitchShift_getFormantMix(const void* hSmb);
```

### 2.2 Struct, Lifecycle & Setters (`src/dsp/sparta_pitch_shift.c`)
1. In `struct sparta_pitchShift_data` (right after `float formantScale;`):
   ```c
   float formantShift;         /* WP-101: 1.0=bleibt stehen, 0.0=wandert mit */
   float formantMix;           /* WP-101: 1.0=voll, 0.0=neutral (dB-linear)  */
   ```
2. In `sparta_pitchShift_create()`:
   ```c
   h->formantShift = 1.0f;
   h->formantMix   = 1.0f;
   ```
3. In `sparta_pitchShift_reset()`: Do **NOT** reset `formantShift`, `formantMix`, `formantScale`, or `formantMode` (they are parameters, matching `formantMode`/`formantScale`).
4. Implement `sparta_pitchShift_setFormantShift` / `getFormantShift` and `sparta_pitchShift_setFormantMix` / `getFormantMix` with NaN/Inf-safe clamping to `[0.0f, 1.0f]` (default `1.0f` on non-finite), zero allocations/locks, identical style to `setFormantScale`.

### 2.3 Per-Hop DSP Logic (`src/dsp/sparta_pitch_shift.c`)
Inside the STFT hop loop where `h->formantMode != SPARTA_PITCH_SHIFT_FORMANT_IGNORE && h->formant != NULL`:

1. Read frame-local snapshots once per hop:
   ```c
   const float fMix   = h->formantMix;
   const float fShift = h->formantShift;
   const int   mixNeutral = (fMix <= 1.0e-4f) ? 1 : 0;
   const int   mixScaled  = (!mixNeutral && fMix < 0.9999f) ? 1 : 0;
   ```
2. **Neutral fast-path (`mixNeutral`, i.e., `Formant Depth == 0 %`):**
   - Skip whitening (`gAnaMagn` stays untouched), leave `fenv = NULL` in synthesis, and skip the `anaEnergy / e1` frame energy rescaling (`anaEnergy` stays `0.0`).
   - Result: `Formant Depth == 0 %` is **exact 0.0 dB neutral** in both `PRESERVE` and `REMOVE` (matching `IGNORE`), with zero `logf`/`expf` cost.
3. **Synthesis envelope `gFormantSynEnv` (when `!mixNeutral`):**
   - Copy `env[k]` → `gFormantSynEnv[k]` as today.
   - In the WP-90 low-frequency shelf (`SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode) && fEnd < 1.0`):
     - Scale `downAmt *= fShift;` (at `fShift == 1.0f`, exact 100 % bit-identical; at `fShift == 0.0f`, the original envelope shifts down with pitch so no artificial low shelf is injected).
   - If `mixScaled && ref > PL_FORMANT_ENV_MIN`:
     ```c
     const float invRef = 1.0f / ref;
     for (k = 0; k <= fftFrameSize2; k++) {
         float r = h->gFormantSynEnv[k] * invRef;
         if (!(r > 1.0e-8f))
             r = 1.0e-8f;
         h->gFormantSynEnv[k] = ref * expf(fMix * logf(r));
     }
     ```
4. **Combined warp `gFormantWarpedEnv` (ONLY for `PRESERVE`, when `!mixNeutral`):**
   - Compute:
     ```c
     float effScale = h->formantScale;
     if (SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode)
         && fShift < 0.9999f) {
         const double fr = (isfinite(fEnd) && fEnd > 0.0) ? fEnd : 1.0;
         effScale = (float)(pow(fr, 1.0 - (double)fShift)
                            * (double)h->formantScale);
     }
     if (!isfinite(effScale) || effScale < 0.25f)
         effScale = 0.25f;
     if (effScale > 4.0f)
         effScale = 4.0f;
     ```
   - Build `gFormantWarpedEnv` whenever `h->gFormantWarpedEnv != NULL && fabsf(effScale - 1.0f) > 1.0e-4f` using `invScale = 1.0f / effScale` (reusing the exact existing linear-interpolation loop at lines 987–1010, setting `warpedReady = 1`).
   - **Check bit-identity:** When `fShift == 1.0f` and `h->formantScale == 1.0f`, `effScale == 1.0f`, `fabsf(effScale - 1.0f) <= 1.0e-4f`, `warpedReady == 0` — zero divergence from legacy path!
5. **Analysis whitening loop (when `!mixNeutral`):**
   - For each bin `k = 0..fftFrameSize2`:
     ```c
     float e = env[k];
     if (mixScaled && ref > PL_FORMANT_ENV_MIN) {
         float r = e / ref;
         if (!(r > 1.0e-8f))
             r = 1.0e-8f;
         e = ref * expf(fMix * logf(r));
     }
     ```
   - Keep the existing `envPeak[k] * PL_FORMANT_DIV_FLOOR_REL`, `gMax` (which already reads `gFormantWarpedEnv` when `warpedReady == 1`), `wNoise`, and `wHarmEff` logic unchanged!
6. **Synthesis `fenv` pointer:**
   - Guard with `if (!mixNeutral && SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode) && h->formant != NULL)`.
   - When `warpedReady == 1`, `fenv = h->gFormantWarpedEnv` (which already incorporates both `mix` and `effScale`). When `warpedReady == 0`, `fenv = h->gFormantSynEnv` (which already incorporates `mix`).

### 2.4 Voice-Pool Forwarding (`src/dsp/pl_voice_pool.c`)
1. In voice creation (~lines 760–768, inside `if (vo->engine != NULL)`):
   ```c
   sparta_pitchShift_setFormantShift(vo->engine, (float)pool->formantShift);
   sparta_pitchShift_setFormantMix(vo->engine, (float)pool->formantMix);
   ```
2. In `pl_voice_pool_set_formant_shift()` (~line 1128):
   ```c
   for (v = 0; v < PL_MAX_VOICES; v++) {
       if (pool->voices[v].lpc != NULL)
           pl_lpc_set_formant_shift((PL_Lpc*)pool->voices[v].lpc, ratio);
       if (pool->voices[v].engine != NULL)
           sparta_pitchShift_setFormantShift(pool->voices[v].engine, (float)ratio);
   }
   ```
3. In `pl_voice_pool_set_formant_mix()` (~line 1145):
   ```c
   for (v = 0; v < PL_MAX_VOICES; v++) {
       if (pool->voices[v].lpc != NULL)
           pl_lpc_set_formant_mix((PL_Lpc*)pool->voices[v].lpc, mix);
       if (pool->voices[v].engine != NULL)
           sparta_pitchShift_setFormantMix(pool->voices[v].engine, (float)mix);
   }
   ```

---

## 3. Live Spectrum & Formant Analyzer + Multi-Voice Formant Corridor (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

### 3.1 Visual Design (Zero Clutter, Zero Audio-Thread CPU)
- **Pill 3 (`showSrcK_`, label `"Cepstrum"` on Vocoder / `"Src-k64"` on LPC, color `t.textSecond`):** Always shows the raw, unmodified input formant envelope (reference anchor).
- **Pill 4 (`showNnK_`, color `t.violet`):**
  - Dynamic label:
    - `"NN-k64"` when `!isVocoder && fmode == 1 && fmodel > 0`
    - `"Target"` otherwise (active whenever `fmode != 0` in **both** LPC and Phase Vocoder!)
  - Pill is dimmed ONLY when `fmode == 0` (Off).
  - Draws the **effective applied formant envelope** (`envTargetSm_`), plus — whenever active voices have differing warp factors — a translucent violet **Formant Corridor** ribbon (`envBandLoSm_`..`envBandHiSm_`, fill `ac(t.violet, 0.14f)`, edges `ac(t.violet, 0.30f)` `0.8f` px) behind the crisp `1.6f` px violet center curve.

### 3.2 Pure UI-Thread Math (60 Hz)
1. **Include `pl_lpc.h`** in `hosts/dpf/DpfVizStage.cpp` to call `pl_lpc_mix_curve(double)` directly (guaranteed 1:1 with DSP).
2. **Helper `computeLpcEnvelopeDb(const float* k, int order, double sr, float mixEff, float deemphWeight, float* outBinsDb)`** (or keep the 4-arg overload calling the 6-arg version with `mixEff = 1.0f, deemphWeight = 1.0f`):
   - Step-up `k → cur[1..order]` as today.
   - Apply pole damping:
     ```c
     float gk = mixEff;
     for (int i = 1; i <= order; ++i) {
         work[i] = -cur[i] * gk;
         gk *= mixEff;
     }
     ```
   - `db = -20.0f * std::log10(mag) - deemphWeight * deemphDb_[b];`
   - Note on `deemphWeight`:
     - For `Src-k64`: `mixEff = 1.0f`, `deemphWeight = 1.0f` (unchanged!).
     - For `Target` in `Preserve`: `mixEff = (float)pl_lpc_mix_curve(mix)`, `deemphWeight = mix` (at `mix = 1.0`, identical to `Src-k64`; at `mix = 0.0`, completely flat `0 dB` horizontal line, visually matching Phase Vocoder!).
3. **Helper `warpEnvelopeDb(const float* srcDb, float alpha, float* dstDb)`:**
   - Resample `srcDb[0..kBins-1]` at fractional bin `pos = (float)b / alpha`, clamped to `[0, kBins - 1]`, linear interpolation.
   - Guard `alpha = clampf(alpha, 0.25f, 4.0f)`.
4. **Helper `computeVoiceWarpRange(const PL_UiState& ui, int fmode, float formantShift, float humAmt, float humSpreadPct, float fallbackFactor, float* outCenter, float* outMin, float* outMax)`:**
   - In `Flatten` (`fmode == 2`): `*outCenter = *outMin = *outMax = 1.0f;` (no shift/spread in Flatten).
   - In `Preserve` (`fmode == 1`):
     - Iterate over `v = 0..PL_MAX_VOICES - 1` where `ui.voiceState[v] != PL_VOICE_IDLE && ui.voiceFactor[v] > 0.0f`.
     - For each active voice:
       - `const float fac = ui.voiceFactor[v];`
       - `const float shiftAlpha = (formantShift < 0.9999f) ? std::pow(fac, 1.0f - formantShift) : 1.0f;`
       - `const float spreadScale = (v < PL_HUMANIZE_MAX_VOICES && humAmt > 1e-4f && humSpreadPct > 1e-4f) ? (1.0f + 0.01f * ui.voiceHumFormantPct[v]) : 1.0f;`
       - `const float a = clampf(shiftAlpha * spreadScale, 0.25f, 4.0f);`
       - Track `minA`, `maxA`, and geometric mean `exp(mean(log(a)))` for `centerA`!
     - If no active voice had `voiceFactor > 0.0f`, fall back to `shiftAlpha = std::pow(fallbackFactor, 1.0f - formantShift)`, `centerA = minA = maxA = shiftAlpha`.
5. **Target Curve Construction (`envTargetRawDb_`) & Calibration:**
   - Read `const float mix = clampf(host.vizParam(PL_PARAM_FORMANT_MIX) * 0.01f, 0.0f, 1.0f);`
   - Read `const float shift = clampf(host.vizParam(PL_PARAM_FORMANT_SHIFT) * 0.01f, 0.0f, 1.0f);`
   - **On LPC motors (`!isVocoder`, `voiceActive && fmode != 0`):**
     - `envSrcRawDb_` computed with `mixEff = 1.0f, deemphWeight = 1.0f`, calibrated by shared `off` against `specInDb_` (`100..5000 Hz` mean) — **unchanged**.
     - `baseK = (nnCurveAllowed && nnValid) ? nnK : srcK`.
     - If `fmode == 1` (`Preserve`):
       - Compute damped target base curve `baseTgtDb` with `mixEff = (float)pl_lpc_mix_curve(mix)`, `deemphWeight = mix`.
       - Level-align `baseTgtDb` mean over `100..5000 Hz` to `envSrcRawDb_` mean (if `!nnValid`), OR apply the same shared `off` (if `nnValid` so the Src vs NN level offset remains visible when `mix == 1.0`, blending smoothly to mean-aligned as `mix → 0`!).
       - Warp `baseTgtDb` by `centerA` → `envTargetRawDb_`.
     - Else (`fmode == 2`, `Flatten`):
       - Compute the remaining output formant contrast: `remMix = 1.0f - mix` (at `Depth = 0 %` → full original curve; at `Depth = 100 %` → flat horizontal line; at `50 %` → half-flattened!).
       - Compute `envTargetRawDb_` via `computeLpcEnvelopeDb(srcK, order, sr, (float)pl_lpc_mix_curve(remMix), remMix, ...)` and align mean over `100..5000 Hz` to `envSrcRawDb_` mean.
   - **On Phase Vocoder (`isVocoder`, `cepActive` — update condition to `(fmode != 0) && (showSrcK_ || showNnK_) && (ui.activeVoices > 0) && (magInMax / norm > 1.0e-4f)`):**
     - `envSrcRawDb_` computed from `pl_formant_envelope` as today.
     - Compute mean `srcMean` of `envSrcRawDb_` over `100..5000 Hz`.
     - If `fmode == 1` (`Preserve`):
       - `baseTgtDb[b] = clampf(srcMean + mix * (envSrcRawDb_[b] - srcMean), kDbMin, kDbMax);`
       - Warp `baseTgtDb` by `centerA` → `envTargetRawDb_`.
     - Else (`fmode == 2`, `Flatten`):
       - `const float rem = 1.0f - mix;`
       - `envTargetRawDb_[b] = clampf(srcMean + rem * (envSrcRawDb_[b] - srcMean), kDbMin, kDbMax);`
6. **Multi-Voice Formant Corridor (`envBandLoRawDb_`, `envBandHiRawDb_`):**
   - Active when `fmode == 1 && mix > 0.01f && (maxA - minA) > 0.005f`.
   - Sample 5 evenly spaced geometric warp points `a_s = minA * pow(maxA / minA, s / 4.0f)` for `s = 0..4` from `baseTgtDb` and take bin-wise `min` → `envBandLoRawDb_[b]` and `max` → `envBandHiRawDb_[b]` (also include `envTargetRawDb_[b]` so the center line is always strictly inside the corridor).
   - Smooth `envTargetSm_`, `envBandLoSm_`, `envBandHiSm_` with the exact same framerate-independent 1-pole smoother `alpha` as `envSrcSm_`; when inactive/silent/Off, decay cleanly to `kDbMin` (and reset on motor switch).
   - Drawing helper `drawSpectrumBand(...)` in `DpfVizStage.cpp`: uses `specCurveBin0_/Bin1_/Frac_` (280 steps), fills quads `AddQuadFilled` with `ac(t.violet, 0.14f)` and strokes upper/lower outlines with `ac(t.violet, 0.30f)` (`0.8f` px), drawn right before the `1.6f` px `envTargetSm_` polyline.

### 3.3 Backwards-Compatible Test Hooks (`hosts/dpf/DpfVizStage.hpp`)
Keep existing `PL_DPF_TEST_HOOKS` intact so `V1..V4` in `tests/dpf_viz_test.cpp` remain 100 % valid, and add target/corridor hooks:
- `testNnEnvelopeVisible()`: returns `nnActive_ && targetSmInit_ && envelopeVisible(envTargetSm_)` (true ONLY when `!isVocoder && fmode == 1 && fmodel > 0` and NN curve is active — preserves `V2` and `V3` semantics!).
- Add:
  ```cpp
  bool   testTargetEnvelopeVisible() const { return targetSmInit_ && envelopeVisible(envTargetSm_); }
  const float* testEnvTargetSm() const { return envTargetSm_; }
  bool   testSpreadBandVisible() const { return bandSmActive_ && envelopeVisible(envBandHiSm_); }
  const float* testEnvBandLoSm() const { return envBandLoSm_; }
  const float* testEnvBandHiSm() const { return envBandHiSm_; }
  ```

---

## 4. DPF UI Label & `Flatten` Gating Polish (`hosts/dpf/PitchLabDpfUI.cpp`)

1. In `PitchLabDpfUI::paramEnabled()` (~line 1055):
   ```cpp
   case PL_PARAM_FORMANT_SHIFT:
       return fMode == 1; /* Only when Formant = Preserve */
   case PL_PARAM_FORMANT_MIX:
       return fMode != 0;
   ```
2. In `PitchLabDpfUI::paramDisabledReason()` (~line 4270):
   ```cpp
   case PL_PARAM_FORMANT_SHIFT:
       return "Only when Formant = Preserve";
   case PL_PARAM_FORMANT_MIX:
   case PL_PARAM_LPC_ORDER:
       return "Only when Formant != Off";
   ```
3. In `DeckFormant` (~lines 2865–2875):
   - Card subtitle badge: `(motor == 0) ? "Cepstrum" : "Shared LPC / NN"` (read `const int motor = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);`).
   - Change line 2873:
     ```cpp
     drawLabeledSlider("Formant Depth", PL_PARAM_FORMANT_MIX, t.violet,
                       cw, "%.0f %%");
     ```
     (Line 2871 stays `"Formant Shift"`.)

---

## 5. Verification, Tests & Documentation

### 5.1 New Pure-C11 Unit Test: `tests/formant_depth_shift_test.c`
Register in `tests/CMakeLists.txt` as target `pl_formant_depth_shift_test`, ctest name `formant_depth_shift` (label `core`, links `pl_instance pl_dsp m`). Verify:
- **FDS1 — `pl_lpc_mix_curve` math:** exact endpoints `0.0 -> 0.0`, `1.0 -> 1.0`, NaN/Inf clamping, strict monotonicity on `[0, 1]`, `g(0.5) ≈ 0.9756` (`±1e-3`).
- **FDS2 — `pl_lpc_reset` preserves `formantMix`:** setting `formantMix = 0.4` then calling `pl_lpc_reset()` (and end-to-end `pl_instance_prepare()` with `PL_PARAM_FORMANT_MIX = 40.0f`) keeps `40 %` active instead of resetting to `100 %`.
- **FDS3 — LPC `Formant Depth` midrange spread (PSOLA, `+7 st`, synthetic `/a/`):** `50 %` lands in `[35 %, 65 %]` of the `0 % → 100 %` formant preservation span (previously `< 5 %`!); `0 %` matches `Ignore` within `1.0 dB`; `100 %` preserves full formant (`> +3 dB` over shifted band).
- **FDS4 — Phase Vocoder `Formant Depth` (`Preserve` & `Flatten`):**
  - `Preserve +7 st`: `100 %` preserves formant (`F1` band clearly above shifted band), `0 %` matches `Ignore` within `1.0 dB`, `50 %` sits strictly between `0 %` and `100 %` (`[25 %, 75 %]` of span), RMS stays balanced across `0 / 50 / 100 %` (`ratio < 1.25`).
  - `Flatten 0 st`: `100 %` flattens F1 peak significantly relative to `0 %`, `50 %` sits strictly between `0 %` and `100 %`.
  - Unity-pitch round-trip (`0 st`, `Preserve`): RMS and spectral balance stay neutral at `0 / 50 / 100 %`.
- **FDS5 — Phase Vocoder `Formant Shift` (`Preserve`, `+7 st` and `-7 st`):**
  - `100 %` keeps formant peak near original `F1`; `0 %` shifts formant energy toward `factor * F1`; `50 %` sits monotonically between `100 %` and `0 %`.
  - Composes cleanly with `humanizeFormantSpread > 0 %` (`0` NaN/Inf, finite bounded output).
- **FDS6 — Default `100 % / 100 %` bit-identity & RT-Guard:**
  - `pl_rt_guard` reports `0` allocations and `0` locks during live `Formant Depth` & `Formant Shift` sweeps on both PSOLA (LPC) and Phase Vocoder.

### 5.2 Extend `tests/dpf_viz_test.cpp` (`V5` — Live Formant Depth, Shift & Multi-Voice Corridor)
Keep `V1..V4` passing unchanged and add `testV5FormantDepthShiftAndCorridor()`:
- **V5a (LPC — PSOLA, `+7 st`):**
  - `Target` curve visible at `Depth = 100 %, Shift = 100 %`; lowering `Depth` from `100 % → 20 % → 0 %` strictly reduces `Target` curve dynamic range (std-dev over `150..4500 Hz`) while `Src-k64` stays unchanged.
  - Lowering `Shift` from `100 % → 0 %` at `+7 st` visibly shifts the `Target` curve peak frequency upward (`> +250 Hz`) while `Src-k64` peak stays at `~800 Hz`.
  - `Flatten` mode (`Formant Mode = 2`): at `Depth = 100 %`, `Target` dynamic range is near `0 dB` (`< 2 dB`); at `Depth = 0 %`, `Target` matches `Src-k64`.
- **V5b (Phase Vocoder, `+7 st`):**
  - `Target` curve visible (`testTargetEnvelopeVisible() == true`, `testNnEnvelopeVisible() == false`); lowering `Depth` flattens `Target`; lowering `Shift` shifts `Target` peak upward while `Cepstrum` stays anchored.
- **V5c (Multi-Voice Formant Corridor):**
  - Single voice without spread: `testSpreadBandVisible() == false`.
  - Multi-voice (e.g. `Fixed Stack` or `MIDI Poly` with `Humanize = 100 %, Formant Spread = 25 %`): `testSpreadBandVisible() == true`, and `envBandHiSm_[b] >= envBandLoSm_[b]` across all bins with measurable corridor width (`max(Hi - Lo) > 2.0 dB`).

### 5.3 Full Regression & Headless Visual Check
1. Core build + tests: `ctest --test-dir build-core -L core --output-on-failure` — verify all existing passing tests stay green (note: the 5 documented pre-existing failures `psync_mod`, `psola_shift`, `psola_mix`, `package_e`, `package_d` are untouched baseline altlasten; **all** audio goldens `offline_render`, `instance_render`, `ab_null`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `router`, `staccato_dynamics` MUST remain 100 % green and bit-identical!).
2. DPF build + tests: `make dpf`, `make test-dpf`, plus `dpf_viz` and `dpf_presets` in `build-dpf-test`.
3. Headless UI screenshot verification on Xvfb `:95` (NEVER `:99..:106`!) saved to `tmp/wp101_ui/`:
   - `Formant & Beatbox` deck showing `"Formant Shift"` / `"Formant Depth"` labels (and `Formant Shift` greyed out in `Flatten` mode).
   - `Spectrum & Formant` tab showing:
     1. Gray `Src-k64` + violet `Target` diverging at `Depth = 40 %`, `Shift = 30 %` (`+7 st`),
     2. Gray `Cepstrum` + violet `Target` on Phase Vocoder,
     3. Translucent violet **Formant Corridor** active with `Fixed Stack` + `Formant Spread = 30 %`.

### 5.4 Documentation Updates (after review & local fast-forward merge)
- `docs/PARAMETERS.md`: Update handwritten sections `## 8b` (`formantShiftRatio`) and `## 8c` (`formantMix`) to document Phase Vocoder support and the `α = 0.025` non-linear LPC curve (without altering the auto-generated parameter table markers).
- `docs/STATUS.md`, `ROADMAP.md` (add `WP-101` `✅️`), and `OPEN_TOPICS.md` (remove completed item 1, add any follow-up notes).
