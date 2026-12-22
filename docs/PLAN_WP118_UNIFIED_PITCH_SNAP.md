# PLAN — WP-118: Unified `Pitch Snap` & `Pitch Pull` Across All Modes & Removal of `MIDI Tracking: Relative`

**Source:** [OPEN_TOPICS.md](../OPEN_TOPICS.md) § 2 A (`WP-118`, direct follow-up to `WP-117`)  
**Branch:** `feat/wp118-unified-pitch-snap` (branched from `main`, after `1f15c61`)  
**Goal:** Eliminate the conceptual duplication between `MIDI Tracking: Relative` (in `MIDI Mono`/`MIDI Poly`) and `Pitch Snap < 100 %` (in `Scale`/`MIDI Chord`), creating one consistent, intuitive pitch-tracking model across **all** pitch-detected modes:
1. **U1 — Simplify `MIDI Tracking` (`pitchReference`) to 2 choices (`Target Note` / `Fixed Root`):** Remove `PL_REF_FOLLOW_INPUT` / `PL_POLY_REF_FOLLOW_INPUT` (`"Relative"`). `PL_REF_SNAP_TO_NOTE = 0` (`"Target Note"`) uses live pitch detection + `Pitch Snap` / `Pitch Pull`; `PL_REF_FIXED_A4 = 1` (`"Fixed Root"`) shifts against `Root Note` with `0 ms` detector dependency.
2. **U2 — Unified `Pitch Snap` (`0..100 %`), `Pitch Pull` (`0..4 s`) & Chromatic Hysteresis in `PL_PolyEngine` / `PL_PolySwap`:** Wire `PL_PARAM_HARMONY_TRACK` (`Pitch Snap`) and `PL_PARAM_HARMONY_PULL_SEC` (`Pitch Pull`) into `PL_PolyEngine` / `PL_PolySwap` so they work identically in `MIDI Mono` and `MIDI Poly` (when `MIDI Tracking = Target Note`) as well as in `Scale` and `MIDI Chord`. Apply unified chromatic hysteresis (`±0.65 st`, `28 ms` step debounce, `±1 st` debounce clamp) when `Pitch Snap < 100 %` in `MIDI Mono`/`MIDI Poly`, while keeping `Pitch Snap = 100 %` **100 % bit-identical** to `Target Note`.
3. **U3 — UI Consolidation (`Voices & Mix` vs. `Harmony`):** Move `Pitch Snap` and `Pitch Pull` out of the `Harmony` deck (`Voicing & Feel`) into the `Voices & Mix` deck (`Pitch Control & Glide`, right beneath `MIDI Tracking` / `Root Note`), update `MIDI Tracking` to a clean 2-segment bar (`Target Note` | `Fixed Root`), add mode-aware `paramEnabled()` / `paramContextHint()` rules, and update UI help texts and `docs/PARAMETERS.md`.
4. **U4 — Test, Preset & Golden Baseline Updates + New Unified Tests:** Migrate all test references to `PL_REF_FOLLOW_INPUT` / `PL_POLY_REF_FOLLOW_INPUT` / hardcoded `2.0f`, regenerate `docs/PARAMETERS.md` and `tests/baseline/params_golden.txt` (explicitly approved by the user — pre-1.0 contract update), verify `tests/baseline/instance_render.txt` (update ONLY if genuinely needed and report any exact delta), and add comprehensive unit tests verifying `Pitch Snap` (`0 / 50 / 100 %`), `Pitch Pull` (`1 s` gravity + 6-Hz vibrato pass-through), and `±0.65 st` chromatic hysteresis in `MIDI Mono` and `MIDI Poly`.

**Estimated Effort:** S–M · **Regression Risk:** Low–Medium

---

## 0. Strict Scope Lock & Invariants

Implement **exclusively** tasks **U1 through U4** below.

