# Plan WP-99d: Click-Free Humanize Activation, Expressive Onset Scoop, Unison Mix Neutrality & 16-Voice Swarm Visualization

**Branch:** `feat/package-wp99-multi-voice-free-unison` (continue directly on top of `9989a81` before merging the complete WP-99 feature to `main`)
**Parameter Contract:** **Unchanged (`81` host parameters)** — ZERO changes to `PL_ParamId`, `params_golden.txt`, or `docs/PARAMETERS.md`.
**Audio Goldens:** **Unchanged** — `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix` MUST all remain **100 % bit-identical**.

**Scope (4 User-Approved Improvements):**
1. **Click-Free `Humanize` `0 % -> > 0 %` Activation + Live `Timing Spread` Update (`src/dsp/pl_humanize.c`):**
   - Previously, `pl_humanize_process_sample()` bypassed writing into `delayBuf` when `amount == 0` (or `timingMs == 0`), so toggling `Humanize` ON mid-note jumped instantly from live `raw` into empty/stale `delayBuf` samples (loud click!), and changing `Timing Spread` live did not update `tapCurSamp`/`lastDelayMs` until the next voice trigger.
   - Fix: when `Humanize` activates from `0 %`, start cleanly at `delay = 0` (`raw`), fill `delayBuf` with live audio (`delayFill` counter), and crossfade smoothly over `25 ms` from `0 -> targetSamp` ONLY once `delayFill >= ceil(targetSamp) + 2`. Always write `raw` into `delayBuf` whenever `amount > 1e-6f` (even when `timingMs == 0`) so live `Timing Spread` adjustments crossfade click-free immediately and update `lastDelayMs` live (`0.0 ms` when `Timing Spread = 0`). At `amount <= 1e-6f`: **100 % bit-identical bypass**.
2. **More Expressive `Onset Scoop` (`src/dsp/pl_humanize.c`):**
   - Widen scoop depth at `100 %` from `-15..-55 ct` (`45..95 ms`) to **`-50..-200 ct`** (up to 2 full semitones!) with **`70..180 ms`** settle time, using a smooth progressive curve `scoopCurve = scoop * (0.35f + 0.65f * scoop)` so moderate settings (`25–40 %`) remain natural vocal scoops (`~-20..-75 ct`) while `70–100 %` deliver bold, unmistakably audible & Piano-Roll-visible Gospel/R&B scoops!
3. **Unison Level Neutrality (`hosts/dpf/DpfPresets.cpp`):**
   - Switch the `"Unison Vocal Chorus"` factory preset from `Voice Mix = 1/sqrt(N)` (`1.0`) to **`1/N` (`0.0`)** so 6–16 coherent unison voices stay level-neutral (`0 dB`) without `+12 dB` clipping when `Humanize = 0 %`. (Leave `ap_coef_for` untouched to preserve all `MIDI Poly` audio goldens.)
