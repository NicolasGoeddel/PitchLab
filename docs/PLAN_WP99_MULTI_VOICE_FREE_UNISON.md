# Plan WP-99: Multi-Voice Free ("Fixed Stack") & Unison-Chorus

**Branch:** `feat/package-wp99-multi-voice-free-unison` (branch off `main` after WP-98 `3d3b782`)
**Dependencies:** WP-98 (16-voice `pl_humanize` + per-voice Formant Spread), WP-82 (`pl_humanize`), WP-96b (`Detector Sync = Auto` mode awareness), WP-94 (`hosts/dpf` Preset System)

**Scope & User-Approved Design Decisions:**
1. **New Pitch Mode `Fixed Stack` (`PL_SRC_FIXED_STACK = 6`):** Append `"Fixed Stack"` strictly at the end of `kPitchSourceChoices` (indices `0..5` untouched!). Audio-driven and **100 % independent of pitch detection**: `0 ms` extra Detector Sync latency (even in `Detector Sync = Auto`), works identically on vocals, electric bass, guitar, and synths.
2. **8 Semitone Offset Slots + `Fill to Max Voices` (`71 -> 80` Host Parameters):**
   - Append **8 integer slot parameters** (`PL_PARAM_STACK_SLOT_1..8`, `"stackSlot1"`..`"stackSlot8"`, range `-25..+24`, step `1`): **`-25` = `Off`**, **`-24..+24` = integer semitone offset** (duplicate offsets explicitly allowed, e.g., multiple `0 st` or `-12 / 0 / +12`).
   - Append **1 boolean parameter** (`PL_PARAM_STACK_FILL`, `"stackFill"`, Label `"Fill to Max Voices"`): when **`On`**, active slots cycle round-robin up to `Max Voices` (`1..16`, e.g., Slot 1 = `0 st` + `Fill = On` + `Max Voices = 8` → 8-voice Unison-Chorus; `0 / +12` + `Fill = On` + `Max Voices = 6` → 3× `0` + 3× `+12`). When **`Off`**, strictly `min(nActiveSlots, maxVoices)` voices sound.
   - **Defaults:** `stackSlot1 = 0` (`0 st`), `stackSlot2..8 = -25` (`Off`), `stackFill = 1` (`On`). Switching to `Fixed Stack` immediately yields a `Max Voices`-sized Unison-Chorus!
   - **Master Transpose, Pitch-Bend & Glide:** Global `Pitch / Offset` (`pitchSemitones`) and MIDI Pitch-Bend transpose all active stack voices together; `Glide` (`glideMs`) smoothly glides factor changes (snapping on active Pitch-Bend just like `Free`); Mod-Wheel and Aftertouch work identically to `Free`/`Harmony`.