**Explicitly OUT OF SCOPE:**
- **0 parameter additions or removals:** `PL_PARAM_COUNT` stays **`103`**. Keep canonical parameter IDs `"harmonyTrack"` (`PL_PARAM_HARMONY_TRACK`, display label `"Pitch Snap"`) and `"harmonyPullSec"` (`PL_PARAM_HARMONY_PULL_SEC`, display label `"Pitch Pull"`) at their existing enum indices so existing DAW automation and presets map cleanly without renumbering `PL_ParamId`.
- **NO** changes to `src/core/pl_harmony.{h,c}` (WP-117 Scale Voronoi / Slope Gate / Interval Portamento and `MIDI Chord` stay **100 % untouched**!).
- **NO** changes to `src/analysis/pl_pitch_detect.c` or `Wet Attack Swell` (`WP-96`).
- **NO** `schemaVersion` bump (keep `schemaVersion = 2` so `state_test` and `dpf_adapter_test` schema contracts stay clean).
- **NO** edits to `tests/baseline/dataset_golden.csv`, `ab_null` audio references, `datasets/`, `third_party/`, or `engine_stability` T2 threshold.
- **NO** `git push`, no version bump, no `-march=native` / `-ffast-math`.
- **NO** edits to `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (maintained by reviewer on merge).
- Any temporary probes remain in `tmp/` and MUST NOT be committed.

**Hard Invariants:**
- Pure C11 in `src/core`, `src/dsp`, `src/midi` (no host/DPF/ImGui includes, no RT allocations/locks/logs, no NaN/Inf/denormal propagation).
- `0` samples additional audio latency.
- At `Pitch Snap = 100 %` (`snapPct >= 99.5 %`), `MIDI Mono` and `MIDI Poly` (`Target Note`) remain **100 % bit-identical** to `main`.
- `Scale`, `MIDI Chord`, `Free`, `Sidechain`, and `Fixed Stack` remain **100 % bit-identical** to `main`.
- `python3 scripts/gen_parameters_doc.py --check` and `python3 tests/ui_param_coverage.py` pass **103/103** with 0 findings.
- `make test`, `make test-dpf`, `make`, and `./scripts/ci.sh` (including `NN=1`, ASan, TSan, `engine_stability`) pass with **0 warnings** on own C/C++ code.

---

## U1 — Simplify `MIDI Tracking` (`pitchReference`) to 2 Choices (`Target Note` / `Fixed Root`)

### 1.1 Enum & Constant Cleanup
1. **`src/midi/pl_midi_types.h`:**
   ```c
   /* pitchReference (Choice-Indizes der Parameterliste, WP-118: 2-Wege-Wahl). */
   typedef enum {
       PL_REF_SNAP_TO_NOTE = 0, /* Target Note (mit Pitch-Detection + Pitch Snap/Pull) */
       PL_REF_FIXED_A4     = 1  /* Fixed Root (ohne Detection, feste Grundnote) */
   } PL_PitchReference;
   ```
   Remove `PL_REF_FOLLOW_INPUT`.
2. **`src/dsp/pl_poly_engine.h`:**
   ```c
   /* pitchReference (identisch zu PL_PitchReference / Choice-Indizes, WP-118). */
   #define PL_POLY_REF_SNAP_TO_NOTE ( 0 )
   #define PL_POLY_REF_FIXED_A4     ( 1 )
   ```
   Remove `PL_POLY_REF_FOLLOW_INPUT`.
3. **`src/core/pl_params.c`:**
   - Update `kPitchReferenceChoices`:
     ```c
     static const char* const kPitchReferenceChoices[2] =
         { "Target Note", "Fixed Root" };
     ```
   - Update `[PL_PARAM_PITCH_REFERENCE]`:
     - `min = 0.0`, `max = 1.0`, `def = 0.0`, `step = 1.0`, `choices = kPitchReferenceChoices`, `nChoices = 2`.
     - Description: `"Tracking mode in MIDI Mono/Poly: Target Note follows live pitch detection (shaped by Pitch Snap & Pitch Pull); Fixed Root shifts from Root Note without pitch detection."`
   - Update `[PL_PARAM_HARMONY_TRACK]` (`"Pitch Snap"`):
     - Change UI group from `"Harmony"` to `"Pitch"`.
     - Description: `"Continuous pitch snap across Scale, MIDI Chord, and MIDI Mono/Poly (Target Note): 0 % follows the singer's vibrato and scoops with chromatic/scale hysteresis, 100 % locks every voice to equal temperament."`
   - Update `[PL_PARAM_HARMONY_PULL_SEC]` (`"Pitch Pull"`):
     - Change UI group from `"Harmony"` to `"Pitch"`.
     - Description: `"Slow pitch gravity across Scale, MIDI Chord, and MIDI Mono/Poly (Target Note): 0 = off; 0.2..4 s is the pull time constant. Fast vibrato passes while steady intonation drifts back to pitch."`
   - Update `[PL_PARAM_GLIDE_MS]` description: replace `"in Target Note/Relative"` with `"in Target Note"`.
   - Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py`.