4. **16-Voice Graphical "Voice Swarm" Visualization in `DeckHumanize` (`src/dsp/pl_humanize.{h,c}`, `src/core/pl_instance.{h,c}`, `hosts/dpf/PitchLabDpfUI.{hpp,cpp}`):**
   - Replace the 8 tiny text boxes in `HUMANIZE & LIVE VOICES` with a single, clean **2D 16-Voice Swarm Canvas** showing **all 16 voices (`V1..V16`)** at a glance with **zero numbers to read**:
     - **X-axis (left → right):** `Timing Spread` (`0..30 ms`), with crisp `0 ms` onset reference line on the left.
     - **Y-axis (center = `0 ct`, up `+`, down `-`):** `Pitch Drift` + `Onset Scoop`, with a subtle horizontal `0 ct` center line and a **fading motion trail (Schweif)** per voice (`kSwarmTrailLen = 10` UI frames) so downward onset scoops visibly arc upward into tune!
     - **Dot radius / brightness:** live `Voice Dynamics` gain (`voiceHumGain[0..15]` added to `PL_UiState`, `0.70..1.30`, larger/brighter for louder voices, smaller/softer for quieter voices).
     - **Dot color:** live `Formant Spread` gradient (**cool cyan** for darker `-` formants → **amber** at `0 %` → **warm magenta/rose** for brighter `+` formants).
     - **Active voices only:** voices `0..15` with `ui_.voiceState[v] != PL_VOICE_IDLE` glow brightly (inactive voices hidden or faint ticks so actual swarm size `1..16` is immediately visible).

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/` MUST stay pure C11; zero RT alloc/lock/log.
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, or any golden file in `tests/baseline/`.
- **Xvfb:** NEVER use displays `:99..:106` (user's live DAW). Use e.g. `:95`.
- No `git push`.

---

## 1. Click-Free Humanize Activation, Live Timing & Expressive Scoop (`src/dsp/pl_humanize.{h,c}`)

### 1.1 Telemetry Extension (`src/dsp/pl_humanize.h`)
Extend `pl_humanize_get_telemetry` with a 4th optional NULL-safe output array for per-voice gain (`Voice Dynamics`, `PL_HUMANIZE_MAX_VOICES` = `16` floats, exact `1.0f` when bypassed):
```c
void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents,
                               float* outDelayMs, float* outFormantPct,
                               float* outGain);
