# Implementation Plan — Package I.4: Piano-Roll Live Voices, Rich Quick-Help, Slider Ergonomics & LPC-NN Lock

- **Target branch:** Create new branch `feat/package-i4-ui-interaction-voices` from `main` (`e512e6d`). Do **not** push.
- **Scope:**
  - Small additive C11 telemetry + NN-LPC-order guard: `src/dsp/pl_voice_pool.{h,c}`, `src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`, `src/core/pl_instance.{h,c}`
  - DPF UI: `hosts/dpf/PitchLabDpfUI.{hpp,cpp}`, `hosts/dpf/DpfVizStage.{hpp,cpp}`, `hosts/dpf/DpfUiStyle.{hpp,cpp}`
  - Tests: `tests/dpf_adapter_test.cpp` (verify `voiceFactor` telemetry + NN `lpcOrder` lock)
- **Hard constraints (`AGENTS.md`):**
  - **Zero changes** to `third_party/DPF/`, parameter IDs/ranges/defaults/choices, `tests/baseline/params_golden.txt`, or audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics` must all stay green / bit-identical).
  - **Audio-thread RT rules:** Zero allocations, locks, or logs in `run()` / `pl_instance_process()`. All new telemetry uses relaxed atomics only.
  - **Do not commit** anything from `tmp/` or `build*/`.

---

## Workstream 1 — Piano-Roll Live Per-Voice Curves (incl. Modulation) & Layer Toggles

### 1A. Additive Per-Voice Output Factor Telemetry (Pure C11, Zero Audio Change)
1. In `src/dsp/pl_voice_pool.h` (`struct PL_Voice`):
   - Add `float appliedFactor;` (initialized to `1.0f` in init/reset), storing the **exact final modulated pitch factor** passed into the voice's active pitch engine on the current frame (including `Pitch Mode`, `MIDI Tracking` (`Target Note` / `Relative` / `Fixed Root`), `Pitch Offset`, glide, pitch wheel, AND per-voice CC1 / aftertouch vibrato!).
2. In `src/dsp/pl_poly_engine.c` (right where the final modulated per-voice factor is computed and passed into `psola`/`wsola`/`vocoder`/`psync`/`multires`):
   - Write `vo->appliedFactor = effFactor;` (when idle/priming, `0.0f`).
   - Add `float pl_poly_engine_voice_factor(const PL_PolyEngine* eng, int v)` (declared in `pl_poly_engine.h`): returns `vo->appliedFactor` when `vo != NULL && vo->state != PL_VOICE_IDLE && vo->state != PL_VOICE_PRIMING`, else `0.0f`.
3. In `src/dsp/pl_poly_swap.{h,c}`:
   - Add `float pl_poly_swap_voice_factor(const PL_PolySwap* s, int v)` forwarding to the active engine (mirroring `pl_poly_swap_voice_note`).
4. In `src/core/pl_instance.{h,c}`:
   - Add `float voiceFactor[PL_MAX_VOICES];` to `PL_UiState`.
   - Add `_Atomic float uiVoiceFactor[PL_MAX_VOICES];` to `PL_Instance`, initialized to `0.0f`, stored with `memory_order_relaxed` alongside `uiVoiceNote[v]` / `uiVoiceState[v]`, and loaded in `pl_instance_get_ui()`.

### 1B. Piano-Roll Per-Voice Curves & Toggle Pills (`hosts/dpf/DpfVizStage.{hpp,cpp}`)
1. Extend `PitchSample` in `DpfVizStage.hpp`:
   - `int8_t midiNote[16];` — raw played MIDI note (`ui.voiceNote[v]` while active/releasing, else `-1`).
   - `float voiceOutMidi[16];` — true continuous output pitch in fractional MIDI notes:
     ```cpp
     if (ui.voiced && ui.f0 > 0.0f && ui.voiceFactor[v] > 0.0f
         && ui.voiceState[v] != PL_VOICE_IDLE && ui.voiceState[v] != PL_VOICE_PRIMING)
         sample.voiceOutMidi[v] = static_cast<float>(hzToMidi(
             static_cast<double>(ui.f0) * static_cast<double>(ui.voiceFactor[v]), a4));
     else
         sample.voiceOutMidi[v] = -1.0f;
     ```
     This automatically shows every active voice's true moving line in `Free`, `Sidechain`, `Target Note`, `Relative`, AND `Fixed Root` — including glide, pitch wheel, and individual per-voice vibrato!
2. Add 4 layer toggles to `DpfVizStage`:
   - `bool showPitchIn1_ = true;`
   - `bool showPitchIn2_ = true;`
   - `bool showPitchMidi_ = true;`
   - `bool showPitchVoices_ = true;`
3. In `drawStageHeader()` for `TabPitch`:
   - Place 4 colored toggle pills on the right (exact same `legendPill` style as `TabSpectrum`!):
     - **`In 1`** (`t.cyan`)
     - **`In 2`** (`t.blue`)
     - **`MIDI`** (`t.amber`)
     - **`Voices`** (`t.emerald`)
   - Keep `"6 s History"` muted hint to the left of the pills (hidden when `narrow`).
4. In `drawPitch()`:
   - Draw inside the existing `trr` clip rect (preserving I.3 true clipping — zero edge clamping!):
     - **If `showPitchMidi_`:** Draw raw played MIDI notes (`midiNote[v]`) as subtle amber/muted horizontal stepped lines (e.g. `ac(t.amber, 0.45f)`, thickness `1.3f`) so played MIDI keys stay clearly legible without obscuring the live voice curves.
     - **If `showPitchIn2_`:** Draw `In 2` blue trace (existing logic).
     - **If `showPitchIn1_`:** Draw `In 1` cyan trace (existing logic).
     - **If `showPitchVoices_`:** For each voice slot `v = 0..15`, draw a **connected continuous polyline/segments** between `histAt(k).voiceOutMidi[v]` and `histAt(k - 1).voiceOutMidi[v]` (when both `>= 0.0f` and not both strictly outside `trr`), using a clean per-voice color palette (variations of Emerald / Mint / Teal / Spring-Green / Lime, e.g. 6 distinct readable shades cycling by `v % 6`, thickness `1.8f`) so overlapping harmonies and independent vibrato phases are clearly distinguishable!
   - Remove the redundant bottom-left `In 1 / In 2 / Voices` static legend inside the timeline (the 4 colored header toggle pills serve as both legend and toggles, freeing up plot space!).

---

## Workstream 2 — Modal Scroll Isolation, Rich Quick-Help Popovers & Help Modal Padding

### 2A. Fix Modal Scroll-Leak (`hosts/dpf/DpfVizStage.cpp`)
In `DpfVizStage::drawPitch()`, guard mouse-wheel scrolling so scrolling inside `Help` or `Parameter Matrix` (or any combo popup) NEVER scrolls the Piano-Roll underneath:
```cpp
if (!ImGui::IsAnyItemActive()
    && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)
    && ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows)
    && ImGui::IsMouseHoveringRect(ImVec2(pos.x, pos.y),
                                  ImVec2(pos.x + size.x, pos.y + size.y)))
{
    pitchScroll_ = clampf(pitchScroll_ - io.MouseWheel * 0.04f, 0.0f, 1.0f);
}
```

### 2B. Rich Formatted `?` Quick-Help Popovers (`hosts/dpf/DpfUiStyle.{hpp,cpp}`, `hosts/dpf/PitchLabDpfUI.cpp`)
Upgrade `helpDot()` (or add an overload `helpDotRich(const char* id, ImVec2 pos, const char* title, const char* summary, const char* detail, const char* meta, ImU32 accent)`) so hovering any `?` button renders a clean, readable **`380 px` wide** styled tooltip card:
- **Padding:** `WindowPadding = ImVec2(14.0f, 12.0f)`, `WindowRounding = 5.0f`, dark elevated background (`t.bgElevated`) with crisp `1 px` border (`t.borderStrong`).
- **Structure inside the popover:**
  1. **Header:** Parameter title in accent color (`13.0f` bold/larger font).
  2. **Lead sentence:** Crisp 1-sentence summary in primary text (`t.text`, wrapped to `352 px`).
  3. **Subtle divider** + **Practical explanation** (`2–3` sentences in `t.textSecond`, musician-/beginner-friendly: explains *what you actually hear* when turning the control up/down, practical use cases, and trade-offs).
  4. **Footer metadata** (`t.textMuted`, `monoFont()`): range/default + behavior note — e.g.:
     - `"Range: -24..+24 st · Default: 0 st · Live automatable"`
     - `"Crossfade swap (15 ms) · Not automatable"` (replaces the old `[SWAP]` badge!)
     - `"Saved with plugin state · Not a host parameter"` (replaces the old `[UI]` badge on `Phase-Lock`!)
- Provide rich English `summary` + `detail` entries for **all 35 host parameters**, `Phase-Lock`, and all 6 Quick-Bar `?` dots in a clean table helper in `PitchLabDpfUI.cpp`.

### 2C. Help Modal Padding Polish (`hosts/dpf/PitchLabDpfUI.cpp`, `drawHelpModal()`)
Fix every spacing defect visible in the current Help modal:
- Increase modal `WindowPadding` to `ImVec2(18.0f, 16.0f)`.
- Add `ImGui::Dummy(ImVec2(0.0f, 4.0f))` between the subtitle and `Separator()`, `ImGui::Dummy(ImVec2(0.0f, 6.0f))` below `Separator()`, and `ImGui::Dummy(ImVec2(0.0f, 8.0f))` above `Close`.
- Inside `##helpBody`, reserve a clean **`12 px` right gutter** so cards never collide with the scrollbar (`const float cardW = std::max(200.0f, ImGui::GetContentRegionAvail().x - 12.0f);` passed as `ImVec2(cardW, 0.0f)` to `BeginChild("##helpCard", ...)`).
- Inside each help card:
  - `WindowPadding = ImVec2(14.0f, 11.0f)`.
  - Align the right value badge vertically with the title baseline (`y - 1.0f`).
  - Show the rich musician-friendly description (same helper as `?` quick-help!).
  - Add `6 px` breathing space above the bottom context / `Live Auto` / `Live Ctrl` row, and `8 px` vertical gap between cards.