---

## U2 — Unified `Pitch Snap`, `Pitch Pull` & Chromatic Hysteresis in `PL_PolyEngine` / `PL_PolySwap`

### 2.1 Thread-Safe Setters & Swap Mirroring
1. **`src/dsp/pl_poly_engine.h` & `src/dsp/pl_poly_engine.c`:**
   - Add atomic parameters to `PL_PolyEngine`:
     ```c
     PL_ATOMIC_FLOAT pitchSnapPct;   /* 0..100 %, default 100.0f */
     PL_ATOMIC_FLOAT pitchPullSec;   /* 0..4 s,   default 0.0f   */
     ```
   - Add block-thread chromatic hysteresis & pull state to `PL_PolyEngine` (zero allocations, reset in `init` / `prepare` / `reset`):
     ```c
     int    snapRefMidi;      /* locked reference MIDI note (-1 = uninitialized) */
     int    snapRefInit;      /* 1 once snapRefMidi is valid */
     int    snapCandMidi;     /* candidate MIDI note for step debounce (-1 = none) */
     float  snapCandHoldMs;   /* elapsed candidate hold time (ms) */
     float  snapUnvoicedMs;   /* consecutive unvoiced time (ms) */
     int    snapOnsetPending; /* 1 after >= 40 ms unvoiced pause */
     double snapSlowDrift;    /* 1-pole EMA drift (semitones) for Pitch Pull */
     double snapKeptDev;      /* effective kept deviation (semitones) applied in note_factor */
     ```
   - Named constants in `src/dsp/pl_poly_engine.c` (matching `pl_harmony.c` for unified feel across all modes):
     ```c
     #define PL_POLY_SNAP_HYST_SEMIS  0.65  /* unified +-65 ct chromatic hysteresis */
     #define PL_POLY_SNAP_STEP_MS    28.0f  /* unified 28 ms step confirmation */
     #define PL_POLY_SNAP_PAUSE_MS   40.0f  /* unvoiced gap triggering fresh onset */
     ```
   - Public API in `src/dsp/pl_poly_engine.h`:
     ```c
     void  pl_poly_engine_set_pitch_snap(PL_PolyEngine* eng, float snapPct);
     float pl_poly_engine_get_pitch_snap(const PL_PolyEngine* eng);
     void  pl_poly_engine_set_pitch_pull(PL_PolyEngine* eng, float pullSec);
     float pl_poly_engine_get_pitch_pull(const PL_PolyEngine* eng);
     ```
     Clamp `snapPct` to `[0.0f, 100.0f]` (default `100.0f` if non-finite) and `pullSec` to `[0.0f, 4.0f]` (default `0.0f` if non-finite).
   - Default `refMode` in `pl_poly_engine_create()` / `init`: change from `PL_POLY_REF_FOLLOW_INPUT` to `PL_POLY_REF_SNAP_TO_NOTE`, with `pitchSnapPct = 100.0f`, `pitchPullSec = 0.0f`.
2. **`src/dsp/pl_poly_swap.h` & `src/dsp/pl_poly_swap.c`:**
   - Mirror `_Atomic float pitchSnapPct` (default `100.0f`) and `_Atomic float pitchPullSec` (default `0.0f`) on `PL_PolySwap`.
   - Default `s->refMode` in `pl_poly_swap_create()` changed from `PL_POLY_REF_FOLLOW_INPUT` to `PL_POLY_REF_SNAP_TO_NOTE`.
   - Apply both on active engine & during rebuild/swap (`pl_poly_engine_set_pitch_snap`, `pl_poly_engine_set_pitch_pull`), identical to `wetAttackSwellMs`.
   - Public API:
     ```c
     void  pl_poly_swap_set_pitch_snap(PL_PolySwap* s, float snapPct);
     float pl_poly_swap_get_pitch_snap(const PL_PolySwap* s);
     void  pl_poly_swap_set_pitch_pull(PL_PolySwap* s, float pullSec);
     float pl_poly_swap_get_pitch_pull(const PL_PolySwap* s);
     ```

