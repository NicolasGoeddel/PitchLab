# Implementation Plan — Package WP-81f: Chord Hold Persistence & Full 64-Order NN Formant Visualization

- **Base branch:** `main` (at `4bce2a3` + roadmap/plan commit). Create feature branch `feat/package-wp81f-chord-hold-nn-viz`.
- **Scope:** Two surgical, strictly scoped bug fixes with zero parameter-contract changes (`PL_PARAM_COUNT` remains `51`; `tests/baseline/params_golden.txt` MUST NOT change; all audio goldens MUST remain bit-identical).
- **Hard constraints (`AGENTS.md`):**
  - Pure C11 in `src/core/` and `src/dsp/` — no C++, no JUCE/DPF includes.
  - Real-time audio thread: zero allocations, locks, logs, or file I/O.
  - Do NOT touch `third_party/DPF/`, `datasets/`, or `tests/baseline/*`.
  - No `git push`.
  - **CRITICAL (Xvfb displays):** If you capture UI verification screenshots with Xvfb, NEVER use displays `:99` through `:106` (those belong to the user's running WebRig DAW). Always use a safe display number `< 99` or `> 106` (e.g. `:95`).

---

## Step 0 — Baseline Reproduction (Measure / Verify Before Editing)

Before modifying any production code, verify both bugs reproducibly:

1. **Bug 1 (Chord Hold wiped on Engine / Window latency restart):**
   - When switching `Pitch Engine` or changing `Pitch-Sync Window`, latency changes and `PitchLabDpfPlugin` calls `setLatency(lat)`. Hosts commonly react by calling `deactivate()` -> `activate()` -> `pl_instance_prepare()`.
   - In `src/core/pl_instance.c:1260`, `pl_instance_prepare()` unconditionally executes `pl_chord_detect_reset(&s->chordDetect)` and sets `s->harmonyChordActive = 0`, which clears the held chord even when `Pitch Mode == MIDI Chord` and `Chord Hold == On`.
   - Confirm in a quick test or trace that after holding a chord (`C major`) in `MIDI Chord` + `Chord Hold = On` and calling `pl_instance_release()` + `pl_instance_prepare()` (simulating a DAW latency restart on `Pitch Engine` or `Pitch-Sync Window` change), `uiChordQuality` drops to `PL_CHORD_NONE` and the chord is lost.

2. **Bug 2 (`NN-k64` plotted with only 12 coefficients & active on `Classic LPC`):**
   - In `hosts/dpf/DpfVizStage.cpp:432`, `computeLpcEnvelopeDb(nnK, std::min(nk, 12), sr, envNnRawDb_)` truncates the 64-element NN prediction to order `12`, even though `PL_FNN_OUT = 64` and `PL_VP_NN_K_COUNT = 64`.
   - In `src/dsp/pl_voice_pool.c:500`, `pl_voice_pool_prepare()` calls `pl_formant_nn_init(&pool->diagNn, ...)` which resets `diagNn.modelIndex = 0` (`Default`) without restoring `pool->formantModel`.
   - In `src/dsp/pl_voice_pool.c:1891` (`pl_voice_pool_compute_formant_nn_diag`), NN diagnostic inference runs even when `pool->formantModel == 0` (`Classic LPC`), using model `0` (`Default`), so toggling `Classic LPC` <-> `Default` shows the exact same violet `NN-k64` curve in the UI!

---

## Fix 1 — Preserve Held Chord Across Latency / Prepare Restarts

### 1.1 Helper in `src/core/pl_chord_detect.{h,c}`
Add a small, allocation-free helper:
```c
/* Clears live physical key/sustain/collection state (e.g. on host
 * deactivate/activate after a latency change) while preserving a
 * committed chord when holdEnabled != 0 (marking it as held = 1). */
void pl_chord_detect_reset_keep_held(PL_ChordDetect* cd, int holdEnabled);
```
Behavior:
- If `cd == NULL`: return.
- If `!holdEnabled || !cd->committed.valid || cd->committed.pcMask == 0`: delegate to `pl_chord_detect_reset(cd)`.
- Otherwise:
  - Save `PL_ChordInfo saved = cd->committed;`
  - Clear `keyDown[128]`, `sustained[128]`, `sustainPedal = 0`, `pending = 0`, `collectMs = 0.0f`, `sinceLastNoteMs = 0.0f`.
  - Restore `cd->committed = saved;` and set `cd->committed.held = 1;` (so the held chord stays active immediately on the next `pl_chord_detect_tick(..., holdEnabled=1, ...)` with zero stuck physical keys).

### 1.2 Preserve held chord in `src/core/pl_instance.c` (`pl_instance_prepare`)
At `src/core/pl_instance.c:1255-1267` inside `pl_instance_prepare()`:
- Inspect the target mode & hold parameter from `s` (already populated by `store_initial(s, initial)` at line 1201):
  ```c
  const int keepChord =
      ((int)(pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f) == PL_SRC_HARMONY_CHORD)
      && (pget(s, PL_PARAM_HARMONY_CHORD_HOLD) > 0.5f)
      && s->chordDetect.committed.valid
      && (s->chordDetect.committed.pcMask != 0);
  ```
- If `keepChord`:
  - Call `pl_chord_detect_reset_keep_held(&s->chordDetect, 1);`
  - Set `s->harmonyChordActive = 1;` (CRITICAL: prevents lines 2094-2096 from resetting `chordDetect` on the first audio block after `prepare()`!)
  - Populate the UI atomics directly from `s->chordDetect.committed`:
    - `uiChordRootPc` = `s->chordDetect.committed.rootPc`
    - `uiChordBassPc` = `s->chordDetect.committed.bassPc`
    - `uiChordQuality` = `(int)s->chordDetect.committed.quality`
    - `uiChordHeld` = `1`
- Else (default / fresh instance / non-chord mode / `Chord Hold == Off`):
  - Exact existing behavior: `pl_chord_detect_reset(&s->chordDetect); s->harmonyChordActive = 0;` and clear `uiChord*` atomics to `-1 / PL_CHORD_NONE / 0`.
- Verify that:
  - Explicit `All-Notes-Off` / MIDI panic STILL clears the held chord.
  - Switching `Pitch Mode` away from `MIDI Chord` (and back) STILL clears the held chord.
  - Turning `Chord Hold` `Off` clears the held chord on the next tick (existing behavior).
  - Switching `Pitch Engine` (e.g. WSOLA -> Pitch-Sync FFT -> PSOLA) or changing `Pitch-Sync Window` (e.g. 40 ms -> 80 ms) keeps the held chord alive BOTH during an in-place swap AND across a full host `release()` + `prepare()` cycle!

---

## Fix 2 — Full 64-Order `NN-k64` Visualization & Accurate `Classic LPC` State

### 2.1 `src/dsp/pl_voice_pool.c`
1. In `pl_voice_pool_prepare()` (around line 500), right after `pl_formant_nn_init(&pool->diagNn, pool->sampleRate, PL_FNN_SMOOTH_MS);`:
   ```c
   pl_formant_nn_set_model(&pool->diagNn,
                           (pool->formantModel > 0) ? (pool->formantModel - 1) : 0);
   ```
   so changing engine/window/FFT never silently reverts `diagNn` back to model `0` (`Default`) when `Nicolas` or `Nicolas V1` is selected!
2. In `pl_voice_pool_compute_formant_nn_diag()` (around line 1891):
   - If `pool->formantModel <= 0` (`Classic LPC`), do NOT run NN inference: return `0` immediately (zeroing `nnK` for `maxNnK` is good hygiene if `nnK != NULL && maxNnK > 0`).
   - Also check `pl_voice_pool_get_formant_diag()` (line 1942): when `pl_voice_pool_compute_formant_nn_diag()` returns `0`, ensure `nnK` is zeroed so callers never read uninitialized values.
   - Check if any existing test calls `pl_voice_pool_get_formant_diag()` with `formantModel == 0` expecting NN output! Run `grep -rn "get_formant_diag\|compute_formant_nn_diag" tests/` BEFORE changing this; if a legacy unit test sets `formantMode = Preserve` without setting `formantModel > 0`, note and update cleanly (or check carefully so we don't break any test contract!).

### 2.2 `hosts/dpf/DpfVizStage.cpp`
1. **Fix the 12-order truncation bug** at `hosts/dpf/DpfVizStage.cpp:432`:
   - Change:
     ```cpp
     computeLpcEnvelopeDb(nnK, std::min(nk, 12), sr, envNnRawDb_);
     ```
     to:
     ```cpp
     computeLpcEnvelopeDb(nnK, std::min(nk, 64), sr, envNnRawDb_);
     ```
   - Verify `computeLpcEnvelopeDb` handles `order == 64` cleanly (it already does for `srcK` on line 429).
2. **Respect `PL_PARAM_FORMANT_MODEL` in Spectrum & Formant view**:
   - Read `const int fmodel = static_cast<int>(host.vizParam(PL_PARAM_FORMANT_MODEL) + 0.5f);`.
   - In `computeSpectra()` (lines 414-485):
     - Only treat `nnValid` as true when `fmode == 1 && fmodel > 0` AND `nnK` has non-zero coefficients.
     - Whenever `fmode != 1 || fmodel == 0 || !nnValid`, clear `nnSmInit_ = false` (so switching from `Default`/`Nicolas` to `Classic LPC` immediately hides the violet curve instead of freezing stale data!).
   - In the spectrum plot draw path (`hosts/dpf/DpfVizStage.cpp:1286`):
     - Change `if (showNnK_ && nnSmInit_ && fmode == 1)` to `if (showNnK_ && nnSmInit_ && fmode == 1 && fmodel > 0)`.
   - In the Spectrum legend pill (`hosts/dpf/DpfVizStage.cpp:680-713`):
     - Keep the `NN-k64` toggle pill clickable as before, and when `fmode != 1 || fmodel == 0`, render it muted/inactive (or keep its toggle state visible with reduced alpha) so the user immediately sees that `Classic LPC` has no NN curve active. (Keep layout geometry/width identical so no overlap at `760x640` or `1140x800`!)

---

## Verification & Gates

1. **Unit tests (`tests/chord_detect_test.c`):**
   - Add **C5**: `pl_chord_detect_reset_keep_held()` preserves a held chord (`C major`, `held == 1`, `pcMask`, `rootPc`, `bassPc`, `quality`), clears live physical keys & pending state, and with `holdEnabled == 0` performs a full reset.
2. **DPF / Instance integration test (`tests/dpf_adapter_test.cpp`):**
   - Add **DPF11 (Chord Hold across Engine/Window restart + NN-k64 64-order diag)**:
     - Part A: Set `Pitch Mode = MIDI Chord`, `Chord Hold = On`, play & release `Cmaj` (`C3/E3/G3`), verify held chord is active (`C`). Now change `Pitch Engine` (e.g. `WSOLA -> Pitch-Sync FFT`) and `Pitch-Sync Window` (`40 -> 80 ms`) AND execute a full `deactivate()` + `activate()` (`pl_instance_release` + `pl_instance_prepare`) cycle. Run audio blocks with a sung `C4` tone and verify:
       1. `uiChordQuality == PL_CHORD_MAJ`, `uiChordRootPc == 0`, `uiChordHeld == 1` remain intact immediately after restart and across blocks.
       2. Harmony voices remain active and produce non-silent shifted output.
       3. Explicit `All-Notes-Off` or switching `Pitch Mode` to `Free` still clears the chord cleanly.
       4. Zero RT-guard violations.
     - Part B: With `WSOLA`, `Formant = Preserve`, feed voiced audio with non-unity pitch shift (`+5 st`):
       1. With `Formant Model = Classic LPC (0)`: `pl_instance_get_formant_diag` returns `nnK` all zero (no NN active).
       2. With `Formant Model = Default (1)`: `pl_instance_get_formant_diag` returns `nk == 64` AND `nnK[12..63]` contains non-zero energy (proving all 64 NN coefficients are delivered, not just `0..11`).
       3. With `Formant Model = Nicolas (2)` after a `Pitch Engine` / `prepare` cycle: `diagNn` uses model `Nicolas` (differs from `Default` output on the same shifted input).
3. **Mandatory build & test suite:**
   - `make dpf` (Release)
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF11`, 0 RT-guard violations)
   - `make` (JUCE Release)
   - Mandatory `ctest` block (`chord_detect`, `harmony_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, plus any formant/lpc unit test in `tests/`!).
   - Verify `git diff tests/baseline/` is **completely empty** (zero golden changes!).
4. **UI verification screenshots (safe Xvfb display e.g. `:95`, NEVER `:99..:106`!)** saved to `tmp/wp81f_after/`:
   - `01_spectrum_classic_lpc.png`: `Formant = Preserve`, `Formant Model = Classic LPC` -> `Src-k64` visible, violet `NN-k64` absent.
   - `02_spectrum_default_nn64.png`: `Formant = Preserve`, `Formant Model = Default`, shifted pitch (`+5 st`) -> violet `NN-k64` shows full 64-order spectral detail (matching the resolution of `Src-k64`, no longer overly smooth 12-order curve).
5. **Docs & commit:**
   - Update `ROADMAP.md` (`WP-81f ✅️`) and `docs/STATUS.md` briefly.
   - Commit cleanly on `feat/package-wp81f-chord-hold-nn-viz`; **NO `git push`**.
   - In the final summary, state clearly that `tests/baseline/` was untouched, report exact `DPF1..DPF11` & `ctest` results, and list screenshot paths.
