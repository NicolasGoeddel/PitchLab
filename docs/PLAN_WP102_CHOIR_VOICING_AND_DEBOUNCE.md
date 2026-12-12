# Plan WP-102: Stable Choir Harmonizer (MIDI Debounce + Overlap Filter, Vibrato-Immune Lead Anchor & Bitmask-DP Voice-Leading)

**Branch:** `feat/package-wp102-choir-voicing-debounce` (branch off `main`)
**Dependencies:** `main` (post-`WP-101b`), `pl_chord_detect`, `pl_harmony`, `pl_instance`
**Host Parameters:** **0 new parameters** (`82` unchanged; `src/core/pl_params.c` and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Bit-Identity Scope:** All non-harmony pitch modes (`Free`, `Fixed Root`, `MIDI Mono`, `MIDI Poly`, `Fixed Stack`) and all relative non-choir voicings (`0..9`: `3rd Above` .. `Cluster`) MUST remain 100 % untouched.

---

## 0. Root Cause & Phase-0 Empirical Evidence (Measured in `tmp/wp102_harmony_bench.c` & `tmp/wp102_harmony_proto.c`)

Before-measurements on the unmodified `main` codebase revealed five concrete defects:

1. **Overlapping MIDI chord changes permanently stick on glitch clusters (`src/core/pl_chord_detect.c`):**
   - `pl_chord_detect.c` has no per-note press timestamps. On an `E -> F` transition with 25 ms key overlap (`M1`), it commits the 6-note cluster `E? (0xb31)` at `t = 19 ms`; when `E-G#-B` are released at `t = 40 ms`, `F-A-C` is a subset of `0xb31`, so the `onlyLifting` guard (`Chord Hold = On`) **permanently freezes `E?`** and never switches to `F`.
   - On `C-E-G -> C-F-A` with sticky `E` (`M2`), it glitches twice (`C?`, then `Fmaj7/C`) and permanently sticks on `Fmaj7/C`.
   - On a 25 ms staccato gap with `Chord Hold = Off` (`M4`), the choir drops to `IDLE` for the full `25 ms`.
2. **Off-pitch singing + vocal vibrato causes wild back-and-forth voice jumping (`src/core/pl_harmony.c`):**
   - Singing `+35..45 ct` sharp with `±55..65 ct` vibrato (or `±80 ct` centered vibrato at `4.5..5.5 Hz`) crosses the `±0.65` semitone threshold every cycle. In `Scale` mode (`SATB` / `Gospel SATB`), voices jump back and forth **30–59 times in 3 seconds** (10–20 switches/s, up to `7 HT` leaps).
3. **`Choir Motion` is dead at 50 % (default) and erratic at 100 % (`src/core/pl_harmony.c`):**
   - Hard greedy collision penalties (`+40` unison, `+20` duplicate upper PC) lock all voices at `Motion = 50 %`: a full `+12 HT` octave leap (`C4 -> G4 -> C5`) moves **0 voices (`0, 0, 0, 0`)**. At `100 %`, Soprano jumps erratically by `+12 HT` in one step.
4. **Greedy voice-leading causes voice crossings & large jumps (`src/core/pl_harmony.c`):**
   - In `Gospel SATB` (`C -> F -> G -> C -> E -> F -> E`), Baritone drops 5 semitones *below* Bass (`crossings = 1`), with `4` jumps `> 4 HT` (max `8 HT`).
5. **Dual Bass (`Big Choir 8v` / `Custom [Bass, Bass]`) always doubles in unison (`gap = 0 HT` in all 12 keys):**
   - Even in the 8 keys (`G..D`) where an exact octave fits cleanly inside `G1..D3`, both Bass slots collapse to unison.

Prototype verification (`tmp/wp102_harmony_proto.c`) confirmed:
- `M1/M2`: `0` glitch commits, direct clean transitions (`44 ms` / `37 ms`); `M3` (`Fmaj7` held `> 200 ms`): `F` at `27 ms` -> `Fmaj7/E` at `149 ms`; `M4`: `0 ms` staccato dropout.
- `M5`: `0` crossings, smooth upper-voice leading (`<= 4 HT`).
- `M6`: **0 anchor flips / 0 voice switches** across all 10 off-pitch + strong-vibrato stress cases (`MIDI Chord` & `Scale`, up to `+45 ct ±65 ct` and `±80 ct`), while real melody jumps still respond in `40 ms` (`>= 3 HT`), `67 ms` (`2 HT`), and `~170 ms` (`1 HT`) with `0` intermediate ghost notes.
- `M7`: `Choir Motion` scales smoothly across `0 %` (calm pad), `50 %` (musical 1-chord-tone climb, calm bass), and `100 %` (full melodic follow including gentle bass movement when no explicit bass is played).
- `M8`: `Big Choir 8v` Dual Bass uses exact `12 HT` octaves in all 8 fitting keys (`G..D`) and clean unison (`0 HT`) in the 4 remaining keys (`Eb..F#`), with `0` muddy close intervals.
- `M9`: Worst-case DP solve (`8` voices, 5-note `Cmaj9` = 32 masks) runs in `~21 µs`, event-driven only on chord or anchor changes (`0 %` steady-state audio-thread load).

---

## 1. Stage 1: MIDI Chord Debouncer & Overlap Filter (`src/core/pl_chord_detect.{h,c}`)

### 1.1 Struct & Constant Additions (`src/core/pl_chord_detect.h`)
Keep all existing public function signatures (`pl_chord_detect_init`, `pl_chord_detect_reset`, `pl_chord_detect_reset_keep_held`, `pl_chord_detect_note_on`, `pl_chord_detect_note_off`, `pl_chord_detect_sustain`, `pl_chord_detect_tick`, `pl_chord_format_name`, `pl_chord_format_notes`) and existing struct fields (`keyDown[128]`, `sustained[128]`, `sustainPedal`, `pending`, `committed`) intact for source compatibility with `pl_instance.c` and tests.

1. Add one field to `PL_ChordInfo`:
   ```c
   int explicitBass; /* 1 = Slash-Akkord (bassPc != rootPc) oder abgesetzter
                      * Tiefbass (>= 12 HT unter dem naechsten gespielten Ton). */
   ```
   *(Do NOT change `pl_chord_format_name()`: a root chord with a deep left-hand bass octave such as `C1 + C2-E2-G2` still displays cleanly as `"C"`, never `"C/C"`.)*
2. Add state enum and fields to `PL_ChordDetect`:
   ```c
   typedef enum {
       PL_CHORD_STATE_IDLE = 0,
       PL_CHORD_STATE_SETTLING,
       PL_CHORD_STATE_COMMITTED,
       PL_CHORD_STATE_RELEASE_HOLD
   } PL_ChordDebounceState;
   ```
   Inside `PL_ChordDetect`:
   - `PL_ChordDebounceState state;`
   - `double nowMs;` (accumulated from `dtMs`, which `pl_instance.c` derives directly from `nSamples / sampleRate` — zero drift, 0 allocations)
   - `uint8_t inPrevCommitted[128];`
   - `uint8_t suppressedOld[128];`
   - `double pressMs[128];`
   - `double burstStartMs;`
   - `double settleDeadlineMs;`
   - `double releaseDeadlineMs;`
   - `double overlapRecheckMs;` (`< 0.0` = inactive)
   - `int dirtyRelease;` (deferred release evaluation in `tick()` where `holdEnabled` is passed)
   - Keep `cd->pending` synchronized with `(cd->state == PL_CHORD_STATE_SETTLING) ? 1 : 0` (compatibility with `C5`).

### 1.2 Timing Constants & State Machine (`src/core/pl_chord_detect.c`)
User-approved generous timing constants:
- `PL_CHORD_SETTLE_MS = 28.0` (wait after last event in burst)
- `PL_CHORD_MAX_WAIT_MS = 45.0` (hard cap from `burstStartMs`)
- `PL_CHORD_RELEASE_HOLD_MS = 40.0` (staccato bridge when `holdEnabled == 0`)
- `PL_OVERLAP_FRESH_WINDOW_MS = 65.0` (window relative to `tNewest` defining `FRESH` notes)
- `PL_OVERLAP_CONFIRM_MS = 150.0` (recheck delay to re-admit intentionally held old notes like `Fmaj7`)

Exact transition rules:
1. **`pl_chord_detect_note_on(cd, note)`:**
   - `keyDown[note] = 1`, `sustained[note] = 0`, `suppressedOld[note] = 0`, `pressMs[note] = nowMs`, `dirtyRelease = 0`.
   - Start/extend `SETTLING`: if `state != SETTLING`, `burstStartMs = nowMs`, `state = SETTLING`. Set `settleDeadlineMs = min(nowMs + 28.0, burstStartMs + 45.0)`, `releaseDeadlineMs = -1.0`, `pending = 1`.
2. **`pl_chord_detect_note_off(cd, note)`:**
   - `keyDown[note] = 0`. If `sustainPedal`, set `sustained[note] = 1` and return.
   - **Zero-jitter optimization:** If `suppressedOld[note] == 1`, set `suppressedOld[note] = 0` and return without touching `state` or `dirtyRelease`.
   - Otherwise set `dirtyRelease = 1`.
3. **`pl_chord_detect_sustain(cd, down)`:**
   - If `down == 0`: clear `sustained[0..127] = 0` and set `dirtyRelease = 1`.
4. **`pl_chord_detect_tick(cd, dtMs, holdEnabled, out)`:**
   - Clamp invalid `dtMs` (`!(dtMs > 0.0f) || dtMs > 1000.0f` -> `0.0`).
   - **First**, if `cd->dirtyRelease` (handles all Note-Offs / Sustain-Offs from the current block with live `holdEnabled`):
     - Clear `dirtyRelease = 0`.
     - Count non-suppressed active notes `A_unsupp = { n | (keyDown[n] || sustained[n]) && !suppressedOld[n] }`, build `activeMask`, and check `anyNew` (whether any `n in A_unsupp` has `!inPrevCommitted[n]`).
     - If `|A_unsupp| == 0`:
       - If `holdEnabled && committed.valid`: `state = COMMITTED`, `committed.held = 1`, `pending = 0`, `overlapRecheckMs = -1.0`.
       - Else if `committed.valid`: `state = RELEASE_HOLD`, `releaseDeadlineMs = nowMs + 40.0`, `pending = 0`, `overlapRecheckMs = -1.0`.
       - Else: `state = IDLE`, `pending = 0`.
     - Else (`|A_unsupp| >= 1`):
       - **Pure finger-lift guard (`C6`):** If `holdEnabled && committed.valid && !anyNew && pc_count(activeMask) < 3`, do NOT start `SETTLING` (keep current committed chord intact while lifting fingers during a transition; intentionally lifting a 4th note down to a valid 3-note triad still settles!).
       - Otherwise start/extend `SETTLING` (same deadline formula as Note-On).
   - Advance `cd->nowMs += (double)dtMs`.
   - If `state == SETTLING && nowMs >= settleDeadlineMs - 1e-6`: run `commit_chord(cd, /*runOverlapFilter=*/1)`.
   - If `overlapRecheckMs >= 0.0 && nowMs >= overlapRecheckMs - 1e-6`:
     - Re-enable any `n` with `suppressedOld[n] && (keyDown[n] || sustained[n])`, set `overlapRecheckMs = -1.0`. If any were re-enabled, call `commit_chord(cd, /*runOverlapFilter=*/0)` immediately.
   - If `state == RELEASE_HOLD`:
     - If `holdEnabled && committed.valid`: immediately transition to `COMMITTED` (`held = 1`, `releaseDeadlineMs = -1.0`).
     - Else if `nowMs >= releaseDeadlineMs - 1e-6`: clear `committed` (`valid = 0`, `held = 0`, `pcMask = 0`, `rootPc = -1`, `bassPc = -1`, `quality = PL_CHORD_NONE`, `explicitBass = 0`) and set `state = IDLE`.
   - Sync `cd->pending = (cd->state == PL_CHORD_STATE_SETTLING) ? 1 : 0;` and write `*out = cd->committed`.
5. **`commit_chord(cd, runOverlapFilter)`:**
   - Collect active notes `A = { n | keyDown[n] || sustained[n] }` and `tNewest = max_{n in A} pressMs[n]`.
   - If `runOverlapFilter`:
     - Partition `A`: `FRESH` (`tNewest - pressMs[n] <= 65.0`), `OLD` (`tNewest - pressMs[n] > 65.0 && inPrevCommitted[n]`).
     - **Case A (`|FRESH| >= 3`):** mark all `n in OLD` as `suppressedOld[n] = 1`.
     - **Case B (`|FRESH| == 2`):** mark `o in OLD` as `suppressedOld[o] = 1` iff `dist_pc(o, f) == 1` (minor 2nd collision) for some `f in FRESH`. (Suppresses sticky `E` next to fresh `F-A`, while immediately preserving common tone `C`!)
     - **Case C (`|FRESH| <= 1`):** no suppression (allows adding a single 7th/tension to a held triad).
     - If any note was marked `suppressedOld`: `overlapRecheckMs = tNewest + 150.0`, else `-1.0`.
   - Effective set `E = { n in A | !suppressedOld[n] }`.
   - Compute `pcMask`, `lowest`, `secondLowest` (distinct MIDI note > `lowest`), `bassPc = wrap_pc(lowest)`.
   - Run existing `detect_quality(pcMask, bassPc, &root, &quality)`.
   - Compute `explicitBass = (bassPc != root) || (secondLowest >= 0 && (secondLowest - lowest) >= 12)`.
   - Update `inPrevCommitted[]` to exact membership of `E`, set `committed` fields (`valid = 1`, `held = 0`), `state = COMMITTED`, `pending = 0`.
6. **`pl_chord_detect_reset_keep_held(cd, holdEnabled)`:**
   - Preserves `committed` (with `held = 1`), zeroes `keyDown`, `sustained`, `inPrevCommitted`, `suppressedOld`, `pressMs`, `sustainPedal`, `dirtyRelease`, `pending`, sets `overlapRecheckMs = -1.0`, `releaseDeadlineMs = -1.0`, `state = PL_CHORD_STATE_COMMITTED`.

---

## 2. Stage 2 & Stage 3: Vibrato-Immune Lead Anchor + Bitmask-DP Choir Solver (`src/core/pl_harmony.{h,c}`, `src/core/pl_instance.c`)

### 2.1 Public Config & State Extensions (`src/core/pl_harmony.h`)
1. Add two optional fields to `PL_HarmonyConfig` (zero-initialized defaults remain safe for all existing callers):
   ```c
   int chordQuality;  /* PL_ChordQuality (0/PL_CHORD_NONE = infer from mask/root) */
   int explicitBass;  /* 1 = Slash-Akkord oder abgesetzter Tiefbass (fester Bass) */
   ```
   *(Pass `chordInfo.quality` and `chordInfo.explicitBass` in `src/core/pl_instance.c` in the `harmonyChordMode` block; leave `0` in `harmonyScaleMode` so Bass may breathe gently with `Choir Motion`.)*
2. Add Stage-2 Lead-Anchor and change-tracking fields to `PL_HarmonyState` (initialized in `pl_harmony_init()` / `pl_harmony_reset()`):
   ```c
   /* WP-102: Vibrato-/Schiefgesang-fester Lead-Anker fuer Choir-Voicings. */
   int      choirAnchorNote;       /* -1 = uninitialisiert */
   int      choirPrevAnchorUsed;   /* Anker beim letzten DP-Lauf (lead_step) */
   int      choirCandNote;         /* -1 = keiner */
   float    choirCandAgeMs;
   float    choirVibSmooth;        /* 100-ms-Tiefpass gegen 4..7 Hz Vibrato */
   float    choirLeadEma;          /* 6-s-Melodie-Zentrum fuer Choir Motion */
   int      choirAnchorInit;
   /* Event-Trigger-Zustand: DP laeuft nur bei echter Aenderung. */
   int      dpHasSolved;
   uint16_t dpLastMask;
   int      dpLastRootPc;
   int      dpLastBassPc;
   int      dpLastExplicitBass;
   int      dpLastVoicing;
   uint8_t  dpLastCustomSlots[PL_HARMONY_MAX_CUSTOM_SLOTS];
   int      dpLastAvoidLead;
   float    dpLastMotionPct;
   int      dpLastMaxVoices;
   ```
   **Important compatibility invariant:** Keep `st->prevVoiceMidi[PL_MAX_VOICES]` as the authoritative previous-target array read and written by the DP solver (so `H17`, which pre-seeds `st.prevVoiceMidi[0] = 84`, continues working identically). Keep `st->lockedMidi` and `st->initialized` intact for `apply_live_factors()`, `pl_instance.c`, and all non-choir tests (`H1..H8`, `H16`, `H20..H22`).

### 2.2 Stage 2: Vibrato- & Off-Pitch-Immune Choir Lead Anchor (`src/core/pl_harmony.c`)
Applies to all **Choir voicings** (`is_choir_voicing(cfg->voicing) != 0`, i.e., indices `10..16`: `SATB`, `3 Tenors`, `3 Altos`, `Gospel SATB`, `Bass + Close`, `Custom Choir`, `Big Choir 8v`), in **both `MIDI Chord` and `Scale` modes**. Non-choir voicings (`0..9`) keep the existing fast `24/28 ms` debounce untouched (`H1..H8`, `H20..H21` bit-identical).

Constants:
- `PL_CHOIR_VIB_TAU_MS = 100.0f` (attenuates `5 Hz` vocal vibrato to `~30 %` amplitude)
- `PL_CHOIR_DEADBAND_SEMIS = 0.70f` (deadband on `choirVibSmooth` around `choirAnchorNote`)
- `PL_CHOIR_SMALL_CONFIRM_MS = 50.0f` (confirm time for 1-semitone shift on `choirVibSmooth`)
- `PL_CHOIR_MED_CONFIRM_MS = 65.0f` (direct confirm on raw `inputMidiF` for `2 HT` steps)
- `PL_CHOIR_LEAP_CONFIRM_MS = 40.0f` (fast direct confirm on raw `inputMidiF` for `>= 3 HT` leaps)
- `PL_CHOIR_EMA_TAU_SEC = 6.0f` (slow melody center for `Choir Motion`)

Update rules (`choir_anchor_update(st, inputMidiF, dtMs, voiced)`):
1. **Unvoiced (`!voiced`):** Freeze `choirAnchorNote`, `choirVibSmooth`, and `choirLeadEma`; reset `choirCandNote = -1`, `choirCandAgeMs = 0.0f`. Return `0`.
2. **Cold start (`!choirAnchorInit`):**
   - Wait for initial note stability only on small blocks (`dtMs < PL_HDEB_ONSET_MS`, handled by existing `!st->initialized` gate so single-shot calls with `dtMs >= 24 ms` initialize immediately).
   - Once initialized: `q = clamp_int((int)lroundf(inputMidiF), 0, 127)`, set `choirAnchorNote = q`, `choirPrevAnchorUsed = q`, `choirVibSmooth = inputMidiF`, `choirLeadEma = (float)q`, `choirAnchorInit = 1`. Return `1`.
3. **Slow EMA & Vibrato filter (when `voiced && dtMs > 0`):**
   - `alphaEma = 1.0f - expf(-(dtMs * 0.001f) / 6.0f); choirLeadEma += alphaEma * (inputMidiF - choirLeadEma);`
   - `alphaVib = 1.0f - expf(-dtMs / 100.0f); choirVibSmooth += alphaVib * (inputMidiF - choirVibSmooth);`
4. **Fast path for genuine steps/leaps (`fabsf(inputMidiF - (float)choirAnchorNote) >= 1.65f`):**
   - `q = clamp_int((int)lroundf(inputMidiF), 0, 127)`, `jump = abs(q - choirAnchorNote)`.
   - `needMs = (jump >= 3) ? 40.0f : 65.0f`.
   - If `q == choirCandNote || fabsf(inputMidiF - (float)choirCandNote) <= 0.55f`: `choirCandAgeMs += dtMs`; else `choirCandNote = q; choirCandAgeMs = dtMs;`.
   - On `choirCandAgeMs >= needMs`: `choirAnchorNote = choirCandNote; choirVibSmooth = inputMidiF; choirCandNote = -1; choirCandAgeMs = 0.0f; return 1;`.
5. **Vibrato-safe path for 1-semitone neighborhood (`fabsf(inputMidiF - (float)choirAnchorNote) < 1.65f`):**
   - Check `vibDiff = fabsf(choirVibSmooth - (float)choirAnchorNote)`.
   - If `vibDiff <= 0.70f`: reset candidate and return `0`.
   - `q = clamp_int((int)lroundf(choirVibSmooth), 0, 127)`. If `q == choirAnchorNote`: reset candidate and return `0`.
   - Require `q` to stay constant for `>= 50.0f` ms (`choirCandAgeMs += dtMs`), then commit `choirAnchorNote = q` and return `1`.
6. **Important interaction with `Scale` mode (`H9`, `H15`, `H22`):**
   - In `Scale` mode with Choir voicings, feed `choirAnchorNote` (instead of raw `locked`) into `implied_scale_triad()` and the DP solver, and sync `st->lockedMidi = st->choirAnchorNote` whenever `choirAnchorNote` updates (keeping `st->onsetPending` / `freezeDev` intact for `H22`!).
   - In `MIDI Chord` mode with Choir voicings, sync `st->lockedMidi = st->choirAnchorNote` as well, and trigger the DP solver **only** when at least one of the following changed:
     - `!dpHasSolved`, or
     - `gridMask` / `rootPc` / `bassPc` / `explicitBass` changed (`chordChanged = 1`), or
     - `voicing` / `customSlots` / `avoidLead` / `maxVoices` changed, or `fabsf(motionPct - dpLastMotionPct) > 0.5f`, or
     - `anchorChanged != 0` AND (`cfg->isChordGrid == 0` OR `cfg->motionPct > 0.5f` OR `cfg->avoidLead != 0`).
   - When the solver does NOT need to re-run, keep `out->targetMidi[]` / `out->role[]` / `out->pan[]` untouched and ONLY run `apply_live_factors()` (so live `f0` tracking, Glide, Pitch Snap, and Pitch Pull continue every block at ~0 CPU).
   - **Cold-start / `out->nVoices == 0` guard:** If `out->nVoices == 0` (e.g., caller passed a fresh zeroed `PL_HarmonyResult` or resumed after a chord gap where `lastHarmony` was zeroed), always run the solver.

### 2.3 Stage 3: Bitmask-DP Voice-Leading Solver (`src/core/pl_harmony.c`)
Replaces the greedy Pass 1 + Pass 2 in `resolve_choir_targets()`. Pass 3 (`Follow`-slots in `Bass + Close` and `Custom Choir`) remains unchanged after the DP assigns all register slots.

#### Register Configuration (PitchLab's existing ranges preserved!)
| Reg | Role | `[lo, hi]` | `center` | `halfSpan` | `motionScale` | `vlScale` |
|---:|---|---:|---:|---:|---:|---:|
| 0 | Bass | `31..50` (`G1..D3`) | `40.5` | `9.5` | `0.25` | `0.35` *(allows natural 4th/5th root moves `C->F`, `C->G`)* |
| 1 | Baritone | `40..57` (`E2..A3`) | `48.5` | `8.5` | `0.85` | `1.00` |
| 2 | Tenor | `45..65` (`A2..F4`) | `55.0` | `10.0` | `1.00` | `1.00` |
| 3 | Alto | `53..74` (`F3..D5`) | `63.5` | `10.5` | `1.00` | `1.00` |
| 4 | Soprano | `60..89` (`C4..F6`) | `72.0` | `12.0` | `1.00` | `1.00` |

#### Slot Ordering & Mapping
- Collect all register slots (`PL_HSLOT_BASS .. PL_HSLOT_SOPRANO`) up to `maxVoices` into a sorted array `regOrder[0..R-1]` ordered ascending by `(regIdx, originalSlotIdx)` (`R <= 8`).
- After DP backtracking yields `dpNotes[0..R-1]`, write back to `out->targetMidi[origSlot]` and `st->prevVoiceMidi[origSlot]` so slot indices and `compute_harmony_pans()` stay 100 % consistent (`H14` pan contract preserved).
- For repeated slots of the same register (`dupTotal > 1`, e.g. `2 Basses` in `Big Choir 8v` or `3 Tenors`), stagger `slotCenter`:
  - `frac = ((float)dupIdx / (float)(dupTotal - 1)) - 0.5f` (`-0.5 .. +0.5`)
  - `slotCenter = rs->center + frac * (isBassReg ? 11.0f : 7.0f)`

#### Chord-Tone Priority Bitmask (`M <= 5`, `nMasks = 1 << M <= 32`)
Assign up to 5 bits in priority order relative to `voiceRootPc`:
- Major/minor 3rd (`iv = 4, 3`): `missingPenalty = 28.0f`
- `sus4` (`iv = 5`) / `sus2` (`iv = 2` when `chordQuality == PL_CHORD_SUS2`): `24.0f`
- Root (`iv = 0`): `20.0f`
- 7th (`iv = 11, 10`), `dim7` (`iv = 9` for `PL_CHORD_DIM7`), altered 5th (`iv = 6, 8`): `18.0f`
- 6th (`iv = 9`): `14.0f`; 9th (`iv = 2`): `12.0f`; pure 5th (`iv = 7`): `7.0f`; other tensions: `6.0f`.
- Fallback (`PL_CHORD_CUSTOM` / unrecognized cluster): `15.0f` for all present PCs (up to 5).
- **Lead-coverage credit:** When `cfg->avoidLead != 0 && voiced && anchor >= 0`, pre-set the `initMask` bit corresponding to `wrap_pc(anchor)` if present in `pcOrder[]`.

#### Candidate Collection (`PL_VL_MAX_CANDS = 24`)
- For each `r = 0..R-1`, clamp `[rs->lo, rs->hi]` via existing `register_window(rs->lo, rs->hi, anchor, &wLo, &wHi)` (`[-36..+48]` around `anchor`, keeping factors in `[0.125, 16.0]`).
- Collect all MIDI notes `p in [wLo, wHi]` with `(voiceMask & PL_HB(wrap_pc(p))) != 0`, ascending, capped at `PL_VL_MAX_CANDS = 24`.
- Fallback if `nc == 0`: symmetrically expand around `round(slotCenter)` within `[12, 108]` until at least 1 chord tone is found (or clamp `slotCenter`).

#### Calibrated Cost Function
Let `m = clampf(cfg->motionPct * 0.01f, 0.0f, 1.0f)`, `leadOffset = clampf((float)anchor - leadEma, -9.0f, 9.0f)`, `leadStep = clampf((float)(anchor - prevAnchorUsed), -12.0f, 12.0f)`, `hasMelMotion = (fabsf(leadOffset) > 0.5f || fabsf(leadStep) > 0.5f)`.

1. **Unary cost `unary(r, p)`:**
   - **Voice-leading L2 + change hysteresis** (when `prev >= 0`):
     `cost += (1.0f - 0.75f * m) * rs->vlScale * (dp * dp);`
     If `p != prev`: `cost += (1.0f - 0.55f * m) * 2.0f;`
   - **Choir Motion** (when `m > 0.001f && anchor >= 0 && hasMelMotion`):
     `rawTarget = (!chordChanged && prev >= 0) ? (0.65f * ((float)prev + leadStep) + 0.35f * (slotCenter + leadOffset)) : (slotCenter + leadOffset);`
     `melTarget = clampf(rawTarget, (float)wLo, (float)wHi);`
     `cost += m * 1.2f * rs->motionScale * sq(p - melTarget);`
     **Contrary-motion bonus for Bass** (when `isBassReg && !explicitBass && prev >= 0 && fabsf(leadStep) >= 2.0f`):
     if `(p - prev) * leadStep < 0.0f && abs(p - prev) <= 5`: `cost -= 2.5f * m;`.
   - **Comfort zone:** `u = ((float)p - slotCenter) / rs->halfSpan; cost += 3.5f * (0.3f * u*u + 0.7f * u*u*u*u);`
   - **Bass root / Slash-Bass anchor** (when `isBassReg || r == 0`):
     `expPc = (explicitBass && voiceBassPc >= 0) ? voiceBassPc : ((voiceRootPc >= 0) ? voiceRootPc : voiceBassPc);`
     If `expPc >= 0 && pc != expPc`: `cost += explicitBass ? 22.0f : 14.0f;`.
   - **Avoid Lead** (when `cfg->avoidLead != 0 && voiced && anchor >= 0`):
     `dLead = abs(p - anchor);` if `dLead == 0` -> `+24.0f`, else if `dLead == 1` -> `+10.0f`.
2. **Pairwise cost `pairwise(r-1, pLow, r, pHigh)`** (`gap = pHigh - pLow`):
   - **Voice crossing (`gap < 0`):** `+35.0f + 4.0f * (float)(-gap)`.
   - **Dual-Bass pair (`regIds[r-1] == 0 && regIds[r] == 0`):**
     - `gap == 12` (exact octave): `-3.0f` bonus (preferred whenever octave fits in `G1..D3`)
     - `gap == 0` (exact unison): `+4.5f` (clean fallback in `Eb/E/F/F#`)
     - `1 <= gap < 7` (muddy deep-bass rub): `+28.0f`
     - `gap >= 7 && gap != 12`: `+8.0f`
   - **All other adjacent pairs:**
     - `gap == 0`: `sameUpper ? +7.5f : +5.5f` (soft unison — eliminates Domino leaps while keeping `3 Tenors` / `3 Altos` / `Custom [Tenor, Tenor]` cleanly stacked!)
     - `gap == 1` (minor 2nd rub): `+9.0f`
     - **Low-Interval-Limit:** if `pLow < 52 && gap > 0 && gap < 5` -> `+4.0f * (5 - gap)`; else if `pLow < 57 && gap > 0 && gap < 3` -> `+3.0f * (3 - gap)`.
     - **Max upper gap:** if `regIds[r-1] >= 1 && gap > 12` -> `+2.5f * (gap - 12)`; else if `regIds[r-1] == 0 && gap > 19` -> `+1.5f * (gap - 19)`.
     - **Parallel 5ths/8ves tie-breaker:** when both voices actually moved in the same direction (`sl != 0 && sh != 0 && sl * sh > 0`) and `(gap % 12 == 0 || gap % 12 == 7)` matches previous interval -> `+2.5f`.
3. **DP tables & deterministic tie-breaking:**
   - Stack-allocated (no heap, `~14 KB` total): `float dpPrev[24][32]`, `dpCurr[24][32]`, `uint8_t btCand[8][24][32]`, `btMask[8][24][32]`.
   - Strict deterministic update: `if (total < dpCurr[c][mNew] - 1e-5f)`.
   - Terminal cost adds `missingPenalty[b]` for every uncovered bit `b in 0..M-1`.
   - Backtrack `r = R-1 .. 0`, write `out->targetMidi[origSlot]` and `st->prevVoiceMidi[origSlot]`, and update `choirPrevAnchorUsed = anchor`.

---

## 3. Authorized Updates to Existing Timing Tests (User-Approved)

Because the user approved the generous `28 ms` settle / `45 ms` max-wait / `40 ms` release-hold timing constants, the following existing tests MUST be updated to reflect the new timing contract (do **NOT** weaken any musical or functional assertions):

1. **`tests/chord_detect_test.c`:**
   - `feed_chord()`: tick `30.0f` ms (instead of `25.0f` ms) to exceed `PL_CHORD_SETTLE_MS = 28.0`.
   - `C2`: verify staggered `E7b5` stays pending prior to `45 ms` and commits `E7b5` cleanly once `45 ms` (`PL_CHORD_MAX_WAIT_MS`) is reached.
   - `C3`: for `Hold = Off` and `Sustain = Off`, verify the chord stays bridged during the `40 ms` staccato window (e.g. still valid at `25 ms`) and clears cleanly after `45 ms`.
   - `C6`: after the final `62`/`60` event in `C -> G/B`, tick `30.0f` ms (instead of `10.0f` ms) so `G/B` commits cleanly with `0` intermediate garbage commits.
2. **`tests/dpf_adapter_test.cpp` (`DPF9`):**
   - After sending the 4 `E7b5` Note-On events (~line 941), render `6` additional blocks (`7 * 5.33 ms = 37.3 ms > 28 ms`, instead of `2` blocks = `16 ms`) before asserting `stE.chordRootPc == 4 && stE.chordQuality == PL_CHORD_7B5`.
3. **`tests/poly_portamento_test.c` (`PP14`):**
   - Verify `PP14` passes as-is (expected: `250 ms - 40 ms = 210 ms > 100 ms` still snaps; `30 ms < 40 ms` still glides). Only adjust `offBlocks` if strictly needed to test across the `40 ms` release hold.
4. **`tests/harmony_test.c` (`H1..H22`):**
   - All existing assertions `H1..H22` are designed to pass without weakening! Double-check `H9` (`C3 -> G4` bass root = G), `H10` (`3 Tenors` ascending + `<= 2 HT` move), `H11` (`Avoid Lead` != 60), `H12` (`Custom [Bass, Tenor, Tenor]`), `H14` (`Big Choir 8v` bounds & pans), `H15` (`Scale` implied triad), `H16`/`H22` (zero onset spike), `H17` (`C6` soprano), `H18` (`Choir Motion` 0 % vs 100 %), `H19` (`45 ms` melody dip = 0 jumps).

---

## 4. New Deterministic Unit Tests

Add the following deterministic tests (zero allocations, pure C11, wired into existing `chord_detect_test.c` and `harmony_test.c`, plus `pl_rt_guard` verification):

### 4.1 In `tests/chord_detect_test.c` (`C7..C11`)
- **`C7` — Sloppy `E -> F` overlap (25 ms sticky old keys):** Hold `E-G#-B` 500 ms -> stagger `F-A-C` over `15 ms` -> release `E-G#-B` `25 ms` later. Assert: **exactly 1 chord change** directly to `F` (`0` glitch commits, does not get stuck on `E?`), and releasing old keys causes `0` re-settling jitter.
- **`C8` — Intentional common tone (`C-E-G -> C-F-A`, sticky `E` for 50 ms):** Hold `C`, release `G`, press `F` & `A`, keep `E` sticky past settle (`50 ms`). Assert: `E` is suppressed immediately while `C` stays -> direct `F/C` (`0` glitches, never stuck on `Fmaj7/C`).
- **`C9` — Intentional `Fmaj7` (`E` held > 200 ms):** After `F-A-C` commits, `E` stays held past `150 ms`. Assert: `overlapRecheck` cleanly upgrades to `Fmaj7/E` without glitches.
- **`C10` — Staccato bridge (`Chord Hold = Off`):** Release `C-E-G`, wait `25 ms` (0 keys), press `F-A-C`. Assert: `info.valid` stays `1` throughout the `25 ms` gap (`0` drop to `IDLE`), then commits `F`. Wait `45 ms` with 0 keys -> clears cleanly to `IDLE`.
- **`C11` — Silent explicit deep bass (`C1 + C2-E2-G2`):** Assert `info.explicitBass == 1`, `rootPc == 0`, `bassPc == 0`, and `pl_chord_format_name()` still outputs `"C"` (not `"C/C"`). Normal triad `C3-E3-G3` has `explicitBass == 0`; Slash-Chord `C/E` has `explicitBass == 1`.

### 4.2 In `tests/harmony_test.c` (`H23..H27`)
- **`H23` — Soft unison & smooth `Gospel SATB` progression (`C -> F -> G -> C -> E -> F -> E`):** Assert `0` voice crossings, upper-voice jumps `<= 4 HT`, every chord covers both root and 3rd, and 1-note / 2-note inputs never produce invalid notes or crossings.
- **`H24` — Off-pitch + strong vibrato immunity (`MIDI Chord` & `Scale`):** Run 3 s simulations (`dt = 2.67 ms`) of:
  1. `C4 ±55 ct` @ `5.5 Hz` (`MIDI Chord`, `Motion = 100 %`),
  2. `C4 +35 ct ±55 ct` @ `5.5 Hz` (`Scale SATB`, `Motion = 50 %`),
  3. `C4 +45 ct ±65 ct` @ `4.5 Hz` (`Scale SATB`, `Motion = 100 %`, `Avoid Lead = 1`),
  4. `C4 ±80 ct` @ `4.5 Hz` (`Scale SATB`).
  Assert: **0 voice target switches** across all 4 stress tests, while genuine melody steps (`+1 HT`, `+2 HT`, `+7 HT`) still commit cleanly to the exact target with `0` intermediate ghost notes.
- **`H25` — Continuous `Choir Motion` (`0 %` vs `50 %` vs `100 %`):** On held `C` major with lead jumping `C4 -> G4 -> C5`:
  - `0 %`: `0` movement on all voices.
  - `50 %`: Bass stays anchored (`delta == 0`), upper voices climb cleanly (`delta > 0`, no octave jumps).
  - `100 %`: Upper voices climb further (`delta(100%) > delta(50%)`), Bass may move gently when `explicitBass == 0`, and stays locked to bass PC when `explicitBass == 1`.
- **`H26` — Dual Bass spacing (`Big Choir 8v` across all 12 major keys):** Assert `Bass2 - Bass1 == 12` (exact octave) in all 8 fitting keys (`G, G#, A, Bb, B, C, C#, D`), `Bass2 - Bass1 == 0` (clean unison) in the 4 remaining keys (`Eb, E, F, F#`), and **0** muddy low intervals (`1..6 HT`) in any key.
- **`H27` — Event-driven & RT-guard check:** Verify zero allocations and zero locks (`pl_rt_guard`) across live chord changes, overlaps, and vibrato sweeps in `MIDI Chord` and `Scale` modes via `pl_instance`.

---

## 5. Verification Checklist

1. Build & run core tests (`cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON && cmake --build build-core --parallel && ctest --test-dir build-core -L core --output-on-failure`):
   - Confirm `chord_detect`, `harmony_test`, `poly_portamento`, `voice_unison`, `ab_null`, `offline_render`, `instance_render`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `core_include_hygiene`, `router`, `midi_poly_onset` all **PASS** (only the 5 documented pre-existing altlasten `psync_mod`, `psola_shift`, `psola_mix`, `package_d`, `package_e` unchanged).
2. Build & run DPF tests (`make dpf`, `make test-dpf`, plus `dpf_viz` and `dpf_presets` in `build-dpf-test`):
   - Confirm `DPF9` (updated wait), `DPF10`, `DPF11`, and all other DPF checks **PASS** with `0` RT-guard violations.
3. Verify `git diff --stat`: no files in `tmp/`, `tests/baseline/`, `src/core/pl_params.c`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` modified (docs updated during review/merge).
4. Commit cleanly on `feat/package-wp102-choir-voicing-debounce`. Do **NOT** run `git push`.