### 2.2 Unified Hysteresis + Snap/Pull Math (`src/dsp/pl_poly_engine.c`)
1. **Per-block tracker helper `poly_update_pitch_snap_state(PL_PolyEngine* eng, int nSamples)`:**
   Call at the start of `pl_poly_engine_process()` (before voice/event factor updates, right alongside `poly_prepare_block_swell` / `poly_step_block_humanize`):
   - Compute `dtMs = (eng->sampleRate > 0.0 && nSamples > 0) ? (float)((double)nSamples * 1000.0 / eng->sampleRate) : 0.0f;`
   - If `PL_ATOMIC_LOAD_RLX(&eng->refMode) != PL_POLY_REF_SNAP_TO_NOTE`:
     - Set `eng->snapKeptDev = 0.0;` and return (zero work in `Fixed Root` / `Free` / `Fixed Stack`).
   - Load `snapPct = clamp(PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct), 0, 100)` and `pullSec = clamp(PL_ATOMIC_LOAD_RLX(&eng->pitchPullSec), 0, 4)`.
   - If `!eng->detVoiced || !(eng->detF0 > 0.0f) || !isfinite(eng->detF0)`:
     - Accumulate `eng->snapUnvoicedMs = fminf(eng->snapUnvoicedMs + dtMs, 1000.0f);`
     - If `eng->snapUnvoicedMs >= PL_POLY_SNAP_PAUSE_MS`:
       `eng->snapOnsetPending = 1; eng->snapCandMidi = -1; eng->snapCandHoldMs = 0.0f; eng->snapSlowDrift = 0.0;`
     - Return (keep `snapRefMidi` frozen across brief consonants, just like `pl_harmony`).
   - Voiced frame:
     - Reset `eng->snapUnvoicedMs = 0.0f;`
     - Compute `const double a4 = (eng->a4 > 0.0f && isfinite(eng->a4)) ? (double)eng->a4 : 440.0;`
     - `const double inputMidi = 69.0 + 12.0 * log2((double)eng->detF0 / a4);`
     - `const int qNow = (int)floor(inputMidi + 0.5);`
     - **Immediate lock on cold start / fresh phrase after pause (`!eng->snapRefInit || eng->snapOnsetPending`):**
       - Lock immediately to `qNow` (`eng->snapRefMidi = qNow; eng->snapRefInit = 1; eng->snapOnsetPending = 0; eng->snapCandMidi = -1; eng->snapCandHoldMs = 0.0f; eng->snapSlowDrift = 0.0;`).
       - Note why immediate lock on fresh onset is critical in `MIDI Mono/Poly`: unlike `Scale` mode (which must wait to pick a scale harmony note), in `MIDI Mono/Poly` the **target note** already comes from the MIDI keyboard — locking `snapRefMidi` immediately on frame 1 guarantees zero attack lag and preserves immediate single-block test semantics!
     - **Steady / Legato chromatic hysteresis (`±0.65 st` + `28 ms` step confirmation):**
       - If `fabs(inputMidi - (double)eng->snapRefMidi) <= PL_POLY_SNAP_HYST_SEMIS`:
         - Stay locked (`eng->snapCandMidi = -1; eng->snapCandHoldMs = 0.0f;`).
       - Else:
         - Track candidate zone (`±0.65 st` around `snapCandMidi`, identical to `h_track_candidate` in `pl_harmony.c`):
           - If `eng->snapCandMidi < 0 || fabs(inputMidi - (double)eng->snapCandMidi) > PL_POLY_SNAP_HYST_SEMIS`:
             `eng->snapCandMidi = qNow; eng->snapCandHoldMs = dtMs;`
           - Else: `eng->snapCandHoldMs += dtMs;`
         - Commit when `eng->snapCandHoldMs >= PL_POLY_SNAP_STEP_MS`:
           `eng->snapRefMidi = eng->snapCandMidi; eng->snapCandMidi = -1; eng->snapCandHoldMs = 0.0f; eng->snapSlowDrift = 0.0;`
     - **Compute `dev`, clamp to `±1.0 st` during debounce, apply `Pitch Pull`, and compute `snapKeptDev`:**
       ```c
       double dev = inputMidi - (double)eng->snapRefMidi;
       if (dev > 1.0) dev = 1.0;
       if (dev < -1.0) dev = -1.0;
       double devAfterPull = dev;
       if (pullSec > 0.02f && dtMs > 0.0f) {
           const double dtSec = (double)dtMs * 0.001;
           const double alpha = 1.0 - exp(-dtSec / (double)pullSec);
           if (eng->snapSlowDrift == 0.0) {
               if (dev != 0.0)
                   eng->snapSlowDrift = dev * alpha;
           } else {
               eng->snapSlowDrift += (dev - eng->snapSlowDrift) * alpha;
               devAfterPull = dev - eng->snapSlowDrift;
           }
       } else {
           eng->snapSlowDrift = 0.0;
       }
       const double snap01 = (snapPct < 0.0f) ? 0.0 : ((snapPct > 100.0f) ? 1.0 : (double)snapPct * 0.01);
       eng->snapKeptDev = (snap01 >= 0.995) ? 0.0 : (devAfterPull * (1.0 - snap01));
       ```
