# Plan WP-99c: Wide Formant Spread (`0..50 %`), Harmony Onset-Spike Fix, Universal Attack Retrigger & 7-Card Signal Chain

**Branch:** `feat/package-wp99-multi-voice-free-unison` (continue directly on top of `7f9210f` before merging WP-99 to `main`)
**Parameter Contract (`80 -> 81`):**
- Modify `max` of `PL_PARAM_HUMANIZE_FORMANT_SPREAD` (`humanizeFormantSpread`, index `70`): `12.0 -> 50.0` (ID, type, min `0.0`, default `0.0`, step `0.5` unchanged!).
- Append **1 new host parameter strictly at the end** (index `80`, before `PL_PARAM_COUNT`): `PL_PARAM_HUMANIZE_RETRIGGER_MS` (`"humanizeRetriggerMs"`, Label `"Attack Retrigger"`, `FLOAT`, `0..200`, default **`0.0`**, step `5.0`, automatable `1`, unit `"ms"`, group `"Humanize"`, target `PL_TARGET_POLY_ENGINE`).
- Regenerate `docs/PARAMETERS.md`, update `tests/baseline/params_golden.txt` (report exact 2-line diff!), and bind in both DPF UI and JUCE `PluginEditor` (`ui_param_coverage.py` **81/81 PASS**).
**Audio Goldens:** **Unchanged** — `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix` MUST remain **100 % bit-identical**!

**Scope (4 User-Approved Features & Fixes):**
1. **Wider, Musically Symmetric `Formant Spread` (`0..50 %`):**
   Extend `humanizeFormantSpread` from `0..12 %` to **`0..50 %`** for bold choir register separation and experimental timbres. Use exact tangent-matched exponential scaling `expf(pct * 0.01f)` (clamped `[0.55f, 1.80f]`) so small values (`0..10 %`) match existing linear percentages within `< 0.1 %` while `±50 %` delivers musically symmetric `±8.66 semitones` (`0.607×` down / `1.649×` up) instead of lopsided linear scaling. Give the DPF slider a smooth quadratic curve (`t^2`) so `0..12.5 %` occupies the entire lower half of the slider for fine vocal tuning while `12.5..50 %` explores experimental shifts.
2. **Eliminate Harmony Onset Pitch Spikes (`src/core/pl_harmony.c`):**
   On a fresh note after a pause (`!commit && st->onsetPending != 0`), `inputMidiF` has already jumped by the leap interval (e.g. `+7 st`) while `st->smoothLockedMidi` is intentionally frozen on the old note during the 24-ms debounce (`PL_HDEB_ONSET_MS`). In `Scale` mode with `Pitch Snap < 100 %`, `dev = inputMidiF - smoothLocked` was unclamped and added `keptDev` onto all harmony voices for 24 ms, producing sharp upward/downward onset spikes before snapping onto the orange targets. Fix: freeze `dev = 0.0f` whenever `!commit && st->onsetPending != 0` across all voicings, AND extend the existing `±1.0 st` choir-register `dev` clamp to `is_choir_voicing(cfg->voicing)` in `Scale` mode (matching `MIDI Chord`) while keeping continuous parallel-interval glissandi (`H20`) 100 % intact.
3. **Universal `Attack Retrigger` (`0..200 ms`, `0 = Off`) Across ALL Pitch Modes:**
   Add `PL_PARAM_HUMANIZE_RETRIGGER_MS` (`0..200 ms`, step `5 ms`, default `0 ms = Off`). Whenever `humanizeAmount > 0` and `retriggerMs > 0.5 ms`, `PL_PolyEngine` tracks `eng->detVoiced` (already running at **`0 ms` extra latency** in all 7 pitch modes!). After an unvoiced/silent pause of at least `retriggerMs`, the next `unvoiced -> voiced` transition re-triggers `pl_humanize_trigger_voice(eng->humanize, v)` for every active voice — giving fresh **Onset Scoop**, **Voice Dynamics**, **Formant Jitter**, and smooth 25-ms crossfaded **Timing Spread** on every new sung phrase in `Fixed Stack`, `Free`, `MIDI Poly (Fixed Root)`, `Scale`, `MIDI Chord`, etc. At `0 ms` (default): **100 % bit-identical bypass**.
