# Implementation Plan — Package I.4b: Slider/Edit Fixes, Piano-Roll Drag-Scroll, Click-Outside Modals & Unified DSP Header

- **Target branch:** Continue directly on `feat/package-i4-ui-interaction-voices` (from `1de7c26`). Do **not** create a new branch, do **not** push.
- **Scope:** Strictly `hosts/dpf/` (`PitchLabDpfUI.{hpp,cpp}`, `DpfVizStage.{hpp,cpp}`, `DpfTelemetryBridge.hpp`, `PitchLabDpfPlugin.{hpp,cpp}`) and `tests/dpf_adapter_test.cpp`.
- **Hard constraints (`AGENTS.md`):**
  - **Zero changes** to `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, `third_party/DPF/`, parameter descriptors, or golden files.
  - **Audio-thread RT rules:** DSP load measurement in `run()` must be strictly allocation-free and lock-free (vDSO `steady_clock` + single relaxed `std::atomic<float>` store; 0 RT-guard violations).
  - **Do not commit** anything from `tmp/` or `build*/`.

---

## Workstream 1 — Fix Slider Double-Click Reset (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

### Root Cause
In `drawLabeledSlider()` (`hosts/dpf/PitchLabDpfUI.cpp:683-690`), `ImGui::SliderFloat` / `SliderInt` stays active on the second click of a double-click, so on the same/following frames while the mouse button is still held for 50–100 ms, the slider drags the value right back to the cursor position, overwriting the reset to `d->def`.

### Exact Fix
1. Pass `ImGuiSliderFlags_NoInput` to both `ImGui::SliderInt` and `ImGui::SliderFloat` so ImGui's built-in Ctrl/double-click text input never intercepts our reset or value-box workflow.
2. Add `int sliderResetSuppressParam_ = -1;` to `PitchLabDpfUI`.
   - At the start of `buildUi()`, if `!ImGui::IsMouseDown(ImGuiMouseButton_Left)`, clear `sliderResetSuppressParam_ = -1;`.
3. In `drawLabeledSlider()`:
   - Detect double-click on the slider using `ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)`:
     ```cpp
     if (en && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
         && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
     {
         beginParamEdit(index);
         setParamValue(index, static_cast<float>(d->def));
         endParamEdit(index);
         focusedSliderParam_ = index;
         sliderResetSuppressParam_ = index;
         ImGui::ClearActiveID();
     }
     ```
   - While `sliderResetSuppressParam_ == index`, ignore any `SliderFloat`/`SliderInt` return value change until the mouse button is released!
   - Result: Double-clicking any slider (e.g. `Pitch Offset`, `Glide`, `Dry/Wet`, `Band Split`) reliably snaps and stays at `d->def` with proper `beginParamEdit`/`endParamEdit` host brackets.

---

## Workstream 2 — Value-Box Commit on Click-Outside (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

### Root Cause
Clicking empty `ImDrawList`-rendered dark background outside an active `ImGui::InputText("##valedit")` does not always trigger `ImGui::IsItemDeactivatedAfterEdit()`, leaving the edit box open until the user presses `Enter` or clicks another ImGui widget.

### Exact Fix
1. In `drawLabeledSlider()`, capture `const bool openedThisFrame = editBoxJustOpened_;` before resetting `editBoxJustOpened_ = false;`.
2. After `ImGui::InputText(...)`, detect **all** commit triggers cleanly:
   ```cpp
   const bool clickedOutside =
       !openedThisFrame
       && !ImGui::IsItemHovered()
       && (ImGui::IsMouseClicked(ImGuiMouseButton_Left)
           || ImGui::IsMouseClicked(ImGuiMouseButton_Right));
   const bool deactivated = ImGui::IsItemDeactivated();
   ```
   - If `escaped` (`ImGui::IsKeyPressed(ImGuiKey_Escape)`): cancel without modifying the parameter and set `editBoxParam_ = -1;`.
   - Else if `submitted || deactivated || clickedOutside`: parse `editBoxBuf_` (same note-name + float/comma parser), clamp to `[d->min, d->max]`, apply with `beginParamEdit`/`setParamValue`/`endParamEdit` (if valid), and close (`editBoxParam_ = -1;`)!
   - Also if `clickedOutside`: call `ImGui::ClearActiveID();` so focus leaves the input cleanly.

---

## Workstream 3 — Piano-Roll Scroll Direction, Speed, Scrollbar Alignment & 1:1 Drag-to-Scroll (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

### Root Causes
1. `pitchScroll_ = 0.0f` maps to `C1` (bottom) and `1.0f` maps to `C7` (top), **but**:
   - Wheel scroll subtracted `io.MouseWheel * 0.04f` (so scrolling wheel UP decreased `pitchScroll_` toward low notes, backwards AND too slow!).
   - Scrollbar thumb used `sbMin.y + (trackH - thumbH) * pitchScroll_` (so thumb at TOP showed `C1` and thumb at BOTTOM showed `C7` — inverted!).
2. Dragging directly on the Piano-Roll timeline is much faster and 1:1 with the user's cursor speed.

### Exact Fix
1. **Align Scrollbar thumb with Pitch orientation (TOP = high notes `C7`, BOTTOM = low notes `C1`):**
   - `const float thumbY = sbMin.y + (trackH - thumbH) * (1.0f - clampf(pitchScroll_, 0.0f, 1.0f));`
   - When dragging the scrollbar (`ImGui::IsItemActive()`):
     ```cpp
     const float rel = (io.MousePos.y - sbMin.y - thumbH * 0.5f)
                     / std::max(1.0f, trackH - thumbH);
     pitchScroll_ = clampf(1.0f - rel, 0.0f, 1.0f);
     ```
2. **Fix Mouse-Wheel direction & speed:**
   - Guard against active items & open popups/modals (preserving I.4 scroll isolation!).
   - Move ~4 semitones per wheel notch in the natural direction (wheel UP → higher notes):
     ```cpp
     if (io.MouseWheel != 0.0f)
     {
         const float step = 4.0f / static_cast<float>(scrollSpan);
         pitchScroll_ = clampf(pitchScroll_ + io.MouseWheel * step, 0.0f, 1.0f);
     }
     ```
3. **Add 1-Finger Touch-Style Drag-to-Scroll over the entire Piano-Roll timeline (`tlMin..tlMax`):**
   - Add member state to `DpfVizStage`:
     ```cpp
     float pitchDragStartY_      = 0.0f;
     float pitchDragStartScroll_ = 0.5f;
     ```
   - Over `tlMin..tlMax` (keeping `kbdMin..kbdMax` strictly for piano key auditioning and `sbMin..sbMax` for the scrollbar!):
     ```cpp
     ImGui::PushID("pitchTimelineDrag");
     ImGui::SetCursorScreenPos(tlMin);
     ImGui::InvisibleButton("##drag", ImVec2(tlMax.x - tlMin.x, h));
     if (ImGui::IsItemHovered() || ImGui::IsItemActive())
         ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeNS);
     if (ImGui::IsItemActivated())
     {
         pitchDragStartY_ = io.MousePos.y;
         pitchDragStartScroll_ = pitchScroll_;
     }
     if (ImGui::IsItemActive())
     {
         const float dy = io.MousePos.y - pitchDragStartY_;
         const float pxPerSemi = std::max(1.0f, trr.h / static_cast<float>(visibleSemis));
         const float dSemis = dy / pxPerSemi;
         /* Touch-scroll: dragging DOWN pulls the pitch roll down, revealing HIGHER notes. */
         pitchScroll_ = clampf(pitchDragStartScroll_
                               + dSemis / static_cast<float>(scrollSpan),
                               0.0f, 1.0f);
     }
     ImGui::PopID();
     ```
   - Ensure the scrollbar remains visible and interactive on the right as both position indicator and direct grab handle.

---

## Workstream 4 — Click-Outside & Top-Right `×` Close for Modals (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

Apply to BOTH `drawHelpModal()` and `drawMatrixModal()`:
1. Remove the bottom `Close` button completely and reclaim that vertical height for the scrollable body (`##helpBody` / `##matrix` table), leaving clean bottom padding (`16 px`).
2. Pass `&helpOpen_` / `&matrixOpen_` to `ImGui::BeginPopupModal(..., &helpOpen_, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)` so the standard subtle **`×`** appears in the top-right corner of the modal title bar.
3. Track a 1-frame guard (`bool helpJustOpened_ = false; bool matrixJustOpened_ = false;`) set when opening via the Deck utility buttons and cleared after one frame, so the opening click never immediately dismisses the popup.
4. Inside `BeginPopupModal`:
   - If the user clicked the title-bar `×` (`!helpOpen_`), call `ImGui::CloseCurrentPopup()`.
   - If `!justOpened` and the user clicks **outside** the modal bounds (`(ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right)) && !ImGui::IsMouseHoveringRect(wpos, ImVec2(wpos.x + wsize.x, wpos.y + wsize.y), false)`) OR presses `ImGuiKey_Escape`:
     set `helpOpen_ = false` (or `matrixOpen_ = false`) and call `ImGui::CloseCurrentPopup()`.

