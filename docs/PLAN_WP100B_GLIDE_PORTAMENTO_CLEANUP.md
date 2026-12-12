# Plan WP-100b: `Humanize` Attack-Snap Fix & Decouple `Glide` (Portamento) from `Target Note` / `Relative` Tracking

**Branch:** `feat/package-wp100-unison-doubling-and-voice-fill` (commit on top of WP-100 `2ce2e60`)
**Scope:** Small, targeted DSP bugfix & semantic cleanup in `src/dsp/pl_poly_engine.c` + regression tests (`PP9..PP11` in `tests/poly_portamento_test.c`). Zero new parameters (`82` unchanged), zero latency change, zero UI layout changes.

---

## Problem Statement (Verified on Real DAW Session)

In `MIDI Poly` / `MIDI Mono` with `MIDI Tracking = Target Note` (or `Relative`), `Humanize > 0 %` (e.g., `65 %`), and `Glide > 0 ms` (e.g., `481 ms`), every vocal phrase starts at the singer's raw input pitch (`factor = 1.0`) and glides downward over `481 ms` to the held MIDI notes:

1. **Unvoiced overwrite bug (`src/dsp/pl_poly_engine.c:2402-2413`):**
   - When `Humanize == 0 %` (`modActive == 0`), unvoiced pauses (`detOk == 0`) hold the last valid `vo->factor` (`else if (vo->factorOverrideValid || detOk)`).
   - When `Humanize > 0 %` (`modActive == 1`), `if (glideActive || modActive)` executes unconditionally even when `detOk == 0`, overwriting `vo->factor = 1.0f` (the silence fallback from `note_factor_ex`) and letting `poly_update_frame_factors()` glide `vo->glideCurFactor` back to `1.0f` during every breath/consonant/Beatbox pause!
2. **Skipped `attackSnap` bug (`src/dsp/pl_poly_engine.c:2402-2413`):**
   - Because `if (glideActive || modActive)` shadows `else if (eng->attackSnap)`, vocal attacks (`unvoiced -> voiced`) NEVER snap when `Humanize > 0 %` — even when no MIDI Portamento (`!glideActive`) is running!
   - Result: voices start at `1.0f * detF0` (the sung input pitch) and glide over `glideMs` to the MIDI targets on every single vocal attack.
3. **Double-duty `Glide` in `Target Note` / `Relative`:**
   - Even with `Humanize == 0 %`, passing `glideMs` to the factor smoother drags live vocal pitch compensation (`fn / detF0`) behind the singer by `glideMs` (e.g., `481 ms` of sluggish wobble on held MIDI chords whenever the singer moves or uses vibrato).
   - `Scale` and `MIDI Chord` already fixed this in WP-81e/WP-92b: `Glide` controls **note-to-note Portamento** (in MIDI note space), while live `detF0` tracking locks instantaneously.

**Hard Constraints (`AGENTS.md`):**
- Pure C11 in `src/dsp/`; zero allocations, locks, logs, or file I/O in the audio thread.
- Zero changes to `tests/baseline/offline_render.txt`, `tests/baseline/instance_render.txt`, `tests/baseline/params_golden.txt`, `tests/baseline/latency_matrix.txt`, or `ab_null`.
- All existing `PP1..PP8` (including `PP4a` FREE-Glide 80 ms, `PP6` Humanize+Portamento, `PP7` Always after 2.5 s pause) and `mono_play` (`FIXED_A4` takeover) MUST remain green.
- No `-march=native`, no `-ffast-math`, no `git push`.

---

## 1. Exact DSP Changes (`src/dsp/pl_poly_engine.c`)

