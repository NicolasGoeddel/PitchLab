# Implementation Plan — WP-94: DPF Preset System (JSON Storage, Header Bar, Modal & Factory Presets)

- **Base branch:** `main` (current `HEAD` + this plan commit). Create feature branch `feat/wp94-dpf-presets`.
- **Scope:** DPF adapter & UI (`hosts/dpf/`), DPF tests (`tests/dpf_adapter_test.cpp`, `tests/dpf_presets_test.cpp`, `tests/CMakeLists.txt`), and docs (`docs/STATUS.md`, `ROADMAP.md`).
- **Hard constraints (`AGENTS.md` & `OPEN_TOPICS.md`):**
  - **Ignore JUCE completely** (do NOT modify `src/PluginProcessor.*`, `src/gui/*`, or `CMakeLists.txt` JUCE targets — JUCE removal is tracked separately).
  - **Zero changes** to `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`, `third_party/`, `datasets/`, or `tests/baseline/*`.
  - **Audio-thread RT rules:** Preset disk I/O, JSON serialization/parsing, directory scanning, and `activePreset` string handling MUST NEVER run in `run()` or `serviceLoop()`! Keep all preset file I/O strictly on the UI/message thread (and test helpers).
  - **Host-parameter contract:** `PL_PARAM_COUNT` stays `59`. Do not add, remove, or reorder parameters.
  - **CRITICAL (Xvfb displays):** For any UI verification screenshots, NEVER use displays `:99..:106` (reserved for WebRig DAW). Always use a safe display `< 99` or `> 106` (e.g. `:95`).
  - **Do not commit** anything from `tmp/` or `build*/`. No `git push`.

---

## 1. Overview & User-Approved Behavior

PitchLab's DPF UI gets a full JSON-backed preset manager with:
1. **Header bar preset strip** positioned immediately left of the `SR` and `LATENCY` telemetry tiles (and left of the transient `SWAP 15 ms` badge):
   `[ < ] [ Preset Name • ] [ > ] [ Save ] [ + ]`
   - Clicking the preset name opens the **Presets Modal** (same visual style as Help and Parameter Matrix).
   - `<` / `>` step backward/forward through the alphabetically sorted preset list (case-insensitive, wrapping around). **If unsaved changes exist, switch immediately without confirmation.**
   - A small dot (`•`) beside the preset name indicates that current parameters or `phaseLockMode` differ from the active preset on disk.
   - `Save` overwrites the currently active preset `.json` and clears the dot. **When no preset is selected (`activePreset` is empty), `Save` is disabled / greyed out; only `+` is active.**
   - `+` opens the Presets Modal directly into **Create New Preset** mode using the current live parameters + `phaseLockMode`.
2. **Presets Modal (two-column layout):**
   - **Left column:** Case-insensitive alphabetically sorted list of all `.json` presets in the preset directory.
     - Single click selects a preset in the modal (updates the right-column Info Box; does not activate it yet).
     - Double click activates the selected preset immediately (no unsaved-changes confirmation) and closes the modal.
   - **Right column:**
     - **Info Box** for the selected preset:
       - Preset name + metadata (`Last Modified`, `Latency` in ms + samples + sample rate)
       - Exact 8 summary values:
         1. `Pitch Mode` (`pitchSource` choice label)
         2. `Offset` (`pitchSemitones`, formatted in semitones e.g. `+0.00 st` / `+24.00 st` regardless of mode)
         3. `Pitch Engine` (`engineMotor` choice label)
         4. `Formant` (`formantMode` choice label)
         5. `Beatbox Bypass` (`beatboxBypass` choice label)
         6. `Dry/Wet` (`dryWet` in `%`)
         7. `Humanize` (`humanizeAmount` main `%` value only)
         8. `Pitch Range` (`pitchMinHz` – `pitchMaxHz` in `Hz`)
     - **Actions:** `[OK]` (activates selected preset & closes modal), `[Rename]`, `[Duplicate]`, `[Delete]`, `[New Preset]`.
     - **Duplicate rule:** Appends an incrementing `(N)` suffix — e.g. `Foo` -> `Foo (1)`, `Foo (1)` -> `Foo (2)`, `Foo (2)` -> `Foo (3)` — skipping any number that already exists in the preset list (case-insensitive).
     - **Rename / Create validation:** Live case-insensitive collision check. Renaming to an already existing name (or empty/whitespace-only name) is disallowed: `[OK]` stays greyed out/disabled until a unique non-empty name is entered.