2. **In `pl_poly_engine_set_detected_f0_ex()`:**
   - When `onset != 0` and voiced: set `eng->snapOnsetPending = 1;` so the next `poly_update_pitch_snap_state` immediately re-anchors `snapRefMidi` and resets `snapSlowDrift = 0.0` on explicit detector onsets (preventing stale pre-onset reference/drift).
3. **In `note_factor_ex()` and `note_factor_float_ex()` (`PL_POLY_REF_SNAP_TO_NOTE`):**
   - Remove the `PL_POLY_REF_FOLLOW_INPUT` case completely.
   - Update `PL_POLY_REF_SNAP_TO_NOTE`:
     ```c
     case PL_POLY_REF_SNAP_TO_NOTE: {
         if (eng->detVoiced && eng->detF0 > 0.0f) {
             const double snapPct = (double)PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct);
             if (snapPct >= 99.5) {
                 /* 100 % Pitch Snap: exact Target Note (100 % bit-identical). */
                 double fn = a4 * exp2(((double)note - 69.0) / 12.0);
                 f = fn / (double)eng->detF0;
             } else {
                 const double inputMidi = 69.0 + 12.0 * log2((double)eng->detF0 / a4);
                 double keptDev;
                 if (eng->snapRefInit) {
                     keptDev = eng->snapKeptDev;
                 } else {
                     /* Cold noteOn before first process block: instantaneous deviation. */
                     const double refN = floor(inputMidi + 0.5);
                     const double snap01 = (snapPct < 0.0) ? 0.0 : (snapPct * 0.01);
                     keptDev = (inputMidi - refN) * (1.0 - snap01);
                 }
                 f = exp2((((double)note - inputMidi) + keptDev) / 12.0);
             }
         } else {
             f = 1.0;
         }
         break;
     }
     ```
     (Use `(double)midi` instead of `(double)note` in `note_factor_float_ex()`.)
   - Update `ref_is_detector_driven()` and all `PL_POLY_REF_FOLLOW_INPUT` checks in `src/dsp/pl_poly_engine.c`:
     - `ref_is_detector_driven`: `return (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_SNAP_TO_NOTE) ? 1 : 0;`
4. **Wire into `src/core/pl_instance.c`:**
   - In `apply_param` (around line 955): for `PL_PARAM_HARMONY_TRACK` call `pl_poly_swap_set_pitch_snap(s->polySwap, val)`; for `PL_PARAM_HARMONY_PULL_SEC` call `pl_poly_swap_set_pitch_pull(s->polySwap, val)`.
   - In `pl_instance_process()` (`MIDI Mono` and `MIDI Poly` branches, right next to `pl_poly_swap_set_reference`): push block-local `bget(s, PL_PARAM_HARMONY_TRACK)` via `pl_poly_swap_set_pitch_snap()` and `bget(s, PL_PARAM_HARMONY_PULL_SEC)` via `pl_poly_swap_set_pitch_pull()`.
   - In `pl_instance_process()` around line 3835 (`Freeze Pitch Follow = Live In` in `MIDI Mono/Poly`):
     Replace:
     ```c
     + ((freezeFollowLive && s->frame.reference == PL_REF_FOLLOW_INPUT)
        ? freezeFollowSemis : 0.0f);
     ```
     with:
     ```c
     const float snapPct = pl_clampf(bget(s, PL_PARAM_HARMONY_TRACK), 0.0f, 100.0f);
     const float liveFollowWeight = (freezeFollowLive
                                     && s->frame.reference == PL_REF_SNAP_TO_NOTE
                                     && snapPct < 99.5f)
                                    ? (1.0f - snapPct * 0.01f) : 0.0f;
     const float semis = block_semitones(s)
                       + pl_bend_get_semis(&s->bend)
                       + liveFollowWeight * freezeFollowSemis;
     ```
   - Verify no remaining occurrences of `PL_REF_FOLLOW_INPUT` or `PL_POLY_REF_FOLLOW_INPUT` exist anywhere in `src/` or `hosts/`.

