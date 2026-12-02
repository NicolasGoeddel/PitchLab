# Implementation Plan — Package WP-81a: Diatonic Scale Harmonizer Engine & Harmony UI Tab

- **Target branch:** Create new branch `feat/package-wp81a-scale-harmonizer` from `main` (`a0bda5c`). Do **not** push.
- **Goal:** Implement the complete pure-C11 Diatonic Harmony Engine (`pl_harmony.{h,c}`) with a rich music-theory Scale & Voicing library, fixed voice-role slots, 30-cent pitch hysteresis, `Follow Vibrato` vs. `Quantized` tracking, full integration into `pl_params` / `pl_router` / `pl_instance` / `pl_poly_engine`, AND the new **Harmony** UI tab + Quick-Bar `Pitch Mode` dropdown + Piano-Roll scale highlights.
- **Forward-compatibility with `WP-81b` (MIDI Chord Detection):** Design `pl_harmony` around a generic **12-bit pitch-class grid** (`uint16_t gridMask`, `int rootPc`, `int bassPc`) so `WP-81b` can later feed detected MIDI chords (`Cm`, `E7b5`, slash chords `C/E`) directly into the exact same voicing/voice-slot engine without duplicating logic.
- **Hard constraints (`AGENTS.md`):**
  - `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`: **pure C11 only**, zero host/JUCE/DPF includes, zero audio-thread allocations/locks/logs.
  - **Existing parameter IDs and choice indices `0..3` remain 100 % unchanged** (preset compatibility!). Append new choice (`Scale` = index `4`) at the end of `PL_PARAM_PITCH_SOURCE`, and append the 4 new `PL_PARAM_HARMONY_*` parameters strictly at the end of `PL_ParamId` before `PL_PARAM_COUNT`.
  - **Audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`)** for all existing modes `0..3` must remain **100 % bit-identical**.
  - **Zero changes** to `third_party/DPF/`.
  - **Do not commit** anything from `tmp/` or `build*/`.
  - Update `tests/baseline/params_golden.txt`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, and explicitly report the exact `params_golden.txt` diff.

---

## Workstream 1 — Pure-C11 Harmony Module (`src/core/pl_harmony.{h,c}`)

Create `src/core/pl_harmony.h` and `src/core/pl_harmony.c` (add to `pl_core` in `CMakeLists.txt`), plus dedicated unit test `tests/harmony_test.c` registered in `tests/CMakeLists.txt` (`ctest` label `core`).

### 1.1 Scales (`PL_HarmonyScale`, 12 music-theory scales)
12-bit pitch-class masks relative to `C = 0` (bit `k` = semitone offset `k` from root, rotated by `keyRoot` `0..11` mod 12):
- `0`: `Major` (`Ionian`) — `{0, 2, 4, 5, 7, 9, 11}`
- `1`: `Natural Minor` (`Aeolian`) — `{0, 2, 3, 5, 7, 8, 10}`
- `2`: `Harmonic Minor` — `{0, 2, 3, 5, 7, 8, 11}`
- `3`: `Melodic Minor` — `{0, 2, 3, 5, 7, 9, 11}`
- `4`: `Dorian` — `{0, 2, 3, 5, 7, 9, 10}`
- `5`: `Phrygian` — `{0, 1, 3, 5, 7, 8, 10}`
- `6`: `Lydian` — `{0, 2, 4, 6, 7, 9, 11}`
- `7`: `Mixolydian` — `{0, 2, 4, 5, 7, 9, 10}`
- `8`: `Locrian` — `{0, 1, 3, 5, 6, 8, 10}`
- `9`: `Major Pentatonic` — `{0, 2, 4, 7, 9}`
- `10`: `Minor Pentatonic` — `{0, 3, 5, 7, 10}`
- `11`: `Blues` — `{0, 3, 5, 6, 7, 10}`

Helper: `uint16_t pl_harmony_scale_mask(int keyRoot, PL_HarmonyScale scale);`

### 1.2 Musical Voicings (`PL_HarmonyVoicing`, 10 voicings) & Fixed Voice Roles
Define `PL_HarmonyRole`:
`PL_HROLE_NONE = 0`, `PL_HROLE_BASS`, `PL_HROLE_LOW_6TH`, `PL_HROLE_LOW_3RD`, `PL_HROLE_LOW_2ND`, `PL_HROLE_HIGH_2ND`, `PL_HROLE_HIGH_3RD`, `PL_HROLE_HIGH_5TH`, `PL_HROLE_HIGH_7TH`, `PL_HROLE_OCTAVE_UP`.

Define 10 musical voicings (degree offsets are diatonic steps inside `gridMask`, octave shifts are exact `±12` semitones):
- `0`: `3rd Above` — `[+2 steps (High 3rd)]` (1 voice)
- `1`: `3rd Below` — `[-2 steps (Low 3rd)]` (1 voice)
- `2`: `5th / Power` — `[+4 steps (High 5th)]` (1 voice)
- `3`: `Octave Bass` — `[-12 st (Bass)]` (1 voice)
- `4`: `3rd + 5th Above` — `[+2 steps (High 3rd), +4 steps (High 5th)]` (2 voices)
- `5`: `Triad Close` — `[-2 steps (Low 3rd), +2 steps (High 3rd)]` (2 voices framing melody)
- `6`: `Triad + Bass` — `[-12 st (Slot 0 Bass), -2 steps (Slot 1 Low 3rd), +2 steps (Slot 2 High 3rd)]` (3 voices)
- `7`: `Triad Open (Drop-2)` — `[-5 steps (Slot 0 Low 6th), +2 steps (Slot 1 High 3rd), +4 steps (Slot 2 High 5th)]` (3 wide-spread voices)
- `8`: `4-Part 7th` — `[-12 st (Slot 0 Bass), -2 steps (Slot 1 Low 3rd), +2 steps (Slot 2 High 3rd), +6 steps (Slot 3 High 7th)]` (4 voices)
- `9`: `Cluster` — `[-12 st (Slot 0 Bass), -1 step (Slot 1 Low 2nd), +1 step (Slot 2 High 2nd), +2 steps (Slot 3 High 3rd)]` (4-voice tight modern vocal cluster)

*(Note: For 5-note Pentatonic scales, stepping `±2` yields a clean pentatonic neighbor; stepping `±4` / `±5` / `±6` wraps octaves naturally inside `gridMask` so every generated pitch stays 100 % inside the active scale!)*

### 1.3 Core Resolver API (`PL_HarmonyState` + `PL_HarmonyResult`)
```c
typedef struct {
    int   lockedMidi;     /* quantized input MIDI note with hysteresis (-1 = none) */
    int   initialized;
} PL_HarmonyState;