---

## Workstream 5 — Realtime-Safe DSP Load Telemetry (`hosts/dpf/DpfTelemetryBridge.hpp`, `hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`)

1. In `hosts/dpf/DpfTelemetryBridge.hpp`:
   - Add `std::atomic<float> dspLoadPct{0.0f};`
   - Add:
     ```cpp
     void publishDspLoad(float pct) noexcept
     {
         dspLoadPct.store(pct, std::memory_order_relaxed);
     }
     float getDspLoad() const noexcept
     {
         return dspLoadPct.load(std::memory_order_relaxed);
     }
     ```
2. In `hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`:
   - Add `float dspLoadSmoothed_ = 0.0f;` (reset to `0.0f` in `activate()` / `sampleRateChanged()`).
   - In `PitchLabDpfPlugin::run()`:
     - Only measure when `frames > 0` and `bridge.isUiVisible()` (zero overhead when UI is closed!).
     - Wrap `processCore(...)` with `std::chrono::steady_clock::now()` (Linux vDSO `CLOCK_MONOTONIC`, ~20 ns, allocation-free, lock-free):
       ```cpp
       const bool measure = bridge.isUiVisible() && frames > 0u;
       const auto t0 = measure ? std::chrono::steady_clock::now()
                               : std::chrono::steady_clock::time_point{};
       processCore(...);
       if (measure)
       {
           const auto t1 = std::chrono::steady_clock::now();
           const double elapsedSec = std::chrono::duration<double>(t1 - t0).count();
           const double sr = std::max(8000.0, getSampleRate());
           const double budgetSec = static_cast<double>(frames) / sr;
           const float instPct = (budgetSec > 0.0)
               ? static_cast<float>(std::min(200.0, 100.0 * elapsedSec / budgetSec))
               : 0.0f;
           /* Fast attack (~50 ms), calm release (~350 ms) so spikes are readable. */
           const double tau = (instPct > dspLoadSmoothed_) ? 0.05 : 0.35;
           const float alpha = static_cast<float>(1.0 - std::exp(-budgetSec / tau));
           dspLoadSmoothed_ += (instPct - dspLoadSmoothed_) * alpha;
           bridge.publishDspLoad(dspLoadSmoothed_);
       }
       ```
   - Verify in `tests/dpf_adapter_test.cpp` (`DPF2` / `DPF5`) that `getDspLoad()` is finite `>= 0.0f` and RT-guard stays at **0 violations**!

