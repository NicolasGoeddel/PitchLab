# Plan WP-106: Pure Structural Split of DPF UI & Modernized DPF-First Makefile

**Branch:** `feat/package-wp106-dpf-ui-split` (branch off `main` AFTER `WP-105` is merged)
**Dependencies:** `main`, `hosts/dpf/PitchLabDpfUI.cpp` (~5,498L), `hosts/dpf/PitchLabDpfUI.hpp` (~235L), `hosts/dpf/DpfVizStage.cpp`, `hosts/dpf/CMakeLists.txt`, `Makefile`
**Host Parameters:** **0 changes** (`82` unchanged).
**DSP / Core / Audio / Tests:** **ZERO changes** to `src/`, `tests/`, or `docs/PARAMETERS.md`.
**Strict Zero-Behavior-Change Contract:** Pixel-identical layout, identical widget IDs (`##engL`, `##hmA`, etc.), identical keyboard/mouse/scroll/tooltip/modal behavior, identical state persistence. Purely structural UI decomposition + DPF-first `Makefile` cleanup (full JUCE code/submodule removal follows separately in `WP-107`).

---

## 0. Architecture & File Split Plan

All new `.cpp` files simply define member methods of `PitchLabDpfUI` (avoiding any unnecessary wrapper classes or state indirection). A small internal header `hosts/dpf/PitchLabDpfUIInternal.hpp` shares layout constants and file-scope helpers previously in the anonymous namespace of `PitchLabDpfUI.cpp`.

### Target File Layout under `hosts/dpf/`

| File | Responsibility | Approx. Lines |
|---|---|---:|
| `PitchLabDpfUIInternal.hpp` | Internal header (not public): `pldpf::ui_detail` layout constants (`kOuterPad`, `kSectionGap`, `kBandPadX`, `kCardPadX`, `kCardPadY`, `kRowPitch`, `kControlH`; drop unused `kBandPadY`), inline `clampf`/`clampi`, declarations for `stackSlotLabel`, `tabName`, `tabHelpSummary`, `RichHelpText`, `paramHelpText`, `buildParamMeta` | ~80 |
| `PitchLabDpfUI.hpp` | Add `private` method declarations for the 7 deck drawers (`drawDeckEngine`, `drawDeckFormant`, `drawDeckHarmony`, `drawDeckHumanize`, `drawDeckVoices`, `drawDeckMidi`, `drawDeckDetection`) | ~245 |
| `PitchLabDpfUI.cpp` | Lifecycle (`PitchLabDpfUI`, `~PitchLabDpfUI`), plugin/state/window-size bridge, `DpfVizHost` bridge, `isStructural`/`isSwapParam`/`flashSwap`/`setParamValue`/`begin/endParamEdit`, `buildUi()`, DPF callbacks (`onDisplay`, `uiIdle`, `requestThrottledRepaint`, `applyModifiers`, `handleKey`, `onMouse`, `onMotion`, `onScroll`, `onKeyboard`, `onCharacterInput`, `parameterChanged`, `stateChanged`), `createUI()` | ~650 |
| `PitchLabDpfUIControls.cpp` | `isOneOf` (local), `parseNoteNameToMidi` (local), `paramEnabled`, `choiceLabel`, `paramValueText`, `paramContextHint`, `drawParamLabel`, `drawLabeledSlider`, `drawLabeledSegmented`, `drawLabeledCombo`, `drawParamControl`, `drawMotorCombo`, `beginCard`, `endCard`, `cardContentWidth` | ~830 |
| `PitchLabDpfUIChrome.cpp` | `drawHeader()`, `drawChain()` (7-card signal chain), `drawQuickBar()`, `drawDeck()` (tab strip + 10-line `switch (deckTab_)` dispatching to `drawDeck*()`) | ~1,010 |
| `PitchLabDpfUIDeckCore.cpp` | `drawDeckEngine()`, `drawDeckFormant()`, `drawDeckVoices()`, `drawDeckMidi()` | ~340 |
| `PitchLabDpfUIDeckHarmony.cpp` | `drawDeckHarmony()` (Fixed Stack 5 presets + 8-slot V1..V8 bipolar grid, MIDI Chord Detection, Key & Scale, Voicing & Feel + 8-slot Custom Choir) | ~720 |
| `PitchLabDpfUIDeckHumanize.cpp` | `drawDeckHumanize()` (4 presets, 16-voice Swarm Canvas, 6 Vocal Character sliders) | ~290 |
| `PitchLabDpfUIDeckDetection.cpp` | `drawDeckDetection()` (Input 1 / Input 2 sub-tabs, 4 Quick-Presets, Gating & Tracking, Sync Auto/Manual) | ~230 |
| `PitchLabDpfUIPresets.cpp` | Preset actions (`activePresetIndex`, `applyPresetByIndex`, `stepPreset`, `saveActivePreset`, `openPresetsModal`, etc.) + `drawPresetsModal()` | ~550 |
| `PitchLabDpfUIHelp.cpp` | `stackSlotLabel`, `tabName`, `tabHelpSummary`, `paramHelpText` (all 82 params), `buildParamMeta`, `drawHelpModal()`, `drawMatrixModal()` | ~870 |