typedef struct {
    int      nVoices;                       /* 0..PL_MAX_VOICES (clamped to maxVoices) */
    int      targetMidi[PL_MAX_VOICES];     /* quantized target MIDI note per voice */
    float    factor[PL_MAX_VOICES];         /* pitch-shift factor per voice */
    uint8_t  role[PL_MAX_VOICES];           /* PL_HarmonyRole per voice */
    uint16_t activeMask;                    /* 12-bit scale/chord mask used */
} PL_HarmonyResult;

void pl_harmony_init(PL_HarmonyState* st);
void pl_harmony_reset(PL_HarmonyState* st);
void pl_harmony_resolve_grid(PL_HarmonyState* st,
                             float inputMidiF,
                             uint16_t gridMask,
                             int rootPc,
                             int bassPc,
                             PL_HarmonyVoicing voicing,
                             int quantizedTrack,   /* 0 = Follow Vibrato, 1 = Quantized */
                             int maxVoices,
                             PL_HarmonyResult* out);
const char* pl_harmony_role_short(uint8_t role);   /* e.g. "Bass", "-3rd", "+3rd", "+5th" */
```

### 1.4 Pitch Hysteresis & Vibrato Math (Critical Musicality Detail!)
- **30-cent deadband hysteresis:**
  - If `!st->initialized`, set `st->lockedMidi = (int)lroundf(inputMidiF); st->initialized = 1;`.
  - Otherwise, only update `st->lockedMidi = (int)lroundf(inputMidiF)` when `fabsf(inputMidiF - (float)st->lockedMidi) > 0.65f` (0.50 midpoint + 0.15 semitone = 30-cent hysteresis band).
- **Scale snapping & stepping:**
  - Snap `st->lockedMidi` to the nearest allowed pitch class in `gridMask` (preferring upward on exact tie, or preserving direction from previous note).
  - Step `degreeOffset` allowed pitch classes up/down in `gridMask` (for octave-bass slots, simply `st->lockedMidi - 12`, snapped if `bassPc >= 0` in future chord mode).
  - Clamp `targetMidi[v]` to `[12, 108]` (`C0..C8`).
- **Factor calculation:**
  - **`Follow Vibrato` (`quantizedTrack == 0`, default):**
    `semitoneShift = (float)(targetMidi[v] - st->lockedMidi);`
    `factor[v] = powf(2.0f, semitoneShift / 12.0f);`
    *(Preserves natural singer vibrato, pitch scoops, and phrasing on every harmony voice!)*
  - **`Quantized` (`quantizedTrack == 1`):**
    `semitoneShift = (float)targetMidi[v] - inputMidiF;`
    `factor[v] = powf(2.0f, semitoneShift / 12.0f);`
    *(Snaps every harmony voice tightly to exact equal temperament!)*
  - Guard `factor[v]` to `[0.25f, 4.0f]` and finite.

---

## Workstream 2 — Parameter Descriptor, Router & Core Integration

### 2.1 `src/midi/pl_factor_resolver.h`, `src/core/pl_router.c`, `src/dsp/pl_mix.c`
1. In `src/midi/pl_factor_resolver.h`: append `PL_SRC_HARMONY_SCALE = 4` to `PL_PitchSource` (indices `0..3` unchanged!).
2. In `src/core/pl_router.c`: add `case PL_SRC_HARMONY_SCALE:` in `pl_router_legacy_mask()` returning the same audio-driven routing mask as `PL_SRC_FREE` (`IN1 -> DET1`, `IN1 -> ENGINE -> MIX -> OUT`, `IN1 -> MIX`, `DET1 -> MIDIOUT`, `det2_used = 0`, `gate_from_notes = 0`).
3. In `src/dsp/pl_mix.c` (and `pl_factor_resolver.c`): handle `case PL_SRC_HARMONY_SCALE:` cleanly (no gate from MIDI notes; dry/wet handled by `PL_PolyEngine` just like `FREE`).

### 2.2 Parameters (`src/core/pl_params.{h,c}`)
1. Append `"Scale"` (index `4`) to `kPitchSourceChoices[]` and update `PL_PARAM_PITCH_SOURCE` `max` from `3.0` to `4.0`, `nChoices` from `4` to `5`.
2. Append 4 new parameters at the end of `PL_ParamId` (before `PL_PARAM_COUNT`, total **`39`** parameters):
   - `PL_PARAM_HARMONY_KEY`: `"harmonyKey"`, `"Key"`, `CHOICE`, `0..11`, def `0`, automatable `1`, choices `{"C","C#","D","Eb","E","F","F#","G","Ab","A","Bb","B"}`, target `PL_TARGET_POLY_ENGINE`, group `"Harmony"`
   - `PL_PARAM_HARMONY_SCALE`: `"harmonyScale"`, `"Scale"`, `CHOICE`, `0..11`, def `0`, automatable `1`, choices `{"Major","Natural Minor","Harmonic Minor","Melodic Minor","Dorian","Phrygian","Lydian","Mixolydian","Locrian","Major Pentatonic","Minor Pentatonic","Blues"}`, target `PL_TARGET_POLY_ENGINE`, group `"Harmony"`
   - `PL_PARAM_HARMONY_VOICING`: `"harmonyVoicing"`, `"Voicing"`, `CHOICE`, `0..9`, def `5` (`"Triad Close"`), automatable `1`, choices `{"3rd Above","3rd Below","5th / Power","Octave Bass","3rd + 5th Above","Triad Close","Triad + Bass","Triad Open","4-Part 7th","Cluster"}`, target `PL_TARGET_POLY_ENGINE`, group `"Harmony"`
   - `PL_PARAM_HARMONY_TRACK`: `"harmonyTrack"`, `"Voice Pitch"`, `CHOICE`, `0..1`, def `0` (`"Follow Vibrato"`), automatable `1`, choices `{"Follow Vibrato","Quantized"}`, target `PL_TARGET_POLY_ENGINE`, group `"Harmony"`
3. Provide clean Studio-English `doc` strings for all 4 parameters.
4. Keep JUCE adapter & `ui_param_coverage` green:
   - Bind the 4 new Choice parameters in `src/gui/PluginEditor.{h,cpp}` (compact ComboBoxes) and handle them cleanly in `src/PluginProcessor.cpp` (if a `-Wswitch` covers `PL_ParamId`).
5. Sync contract & docs:
   - Regenerate `tests/baseline/params_golden.txt` (`PL_UPDATE_BASELINES=1`).
   - Regenerate `docs/PARAMETERS.md` (`python3 scripts/gen_parameters_doc.py`).
   - Update `docs/SIGNAL_PATHS.md` for `PL_SRC_HARMONY_SCALE`.
   - Update `tests/params_test.c` (count `39` + new choice checks) and `tests/dpf_adapter_test.cpp` (count `39`).

### 2.3 Multi-Voice Harmony Path in `PL_PolyEngine` / `PL_PolySwap` / `PL_Instance`
1. Add a clean, allocation-free helper on `PL_PolyEngine` (`pl_poly_engine_set_harmony_voices`) and `PL_PolySwap` (`pl_poly_swap_set_harmony_voices`):
   ```c
   void pl_poly_engine_set_harmony_voices(PL_PolyEngine* eng,
                                          int nVoices,
                                          const int* targetNotes,
                                          const float* factors);
   ```
   - For `v = 0 .. nVoices - 1` (clamped to `eng->maxVoices`):
     - If voice `v` is `IDLE` or `RELEASING`/`STEALING`, activate voice `v` smoothly (using existing warmup/priming fade — zero click!).
     - Set `vo->note = targetNotes[v]`, `vo->factorOverride = factors[v]`, `vo->factorOverrideValid = 1`.
     - Update pan target cleanly via the existing pitch-based Stereo Spread helper so harmony voices spread nicely across the stereo field!
   - For `v = nVoices .. PL_MAX_VOICES - 1`:
     - If voice `v` is currently active/priming, transition it cleanly to `PL_VOICE_RELEASING` (20 ms fade out, zero click!) and clear `vo->factorOverrideValid = 0` once idle.
   - Add a companion `pl_poly_swap_clear_harmony_voices(PL_PolySwap* s)` called when leaving `PL_SRC_HARMONY_SCALE` (releases harmony voices and clears all `factorOverrideValid = 0` so `FREE` / `Sidechain` / `MIDI` modes never inherit stale overrides!).
2. In `src/core/pl_instance.{h,c}`:
   - Embed `PL_HarmonyState harmonyState;` and `PL_HarmonyResult lastHarmony;` in `PL_Instance` (reset on `prepare`/`reset`/mode entry).
   - Update mode clamping (`PL_SRC_FREE .. PL_SRC_HARMONY_SCALE`) everywhere `PL_SRC_MIDI_POLY` was the upper bound!
   - Add `harmonyScaleMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_HARMONY_SCALE) && s->polySwap != NULL && s->polyPrepared;`.
   - On mode exit (`!harmonyScaleMode && s->harmonyHeld`): call `pl_poly_swap_clear_harmony_voices(s->polySwap)` and reset `s->harmonyHeld = 0`.
   - Inside `if (harmonyScaleMode)`:
     - Read `key`, `scale`, `voicing`, `track`, `maxVoices`, `dryWet`, `pitchOffset + pitchBend` from block snapshot.
     - Process incoming CC1 (`Mod Wheel`) and `Aftertouch` events identically to `FREE`/`REFERENCE` (so vibrato/aftertouch expression works in Scale Harmony mode too!).
     - When `s->frame.voiced && s->frame.f0 > 0.0f`: compute `inputMidiF = 69.0f + 12.0f * log2f(f0 / a4)` and call `pl_harmony_resolve_grid(...)` to update `s->lastHarmony`.
     - When `!voiced` (brief consonant/pause): keep `s->lastHarmony` frozen (if previously initialized; before first voiced tone, use neutral `1.0f` factors on the voicing's slot count) so voices never jump during consonants!
     - Apply `pl_poly_swap_set_dry_wet`, `pl_poly_swap_set_pitch_offset_semitones(semis)`, and `pl_poly_swap_set_harmony_voices(s->polySwap, nVoices, targetMidi, factors)` + run `run_held_poly_block(...)`!
   - **Additive UI telemetry in `PL_UiState` (`src/core/pl_instance.h`):**
     - Add `uint16_t harmonyMask;` (12-bit active pitch-class mask, `0` when not in harmony mode) and `uint8_t harmonyRole[PL_MAX_VOICES];` (`PL_HarmonyRole` per active voice slot), published via relaxed atomics — zero audio impact!

---

## Workstream 3 — DPF UI: Quick-Bar `Pitch Mode` Dropdown, 6th Deck Tab `Harmony` & Piano-Roll Scale Highlight (`hosts/dpf/`)

1. **Quick-Bar `PITCH MODE` (`hosts/dpf/PitchLabDpfUI.cpp`):**
   - Replace the 4-cell `qbSource` segmented bar with a clean **`ImGui::Combo("##qbSource", ...)`** reading choices directly from `pl_params_at(PL_PARAM_PITCH_SOURCE)` (`Free`, `Sidechain`, `MIDI Mono`, `MIDI Poly`, `Scale`) — matches `PITCH ENGINE` and `BEATBOX BYPASS` right beside it and scales cleanly to `MIDI Chord` in `WP-81b`!
   - Update `DeckVoices` (`Voices & Mix`) to also use `drawLabeledCombo` (or auto via `drawParamControl`, since `nChoices == 5 > 4` already selects Combo automatically!).
2. **New 6th Deck Tab: `Harmony` (`PitchLabDpfUI.{hpp,cpp}`):**
   - Deck tabs (`DeckCount = 6`):
     - Full: `"Engine"`, `"Formant & Beatbox"`, `"Harmony"`, `"Voices & Mix"`, `"MIDI & Expr"`, `"Detection"`
     - Narrow (`< 980 px`): `"Engine"`, `"Formant"`, `"Harmony"`, `"Voices"`, `"MIDI"`, `"Detect"`
   - **Left card (`KEY & SCALE`, accent `t.emerald`):**
     - `Key` (`PL_PARAM_HARMONY_KEY` — combo `C..B`)
     - `Scale` (`PL_PARAM_HARMONY_SCALE` — combo 12 scales)
     - Compact **12-note visual scale strip** (`C C# D Eb E F F# G Ab A Bb B`) showing the active notes of the chosen Key + Scale highlighted in emerald (root note highlighted brighter / outlined) — instant musical clarity!
     - *(Note: When `Pitch Mode != Scale`, keep controls editable so users can pre-configure their key/scale, with a subtle muted badge `"Select Pitch Mode: Scale"` or live `"Active"` emerald badge when `Pitch Mode == Scale`!)*
   - **Right card (`VOICING & FEEL`, accent `t.emerald`):**
     - `Voicing` (`PL_PARAM_HARMONY_VOICING` — combo 10 voicings)
     - `Voice Pitch` (`PL_PARAM_HARMONY_TRACK` — 2-cell segmented `Follow Vibrato | Quantized`)
     - Compact **Active Voice Roles readout** (e.g. `S0 Bass (E2) · S1 -3rd (C#3) · S2 +3rd (G#3)`, updating live from `ui_.harmonyRole[]` + `ui_.voiceNote[]` — and clean hint about `Dry/Wet` mixing lead + harmonies!).
   - Add rich musician-friendly `?` quick-help popovers + Help modal entries for all 4 new Harmony parameters!