---

## Workstream 6 — Unified Studio Header Layout (`hosts/dpf/PitchLabDpfUI.cpp`)

Replace the mismatched header pills/meters (`drawHeader()`, lines 1041–1131) with a crisp, uniform telemetry strip (`headerH = 50.0f` in `buildUi()`, all tiles **`34.0f` px tall** centered at `tileY = pos.y + 8.0f`, uniform `t.bgInput` fill, `1 px` `t.border`, `3 px` rounding, `8 px` horizontal gap between tiles, `10 px` inner padding):

1. **Left side (Brand + Version):**
   - `PL` badge (`28 x 28 px`, vertically centered at `pos.y + 11.0f`).
   - `PitchLab` (`15 px`, `t.text`) at `(mark.x + 38, pos.y + 8)`.
   - Version tag (`v0.12.0 · 1de7c26`, `9.5 px` muted mono) neatly baseline-aligned right next to `"PitchLab"` (hidden when window width `< 860 px` so it never crowds the telemetry tiles!).
   - Subtitle `"Modular Realtime Pitch & Harmonizer Lab"` (`10 px`, `t.textSecond`) at `(mark.x + 38, pos.y + 28)`.
2. **Right side — 4 Equal-Height `34 px` Telemetry Tiles (`SR` | `LATENCY` | `DSP` | `OUT`), right-to-left:**
   - **Tile 4 — `OUT` (`w = 88 px`, `h = 34 px`):**
     - Top row (`tileY + 4`): `"OUT"` (`8.5 px` muted mono, left) + peak dB or `"CLIP"` (`8.5 px` muted/rose, right, e.g. `"-6 dB"` or `"-inf"` when silent).
     - Bottom row (`tileY + 18` & `tileY + 24`): two crisp `4 px` stereo meter bars (`1 px` / `2 px` gap), colored Emerald (Rose if `peak > 0.98f`).
   - **Tile 3 — `DSP` (`w = 92 px`, `h = 34 px`):**
     - Load value `pct = plugin ? plugin->telemetry().getDspLoad() : 0.0f`, color = Emerald (`< 50 %`), Amber (`50–80 %`), Rose (`> 80 %`).
     - Top row (`tileY + 4`): `"DSP"` (`8.5 px` muted mono, left) + `"%.0f%%"` (`9.5 px` color-coded mono, right).
     - Bottom row (`tileY + 20`, height `6 px`): horizontal meter bar (`clampf(pct / 100.0f, 0.0f, 1.0f)`) in the same load color!
     - Hover tooltip over the DSP tile: `"Audio-thread CPU load relative to host buffer budget (green <50%, amber 50-80%, red >80%)."`.
   - **Tile 2 — `LATENCY` (`w = 128 px`, `h = 34 px`):**
     - Top row (`tileY + 4`): `"LATENCY"` (`8.5 px` muted mono, left) + `"%.0f+%.0f"` (`8.5 px` muted mono, right, showing `eng + bb` ms when `bb > 0`, or `"%u smp"` when `bb == 0`).
     - Bottom row (`tileY + 17`): `"%.1f ms"` (`11.0 px` `t.text` mono, left).
     - Hover tooltip over the Latency tile: exact breakdown `"Total: %.1f ms (%u smp) — Engine %.1f ms + Beatbox %.1f ms"`.
   - **Tile 1 — `SR` (`w = 86 px`, `h = 34 px`):**
     - Top row (`tileY + 4`): `"SR"` (`8.5 px` muted mono, left).
     - Bottom row (`tileY + 17`): `"%.1f kHz"` (`11.0 px` `t.text` mono, left).
   - **Transient `SWAP 15 ms` flash tile** (only visible during 15 ms engine swap): same `34 px` height (centered amber badge), positioned `8 px` to the left of `SR`.