3. **Symmetric Stereo Panning for Unison & Mixed Stacks:** Because `refresh_pans()` would collapse identical `0 st` voices to mono center without explicit pan positions, `Fixed Stack` computes clean, symmetric L/R pan positions `[-1..+1]` via `pl_poly_swap_set_harmony_pans()` (exact `0.0` for `N = 1`; exact `mean = 0.0` for all `N = 2..16`; sorted by `(offsetSemis, voiceIdx)` so distinct offsets pan low→high while identical `0 st` unison voices fan evenly across the stereo field and pair cleanly with WP-98's alternating `kFormantBase16`!).
4. **DPF UI (`Harmony` Tab) with 5 Quick-Presets + New Factory Preset:**
   - When `Pitch Mode == Fixed Stack`, the `Harmony` deck switches seamlessly to the **Fixed Stack** view: 8 compact `V1..V8` offset controls (`Off`, `-24..+24 st`), `Fill to Max Voices` toggle, live active-voice readout (e.g. `Active: 6 / 6 voices (Fill from 1 slot)`), and **5 one-click UI quick-presets** (setting all 8 slots + `Fill`):
     - **`Unison`** (`0, Off..`, `Fill = On`)
     - **`Octaver`** (`-12, 0, +12, Off..`, `Fill = Off`)
     - **`Power`** (`-12, 0, +7, +12, Off..`, `Fill = Off`)
     - **`Organ`** (`-12, 0, +7, +12, +19, +24, Off, Off`, `Fill = Off`)
     - **`Clear`** (`0, Off..`, `Fill = Off`)
   - Add 1 new factory preset **`Unison Vocal Chorus`** (`Fixed Stack`, `stackSlot1 = 0`, `stackFill = 1`, `Max Voices = 6`, `Formant Mode = Preserve`, `Humanize = 55 %`, `Formant Spread = 4.0 %`, `Spread = 75 %`) so WP-98 + WP-99 can be auditioned in one click.

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/`, `src/midi/` MUST be pure C11 (no C++, no JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O.
- Existing modes (`0..5`) and all existing audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix`) MUST remain **100 % bit-identical**!
- Existing choice indices `0..5` of `pitchSource` MUST NOT change. Append `"Fixed Stack"` strictly at index `6`, and append the 9 new parameters strictly at indices `71..79`.
- Update `docs/PARAMETERS.md` (via generator), `docs/SIGNAL_PATHS.md`, `tests/baseline/params_golden.txt`, DPF UI, and JUCE `PluginEditor` (`ui_param_coverage.py` **80/80 PASS**).
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/` or `third_party/`.
- **Xvfb:** NEVER use displays `:99..:106` (user's live DAW). Use e.g. `:95`.
- No `git push`.

---

## 1. Pitch Source Enum, Router & Mixer (Pure C11)

### 1.1 `src/midi/pl_factor_resolver.{h,c}`
1. In `src/midi/pl_factor_resolver.h`, append strictly at the end of `PL_PitchSource`:
   ```c
   PL_SRC_FIXED_STACK = 6
   ```
2. In `src/midi/pl_factor_resolver.c`:
   - In `resolve_source` / setters (`lines 132, 250, 326`): handle `case PL_SRC_FIXED_STACK:` identically to `PL_SRC_FREE` (non-MIDI, fixed-offset base; `pl_pitch_reference_applicable(PL_SRC_FIXED_STACK)` remains `0`).

### 1.2 `src/core/pl_router.c`
- In `pl_router_legacy_mask(int pitch_source)` (`line 303`):
  Add `case PL_SRC_FIXED_STACK:` falling through to `PL_SRC_FREE` (audio-driven, `DET1` only for optional viz/MIDI-Out, NO `DET2`, NO `MIDI_IN`, NO `gate_from_notes`).

### 1.3 `src/dsp/pl_mix.c`
- In the source switch (`line 792`):
  Add `case PL_SRC_FIXED_STACK:` alongside `PL_SRC_FREE`, `PL_SRC_HARMONY_SCALE`, `PL_SRC_HARMONY_CHORD` (audio-driven, no MIDI note gate).

---

## 2. Parameter Descriptor (`71 -> 80` Host Parameters)

### 2.1 `src/core/pl_params.{h,c}`
1. Update `kPitchSourceChoices` (strictly append index `6`):
   ```c
   static const char* const kPitchSourceChoices[] =
       { "Free", "Sidechain", "MIDI Mono", "MIDI Poly",
         "Scale", "MIDI Chord", "Fixed Stack" };
   ```
   Update `[PL_PARAM_PITCH_SOURCE]` descriptor: `max = 6.0`, `nChoices = 7` (keep `min = 0.0`, `def = 0.0`, `step = 1.0`, `automatable = 0` unchanged!).
2. Define constant in `src/core/pl_params.h` (or `pl_instance.h`):
   ```c
   #define PL_STACK_MAX_SLOTS    ( 8 )
   #define PL_STACK_SLOT_OFF     ( -25 )
   #define PL_STACK_SLOT_MIN_ST  ( -24 )
   #define PL_STACK_SLOT_MAX_ST  ( 24 )
   ```
3. Append **9 new parameters strictly at the end** of `PL_ParamId` (indices `71..79`, before `PL_PARAM_COUNT`):

| Index | Enum | ID | Label | Type | Min | Max | Default | Step | Automatable | Unit | Group | Target |
|---:|---|---|---|---|---:|---:|---:|---:|---:|---|---|---|
| 71 | `PL_PARAM_STACK_SLOT_1` | `stackSlot1` | `Stack 1` | `INT` | `-25` | `24` | **`0`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 72 | `PL_PARAM_STACK_SLOT_2` | `stackSlot2` | `Stack 2` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 73 | `PL_PARAM_STACK_SLOT_3` | `stackSlot3` | `Stack 3` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 74 | `PL_PARAM_STACK_SLOT_4` | `stackSlot4` | `Stack 4` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 75 | `PL_PARAM_STACK_SLOT_5` | `stackSlot5` | `Stack 5` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 76 | `PL_PARAM_STACK_SLOT_6` | `stackSlot6` | `Stack 6` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 77 | `PL_PARAM_STACK_SLOT_7` | `stackSlot7` | `Stack 7` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 78 | `PL_PARAM_STACK_SLOT_8` | `stackSlot8` | `Stack 8` | `INT` | `-25` | `24` | **`-25`** | `1` | `1` | `st` | `Harmony` | `PL_TARGET_POLY_ENGINE` |
| 79 | `PL_PARAM_STACK_FILL` | `stackFill` | `Fill to Max Voices` | `BOOL` | `0` | `1` | **`1`** | `1` | `1` | `""` | `Harmony` | `PL_TARGET_POLY_ENGINE` |

Doc strings:
- `stackSlot1`: `"Fixed Stack voice 1 semitone offset (-25 = Off, -24..+24 st; default 0 st)."`
- `stackSlot2..8`: `"Fixed Stack voice N semitone offset (-25 = Off, -24..+24 st; default Off)."`
- `stackFill`: `"Repeats active Fixed Stack slots round-robin up to Max Voices (1..16) for unison chorus or doubled stacks."`

Regenerate `docs/PARAMETERS.md` (`python3 scripts/gen_parameters_doc.py`) and update `tests/baseline/params_golden.txt` (verify diff shows ONLY `pitchSource` `5->6` + `|Fixed Stack` and the 9 appended lines!).

---

## 3. Core Audio-Thread Execution: `src/core/pl_instance.c`

### 3.1 Mode Registration & Zero-Latency Sync
1. `mode_uses_poly_engine(int src)` (`line 401`): include `|| src == PL_SRC_FIXED_STACK`.
2. `instance_sync_needed_for_mode(int src, int ref)` (`line 526`):
   ```c
   if (src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK)
       return 0;
   ```
   Ensures **`0 ms` extra latency** in `Detector Sync = Auto`!
3. `PL_RQ_MODE` handling (`line 1060`):
   - Widen clamp: `pl_clamp(..., PL_SRC_FREE, PL_SRC_FIXED_STACK)`.
   - Add `|| src == PL_SRC_FIXED_STACK` to the `PL_SRC_HARMONY_SCALE || PL_SRC_HARMONY_CHORD` branch so `Fixed Stack` gets `PL_POLY_GATE_FORCE_OPEN` and `pl_poly_swap_set_voice_ceiling(s->polySwap, 0)` (honors `Max Voices` `1..16`!).
4. `apply_parameter_from_params` & `pl_instance_prepare` / resync:
   - Handle `PL_PARAM_STACK_SLOT_1..8` and `PL_PARAM_STACK_FILL` cleanly (they are read block-locally from the snapshot in `pl_instance_process`, just like `PL_PARAM_HARMONY_SLOT_1..8` — no rebuild, no lock, no alloc!).

### 3.2 Fixed Stack Block Processing (`pl_instance_process`)
Define `const int fixedStackMode = (srcBlock == PL_SRC_FIXED_STACK);`.

1. **Mode-Exit Cleanup (`line 2383`):**
   Update guard:
   ```c
   if (!harmonyScaleMode && !harmonyChordMode && !fixedStackMode && s->harmonyHeld)
   ```
   So leaving `Fixed Stack` cleanly releases all stacked voices, clears `harmonyPanActive`, and restores user `glideMs`!
   Also guard switching **between** `Fixed Stack` and `Scale`/`MIDI Chord` cleanly: track `int prevFixedStack;` on `PL_Instance` (reset to `0` on `create`/`reset`), and if `fixedStackMode != s->prevFixedStack` while `s->harmonyHeld`, clear stale harmony/stack voices/pans cleanly before entering the new mode.

2. **Fixed Stack Voice & Pan Resolution Helper (pure C11, stack-only, zero alloc):**
   ```c
   static int resolve_fixed_stack(const int slots8[PL_STACK_MAX_SLOTS],
                                  int fillToMax, int maxVoices,
                                  int outOffsets[PL_MAX_VOICES],
                                  int outNotes[PL_MAX_VOICES],
                                  float outFactors[PL_MAX_VOICES],
                                  float outPans[PL_MAX_VOICES])
   ```
   Algorithm:
   1. Clamp `maxVoices` to `[1, PL_MAX_VOICES]`.
   2. Collect active slots `active[0..nAct-1]` for `k = 0..7` where `slots8[k] > PL_STACK_SLOT_OFF` (clamped to `[-24, +24]`).
   3. If `nAct == 0`: return `0` (all slots `Off` → wet stack stays silent!).
   4. Determine voice count `nOut`:
      - If `fillToMax != 0`: `nOut = maxVoices;` (fills round-robin: `outOffsets[v] = active[v % nAct]` for `v = 0..nOut-1`).
      - Else: `nOut = (nAct < maxVoices) ? nAct : maxVoices;` (`outOffsets[v] = active[v]`).
   5. For each `v = 0..nOut-1`:
      - `outNotes[v]   = pl_clamp(60 + outOffsets[v], 0, 127);`
      - `outFactors[v] = exp2f((float)outOffsets[v] / 12.0f);`
   6. **Symmetric Stereo Panning (`outPans[0..nOut-1]`):**
      - If `nOut == 1`: `outPans[0] = 0.0f;`
      - Else: build index permutation `order[0..nOut-1]` sorted stably by `(outOffsets[idx], idx)` (simple insertion sort on at most 16 elements — O(N²), max 120 comparisons, zero alloc, deterministic!).
      - Assign linear symmetric pan by sorted rank `r = 0..nOut-1`:
        `outPans[order[r]] = -1.0f + 2.0f * (float)r / (float)(nOut - 1);`
      - Properties:
        - Exact `0.0` for `N = 1`.
        - Exact `mean = 0.0` for every `N = 2..16`.
        - For **Unison** (all `0 st`): evenly spreads `[-1..+1]` across the stereo field, pairing naturally with WP-98's alternating `kFormantBase16` (`V0` darker Left, `V1` brighter Right for `N = 2`, balanced mix on both sides for `N = 4..16`!).
        - For **Octaver / Power / Organ**: low voices pan left, high voices pan right (smoothly scaled by `Spread 0..100 %`; at `Spread = 0 %` all collapse to mono center!).

3. **Dispatch Branch (`else if (fixedStackMode)` in `pl_instance_process`):**
   - Read `maxVoices` (`1..PL_MAX_VOICES`), `slots8[0..7]` from `PL_PARAM_STACK_SLOT_1..8`, `fillToMax` from `PL_PARAM_STACK_FILL`, `semis = block_semitones(s) + pl_bend_get_semis(&s->bend)`.
   - Set `dry_wet`, `pitch_offset_semitones(s->polySwap, semis)`, and **`glide_ms(s->polySwap, bget(s, PL_PARAM_GLIDE_MS))`** (user's glide applies smoothly when moving master `Pitch` or changing a slot!).
   - Process MIDI events `sel[0..nSel-1]`: `ALL_NOTES_OFF` triggers reset (`stackReset = 1`), `MOD_WHEEL` / `CHANNEL_PRESSURE` / `POLY_AFTERTOUCH` forward to `s->polySwap` exactly like `Free`.
   - If `stackReset || doPanic`: `pl_poly_swap_clear_harmony_voices` + `pl_poly_swap_clear_harmony_pans`, `s->harmonyHeld = 0`.
   - Call `nApply = resolve_fixed_stack(...)`.
   - If `nApply > 0`:
     - `pl_poly_swap_set_harmony_voices(s->polySwap, nApply, stackNotes, stackFactors);`
     - `pl_poly_swap_set_harmony_pans(s->polySwap, nApply, stackPans);`
     - If `pl_bend_is_active(&s->bend)`: `pl_poly_swap_snap_factors(s->polySwap);`
     - `s->harmonyHeld = 1;`
   - Else (all 8 slots `Off`):
     - If `s->harmonyHeld`: `pl_poly_swap_clear_harmony_voices(s->polySwap); pl_poly_swap_clear_harmony_pans(s->polySwap); s->harmonyHeld = 0;`
   - Call `run_held_poly_block(s, in, out, nOut, nSamples);`.
   - Notice: because `pl_poly_engine_set_harmony_voices` sets `vo->factorOverrideValid = 1`, `voice_target_factor_note_v` automatically multiplies `vo->factorOverride` (`2^(slotOffset/12)`) by `pitchOffsetSemis` (`masterPitch + pitchBend`) AND adds Mod-Wheel Vibrato + Humanizer Pitch Drift/Scoop, while `pl_poly_engine_process` applies Humanizer Micro-Timing, Voice Dynamics, and WP-98 Per-Voice Formant Spread!

---

## 4. DPF UI, Viz Badge, Factory Preset & JUCE Binding

### 4.1 DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`)
1. **`DeckHarmony` (`line 2674`) — Dedicated Fixed Stack View when `srcNow == PL_SRC_FIXED_STACK (6)`:**
   - **Left Card (`##hmA`, `"FIXED STACK & PRESETS"`, accent `t.emerald`, badge `"ACTIVE"`):**
     - **5 One-Click Quick-Presets** in a clean single row (`segButton`, pure UI shortcuts):
       | Button | Slots `1..8` (`-25` = `Off`) | `Fill to Max Voices` |
       |---|---|---|
       | `Unison` | `0, Off, Off, Off, Off, Off, Off, Off` | **On (`1`)** |
       | `Octaver` | `-12, 0, +12, Off, Off, Off, Off, Off` | **Off (`0`)** |
       | `Power` | `-12, 0, +7, +12, Off, Off, Off, Off` | **Off (`0`)** |
       | `Organ` | `-12, 0, +7, +12, +19, +24, Off, Off` | **Off (`0`)** |
       | `Clear` | `0, Off, Off, Off, Off, Off, Off, Off` | **Off (`0`)** |
     - **`Fill to Max Voices` toggle** (`drawParamControl(PL_PARAM_STACK_FILL, t.emerald, cw)`).
     - **Live active-voice summary:** e.g. `"Active: 6 / 6 voices (Fill from 1 slot: 0 st)"` or `"Active: 3 / 8 voices (-12, 0, +12 st)"` or `"All slots Off (wet silent)"` — plus muted tip `"0 ms extra sync · combine with Humanize, Formant Spread & Stereo Spread"`.
   - **Right Card (`##hmB`, `"VOICE OFFSETS (-24..+24 st)"`, accent `t.emerald`):**
     - **Compact 2×4 Grid (`V1..V8`)** matching the exact ergonomics of Custom Choir (`lines 2900–2934`), fitting cleanly without scrollbars even at compact card height:
       - Each cell shows `V1`..`V8` + an interactive stepper/combo or drag-int control for `PL_PARAM_STACK_SLOT_1..8`:
         - Displays **`Off`** when value == `-25`, **`0 st`** when `0`, **`+7 st`** / **`-12 st`** otherwise.
         - Recommended control: compact **Combo** (50 items: `"Off"`, `"-24 st"`, ..., `"0 st"`, ..., `"+24 st"`, with mouse-wheel / click-pick) OR compact **`[-]` value `[+]` / DragInt** with right-click or double-click toggle `Off`/`0`. A **compact Combo** (or `DragInt` with `[-]`/`[+]` — wait: Combo with `"Off"`, `"-24"`, ..., `"0"`, ..., `"+24"` matches Custom Choir's exact ImGui style AND lets users pick exact musical intervals like `-12`, `+7`, `+12` cleanly in one click, while also supporting scrolling!). Even better: clicking a compact **Combo** whose labels are `"Off"`, `"-24 st"`, ..., `"+24 st"` (with a tiny helper `stackSlotLabel(int val)`) is fast, readable, and visually identical to the rest of PitchLab!
       - Highlight active cells (value > `-25`) with subtle emerald tint/text and `Off` cells in muted text so the active stack is readable at a glance.
   - **Hint when NOT in `Fixed Stack` / `Scale` / `MIDI Chord`:** update the existing muted hint in `DeckHarmony` to mention `Scale`, `MIDI Chord`, or `Fixed Stack`.
2. **Detection Deck Auto-Sync Readout (`line 3411`):**
   - Update condition to `!(src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK || ((src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY) && ref == PL_REF_FIXED_A4))` so `Detector Sync = Auto` accurately reports `0 ms (no detection needed)` for `Fixed Stack`!
3. **Exhaustive Switch & Helper Sites in `PitchLabDpfUI.cpp`:**
   - Tooltips (`paramTooltip`), `formatParamValue` (format `-25` as `"Off"`, otherwise `"%+d st"` / `"0 st"`), `paramsForDeckTab` (`DeckHarmony` includes `PL_PARAM_STACK_SLOT_1..8` and `PL_PARAM_STACK_FILL`), and Parameter Matrix (`80`).
4. **Piano-Roll Viz Badge (`hosts/dpf/DpfVizStage.cpp`, `line 1089`):**
   - Add `else if (pitchMode == PL_SRC_FIXED_STACK)` showing a compact emerald badge e.g. `"Fixed Stack · 6v"` (or `"Fixed Stack · Unison (6v)"` when all active slots equal `0 st`).

### 4.2 New Factory Preset (`hosts/dpf/DpfPresets.cpp`)
Add 1 new factory preset (total `6 -> 7` factory presets) right after `Scale SATB & Beatbox`:
- **`"Unison Vocal Chorus"`**:
  - `PL_PARAM_PITCH_SOURCE = 6.0` (`Fixed Stack`)
  - `PL_PARAM_STACK_SLOT_1 = 0.0`, `PL_PARAM_STACK_SLOT_2..8 = -25.0`, `PL_PARAM_STACK_FILL = 1.0`
  - `PL_PARAM_MAX_VOICES = 6.0`, `PL_PARAM_VOICE_MIX = 1.0` (`1/sqrt(N)`)
  - `PL_PARAM_ENGINE_MOTOR = 0.0` (`Phase Vocoder`), `PL_PARAM_FFT_SIZE = 2.0` (`4096`), `PL_PARAM_OVERSAMPLING = 0.0` (`4x`), `phaseLockMode = 1`
  - `PL_PARAM_FORMANT_MODE = 1.0` (`Preserve`)
  - `PL_PARAM_HUMANIZE_AMOUNT = 55.0`, `PL_PARAM_HUMANIZE_TIMING_MS = 14.0`, `PL_PARAM_HUMANIZE_DETUNE_CENTS = 11.0`, `PL_PARAM_HUMANIZE_SCOOP = 25.0`, `PL_PARAM_HUMANIZE_DYNAMICS = 30.0`, `PL_PARAM_HUMANIZE_FORMANT_SPREAD = 4.0`
  - `PL_PARAM_SPREAD = 75.0`, `PL_PARAM_GLIDE_MS = 40.0`, `PL_PARAM_DRY_WET = 75.0`
- Update any factory-preset count check in `tests/dpf_presets_test.cpp` (`6 -> 7`) and verify sparse legacy presets (71 params) load with safe defaults (`stackSlot1 = 0`, `stackSlot2..8 = -25`, `stackFill = 1`).

### 4.3 JUCE Minimal Binding (`src/gui/PluginEditor.{h,cpp}`)
- Bind `"stackSlot1"`..`"stackSlot8"` and `"stackFill"` in `PluginEditor.{h,cpp}` (compact array of 8 sliders + 1 toggle button + attachments) so `tests/ui_param_coverage.py` passes **80/80**.

### 4.4 Docs Update
- `docs/PARAMETERS.md`: regenerate via `python3 scripts/gen_parameters_doc.py`.
- `docs/SIGNAL_PATHS.md`: add `Fixed Stack` (`PL_SRC_FIXED_STACK`) to the Pitch Mode routing overview (detection-free, `0 ms` Auto Sync, `1..Max Voices` stacked offsets).

---

## 5. Tests & Verification Gates

### 5.1 New Test Target `tests/fixed_stack_test.c` (register in `tests/CMakeLists.txt`, label `core`)
- **`FS1` (Zero-Latency & Detection-Free):** Configure `PL_SRC_FIXED_STACK` with `Detector Sync = Auto` and `Vocal`/`Bass` profiles -> verify `pl_instance_latency()` equals base motor latency (`0 ms` extra sync latency, identical to `Free`) and audio processes with identical pitch shift on a non-pitched / multi-harmonic signal where pitch detection is unvoiced!
- **`FS2` (Slot Offsets, `Fill to Max Voices`, `All Off` Silence & Master Transpose):**
  - `Octaver` (`-12, 0, +12`, `Fill = Off`, `Max Voices = 8`): verify exactly `3` active voices with factors `0.5, 1.0, 2.0`.
  - `Unison` (`0`, `Fill = On`, `Max Voices = 8` and `16`): verify exactly `8` and `16` active voices, all with factor `1.0`.
  - Round-robin `Fill = On` (`0, +12`, `Max Voices = 6`): verify `3` voices at `1.0` and `3` voices at `2.0`.
  - Master `Pitch = +5 st`: verify all active voice factors multiply cleanly by `2^(5/12)`.
  - All 8 slots `Off` (`-25`): verify `0` active voices and clean silence on wet (`Dry/Wet = 100 %`), zero NaN/Inf.
- **`FS3` (Symmetric Stereo Spread in Unison):**
  - `Unison` (`0`, `Fill = On`, `Max Voices = 4`, `Spread = 100 %`, `Humanize = 60 %`, `Formant Spread = 4 %`, `Formant Mode = Preserve`, stereo): verify `L` and `R` channels are BOTH non-zero, significantly decorrelated (`L != R`, `rms(L - R) > 0.05 * rms(L + R)`), balanced (`|rms(L) - rms(R)|` small), and `0` NaN/Inf!
  - `Spread = 0 %`: verify `L` and `R` are identical (exact mono collapse).
- **`FS4` (Mode Transitions & Live-Smoke RT-Check):**
  - Switch `Free -> Fixed Stack -> Scale -> MIDI Poly -> Fixed Stack -> Free` across block sizes `1, 64, 128, 512`, `All Notes Off` panic, and 16-voice Unison + WP-98 Formant Spread under `PL_RT_CHECK`: verify `0` audio-thread allocations, `0` hanging voices, `0` NaN/Inf.

### 5.2 Update Existing Contract Tests
- `tests/params_test.c`: expect `PL_PARAM_COUNT == 80`, verify `pitchSource` has 7 choices ending in `"Fixed Stack"`, verify `PL_PARAM_STACK_SLOT_1..8` and `PL_PARAM_STACK_FILL` metadata.
- `tests/router_test.c` / `tests/mix_test.c` (if exhaustive on `PL_SRC_*`): include `PL_SRC_FIXED_STACK`.
- `tests/detector_sync_test.c`: add assertion that `PL_SRC_FIXED_STACK` gets `0 ms` extra sync latency in `Auto` mode.
- `tests/dpf_presets_test.cpp`: update factory preset count (`6 -> 7`), verify `"Unison Vocal Chorus"` round-trip and 71→80 sparse preset backward compatibility.
- `tests/dpf_adapter_test.cpp`: verify parameter count `80` and `PL_SRC_FIXED_STACK` round-trip.

### 5.3 Mandatory Verification Checklist (Before Handoff / Review)
- [ ] Core build without JUCE (`build-core`) green, warning-free.
- [ ] Core tests (`ctest --test-dir build-core -L core --output-on-failure`): `fixed_stack`, `humanize_test`, `formant_humanize`, `detector_sync`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `router`, `state`, `offline_render`, `instance_render`, `staccato_dynamics` all **PASS** (zero audio golden diffs; only the 4 pre-existing unrelated failures allowed).
- [ ] `python3 tests/ui_param_coverage.py`: **80/80 PASS**.
- [ ] DPF build & tests (`make dpf && make test-dpf`, plus `dpf_presets` & `dpf_viz`): **PASS**.
- [ ] ASan/UBSan clean on `fixed_stack`, `params_contract`, `detector_sync`, `dpf_adapter`, `dpf_presets`; TSan clean on `fixed_stack`.
- [ ] Headless DPF UI screenshots in `tmp/wp99_ui/` using safe Xvfb display `:95` (NEVER `:99..:106`!) showing:
  1. `Harmony` deck in `Fixed Stack` mode (`Unison` default / `Fill = On` + live voice summary + 5 quick-presets + 2×4 slot grid)
  2. `Harmony` deck in `Fixed Stack` mode after clicking `Organ` preset (`-12, 0, +7, +12, +19, +24`)
  3. Factory preset `Unison Vocal Chorus` loaded (confirming clean layout, no clipping/overlap).
- [ ] Report exact `git diff tests/baseline/params_golden.txt`.