---

## U3 — UI Consolidation (`Voices & Mix` vs. `Harmony`)

1. **`hosts/dpf/PitchLabDpfUIDeckCore.cpp` (`drawDeckVoiceMix`):**
   - In the left card **`Pitch Control & Glide`**:
     - `MIDI Tracking` segmented bar now has **2 segments** (`"Target Note"`, `"Fixed Root"`) — remove the 3-way narrow-card `{ "Target", "Relative", "Root" }` workaround; 2 options fit cleanly at all widths.
     - Add **`Pitch Snap`** (`PL_PARAM_HARMONY_TRACK`, `t.emerald`, `cw`, `"%.0f %%"`) and **`Pitch Pull`** (`PL_PARAM_HARMONY_PULL_SEC`, `t.emerald`, `cw`, `"%.2f s"`) right beneath `Root Note` (order: `Pitch Mode`, `MIDI Tracking`, `Root Note`, `Pitch Snap`, `Pitch Pull`, `Pitch Offset`, `Glide`, `Portamento` — 8 rows total).
     - Set compact row spacing matching `PitchLabDpfUIDeckHumanize.cpp` so all 8 rows fit cleanly without scrollbar at both desktop and compact `760×640` heights:
       ```cpp
       rowPitchOverride_ = (size.y < 250.0f) ? 20.0f : 23.0f;
       ...
       rowPitchOverride_ = 0.0f;
       ```
       (Verify visually / via `dpf_viz_test` that no widget clips outside the card.)
2. **`hosts/dpf/PitchLabDpfUIDeckHarmony.cpp`:**
   - Remove `drawLabeledSlider("Pitch Snap", PL_PARAM_HARMONY_TRACK, ...)` and `drawLabeledSlider("Pitch Pull", PL_PARAM_HARMONY_PULL_SEC, ...)` from the `Voicing & Feel` card (`Choir Motion` and `Avoid Lead` remain there).
3. **`hosts/dpf/PitchLabDpfUIControls.cpp`:**
   - In `paramEnabled(int index)`:
     - Fix `case PL_PARAM_FIXED_REFERENCE_NOTE:` from `ref == 2` to `ref == PL_REF_FIXED_A4` (`1`).
     - Add:
       ```cpp
       case PL_PARAM_HARMONY_TRACK:
       case PL_PARAM_HARMONY_PULL_SEC:
           return isOneOf(source, PL_SRC_HARMONY_SCALE, PL_SRC_HARMONY_CHORD)
               || (isOneOf(source, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY)
                   && ref == PL_REF_SNAP_TO_NOTE);
       ```
   - In `paramContextHint(int index)`:
     - Add:
       ```cpp
       case PL_PARAM_HARMONY_TRACK:
       case PL_PARAM_HARMONY_PULL_SEC:
           return "Only in Scale, MIDI Chord, or MIDI Mono/Poly (Target Note)";
       ```
   - Keep `Pitch Pull` `"Off"` formatting (`index == PL_PARAM_HARMONY_PULL_SEC && v < 0.02f`) intact.
4. **`hosts/dpf/PitchLabDpfUIHelp.cpp`:**
   - Move `PL_PARAM_HARMONY_TRACK` and `PL_PARAM_HARMONY_PULL_SEC` from the Harmony help section into the Pitch / Voices & Mix help section.
   - Update help descriptions for `PL_PARAM_PITCH_REFERENCE` (2-way: Target Note vs. Fixed Root), `PL_PARAM_HARMONY_TRACK` (unified across Scale, MIDI Chord, and MIDI Mono/Poly Target Note), `PL_PARAM_HARMONY_PULL_SEC`, and `PL_PARAM_GLIDE_MS`.