### 1.1 Struct Field & Helper Predicate
1. Add `float prevDetF0;` to `struct PL_PolyEngine` (initialized to `0.0f` in `pl_poly_engine_create()` and cleared to `0.0f` in `pl_poly_engine_reset()`).
2. Add static helper right next to `poly_voice_effective_factor_now()`:
   ```c
   /* WP-100b: Detector-driven MIDI tracking (Target Note / Relative), where
    * the pitch factor divides by live detected f0 (excluding external
    * factorOverride modes such as Sidechain / Scale / MIDI Chord / Fixed Stack).
    * Here `Glide` controls MIDI Portamento (`vo->glideCurMidi`) and Pitch
    * Offset smoothing, NEVER dragging live vocal pitch compensation (fn / f0)
    * or vocal onsets down from 1.0. */
   static int poly_is_det_midi_voice(const PL_PolyEngine* eng,
                                     const PL_Voice* vo)
   {
       const int ref = PL_ATOMIC_LOAD_RLX(&eng->refMode);
       if (vo == NULL || vo->factorOverrideValid)
           return 0;
       return (ref == PL_POLY_REF_SNAP_TO_NOTE
               || ref == PL_POLY_REF_FOLLOW_INPUT) ? 1 : 0;
   }
   ```

### 1.2 Unvoiced Hold in `poly_update_frame_factors()` (`src/dsp/pl_poly_engine.c:707-731`)
In the `if (vibActive != 0 || modSemis != 0.0f)` branch (active when `!glideActive && modActive`):
```c
        if (vibActive != 0 || modSemis != 0.0f) {
            const int detOkNow = eng->detVoiced
                || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4)
                || vo->factorOverrideValid;
            /* Nicht-MIDI/FREE-Glide: Basis weich auf das Noten-Ziel fuehren,
             * Modulation danach aufsetzen.
             * WP-100b: In stimmlosen Pausen (detOkNow == 0) wird die letzte
             * gueltige Basis-Lage GEHALTEN statt auf 1.0 zu driften. */
            if (vo->glideCurFactor <= 0.0f || !isfinite(vo->glideCurFactor))
                vo->glideCurFactor = vo->factor;
            if (detOkNow) {
                if (eng->glideMs > 0.0f && dtMs > 0.0) {
                    const float tgt = vo->factor;
                    const float alpha = (float)(1.0 - exp(-dtMs
                        / (double)eng->glideMs));
                    vo->glideCurFactor += (tgt - vo->glideCurFactor) * alpha;
                    if (fabsf(tgt - vo->glideCurFactor) < 1.0e-4f * tgt)
                        vo->glideCurFactor = tgt;
                } else {
                    vo->glideCurFactor = vo->factor;
                }
            }
            eff = poly_apply_extra_and_clamp(eng, (double)vo->glideCurFactor,
                                             modSemis);
            eng->frameFactor[v] = eff;

            if (vo->state == PL_VOICE_PRIMING)
                vo->appliedFactor = 0.0f;
            else
                pl_voice_pool_snap_dsp_factor(eng->pool, v, eff);
            continue;
        }
```

### 1.3 Block Factor Tracking & Instant `attackSnap` / `detF0` Lock (`src/dsp/pl_poly_engine.c:2372-2447`)
Compute once before the `for (v = 0; v < nV; v++)` loop:
```c
        const int detOk = eng->detVoiced
            || (PL_ATOMIC_LOAD_RLX(&eng->refMode) == PL_POLY_REF_FIXED_A4);
        const int detF0Changed = (eng->detVoiced && eng->detF0 > 0.0f
            && isfinite(eng->detF0)
            && eng->prevDetF0 > 0.0f
            && fabsf(eng->detF0 - eng->prevDetF0)
                   > 0.00029f * eng->prevDetF0) ? 1 : 0;
```
*(Notice the `eng->prevDetF0 > 0.0f` guard: on the very first voiced block, `eng->attackSnap` already handles the onset snap; and in `offline_render` where `detF0 == 220.0f` is constant across every block, `detF0Changed` stays `0`, keeping `offline_render.txt` **100 % bit-identical**!)*

**Threshold decision (measured, approved):** `0.00029` relative = **0.5 ct**. The originally planned `1.0e-5` fired on detector round-off every block on a steady synthetic vowel and pushed `staccato_dynamics` S2b to **2.76 dB** (limit 2.5 dB). With 0.5 ct S2b stays at the `2ce2e60` baseline **2.02 dB** while `PP10` still locks in 0.00 ct. 0.5 ct is far below the per-block delta of audible vibrato, so live tracking stays instantaneous.