3. **Signal Chain Card 3 (`3. Pitch & Voices`):**
   - When `Pitch Mode == Scale`:
     - Main line: `"Scale · %s %s"` (e.g. `"Scale · C Major"` or `"Scale · E Nat. Min"`, truncated cleanly inside clip rect) + `" · %d/%d"` active/max voices.
     - Sub line: `"%s · Glide %d ms"` (voicing name + glide).
     - Clicking Card 3 jumps directly to `DeckHarmony` when `Pitch Mode == Scale` (and `DeckVoices` otherwise)!
4. **Piano-Roll (`hosts/dpf/DpfVizStage.cpp`):**
   - When `ui.harmonyMask != 0` (Scale Harmony active):
     - Subtle **scale-tone tint** on the left piano keys belonging to `ui.harmonyMask` (e.g. faint `ac(t.emerald, 0.14f)` on scale keys, subtle `2 px` emerald dot on the key root — never overpowering active played/voiced key highlights!).
     - Compact muted badge in the top-left of the timeline (e.g. `"C Major · Triad Close"`, drawn cleanly inside `trr` with `8 px` padding).
   - All generated harmony voice curves render automatically via our existing `Voices` layer (`ui.voiceFactor[]` from I.4)!

---

## Step 4 — Verification Gate (Unit Tests, Sanitizer, Audio Regression & Headless Screenshots)