---

## 1. Exact Implementation Rules

1. **Zero behavioral or visual changes:**
   - Do NOT rename any ImGui window/child/widget IDs (`##engL`, `##hmA`, `##humA`, etc.).
   - Do NOT reorder draw calls or change any padding, colors, fonts, slider curves, or tooltips.
   - Remove the one verified unused constant `kBandPadY` (L46).
2. **`hosts/dpf/CMakeLists.txt` (`FILES_UI`, lines 47–52):**
   Add the 8 new `.cpp` files to `dpf_add_plugin(PitchLab ... FILES_UI ...)`:
   ```cmake
       FILES_UI
           PitchLabDpfUI.cpp
           PitchLabDpfUIControls.cpp
           PitchLabDpfUIChrome.cpp
           PitchLabDpfUIDeckCore.cpp
           PitchLabDpfUIDeckHarmony.cpp
           PitchLabDpfUIDeckHumanize.cpp
           PitchLabDpfUIDeckDetection.cpp
           PitchLabDpfUIPresets.cpp
           PitchLabDpfUIHelp.cpp
           DpfPresets.cpp
           DpfUiStyle.cpp
           DpfVizStage.cpp
   ```
3. **Header hygiene & zero ODR violations:**
   - Every shared helper declared in `PitchLabDpfUIInternal.hpp` is either `inline` (`clampf`, `clampi`, `constexpr` layout constants) or defined once in `PitchLabDpfUIHelp.cpp` (`stackSlotLabel`, `tabName`, `tabHelpSummary`, `paramHelpText`, `buildParamMeta`).
   - Single-caller helpers (`isOneOf`, `parseNoteNameToMidi`) remain in anonymous namespace inside `PitchLabDpfUIControls.cpp`.
   - Include only the headers each `.cpp` actually needs (keep `PitchLabDpfUI.hpp` minimal).

4. **Clean up 3 pre-existing `-Wunused` warnings in `hosts/dpf/DpfVizStage.cpp`:**
   - Remove or mark unused the 3 unused variables/helpers reported during `make dpf` so the entire DPF UI build compiles with **0 warnings**.

---

## 2. Modernize `Makefile` (DPF + `NN ?= 1` as Default, Drop Legacy JUCE Targets)

User decision (2026-12-13): JUCE is no longer used and will be removed completely in `WP-107`. PitchLab is now built exclusively as DPF with Neural Formant Mapping enabled by default (`NN ?= 1`), with `NN=0` as an explicit opt-out.