**`prevDetF0` update rule:** advance the comparison base on every valid voiced block. A conditional update "only after a snap" was implemented and measured: on a steady tone the detector f0 drifts slowly, the accumulated 0.5 ct threshold then trips periodically, and the resulting motor resets pushed `staccato_dynamics` to S1 **2.16 dB** (limit 2.0) and S2b **3.39 dB** (limit 2.5). Stale-base accumulation was therefore rejected. Consequence: very slow glissandi (< 0.5 ct per block) stay on the motor's normal smoothing; audible per-block movement (vibrato, phrase jumps) snaps immediately.

Inside `for (v = 0; v < nV; v++)` for `ACTIVE / RELEASING / PRIMING`:
1. Compute `modActive`, `glideActive`, `detMidi = poly_is_det_midi_voice(eng, vo)`.
2. **Hold during unvoiced pauses (`!vo->factorOverrideValid && !detOk`):**
   - Do **NOT** touch `vo->factor`, `vo->startFactor`, or `vo->glideCurFactor`!
   - Update only `vo->appliedFactor` telemetry (matching lines 2428–2435) and `continue;`!
3. **When `vo->factorOverrideValid || detOk`:**
   - Compute `tgt = (glideActive || modActive) ? voice_base_target_factor_v(eng, vo) : voice_target_factor_v(eng, v, vo, NULL);`
   - Apply `snapPeriod` if `snapPeriod > 0.0f`.
   - Branch cleanly on `glideActive` vs `modActive` vs plain:
     - **If `glideActive` (active MIDI Portamento `vo->glideCurMidi >= 0.0f`):**
       - `vo->factor = tgt;`
       - If `eng->attackSnap`:
         `vo->glideCurFactor = note_factor_float_ex(eng, (double)vo->glideCurMidi, 0.0f);`
         *(Keeps Portamento MIDI position intact while updating the base factor to the new `detF0` immediately!)*
     - **Else if `modActive` (`Humanize > 0` or `Vibrato > 0`, NO MIDI Portamento):**
       - `vo->factor = tgt;`
       - If `eng->attackSnap || (detMidi && detF0Changed)`:
         - `vo->startFactor = tgt;` *(CRITICAL: prevents `PL_VOICE_PRIMING` completion in `pl_voice_pool_tick` from snapping back to `1.0f`!)*
         - `vo->glideCurFactor = tgt;`
         - If `vo->state != PL_VOICE_PRIMING`:
           `pl_voice_pool_snap_dsp_factor(eng->pool, v, poly_voice_effective_factor_now(eng, v, vo));`
     - **Else (`!glideActive && !modActive`):**
       - If `eng->attackSnap || (detMidi && detF0Changed)`:
         `pl_voice_pool_snap_voice_factor(eng->pool, v, tgt);`
         *(Sets `vo->factor = vo->startFactor = vo->glideCurFactor = tgt` and snaps motor immediately — decouples live `detF0` from `glideMs` identically for both `Humanize = 0 %` and `Humanize > 0 %`!)*
       - Else:
         `pl_voice_pool_set_voice_factor(eng->pool, v, tgt);`
         `vo->glideCurFactor = vo->factor;`
   - Update `vo->appliedFactor` telemetry identically to lines 2428–2435.
4. Immediately after the `for (v = 0; v < nV; v++)` loop:
   ```c
   if (eng->detVoiced && eng->detF0 > 0.0f && isfinite(eng->detF0))
       eng->prevDetF0 = eng->detF0;
   ```
   (Unconditional on every valid voiced block — see the measured rationale in
   §1.3.)

### 1.4 Check `tests/router_test.c` (R3)
`router_test.c` runs `MIDI_MONO` and `MIDI_POLY` in default `PL_REF_SNAP_TO_NOTE` with `GLIDE_MS = 80.0f` on a noisy `220 Hz` sine (so detected `detF0` varies slightly block-to-block).
- `FREE` and `REFERENCE` R3 hashes MUST remain **100 % bit-identical**.
- If `MIDI_MONO` and `MIDI_POLY` R3 hashes change (expected, because `80 ms` glide no longer blurs live `detF0` tracking in `Target Note`), verify RMS/Peak delta is tiny (document exact old → new hashes in `tests/router_test.c` with a clear `WP-100b` comment and report them in the summary).

