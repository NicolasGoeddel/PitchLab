# Implementation Plan — Package WP-82b: Choir & Chord-Transition Stability (Minimal Fix)

- **Base branch:** `main` (at `43cc774` + plan commit). Create feature branch `feat/package-wp82b-choir-stability`.
- **Goal:** Keep execution **fast and strictly minimal**. Pure C11 logic fix in 3 files (`pl_chord_detect.c`, `pl_harmony.{h,c}`, tiny guard in `pl_poly_engine.c`).
- **Out of scope (do NOT touch!):**
  - ZERO UI changes (`hosts/` untouched -> NO Xvfb screenshots needed!).
  - ZERO parameter changes (`src/core/pl_params.*` & `tests/baseline/*` untouched!).
  - ZERO changes to `third_party/`, `datasets/`, or existing test expectations `C1..C5`, `H1..H18`.
  - No `git push`.

---

## Fix 1 — Eliminate Transitional Garbage Chords in `src/core/pl_chord_detect.c`

Problem: When switching chords on a keyboard (e.g. `C -> G/B`) with `Chord Hold = On`, lifting keys slightly unevenly causes `pl_chord_detect_tick` (lines 264-271) to trigger a re-collection on partial `Note-Off` and commit a 1- or 2-note transitional fragment (or old+new overlap) for ~20 ms, making all choir voices jump wildly and then jump back.

Changes in `src/core/pl_chord_detect.c`:
1. **No re-collection on pure Note-Off when `holdEnabled != 0`:**
   - At lines 264-271: when `!cd->pending && cd->committed.valid && cd->committed.pcMask != mask`:
     - If `holdEnabled != 0` and `(mask & (uint16_t)(~cd->committed.pcMask)) == 0` (i.e. `mask` is strictly a subset of the already-committed chord — the player is only lifting fingers!), do **NOT** set `cd->pending = 1`! Keep the committed chord rock-solid until a new `Note-On` arrives.
     - When `holdEnabled == 0`, keep existing behavior untouched (so `C3` stays green).
2. **Reset settle timer on `Note-Off` while collecting (`pl_chord_detect_note_off`):**
   - When `cd->pending != 0`, a `Note-Off` (lifting the last finger of the old chord while landing on the new chord) resets `cd->sinceLastNoteMs = 0.0f` so we wait `PL_STAGGER_SETTLE_MS` (10 ms) for the old keys to clear instead of committing an old+new overlap (`C + B`).
3. **Calmer partial-chord timeout during transition:**
   - Keep `PL_COLLECT_WINDOW_MS = 20.0f` and `PL_STAGGER_SETTLE_MS = 10.0f` for initial chord recognition and full `>= 3`-note chords (so `C1..C5` stay 100 % green!).
   - When `cd->committed.valid && pc_count(mask) < 3` (player already has a valid chord and has only landed 1 or 2 fingers of the next chord), require `cd->collectMs >= 45.0f` before replacing the committed chord with a 1- or 2-note chord. As soon as `pc_count(mask) >= 3 && cd->sinceLastNoteMs >= PL_STAGGER_SETTLE_MS`, commit cleanly as before.

---

## Fix 2 — Eliminate 3–5 Semitone `V`-Spikes During Singing in `src/core/pl_harmony.{h,c}`

Problem: On a held chord (`G/B`) with `Choir Motion = 72 %`, `wCenter = 1.87` outweighs `wStick = 0.78` with zero switching hysteresis and only 28 ms melody debounce. A brief 1-semitone vocal dip flips a middle voice, causing stacking/collision rules to cascade upper voices down 3-5 semitones and back up 40 ms later.

Changes in `src/core/pl_harmony.h` & `src/core/pl_harmony.c`:
1. **Track previous grid & melody-revoice hold timer in `PL_HarmonyState` (`pl_harmony.h`):**
   ```c
   uint16_t prevGridMask;
   int      prevBassPc;
   int      prevRevoiceLocked;
   float    revoiceHoldMs;
   ```
   Initialize to `0 / -1 / -1 / 0.0f` in `pl_harmony_init()`.
