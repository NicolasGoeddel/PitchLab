# Plan WP-99b: Fixed Stack UI Polish, Glide/Humanize Ordering Fix & Phase Vocoder High-Frequency Preservation

**Branch:** `feat/package-wp99-multi-voice-free-unison` (continue directly on top of `63693ee` before merging WP-99 to `main`)
**Parameter Contract:** **Unchanged (`80` host parameters)** — ZERO changes to `PL_ParamId`, `params_golden.txt`, or `docs/PARAMETERS.md`.
**Audio Goldens:** **Unchanged** — `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix` MUST all remain **100 % bit-identical**.

**Scope (5 User-Reported Findings from Live Testing):**
1. **Enable `Max Voices` & `Stereo Spread` in `Fixed Stack` + Fix Status Card 3 Count (`hosts/dpf/PitchLabDpfUI.cpp`):**
   `paramEnabled()` missed `source == 6` (`PL_SRC_FIXED_STACK`), leaving both `Max Voices` and `Stereo Spread` disabled in `Fixed Stack`, and Status Card 3 (`3. Pitch & Voices`) showed `Fixed Stack · 1/1` instead of `act/maxV`.
2. **Fix Stuck `Ctrl`/`Shift` Modifier Keys (`±2.4 st` Knob Bug, `hosts/dpf/PitchLabDpfUI.cpp`):**
   `applyModifiers(ev.mod)` was only called in `onKeyboard()`. If `Ctrl` was released after window focus left the plugin, `io.KeyCtrl` remained stuck `true`, scaling knob drag travel by `0.1×` (`±24 st -> ±2.4 st`). Calling `applyModifiers(ev.mod)` in `onMouse`, `onMotion`, and `onScroll` fixes it permanently.