---

## 2. Regression Tests (`tests/poly_portamento_test.c`: `PP9`, `PP10`, `PP11`)

Add three pure-C11 tests to `tests/poly_portamento_test.c`:

- **`PP9` (Screenshot Reproducer — `Target Note` + `Humanize = 65 %` + `Glide = 481 ms` + `Portamento = Always` + `Unison = 3x` on `WSOLA` & `Vocoder`):**
  1. Press chord `C3 (48), D#3 (51), G3 (55)` while unvoiced (`detVoiced = 0`).
  2. Start singing `B3` (`246.94 Hz`, `detVoiced = 1`): verify after **1 single block** (`~2.7 ms`) every active voice's `appliedFactor` is ALREADY near its target `fn / 246.94` (within `±0.10`, NEVER near `1.0`!).
  3. Drop to silence (`detVoiced = 0`) for `300 ms` while holding the chord: verify voices HOLD their factors (do NOT drift toward `1.0`!).
  4. Re-start singing `A3` (`220.0 Hz`, `detVoiced = 1`): verify after **1 single block** every voice is ALREADY locked to `fn / 220.0` (zero downward swoop from `A3`!).

- **`PP10` (`Glide` Decoupled from Live `detF0` Tracking in `Target Note`, both `Humanize = 0 %` and `Humanize = 65 %`):**
  - Hold `C3 (48)` with `Glide = 1000 ms`, `Portamento = Always`, `Target Note`.
  - Sing `220 Hz` (`100 ms`), then jump `detF0` to `330 Hz` (`E4`):
  - Verify within **1 block** (`~2.7 ms`), `appliedFactor` locks immediately to `f(C3) / 330` (within `±30 ct` for `Humanize = 65 %` and `±2 ct` for `Humanize = 0 %`), NOT lagging behind by `1000 ms`!

- **`PP11` (Real MIDI Portamento Still Glides Over `Glide` Time in `Target Note` + `Humanize = 65 %`):**
  - Sing `246.94 Hz`, hold `C3 (48), E3 (52), G3 (55)` (`200 ms`), then release and play `F3 (53), A3 (57), C4 (60)` with `Portamento = Always`, `Glide = 500 ms`, `Humanize = 65 %` (even moving `detF0` to `261.63 Hz` mid-glide!).
  - Verify `F3` starts near `E3` (`~52`), is mid-glide at `150 ms`, and converges to `F3` (`53`) while staying compensated to live `detF0`!

---

## 3. Verification Gates

1. **Core Release build (0 warnings):**
   ```bash
   cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF
   cmake --build build-core --parallel
   ctest --test-dir build-core --output-on-failure -R "^(poly_portamento|voice_unison|mono_play|fixed_stack|unified_mode|free_mode|harmony_test|formant_humanize|humanize_test|staccato_dynamics|detector_sync|router|state|params_descriptor|params_contract|parameters_doc_up_to_date|offline_render|instance_render|overload)$"
   ```
2. **Baseline check:**
   - `git diff 2ce2e60 -- tests/baseline/` MUST be **empty (0 bytes)**!
   - `git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` MUST be **empty (0 bytes)**!
3. **DPF & Sanitizers:**
   - `make dpf` + `make test-dpf` + `dpf_adapter` / `dpf_presets` / `dpf_viz` **PASS**.
   - ASan/UBSan (`-O1`, `PL_RT_CHECK=OFF`) & TSan (`-O1`, `PL_RT_CHECK=OFF`) on `poly_portamento`, `voice_unison`, `mono_play`, `unified_mode`: **0 errors / 0 leaks / 0 data races**.
4. Commit cleanly on `feat/package-wp100-unison-doubling-and-voice-fill` (do NOT merge to `main`, do NOT update `docs/STATUS.md`/`ROADMAP.md`/`OPEN_TOPICS.md`, do NOT `git push`).
