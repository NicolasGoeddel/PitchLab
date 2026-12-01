# Implementation Plan — Package I.3: Studio-English UI, Parameter Naming, Collapsible Deck & Piano-Roll Clipping

- **Target branch:** Create new branch `feat/package-i3-ui-english-ux` from `main` (`a880137`). Do **not** push.
- **Important working-tree note:** `ROADMAP.md` currently has local unstaged user edits — leave `ROADMAP.md` completely untouched and unstaged!
- **Scope:**
  - `src/core/pl_params.c` (display `label`, `choices`, and `doc` strings ONLY — **ZERO** changes to internal `id`, `type`, `min`, `max`, `def`, `step`, `automatable`, `group`, `PL_ParamId` order, or choice indices!)
  - `tests/params_test.c`, `tests/baseline/params_golden.txt`, `docs/PARAMETERS.md` (contract & generated doc sync for the renamed display strings)
  - `hosts/dpf/PitchLabDpfUI.{hpp,cpp}`, `hosts/dpf/DpfVizStage.{hpp,cpp}`, `hosts/dpf/DpfUiStyle.{hpp,cpp}` (collapsible deck, Piano-Roll true clipping, `MIDI Tracking` segmented bar, 100 % consistent Studio English)
- **Hard constraints (`AGENTS.md`):**
  - **Zero DSP / audio-thread changes** — audio goldens (`ab_null`, `offline_render`, `instance_render`) must remain 100 % bit-identical.
  - **Zero changes** to `third_party/DPF/`.
  - **Do not commit** anything from `tmp/` or `build*/`, and do **not** touch `ROADMAP.md`.
  - **Explicitly report** the exact diff in `tests/baseline/params_golden.txt` and `docs/PARAMETERS.md` in your final summary (user has pre-approved the display-name rename directly in `pl_params.c`).

---

## Workstream 1 — Clean Studio-English Parameter & Choice Naming (`src/core/pl_params.c`)

Keep **every single `id`**, `PL_ParamId` order, numeric range, default, step, `automatable` flag, target, and choice index **100 % unchanged** (full DAW preset compatibility!). Update only display `label`, `choices` strings, and `doc` tooltips to clean, idiomatic Studio English:

| `PL_ParamId` (`id` UNCHANGED) | New `label` | New `choices` (indices UNCHANGED) |
|---|---|---|
| `PL_PARAM_PITCH_SEMITONES` (`pitchSemitones`) | `"Pitch Offset"` | — |
| `PL_PARAM_FFT_SIZE` (`fftSize`) | `"FFT Size"` | `{"1024", "2048", "4096", "8192"}` |
| `PL_PARAM_OVERSAMPLING` (`oversampling`) | `"Oversampling"` | `{"4x", "8x"}` |
| `PL_PARAM_A4` (`a4`) | `"Tuning (A4)"` | — |
| `PL_PARAM_FIXED_REFERENCE_NOTE` (`fixedReferenceNote`) | `"Root Note"` | — |
| `PL_PARAM_CONFIDENCE_GATE` (`confidenceGate`) | `"Confidence Gate"` | — |
| `PL_PARAM_PITCH_THRESHOLD` (`pitchThreshold`) | `"YIN Threshold"` | — |
| `PL_PARAM_MIDI_OUT_ENABLED` (`midiOutEnabled`) | `"MIDI Out"` | — |
| `PL_PARAM_BEND_RANGE` (`bendRange`) | `"MIDI Out Bend"` | — |
| `PL_PARAM_PITCH_SOURCE` (`pitchSource`) | `"Pitch Mode"` | `{"Free", "Sidechain", "MIDI Mono", "MIDI Poly"}` |
| `PL_PARAM_PITCH_REFERENCE` (`pitchReference`) | `"MIDI Tracking"` | `{"Target Note", "Relative", "Fixed Root"}` |
| `PL_PARAM_GLIDE_MS` (`glideMs`) | `"Glide"` | — |
| `PL_PARAM_MAX_VOICES` (`maxVoices`) | `"Max Voices"` | — |
| `PL_PARAM_VOICE_MIX` (`voiceMix`) | `"Voice Gain"` | `{"1/N", "1/sqrt(N)", "Auto AGC"}` |
| `PL_PARAM_DRY_WET` (`dryWet`) | `"Dry/Wet"` | — |
| `PL_PARAM_SPREAD` (`spread`) | `"Stereo Spread"` | — |
| `PL_PARAM_VELOCITY_FLOOR` (`velocityFloor`) | `"Velocity Floor"` | — |
| `PL_PARAM_VELOCITY_CEILING` (`velocityCeiling`) | `"Velocity Ceiling"` | — |
| `PL_PARAM_ENGINE_MOTOR` (`engineMotor`) | `"Pitch Engine"` | `{"Phase Vocoder", "PSOLA", "Pitch-Sync FFT", "WSOLA", "Multi-Res FFT"}` |
| `PL_PARAM_FORMANT_SHIFT` (`formantShiftRatio`) | `"Formant Lock"` | — |
| `PL_PARAM_FORMANT_MIX` (`formantMix`) | `"Formant Depth"` | — |
| `PL_PARAM_PITCH_MIN_HZ` (`pitchMinHz`) | `"Pitch Min"` | — |
| `PL_PARAM_PITCH_MAX_HZ` (`pitchMaxHz`) | `"Pitch Max"` | — |
| `PL_PARAM_LPC_ORDER` (`lpcOrder`) | `"LPC Order"` | — |
| `PL_PARAM_TRACKING_RESPONSIVENESS` (`trackingResponsiveness`) | `"Tracking Smoothing"` | — |
| `PL_PARAM_FORMANT_MODE` (`formantMode`) | `"Formant"` | `{"Off", "Preserve", "Flatten"}` |
| `PL_PARAM_PSYNC_WINDOW_MS` (`psyncWindowMs`) | `"Pitch-Sync Window"` | — |
| `PL_PARAM_PITCH_WHEEL_RANGE` (`pitchWheelRange`) | `"Pitch Wheel Range"` | — |
| `PL_PARAM_VELOCITY_DEPTH` (`velocityDepth`) | `"Velocity Depth"` | — |
| `PL_PARAM_MOD_DEPTH_CENTS` (`modDepthCents`) | `"Mod Depth"` | — |
| `PL_PARAM_AFTERTOUCH_MODE` (`aftertouchMode`) | `"Aftertouch"` | `{"Off", "Gain", "Vibrato"}` |
| `PL_PARAM_MULTIRES_SHORT_FFT` (`multiResShortFft`) | `"High-Band FFT"` | `{"Auto", "512", "1024", "2048"}` |
| `PL_PARAM_MULTIRES_SPLIT_HZ` (`multiResSplitHz`) | `"Band Split"` | — |
| `PL_PARAM_BEATBOX_BYPASS` (`beatboxBypass`) | `"Beatbox Bypass"` | `{"Off", "DSP", <compiled models...>}` |
| `PL_PARAM_FORMANT_MODEL` (`formantModel`) | `"Formant Model"` | `{"Classic LPC", <compiled models...>}` |

### Additional steps in Workstream 1
1. Translate all 35 `doc` tooltip strings in `src/core/pl_params.c` into concise, accurate Studio English (the DPF UI `?` tooltips and Help modal display `d->doc` directly!).
2. Update the explicit choice-string assertions in `tests/params_test.c` (`kExpected*` arrays around lines 85–95, `225–228`, `390–395`) to match the new English choice strings.
3. Regenerate `tests/baseline/params_golden.txt` via:
   ```bash
   PL_UPDATE_BASELINES=1 ./build-test/tests/pl_params_contract_test
   ```
   and verify `git diff tests/baseline/params_golden.txt` shows **only** the intended choice-string changes (zero changes to IDs, types, min/max/default/step, automatable, or targets!).
4. Regenerate `docs/PARAMETERS.md` via:
   ```bash
   python3 scripts/gen_parameters_doc.py
   python3 scripts/gen_parameters_doc.py --check
   ```