```
Update the 3 internal forwarding call sites (`pl_poly_engine.{h,c}`, `pl_poly_swap.{h,c}`, `pl_instance.{h,c}`) and `tests/humanize_test.c`.

### 1.2 Click-Free Delay Warmup & Live Timing Tracking (`src/dsp/pl_humanize.c`)
Add fields to `struct PL_HumanizeVoice`:
```c
float timingFrac;        /* [0, 1] deterministic staggered slot + jitter */
float pendingTargetSamp; /* desired delay in samples */
int   delayFill;         /* valid contiguous samples written into delayBuf */
int   wasActive;         /* 0 = bypassed, 1 = active */
```
Helper `static float hum_default_timing_frac(int voice)`:
- Same formula as existing base slot:
  `base = (float)(((voice * 5 + 1) % PL_HUMANIZE_MAX_VOICES)) / (float)(PL_HUMANIZE_MAX_VOICES - 1);`
  `frac = 0.70f * base;` (`if (voice == 0) frac *= 0.5f;`).
- Initialize `hv->timingFrac = hum_default_timing_frac(v); hv->pendingTargetSamp = 0.0f; hv->delayFill = 0; hv->wasActive = 0;` in `pl_humanize_create()` and `pl_humanize_reset()`.

State transitions:
1. **Bypass (`amount <= 1.0e-6f`):**
   - `pl_humanize_process_sample`: immediately `return raw;` (**100 % bit-identical bypass**!).
   - `pl_humanize_tick_frame` & `pl_humanize_trigger_voice`: reset `hv->wasActive = 0; hv->delayFill = 0; hv->tapOldSamp = 0.0f; hv->tapCurSamp = 0.0f; hv->tapFade = 1.0f; hv->pendingTargetSamp = 0.0f; hv->lastDelayMs = 0.0f;` (and `gainCur = 1.0f`, `scoopPos = 0.0f`, etc.).
2. **Activating `0 % -> > 0 %` (in `pl_humanize_tick_frame` or `pl_humanize_trigger_voice`):**
   - Whenever `hv->wasActive == 0`:
     `hv->wasActive = 1; hv->delayFill = 0; hv->tapOldSamp = 0.0f; hv->tapCurSamp = 0.0f; hv->tapFade = 1.0f;`
   - Compute `targetSamp = effTimingMs * hv->timingFrac * (float)h->sampleRate * 0.001f;` (clamped to `[0, delayCap - 3]`).
   - Store `hv->pendingTargetSamp = targetSamp;`.
   - If `hv->delayFill >= (int)ceilf(targetSamp) + 2` AND `fabsf(targetSamp - hv->tapCurSamp) > 0.5f`:
     kick off 25-ms crossfade immediately (`hv->tapOldSamp = hum_effective_delay_samp(hv); hv->tapCurSamp = targetSamp; hv->tapFade = 0.0f;`).
   - Else (buffer still warming up for `targetSamp` samples): keep `tapOldSamp = tapCurSamp = 0.0f` (`raw`), and let `pl_humanize_process_sample` automatically start the 25-ms crossfade the exact sample `hv->delayFill >= (int)ceilf(hv->pendingTargetSamp) + 2`!
3. **Inside `pl_humanize_process_sample(h, voice, raw)` (when `amount > 1.0e-6f`):**
   - **Remove** the early `if (timingMs <= 1e-4f) return raw;` bypass so `delayBuf` ALWAYS stays warm with live audio while `Humanize > 0 %` (when `timingMs == 0`, `tapCurSamp` crossfades smoothly to `0.0f`, reading `delayBuf[writePos] == raw` with zero latency and zero clicks when `timingMs` is dragged up!).
   - Always write `v->delayBuf[v->writePos] = raw;` and increment `if (v->delayFill < v->delayCap) v->delayFill++;`.
   - Check pending warmup trigger:
     ```c
     if (v->tapFade >= 1.0f
         && fabsf(v->pendingTargetSamp - v->tapCurSamp) > 0.5f
         && v->delayFill >= (int)ceilf(v->pendingTargetSamp) + 2) {
         v->tapOldSamp = v->tapCurSamp;
         v->tapCurSamp = v->pendingTargetSamp;
         v->tapFade = 0.0f;
     }
     ```
   - Perform the existing linear dual-tap read & 25-ms crossfade.
4. **Live `Timing Spread` Tracking (`pl_humanize_tick_frame`):**
   - For every active voice in `pl_humanize_tick_frame`, recompute `targetSamp = effTimingMs * hv->timingFrac * (float)h->sampleRate * 0.001f;` (clamped `[0, delayCap - 3]`).
   - Update `hv->pendingTargetSamp = targetSamp;`.
   - If `hv->delayFill >= (int)ceilf(targetSamp) + 2 && fabsf(targetSamp - hv->tapCurSamp) > 0.5f && hv->tapFade >= 0.999f`: start 25-ms crossfade (`tapOldSamp = hum_effective_delay_samp(hv); tapCurSamp = targetSamp; tapFade = 0.0f;`).
   - Also if `effTimingMs <= 1.0e-4f` and `hv->tapCurSamp > 0.0f`: immediately crossfade `tapCurSamp` back to `0.0f` (`tapOldSamp = hum_effective_delay_samp(hv); tapCurSamp = 0.0f; tapFade = 0.0f;`) so `lastDelayMs` smoothly reaches `0.0 ms`!
   - Compute `hv->lastDelayMs = hum_effective_delay_samp(hv) * 1000.0f / (float)h->sampleRate;`.
5. **Expressive `Onset Scoop` (`pl_humanize_trigger_voice` & `pl_humanize_tick_frame`):**
   - In `pl_humanize_trigger_voice`:
     ```c
     if (scoop > 0.0f) {
         const float scCurve = scoop * (0.35f + 0.65f * scoop);
         const float depth = hum_clampf(
             (50.0f + 150.0f * hum_rng_unit(v)) * scCurve, 0.0f, 210.0f);
         const float settle = 0.070f + 0.110f * hum_rng_unit(v);
         v->scoopPos    = -depth;
         v->scoopVel    = 0.0f;
         v->scoopZeta   = 0.66f + 0.16f * hum_rng_unit(v);
         v->scoopOmega  = 4.0f / (v->scoopZeta * settle);
         v->scoopActive = (depth > 0.05f) ? 1 : 0;
     }
     ```
     Check values:
     - At `Onset Scoop = 35 %` (`amount = 100 %`): `scCurve = 0.202` → depth `-10..-40 ct`, settle `70..180 ms` (natural subtle vocal scoop!).
     - At `Onset Scoop = 65 %` (`amount = 100 %`): `scCurve = 0.502` → depth `-25..-100 ct` (audible Gospel scoop!).
     - At `Onset Scoop = 100 %` (`amount = 100 %`): `scCurve = 1.000` → depth **`-50..-200 ct`** (up to 2 full semitones, unmistakable in audio AND clearly visible in the Piano Roll and Swarm Viz!).
   - Widen scoop safety clamps in `pl_humanize_tick_frame`:
     - `hv->scoopPos = hum_clampf(hv->scoopPos, -240.0f, 50.0f);`
     - `hv->lastTotalCents = hum_clampf(hv->lastTotalCents, -350.0f, 350.0f);`

---

## 2. Live Gain Telemetry (`src/core/pl_instance.{h,c}`)

1. In `src/core/pl_instance.h` (`PL_UiState`):
   Add `float voiceHumGain[PL_HUMANIZE_MAX_VOICES];` directly after `voiceHumFormantPct[PL_HUMANIZE_MAX_VOICES]`.
2. In `src/core/pl_instance.c`:
   - Add `_Atomic float uiVoiceHumGain[PL_HUMANIZE_MAX_VOICES];` (initialized to `1.0f` in `create()` and `prepare()`).
   - Forward `humGain` from `pl_poly_swap_get_humanize_telemetry(s->polySwap, humCents, humDelay, humFormant, humGain)` into `uiVoiceHumGain` (relaxed atomics) and copy into `out->voiceHumGain[v]` in `pl_instance_get_ui()`.
   - When poly engine is inactive, store `1.0f`.

---

## 3. Unison Factory Preset Mix Neutrality (`hosts/dpf/DpfPresets.cpp`)

- In `"Unison Vocal Chorus"`: change `setParam(p, PL_PARAM_VOICE_MIX, 1.0);` to **`setParam(p, PL_PARAM_VOICE_MIX, 0.0);`** (`1/N`), so 6–16 coherent unison voices stay level-neutral (`0 dB`) without clipping even when `Humanize = 0 %`. Update any matching assertion in `tests/dpf_presets_test.cpp`.

---

## 4. 16-Voice Graphical "Voice Swarm" Visualization (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

### 4.1 Trail History State (`hosts/dpf/PitchLabDpfUI.hpp`)
Add lightweight UI-only ring buffers (zero audio-thread interaction):
```cpp
static constexpr int kSwarmTrailLen = 10;
float swarmTrailX_[PL_HUMANIZE_MAX_VOICES][kSwarmTrailLen] = {};
float swarmTrailY_[PL_HUMANIZE_MAX_VOICES][kSwarmTrailLen] = {};
int   swarmTrailCount_[PL_HUMANIZE_MAX_VOICES] = {};
int   swarmTrailHead_[PL_HUMANIZE_MAX_VOICES] = {};
```

### 4.2 Canvas Rendering in `DeckHumanize` → `HUMANIZE & LIVE VOICES` (`hosts/dpf/PitchLabDpfUI.cpp`)
Replace the old 2×4 text-box grid (`lines ~3300–3360`) with a crisp dark stage canvas filling the remaining height of `##humA` (both at normal `1140×800` and compact `760×640`, zero clipping, zero scrollbars!):

