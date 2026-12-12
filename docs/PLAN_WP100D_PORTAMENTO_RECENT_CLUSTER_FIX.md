# Plan WP-100d: Portamento Latest-Release-Cluster Filter (Fix Stale `recent[]` Ghosts)

**Branch:** `feat/package-wp100-unison-doubling-and-voice-fill` (commit on top of WP-100c `4fa8f4b`)
**Scope:** Tiny, targeted fix (~10 lines in `src/dsp/pl_voice_pool.c`) + regression test `PP15` in `tests/poly_portamento_test.c`. Zero new parameters (`82` unchanged), zero new constants, zero UI changes, zero baseline changes.

---

## Problem Statement (Verified on Live DAW 4-Chord Loop)

In `pool_find_portamento_start_factor()` (`src/dsp/pl_voice_pool.c:1351-1454`), `pool->recent[16]` keeps up to 16 previously released notes across multiple past chords, and `pool_candidate_better()` ranks **`dist` (semitone distance) strictly before `age`**.

Consequently, once a user plays through a chord progression once (e.g. `C2-C3-E3-G3 → F2-C3-F3-A3 → G2-B2-D3-G3 → C2-C3-E3-G3`) or repeats any note (`C4 → E4 → C4`), all notes from earlier chords remain permanently cached in `pool->recent[]`. On every subsequent chord change in `Portamento = Always` (and within `Legato 1..500 ms` on fast progressions), each new note matches **its own stale ghost from seconds ago (`dist == 0`)** instead of the neighboring note from the immediately preceding chord (`dist == 1..5`), producing **zero glide**!

---

## 1. Exact Fix (`src/dsp/pl_voice_pool.c`)

In `pool_find_portamento_start_factor()` (`src/dsp/pl_voice_pool.c:1351-1454`):

1. Determine `minSourceAge` (ms) of the **most recent eligible source cluster**:
   - Initialize `float minSourceAge = -1.0f;`.
   - In loop `(1)` (eligible held primary voices: `ACTIVE` / `PRIMING`, `!vo->isClone`, `vo->activeAgeMs >= PL_PORTAMENTO_CLUSTER_MS`, `vo->note >= 0`):
     - Whenever at least one such held primary voice exists (even if `vo->note == newNote` — a held common tone proves a chord is currently held!), set `minSourceAge = 0.0f;`.
   - If `minSourceAge < 0.0f` (no eligible older voice is currently held), scan `pool->recent[0..PL_MAX_VOICES-1]` to find the minimum `rn->ageMs` among all valid entries (`rn->valid && rn->note >= 0 && rn->note <= 127`).
2. In loop `(2)` (recently released notes `pool->recent[]`):
   - Right after the `mode == PL_PORTAMENTO_OVERLAP` and `rn->ageMs > (float)mode` checks, filter out stale ghosts from earlier chords:
     ```c
     /* WP-100d: Nur der juengste Quell-Cluster (gehaltene Stimmen oder der
      * zuletzt losgelassene Akkord innerhalb von 40 ms) darf als Portamento-
      * Quelle dienen. Verhindert, dass alte Geister aus frueheren Takten
      * mit dist==0 das Gleiten in Akkord-Schleifen und Melodien verhindern. */
     if (minSourceAge >= 0.0f
         && rn->ageMs > minSourceAge + PL_PORTAMENTO_CLUSTER_MS)
         continue;
     ```

**Why this handles every single case cleanly:**
- **Looped chords with gap (`C → F → G → C` in `Always` or `Legato`):** After releasing `G-B-D`, `minSourceAge` is the age of `G-B-D` (~50 ms); old ghosts from `C` (1–3 s ago) exceed `minSourceAge + 40 ms` and are excluded, so `C-E-G` glides cleanly from `G-B-D` on pass 1, pass 2, and pass 1000!
- **Overlapping legato chord loop (`F-A-C` pressed while `C-E-G` is still held, with stale `F-A-C` from 1 s ago in `recent[]`):** Held `C-E-G` sets `minSourceAge = 0.0f`, excluding the 1-second-old `F-A-C` ghosts so `F-A-C` glides cleanly from the currently held `C-E-G`!
- **Single-note pendulum (`C4 → E4 → C4` in `MIDI Poly`):** Releasing `E4` puts `minSourceAge` on `E4`, excluding the older `C4`, so returning to `C4` glides smoothly from `E4`!
- **Existing tests `PP1..PP14`:** All release their previous chord within `< 40 ms`, so every existing test passes unchanged.

---

## 2. Regression Test (`tests/poly_portamento_test.c`: `PP15`)

Add `PP15` to `tests/poly_portamento_test.c`:
1. **`PP15a` (4-Chord Loop `C-E-G → F-A-C → G-B-D → C-E-G` repeated 2× in `Always`, `Glide = 775 ms`, `Unison = 2x`, `WSOLA` + `Target Note`):**
   - Run through all 4 chords with `50 ms` release gaps and `300 ms` hold times.
   - On the **return to `C-E-G`** (pass 1 end AND pass 2 `F-A-C`), verify that moving notes (`E3` from `D3`, `C2` from `G2`, `F3` from `E3`, `A3` from `G3`) ACTUALLY start gliding from the immediately preceding chord (distance `>= 0.5 st` from target on frame 1, moving toward target by `150 ms`, converging after `2500 ms`) — NEVER snapping to `dist == 0` stale ghosts!
2. **`PP15b` (Overlapping Chord Loop `F-A-C → C-E-G → F-A-C` in `Always`):**
   - Play `F-A-C`, release, play `C-E-G`, hold `C-E-G` for `300 ms`, then press `F-A-C` **while `C-E-G` is still held**: verify `F` starts gliding from held `E` (NOT from the stale `F` in `recent[]`!).
3. **`PP15c` (Single-Note Pendulum `C4 → E4 → C4` in `MIDI Poly`, `Always`):**
   - Play `C4` (200 ms), release (60 ms), play `E4` (200 ms), release (60 ms), play `C4`: verify the return to `C4` glides smoothly from `E4` (NOT snapping to old `C4`!).

---

## 3. Verification Gates

1. **Core Release build (0 warnings):**
   ```bash
   cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF
   cmake --build build-core --parallel
   ctest --test-dir build-core --output-on-failure -R "^(poly_portamento|voice_unison|harmony_test|mono_play|fixed_stack|unified_mode|free_mode|formant_humanize|humanize_test|staccato_dynamics|detector_sync|router|state|params_descriptor|params_contract|parameters_doc_up_to_date|offline_render|instance_render|overload)$"
   ```
2. **Baselines:**
   - `git diff 4fa8f4b -- tests/baseline/` MUST be **empty (0 bytes)**!
3. **DPF + Sanitizers:**
   - `make dpf` + `make test-dpf` + `dpf_adapter` / `dpf_presets` / `dpf_viz` **3/3 PASS**.
   - ASan/UBSan (`-O1`, `PL_RT_CHECK=OFF`) & TSan (`-O1`, `PL_RT_CHECK=OFF`) on `poly_portamento`, `voice_unison`: **0 errors / 0 leaks / 0 data races**.
4. Commit cleanly on `feat/package-wp100-unison-doubling-and-voice-fill` (include `docs/PLAN_WP100D_PORTAMENTO_RECENT_CLUSTER_FIX.md`; do NOT merge to `main`, do NOT update `docs/STATUS.md`/`ROADMAP.md`/`OPEN_TOPICS.md`, do NOT `git push`).