3. **Storage & Factory Presets:**
   - Stored as one `.json` file per preset in `$XDG_DATA_HOME/PitchLab/presets` (fallback `$HOME/.local/share/PitchLab/presets` when `XDG_DATA_HOME` is unset/empty).
   - Saves **all 59 descriptor parameters** (including non-automatable ones) **plus `phaseLockMode`** and **metadata** (`modifiedUtc`, `latencySamples`, `latencyMs`, `sampleRate`).
   - Ships 6 compiled-in factory presets (without numeric prefixes!) that are automatically written as `.json` files on startup whenever their target `.json` file does not yet exist. Users can edit/save over them; if renamed or deleted so the original filename is gone, the missing factory preset `.json` is recreated on next startup.
4. **DAW Project Persistence:**
   - `activePreset` is stored as a host-readable DPF plugin state key so closing/reopening the UI window or saving/reloading a DAW session preserves the active preset name (and dirty dot via live-vs-disk comparison).

---

## 2. Workstream 1 — `DpfPresets.{hpp,cpp}` (JSON Codec, Storage & Factory Presets)

Create `hosts/dpf/DpfPresets.hpp` and `hosts/dpf/DpfPresets.cpp` (pure C++17 + POSIX `<sys/stat.h>`, `<dirent.h>`, `<unistd.h>` + `<charconv>` + `pl_params.h` + `pl_latency.h`; **zero JUCE, zero ImGui dependency** so unit tests run headless without GL).

### 2.1 Data Model
```cpp
struct DpfPresetMeta {
    std::string modifiedUtc;   // ISO-8601 UTC e.g. "2026-12-05T17:15:00Z"
    uint32_t latencySamples = 0;
    double latencyMs = 0.0;
    double sampleRate = 48000.0;
};

struct DpfPreset {
    std::string name;          // Display name (unique case-insensitively)
    std::string filePath;      // Full path to .json on disk
    DpfPresetMeta meta;
    int phaseLockMode = 1;     // 0 = Off, 1 = Phase-Lock, 2 = Region
    float params[PL_PARAM_COUNT] = {};
};
```

### 2.2 Locale-Independent JSON Serializer & Parser
Write a compact, strict, self-contained JSON reader/writer in `DpfPresets.cpp`:
- **CRITICAL (locale safety):** Host DAWs on European systems often set `LC_NUMERIC` (comma decimal separator). **NEVER** format or parse JSON floats with `snprintf("%.6f", ...)` / `strtod` blindly! Use C++17 `std::to_chars` / `std::from_chars` (`<charconv>`) for all JSON numbers so `.` is always emitted/parsed regardless of process locale.
- Properly escape/unescape JSON strings (`\"`, `\\`, `\b`, `\f`, `\n`, `\r`, `\t`, `\uXXXX` / UTF-8).
- Format written JSON cleanly (indented, human-readable):
  ```json
  {
    "schemaVersion": 1,
    "name": "MIDI Poly Synth",
    "meta": {
      "modifiedUtc": "2026-12-05T17:15:00Z",
      "latencySamples": 4224,
      "latencyMs": 88.0,
      "sampleRate": 48000.0
    },
    "phaseLockMode": 1,
    "params": {
      "pitchSemitones": 0.0,
      "fftSize": 2,
      ...
    }
  }
  ```
- **Forward-compatible loading:**
  - Pre-populate `params[i]` from `pl_params_at(i)->def` and `phaseLockMode = 1`.
  - For each entry in `"params"`, resolve index via `pl_params_index_of(key.c_str())`. If found, clamp to `[d->min, d->max]` and round `PL_PARAM_INT` / `PL_PARAM_CHOICE` / `PL_PARAM_BOOL` to nearest integer (`std::round`). Unknown parameter keys are safely ignored.
  - Clamp `phaseLockMode` to `[0, 2]`.
  - If `"name"` is missing/empty in JSON, fall back to filename stem (without `.json`).
  - Corrupt or non-JSON `.json` files: skip gracefully with a safe error return/log without crashing.