- Check `drawMatrixModal()` padding as well (`WindowPadding = ImVec2(18.0f, 16.0f)` and clean breathing space above `Close`).

---

## Workstream 3 — DAW-Grade Slider Ergonomics (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

Apply all three ergonomic upgrades consistently in `drawLabeledSlider()` (covering every single float & int slider across all 5 Deck tabs):

1. **Double-click slider → reset to default:**
   - Immediately after `ImGui::SliderFloat` / `ImGui::SliderInt`:
     ```cpp
     if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
     {
         beginParamEdit(index);
         setParamValue(index, static_cast<float>(d->def));
         endParamEdit(index);
     }
     ```
2. **Arrow-key stepping on focused slider:**
   - Track `int focusedSliderParam_ = -1;` on `PitchLabDpfUI`.
   - Set `focusedSliderParam_ = index` when the slider is clicked/activated (`ImGui::IsItemActivated() || ImGui::IsItemFocused()`).
   - Clear `focusedSliderParam_ = -1` if the user presses `Escape` or clicks empty space outside sliders.
   - Draw a subtle `1.5 px` accent border around the focused slider's value box (or slider frame) so keyboard focus is clearly visible.
   - When `focusedSliderParam_ == index && editBoxParam_ < 0 && en`:
     - Read `ImGui::IsKeyPressed(ImGuiKey_LeftArrow, true)` / `DownArrow` (decrement) and `RightArrow` / `UpArrow` (increment).
     - Step calculation:
       - `PL_PARAM_INT`: normal = `1`, `Shift` = `(index == PL_PARAM_FIXED_REFERENCE_NOTE) ? 12 : 4`.
       - `PL_PARAM_FLOAT`:
         - Fine (`Ctrl` held): `d->step > 0 ? d->step : (d->max - d->min) * 0.001`
         - Normal: smart readable step — e.g. for `pitchSemitones` `0.5` or `1.0` st (use **`1.0` st** = 1 semitone unmodified, **`0.01` st** with `Ctrl`, **`12.0` st** with `Shift`!); for other floats, `std::max(d->step, (d->max - d->min) / 100.0)` rounded cleanly, and `Shift` = `5×` normal step.
       - Clamp to `[d->min, d->max]` and call `beginParamEdit(index)` → `setParamValue(index, nv)` → `endParamEdit(index)`.