5. **`hosts/dpf/PitchLabDpfUIDeckDetection.cpp`:**
   - Confirm line 223 (`ref == PL_REF_FIXED_A4`) compiles cleanly with the updated enum value `1`.
6. **`hosts/dpf/DpfPresets.cpp`:**
   - Audit every `setParam(..., PL_PARAM_PITCH_REFERENCE, ...)` call (currently only `0.0` in `MIDI Poly Synth`, which stays `0.0 = Target Note` with default `Pitch Snap = 100 %`).

---

## U4 — Tests, Golden Updates & New Unit Tests

### 4.1 Migrate Existing Tests
Update every test that referenced removed `PL_REF_FOLLOW_INPUT` / `PL_POLY_REF_FOLLOW_INPUT` or hardcoded `pitchReference = 1.0f / 2.0f`:
- **Direct engine/swap tests using `PL_POLY_REF_FOLLOW_INPUT`** (`poly_attack_test.c`, `mixer_test.c`, `load_profile_test.c`, `package_d_test.c`, `poly_reinit_test.c`, `reconfigure_load_test.c`, `poly_test.c`, `regression_test.c`, `poly_bench.c`):
  Replace `pl_poly_*_set_reference(x, PL_POLY_REF_FOLLOW_INPUT)` with:
  ```c
  pl_poly_*_set_reference(x, PL_POLY_REF_SNAP_TO_NOTE);
  pl_poly_*_set_pitch_snap(x, 0.0f);
  ```
- **Instance tests using hardcoded `2.0f` for Fixed Root** (`mono_play_test.c`, `mode_switch_stress_test.c`):
  Replace `2.0f` with `(float)PL_REF_FIXED_A4`.
- **Instance tests using `PL_REF_FOLLOW_INPUT` or hardcoded `1.0f` for Follow Input** (`midi_expressivity_test.c`, `router_test.c`, `state_test.c`, `instance_render_test.c`, `midi_poly_onset_test.c`):
  - `midi_expressivity_test.c:900`: use `PL_REF_SNAP_TO_NOTE` + `PL_PARAM_HARMONY_TRACK = 0.0f`.
  - `router_test.c:204`: update to `(float)PL_REF_FIXED_A4` or `PL_REF_SNAP_TO_NOTE` matching the test's intent.
  - `state_test.c:254`: `cfg.value[PL_PARAM_PITCH_REFERENCE] = 1.0f;` stays valid (`1.0f = Fixed Root`, still non-default!).
  - `instance_render_test.c:209`: change `PL_PARAM_PITCH_REFERENCE = 0.0f` (`Target Note`) + `PL_PARAM_HARMONY_TRACK = 0.0f` (`Pitch Snap = 0 %`, exact equivalent of old Follow Input). Run `instance_render_test`: if it passes with `tests/baseline/instance_render.txt` untouched, do NOT touch `instance_render.txt`; if the unified hysteresis causes any deterministic block delta, regenerate `tests/baseline/instance_render.txt` via `PL_UPDATE_BASELINES=1` and explicitly report the exact reason & delta.
- **`tests/params_test.c`:**
  Update `pitchReference` checks (`max == 1.0`, `nChoices == 2`, choice `0 = "Target Note"`, choice `1 = "Fixed Root"`; no choice `2`).
- **Regenerate `docs/PARAMETERS.md` and `tests/baseline/params_golden.txt`:**
  1. `python3 scripts/gen_parameters_doc.py`
  2. `PL_UPDATE_BASELINES=1 ./build-core/tests/pl_params_contract_test`
  3. Inspect `git diff tests/baseline/params_golden.txt` to confirm ONLY the `pitchReference` line changed (`0 2 0 ... Target Note, Relative, Fixed Root` → `0 1 0 ... Target Note, Fixed Root`) — all other 102 lines MUST stay **100 % byte-identical**! Explicitly report this baseline update in the final summary.