### 2.3 Directory Resolution, File Naming & Atomic Writes
- Default directory helper `DpfPresetManager::defaultPresetsDir()`:
  1. `std::getenv("XDG_DATA_HOME")` if non-null and non-empty -> `<XDG_DATA_HOME>/PitchLab/presets`.
  2. Else `std::getenv("HOME")` if non-null and non-empty -> `<HOME>/.local/share/PitchLab/presets`.
  3. Else `""` (manager stays functional in memory or skips disk I/O safely).
- Allow optional `explicit DpfPresetManager(std::string customDir = "")` so unit tests use an isolated directory in `tmp/` instead of touching `$HOME/.local/share/PitchLab/presets`.
- `ensureDirExists(path)` creates parent directories recursively (`mkdir(..., 0755)`).
- `sanitizeFilename(name)`:
  - Replace `/`, `\`, `:`, `*`, `?`, `"`, `<`, `>`, `|` and ASCII control chars `< 0x20` with `_`.
  - Trim leading/trailing whitespace and dots; if empty, use `"Preset"`.
- Write atomically via `<target>.json.tmp` -> `std::rename(<tmp>, <target>.json)`.
- **Rename:** Write the updated preset to `<newSanitized>.json` (handling filename collision safely if two distinct names sanitize identically, though display names are unique case-insensitively) and remove the old `<oldFilePath>` if `newPath != oldPath`.
- **Delete:** `std::remove(preset.filePath.c_str())` and refresh list.
- **Sorting:** Always sort `presets_` case-insensitively ascending by `name` (ASCII `tolower` char-by-char, exact `name` tie-break).
- **Duplicate name generator (`makeDuplicateName(baseName)`):**
  - Strip an existing trailing `" (<digits>)"` suffix if present to recover `(stem, startNum)` — e.g. `"Foo"` -> `stem="Foo", n=1`; `"Foo (1)"` -> `stem="Foo", n=2`; `"Foo (2)"` -> `stem="Foo", n=3`.
  - Increment `n` until `stem + " (" + std::to_string(n) + ")"` does not match any existing preset name case-insensitively.
