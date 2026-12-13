# Plan WP-107: Complete JUCE Removal (Pure DPF + C11 Core Repository)

**Branch:** `feat/package-wp107-remove-juce` (branch off `main`, post-`WP-106`)
**Dependencies:** `main` (`aaecdff`), `.gitmodules`, `CMakeLists.txt`, `Makefile`, `tests/CMakeLists.txt`, `tests/ui_param_coverage.py`, `scripts/ci.sh`, `tools/build_datasets.sh`, `ml/src/pitchlab_ml/train_formant_dir.py`, `THIRD_PARTY.md`, `AGENTS.md`, `README.md`
**Host Parameters:** **0 changes** (`82` unchanged; `src/core/pl_params.c`, `docs/PARAMETERS.md` generated table, and `tests/baseline/*` MUST remain 100 % untouched).
**DSP / Core Audio Behavior:** **ZERO changes** to `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, or `hosts/dpf/` runtime behavior.
**License:** **Do NOT modify `LICENSE`.** (Only update the component inventory in `THIRD_PARTY.md`.)

---

## 0. Goal & Scope

PitchLab has migrated completely to the C11 core + DPF (`CLAP` / `LV2` / `VST3` / `Standalone`) + Dear ImGui UI. JUCE 8.0.12 is unmaintained and no longer built by `Makefile` (WP-106). WP-107 cleanly removes all JUCE code, submodule, CMake options, JUCE-only tests/scripts, and outdated build documentation, and migrates `tests/ui_param_coverage.py` to validate the live DPF UI (`82/82` parameters).

---

## 1. Remove JUCE Submodule & JUCE-Only Source / Test / Script Files

### 1.1 Submodule Removal (`third_party/JUCE` & `.gitmodules`)
Run the clean git submodule removal sequence:
```sh
git submodule deinit -f third_party/JUCE
git rm -f third_party/JUCE
rm -rf .git/modules/third_party/JUCE
```
Verify `.gitmodules` contains only `third_party/Spatial_Audio_Framework`, `third_party/DPF`, and `third_party/imgui`.

### 1.2 Delete Legacy JUCE Adapter & GUI Sources
Remove with `git rm`:
- `src/PluginProcessor.h`
- `src/PluginProcessor.cpp`
- `src/gui/PluginEditor.h`
- `src/gui/PluginEditor.cpp`
- `src/gui/SpectrumAnalyzer.h`
- `src/gui/SpectrumAnalyzer.cpp`
*(Ensure empty `src/gui/` directory is removed.)*

### 1.3 Delete Legacy JUCE-Only Tests, Fixtures & Scripts
Remove with `git rm`:
- `tests/vst3_param_probe.cpp`
- `tests/state_host_test.cpp`
- `tests/data/legacy_apvts_schema3.xml`
- `tests/data/legacy_schema1.xml`
- `tests/data/legacy_schema2.xml`
  *(Verified: these 3 XML fixtures were ONLY used by `tests/state_host_test.cpp`. DPF state/preset persistence is covered by `dpf_adapter`, `dpf_presets`, and `state_test.c`.)*
- `scripts/patch_lv2_units.py`
  *(Verified: JUCE-8 LV2 wrapper workaround only. DPF sets `parameter.unit` natively in `hosts/dpf/PitchLabDpfPlugin.cpp:240`.)*

---

## 2. Build System & CI Cleanup

### 2.1 Root `CMakeLists.txt`
1. **Remove JUCE options & blocks:**
   - Remove `option(PL_WITH_JUCE ...)` (L29–32), `set(PL_FORMATS ...)` (L53–56), `set(JUCE_PATH ...)` (L152–155), `if(PL_WITH_JUCE) add_subdirectory("${JUCE_PATH}" ...) endif()` (L167–169), and the entire `if(PL_WITH_JUCE AND PL_FORMATS) ... juce_add_plugin(...) ... endif()` block (L453–543).
2. **Make `PL_WITH_DPF` default `ON`:**
   - Change `option(PL_WITH_DPF "DPF-Adapter bauen (CLAP/LV2/VST3/Standalone)" ON)` (L37), so plain `cmake -S . -B build && cmake --build build` builds the PitchLab plugin out of the box, while pure C11 core builds explicitly pass `-DPL_WITH_DPF=OFF`.
3. **Keep `find_program(PL_PYTHON3 ...)`** (L160) — required for `ui_param_coverage`, `core_include_hygiene`, and `parameters_doc_up_to_date`. Clean up stale JUCE comments throughout `CMakeLists.txt` (L25–26, L59, L157–159, L191, L252, L275, L366, L384–386, L413, L422).

### 2.2 `Makefile`
- Remove `-DPL_WITH_JUCE=OFF` from `build` (L69), `test` (L86), and `test-dpf` (L176) to avoid CMake "unused manually-specified variable" warnings.
- Update header comment (L4–5) and `help` banner (L208) to remove the "(JUCE wird in WP-107 komplett entfernt)" note.

### 2.3 `tests/CMakeLists.txt`
- Remove `pl_vst3_param_probe` / `vst3_param_probe` block (L503–552).
- Remove `pl_state_host_test` / `state_host` block including its `pl_add_skipped_test(state_host ...)` branch (L886–946).
- Keep `ui_param_coverage`, `core_include_hygiene`, `parameters_doc_up_to_date`, and the `if(PL_WITH_DPF)` DPF tests (`dpf_adapter`, `dpf_presets`, `dpf_viz`).
- Clean up stale `PL_WITH_JUCE` comments (L413–427, L1553, L1558).

### 2.4 `scripts/ci.sh`
Replace all `-DPL_WITH_JUCE=OFF` / `ON` invocations with clean Core + DPF steps:
- **Step 1 (`step_core`, L181–188):** Pure C11 Core build without DPF/OpenGL:
  `-DCMAKE_BUILD_TYPE=Release -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON` + `ctest -L core`.
- **Step 2 (`step_full`, L190–202):** Full DPF plugin + tests build:
  `-DCMAKE_BUILD_TYPE=Release -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON -DPL_BUILD_TESTS=ON` + `ctest -L core` (includes `dpf_adapter`, `dpf_presets`, `dpf_viz`, `formant_nn`) + optional `ctest -L ref`.
- **Step 3a (`step_asan`, L213–229):** Pure Core ASan/UBSan (`-DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON -DPL_BUILD_AB_NULL_TEST=ON -DPL_RT_CHECK=OFF ...`).
- **Step 3b (`step_tsan`, L231–252):** Pure Core TSan (`-DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON -DPL_BUILD_AB_NULL_TEST=ON -DPL_RT_CHECK=OFF ...`, `PL_RACE_STRESS=1`).
- **Step 4 (`step_slow`, L259–298):** `engine_stability` (`-DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON -DPL_BUILD_AB_NULL_TEST=OFF -DPL_ENABLE_ENGINE_STABILITY_TEST=ON`).
- Update header/usage comments and step banners to reflect `PL_WITH_DPF=OFF` / `ON` instead of `PL_WITH_JUCE`.

### 2.5 Offline ML / Dataset Scripts
- `tools/build_datasets.sh` (L33–34, L64, L139, L141): replace `-DPL_WITH_JUCE=OFF` with `-DPL_WITH_DPF=OFF` and update comments.
- `ml/src/pitchlab_ml/train_formant_dir.py` (L83): replace `"-DPL_WITH_JUCE=OFF"` with `"-DPL_WITH_DPF=OFF"`.

---

## 3. Migrate `tests/ui_param_coverage.py` from JUCE Editor to DPF UI

**CRITICAL CONTRACT:** `scripts/gen_parameters_doc.py` imports `tests/ui_param_coverage.py` directly and relies on:
- `MARK_BEGIN`, `MARK_END`
- `_extract_array_body`, `find_matching`, `_strip_comments`
- `parse_choice_arrays`, `parse_code_params`
**Keep ALL of these symbols and their exact signatures/return formats 100 % compatible!** (Verify via `python3 scripts/gen_parameters_doc.py --check` / `ctest -R parameters_doc_up_to_date`.)

### Exact DPF UI Scanning Design (82/82 Parameters)
1. **Extract enum symbol per parameter from `src/core/pl_params.c`:**
   - Extend each parsed dict in `parse_code_params()` with `"enum": "PL_PARAM_..."` (extracted from `[PL_PARAM_FOO] = { "foo", ... }` in `kParams`), while preserving all existing keys (`id`, `type`, `min`, `max`, `step`, `def`, `automatable`, `choices`, etc.).
2. **Replace `EDITOR = src/gui/PluginEditor.cpp` with the 6 DPF UI rendering files:**
   ```python
   DPF_UI_DIR = os.path.join(ROOT, "hosts", "dpf")
   DPF_UI_FILES = [
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIControls.cpp"),
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIChrome.cpp"),
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckCore.cpp"),
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckHarmony.cpp"),
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckHumanize.cpp"),
       os.path.join(DPF_UI_DIR, "PitchLabDpfUIDeckDetection.cpp"),
   ]
   ```
   *(Do NOT scan `PitchLabDpfUIHelp.cpp` or `PitchLabDpfUIPresets.cpp` for active control bindings.)*
3. **Recognize the 3 real DPF UI control-binding patterns (after `_strip_comments`):**
   - **Pattern A (66 params):** Direct calls to widget drawers passing a `PL_PARAM_*` symbol:
     - `drawParamControl(\s*PL_PARAM_\w+`
     - `drawLabeledSlider([^;]*,\s*PL_PARAM_\w+`
     - `drawLabeledSegmented([^;]*,\s*PL_PARAM_\w+`
     - `drawLabeledCombo([^;]*,\s*PL_PARAM_\w+`
   - **Pattern B (8 params — `PL_PARAM_HARMONY_SLOT_1`..`8`):** Static parameter-ID tables such as `kSlotParams[...] = { PL_PARAM_..., ... }` used in a UI control call (e.g. `setParamValue(kSlotParams[...])` / `ImGui::Combo`).
   - **Pattern C (8 params — `PL_PARAM_STACK_SLOT_1`..`8`):** Indexed contiguous-enum loops of the form `PL_PARAM_<PREFIX>_1 + <idx>` where `<idx>` ranges `0 .. <COUNT>-1` (resolve `PL_STACK_MAX_SLOTS` from `src/core/pl_params.h`, verifying all 8 consecutive enum entries exist in `kParams`).
   - Map every discovered `PL_PARAM_*` back to its canonical string `id` via `enum_to_id`, and check complete 1:1 coverage (`82/82` bound, `0` unknown symbols).
4. **Choice-order / count verification for DPF:**
   - DPF widgets read choices directly from `pl_params_at(index)->choices` / `d->nChoices` (canonical by construction, verified by checking `drawLabeledCombo`/`drawLabeledSegmented`/`drawParamControl` read `d->choices`).
   - Whenever `drawLabeledSegmented(..., PL_PARAM_X, ..., arrName, N)` passes a custom compact-label array (`shortRef`, `shortUnison`, etc.) or `qbFormant` in `PitchLabDpfUIChrome.cpp` maps directly to `PL_PARAM_FORMANT_MODE`, verify that the array length matches `len(param["choices"])`!
5. **Keep all existing `Code <-> docs/PARAMETERS.md` checks** (range, step, default, automatable, choice order, bidirectional completeness) 100 % intact.

---

## 4. Documentation Updates

1. **`THIRD_PARTY.md`:**
   - Remove the `JUCE 8.0.12` table row (L12) and Section `## 4. JUCE-AGPL-Hinweis` (L67–73).
   - Add table rows for **DPF (DISTRHO Plugin Framework)** (`ISC`, `third_party/DPF`) and **Dear ImGui** (`MIT`, `third_party/imgui`).
   - Keep `LICENSE` reference accurate without altering `LICENSE` itself.
2. **`AGENTS.md`:**
   - Update line 4 ("DPF-basiertes Echtzeit-Pitch-Shift-Plugin"), Build section (L79–133: `make`, `make debug`, `make test`, `make test-dpf`, `make install`, `NN=0`, `PL_WITH_DPF=OFF` for pure Core, `DPF_PATH`/`IMGUI_PATH`, 4 DPF artifacts CLAP/LV2/VST3/Standalone), Schichtregeln (`hosts/dpf`), and Verboten ("Keine Host-/DPF-Abhängigkeiten in Core-Modulen").
3. **`README.md`:**
   - Update build, install, test, CI, and plugin-validation sections to the pure DPF + Core workflow (`make`, `make debug`, `make test`, `make test-dpf`, `make install`, `NN=0`, `build-dpf/bin/{PitchLab.clap,PitchLab.vst3,PitchLab.lv2,PitchLab}`, `PL_WITH_DPF`, `PL_DPF_FORMATS`); remove obsolete JUCE build paths (`build/pitchlab_artefacts/Release/`, `JUCE_PATH`, `PL_WITH_JUCE`, `PL_FORMATS`, "Kein CLAP in v1").
4. **`docs/SIGNAL_PATHS.md` (L23) & `tests/core_include_hygiene.py` (L12):**
   - Update `PluginProcessor.cpp` reference to `hosts/dpf/PitchLabDpfPlugin.cpp` and clean up `PL_WITH_JUCE` docstring comment.

---

## 5. Verification Gate (Definition of Done)

1. **Zero JUCE build remnants:**
   - `third_party/JUCE`, `src/PluginProcessor.*`, `src/gui/`, `tests/vst3_param_probe.cpp`, `tests/state_host_test.cpp`, `tests/data/`, and `scripts/patch_lv2_units.py` are completely removed.
   - `git submodule status` shows ONLY `Spatial_Audio_Framework`, `DPF`, and `imgui`.
   - `grep -rn "PL_WITH_JUCE\|JUCE_PATH\|juce_add_plugin\|PluginProcessor\|PluginEditor" CMakeLists.txt Makefile tests/CMakeLists.txt scripts/ci.sh tools/ ml/` returns **0 matches**.
2. **Pure Core Build (without DPF/OpenGL):**
   - `cmake -S . -B tmp/wp107_core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON && cmake --build tmp/wp107_core --parallel && ctest --test-dir tmp/wp107_core -L core --output-on-failure` -> **0 warnings, 100 % PASS** (all Core tests green, no `state_host` skip).
3. **Full DPF Build & Tests (via `Makefile`):**
   - `make` (`NN=1`) and `make NN=0 DPF_BUILD_DIR=tmp/wp107_nonn` -> **0 warnings** from project sources, all 4 artifacts (CLAP, LV2, VST3, Standalone) built.
   - `make test` -> **100 % PASS** (Core + DPF tests, including `ui_param_coverage` **82/82 PASS**, `parameters_doc_up_to_date` PASS, `core_include_hygiene` PASS).
   - `make test-dpf` -> `dpf_adapter`, `dpf_presets`, `dpf_viz` **3/3 PASS** under ASan/UBSan.
   - `python3 scripts/gen_parameters_doc.py --check` (or `ctest -R parameters_doc_up_to_date`) -> **PASS** (proves `ui_param_coverage.py` exports stayed compatible).
4. **CI Script Smoke Check:**
   - `./scripts/ci.sh --fast` -> **PASS** (cleanly runs Step 1 with `-DPL_WITH_DPF=OFF` and 0 JUCE references; clean up `build-ci-core` afterward or note its result).
5. **No unintended edits:**
   - `git diff -- src/core/ src/dsp/ src/analysis/ src/midi/ tests/baseline/ LICENSE` MUST be empty.
   - Clean up temporary build dirs `tmp/wp107_*` (or leave in gitignored `tmp/`).
