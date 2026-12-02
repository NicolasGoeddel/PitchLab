# Implementation Plan — Package WP-81b: Live MIDI Chord Recognition & Background-Choir Harmonizer

- **Target branch:** Create new branch `feat/package-wp81b-midi-chord-harmonizer` from `main` (`3af0b78`). Do **not** push.
- **Goal:** Complete `WP-81` by adding real-time MIDI chord recognition (`pl_chord_detect.{h,c}`), chord-aware harmonic voicing & slash-bass support in `pl_harmony.{h,c}`, `Pitch Mode = MIDI Chord` (index `5`), `Chord Hold`, live chord display in the `Harmony` tab / Signal Chain Card 3 / Piano-Roll, and full unit + click-free end-to-end tests.
- **Hard constraints (`AGENTS.md`):**
  - `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`: **pure C11 only**, zero host/JUCE/DPF includes, zero audio-thread allocations/locks/logs, zero added audio latency.
  - **Existing parameter IDs and choice indices `0..4` remain 100 % unchanged.** Append `"MIDI Chord"` as choice index `5` on `PL_PARAM_PITCH_SOURCE`, and append `PL_PARAM_HARMONY_CHORD_HOLD` strictly at the end of `PL_ParamId` before `PL_PARAM_COUNT` (total `40` parameters).
  - **Existing modes `0..4` and audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`)** must remain **100 % bit-identical**.
  - **Zero changes** to `third_party/DPF/`; nothing from `tmp/`/`build*/` committed.
  - Update `tests/baseline/params_golden.txt`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, and explicitly report the exact `params_golden.txt` diff.

---

## Workstream 1 — Pure-C11 Live MIDI Chord Detector (`src/core/pl_chord_detect.{h,c}`)

Create `src/core/pl_chord_detect.h` and `src/core/pl_chord_detect.c` (add to `pl_core` in `CMakeLists.txt`), plus unit test `tests/chord_detect_test.c` registered in `tests/CMakeLists.txt` (`ctest` label `core`).

### 1.1 Supported Chord Qualities (`PL_ChordQuality`)
```c
typedef enum {
    PL_CHORD_NONE = 0,
    PL_CHORD_NOTE,       /* single note, e.g. "C" */
    PL_CHORD_5,          /* {0, 7}            -> "5" */
    PL_CHORD_MAJ,        /* {0, 4, 7}         -> "" */
    PL_CHORD_MIN,        /* {0, 3, 7}         -> "m" */
    PL_CHORD_SUS2,       /* {0, 2, 7}         -> "sus2" */
    PL_CHORD_SUS4,       /* {0, 5, 7}         -> "sus4" */
    PL_CHORD_DIM,        /* {0, 3, 6}         -> "dim" */
    PL_CHORD_AUG,        /* {0, 4, 8}         -> "aug" */
    PL_CHORD_6,          /* {0, 4, 7, 9}      -> "6" */
    PL_CHORD_MIN6,       /* {0, 3, 7, 9}      -> "m6" */
    PL_CHORD_MAJ7,       /* {0, 4, 7, 11}     -> "maj7" */
    PL_CHORD_DOM7,       /* {0, 4, 7, 10}     -> "7" */
    PL_CHORD_MIN7,       /* {0, 3, 7, 10}     -> "m7" */
    PL_CHORD_MINMAJ7,    /* {0, 3, 7, 11}     -> "mMaj7" */
    PL_CHORD_MIN7B5,     /* {0, 3, 6, 10}     -> "m7b5" */
    PL_CHORD_DIM7,       /* {0, 3, 6, 9}      -> "dim7" */
    PL_CHORD_7B5,        /* {0, 4, 6, 10}     -> "7b5" */
    PL_CHORD_7SHARP5,    /* {0, 4, 8, 10}     -> "7#5" */
    PL_CHORD_7SUS4,      /* {0, 5, 7, 10}     -> "7sus4" */
    PL_CHORD_ADD9,       /* {0, 2, 4, 7}      -> "add9" */
    PL_CHORD_MINADD9,    /* {0, 2, 3, 7}      -> "m(add9)" */
    PL_CHORD_9,          /* {0, 2, 4, 7, 10}  -> "9" */
    PL_CHORD_MAJ9,       /* {0, 2, 4, 7, 11}  -> "maj9" */
    PL_CHORD_MIN9,       /* {0, 2, 3, 7, 10}  -> "m9" */
    PL_CHORD_CUSTOM      /* arbitrary cluster -> exact played pcMask */
} PL_ChordQuality;
```

### 1.2 Chord Detection State & API
```c
typedef struct {
    int             valid;      /* 1 if an active/held chord exists */
    int             held;       /* 1 if kept alive by Chord Hold after release */
    int             rootPc;     /* 0..11 (-1 if invalid) */
    int             bassPc;     /* 0..11 lowest played pitch class (-1 if invalid) */
    PL_ChordQuality quality;
    uint16_t        pcMask;     /* 12-bit pitch-class mask of the chord */
} PL_ChordInfo;