### 4.2 New Unified Pitch Snap & Pull Tests (`tests/poly_test.c` or `tests/midi_expressivity_test.c`)
Add dedicated deterministic tests (0 `datasets/` dependency, RT-guard verified) covering the new unified behavior in `MIDI Mono` and `MIDI Poly`:
1. **`UNIF1` — Continuous `Pitch Snap` (`0 % / 50 % / 100 %`) in `MIDI Poly` & `MIDI Mono` (`Target Note`):**
   - Feed vocal `C4 + 30 ct` (`f0 = 440 * 2^((60.3 - 69)/12)`) with MIDI Note `E4 (64)`:
     - `Pitch Snap = 100 %`: output locks strictly to `E4` (`0 ct` residual, bit-identical to `Target Note`).
     - `Pitch Snap = 50 %`: output sits at `E4 + 15 ct` (`±1 ct`).
     - `Pitch Snap = 0 %`: output sits at `E4 + 30 ct` (`±1 ct`, exact equivalent of legacy `Relative`).
   - Verify `Fixed Root` ignores `Pitch Snap` and `Pitch Pull` completely (pure `note - fixedReferenceNote`).
2. **`UNIF2` — Unified Chromatic Hysteresis (`±65 ct`, `28 ms`) at `Pitch Snap = 0 %`:**
   - Start at `C4 (60.0)` with MIDI `E4 (64)`, then apply `±55 ct` vibrato at `5.5 Hz` centered at `C4 + 5 ct` (`59.50..60.60`): verify `snapRefMidi` NEVER flips to `C#4` or `B3` (0 octave/semitone glitches across `1 s`, output pitch stays smoothly centered around `E4 + 5 ct`).
   - Step cleanly to `D4 (62.0)`: verify `snapRefMidi` commits to `62` after `~28 ms` (not on block 1), and during the `28 ms` debounce `dev` stays clamped to `±1.0 st` (no wild jump).
3. **`UNIF3` — Unified `Pitch Pull` (`1.0 s`) in `MIDI Poly` (`Pitch Snap = 0 %`):**
   - Feed steady `C4 + 30 ct` for `3 s`: verify initial block preserves full `+30 ct` expression, and after `3 s` steady offset pulls to `< 3 ct` of `E4`.
   - Then superimpose `6 Hz`, `±20 ct` vibrato: verify `> 75 %` of the vibrato amplitude passes through untouched.
   - Trigger a `> 40 ms` unvoiced pause + fresh onset: verify `snapSlowDrift` resets to `0.0` (fresh phrase starts with full expression).
4. **`UNIF4` — RT-Guard & NaN/Inf Safety:**
   - Sweep `Pitch Snap` (`0..100 %`), `Pitch Pull` (`0..4 s`), `MIDI Tracking` (`0 ↔ 1`), `NAN`/`INFINITY` inputs under `pl_rt_guard` → 0 allocations/locks, all samples finite.

---

## Verification Gate (All Must Pass Before Reporting Done)

1. `make test` — **100 % green** (all core + DPF tests, including `params_contract`, `parameters_doc_up_to_date`, `state_test`, `instance_render_test`, and new `UNIF1`–`UNIF4`).
2. `make test-dpf` — **3/3 green** under ASan/UBSan (`dpf_adapter`, `dpf_presets`, `dpf_viz`).
3. `make` — Release build of all 4 DPF artifacts (`CLAP`, `LV2`, `VST3`, `Standalone`), **0 warnings** on own C/C++ code.
4. `python3 scripts/gen_parameters_doc.py --check && python3 tests/ui_param_coverage.py` — **103/103 PASS, 0 findings**.
5. `./scripts/ci.sh` — Full CI green (core, full DPF, ASan, TSan, `engine_stability` with `NN=1`, **0 warnings**).
6. Verify zero leftover occurrences of `PL_REF_FOLLOW_INPUT` or `PL_POLY_REF_FOLLOW_INPUT` in `src/`, `hosts/`, `tests/`.
7. Verify `git diff --stat` contains NO edits to `docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`, or `tmp/`, and commit cleanly on `feat/wp118-unified-pitch-snap` (no `git push`). Explicitly list any updated baseline file (`tests/baseline/params_golden.txt`, and `tests/baseline/instance_render.txt` if modified) with exact diff summary in the final report.