1. **Background & Minimal Axis Guides (Zero Cluttered Numbers):**
   - Rounded dark input frame (`t.bgInput` fill, `t.border` stroke, `3 px` radius).
   - **Left vertical onset line** (`x0 = cmin.x + 12.0f`, `t.borderStrong`, subtle `"0 ms"` / `"Delay →"` micro-label in `t.textMuted`, `7.5f` font at bottom-left/bottom-right).
   - **Horizontal center pitch line** (`yMid = 0.5f * (cmin.y + cmax.y)`, `t.borderStrong`, subtle `"+ct"` / `"-ct"` micro-marks at far right).
   - Subtle vertical dashed/faint quarter grid lines (`10 ms`, `20 ms`, `30 ms`) and faint `±100 ct` reference lines.
2. **Coordinate Mapping for Every Voice `v = 0..15` (`PL_HUMANIZE_MAX_VOICES`):**
   - Active check: `const bool vActive = haveUi_ && (ui_.voiceState[v] != PL_VOICE_IDLE);`
   - `delayMs = haveUi_ ? ui_.voiceHumDelayMs[v] : 0.0f;`
   - `cents   = haveUi_ ? ui_.voiceHumCents[v] : 0.0f;`
   - `fmtPct  = haveUi_ ? ui_.voiceHumFormantPct[v] : 0.0f;`
   - `gain    = haveUi_ ? ui_.voiceHumGain[v] : 1.0f;`
   - **X (Timing Spread `0..30 ms`):**
     `nx = clampf(delayMs / 30.0f, 0.0f, 1.0f);`
     `px = x0 + nx * (xMax - x0);`
     *(When `delayMs == 0` and multiple voices are active, add a tiny `±1.5 px` deterministic vertical/horizontal micro-spread or stack cleanly on `x0` so dots don't completely hide each other, while staying visually right on the `0 ms` onset line!)*
   - **Y (Pitch Drift + Onset Scoop `±200 ct`, soft-compressed so small `±15 ct` drift is clearly visible AND `-200 ct` scoop fits cleanly inside the box!):**
     Use smooth `tanh`-like compression:
     `ny = (cents / (fabsf(cents) + 45.0f));` (maps `±15 ct -> ±25 %` height, `±45 ct -> ±50 %`, `-200 ct -> -82 %` height — BOTH subtle pitch drift AND huge `-200 ct` scoops look crystal clear without ever clipping the box!!).
     `py = yMid - ny * halfH;`
   - **Radius (Voice Dynamics `gain` in `[0.75, 1.25]`):**
     `r = clampf(4.2f + (gain - 1.0f) * 11.0f, 2.4f, 6.8f);` (scaled slightly smaller in `compactCard`).
   - **Color (Formant Spread `fmtPct` in `[-50, +50]`):**
     `nf = clampf(fmtPct / 15.0f, -1.0f, 1.0f);` (saturates nicely already at `±15 %` so both natural `±4 %` and extreme `±50 %` read clearly!).
     - `nf < 0`: blend `t.amber` → `t.cyan` (`-` darker formants = cool cyan).
     - `nf > 0`: blend `t.amber` → `t.violet` / warm magenta (`+` brighter formants = warm violet/magenta).
     - `nf == 0` (or Humanize Off): `t.amber` (or muted `t.textMuted` when `Humanize == 0 %`).
3. **Motion Trail (Scoop-Schweif):**
   - For each active voice `v`, push `(px, py)` into `swarmTrailX_/Y_[v]` once per frame (clear `swarmTrailCount_[v] = 0` when voice goes idle or `Humanize == 0 %`).
   - Draw fading polyline segments from oldest to newest (`alpha` ramping `0.05 -> 0.55`, thickness `1.0 -> 2.0 px`) in the voice's formant color — on every onset scoop, all active voices visibly sweep upward from the bottom with glowing comet tails!
   - Draw a soft outer glow circle (`r + 2.5f`, alpha `0.20`) + crisp filled dot (`r`, alpha `0.95`) on top.
4. **Compact Visual Legend Strip (tiny 1-line icon legend at top-right or bottom of canvas, no clutter):**
   - E.g. muted micro-hints: `Delay →` (bottom-left), `Cyan −Fmt / Magenta +Fmt` (top-right, only ~`7.5f` muted font) + tiny active voice count pill e.g. `16v` when active.
   - Optional hover tooltip: hovering the canvas shows a concise legend explaining all 4 visual dimensions (X = Timing, Y + Trail = Drift & Scoop, Size = Dynamics, Color = Formant).

---

## 5. Tests & Verification Gates

### 5.1 Unit & Integration Tests
1. **`tests/humanize_test.c`:**
   - Update `HM3` `preRoll` to `60 ms` (`0.060 * SR`, allowing `20 ms` delay fill + `25 ms` crossfade + margin).
   - Update `HM4` & `HM6` bounds to match the new `-50..-200 ct` / `70..180 ms` scoop (`HM4`: `fabsf(semis) < 2.60f`, settle check at `600 ms`; `HM6`: `steps600ms`, `c >= -220.0f && c <= 45.0f`, settle `< 0.25 ct`).
   - Add **`HM11` (Click-Free `0 % -> 80 %` Mid-Sine Activation & Live `Timing Spread` Sweep):**
     - Feed continuous `0.4`-amplitude `220 Hz` sine wave with `Humanize = 0 %` (`500` samples), then switch `Humanize` to `80 %` (`Timing = 15 ms`) mid-wave for `3000` samples, then drop `Timing` to `0 ms` live for `2000` samples:
     - Assert `maxSampleJump < 0.05f` across the entire transition (proves zero click on `0 % -> > 0 %` AND zero click on live `Timing -> 0 ms`!), AND verify `lastDelayMs` smoothly returns to `< 0.1 ms` when `Timing == 0 ms`!
   - Update `pl_humanize_get_telemetry` calls for the 4th `outGain` parameter (verify `1.0f` at bypass, `!= 1.0f` when `Dynamics > 0`).
2. **`tests/fixed_stack_test.c`:**
   - Update `FS5b` upper scoop bound to match new `1×` scoop max (`220 ct` + `30 ct` static = `< 260 ct`; verify `Glide = 0 / 200 / 1000 ms` still match within `< 0.5 ct`!).
3. **`tests/dpf_adapter_test.cpp` & `tests/dpf_presets_test.cpp`:**
   - Verify `ui.voiceHumGain[0..15]` is exact `1.0f` at bypass and varies when `Dynamics > 0`.
   - Update `"Unison Vocal Chorus"` expectation to `Voice Mix == 0.0` (`1/N`).

### 5.2 Mandatory Verification Checklist
- [ ] Core build without JUCE (`build-core`) warning-free.
- [ ] `ctest --test-dir build-core -L core --output-on-failure`: `humanize_test` (`HM1..HM11`), `fixed_stack` (`FS1..FS7`), `formant_humanize`, `harmony`, `formant`, `detector_sync`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `offline_render`, `instance_render`, `staccato_dynamics` all **PASS**.
- [ ] `git diff tests/baseline/` is **completely empty** (ZERO golden changes!).
- [ ] `python3 tests/ui_param_coverage.py`: **81/81 PASS**.
- [ ] DPF build & tests (`make dpf && make test-dpf`, plus `dpf_presets` & `dpf_viz`): **PASS**.
- [ ] ASan/UBSan clean on `humanize_test`, `fixed_stack`, `formant_humanize`, `dpf_adapter`; TSan clean on `humanize_test` & `fixed_stack`.
- [ ] Headless DPF UI screenshots in `tmp/wp99d_ui/` on safe Xvfb display `:95` (NEVER `:99..:106`!) showing:
  1. `Humanize` deck at `1140×800` with **16 active Unison voices**, `Timing = 18 ms`, `Pitch Drift = 15 ct`, `Onset Scoop = 80 %`, `Dynamics = 70 %`, `Formant Spread = 25 %` — clearly displaying all **16 glowing swarm dots** spread horizontally (Timing), vertically with **comet trails** (Drift + Scoop), varying **sizes** (Dynamics), and **Cyan↔Amber↔Magenta colors** (Formant Spread)!
  2. `Humanize` deck with `Timing = 0 ms` confirming dots sit cleanly on the `0 ms` onset line (no stale delay values!).
  3. Compact `760×640` window showing the 16-voice Swarm canvas + 6 sliders cleanly with zero clipping.