1. **New C11 unit test `tests/harmony_test.c` (`ctest` label `core`):**
   - `H1`: Scale masks verified for all 12 scales across transposed keys (exact pitch-class bitmasks, e.g. C Major, A Natural Minor, E Harmonic Minor, D Dorian, G Blues).
   - `H2`: Diatonic stepping & voicings verified (`3rd Above` in C Major: `C4 -> E4` (+4 st), `D4 -> F4` (+3 st), `E4 -> G4` (+3 st), `F4 -> A4` (+4 st); `Triad + Bass` places Bass on Slot 0, `-3rd` on Slot 1, `+3rd` on Slot 2; respects `maxVoices` cap).
   - `H3`: 30-cent hysteresis verified (vibrato `±25 cents` around `60.5` does NOT flip `lockedMidi`; crossing `> 0.65` cleanly flips).
   - `H4`: `Follow Vibrato` vs. `Quantized` verified (in `Follow Vibrato`, singing `C4 + 20 cents` shifts `+4.00 st` → `E4 + 20 cents`; in `Quantized`, shifts `+3.80 st` → exact `E4`).
   - `H5`: Chromatic off-scale inputs, extreme pitches (`C0`, `C8`), and `NaN`/`Inf` produce finite, clamped factors in `[0.25, 4.0]`.