3. **Fixed Stack Voice Offsets UX: 8 Sliders + On/Off Toggles + Hover Mouse-Wheel (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`):**
   Replace the 8 dropdown combos in `VOICE OFFSETS` with **8 integer sliders (`-24..+24 st`, step `1 st`) + per-slot On/Off toggle buttons** (`V1..V8`, remembering each slot's last active offset in UI state) + **mouse-wheel stepping (`±1 st`) on hover**. Use 8 stacked rows at normal deck height and an automatic 2×4 slider+toggle fallback at compact height (`size.y < 190 px`).
4. **Fix `Glide` Dampening Humanizer `Pitch Drift` & `Onset Scoop` (`src/dsp/pl_poly_engine.c`):**
   In `pl_poly_engine_process()`, `vo->factor` was written from `voice_target_factor_v()` (which ALREADY included Vibrato + Humanizer `humSemis`), and then `poly_update_frame_factors()` smoothed `vo->factor` with `eng->glideMs` AND added `modSemis` a second time! Fix: write the strictly **unmodulated base target** into `vo->factor` when `glideActive || modActive`, so `Glide` smooths ONLY the base note/offset and Vibrato + Humanizer apply **exact 1× after glide** regardless of `glideMs`.
5. **Fix Phase Vocoder Missing Highs in `Formant = Preserve` (`src/dsp/sparta_pitch_shift.c`):**
   Phase-0 measurement (`tmp/wp100_pv_highs.c`) confirmed that WP-90's flattening cap `SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST = 4.0f` (`+12 dB`) on bins with `env[kd] <= 0.03 * ref` (`-30.5 dB`) cut real vocal highs (`1.5–14 kHz`) by **`-15 to -40 dB`** because synthesis still multiplied by `fenv[kd] / ref` (`-35..-50 dB`) afterwards. Making the cap **net-boost-aware** (`gMax = clamp(QUIET_BOOST * ref / max(eDest, ref * 1e-5f), QUIET_BOOST, MAX_BOOST)`) restores **`+19 to +38 dB`** of missing highs while keeping `MAX_BOOST = 500.0f`, WP-90's `M5 >= 18 dB` harmonic sharpness, and `1e-9` numerical stability completely intact.

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/` MUST stay pure C11; zero RT alloc/lock/log.
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, or any golden file.
- **Xvfb:** NEVER touch displays `:99..:106` (user's live DAW). Use e.g. `:95`.
- No `git push`.

---

## 0. Phase-0 Empirical Evidence for Fix 5 (`tmp/wp100_pv_highs.c`)

Measured on real vocal recordings at `48 kHz`, `FFT = 4096`, `Formant = Preserve`, `factor = 1.0` (Band Delta `Out - In`, ideal = `0.0 dB`):

| Recording (24 active frames) | Variant | `80–1.5 kHz` | `1.5–4 kHz` | `4–8 kHz` | `8–14 kHz` |
|---|---|---:|---:|---:|---:|
| `Nicolas Vowel A (D2 to A4).wav` | WP-90 (current) | `+0.0 dB` | `-3.6 dB` | **`-19.4 dB`** | **`-39.8 dB`** |
| `Nicolas Vowel A (D2 to A4).wav` | **WP-99b (net-boost-aware, cap 500)** | `+0.0 dB` | **`-0.0 dB`** | **`-0.3 dB`** | **`-2.1 dB`** |
| `Nicolas G4 Many Overtones.wav` | WP-90 (current) | `+0.0 dB` | **`-9.2 dB`** | `-5.9 dB` | **`-33.5 dB`** |
| `Nicolas G4 Many Overtones.wav` | **WP-99b (net-boost-aware, cap 500)** | `+0.0 dB` | **`-0.0 dB`** | **`-0.0 dB`** | **`-0.4 dB`** |
| `Nicolas Amazing Grace.wav` | WP-90 (current) | `+0.1 dB` | `-1.2 dB` | `-0.9 dB` | **`-15.5 dB`** |
| `Nicolas Amazing Grace.wav` | **WP-99b (net-boost-aware, cap 500)** | `+0.0 dB` | **`+0.0 dB`** | **`-0.0 dB`** | **`-0.1 dB`** |
| `Nicolas E4 Grace.wav` | WP-90 (current) | `+0.0 dB` | `+0.0 dB` | `-0.0 dB` | **`-8.3 dB`** |
| `Nicolas E4 Grace.wav` | **WP-99b (net-boost-aware, cap 500)** | `+0.0 dB` | **`+0.0 dB`** | **`+0.0 dB`** | **`-0.0 dB`** |

WP-90 regression checks on synthetic vowel `/a/` (`220 Hz`):
- `-12 st` harmonic sharpness `M5`: **`58.12 dB -> 58.12 dB`** (gate `>= 18.0 dB`, zero regression).
- `+7 st` `4–8 kHz` retention: **`-59.8 dB -> -18.3 dB`** (`+41.5 dB` recovery while keeping `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST = 500.0f` unchanged).

---

## 1. Fix 1 & Fix 2: UI Enablement, Status Card & Modifier Sync (`hosts/dpf/PitchLabDpfUI.cpp`)

1. **`paramEnabled(int index)` (`line 1062–1064`):**
   Change:
   ```cpp
   case PL_PARAM_MAX_VOICES:
   case PL_PARAM_SPREAD:
       return isOneOf(source, 3, 4) || source == 5;
   ```
   to:
   ```cpp
   case PL_PARAM_MAX_VOICES:
   case PL_PARAM_SPREAD:
       return isOneOf(source, 3, 4) || isOneOf(source, 5, PL_SRC_FIXED_STACK);
   ```
2. **Status Card 3 (`3. Pitch & Voices`, `line 2032–2034`):**
   Change:
   ```cpp
   const bool multiVoice = (src == 3 || src == PL_SRC_FIXED_STACK);
   std::snprintf(v2, sizeof(v2), "%s · %d/%d", srcName,
                 multiVoice ? act : (act > 0 ? 1 : 0),
                 multiVoice ? maxV : 1);
   ```
3. **Live Modifier Sync on Mouse/Motion/Scroll (`lines 4809–4850`):**
   In `PitchLabDpfUI::onMouse(const MouseEvent& ev)`, `PitchLabDpfUI::onMotion(const MotionEvent& ev)`, and `PitchLabDpfUI::onScroll(const ScrollEvent& ev)`, call:
   ```cpp
   applyModifiers(ev.mod);
   ```
   right after `ImGui::SetCurrentContext(context);` (all three inherit `BaseEvent::mod` from `third_party/DPF/dgl/Widget.hpp`). This guarantees `io.KeyCtrl` / `io.KeyShift` / `io.KeyAlt` can NEVER stick after focus loss.

---

## 2. Fix 3: Fixed Stack `VOICE OFFSETS` — 8 Sliders + On/Off Toggles + Hover Scroll (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

1. **Per-slot remembered offset in `PitchLabDpfUI.hpp`:**
   Add member:
   ```cpp
   int stackLastActiveOffset_[PL_STACK_MAX_SLOTS] = { 0, 0, 0, 0, 0, 0, 0, 0 };
   ```
   Whenever a slot `i` has an active value `v >= -24 && v <= 24`, keep `stackLastActiveOffset_[i] = v;` updated so toggling a slot `Off` and back `On` restores its previous semitone offset (e.g. `+12 st` -> `Off` -> `+12 st`, or `0 st` if never set before).
2. **Card `##hmB` (`VOICE OFFSETS (-24..+24 ST)`) Layout:**
   - **Normal card height (`!compactCard`, `size.y >= 190.0f`):** **8 stacked horizontal rows** (`i = 0..7`, `rowH = 19.0f`, `rowGap = 2.0f` → total `8 * 21 - 2 = 166 px`, fits comfortably with zero scrollbars and zero clipping!).
   - **Compact card height (`compactCard`, `size.y < 190.0f`, e.g. `760×640`):** **2 columns × 4 rows** (`col = i / 4`, `row = i % 4`, `colGap = 8.0f`, `rowH = 22.0f`, `rowGap = 3.0f` → total `97 px`), using the exact same row widget helper!
3. **Per-Row Widget (`[Toggle Vn] [Bipolar Integer Slider -24..+24] [Value]`):**
   For each slot `i = 0..7` (parameter `pid = PL_PARAM_STACK_SLOT_1 + i`):
   - `const int curVal = clampi(static_cast<int>(std::lround(values[pid])), PL_STACK_SLOT_OFF, PL_STACK_SLOT_MAX_ST);`
   - `const bool active = (curVal > PL_STACK_SLOT_OFF);`
   - `if (active) stackLastActiveOffset_[i] = curVal;`
   - **Toggle Button (`width = 30 px`, left):** PitchLab-styled pill button (`V1`..`V8`, emerald border + tinted emerald fill + bright text when `active`, dark `bgInput` + `border` + muted text when `Off`). Clicking toggles:
     - `active -> setParamValue(pid, static_cast<float>(PL_STACK_SLOT_OFF))` (with `beginParamEdit`/`endParamEdit`)
     - `!active -> setParamValue(pid, static_cast<float>(stackLastActiveOffset_[i]))`
   - **Integer Semitone Slider (middle, remaining width minus value box):**
     - Visual style matching PitchLab's sliders (`bgInput` track, `border`, thin center tick mark at `0 st`, emerald bipolar fill from center `0 st` to thumb when `active`, muted dim track + muted thumb at `stackLastActiveOffset_[i]` when `Off`).
     - Interaction via `ImGui::InvisibleButton("##sl", ...)`:
       - Clicking or dragging maps pointer X linearly to integer `clampi(lround(-24 + t * 48), -24, 24)` (`step = 1 st`) and sets the parameter (dragging/clicking an `Off` slider automatically turns it `On` at that semitone!).
       - Double-clicking resets an active slot to `0 st` (or activates at `0 st`).
   - **Value Box (`width = 42 px`, right):** mono-font readout (`+12 st`, `0 st`, `-12 st` in crisp text when `active`, or `Off` in `t.textMuted` when `Off`).
   - **Mouse-Wheel on Hover (entire row: toggle + slider + value box):**
     - Track `bool rowHovered` across the row's toggle, slider, and value rect (`ImGui::IsMouseHoveringRect(rowMin, rowMax)`).
     - When `rowHovered && io.MouseWheel != 0.0f` (and no popup/modal open):
       - `const int delta = (io.MouseWheel > 0.0f) ? 1 : -1;`
       - If `!active`: activate at `0` (if `delta > 0`) or `clampi(stackLastActiveOffset_[i] + delta, -24, 24)`? Cleaner: if `!active`, scrolling up activates at `stackLastActiveOffset_[i]` (default `0 st`), scrolling down leaves `Off` (or activates at `-1 st`? Activating at `0 st` on scroll-up and staying `Off` on scroll-down feels super intuitive and prevents accidental activation on downward scroll!).
       - If `active`: `next = clampi(curVal + delta, -24, 24)`, call `beginParamEdit(pid); setParamValue(pid, (float)next); endParamEdit(pid);`.

---

## 3. Fix 4: `Glide` Strictly Before Humanizer & Vibrato (`src/dsp/pl_poly_engine.c`)

### Root Cause
1. At `line 2148`, `tgt = voice_target_factor_v(eng, v, vo, &vibActive)` ALREADY adds `vibSemis + humSemis` (`Pitch Drift` + `Onset Scoop`).
2. At `line 2164`, `vo->factor = tgt;` overwrote `vo->factor` with the **modulated** factor.
3. In `poly_update_frame_factors()` (`lines 682–694`), `vo->glideCurFactor` smoothed `vo->factor` with `eng->glideMs` (low-pass filtering the modulation!) AND then `poly_apply_extra_and_clamp(eng, vo->glideCurFactor, modSemis)` applied `modSemis` **a second time**!
   - At `glideMs == 0`: user got `2×` modulation!
   - At `glideMs > 0`: the first copy was low-pass damped by `glideMs`, cutting modulation in half and smearing onset scoops!

### Exact Fix (`src/dsp/pl_poly_engine.c`)
1. Add helper right next to `voice_target_factor_note_v` (`around line 508`):
   ```c
   /* Unmoduliertes Basis-Faktor-Ziel einer Stimme (ohne Vibrato, ohne
    * Humanizer). Dient als Glide-Ziel, damit Glide strikt VOR Humanizer und
    * Vibrato laeuft (keine Daempfung von Pitch Drift / Onset Scoop). */
   static float voice_base_target_factor_v(const PL_PolyEngine* eng,
                                           const PL_Voice* vo)
   {
       if (vo != NULL && vo->factorOverrideValid)
           return poly_apply_offset_and_clamp_ex(eng, (double)vo->factorOverride,
                                                 0.0f);
       return note_factor_ex(eng, (vo != NULL) ? vo->note : -1, 0.0f);
   }
   ```
2. In `pl_poly_engine_process()` (`lines 2147–2178`):
   - Compute `vibActive` + `humSemis` (`const float humSemis = pl_humanize_voice_semis(eng->humanize, v);` and `voice_vib_semis(eng, v, vo, &vibActive);`), so `modActive = (vibActive != 0) || (humSemis != 0.0f);`.
   - When `glideActive || modActive`:
     ```c
     vo->factor = voice_base_target_factor_v(eng, vo);
     ```
     (Strictly **unmodulated** base target! Never bake `vibSemis` or `humSemis` into `vo->factor`!)
   - When `!glideActive && !modActive` (`Humanize = 0` and `Vibrato = 0`):
     `voice_base_target_factor_v(eng, vo)` is algebraically identical to `voice_target_factor_v(...)` with `vibSemis = 0` → keep the exact existing `attackSnap` / `set_voice_factor` / `vo->glideCurFactor = vo->factor` path (**100 % bit-identical** on all existing audio goldens!).
3. Verify `poly_update_frame_factors()` (`lines 657–700`):
   - In the `glideActive` branch (`line 659`):
     **CRITICAL CHECK!** Look at `line 657–659`:
     ```c
     eff = note_factor_float_ex(eng, (double)vo->glideCurMidi, modSemis);
     vo->glideCurFactor = eff;
     ```
     Store the **unmodulated** base factor `note_factor_float_ex(eng, (double)vo->glideCurMidi, 0.0f)` in `vo->glideCurFactor` (NOT `eff` with `modSemis`!), so when `glideActive` finishes (`snapped == 1`, `line 673`) or pauses during an unvoiced breath (`line 655`: `eff = poly_apply_extra_and_clamp(eng, vo->glideCurFactor, modSemis)`), `vo->glideCurFactor` NEVER contains stale modulation!
   - In the `vibActive != 0 || modSemis != 0.0f` branch (`lines 679–700`):
     - `vo->glideCurFactor` glides smoothly toward unmodulated `vo->factor` with `eng->glideMs`.
     - If `vo->glideCurFactor <= 0.0f || !isfinite(vo->glideCurFactor)`: initialize to `vo->factor`.
     - Then `eff = poly_apply_extra_and_clamp(eng, (double)vo->glideCurFactor, modSemis);` applies Vibrato + Humanizer (`Pitch Drift` + `Onset Scoop`) **EXACTLY ONCE, strictly AFTER glide**!
     - `pl_voice_pool_snap_dsp_factor(eng->pool, v, eff);` snaps the engine directly to `eff` so the engine's internal smoother does NOT re-smooth the humanizer!
4. Also verify `pl_voice_pool_activate_slot()` in `src/dsp/pl_voice_pool.c`: ensure a newly activated voice initializes `vo->glideCurFactor = factor` (not `0.0f`), so a freshly triggered voice in `Fixed Stack` or `Harmony` starts immediately at its slot factor instead of gliding up from `0` or `1.0` when `Humanize > 0`!

---

## 4. Fix 5: Phase Vocoder High-Frequency Preservation (`src/dsp/sparta_pitch_shift.c`)

In `sparta_pitchShift_apply()` (`lines 1002–1018`):
Replace:
```c
gMax = (h->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE)
     ? SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST
     : ((env[kd] > ref * 0.03f)
        ? SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST
        : SPARTA_PITCH_SHIFT_QUIET_BOOST);
```
with the Phase-0-verified **net-boost-aware** cap:
```c
if (h->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE) {
    gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
} else {
    const float* envDest = (h->gFormantSynEnv != NULL)
        ? (const float*)h->gFormantSynEnv : env;
    const float eDest = envDest[kd];
    if (eDest > ref * 0.03f) {
        gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
    } else {
        /* WP-99b: QUIET_BOOST (+12 dB) darf den NETTO-Gewinn
         * g * (eDest / ref) begrenzen, nicht den Zwischenschritt g allein.
         * Sonst verliert der Vocoder bei normalen Gesangshoehen
         * (eDest/ref = -35..-50 dB) bis zu 35 dB Hoehen. */
        const float denom = (eDest > ref * 1.0e-5f)
            ? eDest : (ref * 1.0e-5f);
        gMax = SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST * (ref / denom);
        if (gMax < SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST)
            gMax = SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST;
        if (gMax > SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST)
            gMax = SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST;
    }
}
```
Notes:
- `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST` (`500.0f`) and `SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST` (`4.0f`) remain unchanged.
- `wNoise` (`1e-4` floor) and `wHarmEff` (harmonic mask) remain unchanged.
- `Formant Mode = Ignore` never enters this block (**100 % bit-identical** on all audio goldens).

---

## 5. Tests & Verification Gates

### 5.1 New Regression Tests (in `tests/fixed_stack_test.c`)
- **`FS5` (Glide Strictly Before Humanizer — Drift & Scoop Invariance):**
  - Configure `PL_PolyEngine` (`VOCODER`, `Fixed Stack` or `Free`), `Humanize = 100 %`, `Pitch Drift = 30 ct`, `Onset Scoop = 100 %`, `Timing = 0`, `Dynamics = 0`.
  - Measure per-frame `appliedFactor` (converted to cents relative to base `0 st`) across 400 ms after voice onset at **`Glide = 0 ms`**, **`Glide = 200 ms`**, and **`Glide = 1000 ms`**.
  - Assert:
    1. Max difference between `Glide = 0 ms`, `200 ms`, and `1000 ms` modulation curves is **`< 0.5 ct`** (proves Glide does NOT dampen Pitch Drift or Onset Scoop, AND proves the old `2×` bug at `Glide = 0 ms` is gone!).
    2. Peak onset scoop is strictly in realistic `1×` bounds (`15..65 ct`, NOT `2×` = `130 ct`!).
    3. Changing the base offset (`0 st -> +7 st`) at `Glide = 200 ms` STILL glides smoothly over ~200 ms while `Pitch Drift` rides cleanly on top!
- **`FS6` (Phase Vocoder High-Frequency Preservation in `Preserve` Mode):**
  - Run `sparta_pitchShift` (`N = 4096`, `osamp = 4`, `Formant = Preserve`, `factor = 1.0`) on a vocal-tilted harmonic signal (`F0 = 110 Hz`, harmonics `1..80` with amplitude `1 / h^2.2` so `4–8 kHz` sits ~`-42 dB` below fundamental, matching real vocals).
  - Measure band RMS (`Out - In`, dB) in `1.5–4 kHz` and `4–8 kHz`: assert BOTH stay within **`±2.5 dB`** of input (previously `-19..-35 dB`!).

### 5.2 Mandatory Verification Checklist
- [ ] Core build without JUCE (`build-core`) green, warning-free.
- [ ] `ctest --test-dir build-core -L core --output-on-failure`: `fixed_stack` (`FS1..FS6`), `formant` (ALL WP-60/WP-90 gates including `P4 M5 >= 18 dB` and `1e-9` bistability!), `humanize_test`, `formant_humanize`, `detector_sync`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `offline_render`, `instance_render`, `staccato_dynamics` all **PASS**.
- [ ] `git diff tests/baseline/` is **completely empty** (ZERO golden changes!).
- [ ] `python3 tests/ui_param_coverage.py`: **80/80 PASS**.
- [ ] DPF build & tests (`make dpf && make test-dpf`, plus `dpf_presets` & `dpf_viz`): **PASS**.
- [ ] ASan/UBSan clean on `fixed_stack`, `formant`, `humanize`, `formant_humanize`, `dpf_adapter`; TSan clean on `fixed_stack` & `humanize`.
- [ ] Headless DPF UI screenshots in `tmp/wp99b_ui/` using safe Xvfb display `:95` (NEVER `:99..:106`!) showing:
  1. `Fixed Stack` (`Unison`) with the 8 stacked horizontal sliders + On/Off toggles + Status Card 3 showing `Fixed Stack · 4/4` (NOT `1/1`).
  2. `Fixed Stack` (`Organ`) showing active sliders at `-12, 0, +7, +12, +19, +24` and `V7/V8` toggled `Off`.
  3. `Voices & Mix` tab in `Fixed Stack` mode confirming `Max Voices` and `Stereo Spread` are **enabled** (full brightness, not dimmed).
  4. Compact `760×640` window showing the 2×4 slider+toggle fallback cleanly with zero clipping.