---

## Workstream 2 — Collapsible Bottom Deck & Tighter Expanded Height (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

1. Add `bool deckCollapsed_ = false;` to `PitchLabDpfUI`.
2. **Height budget in `buildUi()`:**
   - Define `constexpr float kDeckCollapsedH = 42.0f;` and tighten `deckPreferred` from `310.0f` to **`256.0f`** (gives ~54 px more room to the visualization stage even when expanded, while still fitting all 5 Deck tabs cleanly without scrollbars at `1140x800`!).
   - When `deckCollapsed_` is `true`:
     - `deckH = kDeckCollapsedH;`
     - `stageH = std::max(minStage, avail - deckH);`
     - All freed vertical space (~214–260 px) goes directly to `viz_.draw(...)` (Piano-Roll automatically shows more octaves via its fixed 16 px white-key height; Spectrum/Waterfall/X-Ray expand cleanly!).
3. **Collapse / Expand interactions in `drawDeck()` & `drawChain()`:**
   - **Re-clicking the active Deck tab** toggles `deckCollapsed_ = !deckCollapsed_`.
   - **Clicking a different Deck tab** selects that tab AND sets `deckCollapsed_ = false`.
   - **Clicking any Signal Chain card** selects its target tab AND sets `deckCollapsed_ = false`.
   - **Dedicated Collapse/Expand button** on the right side of the Deck tab bar (right next to `Parameter Matrix (35)`):
     - Draw a clean `28 x 26 px` button with a crisp `ImDrawList` vector chevron (`v` pointing down when expanded = "collapse", `^` pointing up when collapsed = "expand") — do **not** rely on Unicode arrow glyphs that might be missing in fonts!
     - Hover tooltip: `"Collapse parameter deck"` / `"Expand parameter deck"`.
     - Clicking toggles `deckCollapsed_ = !deckCollapsed_`.
   - When `deckCollapsed_ == true`:
     - Render only the outer deck panel (`42 px` tall), the tab strip, `? Help`, `Parameter Matrix (35)`, and the expand chevron button. Skip the horizontal divider line and `drawDeckTabContent()`.
     - Visual cue on the active tab when collapsed: subtle muted/outlined highlight (or keep active tint slightly softer so it's clear which tab will re-open).
4. **Verify all 5 expanded Deck tabs at `1140x800`:**
   - With `deckPreferred = 256.0f` (card height ≈ `194 px`, body height ≈ `152 px`), 5 parameter rows (`5 × 31 = 155 px`) might be ~3 px tight — check exact row pitch (`rowPitch = 29.0f` with `25 px` controls → `5 × 29 = 145 px` fits cleanly inside `152 px` with zero scrollbars, OR tune `deckPreferred = 262.0f` if needed!). Verify visually on screenshots of all 5 tabs (`Engine` with Multi-Res FFT active, `Formant & Beatbox`, `Voices & Mix`, `MIDI & Expr`, `Detection`) that **zero unintended scrollbars** appear at `1140x800`!

---

## Workstream 3 — Piano-Roll True Clipping, No Edge Clamping (`hosts/dpf/DpfVizStage.cpp`)

In `DpfVizStage::drawPitch()`:
1. Wrap the timeline drawing section (`Reference trace`, `Input f0 trace`, `Active voice target dots`, `Beatbox hit markers`) in:
   ```cpp
   dl->PushClipRect(ImVec2(trr.x, trr.y),
                    ImVec2(trr.x + trr.w, trr.y + trr.h), true);
   ...
   dl->PopClipRect();
   ```
2. **Remove `clampf(tt, 0.0f, 1.0f)`** from both `midiY()` and the active voice target Y calculation:
   ```cpp
   auto midiY = [&](double hz) {
       const double m = hzToMidi(hz, a4 > 0.0 ? a4 : 440.0);
       const float tt = static_cast<float>(
           (m - static_cast<double>(loNote))
           / static_cast<double>(std::max(1, hiNote - loNote)));
       return trr.y + (1.0f - tt) * trr.h;
   };
   ```
   and for active voice target dots:
   ```cpp
   const float tt = (s.voiceMidi[v] - static_cast<float>(loNote))
                  / static_cast<float>(std::max(1, hiNote - loNote));
   const float y = trr.y + (1.0f - tt) * trr.h;
   if (y < trr.y - 2.0f || y > trr.y + trr.h + 2.0f)
       continue;
   ```
3. For connected segments (`In 1` cyan trace and `In 2` blue trace):
   - Compute unclamped `y0` and `y1`.
   - Skip only if **both** `y0` and `y1` are strictly above `trr.y - 2.0f` or **both** strictly below `trr.y + trr.h + 2.0f`.
   - Otherwise draw the line segment normally — `PushClipRect` clips it cleanly at the exact border crossing!
4. **Do NOT** add out-of-range arrow badges/indicators (explicitly declined by the user).

---

## Workstream 4 — `MIDI Tracking` Segmented Bar & 100 % Studio-English UI (`hosts/dpf/`)

1. **`MIDI Tracking` as Segmented Button Bar (`PitchLabDpfUI.cpp`, `DeckVoices`):**
   - Replace `drawLabeledCombo("Pitch Reference", PL_PARAM_PITCH_REFERENCE, ...)` with:
     ```cpp
     drawLabeledSegmented("MIDI Tracking", PL_PARAM_PITCH_REFERENCE, t.emerald, cw);
     ```
   - Ensure the 3 labels (`"Target Note"`, `"Relative"`, `"Fixed Root"`) fit comfortably inside the segmented cells without clipping or text overflow at `1140x800` and `760x640` (use concise short labels `"Target"`, `"Relative"`, `"Root"` only if `controlW < 210.0f`).
   - Also keep `DeckVoices` cleanly organized (`Pitch Control & Glide` on the left, `Voice Pool & Stereo Mix` on the right) using `cardContentWidth()` so future features (`WP-81` Diatonic/Chord Harmonizer, `WP-82` Humanize, `WP-84` Sidechain Root + Sidechain Offset) slot in cleanly without structural rework.
2. **100 % Consistent Studio English across EVERY visible string in `hosts/dpf/`:**
   Audit and replace ALL German strings in `PitchLabDpfUI.cpp`, `DpfVizStage.cpp`, `DpfUiStyle.cpp` (zero leftovers like `Latenz`, `Bewahren`, `Entfernen`, `Aus`, `An`, `Stimmen`, `Wasserfall`, `Schliessen`, `Hilfe`, `Klangmotor`, `Zeitbereich`, `Quelle`, `Faktor`, `Kollisionen`, `Alle Bins`, `Aehnlichkeit`, `benoetigt`, `Ueberlappung`, `ziehbar`):
   - **Header:** `"SR %.1f kHz"`, `"Latency %.1f ms"`, `"(eng %.1f + bb %.1f ms)"`, `"SWAP 15 ms"`, `"OUT"`.
   - **Signal Chain (6 cards):**
     - `1. Input & Detect` — `conf %.2f · voiced/unvoiced · %+.1f ct`
     - `2. Beatbox Pre` — toggle `ON` / `OFF`, `"+%.1f ms · active"` / `"0 ms · bypassed"`
     - `3. Pitch & Voices` — `"Factor %.3fx · Glide %d ms"` (uses `"Free"` / `"Sidechain"` / `"MIDI Mono"` / `"MIDI Poly"`)
     - `4. Pitch Engine` — `"Time-domain"` / `"Window %.0f ms"` / `"N=%d · OS %dx"` / `"N=%d · Split %.0f Hz"`
     - `5. Formant` — toggle `ON` / `OFF`, `"Lock %d%% · Depth %d%% · %s"` / `"Bypassed"`
     - `6. Mix & Out` — `"%.1f%% Wet"`, `"%s · Spread %.0f%%"` (uses `"1/N"` / `"1/sqrt(N)"` / `"Auto AGC"` directly from `choiceLabel(PL_PARAM_VOICE_MIX)`)
   - **Quick Bar:**
     - `PITCH MODE` (`Free` | `Sidechain` | `Mono` | `Poly`)
     - `PITCH` / `OFFSET`
     - `PITCH ENGINE`
     - `FORMANT` (`Off` | `Pres.` | `Flat.`)
     - `BEATBOX BYPASS`
     - `DRY/WET`
     - All Quick-Bar `?` tooltips in clean English!
   - **Visualization Stage (`DpfVizStage.cpp`):**
     - Tabs: `Pitch & Piano` | `Spectrum & Formant` | `Waterfall` | `Engine X-Ray` (narrow: `Pitch` | `Spectrum` | `Waterfall` | `X-Ray`)
     - Pitch & Piano: `"6 s History · Clickable keyboard"`, legend `"In 1"`, `"In 2"`, `"Voices"`
     - Spectrum & Formant: `FFT Bins:` (`Off` | `Collisions` | `All Bins`), legend pills (`In`, `Out`, `Src-k64`, `NN-k64`), warning `"Harmonic/bin overlap: f0 %.0f Hz < Main-Lobe %.0f Hz"`, split badge `"Split %.0f Hz (drag)"`, HUD `"%s · Time-domain · Analyzer %d"` / `"%s · Window %.0f ms · Analyzer %d"`
     - Waterfall: `Source:` (`Output` | `Input 1` | `Harm/Perc`), `"FFT unavailable"`, `"GL texture unavailable"`
     - Engine X-Ray: `"Atomic PL_UiState · Lock-free"`, `"Voice Pool (16 Slots)"`, `"Beatbox & Spectrum"`, `"40-Band Live Spectrum"`, `"Protection & MIDI Monitor"`, `"LPC Attack Guard"`, `"Auto AGC Gain"`, `"Peak Limiter (-0.3 dBFS)"`, `"Transient Bypass active"`, `"CC1 Mod Wheel"`, `"Aftertouch (Ch/Poly)"`, `"Pitch Wheel: %+.2f"`, `"CC64 Sustain: ON/OFF"`
   - **Bottom Deck:**
     - Tabs: `Engine` | `Formant & Beatbox` | `Voices & Mix` | `MIDI & Expr` | `Detection`
     - Utility buttons: `? Help: <Tab>` (narrow: `? Help`), `Parameter Matrix (35)` (narrow: `Params (35)`), Collapse chevron button
     - Cards & body copy:
       - `Engine`: `Pitch Engine` (`Context Slot`, `<Motor> Parameters`), `Phase-Lock` (`Off` | `Phase-Lock` | `Region`), English motor descriptions (`Phase Vocoder`, `PSOLA`, `Pitch-Sync FFT`, `WSOLA`, `Multi-Res FFT`), `"Current period: %.1f ms"`, `"Transient Bypass: ready / waiting for tonal input"`, `"Crossfade swap: 15 ms click-free"`
       - `Formant & Beatbox`: `Formant Stage` (`Shared LPC / NN`), `Pre-Stage: Beatbox / Stem Separation` (English description)
       - `Voices & Mix`: `Pitch Control & Glide`, `Voice Pool & Stereo Mix` (`Latency-compensated Dry`)
       - `MIDI & Expr`: `MIDI-In Expression` (`CC1 · PB · AT · Vel`), `MIDI-Out (Audio -> MIDI)`
       - `Detection`: `Pitch Detection (YIN)` (`0 smp audio latency`), `Gating & Tracking` (`12 kHz internal`)
     - Bool segmented labels: `"Off"`, `"On"` (was `"Aus"`, `"An"`).
   - **Help & Parameter Matrix Modals:**
     - `"Help: %s"`, English `tabHelpSummary`, English `paramContextHint`, `"Live Auto"` / `"Live Ctrl"`, `"Close"`
     - `"Parameter Matrix (%d Host Parameters)"`, `"Reset All"`, table headers `ID | Label | Type | Range | Value | Reset`, `"%d choices"`, `"Off / On"`, `"Close"`.
   - Run a final grep over `hosts/dpf/` and `src/core/pl_params.c` for German words (`Latenz|Bewahren|Entfernen|Stimmen|Wasserfall|Schliessen|Hilfe|Klangmotor|Zeitbereich|Quelle|Kollisionen|Aus"|An"|Nativ`) to guarantee **zero** German leftovers!

---

## Step 5 — Self-Verification via Headless Screenshots & Full Test Gate

### Headless Screenshot Workflow (SAFE DISPLAY NUMBERS ONLY!)
> **CRITICAL:** Displays `:99` through `:106` are used by WebRig — **NEVER** touch, start, or kill anything on `:99`..`:106`! Always pick a display strictly **`< 99` or `> 106`** (e.g. `:95` or `:110`), and only kill the exact PIDs you spawned yourself!

1. Start an isolated virtual display:
   ```bash
   Xvfb :95 -screen 0 1440x900x24 &
   XVFB_PID=$!
   ```
2. Launch the freshly built Standalone with VirtualGL EGL (fast thanks to `DpfGlxKeepCurrent.c`!):
   ```bash
   DISPLAY=:95 vglrun -d egl build-dpf/bin/PitchLab &
   APP_PID=$!
   ```
3. Wait ~1.5 s, find the PitchLab window ID via `DISPLAY=:95 xdotool search --name PitchLab`, interact via `DISPLAY=:95 xdotool mousemove ... click 1` / scroll wheel, and capture screenshots with ImageMagick `DISPLAY=:95 import -window <WID> tmp/i3_ui_after/<name>.png`:
   - `01_pitch_expanded.png` — Pitch & Piano + Engine tab (expanded, verify English & tighter Deck height)
   - `02_pitch_collapsed.png` — Bottom Deck collapsed via chevron / active-tab click (verify ~+214 px taller Pitch & Piano stage!)
   - `03_pitch_out_of_range_clip.png` — Feed a voice note (e.g. `E4`) and scroll Piano-Roll away so `E4` is out of the visible range; verify **zero** line/dot clamping at the top or bottom border!
   - `04_spectrum_formant.png` — Spectrum & Formant tab (all English, clean layout)
   - `05_deck_formant.png` — Formant & Beatbox tab (no scrollbar, clean English)
   - `06_deck_voices.png` — Voices & Mix tab (`MIDI Tracking` as 3-cell segmented bar `Target Note | Relative | Fixed Root`, `Root Note`, `Voice Gain`, `Stereo Spread`, no scrollbar!)
   - `07_deck_midi.png` — MIDI & Expr tab (no scrollbar, clean English)
   - `08_deck_detection.png` — Detection tab (`Tuning (A4)`, `YIN Threshold`, `Tracking Smoothing`, no scrollbar!)
   - `09_help_modal.png` & `10_matrix_modal.png` — Modals 100 % English & clean layout
   - `11_min_size_760x640.png` — Minimum window size smoke check (no overlapping text in `MIDI Tracking` segmented bar or header)
4. Cleanly terminate only `$APP_PID` and `$XVFB_PID`.
5. **Visually inspect every captured screenshot** and fix any clipped label, awkward wrap, or leftover German word before finishing.

### Build & Automated Test Gate
1. `make dpf` (CLAP, LV2, VST3, Standalone build cleanly with zero new warnings).
2. `make test-dpf` (ASan/UBSan `DPF1..DPF6` PASS).
3. `cmake --build build-test --parallel` and run:
   ```bash
   ctest --test-dir build-test -R "params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|ab_null|offline_render|instance_render" --output-on-failure
   ```
   (Verify `params_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` all PASS, and audio tests remain bit-identical!)
4. Verify `make` (JUCE build, if configured) still compiles cleanly with the renamed labels in `pl_params.c`.
5. Verify `git -C third_party/DPF status` is clean and `ROADMAP.md` is untouched/unstaged.
6. Local commit on `feat/package-i3-ui-english-ux` (no `git push`, nothing from `tmp/`/`build*/`).