3. Verify at BOTH **`1140x800`** and **`760x640`** that all 4 tiles align horizontally to the exact same top & bottom pixel (`tileY .. tileY + 34`) with zero overlap against the brand block!

---

## Step 7 — Self-Verification (Safe Headless Screenshots & Full Test Gate)

### Safe Headless Screenshot Verification (DISPLAY `< 99` OR `> 106` ONLY!)
> **CRITICAL:** Displays `:99`..`:106` belong to WebRig — **NEVER** touch, start, or kill them! Use display `:95` (or `:110`), and only terminate your own spawned PIDs (`PitchLab`, `Xvfb :95`).

Capture & visually inspect screenshots in `tmp/i4b_ui_after/`:
1. `01_header_uniform_1140.png` — Default `1140x800` view showing the unified 4-tile header (`SR | LATENCY | DSP | OUT`) with identical 34 px heights and version neatly next to `PitchLab`.
2. `02_header_compact_760.png` — Minimum `760x640` view confirming zero overlap in the header.
3. `03_slider_dblclick_reset.png` — Programmatic `xdotool` test: move a slider (e.g. `Pitch Offset` or `Glide`) away from default, double-click it, verify in screenshot that it returned to and stayed at its default!
4. `04_valuebox_click_outside.png` — Programmatic `xdotool` test: click a value box, type a new value (without pressing Enter), click empty dark background outside → verify in screenshot that the new value was committed and the text box closed!
5. `05_piano_drag_scroll.png` — Drag vertically on the Piano-Roll timeline + scroll wheel UP → confirm visible octaves moved UP smoothly and scrollbar thumb is at the TOP for high notes / BOTTOM for low notes!
6. `06_help_modal_no_close_btn.png` & `07_matrix_modal_no_close_btn.png` — Verify clean top-right `×`, NO bottom `Close` button, and confirm clicking outside closes both modals cleanly!

### Automated Build & Test Gate
1. `make dpf` (CLAP, LV2, VST3, Standalone clean, zero new warnings).
2. `make test-dpf` (ASan/UBSan `DPF1..DPF6` PASS + 0 RT-guard violations + `getDspLoad()` finite check).
3. `ctest --test-dir build-test -R "params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|ab_null|offline_render|instance_render"` PASS.
4. `git -C third_party/DPF status` clean; nothing from `tmp/`/`build*/` staged; commit locally on `feat/package-i4-ui-interaction-voices` (no `git push`).