2. **DPF & Core Integration Tests:**
   - Update `tests/dpf_adapter_test.cpp` (`DPF1` count = `39`, plus a new `DPF7` or extension verifying `PL_SRC_HARMONY_SCALE` with a 220 Hz `A3` sine in `A Minor` + `Triad + Bass` produces 3 active finite non-silent harmony voices with expected `voiceFactor[]` ratios `0.5` (-12 st), `~0.841` (-3 st), `~1.189` (+3 st) and **0 RT-Guard violations**!).
   - Run `make dpf`, `make test-dpf` (ASan/UBSan PASS).
   - Run `cmake --build build-test --parallel` and:
     ```bash
     ctest --test-dir build-test -R "harmony_test|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure
     ```
   - Verify `make` (JUCE Release build) compiles cleanly with the 4 new parameters.
3. **Safe Headless Screenshot Verification (DISPLAY `< 99` OR `> 106` ONLY — NEVER `:99..:106`!):**
   Capture & inspect in `tmp/wp81a_after/` (using `Xvfb :95` + `vglrun -d egl build-dpf/bin/PitchLab`, terminating ONLY own PIDs):
   - `01_harmony_tab_1140.png` — `Pitch Mode = Scale`, `Harmony` tab active (showing Key/Scale + 12-note scale strip + Voicing + Voice Pitch + active roles, ZERO scrollbar!).
   - `02_piano_scale_voices.png` — Live voice fed into `Pitch Mode = Scale` (`Triad + Bass`) showing distinct continuous harmony voice lines in Piano-Roll + scale-tone key highlights + Card 3 readout!
   - `03_quickbar_dropdown.png` — Quick-Bar `PITCH MODE` dropdown clean alignment at `1140x800` and `760x640`.
   - `04_compact_760.png` — Minimum window size (`760x640`) confirming all 6 Deck tabs fit without clipping or overlap.
4. **Local Commit:**
   - Commit cleanly on `feat/package-wp81a-scale-harmonizer` (zero files from `tmp/`/`build*/`, `third_party/DPF` clean, no `git push`).
   - Explicitly list the `tests/baseline/params_golden.txt` diff (only the 1 appended choice on `pitchSource` + 4 appended `harmony*` rows) in the final report.