- **Collision check (`nameExistsCaseInsensitive(candidate, ignoreIndex = -1)`):**
  - Trim leading/trailing spaces on `candidate`; return true if empty or matches any existing preset (for Rename, also disallow matching *any* existing preset — note that keeping the exact same name during Rename is already covered by requiring a name that doesn't exist yet, so `[OK]` stays disabled until the name differs/is unused!).

### 2.4 Compiled-In Factory Presets (6 Presets, No Numeric Prefixes)
Seed each factory preset during `DpfPresetManager::init()` if `<presetsDir>/<sanitizedName>.json` does **not** exist (`access(path.c_str(), F_OK) != 0`). Use `pl_latency_samples(pl_params_fft_size_from_index(fftIdx))` (plus beatbox latency if `beatboxBypass > 0`, e.g. `pl_beatbox_sep_nominal_latency(48000.0)` — check `pl_beatbox_sep.h` or compute cleanly at `sampleRate = 48000.0`) so factory metadata `latencySamples` and `latencyMs` match the actual engine!

Start every factory preset from `pl_params_at(i)->def` and `phaseLockMode = 1`, then apply these exact overrides:
1. **`Init`**
   - Pure descriptor defaults (`pitchSource = 0 (Free)`, `pitchSemitones = 0.0`, `engineMotor = 0 (Phase Vocoder)`, `fftSize = 2 (4096)`, `oversampling = 0 (4x)`, `formantMode = 0 (Off)`, `dryWet = 100.0`, `phaseLockMode = 1`).
2. **`Simple Mono Pitcher`**
   - `pitchSource = 0` (`Free`), `engineMotor = 0` (`Phase Vocoder`), `fftSize = 1` (`2048`), `oversampling = 0` (`4x`), `phaseLockMode = 1`
   - `maxVoices = 1`, `formantMode = 1` (`Preserve`), `pitchMinHz = 60.0`, `pitchMaxHz = 1200.0`, `glideMs = 40.0`, `portamentoMode = 1` (`Legato`), `dryWet = 100.0`
3. **`Sidechain E-Bass +24st`**
   - `pitchSource = 1` (`Sidechain`), `pitchSemitones = 24.0`, `pitchMinHz = 25.0`, `pitchMaxHz = 500.0`
   - `engineMotor = 0` (`Phase Vocoder`), `fftSize = 2` (`4096`), `oversampling = 0` (`4x`), `phaseLockMode = 1`
   - `formantMode = 0` (`Off`), `maxVoices = 1`, `glideMs = 30.0`, `portamentoMode = 1` (`Legato`), `dryWet = 100.0`
4. **`MIDI Poly Synth`**
   - `pitchSource = 3` (`MIDI Poly`), `pitchReference = 0` (`Target Note`), `maxVoices = 8`, `voiceMix = 1` (`1/sqrt(N)`)
   - `engineMotor = 0` (`Phase Vocoder`), `fftSize = 2` (`4096`), `oversampling = 0` (`4x`), `phaseLockMode = 1`
   - `formantMode = 1` (`Preserve`), `glideMs = 60.0`, `portamentoMode = 1` (`Legato`), `spread = 45.0`, `dryWet = 100.0`
5. **`MIDI Chord Big Choir`**
   - `pitchSource = 5` (`MIDI Chord`), `harmonyVoicing = 16` (`Big Choir (8v)`), `harmonyChordHold = 1`, `harmonyTrack = 90.0`, `harmonyMotion = 50.0`
   - `maxVoices = 8`, `voiceMix = 1` (`1/sqrt(N)`)
   - `engineMotor = 0` (`Phase Vocoder`), `fftSize = 2` (`4096`), `oversampling = 0` (`4x`), `phaseLockMode = 1`
   - `formantMode = 1` (`Preserve`)
   - `humanizeAmount = 55.0`, `humanizeTimingMs = 14.0`, `humanizeDetuneCents = 12.0`, `humanizeScoop = 40.0`, `humanizeDynamics = 35.0`
   - `spread = 70.0`, `glideMs = 80.0`, `portamentoMode = 1` (`Legato`), `dryWet = 100.0`
6. **`Scale SATB & Beatbox`**
   - `pitchSource = 4` (`Scale`), `harmonyKey = 0` (`C`), `harmonyScale = 0` (`Major`), `harmonyVoicing = 10` (`SATB Choir`), `harmonyTrack = 85.0`
   - `beatboxBypass = 1` (`DSP`)
   - `maxVoices = 4`, `voiceMix = 1` (`1/sqrt(N)`)
   - `engineMotor = 0` (`Phase Vocoder`), `fftSize = 2` (`4096`), `oversampling = 0` (`4x`), `phaseLockMode = 1`
   - `formantMode = 1` (`Preserve`), `humanizeAmount = 35.0`, `spread = 55.0`, `glideMs = 60.0`, `portamentoMode = 1` (`Legato`), `dryWet = 100.0`

*(Check `hosts/dpf/CMakeLists.txt`: add `DpfPresets.cpp` to `FILES_UI` of `dpf_add_plugin(PitchLab ...)`.)*

---

## 3. Workstream 2 — DAW State `activePreset` (`hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`)

1. Expand DPF state count from `7` to `8` (`Plugin(PL_PARAM_COUNT, 0, 8)`), keeping indices `0..6` completely unchanged.
2. Add index `7` in `initState()`:
   - `state.key = "activePreset"`
   - `state.defaultValue = ""`
   - `state.label = "Active Preset"`
   - `state.description = "Currently selected preset name"`
   - `state.hints = kStateIsHostReadable`
3. Store `std::string activePreset_;` guarded by `mutable std::mutex activePresetMutex_;` in `PitchLabDpfPlugin`:
   - `getState("activePreset")`: locks `activePresetMutex_`, returns `String(activePreset_.c_str())`.
   - `setState("activePreset", value)`: locks `activePresetMutex_`, assigns sanitized/trimmed string (max 255 chars, no audio-thread wake-up needed!).
   - Direct-access helper for UI constructor/reopen: `std::string uiActivePreset() const;` (locks `activePresetMutex_`, returns copy).
   - **RT rule check:** `activePresetMutex_` is NEVER touched inside `run()`, `processCore()`, or `serviceLoop()`.

---

## 4. Workstream 3 — Header Preset Bar, Dirty Tracking & Preset Modal (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}`)

### 4.1 Dirty Tracking & Activation
- `PitchLabDpfUI` owns a `DpfPresetManager presetMgr_;` initialized in constructor (calls `presetMgr_.init()` once on UI creation -> creates dir & seeds missing factory presets).
- Track `std::string activePresetName_;` in `PitchLabDpfUI`, synced from `plugin->uiActivePreset()` on startup (`applySavedUiState()`) and from `stateChanged("activePreset", value)`.
- If `activePresetName_` is non-empty at startup/stateChanged, check `presetMgr_.findByName(activePresetName_)`. If that file no longer exists on disk, clear `activePresetName_` (or keep empty so `Save` stays greyed out).
- **`bool isPresetDirty() const`:**
  - Return `false` if `activePresetName_.empty()`.
  - Look up `const DpfPreset* p = presetMgr_.findByName(activePresetName_);` — if `nullptr`, return `false`.
  - Compare `phaseLock`: `const int pl = (plugin != nullptr) ? plugin->uiPhaseLock() : 1; if (pl != p->phaseLockMode) return true;`
  - For `i = 0 .. PL_PARAM_COUNT - 1`:
    - For `PL_PARAM_INT` / `PL_PARAM_CHOICE` / `PL_PARAM_BOOL`: compare `static_cast<int>(std::lround(values[i])) != static_cast<int>(std::lround(p->params[i]))`.
    - For `PL_PARAM_FLOAT`: compare `std::fabs(values[i] - p->params[i]) > 1.0e-3f` (note: check `pitchThreshold` step `0.001` — use `1.0e-4f` so `0.001` step changes are always caught!).
  - Return `false` if all match.
- **`void activatePreset(int index)`:**
  - Bounds-check `index`; fetch `const DpfPreset& p = presetMgr_.presets()[index];`.
  - Apply all 59 parameters cleanly to both UI and host:
    ```cpp
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        if (std::fabs(values[i] - p.params[i]) > 1.0e-6f)
        {
            beginParamEdit(i);
            setParamValue(i, p.params[i]);
            endParamEdit(i);
        }
    }
    if (plugin != nullptr)
        plugin->uiSetPhaseLock(p.phaseLockMode);
    ```
  - Update `activePresetName_ = p.name;` and persist host state `setState("activePreset", activePresetName_.c_str())`.
- **`void saveActivePreset()`:**
  - Do nothing if `activePresetName_.empty()` or `presetMgr_.findByName(activePresetName_) == nullptr`.
  - Build `DpfPresetMeta` from live `plugin->uiReportedLatency()` + `plugin->uiSampleRate()` + current UTC time.
  - Call `presetMgr_.saveOverwrite(activePresetName_, values, currentPhaseLock, meta)`.
- **`void stepPreset(int delta)` (`-1` for `<`, `+1` for `>`):**
  - If `presetMgr_.presets().empty()`, return.
  - Find index of `activePresetName_`; if not found (`-1`), choose `0` for `delta > 0` or `count - 1` for `delta < 0`; else `(idx + delta + count) % count`.
  - Call `activatePreset(nextIdx)` directly (no confirmation prompt).

### 4.2 Header Bar Layout (`drawHeader`)
- Place the preset widget **immediately left of `SR`** (leaving room for the `SWAP 15 ms` badge if active, or placing the preset widget to the left of `SR` - `SWAP` slot / shifting `SWAP` left of the preset bar or keeping a clean non-overlapping anchor!).
  - Let's make overlap impossible: in `drawHeader`, draw telemetry tiles right-to-left (`OUT | DSP | LATENCY | SR`). Track `tx` (left edge of `SR` minus `tileGap`).
  - If `SWAP 15 ms` is flashing, either place `SWAP 15 ms` right of the preset strip (between preset strip and `SR`) or compute `presetRightX` dynamically to the left of `SR` (and left of `SWAP` width when active, or reserve no overlap by clamping `presetWidth` to `availableSpace`). Specifically: draw `SWAP 15 ms` immediately left of `SR` when active (`tx -= swapW + tileGap`), then place the preset group right-to-left ending at `tx` (or fixed compact group width `clampf(availW, 180.0f, 310.0f)`!).
- Responsive brand trimming so `760 px` minimum window width never crowds:
  - Right-side tiles (`OUT + DSP + LATENCY + SR` + gaps) take ~`420 px`.
  - Hide the build tag (`v0.12.0 · hash`) when `size.x < 1060.0f` (instead of `860.0f`), and hide the subtitle `"Modular Realtime Pitch & Harmonizer Lab"` when `size.x < 940.0f`. That leaves `>= 200 px` for the preset bar even at `760 px` width!
- Preset bar anatomy (34 px height matching the telemetry tiles, or 28 px vertically centered in `tileY..tileY+tileH`):
  - `[ < ]` (24 px wide)
  - `[ Preset Name • ]` (flexible width ~110..200 px; shows `"No Preset"` in `t.textMuted` when `activePresetName_.empty()`, else `activePresetName_` in `t.text`, clipped cleanly with `"..."` if wider than the button inner width; if `isPresetDirty()`, draw a 6 px diameter filled circle `t.amber` or `t.cyan` beside the text inside the button)
  - `[ > ]` (24 px wide)
  - `[ Save ]` (44 px wide; disabled / greyed out via `enabled = !activePresetName_.empty()`, tooltip `"Overwrite active preset"` / `"Select or create a preset first"`)
  - `[ + ]` (26 px wide; always enabled, tooltip `"Save current settings as new preset"`, opens Presets Modal directly in Create mode)

### 4.3 Presets Modal (`drawPresetsModal`)
Follow the exact modal wrapper pattern of `drawHelpModal()` / `drawMatrixModal()`:
- `ImGui::BeginPopupModal("Presets##presetsModal", &presetsOpen_, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)`
- Size ~`min(780.0f, disp.x - 40.0f) x min(480.0f, disp.y - 40.0f)`, `bgPanel`, `borderStrong`, `18x16` padding.
- **Input / Close guard:** Click-outside or `Escape` closes the modal — **EXCEPT** when inline Rename/Create text input is active (`presetModalSubMode_ != ModalNormal`), in which case `Escape` cancels the inline Rename/Create mode back to `ModalNormal` (or closes the modal if opened directly via `+`!).
- **Left Column (~52% width):**
  - Header label `"Presets (<count>)"`
  - Scrollable child list (`ImGui::BeginChild("##presetList", ...)`):
    - Each row displays `p.name`, subtle active indicator (`•` or `[Active]` tag in `t.cyan`) if `p.name == activePresetName_`.
    - `ImGui::Selectable(..., isSelected, ImGuiSelectableFlags_AllowDoubleClick)`:
      - Single click sets `presetModalSelected_ = i;` (exits Rename/Create mode cleanly if desired).
      - Double click (`ImGui::IsMouseDoubleClicked(0)`) calls `activatePreset(i)`, sets `presetsOpen_ = false; ImGui::CloseCurrentPopup();`.
- **Right Column (~48% width):**
  - **Sub-mode 1: `ModalNormal`**
    - **Info Box** (styled bordered card `t.bgInput` / `t.border`) for `presetModalSelected_`:
      - Title: `sel.name`
      - Meta line: `Modified: <YYYY-MM-DD HH:MM UTC>` · `Latency: <ms> ms (<samples> smp @ <kHz>)`
      - Divider
      - 2-column key-value grid with the exact 8 requested items:
        1. `Pitch Mode` -> `pl_params_choice_label(PL_PARAM_PITCH_SOURCE, ...)`
        2. `Offset` -> `snprintf("%+.2f st", p.params[PL_PARAM_PITCH_SEMITONES])`
        3. `Pitch Engine` -> `pl_params_choice_label(PL_PARAM_ENGINE_MOTOR, ...)`
        4. `Formant` -> `pl_params_choice_label(PL_PARAM_FORMANT_MODE, ...)`
        5. `Beatbox Bypass` -> `pl_params_choice_label(PL_PARAM_BEATBOX_BYPASS, ...)`
        6. `Dry/Wet` -> `snprintf("%.0f %%", p.params[PL_PARAM_DRY_WET])`
        7. `Humanize` -> `snprintf("%.0f %%", p.params[PL_PARAM_HUMANIZE_AMOUNT])`
        8. `Pitch Range` -> `snprintf("%.0f - %.0f Hz", p.params[PL_PARAM_PITCH_MIN_HZ], p.params[PL_PARAM_PITCH_MAX_HZ])`
    - **Action buttons** below Info Box:
      - Primary `[OK]` (Load/Activate selected preset and close modal; disabled if no valid selection).
      - `[New]` (enters `ModalCreate` mode with empty or default input buffer and `presetModalFocusInput_ = true`).
      - `[Rename]` (enters `ModalRename` mode pre-filled with `sel.name` and `presetModalFocusInput_ = true`; disabled if no valid selection).
      - `[Duplicate]` (immediately calls `presetMgr_.duplicatePreset(sel.name)` using `(1)`, `(2)`... suffix, selects the new copy in the list; disabled if no valid selection).
      - `[Delete]` (deletes `sel.name` from disk; if `sel.name == activePresetName_`, clears `activePresetName_` and `setState("activePreset", "")`; adjusts `presetModalSelected_`; disabled if no valid selection).
  - **Sub-mode 2: `ModalCreate` / `ModalRename`**
    - Heading: `"Create New Preset"` or `"Rename Preset"`.
    - `ImGui::SetKeyboardFocusHere()` on first frame (`presetModalFocusInput_`), `ImGui::InputText("##presetNameInput", presetNameBuf_, sizeof(presetNameBuf_), ImGuiInputTextFlags_EnterReturnsTrue)`.
    - Validation every frame:
      - `trimmed` = trim whitespace of `presetNameBuf_`.
      - `bool empty = trimmed.empty();`
      - `bool exists = presetMgr_.nameExistsCaseInsensitive(trimmed);`
      - `bool valid = !empty && !exists;`
      - If `exists`, show warning label in `t.rose`: `"A preset with this name already exists."`
    - `[OK]` button (`ImGui::BeginDisabled(!valid)` ... `ImGui::EndDisabled()`):
      - Also triggered on `EnterReturnsTrue && valid`.
      - In `ModalCreate`: saves live `values`, live `phaseLock`, and live `meta` as `trimmed`, sets `activePresetName_ = trimmed`, calls `setState("activePreset", ...)`, selects the new preset in the list. If opened via header `+` (`presetModalOpenedFromPlus_`), closes modal cleanly; else returns to `ModalNormal`.
      - In `ModalRename`: renames `sel.name` -> `trimmed` on disk; if `sel.name == activePresetName_`, updates `activePresetName_ = trimmed` and `setState("activePreset", ...)`; selects renamed preset and returns to `ModalNormal`.
    - `[Cancel]` button: if `presetModalOpenedFromPlus_`, closes modal; else returns to `ModalNormal`.

---

## 5. Workstream 4 — Tests, Build & UI Verification

1. **Extend `tests/dpf_adapter_test.cpp` (`DPF12`):**
   - Update expected `initState` count from `7` to `8` and verify index `7` is `"activePreset"` with default `""` and `kStateIsHostReadable`.
   - Verify `setState("activePreset", "MIDI Poly Synth")` / `getState("activePreset")` roundtrip (plus empty reset and length clamping).
2. **New Unit Test `tests/dpf_presets_test.cpp` (registered in `tests/CMakeLists.txt` under `if(PL_WITH_DPF)` as `pl_dpf_presets_test` / `dpf_presets`):**
   - Uses a temporary folder inside `tmp/dpf_presets_test_<pid>/` (cleaned up on exit, never touches user's real `$XDG_DATA_HOME`).
   - Tests:
     - **P1 (Factory seeding & recovery):** Initial `init()` writes all 6 factory presets (`Init`, `MIDI Chord Big Choir`, `MIDI Poly Synth`, `Scale SATB & Beatbox`, `Sidechain E-Bass +24st`, `Simple Mono Pitcher`) as valid `.json` files, sorted alphabetically case-insensitively. Renaming or deleting one factory preset and re-running `init()` recreates the missing factory preset while preserving user edits to existing factory files.
     - **P2 (Full 59-param + `phaseLockMode` + meta roundtrip):** Save custom values including non-automatable parameters (`fftSize`, `oversampling`, `formantMode`, `lpcOrder`, `psyncWindowMs`, `pitchMinHz`, `pitchMaxHz`) and `phaseLockMode = 2`, reload from disk in a fresh `DpfPresetManager`, verify exact roundtrip and metadata fields (`modifiedUtc`, `latencySamples`, `latencyMs`, `sampleRate`).
     - **P3 (Locale resilience):** Temporarily test under `setlocale(LC_NUMERIC, "de_DE.UTF-8")` (if available, skip gracefully if locale absent) or verify decimal dots `.` are always written/parsed cleanly.
     - **P4 (Duplicate numbering):** `Duplicate("Foo")` -> `"Foo (1)"`, `Duplicate("Foo (1)")` -> `"Foo (2)"`, `Duplicate("Foo (2)")` -> `"Foo (3)"`, and skipping gaps if `"Foo (2)"` already exists.
     - **P5 (Rename collision & cleanup):** Renaming to an existing name (different case) fails cleanly without overwriting; renaming to a valid new name updates the display name and removes the old `.json` file.
     - **P6 (Delete & forward compatibility):** Deleting removes the `.json` file; loading a JSON missing newer parameters or containing unknown keys succeeds cleanly using descriptor defaults.
3. **Mandatory Builds & Checks:**
   - `make dpf` (Release build: CLAP, LV2, VST3, Standalone).
   - `make test-dpf` (ASan/UBSan `dpf_adapter` `DPF1..DPF12`).
   - Build & run `pl_dpf_presets_test` and `pl_dpf_viz_test` in `build-dpf-test`:
     ```sh
     cmake --build build-dpf-test --target pl_dpf_presets_test pl_dpf_viz_test --parallel
     ctest --test-dir build-dpf-test -R "^(dpf_adapter|dpf_presets|dpf_viz)$" --output-on-failure
     ```
   - Core regression tests (without JUCE, verifying zero core/DSP breakage):
     ```sh
     cmake -S . -B build-ci-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON -DPL_BUILD_AB_NULL_TEST=OFF
     cmake --build build-ci-core --parallel
     ctest --test-dir build-ci-core -R "^(params_contract|parameters_doc_up_to_date|ui_param_coverage|offline_render|instance_render)$" --output-on-failure
     ```
4. **Visual UI Verification (Xvfb on safe display `:95`, NEVER `:99..:106`!):**
   - Launch `build-dpf/bin/PitchLab` with an isolated `XDG_DATA_HOME=/home/nicolas/git/NicolasGoeddel/pitchlab/tmp/wp94_xdg` so user presets are untouched.
   - Capture screenshots into `tmp/wp94_ui/`:
     1. `01_header_default.png` (1140x800, no preset selected -> `Save` greyed out, `+` active).
     2. `02_header_active_dirty.png` (loaded factory preset, parameter tweaked -> dirty dot visible, `Save` enabled).
     3. `03_modal_list_infobox.png` (Presets modal open, preset selected, right-column Info Box & buttons clearly legible).
     4. `04_modal_create_collision.png` (`+` / Create mode with collision validation visible).
     5. `05_narrow_760.png` (resized to `760x640`, verifying zero header overlap between brand, preset strip, `SWAP` / `SR` / `LATENCY` / `DSP` / `OUT`).
   - Inspect all screenshots visually!
5. **Documentation & Commit:**
   - Update `docs/STATUS.md` and `ROADMAP.md` (`WP-94 ✅️`).
   - Verify `git diff src/ tests/baseline/ third_party/` is completely empty (except no changes in `src/`!).
   - Commit on `feat/wp94-dpf-presets` (**NO `git push`**).