typedef struct {
    uint8_t      keyDown[128];
    uint8_t      sustained[128];
    int          sustainPedal;
    int          pending;          /* 1 while collection window is running */
    float        collectMs;        /* elapsed ms since first note of new chord */
    float        sinceLastNoteMs;  /* elapsed ms since last note-on */
    PL_ChordInfo committed;        /* currently active/held chord */
} PL_ChordDetect;

void pl_chord_detect_init(PL_ChordDetect* cd);
void pl_chord_detect_reset(PL_ChordDetect* cd);
void pl_chord_detect_note_on(PL_ChordDetect* cd, int note);
void pl_chord_detect_note_off(PL_ChordDetect* cd, int note);
void pl_chord_detect_sustain(PL_ChordDetect* cd, int down);
void pl_chord_detect_tick(PL_ChordDetect* cd, float dtMs, int holdEnabled,
                          PL_ChordInfo* out);
void pl_chord_format_name(const PL_ChordInfo* info, char* out, int outCap);
void pl_chord_format_notes(uint16_t pcMask, int rootPc, char* out, int outCap);
```

### 1.3 Collection Window, Hold & Template-Matching Rules
1. **20-ms collection window (`kCollectWindowMs = 20.0f`):**
   - On `note_on`: set `keyDown[note] = 1`, mark `pending = 1`, reset `sinceLastNoteMs = 0.0f`.
   - In `tick(cd, dtMs, holdEnabled, out)`:
     - Count active keys (`keyDown[n] || sustained[n]`), compute `pcMask` (12-bit) and `lowestMidi` → `bassPc = lowestMidi % 12`.
     - If `activeCount > 0`:
       - If `pending`: accumulate `collectMs += dtMs; sinceLastNoteMs += dtMs;`.
       - Commit the new chord as soon as `collectMs >= 20.0f` OR (`popcount(pcMask) >= 3 && sinceLastNoteMs >= 10.0f`) — prevents staggered 3-finger hits (`0 ms, 7 ms, 14 ms`) from triggering bogus 1-note or 2-note intermediate states!
       - Set `committed.valid = 1; committed.held = 0; pending = 0; collectMs = 0.0f;`.
     - If `activeCount == 0`:
       - `pending = 0; collectMs = 0.0f;`.
       - If `holdEnabled && committed.valid`: keep `committed` alive and set `committed.held = 1;`!
       - Else (`!holdEnabled`): clear `committed` (`valid = 0; held = 0; pcMask = 0; rootPc = -1; bassPc = -1; quality = PL_CHORD_NONE;`).
2. **Template Matching (clean, deterministic scoring):**
   - For `popcount(pcMask) == 1`: `PL_CHORD_NOTE`, `rootPc = bassPc`.
   - For `popcount(pcMask) >= 2`: evaluate all templates across all 12 candidate roots `r = 0..11` where `(pcMask & (1 << r)) != 0`:
     - Prefer exact mask match (`templateMask == pcMask`) above all else!
     - Among exact matches (e.g. `Am7` vs `C6`, `Cm` vs inversions, `dim7` symmetry): **strongly prefer `r == bassPc`** (root position!), then simpler/more common quality order (lower enum index: `MAJ`/`MIN` before `6`/`m6`, `MIN7` before `6` when `r == bassPc`, `7B5` exact match for `{E, G#, Bb, D}` → `E7b5`!).
     - If no exact match exists (e.g. 5-note voicing missing the 5th like `{C, E, Bb, D}` = rootless/no-5th `C9`, or exotic cluster): allow a subset match missing only the 5th (`interval 7`) with a small penalty; otherwise emit `PL_CHORD_CUSTOM` with `rootPc = bassPc` and the **exact played `pcMask`** so even exotic clusters harmonize cleanly!
   - Slash notation in `pl_chord_format_name`: if `bassPc >= 0 && bassPc != rootPc && quality != PL_CHORD_NOTE && quality != PL_CHORD_CUSTOM`, append `"/<BassNote>"` (e.g. `"C/E"`, `"Am7/G"`).

---

## Workstream 2 — Chord-Aware Voicing in `pl_harmony.{h,c}` (CRITICAL FOR MUSICAL CHORDS!)

### Why Chord Grids Need 1-Step-Per-Chord-Tone Stepping
In a 7-note scale (`C Major`), `+2 steps` is a 3rd (`E4 -> G4`). In a 3-note chord mask (`{C, E, G}`), stepping `+2` entries jumps a **6th** (`E4 -> G4 -> C5`) instead of the next chord tone (`G4`)!

### Exact Extension (`src/core/pl_harmony.{h,c}`)
Add an explicit `int isChordGrid` parameter (via a clean helper `pl_harmony_resolve_chord_dt(...)` or flag on `pl_harmony_resolve_grid_dt`, keeping all existing `H1..H8` calls green!):
- When `isChordGrid == 0` (Scale mode): **100 % identical** to `WP-81a`!
- When `isChordGrid == 1` (MIDI Chord mode, `gridMask` = detected chord's `pcMask`, `rootPc`, `bassPc`):
  - If `popcount(gridMask) == 1` (single MIDI note held): fall back to octave/power intervals (`-12`, `+12`, `+7` relative to that note) so it never stalls.
  - Otherwise (`>= 2` chord tones in `gridMask`), map the 10 voicings to **true chord-tone steps around the sung melody (`lockedMidi`)** so every harmony voice sings a **pure, consonant tone of the played chord** framing the melody:
    - `0` (`3rd Above`): `[+1 chord tone above melody]`
    - `1` (`3rd Below`): `[-1 chord tone below melody]`
    - `2` (`5th / Power`): `[+2 chord tones above melody]`
    - `3` (`Octave Bass`): `[Bass slot: chord bassPc (or rootPc) in the octave below melody (5..17 st below lockedMidi)]`
    - `4` (`3rd + 5th Above`): `[+1 chord tone above, +2 chord tones above]`
    - `5` (`Triad Close`): `[-1 chord tone below, +1 chord tone above]` *(frames lead melody cleanly with the two neighboring chord tones!)*
    - `6` (`Triad + Bass`): `[Slot 0: Bass (chord bassPc 5..17 st below), Slot 1: -1 chord tone below, Slot 2: +1 chord tone above]`
    - `7` (`Triad Open`): `[Slot 0: -2 chord tones below, Slot 1: +1 chord tone above, Slot 2: +2 chord tones above]`
    - `8` (`4-Part 7th`): `[Slot 0: Bass (chord bassPc), Slot 1: -1 chord tone below, Slot 2: +1 chord tone above, Slot 3: +2 chord tones above]`
    - `9` (`Cluster`): `[Slot 0: Bass (chord bassPc), Slot 1: -1 chord tone below, Slot 2: +1 chord tone above, Slot 3: +2 chord tones above]` (or tightest adjacent chord tones around melody!)
  - **Passing tones (non-chord melody notes):** If the singer sings `D4` over `C Major {C, E, G}`, stepping `+1 chord tone` from `D4` lands directly on `E4` (first chord tone strictly `> D4`), `-1 chord tone` lands directly on `C4` (first chord tone strictly `< D4`), and `+2` lands on `G4`!
  - **Smooth Voice-Leading:** Combined with `WP-81a`'s in-place active-slot legato update and `>= 22 ms` minimum glide, chord changes (`Cm → E7b5 → Am`) glide each voice smoothly by minimal semitone distance with **zero clicks and zero dropouts**!

---

## Workstream 3 — Parameter Descriptor, Router & Core Integration

1. **`src/midi/pl_factor_resolver.h`, `src/core/pl_router.c`, `src/dsp/pl_mix.c`:**
   - Append `PL_SRC_HARMONY_CHORD = 5` to `PL_PitchSource`.
   - In `pl_router.c`: add `case PL_SRC_HARMONY_CHORD:` — activates `IN1 -> DET1`, `MIDI_IN -> RESOLVER`, `IN1 -> ENGINE -> MIX -> OUT`, `IN1 -> MIX`, `DET1 -> MIDIOUT` (`det1_used = 1`, `det2_used = 0`, `engine_used = 1`, `gate_from_notes = 0`).
   - In `pl_mix.c` & `pl_factor_resolver.c`: handle `PL_SRC_HARMONY_CHORD` cleanly.
2. **Parameters (`src/core/pl_params.{h,c}`):**
   - Append `"MIDI Chord"` (index `5`) to `kPitchSourceChoices[]` (`max = 5.0`, `nChoices = 6`).
   - Append `PL_PARAM_HARMONY_CHORD_HOLD` at the end of `PL_ParamId` (total **`40`** parameters):
     - `id = "harmonyChordHold"`, `label = "Chord Hold"`, `type = PL_PARAM_BOOL`, `min = 0.0`, `max = 1.0`, `def = 1.0` (`On` by default!), `step = 1.0`, `automatable = 1`, `target = PL_TARGET_POLY_ENGINE`, `group = "Harmony"`, concise English `doc`.
   - Bind `harmonyChordHold` ToggleButton in `src/gui/PluginEditor.{h,cpp}` (for `ui_param_coverage` & JUCE Release build).
   - Regenerate `tests/baseline/params_golden.txt` (`PL_UPDATE_BASELINES=1`), `docs/PARAMETERS.md` (`gen_parameters_doc.py`), update `docs/SIGNAL_PATHS.md`, update `tests/params_test.c` (`40`) and `tests/dpf_adapter_test.cpp` (`40`).
3. **`PL_Instance` (`src/core/pl_instance.{h,c}`):**
   - Add `PL_ChordDetect chordDetect;` to `PL_Instance` (init/reset on `prepare`/`reset`/mode change/panic).
   - Update mode clamping upper bound from `PL_SRC_HARMONY_SCALE` to `PL_SRC_HARMONY_CHORD` everywhere in `pl_instance.c`!
   - Add `harmonyChordMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_HARMONY_CHORD) && s->polySwap != NULL && s->polyPrepared;`.
   - Clean up harmony voices when leaving BOTH `harmonyScaleMode` and `harmonyChordMode` (restore user `Glide` and call `pl_poly_swap_clear_harmony_voices`).
   - Inside `if (harmonyChordMode)`:
     - Forward `NOTE_ON`, `NOTE_OFF`, `SUSTAIN`, `ALL_NOTES_OFF` to `s->chordDetect`; forward `MOD_WHEEL`, `CHANNEL_PRESSURE`, `POLY_AFTERTOUCH` to `s->polySwap`.
     - Tick `pl_chord_detect_tick(&s->chordDetect, dtMs, chordHold, &chordInfo)`.
     - If `chordInfo.valid && chordInfo.pcMask != 0`:
       - Compute `pl_harmony_resolve_grid_dt(...)` with `isChordGrid = 1`, `chordInfo.pcMask`, `chordInfo.rootPc`, `chordInfo.bassPc`.
       - Apply `max(userGlideMs, 22.0f)` + `pl_poly_swap_set_harmony_voices(...)` + `run_held_poly_block(...)`.
     - Else (no active/held chord):
       - Release harmony voices smoothly via `pl_poly_swap_clear_harmony_voices(s->polySwap)` and run `run_held_poly_block(...)` so release tails fade out cleanly without clicks and Dry signal passes through normally!
   - **Additive UI Telemetry in `PL_UiState` (`src/core/pl_instance.h`):**
     - Add `int chordRootPc;`, `int chordBassPc;`, `int chordQuality;`, `int chordHeld;` (and publish `chordInfo.pcMask` into existing `harmonyMask`, `chordInfo.rootPc` into `harmonyRootPc`) via relaxed atomics — zero audio impact!

---

## Workstream 4 — DPF UI Updates for `MIDI Chord` (`hosts/dpf/PitchLabDpfUI.cpp`, `hosts/dpf/DpfVizStage.cpp`)

1. **Quick-Bar `PITCH MODE` dropdown:** Automatically displays `"MIDI Chord"` from `pl_params`!
2. **`Harmony` Deck Tab (`PitchLabDpfUI.cpp`):**
   - **Left card adapts cleanly to `Pitch Mode`:**
     - **When `Pitch Mode == MIDI Chord`:**
       - Card title: **`MIDI CHORD DETECTION`**, right badge: `"HELD"` (amber) when `ui_.chordHeld`, `"ACTIVE"` (emerald) when live chord playing, `"WAITING"` (muted) when none.
       - Row 1: `Chord Hold` (`Off` | `On`, `PL_PARAM_HARMONY_CHORD_HOLD`) with rich `?` quick-help popover.
       - Large crisp **Chord Readout Panel** (`bgInput`, `border`):
         - Left: large chord symbol (`22 px` bold/mono, emerald/cyan), e.g. **`E7b5`**, **`Cm`**, **`C/E`** — or muted **`Play MIDI chord...`** when waiting!
         - Right: chord tone list (e.g. `E · G# · Bb · D`).
       - Bottom: same **12-note visual pitch-class strip** (`C..B`), highlighting the detected chord's tones in emerald, root outlined brightly, and slash bass marked if different from root!
     - **When `Pitch Mode != MIDI Chord`:** keeps the existing `KEY & SCALE` card (`Key`, `Scale`, 12-note scale strip).
   - **Right card (`VOICING & FEEL`):** stays identical (`Voicing`, `Voice Pitch`, Live Voice Roles — works seamlessly for BOTH `Scale` and `MIDI Chord`!).
   - Verify **zero scrollbars** at `1140x800` in both `Scale` and `MIDI Chord` views!
3. **Signal Chain Card 3 (`3. Pitch & Voices`):**
   - When `Pitch Mode == MIDI Chord`:
     - Main line: `"Chord · %s · %d/%d"` (e.g. `"Chord · E7b5 · 3/4"` or `"Chord · Wait · 0/4"`)
     - Sub line: `"%s · Hold %s"` (voicing + `ON`/`OFF`)
     - Clicking Card 3 jumps directly to `DeckHarmony`!
4. **Piano-Roll (`hosts/dpf/DpfVizStage.cpp`):**
   - When `Pitch Mode == MIDI Chord`:
     - Left keyboard subtly highlights the active chord tones (`ui.harmonyMask`) and root dot (`ui.harmonyRootPc`), updating live on every chord change!
     - Top-left badge shows **`E7b5 · Triad + Bass`** (plus `· HOLD` when held) or **`MIDI Chord · Play chord...`** when waiting.

---

## Step 5 — Verification Gate (Unit Tests, Click-Free Chord Switch, Full Build & Screenshots)

1. **New C11 unit test `tests/chord_detect_test.c` (`ctest` label `core`):**
   - `C1`: Exact recognition of `C`, `Cm`, `C5`, `Csus2`, `Csus4`, `Cdim`, `Caug`, `C6`, `Cm6`, `Cmaj7`, `C7`, `Cm7`, `Cm7b5`, `Cdim7`, **`E7b5`**, `Cadd9`, `C9`, and slash chord **`C/E`** (including inversions!).
   - `C2`: 20-ms collection window: staggered Note-Ons (`E3` @ 0 ms, `G#3` @ 7 ms, `Bb3` @ 13 ms, `D4` @ 18 ms) commit cleanly as `E7b5` without premature single-note commit.
   - `C3`: `Chord Hold = On` holds chord across Note-Off until next chord starts; `Chord Hold = Off` clears on Note-Off and respects CC64 Sustain.
   - `C4`: Chord-mode voicing in `pl_harmony`: for `C Major` (`{C, E, G}`), singing `E4` with `Triad Close` produces `C4` and `G4` (exact chord tones, NOT `C5`!); singing passing tone `D4` produces `C4` and `E4`; slash chord `C/E` with `Triad + Bass` puts Bass on `E` below melody!
2. **DPF end-to-end test (`DPF9` in `tests/dpf_adapter_test.cpp`):**
   - Feed `Pitch Mode = MIDI Chord`, `Triad + Bass`, `Chord Hold = On`, `WSOLA`, `Glide = 0 ms`, vocal sine `E4` + MIDI chord `E7b5` (`E3, G#3, Bb3, D4`) → assert `ui.chordRootPc == 4`, `ui.chordQuality == PL_CHORD_7B5`, 3 finite non-silent voices on `E7b5` tones, then switch live to `Am` (`A2, C3, E3`) → assert smooth click-free transition (zero priming dropouts, bounded peak sample-to-sample jump `< 0.15`, 0 RT-Guard violations!).
3. **Full Build & Test Gate:**
   - `make dpf` & `make test-dpf` (ASan/UBSan PASS, `DPF1..DPF9`).
   - `cmake --build build-test --parallel` & `ctest --test-dir build-test -R "chord_detect|harmony_test|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure` (all PASS, audio goldens bit-identical!).
   - `make` (JUCE Release build PASS).
4. **Safe Headless Screenshots (`Xvfb :95` + `vglrun -d egl`, strictly `< 99` or `> 106` — NEVER `:99..:106`!)** in `tmp/wp81b_after/`:
   - `01_midi_chord_tab_waiting.png` (`Pitch Mode = MIDI Chord`, `Harmony` tab, waiting state, zero scrollbar)
   - `02_midi_chord_active_piano.png` (active chord fed via MIDI/JACK or test harness if available, showing chord symbol + 12-note strip + Piano-Roll highlights)
   - `03_compact_760.png` (760×640 clean check)
   - Terminate ONLY own PIDs (`PitchLab`, `Xvfb :95`).
5. **Local Commit** on `feat/package-wp81b-midi-chord-harmonizer` (no `git push`, nothing from `tmp/`/`build*/`, `third_party/DPF` clean, explicitly report `params_golden.txt` diff).