4. **7-Card Signal-Path Bar (Row 2) with `Pitch & Harmony` + `Humanize` (`ON/OFF`) + Horizontal Scroll:**
   Upgrade the top signal chain strip from 6 to **7 cards**:
   `1. Input & Detect` → `2. Beatbox Pre [ON/OFF]` → `3. Pitch & Harmony` → `4. Humanize [ON/OFF]` → `5. Pitch Engine` → `6. Formant [ON/OFF]` → `7. Mix & Out`.
   Clicking Card 3 jumps to `DeckHarmony` for `Scale`, `MIDI Chord`, AND `Fixed Stack` (else `DeckVoices`). Card 4 (`Humanize`) has a quick `ON/OFF` toggle (remembers last non-zero `humanizeAmount`, default `50 %`), shows `%` + `Formant Spread` / `Retrigger`, and jumps to `DeckHumanize`. Fits all 7 cards cleanly with **no scrollbar** at normal desktop widths (`>= ~1000 px`), and switches automatically to a crisp horizontal scroll strip on narrow windows (e.g. `760×640`) so text is never clipped.

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/` MUST be pure C11 (no C++, no JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O.
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, or any audio golden file.
- **Xvfb:** NEVER use displays `:99..:106` (user's live DAW). Use e.g. `:95`.
- No `git push`.

---

## 1. Wide, Musically Symmetric `Formant Spread` (`0..50 %`)

### 1.1 `src/core/pl_params.c`
- Update `[PL_PARAM_HUMANIZE_FORMANT_SPREAD]`:
  - `max`: `12.0 -> 50.0` (keep `min = 0.0`, `def = 0.0`, `step = 0.5`, `automatable = 1`, `unit = "%"`, `uiGroup = "Humanize"`, target `PL_TARGET_POLY_ENGINE`).
  - Update doc string: `"Per-voice formant spread in percent (0..50 %, 0 = off; musically symmetric scaling, active when Formant Mode is Preserve)."`

### 1.2 `src/dsp/pl_humanize.{h,c}`
- In `src/dsp/pl_humanize.h`: update comment on `formantSpreadPct` to `0..50 %`.
- In `src/dsp/pl_humanize.c`:
  - Widen all `formantSpreadPct` / `formantPctCur` clamps from `12.0f` / `[-12.0f, 12.0f]` to **`50.0f`** / **`[-50.0f, 50.0f]`** (in `pl_humanize_trigger_voice`, `pl_humanize_tick_frame`, and `pl_humanize_voice_formant_scale`).
  - In `pl_humanize_voice_formant_scale(const PL_Humanize* h, int voice)`:
    Replace linear `1.0f + pct * 0.01f` (clamped `[0.85f, 1.15f]`) with exact tangent-matched exponential:
    ```c
    return hum_clampf(expf(pct * 0.01f), 0.55f, 1.80f);
    ```
    - At `pct == 0.0f` (or bypass): still returns exact `1.0f` before calling `expf`.
    - At `pct = ±4 %`: `expf(±0.04) = 0.9608 / 1.0408` (virtually identical to `0.96 / 1.04`).
    - At `pct = ±50 %`: `expf(±0.50) = 0.6065 / 1.6487` (`±8.66 semitones`, musically symmetric, safely inside `[0.5, 2.0]` supported by both `sparta_pitchShift` and `pl_lpc`!).
- In `src/core/pl_instance.c` (`apply_humanize_from_params`):
  Widen clamp on `PL_PARAM_HUMANIZE_FORMANT_SPREAD` from `12.0f` to **`50.0f`**.

### 1.3 DPF Slider Curve (`hosts/dpf/PitchLabDpfUI.cpp`)
- In `drawLabeledSlider` (right alongside the existing cubic curve for `PL_PARAM_GLIDE_MS`):
  Add a smooth quadratic curve (`t^2`) for `PL_PARAM_HUMANIZE_FORMANT_SPREAD`:
  - `t = sqrtf(clamp(v, 0, 50) / 50.0f)` -> slider `tEdit` in `[0, 1]` -> `val = round((50.0f * tEdit * tEdit) / 0.5f) * 0.5f`.
  - Result: `50 %` slider position = `12.5 %` Formant Spread (giving wide fine-tuning resolution in the natural `0..12 %` vocal choir zone while smoothly sweeping up to extreme `50 %`!).
  - Update the visual slider fill bar (`tFill`) in `drawLabeledSlider` so the drawn bar matches `t` (same way `PL_PARAM_GLIDE_MS` already draws its curved fill!).
  - Keyboard arrows & direct value-box typing continue to work in exact linear `%` (`0..50 %`, step `0.5 %`).

---

## 2. Harmony Onset-Spike Fix (`src/core/pl_harmony.c`)

### Root Cause Confirmed on User Screenshot (`C Major · Gospel SATB`)
- During the 24-ms post-pause onset debounce (`!commit && st->onsetPending != 0`), `inputMidiF` has already jumped by the leap interval (e.g. `+7 st`) while `st->smoothLockedMidi` is frozen on the previous note.
- In `Scale` mode (`cfg->isChordGrid == 0`) with `Pitch Snap < 100 %`, `dev = inputMidiF - smoothLocked` was unclamped (`+7 st`), so `keptDev = dev * (1 - snap01)` spiked every harmony voice upward/downward for 24 ms and then dropped vertically onto the target note on commit.
- Additionally, Choir register voicings (`is_choir_voicing(cfg->voicing)`, e.g. `Gospel SATB`, `SATB Choir`, `Big Choir`) in `Scale` mode hold fixed vocal registers just like `MIDI Chord`, so unclamped leaps during the 28-ms step debounce also pulled all choir voices out of key.

### Exact Fix (`src/core/pl_harmony.c`)
1. Pass `int freezeDev` (or `int commit`) into `apply_live_factors(...)`:
   - Set `const int freezeDev = (!commit && st != NULL && st->onsetPending != 0) ? 1 : 0;`.
   - Inside `apply_live_factors`:
     - If `freezeDev != 0`: set `dev = 0.0f;` (do NOT treat a cross-pause melody leap during the 24-ms onset debounce as vocal vibrato around the old note!).
     - Else: `dev = inputMidiF - smoothLocked;`, and clamp `dev` to `[-1.0f, +1.0f]` whenever `cfg->isChordGrid != 0 || is_choir_voicing(cfg->voicing)` (extending the existing MIDI-Chord choir protection to Scale choir voicings too!).
2. Verify **zero regression** on WP-91 (`test_h20_wp91_scale_glide` in `tests/harmony_test.c`): `H20` uses `PL_HVOICE_THIRD_BELOW` (`is_choir_voicing == 0`) with continuous `voiced = 1` (`onsetPending == 0`), so parallel glissandi remain 100 % untouched!

---

## 3. Universal `Attack Retrigger` (`0..200 ms`, `0 = Off`)

### 3.1 Parameter Descriptor (`src/core/pl_params.{h,c}`)
Append **strictly at index 80** (before `PL_PARAM_COUNT`, total `80 -> 81`):

| Index | Enum | ID | Label | Type | Min | Max | Default | Step | Automatable | Unit | Group | Target |
|---:|---|---|---|---|---:|---:|---:|---:|---:|---|---|---|
| 80 | `PL_PARAM_HUMANIZE_RETRIGGER_MS` | `humanizeRetriggerMs` | `Attack Retrigger` | `FLOAT` | `0.0` | `200.0` | **`0.0`** | `5.0` | `1` | `ms` | `Humanize` | `PL_TARGET_POLY_ENGINE` |

Doc string: `"Minimum unvoiced pause before a new voiced attack re-triggers Humanize (0 = Off, 5..200 ms; works in all pitch modes at 0 ms extra latency)."`

### 3.2 Core DSP (`src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`, `src/core/pl_instance.c`)
1. **`PL_HumanizeParams` (`src/dsp/pl_humanize.h`)** (or directly on `PL_PolyEngine` — keeping `float retriggerMs;` right inside `PL_HumanizeParams` keeps all 7 Humanize parameters in ONE atomic struct mirror across `pl_instance` → `pl_poly_swap` → `pl_poly_engine`!):
   - Append `float retriggerMs;` (`0..200` ms, `0 = Off`) to `PL_HumanizeParams`!
2. **`PL_PolyEngine` (`src/dsp/pl_poly_engine.c`):**
   - Add `_Atomic float humRetriggerMs;` (default `0.0f`), plus audio-thread-only state fields:
     ```c
     float humUnvoicedMs; /* accumulated unvoiced/silent time (ms) */
     int   humWasVoiced;  /* previous block voiced state (0/1)     */
     ```
     Initialize both to `0` in `pl_poly_engine_create()` and `pl_poly_engine_reset()`.
   - In `pl_poly_engine_set_humanize`: store `p->retriggerMs` atomically (`0.0f` if `p == NULL`).
   - In `pl_poly_engine_process()`, right after `pl_humanize_set_params(eng->humanize, &hp)` and **BEFORE** `pl_humanize_tick_frame(...)`:
     ```c
     const float retrigMs = PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
     if (humActive && retrigMs > 0.5f && eng->sampleRate > 0.0 && nSamples > 0) {
         const float blkMs = (float)((double)nSamples * 1000.0 / eng->sampleRate);
         const int voicedNow = (eng->detVoiced != 0) ? 1 : 0;
         if (!voicedNow) {
             eng->humUnvoicedMs += blkMs;
             if (eng->humUnvoicedMs > 1000.0f)
                 eng->humUnvoicedMs = 1000.0f;
         } else {
             if (!eng->humWasVoiced && eng->humUnvoicedMs >= retrigMs) {
                 for (v = 0; v < nV && v < PL_HUMANIZE_MAX_VOICES; ++v) {
                     if (pl_voice_pool_voice_needs_process(eng->pool, v))
                         pl_humanize_trigger_voice(eng->humanize, v);
                 }
             }
             eng->humUnvoicedMs = 0.0f;
         }
         eng->humWasVoiced = voicedNow;
     } else {
         eng->humUnvoicedMs = 0.0f;
         eng->humWasVoiced = (eng->detVoiced != 0) ? 1 : 0;
     }
     ```
   - Notes:
     - Runs at **0 ms extra latency** using `eng->detVoiced` which `pl_instance_process` already feeds in ALL 7 pitch modes!
     - Because `pl_humanize_trigger_voice` runs BEFORE `pl_humanize_tick_frame` on the onset block, the new **Onset Scoop**, **Dynamics**, **Formant Jitter**, and **25-ms crossfaded Timing Spread** start immediately on sample 0 of the attack!
     - At `retriggerMs == 0.0f` (default): **100 % bit-identical bypass**!
3. **`PL_PolySwap` (`src/dsp/pl_poly_swap.c`) & `PL_Instance` (`src/core/pl_instance.c`):**
   - Mirror `humRetriggerMs` in `PL_PolySwap` (`apply_state_to_engine`, `pl_poly_swap_set_humanize`).
   - Wire `PL_PARAM_HUMANIZE_RETRIGGER_MS` in `apply_humanize_from_params`, `apply_parameter`, and `pl_instance_prepare` resync.

### 3.3 Humanize UI & Presets (`hosts/dpf/PitchLabDpfUI.cpp`, `hosts/dpf/DpfPresets.cpp`, `src/gui/PluginEditor.{h,cpp}`)
1. **`DeckHumanize` (`VOCAL CHARACTER` card):**
   - Add `drawLabeledSlider("Attack Retrigger", PL_PARAM_HUMANIZE_RETRIGGER_MS, t.amber, cw, ...)` below `Formant Spread`.
   - Format `0.0` cleanly as `"Off"` (and `> 0` as `"%.0f ms"`) in the slider value box & `formatParamValue`.
   - Check card height (`6 sliders` in `VOCAL CHARACTER`!): tighten row spacing slightly (`compactRow` or `22 px` row pitch inside `VOCAL CHARACTER`) so all 6 sliders + the conditional amber `Preserve` hint fit cleanly at BOTH normal (`1140×800`) and compact (`760×640`) sizes with **zero clipping and zero scrollbar**! Verify visually in headless screenshots!
   - Update the 4 Humanize quick-preset buttons (`kPresets[4][7]`):
     - `Off`: `retriggerMs = 0.0f`
     - `Tight Studio`: `retriggerMs = 50.0f`
     - `Warm Choir`: `retriggerMs = 50.0f`
     - `Gospel Loose`: `retriggerMs = 40.0f`
   - Update `Unison Vocal Chorus` factory preset in `hosts/dpf/DpfPresets.cpp`: set `PL_PARAM_HUMANIZE_RETRIGGER_MS = 50.0` (and keep `Formant Spread = 6.0` or `4.0` — let's use `6.0 %` for even clearer audible separation right out of the box!).
2. **JUCE minimal binding (`src/gui/PluginEditor.{h,cpp}`):**
   - Bind `"humanizeRetriggerMs"` so `tests/ui_param_coverage.py` passes **81/81**.

---

## 4. 7-Card Signal-Path Strip (Row 2) with `Pitch & Harmony`, `Humanize [ON/OFF]` & Horizontal Scroll (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

1. **Member in `PitchLabDpfUI.hpp`:**
   - Add `float humanizeLastNonZero_ = 50.0f;` (updated whenever `values[PL_PARAM_HUMANIZE_AMOUNT] > 0.5f`, so clicking the Card 4 `ON/OFF` toggle restores the user's previous depth instead of staying at 0 %!).
2. **7 Signal-Chain Cards (`drawSignalChain` in `hosts/dpf/PitchLabDpfUI.cpp`):**
   | Index | Full Title | Compact Title | Color | Quick Toggle | Click Target |
   |---:|---|---|---|---|---|
   | 0 | `1. Input & Detect` | `1. Input` | `t.cyan` | — | `DeckDetect` |
   | 1 | `2. Beatbox Pre` | `2. Beatbox` | `t.amber` | `ON/OFF` (`BEATBOX_BYPASS`) | `DeckFormant` |
   | 2 | `3. Pitch & Harmony` | `3. Pitch` | `t.emerald` | — | `DeckHarmony` when `Scale` (4) / `MIDI Chord` (5) / `Fixed Stack` (6), else `DeckVoices` |
   | 3 | `4. Humanize` | `4. Humanize` | `t.amber` | `ON/OFF` (`HUMANIZE_AMOUNT` `0` ↔ `humanizeLastNonZero_`) | `DeckHumanize` |
   | 4 | `5. Pitch Engine` | `5. Engine` | `t.cyan` | — | `DeckEngine` |
   | 5 | `6. Formant` | `6. Formant` | `t.violet` | `ON/OFF` (`FORMANT_MODE`) | `DeckFormant` |
   | 6 | `7. Mix & Out` | `7. Mix` | `t.emerald` | — | `DeckVoices` |
   - **Card 4 (`Humanize`) content:**
     - `v3`: `humAmt > 0.5f ? "%.0f %%" : "Off"`
     - `s3`: when bypassed `"Bypassed"`, else concise summary e.g. `"Fmt %.0f%% · Retrig %.0fms"` (or `"Fmt %.0f%% · %.0fms/%.0fct"` when `retriggerMs == 0`).
   - **Card 3 (`Pitch & Harmony`) fix:**
     - Update `harmonyMode = (srcNow == 4 || srcNow == 5 || srcNow == PL_SRC_FIXED_STACK);` so clicking Card 3 in `Fixed Stack` jumps directly to the `Harmony` deck!
   - **Responsive Width & Horizontal Scrolling:**
     - `const float minCardW = 136.0f; const float gap = 6.0f;`
     - `const float needW = 7.0f * minCardW + 6.0f * gap;` (`988 px`).
     - If `availW >= needW`: draw all 7 cards across `availW` with `cardW = (availW - 6.0f * gap) / 7.0f` (**no scrollbar** at normal desktop widths!).
     - Else (narrow windows e.g. `760×640`): wrap the 7 cards in a sleek borderless `ImGui::BeginChild("##signalChainScroll", ImVec2(availW, size.y), false, ImGuiWindowFlags_HorizontalScrollbar)` using `cardW = minCardW` (and convert vertical mouse-wheel to horizontal scroll while hovering the strip!) so all 7 cards remain crisp and fully readable!
   - Update all `chainActive_` index references (`0..6`) cleanly (note old indices `3, 4, 5` shift to `4, 5, 6` because `Humanize` is inserted at index `3`!).

---

## 5. Tests & Verification Gates

### 5.1 New & Extended Tests
1. **`tests/harmony_test.c` — New `H22` (Zero Onset Pitch Spike in `Scale` + `Gospel SATB`):**
   - Lock `C Major · Gospel SATB`, `Pitch Snap = 50 %` and `85 %`, `Glide = 60 ms`, `Portamento = Legato`:
     - Sing steady `F3` (53) -> unvoiced pause `100 ms` -> jump UP `+7 st` to `C4` (60): verify that during the 24-ms onset debounce NO harmony voice spikes above `max(oldTarget, newTarget) + 0.5 st`!
     - Sing steady `C4` (60) -> unvoiced pause `100 ms` -> jump DOWN `-7 st` to `F3` (53): verify NO harmony voice spikes below `min(oldTarget, newTarget) - 0.5 st`!
     - Also verify legato leap (`no pause`, `+7 st`) in `Gospel SATB` stays clamped within `±1.0 st` during the 28-ms debounce!
   - Verify existing `H20` (`WP-91` parallel `3rd Below` glissando) stays **100 % PASS**.
2. **`tests/humanize_test.c` & `tests/formant_humanize_test.c`:**
   - Extend `HM8..HM10` to verify `formantSpreadPct = 50.0f` produces musically symmetric `expf(±0.50)` scales (`~0.6065..1.6487`), zero NaN/Inf, and `0 %` remains exact `1.0f`.
   - Extend `formant_humanize_test.c` (`FH2`/`FH3`): verify extreme `Formant Spread = 45 %` runs cleanly with `0` NaN/Inf and bounded peak on BOTH `VOCODER` and `WSOLA` (`SpecWarp512`).
3. **`tests/fixed_stack_test.c` — New `FS7` (Universal `Attack Retrigger`):**
   - Test `Fixed Stack` (`Unison`, 4 voices, `Humanize = 100 %`, `Scoop = 100 %`, `Retrigger = 50 ms`):
     - Let initial scoop settle to `0 ct` -> feed `30 ms` unvoiced (`< 50 ms`) -> voiced: verify **NO** retrigger!
     - Feed `60 ms` unvoiced (`>= 50 ms`) -> voiced: verify fresh **Onset Scoop** (`> 10 ct`) fires immediately across active voices!
   - Test `Retrigger = 0 ms` (`Off`): verify `100 ms` unvoiced -> voiced produces **NO** retrigger (bit-identical bypass).
   - Test `MIDI Poly` with `Fixed Root` (held chord, `Retrigger = 50 ms`): verify `60 ms` unvoiced -> voiced re-triggers active held MIDI voices too!
4. **Contract Tests:**
   - Update `tests/params_test.c` (`80 -> 81`, `humanizeFormantSpread max = 50`, new `PL_PARAM_HUMANIZE_RETRIGGER_MS`).
   - Update `tests/dpf_adapter_test.cpp` & `tests/dpf_presets_test.cpp` (verify 81 params + sparse 80→81 backward compat).

### 5.2 Mandatory Verification Checklist
- [ ] Core build without JUCE (`build-core`) warning-free.
- [ ] `ctest --test-dir build-core -L core --output-on-failure`: `harmony`, `fixed_stack` (`FS1..FS7`), `humanize_test`, `formant_humanize`, `formant`, `detector_sync`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `offline_render`, `instance_render`, `staccato_dynamics` all **PASS** (zero audio golden diffs; only the 4 pre-existing unrelated failures allowed).
- [ ] Report exact `git diff tests/baseline/params_golden.txt` (only `humanizeFormantSpread` max `12 -> 50` + 1 appended `humanizeRetriggerMs` line!).
- [ ] `python3 tests/ui_param_coverage.py`: **81/81 PASS**.
- [ ] DPF build & tests (`make dpf && make test-dpf`, plus `dpf_presets` & `dpf_viz`): **PASS**.
- [ ] ASan/UBSan clean on `harmony`, `fixed_stack`, `humanize_test`, `formant_humanize`, `params_contract`, `dpf_adapter`; TSan clean on `fixed_stack` & `humanize_test`.
- [ ] Headless DPF UI screenshots in `tmp/wp99c_ui/` on safe Xvfb display `:95` (NEVER `:99..:106`!) showing:
  1. Default `1140×800` window with **7-card signal chain** (`Pitch & Harmony` + `Humanize [ON/OFF]`, NO scrollbar needed!) and `Humanize` deck open showing all **6 sliders** (`Timing`, `Pitch Drift`, `Onset Scoop`, `Voice Dynamics`, `Formant Spread 0..50 %`, `Attack Retrigger Off/5..200 ms`) with zero clipping.
  2. `Humanize` deck with `Formant Spread = 35 %` and `Attack Retrigger = 50 ms` + Card 4 showing `ON` and active values.
  3. Compact `760×640` window showing the **horizontally scrollable 7-card signal chain** and crisp 6-slider `Humanize` card with zero clipping.