2. **Instant revoice on chord/grid change, calm 90 ms hold on same-chord melody revoice (`resolve_grid_impl` in `pl_harmony.c`):**
   - Detect `sameGrid = wasInitialized && (st->prevGridMask == cfg->gridMask) && (st->prevBassPc == cfg->bassPc) && (out->nVoices > 0);` (only apply the hold gate for choir register voicings `is_choir_voicing(cfg->voicing)` when `cfg->isChordGrid != 0` — i.e. `MIDI Chord` choir mode, where the chord itself did not change!).
   - On a **new chord** (`!sameGrid`) or first lock: revoice immediately (`0 ms` lag), update `prevGridMask`, `prevBassPc`, `prevRevoiceLocked = locked`, `revoiceHoldMs = 0.0f`.
   - On the **same chord** (`sameGrid`) when `commit != 0` and `locked != st->prevRevoiceLocked`:
     - Accumulate `st->revoiceHoldMs += dtMs;` while `locked` stays at the new note (if `locked` jumps again, reset `revoiceHoldMs = dtMs`).
     - Only call `resolve_targets(...)` once `st->revoiceHoldMs >= 90.0f` (note: single-step tests passing `dtMs = 100.0f` such as `H18` pass immediately!). Until then, keep the existing choir targets and still run `apply_live_factors(...)` every block (zero pitch spikes!).
3. **Per-voice stay hysteresis + smoother `Choir Motion` curve (`resolve_choir_targets` in `pl_harmony.c`):**
   - Shape `motionEff = 0.5f * motion + 0.5f * motion * motion;` (`0 % -> 0.0`, `100 % -> 1.0`, `72 % -> 0.62` -> calmer middle range while preserving `H18` endpoints!).
   - Compute `wStick` and `wCenter` from `motionEff`.
   - When `st != NULL && st->prevVoiceMidi[v] >= 0` and `c != st->prevVoiceMidi[v]` (for choir registers on the same chord), add a switching hysteresis cost `+= 3.0f * (1.0f - 0.5f * motionEff)` so a voice does not flip over a sub-semitone score tie.

---

## Fix 3 — Tiny Guard on `Onset Scoop` Re-Trigger (`src/dsp/pl_poly_engine.c`)

In `pl_poly_engine_set_detected_f0_ex(..., int detOnset)`:
- If `pl_humanize_trigger_voice` is triggered on `detOnset != 0`, only trigger voices when transitioning out of an unvoiced pause (not on every tiny detector onset wobble during a continuously held sung phrase where harmony target notes didn't change). Note-on and harmony target-note changes continue to trigger scoop normally!

---

## Minimal Verification (Fast!)

1. Add **C6** in `tests/chord_detect_test.c`: `C major` held (`holdEnabled = 1`), lift 2 keys (`E, G`) leaving `C` down for 30 ms, then land `G/B` (`B1, G3, D4`) staggered over 15 ms -> verify chord NEVER commits a `C`-only or `C+B` glitch and lands directly on `G/B`.
2. Add **H19** in `tests/harmony_test.c`: On held `G/B` with `SATB Choir` + `motionPct = 72 %`, sing `D4` steady, dip to `C#4` for `45 ms` (in `3 ms` blocks), return to `D4` -> verify upper voices stay **completely rock-steady** (0 target jumps!).
3. Run ONLY the fast, essential verification commands:
   - `make dpf`
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations)
   - Fast `ctest` subset: `ctest --test-dir build-test -R "^(chord_detect|harmony_test|humanize_test|ab_null|params_contract)$" --output-on-failure` (after rebuilding `build-test` targets).
   - Confirm `git diff tests/baseline/ hosts/` is empty.
4. Commit locally on `feat/package-wp82b-choir-stability` (**NO `git push`**) and give a short summary.