3. **Keyboard-editable value box beside every slider:**
   - Add state to `PitchLabDpfUI`:
     ```cpp
     int  editBoxParam_ = -1;
     char editBoxBuf_[48] = {};
     bool editBoxJustOpened_ = false;
     ```
   - In `drawLabeledSlider()`, when `editBoxParam_ == index && en`:
     - Position `ImGui::SetCursorScreenPos(bmin)` and `ImGui::SetNextItemWidth(boxW)`.
     - If `editBoxJustOpened_`, call `ImGui::SetKeyboardFocusHere()` and reset `editBoxJustOpened_ = false`.
     - Render `ImGui::InputText("##valedit", editBoxBuf_, sizeof(editBoxBuf_), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll)`.
     - On `Enter` (`submitted == true`) or `ImGui::IsItemDeactivatedAfterEdit()` (unless `Escape` was pressed):
       - Parse `editBoxBuf_`:
         - If `index == PL_PARAM_FIXED_REFERENCE_NOTE`: accept **both** MIDI numbers (`"60"`) **and** note names (`"C4"`, `"F#3"`, `"Bb2"`, case-insensitive, matching `noteName()` octave convention!).
         - Otherwise: parse with `std::strtod` (accept both `.` and `,` as decimal separator, strip trailing unit text gracefully).
       - If valid, clamp to `[d->min, d->max]` (round for `PL_PARAM_INT`), and commit with `beginParamEdit(index)` → `setParamValue(index, parsed)` → `endParamEdit(index)`.
       - Close edit mode (`editBoxParam_ = -1`).
     - On `Escape` (`ImGui::IsKeyPressed(ImGuiKey_Escape)`): cancel and set `editBoxParam_ = -1`.
   - When `editBoxParam_ != index`:
     - Draw the existing crisp styled box (`panel` + centered mono text), plus an `ImGui::InvisibleButton("##valbtn", ImVec2(boxW, 26.0f))` over it.
     - Show subtle hover border (`t.borderStrong`) + `ImGuiMouseCursor_TextInput` on hover so users discover it's editable!
     - On click (when `en`): set `editBoxParam_ = index`, `focusedSliderParam_ = index`, prefill `editBoxBuf_` with raw editable value (e.g. `std::snprintf(editBoxBuf_, sizeof(editBoxBuf_), "%.2f", values[index])` or `"%d"` for ints), and set `editBoxJustOpened_ = true`.