Update the root `Makefile` cleanly:
1. **Default options:**
   - `NN ?= 1` (maps to `-DPL_ENABLE_FORMANT_NN=$(NN)`; users can opt out via `make NN=0`, `make install NN=0`, `make test NN=0`).
   - `BUILD_TYPE ?= Release`
   - `DPF_BUILD_DIR ?= build-dpf`, `DPF_TEST_DIR ?= build-dpf-test`, `CORE_TEST_DIR ?= build-core`
   - Remove all legacy JUCE variables and targets (`JUCE_PATH`, `BUILD_DIR`, `DEBUG_DIR`, `TEST_DIR`, `VST3_ART`/`LV2_ART`/`BIN_ART` JUCE paths, `buildnn`, `installnn`, `testnn`, `_check_artefacts`).
2. **Primary targets (all DPF + Core, `-DPL_WITH_JUCE=OFF`):**
   - `make` / `make build` (default goal): configures & builds DPF (`CLAP`, `LV2`, `VST3`, `Standalone`) into `$(DPF_BUILD_DIR)` with `-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=$(NN)`.
   - `make debug`: recursive `$(MAKE) build BUILD_TYPE=Debug DPF_BUILD_DIR=build-dpf-debug`.
   - `make install`: depends on `build`; installs `PitchLab.clap`, `PitchLab.vst3`, `PitchLab.lv2`, and standalone binary (`PitchLab` into `$(DESTDIR)$(INSTALL_BIN)/PitchLab` — remove any stale `PitchLab-dpf` if desired or document the binary name clearly in `make help`).
   - `make uninstall`: cleanly removes the installed CLAP, VST3, LV2, and Standalone artifacts.
   - `make test`: configures & builds Core + DPF tests (`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_BUILD_TESTS=ON -DPL_ENABLE_FORMANT_NN=$(NN)`) and runs `ctest --test-dir "$(CORE_TEST_DIR)" -L core --output-on-failure` (plus DPF tests).
   - `make test-dpf`: keeps the existing ASan/UBSan DPF test run (`dpf_adapter`, `dpf_presets`, `dpf_viz` — run all 3 via `-R "^(dpf_adapter|dpf_presets|dpf_viz)$$"`, honoring `NN=$(NN)`).
   - `make clean` / `make distclean`: cleans `$(DPF_BUILD_DIR)`, `build-dpf-debug`, `$(DPF_TEST_DIR)`, `$(CORE_TEST_DIR)` — **NEVER touches `build-dg/`** (contains VocalSet/ML data)!
   - Keep `dpf` -> `build` and `install-dpf` -> `install` as thin `.PHONY` aliases (so existing scripts/habits keep working) and update `make help` to reflect the clean DPF-first layout and `NN=0` opt-out.

---

## 3. Verification Gate (Definition of Done)

1. **DPF Release Build (default `NN=1` AND opt-out `NN=0`):**
   - `make` (`NN=1`) builds CLAP, LV2, VST3, Standalone with **0 compiler warnings** and **0 linker errors**.
   - `make NN=0 DPF_BUILD_DIR=build-dpf-nonn` (or clean dry check) builds with **0 warnings** (remove temp dir afterward or build into `tmp/wp106_nonn`).
   - `make install DESTDIR=tmp/wp106_stage` and `make uninstall DESTDIR=tmp/wp106_stage` install and cleanly remove all 4 artifacts (CLAP, VST3, LV2, Standalone).
2. **Core & DPF Test Suites:**
   - `make test` -> **PASS** (100 % green Core + DPF tests).
   - `make test-dpf` under ASan/UBSan -> `dpf_adapter`, `dpf_presets`, `dpf_viz` **3/3 PASS**.
3. **Visual / Smoke Verification (Headless Xvfb on an unused display, NEVER `:99..:106`):**
   - Launch `build-dpf/bin/PitchLab` briefly on a fresh Xvfb display (e.g. `:95`, saved to `tmp/wp106_ui/`) at `1140×800` and `760×640` to verify clean startup, rendering, and exit with 0 crashes/errors (if Xvfb is available in environment).
4. **Core Untouched:**
   - `git diff -- src/ tests/ docs/PARAMETERS.md` MUST be empty.
