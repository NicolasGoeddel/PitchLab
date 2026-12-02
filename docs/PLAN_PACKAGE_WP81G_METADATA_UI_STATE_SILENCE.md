# Implementation Plan — Package WP-81g: Metadata Cleanup, UI State Persistence & Silent Formant Fade-Out

- **Base branch:** `main` (at `ce9f2b4` + plan commit). Create feature branch `feat/package-wp81g-ui-polish`.
- **Scope:** Three small, strictly scoped host/UI polish items with **zero** DSP or parameter-contract changes (`PL_PARAM_COUNT` stays `51`, `tests/baseline/*` MUST remain untouched, all audio goldens remain bit-identical).
- **Hard constraints (`AGENTS.md`):**
  - Do NOT modify `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/` (this is purely metadata + DPF plugin state + DPF UI!).
  - Do NOT touch `third_party/DPF/`, `datasets/`, or `tests/baseline/*`.
  - No `git push`.
  - **CRITICAL (Xvfb displays):** For any UI verification screenshots, NEVER use displays `:99..:106` (those belong to the user's running WebRig DAW). Always use a safe display `< 99` or `> 106` (e.g. `:95`).

---

## Item 1 — Clean Up Plugin Metadata (Author, License, Homepage, Bundle/URI)

1. **`hosts/dpf/PitchLabDpfPlugin.hpp`:**
   - `getMaker()` -> `"Nicolas Göddel"` (replacing `"Zoo"`).
   - `getLicense()` -> `"AGPL-3.0-or-later"` (replacing `"proprietary"`).
   - Add `getHomePage()` -> `"https://goeddel.net/plugins/pitchlab"` (or define `#define DISTRHO_PLUGIN_HOMEPAGE "https://goeddel.net/plugins/pitchlab"` in `hosts/dpf/DistrhoPluginInfo.h` — check that LV2 TTL / CLAP / VST3 metadata picks it up cleanly).
2. **`CMakeLists.txt` (JUCE plugin target around lines 453-470):**
   - `COMPANY_NAME` -> `"Nicolas Göddel"` (replacing `"Zoo"`).
   - `BUNDLE_ID` -> `net.goeddel.pitchlab` (replacing `org.zoo.pitchlab`, matching `DISTRHO_PLUGIN_CLAP_ID`).
   - `LV2URI` -> `"https://goeddel.net/plugins/pitchlab"` (replacing `"https://zoo.org/plugins/pitchlab"`, matching `DISTRHO_PLUGIN_URI`).
3. Keep `PLUGIN_MANUFACTURER_CODE` (`Plab`), `PLUGIN_CODE` (`PitL`), `DISTRHO_PLUGIN_BRAND` (`"PitchLab"`), `DISTRHO_PLUGIN_URI`, and `DISTRHO_PLUGIN_CLAP_ID` unchanged so existing DPF/Carla sessions remain 100 % compatible.
4. Check `tests/dpf_adapter_test.cpp` (and any other test) to verify whether any assertion checks maker/license/state count and update/extend cleanly.

---

## Item 2 — Persist UI Window Size, Active Tabs & Deck Collapse in DPF Plugin State

### 2.1 Plugin state keys (`hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`)
Expand DPF state count from `2` to `7` (`Plugin(PL_PARAM_COUNT, 0, 7)`), keeping existing indices `0` (`phaseLockMode`) and `1` (`schemaVersion`) unchanged and appending:

| Index | Key | Default | Valid Range / Parsing | Storage (atomic in `PitchLabDpfPlugin`) |
|---|---|---|---|---|
| 2 | `uiWidth` | `"1140"` | int clamped `760..3840` | `std::atomic<int> uiWidth_{1140}` |
| 3 | `uiHeight` | `"800"` | int clamped `640..2160` | `std::atomic<int> uiHeight_{800}` |
| 4 | `uiStageTab` | `"1"` (matching `DpfVizStage::TabSpectrum`) | int clamped `0..3` | `std::atomic<int> uiStageTab_{1}` |
| 5 | `uiDeckTab` | `"0"` (`DeckEngine`) | int clamped `0..5` | `std::atomic<int> uiDeckTab_{0}` |
| 6 | `uiDeckCollapsed` | `"0"` (expanded) | `0` or `1` | `std::atomic<int> uiDeckCollapsed_{0}` |

- All five keys have `state.hints = kStateIsHostReadable;` (and `kStateIsOnlyForUI`? Wait — check DPF's `StateHints` in `third_party/DPF/distrho/DistrhoPlugin.hpp`! We want the host/Carla/DAW to **save and restore** these states with the session/preset AND deliver them to the UI via `stateChanged()` when the UI opens, while NOT marking them audio-thread-only or omitting them from host state save!).
- `getState(key)` returns the current atomic value formatted as decimal string (`std::snprintf`).
- `setState(key, value)` parses with `std::atoi`, clamps strictly to the valid range, and stores to the atomic (no audio-thread disruption, no `requestServiceWake()` needed for UI-only state!).
- Expose lightweight const getters on `PitchLabDpfPlugin` (e.g. `uiSavedWidth()`, `uiSavedHeight()`, `uiSavedStageTab()`, `uiSavedDeckTab()`, `uiSavedDeckCollapsed()`) so `PitchLabDpfUI` can ALSO read the saved state immediately in its constructor when direct access (`getPluginInstancePointer()`) is available (useful when reopening an editor window in LV2/CLAP/VST3/Standalone!).

### 2.2 UI restore & save (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)
- Track last-reported state values in `PitchLabDpfUI` (`savedW_`, `savedH_`, `savedStageTab_`, `savedDeckTab_`, `savedDeckCollapsed_`) plus a guard `bool applyingHostState_ = false;` to prevent feedback loops (`stateChanged -> setSize -> onResize -> setState`).
- **Restore path 1 (constructor, direct access):** If `plugin != nullptr`, read saved `uiWidth`, `uiHeight`, `uiStageTab`, `uiDeckTab`, `uiDeckCollapsed`, apply `vizStage_.setTab(...)`, `deckTab_`, `deckCollapsed_`, and if `(w != getWidth() || h != getHeight())` call `setSize(w, h)` safely (guarded by `applyingHostState_ = true`).
- **Restore path 2 (`stateChanged(key, value)`):** Parse and clamp each of the 5 keys, update `vizStage_.setTab(...)`, `deckTab_`, `deckCollapsed_`, and for `uiWidth`/`uiHeight` apply `setSize(pendingW, pendingH)` (guarded by `applyingHostState_ = true`; note that `uiWidth` and `uiHeight` arrive as two consecutive callbacks, so updating `savedW_`/`savedH_` and calling `setSize(savedW_, savedH_)` when either changes works cleanly without flicker).
- **Save path:**
  - When window size changes (`onResize(const ResizeEvent& ev)` override — check DPF's exact `UI::onResize` signature in `third_party/DPF/distrho/DistrhoUI.hpp` and be sure to call `UI::onResize(ev)` / keep ImGui display size updated!):
    - If `!applyingHostState_` and clamped `(w, h)` differs from `(savedW_, savedH_)`: call `setState("uiWidth", ...)` and `setState("uiHeight", ...)`.
    - Throttle or send only when `(w, h)` actually changed (avoid redundant calls when size is unchanged).
  - After rendering each frame (or right where `vizStage_.tab()`, `deckTab_`, `deckCollapsed_` change): if any of the 3 differs from `savedStageTab_`, `savedDeckTab_`, `savedDeckCollapsed_` and `!applyingHostState_`, update `saved*` and call `setState(...)` for only the changed key(s).
- **Safety:** Never call `setState()` with uninitialized `0x0` dimensions (always clamp to `>= 760 x 640`). Verify resizing works smoothly in Standalone / Xvfb with zero resize loops or oscillation!

---

## Item 3 — Fade Out `Src-k64` & `NN-k64` Formant Curves in Silence / Unvoiced Audio

In `hosts/dpf/DpfVizStage.cpp` inside `DpfVizStage::computeSpectra(DpfVizHost& host, const PL_UiState& ui)`:
- Currently, when no pitched voice is active (`!ui.voiced`), `pl_lpc_shared` still returns the last frozen voiced reflection coefficients (`nk == 64`), and `DpfVizStage.cpp:448-470` calibrates them continuously against the live background-noise input spectrum (`specInDb_`), making the frozen vowel shape float vertically up and down during silence!
- **Fix:**
  - Pass/use `ui` (already a parameter of `computeSpectra(DpfVizHost& host, const PL_UiState& ui)` — currently unnamed!) to check whether an active voiced signal is present:
    ```cpp
    const bool voiceActive = (ui.voiced != 0) && (ui.f0 > 0.0f);
    ```
  - Only run `tel->getFormantDiag(...)` and set `envValid = true` when `voiceActive` is true (and `fmode != 0 && (showSrcK_ || showNnK_)`).
  - When `!voiceActive` (silence or unvoiced noise/breath):
    - `envValid` stays `false`, so the existing block at lines 502-509 smoothly decays both `envSrcSm_` and `envNnSm_` down to `kDbMin` (`-90 dB`, invisible at the bottom edge)!
    - Once all bins of `envSrcSm_` (or `envNnSm_`) reach near `kDbMin` (e.g. `<= kDbMin + 0.5f`), avoid drawing a flat line along the bottom border (or let them sit cleanly at floor like `In`/`Out` — check `drawSpectrum()` so no stray ghost line sits visibly when decayed!).
  - When `voiceActive` becomes true again: both curves smoothly rise/update to the new vowel shape without any frozen stale shape floating during pauses!

---

## Verification & Gates

1. **DPF adapter tests (`tests/dpf_adapter_test.cpp`):**
   - Add **DPF12 (Metadata & UI State Roundtrip)**:
     - Verify `getMaker()` is `"Nicolas Göddel"`, `getLicense()` is `"AGPL-3.0-or-later"`, `getHomePage()` is `"https://goeddel.net/plugins/pitchlab"`.
     - Verify `initState` enumerates all 7 keys (`phaseLockMode`, `schemaVersion`, `uiWidth`, `uiHeight`, `uiStageTab`, `uiDeckTab`, `uiDeckCollapsed`) with valid defaults.
     - Verify `setState` / `getState` roundtrip and clamping for out-of-range values (e.g. `uiWidth = 100 -> 760`, `uiWidth = 9999 -> 3840`, `uiHeight = 50 -> 640`, `uiStageTab = 99 -> 3`, `uiDeckTab = -5 -> 0`, `uiDeckCollapsed = 1 -> 1`).
2. **Mandatory builds & tests:**
   - `make dpf` (Release — verify LV2 `PitchLab.ttl` contains `"Nicolas Göddel"` and NO `"Zoo"`!).
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF12`, 0 RT-guard violations).
   - `make` (JUCE Release).
   - Mandatory `ctest` block (`params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `chord_detect`, `harmony_test`, `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `dpf_adapter`).
   - Verify `git diff tests/baseline/` is **completely empty** and `git diff src/` is **completely empty** (zero core/DSP edits!).
3. **UI verification screenshots (safe Xvfb display e.g. `:95`, NEVER `:99..:106`!)** saved to `tmp/wp81g_after/`:
   - `01_spectrum_silence_faded.png`: `Formant = Preserve`, `Formant Model = Default`, silence input -> `Src-k64` and `NN-k64` cleanly faded out (no floating curves).
   - `02_spectrum_voiced_active.png`: voiced input -> `Src-k64` and `NN-k64` visible and active.
   - `03_resized_collapsed_state.png`: resized window (e.g. `920x700`) with collapsed deck -> clean layout, zero overlap/oscillation.
4. **Docs & commit:**
   - Update `docs/STATUS.md` and `ROADMAP.md` (`WP-81g ✅️` / polish note).
   - Commit locally on `feat/package-wp81g-ui-polish` (**NO `git push`**).
   - Report test counts, LV2 TTL maker/license check, screenshot paths, and confirmation that `tests/baseline/` and `src/` are untouched.