---

## Workstream 4 — Lock `LPC Order` to 64 When an NN Formant Model Is Active

### 4A. Core DSP (`src/dsp/pl_voice_pool.c`)
- Keep `pool->lpcOrder` storing the user's configured value (`4..64`).
- Add a tiny helper inside `pl_voice_pool.c`:
  ```c
  static int voice_pool_effective_lpc_order(const PL_VoicePool* pool)
  {
      if (pool == NULL)
          return PL_LPC_ORDER;
      /* NN formant models are calibrated at order 64 (and require >= 12
       * reflection coefficients as input); lock to 64 whenever an NN model
       * is selected in Preserve mode. Classic LPC honours 4..64. */
      if (pool->formantMode == PL_FORMANT_PRESERVE && pool->formantModel > 0)
          return PL_LPC_ORDER;
      return pool->lpcOrder;
  }
  ```
- Apply `voice_pool_effective_lpc_order(pool)` everywhere `pl_lpc_shared_set_order()` and `pl_lpc_set_order()` are called:
  1. In `pl_voice_pool_prepare()` / voice setup
  2. In `pl_voice_pool_set_lpc_order()`
  3. In `pl_voice_pool_set_formant_mode()` and `pl_voice_pool_set_formant_model()` (so switching `Classic LPC` ↔ `Nicolas` immediately locks to 64 or restores the user's `pool->lpcOrder` without re-init!).
- **Verify zero audio regression:** When `formantModel == 0` (`Classic LPC`) or `lpcOrder == 64` (default), behavior is 100 % identical to before!

### 4B. DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`)
- In `paramEnabled(PL_PARAM_LPC_ORDER)`:
  ```cpp
  case PL_PARAM_LPC_ORDER:
  {
      const int fmode  = static_cast<int>(values[PL_PARAM_FORMANT_MODE] + 0.5f);
      const int fmodel = static_cast<int>(values[PL_PARAM_FORMANT_MODEL] + 0.5f);
      const int motor  = static_cast<int>(values[PL_PARAM_ENGINE_MOTOR] + 0.5f);
      if (fmode == 0 || motor == 0)
          return false;
      if (fmode == 1 && fmodel > 0)
          return false; /* Locked to 64 while an NN formant model is active. */
      return true;
  }
  ```
- In `drawLabeledSlider()` for `PL_PARAM_LPC_ORDER`: when disabled specifically because an NN formant model is active (`fmode == 1 && fmodel > 0 && motor != 0`), display slider position at `64` and value box text `"64 (NN)"` so the user immediately sees why it's locked and what order is actually running!

---

## Workstream 5 — Remove `[SWAP]` & `[UI]` Badges + Direct `<Engine> Parameters` Card Title

1. In `PitchLabDpfUI::drawParamLabel()` (`hosts/dpf/PitchLabDpfUI.cpp`):
   - Remove the inline `[SWAP]` badge rendering (and adjust `reserve = 24.0f` consistently so parameter labels get more breathing room!).
   - Keep `isSwapParam(index)` as a helper used by the rich `?` quick-help popover footer (`"Crossfade swap (15 ms) · Not automatable"`).
2. In `PitchLabDpfUI::drawDeckTabContent()` (`DeckEngine`):
   - Remove the inline `[UI]` badge next to `Phase-Lock` (its rich `?` popover states `"Saved with plugin state · Not host-automatable"`).
   - Change the right card in `DeckEngine` from title `"Context Slot"` + right badge `"<Motor> - Parameter"` to:
     - **Title:** `"<Motor> Parameters"` (e.g. `PHASE VOCODER PARAMETERS`, `PSOLA PARAMETERS`, `PITCH-SYNC FFT PARAMETERS`, `WSOLA PARAMETERS`, `MULTI-RES FFT PARAMETERS`)
     - **Right badge:** `nullptr` (clean, uncluttered card header!).

---

## Step 6 — Self-Verification (Headless Screenshots & Full Test Gate)

### Safe Headless Screenshot Verification (DISPLAY `< 99` OR `> 106` ONLY!)
> **CRITICAL:** Displays `:99`..`:106` belong to WebRig — **NEVER** use, touch, or kill them! Always use a display strictly `< 99` or `> 106` (e.g. `:95` or `:110`), and only terminate your own spawned PIDs.

Capture and visually inspect screenshots in `tmp/i4_ui_after/`:
1. `01_piano_voices_mod.png` — Pitch & Piano with live voice + MIDI chord (`Fixed Root` + CC1 vibrato) showing distinct continuous per-voice lines (visible modulation!) AND the 4 colored header toggle pills (`In 1`, `In 2`, `MIDI`, `Voices`).
2. `02_deck_engine_vocoder.png` — Engine tab with Phase Vocoder showing **`PHASE VOCODER PARAMETERS`** title and ZERO `[SWAP]`/`[UI]` badges.
3. `03_deck_formant_nn_locked.png` — Formant & Beatbox tab with `Preserve` + `Nicolas` showing `LPC Order` greyed out at **`64 (NN)`**.
4. `04_quick_help_popover.png` — Hovering a `?` dot showing the rich, formatted, multi-line quick-help popover card.
5. `05_help_modal_padded.png` — Help modal scrolled, showing clean outer padding, `12 px` right gutter clear of the scrollbar, and verify the Piano-Roll behind it did NOT scroll!
6. `06_value_box_edit.png` — Clicking a slider's numeric value box (`Pitch Offset` or `Root Note`) showing active keyboard input box.

### Automated Build & Test Gate
1. `make dpf` (CLAP, LV2, VST3, Standalone clean, zero new warnings).
2. `make test-dpf` (ASan/UBSan `DPF1..DPF6` PASS — including new checks for `ui.voiceFactor[]` finite/modulated & NN `lpcOrder` locked to 64).
3. `cmake --build build-test --parallel` and run:
   ```bash
   ctest --test-dir build-test -R "params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|ab_null|offline_render|instance_render|staccato_dynamics|lpc_env" --output-on-failure
   ```
   (All PASS; audio goldens bit-identical!)
4. Verify `make` (JUCE build, if built) compiles cleanly with the `PL_UiState` / `pl_voice_pool` additions.
5. Verify `git -C third_party/DPF status` is clean, nothing from `tmp/`/`build*/` is staged, and commit locally on `feat/package-i4-ui-interaction-voices` (no `git push`).
