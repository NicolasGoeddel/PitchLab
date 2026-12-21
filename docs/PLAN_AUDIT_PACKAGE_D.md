# PLAN — Audit Package D: Harmonizer, MIDI & WCET Stabilization

**Source:** [AUDIT.md](../AUDIT.md) — Package D (`P1.3`, `P1.6`, `P2.1`, `P2.2`, `P2.6` harmony part, `P2.7`)  
**Goal:** Eliminate Harmonizer/Voice-Pool/Mode-Switch state bugs (ghost voices on `maxVoices` reduction, broken `A4` tuning in MIDI modes, stuck `Chord Hold On → Off`, permanently zeroed `glideMs`, orphaned MIDI keys/sustain), fix MIDI pipeline race/overflow/legato-bend defects, eliminate audio-thread WCET spikes in `pl_freeze` (from `> 200%` of the 96-kHz/128-sample budget down to `< 10%`), upgrade hop-staggering to 16 collision-free slots, close `pl_harmony` DP-backtrack UB and unvoiced-anchor gaps, remove unscaled 48-kHz constants and per-sample transcendentals in hot DSP loops, and prove everything with a new E2E mode-switch stress test + before/after WCET benchmarks.  
**Estimated Effort:** M · **Regression Risk:** Low–Medium

**Approved Design Decisions:**
1. **`P2.2` Scope (16-Slot Staggering Only):** Upgrade `kPlVoiceHopBitRev8` → 16-slot bit-reverse table in `pl_voice_pool.c` (Phase Vocoder) and `pl_multires.c` (Multi-Res Long/Short). Explicitly **defer** Shared-STFT in Phase Vocoder to a separate post-v1.0 performance package.
2. **`P2.1` Freeze `xfadePct` Live Automation (Decision A):** Make `pl_freeze` configuration setters lock-free/atomic (audio-thread applies changes) and debounce live `xfadePct` reconfigurations to a `25 ms` cooldown window while settling to the exact final value; mode switches still apply immediately.
3. **`P2.7` WSOLA Glide Loop (Decision B):** Hoist `log2(factorCur)` out of the sample loop and evaluate `exp2()` once per `16`-sample sub-block (`0.33 ms` @ 48 kHz / `0.17 ms` @ 96 kHz), stepping multiplicatively (`factorCur *= stepRatio`) within each sub-block (`< 0.01 ct` deviation, `> 93%` fewer transcendentals).
4. **`P2.7` WSOLA Unison Phase-Resync at 96 kHz (Decision C):** Scale **both** `PL_POLY_WSOLA_RESYNC_SAMPLES` (`512` @ 48 kHz = `10.7 ms` → `1024` @ 96 kHz) and `PL_POLY_WSOLA_RESYNC_MATCH_FRAMES` (`15` frames @ 48 kHz = `40 ms` → `30` frames @ 96 kHz) proportionally to sample rate (exact `512` and `15` at 48 kHz → bit-identical).

---

## Pre-Change WCET Baseline (Measured on `main` / `0ed4b27`, Release `-O3`)

Measured with `tmp/pkg_d_wcet_bench.c` linked against Release `-O3` `build-dpf/libpl_*.a` (`block = 128` samples; real-time budget = `2666.7 us` @ 48 kHz, `1333.3 us` @ 96 kHz):

| Scenario | Sample Rate | Avg | p50 | p95 | p99 | **MAX (WCET)** | **% of Budget** |
| :--- | :---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `Freeze SmoothPad` steady playback (grain boundaries) | 48 kHz | 18.5 us | 3.1 us | 4.8 us | 380.3 us | **392.5 us** | 14.7 % |
| `Freeze PhaseLoop` COMMIT / Xfade% auto | 48 kHz | 436.6 us | 436.2 us | 444.0 us | 453.8 us | **455.7 us** | 17.1 % |
| `Freeze PingPong` COMMIT / Xfade% auto | 48 kHz | 1127.4 us | 1110.4 us | 1194.1 us | 1340.4 us | **1391.9 us** | 52.2 % |
| `Freeze SmoothPad` steady playback (grain boundaries) | **96 kHz** | 19.2 us | 3.1 us | 4.9 us | 759.2 us | **900.8 us** | **67.6 %** |
| `Freeze PhaseLoop` COMMIT | **96 kHz** | — | — | — | — | **864.8 us** | **64.9 %** |
| `Freeze PhaseLoop` Xfade% automation (200 blks) | **96 kHz** | 860.3 us | 847.8 us | 925.5 us | 1063.5 us | **1128.7 us** | **84.6 %** |
| `Freeze PingPong` COMMIT | **96 kHz** | — | — | — | — | **2190.8 us** | **164.3 % (XRUN!)** |
| `Freeze PingPong` Xfade% automation (200 blks) | **96 kHz** | 2218.0 us | 2197.0 us | 2326.1 us | 2500.8 us | **2685.5 us** | **201.4 % (XRUN!)** |
| `16v Phase Vocoder` (2048/4x, Formant Preserve) | 96 kHz | 63.5 us | 41.3 us | 149.9 us | 161.8 us | **208.5 us** | 15.6 % |
| `16v Phase Vocoder` (4096/4x, Formant Preserve) | 96 kHz | 66.7 us | 30.0 us | 265.9 us | 296.9 us | **382.6 us** | 28.7 % |
| `16v Phase Vocoder` (8192/4x, Formant Preserve) | 96 kHz | 72.4 us | 41.9 us | 281.8 us | 355.2 us | **523.7 us** | 39.3 % |
| `16v Multi-Res FFT` (2048/4x, Formant Preserve) | 96 kHz | 80.9 us | 75.4 us | 125.7 us | 165.6 us | **206.2 us** | 15.5 % |
| `16v Multi-Res FFT` (4096/4x, Formant Preserve) | 96 kHz | 80.4 us | 60.5 us | 170.3 us | 181.6 us | **332.0 us** | 24.9 % |
| `16v WSOLA` (glide+VoiceChar+ChoirEQ+Preserve) | 96 kHz | 71.1 us | 71.1 us | 91.9 us | 102.2 us | **155.2 us** | 11.6 % |
| Isolated `16x WSOLA` (deep `0.28↔0.36` + 80 ms glide) | 96 kHz | 81.1 us | 53.7 us | 356.5 us | 393.3 us | **446.4 us** | 33.5 % |
| Isolated `16x pl_voice_char_process` (amt=0.85) | 96 kHz | 77.6 us | 74.7 us | 91.1 us | 98.1 us | **173.3 us** | 13.0 % |
| Isolated `pl_mix` Choir Bass+Air sweep (128 samp) | 96 kHz | 9.5 us | 9.8 us | 13.4 us | 14.0 us | **98.8 us** | 7.4 % |

Re-run `tmp/pkg_d_wcet_bench.c` against the post-change Release build (`build-dpf/libpl_*.a`) as part of D7 to verify before/after WCET reductions.

---

## 0. Strict Scope Lock

Implement **exclusively** tasks **D1 through D7** below.

**Explicitly OUT OF SCOPE for Package D (reserved for Package E or post-v1.0):**
- No Shared-STFT refactoring in `sparta_pitchShift` / `pl_voice_pool` (deferred post-v1.0)
- No removal of dead modules (`pl_factor_*`, `pitch_shifter_codec.c`, `pl_output_gate.c`, `pl_router.c`), no `PLST` state-format changes, no `DpfVizStage` splitting, and no lazy motor allocation (`P1.5`, `P1.8`, `P3.1` belong to Package E)
- No modifications to `tests/baseline/*` Golden files (all existing Golden/A/B-Null references remain **100% bit-identical**!)
- No modification to `datasets/`, `third_party/`, or `engine_stability` T2 threshold
- No parameter additions, ID changes, or Choice-index changes (contract stays at 95 host parameters)
- No `git push`, no version bump, no `-march=native` / `-ffast-math`
- All temporary scratch/measurement code (such as `tmp/pkg_d_wcet_bench.c`) stays in `tmp/` and must not be committed.

**Hard Invariants:**
- At `44.1 / 48 kHz` with default settings (`A4 = 440 Hz`, `glideMs = 0`, `Choir EQ = 0 dB`, `<= 8 voices`), `offline_render`, `instance_render`, and `ab_null` remain **100% bit-identical** to `tests/baseline/*`.
- Audio-thread RT rules remain strictly enforced (zero allocations, zero locks, zero logs, zero NaN/denormal propagation).
- All own C/C++ targets build with **0 compiler warnings** under `-Wall -Wextra` in both `NN=1` and `NN=0` builds.

---

## D1 — Harmonizer, Voice-Pool & Mode-Switch State Fixes (`P1.3`)

### Problem
1. **Frozen ghost voices on `maxVoices` reduction (`src/dsp/pl_voice_pool.c:3464-3508`, `src/dsp/pl_poly_engine.c:3686, 3916, 4037`):** When `voiceCeiling == 0` (MIDI Poly / Scale / Chord / Fixed Stack) and `maxVoices` is lowered (e.g. `8 → 4`), voices `v >= maxV` stop being ticked and mixed immediately (hard cut click) while staying in `PL_VOICE_ACTIVE` forever — raising `maxVoices` later revives them as stuck ghost voices.
2. **Broken `Tuning (A4)` in `MIDI Mono` / `MIDI Poly` (`src/dsp/pl_poly_engine.c:494-514, 614-631`):** `note_factor_ex()` and `note_factor_float_ex()` hardcode `440.0` instead of `eng->a4` in both `PL_POLY_REF_SNAP_TO_NOTE` and `PL_POLY_REF_FOLLOW_INPUT`.
3. **Stuck `Chord Hold On → Off` (`src/core/pl_chord_detect.c:381-474`, `OPEN_TOPICS.md` #3):** Once a chord is `COMMITTED && held`, `pl_chord_detect_tick()` never checks `holdEnabled` again; turning `Chord Hold` off leaves the chord sounding until another MIDI note arrives.
4. **Permanently zeroed `glideMs` after visiting `MIDI Chord` (`src/core/pl_instance.c:3074-3090, 3380`):** `harmonyChordMode` forces `pl_poly_swap_set_glide_ms(s->polySwap, 0.0f)` every block regardless of `harmonyHeld`, but leaving `MIDI Chord` only restores user `glideMs` when `s->harmonyHeld != 0`.
5. **Orphaned MIDI keys & sustain across mode switches (`src/core/pl_instance.c:2425-2444, 3037-3128`):** Leaving `MIDI_POLY`/`MIDI_MONO` for `FREE`/`REFERENCE`/`HARMONY_*`/`FIXED_STACK` leaves `polyKeyDown`/`polySustained`/`polySustainDown` and sounding notes intact (causing phantom notes upon returning to `MIDI_MONO`/`MIDI_POLY`), and switching CC64 Sustain from `Hold` to `Freeze` does not release `chordDetect.sustainPedal`.

### Implementation
1. **`src/dsp/pl_voice_pool.h` & `src/dsp/pl_voice_pool.c` (Graceful release above `maxVoices`):**
   - In `pl_voice_pool_tick()`:
     - Keep `if (ceiling > 0)` hard-cut unchanged (explicit ceiling mode such as `MIDI_MONO` without unison).
     - Add `else` branch for `ceiling == 0`:
       ```c
       for (v = maxV; v < PL_MAX_VOICES; v++) {
           PL_Voice* vo = &pool->voices[v];
           if (vo->state == PL_VOICE_ACTIVE
               || vo->state == PL_VOICE_PRIMING
               || vo->state == PL_VOICE_STEALING) {
               vo->pendingNote = -1;
               vo->pendingIsClone = 0;
               vo->pendingUnisonRank = 0;
               vo->pendingIsHeldVoice = 0;
               vo->isHeldVoice = 0;
               vo->primeRemaining = 0;
               vo->envStage = PL_ENV_LEGACY;
               if (vo->gain <= 0.0f) {
                   vo->state = PL_VOICE_IDLE;
                   vo->note = -1;
                   vo->glideCurMidi = -1.0f;
                   vo->polyAftertouch = 0.0f;
                   vo->voiceAtCur = 0.0f;
                   vo->isClone = 0;
                   vo->unisonRank = 0;
                   vo->activeAgeMs = 0.0f;
                   vo->releaseAgeMs = 0.0f;
               } else {
                   vo->state = PL_VOICE_RELEASING;
               }
           }
       }
       ```
     - Change the main voice-state loop (`:3507`) from `for (v = 0; v < maxV; v++)` to `for (v = 0; v < PL_MAX_VOICES; v++)` with an early `if (vo->state == PL_VOICE_IDLE) continue;` so releasing voices `>= maxV` cleanly fade to `0.0f` and transition to `PL_VOICE_IDLE`!
   - Add `int pl_voice_pool_process_limit(const PL_VoicePool* pool);` returning `max(pool_effective_max(pool), highestNonIdleIndex + 1)` (clamped to `PL_MAX_VOICES`). When no voice `>= maxV` is active/releasing, this equals `maxV` (zero steady-state overhead).
   - Update `pl_voice_pool_active_count(pool)` to scan up to `pl_voice_pool_process_limit(pool)` so the wet gate stays open until releasing voices `>= maxV` finish fading out (no click!).
2. **`src/dsp/pl_poly_engine.c` (Mix & process releasing voices above `maxV`, plus `A4` fix):**
   - In `pl_poly_engine_process()` and `poly_process_frame()` (and helper calls `poly_update_block_counters`, `poly_step_block_humanize`, `poly_track_voice_factors`, `refresh_pans`, post-block `appliedFactor` telemetry): compute `int nProc = pl_voice_pool_process_limit(eng->pool);` and use `nProc` for processing/mixing/telemetry loops so voices `>= maxV` finish their ~20 ms release smoothly before going `IDLE`. (Voice allocation / unison cap still uses `pool_effective_max(pool)`.)
   - In `note_factor_ex()` (`:494-514`) and `note_factor_float_ex()` (`:614-631`):
     - Compute `const double a4 = (eng->a4 > 0.0f && isfinite((double)eng->a4)) ? (double)eng->a4 : 440.0;`.
     - `PL_POLY_REF_SNAP_TO_NOTE`: use `a4 * exp2(...)` instead of `440.0 * exp2(...)`.
     - `PL_POLY_REF_FOLLOW_INPUT`: use `log2((double)eng->detF0 / a4)` instead of `log2((double)eng->detF0 / 440.0)`.
     - *(At default `a4 == 440.0f`, `(double)eng->a4 == 440.0` → 100% bit-identical!)*
3. **`src/core/pl_chord_detect.c` (`Chord Hold On → Off`):**
   - In `pl_chord_detect_tick()` (right after block 1 `dirtyRelease`, before advancing `nowMs` or right after step 4):
     ```c
     if (!holdEnabled && cd->state == PL_CHORD_STATE_COMMITTED
         && cd->committed.valid && cd->committed.held) {
         int n, stillDown = 0;
         for (n = 0; n < 128; ++n) {
             if ((cd->keyDown[n] || cd->sustained[n]) && !cd->suppressedOld[n]) {
                 stillDown = 1;
                 break;
             }
         }
         if (!stillDown) {
             clear_committed(cd);
             cd->state = PL_CHORD_STATE_IDLE;
             cd->pending = 0;
             cd->overlapRecheckMs = -1.0;
             cd->releaseDeadlineMs = -1.0;
         } else {
             cd->committed.held = 0;
         }
     }
     ```
     *(When `Chord Hold` switches `On → Off` with no keys/sustain held, `out->valid` immediately becomes `0`, causing `pl_instance.c:3500` to call `pl_poly_swap_clear_harmony_voices()` → instant, click-free ~20 ms release fade!)*
4. **`src/core/pl_instance.c` (Unconditional `glideMs` restore & centralized mode-switch cleanup):**
   - Add two small audio-thread-only state fields in `struct PL_Instance` (zeroed in `create`/`reset`/`prepare`):
     - `int prevHarmonyGlideActive;` (tracks whether previous block was `harmonyScaleMode || harmonyChordMode`)
     - `int prevPolyMidiActive;` (tracks whether previous block was `polyMode || monoPolyMode`)
   - **Glide restore:** Whenever `s->prevHarmonyGlideActive && !(harmonyScaleMode || harmonyChordMode)` (regardless of `s->harmonyHeld`!), call:
     ```c
     if (s->polySwap != NULL)
         pl_poly_swap_set_glide_ms(s->polySwap, bget(s, PL_PARAM_GLIDE_MS));
     ```
     Update `s->prevHarmonyGlideActive = (harmonyScaleMode || harmonyChordMode) ? 1 : 0;`.
   - **Orphaned MIDI notes & sustain cleanup:**
     - Preserve seamless `MIDI_MONO ↔ MIDI_POLY` switching (when `polyMode || monoPolyMode` stays true, do NOT clear keys or release voices).
     - Whenever `s->prevPolyMidiActive && !(polyMode || monoPolyMode)` (leaving `{MIDI_MONO, MIDI_POLY}` into `FREE`, `REFERENCE`, `HARMONY_SCALE`, `HARMONY_CHORD`, or `FIXED_STACK`):
       ```c
       if (s->polySwap != NULL)
           pl_poly_swap_all_notes_off(s->polySwap);
       instance_clear_poly_keys(s);
       mono_stack_clear(s);
       s->monoPolyPlayedNote = -1;
       ```
     - Update `s->prevPolyMidiActive = (polyMode || monoPolyMode) ? 1 : 0;`.
   - **CC64 `Hold → Freeze` chord sustain release:**
     - In `instance_release_sustained_only(s)` (`:2425-2444`), also call `pl_chord_detect_sustain(&s->chordDetect, 0);` so switching CC64 Sustain from `Hold` to `Freeze` cannot leave `chordDetect.sustainPedal` stuck down.

### Acceptance Criteria
- Lowering `maxVoices` `8 → 4` while 8 voices sound fades voices `4..7` smoothly to `IDLE` with no click, and raising `maxVoices` `4 → 8` produces 0 ghost voices.
- `A4 = 432 Hz` and `442 Hz` shift pitch accurately in `MIDI_MONO` and `MIDI_POLY` (both `Snap` and `Follow`), matching `Scale`/`Chord` tuning.
- Toggling `Chord Hold` `On → Off` with no keys/sustain pressed immediately releases the held chord with a click-free fade-out.
- Visiting `MIDI Chord` (without playing any chord) and returning to `FREE` / `MIDI_MONO` / `MIDI_POLY` preserves the user's `glideMs`.
- Leaving `MIDI_MONO`/`MIDI_POLY` to any other mode clears `polyKeyDown`/`polySustained`/`polySustainDown` and releases active voices; switching directly `MIDI_MONO ↔ MIDI_POLY` remains seamless; switching CC64 `Hold → Freeze` clears `chordDetect.sustainPedal`.

---

## D2 — MIDI Pipeline Fixes (`P1.6`)

### Problem
1. **`src/midi/pl_midi_delay.c:129-174, 215-240`:**
   - `pl_midi_delay_apply_pending()` resets `delaySet = 0` *after* reading `pendingDelay` → a concurrent `pl_midi_delay_set_delay()` can be permanently lost.
   - `apply_pending()` overwrites `deliverSample` even for entries with `deliverSample < 0` (immediate `NOTE_OFF`s flushed by `pl_midi_delay_reset()`), turning them back into delayed events.
   - On 256-slot queue overflow filled with `PITCH_BEND` events, `pl_midi_delay_push()` finds no `NOTE_ON` victim and drops the incoming event — even if it is a `NOTE_OFF` (stuck external synth note!).
2. **`src/midi/pl_midi_out.c:365-398`:**
   - Line 365 calls `log((double)r->f0Fast / ...)` without guarding `r->f0Fast > 0.0f` (`-inf`/`NaN` if a voiced frame ever has non-positive `f0Fast`).
   - On legato note transition (`:375-386`), `mo->lastBend14 = PL_BEND_CENTER` is reset internally *without* emitting a center pitch-bend MIDI event → external synths play the new note with the previous note's leftover pitch bend!
3. **`hosts/dpf/PitchLabDpfPlugin.cpp:739-771`:**
   - Truncating `inEv` at `PL_INSTANCE_MAX_IN_EVENTS` (`64`) inside the DPF adapter prevents `pl_instance_process()` from ever seeing `nInEvents > 64`, bypassing the core's priority filter (Note-Off/On over CC/Bend), `PL_EVENT_MIDI_IN` drop counter, and overflow panic, and deferring overflow events to subsequent slices with wrong timestamps.

### Implementation
1. **`src/midi/pl_midi_delay.c`:**
   - Remove `PL_ATOMIC_INT delaySet;` and use `PL_ATOMIC_INT pendingDelay;` with sentinel `-1` (matching `pl_mix.c` Package B):
     - Add atomic helpers using `memory_order_release` (`store`), `memory_order_acq_rel` (`exchange`).
     - In `pl_midi_delay_create()`: initialize `pendingDelay = -1`.
     - In `pl_midi_delay_set_delay()`: clamp `delaySamples < 0 ? 0 : delaySamples`, store with `memory_order_release`.
     - In `pl_midi_delay_apply_pending()`:
       ```c
       int delay = PL_ATOMIC_EXCHANGE_ACQ_REL(&md->pendingDelay, -1);
       if (delay < 0)
           return;
       for (k = 0; k < md->count; k++) {
           int idx = (md->head + k) % md->cap;
           if (md->entries[idx].deliverSample < 0)
               continue; /* preserve reset()-flushed immediate NOTE_OFF */
           md->entries[idx].deliverSample = md->entries[idx].emitSample
                                          + (long long)delay;
       }
       PL_ATOMIC_STORE_RLX(&md->delayCurrent, delay);
       ```
   - In `pl_midi_delay_push()` overflow (`md->count >= md->cap`):
     - **First pass:** search for the oldest `PL_MIDI_PITCH_BEND` (`k = 0..count-1`); if found, `pl_delay_remove_at(md, victim)`, increment `droppedEvents` by `1`, and proceed to insert the new event.
     - **Second pass (fallback):** only if no `PITCH_BEND` exists, search for oldest `PL_MIDI_NOTE_ON` (+ immediately adjacent matching `PL_MIDI_NOTE_OFF`) as before.
2. **`src/midi/pl_midi_out.c`:**
   - Guard line 365:
     ```c
     const float a4Val = PL_ATOMIC_LOAD_RLX(&mo->a4);
     if (r->f0Fast > 0.0f && isfinite(r->f0Fast)
         && a4Val > 0.0f && isfinite(a4Val)) {
         midiF = 69.0 + 12.0 * (log((double)r->f0Fast / (double)a4Val)
                                / log(2.0));
         centsNew = 100.0 * (midiF - (double)note);
         if (mo->candCount >= PL_NOTE_CONFIRM_FRAMES
             && fabs(centsNew) < PL_NOTE_HYST_CENTS) {
             const int needCenterBend = (mo->lastBend14 != PL_BEND_CENTER) ? 1 : 0;
             const int needSlots = 2 + needCenterBend;
             if (n + needSlots <= maxOut) {
                 pl_emit_note_off(mo, mo->activeNote, out, &n, maxOut);
                 if (needCenterBend)
                     pl_emit_bend(mo, PL_BEND_CENTER, out, &n, maxOut);
                 if (pl_emit_note_on(mo, note, pl_velocity_for(mo, r),
                                     out, &n, maxOut)) {
                     mo->activeNote = note;
                     mo->candCount = 0;
                     mo->lastBend14 = PL_BEND_CENTER;
                 } else {
                     mo->activeNote = -1;
                 }
             }
         }
     }
     ```
   - Also check `tests/midi_out_test2.c` and `tests/midi_test.c` to verify all existing MIDI-Out expectations pass cleanly.
3. **`hosts/dpf/PitchLabDpfPlugin.hpp`, `hosts/dpf/PitchLabDpfPlugin.cpp` (and optional `pl_instance_note_midi_in_dropped`):**
   - Add a preallocated staging buffer member `std::array<PL_MidiInEvent, 256> midiInStaging_;` (zero audio-thread allocation, keeps stack small!).
   - In `processCore()`:
     - Collect preview events + all host MIDI events belonging to the current slice (`me.frame < pos + n || last`) into `midiInStaging_` up to `256` events.
     - If even `> 256` translated events occur in a single slice: still consume/advance `evIdx` through all events of this slice (never leaking them into the next slice!), keep `Note-On/Note-Off/AllNotesOff/Sustain` prioritized over `Pitch-Bend/CC` if the 256-slot staging buffer fills, and track `int stagingDropped`.
     - Pass `midiInStaging_.data(), nIn` directly to `pl_instance_process(...)` — whenever `nIn > PL_INSTANCE_MAX_IN_EVENTS (64)`, `pl_instance_process()` executes its own priority selection, increments `PL_EVENT_MIDI_IN`, and triggers panic!
     - If `stagingDropped > 0`, add a tiny lock-free core helper `void pl_instance_note_midi_in_dropped(PL_Instance* inst, unsigned long long count);` in `pl_instance.{h,c}` (atomic `fetch_add` on `s->dropped[PL_EVENT_MIDI_IN]`) and call it so not a single dropped event is ever unaccounted for.

### Acceptance Criteria
- `pl_midi_delay`: `reset()` flushed `NOTE_OFF` stays immediate across subsequent `set_delay()`; 256-slot queue full of `PITCH_BEND`s evicts oldest `PITCH_BEND` and preserves incoming `NOTE_OFF`; concurrent `set_delay()` + `pop()` under TSan passes with 0 races and 0 lost updates.
- `pl_midi_out`: legato note transition with non-center previous bend emits `NOTE_OFF`, `PITCH_BEND(8192)`, `NOTE_ON`; `f0Fast <= 0` produces 0 NaN/Inf.
- `dpf_adapter_test`: feeding `> 64` MIDI events (e.g. 80 bends + 10 Note-Offs) in one slice increments `pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN)` and delivers all Note-Offs cleanly.

---

## D3 — `pl_freeze` WCET Elimination, Thread-Safety, Debounce & Smooth-Pad Reconfig Cursor (`P2.1`)

### Problem
1. **Massive WCET spikes (`src/dsp/pl_freeze.c:221-230, 558-752, 961-980`):** Measured at 96 kHz / 128 samples (`1333 us` budget): `Freeze PingPong COMMIT` takes **`2191 us` (164 % of budget)**, `PingPong Xfade% automation` takes **`2686 us` (201 % every block!)**, `PhaseLoop` takes **`865–1129 us`**, and `SmoothPad` grain boundaries spike from `3.1 us` p50 to **`901 us` (68 % of budget)** due to up to `~1.6M` `% cap` modulo ring lookups per block.
2. **Thread-safety contract violation (`src/dsp/pl_freeze.h:50-53`, `src/dsp/pl_freeze.c:1226-1260`):** Header documents `set_mode` / `set_xfade_pct` / `set_auto_level` as Control-Thread-safe, but implementation mutates `PL_Freeze` directly without atomics and runs correlation searches synchronously on the caller's thread.
3. **Smooth-Pad reconfig click (`src/dsp/pl_freeze.c:487-493, 1432-1451`):** `freeze_capture_cursor()` only captures a single grain (`inG`) when starting the 15-ms transition crossfade from `SMOOTH_PAD`, discarding `outG`, `padGain`, and `wOut/wIn` → audible discontinuity at `reFadePos == 0`.

### Implementation (`src/dsp/pl_freeze.c`)
1. **Power-of-2 ring buffer (`& capMask` instead of `% cap`):**
   - Add `int capMask;` and `int maxRecLen;` to `struct PL_Freeze`.
   - In `pl_freeze_prepare()`: compute `maxRecLen = (int)ceil(PL_FREEZE_MAX_SEC * sampleRate)` (at least `1024`), then round `cap` up to the next power of 2 `>= maxRecLen + 256` (e.g. `524288` @ 48 kHz, `1048576` @ 96 kHz), and set `f->capMask = f->cap - 1`.
   - Replace `% f->cap` in `freeze_loop_at()`, `freeze_live_abs()`, and `freeze_commit_loop()` with bitwise `& f->capMask` (`int p = (f->loopOrigin + idx) & f->capMask;`).
   - Use `f->maxRecLen` (exact `8.0 s`) instead of `f->cap - 256` for auto-commit length in `pl_freeze_process()` and `freeze_commit_loop()` cap guard!
   - Also make `rmsCap` power-of-2 with `rmsMask = rmsCap - 1` to avoid `% rmsCap` in `freeze_push_live()`.
2. **Time-consistent 3-stage coarse → medium → fine correlation search:**
   - Add helper:
     ```c
     static int freeze_sr_scale(double sr)
     {
         if (sr > 108000.0) return 4;
         if (sr > 54000.0)  return 2;
         return 1;
     }
     ```
   - In `freeze_setup_phase_loop()`, `freeze_setup_pingpong()` (both Hi and Lo searches), and `freeze_play_smooth_pad()`:
     - Let `sc = freeze_sr_scale(f->sampleRate);`
     - `coarseStep = 8 * sc`, `coarseInner = 4 * sc`
     - `medStep = 2 * sc`, `medInner = 2 * sc`
     - `fineInner = sc`
     - **Stage 1 (Coarse):** scan full range by `coarseStep` with inner sample stride `coarseInner` (include range endpoints).
     - **Stage 2 (Medium):** scan `[best - coarseStep .. best + coarseStep]` (clamped to valid bounds) by `medStep` with inner stride `medInner`.
     - **Stage 3 (Fine):** scan `[best - medStep .. best + medStep]` (clamped to valid bounds) by `1` with inner stride `fineInner`.
     - **Final Exact Correlation:** evaluate the single winning candidate once with `stride = 1` so `loopCorr` / `ppHiCorr` / `ppLoCorr` / `padCorr` are exact for `freeze_energy_xfade()`.
   - Verify all existing tests in `tests/freeze_test.c` (`F1..F15`, including F2/F3/F4 loop smoothness & F0 accuracy) remain 100% green!
3. **Thread-safe atomic setters & 25-ms `xfadePct` debounce (Approved Decision A):**
   - Use C11 `<stdatomic.h>` (with non-atomic fallback macro matching `pl_mix.c`) for:
     - Target configuration atomics: `modeTarget`, `xfadePctTarget`, `autoLevelTarget`.
     - Read-only telemetry atomics updated by audio thread: `telState`, `telLoopLen`, `telRecLen`, `telPlayPos01`, `telPlayPos2`, `telCurNormGain`.
   - `pl_freeze_set_mode()`, `pl_freeze_set_xfade_pct()`, `pl_freeze_set_auto_level()`: validate/clamp input and store atomically (zero geometry mutations on caller thread!).
   - Add `int reconfigCooldown;` to `struct PL_Freeze` (zeroed on `create`/`reset`/`prepare`/`commit`).
   - At the start of `pl_freeze_process()` (audio thread, BEFORE the fast live-path early return so `mode`/`xfadePct`/`autoLevel` stay synced even while live!):
     - Sync `f->autoLevel = load(autoLevelTarget)`.
     - Check `const int tgtMode = load(modeTarget);`: if `tgtMode != f->mode`, update `oldMode = f->mode; f->mode = tgtMode; f->reconfigCooldown = 0;` and if frozen (`f->state == PL_FREEZE_STATE_FROZEN && f->loopLen > 0`), call `freeze_begin_smooth_reconfig(f, oldMode)` (also adopt `tgtXfade` simultaneously so mode + xfade don't reconfig twice!).
     - Check `const float tgtXf = load(xfadePctTarget);`: if `fabsf(tgtXf - f->xfadePct) >= 1.0e-6f`:
       - If `f->state != PL_FREEZE_STATE_FROZEN || f->loopLen <= 0`: update `f->xfadePct = tgtXf;` immediately (no search needed).
       - Else if `f->reconfigCooldown <= 0`: update `f->xfadePct = tgtXf;`, call `freeze_begin_smooth_reconfig(f, f->mode);`, and set `f->reconfigCooldown = (int)llround(0.025 * f->sampleRate);` (`25 ms`).
     - Decrement `if (f->reconfigCooldown > 0) { f->reconfigCooldown -= nSamples; if (f->reconfigCooldown < 0) f->reconfigCooldown = 0; }`.
   - Note on `pl_freeze_trigger_edge(f, 0)` (commit): sync `f->mode`, `f->xfadePct`, `f->autoLevel` from their atomics at the start of `freeze_commit_loop()` so committing immediately uses the latest settings even if `set_mode`/`set_xfade_pct` was called right before `trigger_edge(0)` without an intervening `process()`!
   - Update `pl_freeze_get_xfade_eff_ms()` to compute effective ms directly from atomic `telState`, `telLoopLen`, `modeTarget`, `xfadePctTarget`, and `f->sampleRate` using the exact same clamping formula (`PhaseLoop: clamp(pct*len, 64..len/2)`, `PingPong: clamp(pct*len, 64..len/3)`, `SmoothPad: hopMs = 25 + ((pct-2)/48)*65, clamp(256..len/3)`). This guarantees `F6` in `tests/freeze_test.c` remains 100% green AND makes `get_xfade_eff_ms` 100% TSan-clean!
4. **Smooth-Pad 2-grain reconfig cursor:**
   - Add snapshot fields to `struct PL_Freeze`: `int reOldIsPad; int rePadStart[2]; int rePadAge[2]; int rePadHop; float rePadGain[2]; float rePadCorr;`.
   - In `freeze_begin_smooth_reconfig(f, oldMode)`: when `f->reFadeTotal == 0`:
     - If `oldMode == PL_FREEZE_MODE_SMOOTH_PAD && f->padHop > 0 && f->padGrainLen > 0`: set `f->reOldIsPad = 1`, copy `padStart[0..1]`, `padAge[0..1]`, `padHop`, `padGain[0..1]`, and `rePadCorr = f->padCorr[(f->padAge[0] < f->padHop) ? 0 : 1]`.
     - Else: set `f->reOldIsPad = 0` (existing single-cursor `reOldPos`/`reOldDir`).
   - In `pl_freeze_process()` during `f->reFadeTotal > 0`:
     - If `f->reOldIsPad != 0`: evaluate `oldS` from BOTH captured grains (`inG = (rePadAge[0] < rePadHop) ? 0 : 1; outG = 1 - inG; uPad = clamp(rePadAge[inG] / rePadHop, 0, 1); freeze_energy_xfade(uPad, rePadCorr, &wO, &wI); oldS = loop_at(outIdx)*rePadGain[outG]*wO + loop_at(inIdx)*rePadGain[inG]*wI; rePadAge[0]++; rePadAge[1]++;`).
     - When `reFadePos >= reFadeTotal`, clear `f->reOldIsPad = 0` too.

### Acceptance Criteria
- At `96 kHz / 128 samples` (`1333 us` budget):
  - `Freeze PingPong COMMIT` drops from `2191 us` → **`< 150 us`** (`> 14×` speedup, `< 12%` of budget).
  - `Freeze PingPong Xfade% automation` drops from `2686 us` MAX / `2218 us` avg → **`< 150 us` MAX** and **`< 30 us` avg** (`> 70×` avg speedup).
  - `Freeze PhaseLoop COMMIT / Xfade%` drops from `865–1129 us` → **`< 120 us` MAX**.
  - `Freeze SmoothPad` grain-boundary WCET drops from `901 us` → **`< 100 us` MAX** (`> 9×` speedup).
- All 15 existing tests in `tests/freeze_test.c` (`F1..F15`) pass untouched.
- Live Smooth-Pad mode/xfade reconfiguration has smooth sample-to-sample transition (no step click).
- Concurrent `set_mode`/`set_xfade_pct`/`get_xfade_eff_ms` under TSan passes with 0 races.

---

## D4 — 16-Slot Bit-Reverse Hop Staggering (`P2.2`, Without Shared-STFT)

### Problem
`kPlVoiceHopBitRev8[8]` in `src/dsp/pl_voice_pool.c:794, 922-926` and `kPlMultiresBitRev8[8]` in `src/dsp/pl_multires.c:296-326` only have 8 phase slots for 16 voices: pairs `(0,8), (1,9), ..., (7,15)` fire their FFT hops in the exact same audio block, producing large WCET bursts (`4096/4x`: `avg 66.7 us` vs `MAX 382.6 us`; `8192/4x`: `avg 72.4 us` vs `MAX 523.7 us`).

### Implementation
1. **`src/dsp/pl_voice_pool.c`:**
   - Replace `kPlVoiceHopBitRev8[8]` with:
     ```c
     /* WP-85 / Audit P2.2: 16-slot bit-reversed voice hop grid.
      * Voices 0..7 map to exact even slots (0,8,4,12,2,10,6,14)/16 == old /8
      * -> 100% bit-identical for 1..8 voices; voices 8..15 fill the odd 1/16
      * slots so zero pairs collide at 16 voices. */
     static const int kPlVoiceHopBitRev16[16] = {
         0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15
     };
     ```
   - In `pl_voice_pool_prepare()` (`:921-928`):
     ```c
     const int slotPos = kPlVoiceHopBitRev16[v & 15];
     const int step = (pool->osamp > 0) ? (pool->fftSize / pool->osamp) : 0;
     int off = (step > 0) ? (slotPos * step) / 16 : 0;
     sparta_pitchShift_setHopPhaseOffset(vo->engine, off);
     ```
2. **`src/dsp/pl_multires.c`:**
   - Replace `kPlMultiresBitRev8[8]` with `kPlMultiresBitRev16[16] = { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };`.
   - In `pl_multires_voice_set_hop_stagger()`:
     ```c
     slotPos = kPlMultiresBitRev16[slotIndex & 15];
     stepLong = (v->osamp > 0) ? (v->fftLong / v->osamp) : 0;
     offLong  = (stepLong > 0) ? ((slotPos * stepLong) / 16) : 0;
     if (slotIndex == 0) {
         offShort = 0;
     } else {
         int stepShort = (v->osamp > 0) ? (v->fftShort / v->osamp) : 0;
         /* +2 on /16 == +1 on /8 for voices 0..7 (bit-identical), and keeps
          * voices 8..15 on distinct odd slots offset from offLong. */
         offShort = (stepShort > 0)
                  ? (((slotPos + 2) & 15) * stepShort) / 16
                  : 0;
     }
     ```

### Acceptance Criteria
- Voices `0..7` produce **exact same** hop offsets as before (100% bit-identical to all Golden baselines).
- Voices `0..15` occupy 16 distinct hop offsets (0 collisions) when `step >= 16`.
- `16v Phase Vocoder (4096/4x, 8192/4x)` and `16v Multi-Res FFT (4096/4x)` p95/p99/MAX WCET drop measurably in `tmp/pkg_d_wcet_bench`.

---

## D5 — `pl_harmony` DP-Backtrack Safety, Dead-Code Cleanup & Unvoiced Anchor (`P2.6`)

### Problem
1. **`src/core/pl_harmony.c:831-832, 1048-1064`:** Stack arrays `btCand` and `btMask` are uninitialized. If the fallback `if (finalC < 0)` triggers, backtracking reads uninitialized stack garbage and indexes out of bounds into `cands[i - 1][pC]`.
2. **`src/core/pl_harmony.c:294, 418-419, 1591-1607`, `src/core/pl_harmony.h:146-147`:** `PL_REVOICE_HOLD_MS` (`90.0f`), `prevRevoiceLocked`, and `revoiceHoldMs` are dead code never read anywhere.
3. **`src/core/pl_harmony.c:531-536, 1409-1429`:** `pl_harmony_resolve_ex()` returns early at line 1428 when `!voiced`, making the `!voiced` reset in `choir_anchor_update()` (`st->choirCandNote = -1; st->choirCandAgeMs = 0.0f;`) unreachable — stale candidate accumulation can persist across consonants/pauses.

### Implementation
1. **`src/core/pl_harmony.c` (DP backtrack safety):**
   - Zero-initialize `btCand` and `btMask` (`memset(btCand, 0, sizeof(btCand)); memset(btMask, 0, sizeof(btMask));`).
   - Replace lines `1048-1064` with explicit fallback vs. safe backtracking:
     ```c
     if (finalC < 0) {
         for (i = 0; i < R; ++i)
             notesOut[i] = cands[i][0];
     } else {
         int curC = finalC, curM = finalM;
         notesOut[R - 1] = cands[R - 1][curC];
         for (i = R - 1; i > 0; --i) {
             int pC = (int)btCand[i][curC][curM];
             int pM = (int)btMask[i][curC][curM];
             if (pC < 0 || pC >= nc[i - 1]) pC = 0;
             if (pM < 0 || pM >= nMask)     pM = 0;
             notesOut[i - 1] = cands[i - 1][pC];
             curC = pC;
             curM = pM;
         }
     }
     ```
2. **`src/core/pl_harmony.h` & `src/core/pl_harmony.c` (Dead revoice-hold cleanup):**
   - Remove `#define PL_REVOICE_HOLD_MS 90.0f` (`:294`), remove `prevRevoiceLocked` and `revoiceHoldMs` from `PL_HarmonyState` (`pl_harmony.h:146-147`) and their dead writes (`:418-419, :1602-1606`), and update the stale comment at `:1591-1594` to accurately describe immediate chord/grid revoicing.
3. **`src/core/pl_harmony.c` (Unvoiced choir anchor reset):**
   - In `pl_harmony_resolve_ex()` inside `if (!voiced)` (`:1409-1429`), call `choir_anchor_update(st, 0.0f, dtMs, 0);` before `return;` so `choirCandNote` and `choirCandAgeMs` are cleared during unvoiced pauses.

### Acceptance Criteria
- All existing `harmony_test` cases pass cleanly under Release, ASan/UBSan, and TSan.
- Unvoiced frames reset `st->choirCandNote = -1` and `st->choirCandAgeMs = 0.0f`.
- Extreme/empty DP inputs never read uninitialized memory or index out of bounds under ASan/UBSan.

---

## D6 — Unscaled 48-kHz Constants & Per-Sample Transcendentals (`P2.7`)

### Problem
1. **`src/dsp/pl_wsola.c:655-658`:** When adaptive deep-pitch grain length is active (`lCur != Lnom`, `factor < 0.40`), `cos(2*pi*k/lCur)` is evaluated per sample up to 2,880 times per grain (causing `16x WSOLA` WCET to jump from `53.7 us` p50 to `446.4 us` MAX @ 96 kHz).
2. **`src/dsp/pl_wsola.c:703-704`:** During glide (`glideMs > 0`), `log2()` + `exp2()` run on every single sample per voice (32 transcendentals per 16 samples × 16 voices).
3. **`src/dsp/pl_poly_engine.c:103-104, 2683-2716`:** `PL_POLY_WSOLA_RESYNC_SAMPLES` (`512` = `10.7 ms` @ 48 kHz) and `PL_POLY_WSOLA_RESYNC_MATCH_FRAMES` (`15` = `40 ms` @ 48 kHz) halve their real-time duration at 96 kHz.
4. **`src/dsp/pl_mix.c:321-341, 704-707`:** `mix_choir_smooth()` calls `mix_shelf_set_db()` (`pow`/`cos`/`sin`/`sqrt`) on *every single sample* while Choir Bass/Air is moving (`9.8 us` p50 / `98.8 us` MAX just for 128 samples of shelf updates).
5. **`src/dsp/pl_voice_char.c:396-402`:** 5 `expf()` calls (`rmsCoef`, `vAtkCoef`, `vRelCoef`, `satLpCoef`, `bpLpCoef`) run every voice every block despite depending only on constant `vc->sr`.

### Implementation
1. **`src/dsp/pl_wsola.c`:**
   - **Cosine recurrence for adaptive Hann window (`:651-665`):**
     - When `lCur == Lnom`, keep reading `v->win[k]` unchanged (bit-identical for all `factor >= 0.40`).
     - When `lCur != Lnom`: compute `const double dphi = 2.0 * PL_WSOLA_PI / (double)lCur; const double twoCos = 2.0 * cos(dphi);` once before the `k`-loop, initialize `double cPrev = cos(dphi), cCur = 1.0;` (so `k=0 → cCur = 1.0`, `k=1 → cNext = twoCos*1.0 - cos(dphi) = cos(dphi)`, `k=2 → cos(2*dphi)`, ...), and inside the loop use `const float w = (float)(0.5 * (1.0 - cCur)); double cNext = twoCos * cCur - cPrev; cPrev = cCur; cCur = cNext;`! *(Double-precision drift over 2,880 samples is `< 1e-11`; zero `cos()` calls inside the inner loop!)*
   - **Sub-block glide stepping (`:688-706`, Approved Decision B):**
     - Before the `for (s = 0; s < nSamples; ++s)` loop: determine whether glide is active: `int gliding = (!(v->fresh && v->factorFreshSnap) && v->glideMs > 0.0 && fabs(v->factorCur - v->factorTarget) >= 1.0e-12);`.
     - If `!gliding`: snap `v->factorCur = v->factorTarget;` once before the loop (zero per-sample check!).
     - If `gliding`:
       - Compute `double logCur = log2(v->factorCur);` and `const double logTgt = log2(v->factorTarget);` ONCE before the loop.
       - Process in `16`-sample sub-chunks (countdown `int subRem = 0; double stepRatio = 1.0; double subEndFactor = v->factorCur;`):
         - Whenever `subRem == 0`:
           - `int chunk = (nSamples - s < 16) ? (nSamples - s) : 16;`
           - Advance `logCur` by `chunk` steps (`for (int j = 0; j < chunk; ++j) logCur += (logTgt - logCur) * v->factorCoef;`).
           - Compute `subEndFactor = (fabs(logTgt - logCur) < 1.0e-11) ? v->factorTarget : exp2(logCur);`.
           - Compute `double ratio = subEndFactor / v->factorCur;`:
             - For `chunk == 16`: `stepRatio = sqrt(sqrt(sqrt(sqrt(ratio))));` (4 hardware `sqrt`s, **0 `exp2` calls**!).
             - For `chunk < 16` (tail): `stepRatio = (chunk > 1) ? pow(ratio, 1.0 / (double)chunk) : ratio;`.
           - Set `subRem = chunk;`.
         - Inside each sample: `v->factorCur = (subRem == 1) ? subEndFactor : (v->factorCur * stepRatio); subRem--;`.
       - Result: 1 `log2` per block + 1 `exp2` per 16 samples instead of 16 `log2` + 16 `exp2`!
2. **`src/dsp/pl_poly_engine.c` (Approved Decision C):**
   - Add `int wsolaResyncSamples;` and `int wsolaResyncMatchFrames;` to `struct PL_PolyEngine`, initialized in `pl_poly_engine_prepare()` (and safe fallback defaults `512` / `15` in `create()`):
     ```c
     eng->wsolaResyncSamples = (int)llround((double)PL_POLY_WSOLA_RESYNC_SAMPLES
                                            * (eng->sampleRate / 48000.0));
     if (eng->wsolaResyncSamples < 64) eng->wsolaResyncSamples = 64;
     eng->wsolaResyncMatchFrames = (int)llround((double)PL_POLY_WSOLA_RESYNC_MATCH_FRAMES
                                                * (eng->sampleRate / 48000.0));
     if (eng->wsolaResyncMatchFrames < 1) eng->wsolaResyncMatchFrames = 1;
     ```
   - Use `eng->wsolaResyncMatchFrames` and `eng->wsolaResyncSamples` in `poly_wsola_resync_prepare()` (`:2684`) and `poly_wsola_resync_save_apply()` (`:2708-2716`). *(At 48 kHz: exact `15` and `512` → bit-identical!)*
3. **`src/dsp/pl_mix.c`:**
   - Add `int coefCountdown;` to `PL_MixShelf` (zeroed in `mix_shelf_clear()` and `pl_mix_reset()`).
   - Define `#define PL_MIX_CHOIR_COEF_STRIDE ( 16 )`.
   - In `mix_choir_smooth()`: still update `*curDb` smoothly per sample, then:
     ```c
     const int wantActive = (fabsf(cur) >= PL_MIX_CHOIR_BYPASS_DB) ? 1 : 0;
     const int needRecomp = (fabsf(cur - s->coefDb) >= 1.0e-3f)
                         || (s->active != wantActive);
     if (needRecomp) {
         const int forceNow = (cur == targetDb) || (s->active != wantActive);
         if (forceNow || s->coefCountdown <= 0) {
             mix_shelf_set_db(s, cur, f0, m->sampleRate, highShelf);
             s->coefCountdown = PL_MIX_CHOIR_COEF_STRIDE;
         } else {
             s->coefCountdown--;
         }
     } else {
         s->coefCountdown = 0;
     }
     ```
     *(When Choir Bass/Air == `0 dB` default: `diff == 0`, `needRecomp == 0` → 100% bit-identical! During automation: `16×` fewer `pow`/`cos`/`sin`/`sqrt` calls and exact final target snap!)*
4. **`src/dsp/pl_voice_char.h` & `src/dsp/pl_voice_char.c`:**
   - Add `float rmsCoef, vAtkCoef, vRelCoef, satLpCoef, bpLpCoef;` to `PL_VoiceChar` in `pl_voice_char.h`.
   - Compute all 5 once in `pl_voice_char_prepare()`:
     ```c
     vc->rmsCoef   = 1.0f - expf(-1.0f / (0.025f * (float)sr));
     vc->vAtkCoef  = 1.0f - expf(-1.0f / (0.012f * (float)sr));
     vc->vRelCoef  = 1.0f - expf(-1.0f / (0.020f * (float)sr));
     vc->satLpCoef = 1.0f - expf(-2.0f * (float)PL_VC_PI * 2500.0f / (float)sr);
     vc->bpLpCoef  = 1.0f - expf(-2.0f * (float)PL_VC_PI * 6500.0f / (float)sr);
     ```
   - Preserve these 5 fields in `pl_voice_char_reset()` (just like `preAlpha`/`tiltK`/`hpB0..hpA2`!).
   - In `pl_voice_char_process()`: read `vc->rmsCoef`, `vc->vAtkCoef`, `vc->vRelCoef`, `vc->satLpCoef`, `vc->bpLpCoef` directly (and also check if `pl_voice_char_process_post_audio()` computes `satLpCoef` or similar — reuse `vc->satLpCoef` there too if present!).

### Acceptance Criteria
- Isolated `16x WSOLA` (deep pitch + glide @ 96 kHz) MAX WCET drops markedly (eliminates the `356–446 us` cosine/transcendental spikes).
- `pl_mix` Choir Bass+Air automation drops markedly (`~5–10×` faster).
- `pl_voice_char` is 100% mathematically bit-identical with 0 per-block `expf()` calls for those 5 constants.
- `pl_wsola_test`, `pl_voice_char_test`, `pl_mix_test`, and all Golden tests pass with 0 regressions.

---

## D7 — E2E Mode-Switch Stress Test, WCET Before/After Report & Mandatory Gate

### New Test Target: `tests/mode_switch_stress_test.c` (`pl_mode_switch_stress_test`, CTest label `core`)
Add `pl_mode_switch_stress_test` to `tests/CMakeLists.txt` (linked against `pl_instance`, `pl_rt_guard`, `-Wall -Wextra`, CTest label `core`) covering:
1. **MSW1 — All-7-Modes Stress Matrix (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`, `HARMONY_SCALE`, `HARMONY_CHORD`, `FIXED_STACK`):**
   - Cycle rapidly through all 7 modes with live vocal input, MIDI Note-On/Off, CC64 sustain held, `Chord Hold` toggles, `Sustain Role Hold → Freeze`, and `glideMs = 120 ms`.
   - Verify: 0 NaN/Inf, 0 RT-Guard violations, 0 stuck voices after switching away from `MIDI_POLY`/`MIDI_MONO`, returning to `MIDI_MONO` after leaving `MIDI_POLY` with keys held does NOT replay orphaned keys, direct `MIDI_MONO ↔ MIDI_POLY` keeps sounding notes alive, and visiting `MIDI_CHORD` (even with no chord played) restores `glideMs = 120 ms` upon exit!
2. **MSW2 — `maxVoices` Reduction Without Ghosts or Clicks:**
   - Trigger 8 voices in `MIDI_POLY`, drop `maxVoices` `8 → 4`, verify voices `4..7` fade smoothly (`max |y[i] - y[i-1]|` bounded, no step click) to `IDLE` within `~30 ms`, then raise `maxVoices` `4 → 8` and verify 0 ghost voices return.
3. **MSW3 — `Tuning (A4)` in `MIDI_MONO` & `MIDI_POLY` (`Snap` & `Follow`):**
   - Test `A4 = 432 Hz`, `440 Hz`, and `442 Hz` in both `MIDI_MONO` and `MIDI_POLY` under `Snap-to-Note` and `Follow-Input`, verifying measured output pitch shifts by `1200 * log2(a4 / 440)` cents (within `±15 ct`) and matches `HARMONY_SCALE` tuning.
4. **MSW4 — `Chord Hold On → Off` (`OPEN_TOPICS.md` #3):**
   - Play a C-major triad in `HARMONY_CHORD` with `Chord Hold = On`, release all keys (verify chord continues sounding), switch `Chord Hold = Off` with **no** further MIDI events → verify chord releases immediately and fades click-free to silence (`RMS < 1e-4` within `~80 ms`).
   - Also test CC64 `Sustain = Hold → Freeze` while sustaining a chord in `HARMONY_CHORD` → verify chord releases cleanly and `chordDetect.sustainPedal` is not stuck.
5. **MSW5 — MIDI Pipeline (`pl_midi_delay`, `pl_midi_out`) & DPF Overflow:**
   - `pl_midi_delay`: verify `reset()`-flushed `NOTE_OFF` stays immediate across `set_delay()`; verify 256-slot queue full of `PITCH_BEND` drops oldest `PITCH_BEND` and preserves incoming `NOTE_OFF`.
   - `pl_midi_out`: verify legato note change after non-center bend emits `NOTE_OFF`, `PITCH_BEND(8192)`, `NOTE_ON`; verify `f0Fast == 0.0f` on a voiced frame produces finite output without UB/NaN.
   - Extend **`tests/dpf_adapter_test.cpp`** with a test sending `96` MIDI events (`86` Pitch-Bends + `10` Note-Offs) in a single audio slice → verify `pl_instance_dropped_events(inst, PL_EVENT_MIDI_IN) > 0` and the Note-Offs are processed (no stuck notes!).
6. **MSW6 — `pl_freeze` Debounce, Smooth-Pad Click-Free Reconfig & `pl_harmony` Safety:**
   - `pl_freeze`: verify rapid `xfadePct` sweep settles to final value without clicks; verify Smooth-Pad live mode/xfade switch has bounded sample-to-sample delta (no step click); verify concurrent `set_mode`/`set_xfade_pct`/`get_xfade_eff_ms` + `process()` is TSan-clean!
   - `pl_harmony`: verify `!voiced` clears `choirCandNote` / `choirCandAgeMs` and extreme DP constraints run cleanly under ASan/UBSan.
7. **MSW7 — 16-Slot Staggering & 96-kHz WSOLA Resync:**
   - Verify 16 distinct hop offsets in Vocoder and Multi-Res (voices `0..7` match exact legacy `/8` offsets, voices `8..15` occupy the 8 odd `/16` slots).
   - Verify WSOLA glide sub-block trajectory and 96-kHz WSOLA resync timing (`~40 ms` settle + `~10.7 ms` fade).

### WCET Before/After Verification
- After `make` (Release `-O3`), recompile and run `tmp/pkg_d_wcet_bench.c` against the updated `build-dpf/libpl_*.a` and record the exact **Before vs. After** WCET table in the completion report (do NOT commit `tmp/pkg_d_wcet_bench.c` or its binary!).

### Mandatory Verification Gate (ALL must pass with 0 own warnings)
1. `make test` (`NN=1`, all CTest `core` + DPF tests green, **0 changes** to `tests/baseline/*`)
2. `make test NN=0` (clean build & all tests green with NN disabled)
3. `make test-dpf` (ASan/UBSan on `dpf_adapter`, `dpf_presets`, `dpf_viz`, including the new MIDI-overflow test in `dpf_adapter_test`)
4. `make` (Release build of all 4 DPF artifacts: CLAP, LV2, VST3, Standalone; 0 own warnings)
5. `./scripts/ci.sh` (full CI run: `step_core`, `step_full`, `step_asan` with `NN=1` & DPF, `step_tsan` with `NN=1` & DPF & `PL_RACE_STRESS=1`, `step_slow` with accepted T2; **0 TSan reports**)

---

## Checklist of Touched Files

- `src/dsp/pl_voice_pool.h`, `src/dsp/pl_voice_pool.c` (D1 `maxVoices` graceful release + `process_limit`, D4 16-slot bit-reverse table)
- `src/dsp/pl_poly_engine.c` (D1 `nProc` + `A4` in MIDI `Snap`/`Follow`, D6 scaled WSOLA resync samples & match frames)
- `src/core/pl_chord_detect.c` (D1 `Chord Hold On → Off` immediate release)
- `src/core/pl_instance.h`, `src/core/pl_instance.c` (D1 unconditional `glideMs` restore + centralized mode-switch & sustain cleanup, D2 `pl_instance_note_midi_in_dropped`)
- `src/midi/pl_midi_delay.c` (D2 single-atomic sentinel `-1`, preserve `deliverSample < 0`, evict oldest `PITCH_BEND` first)
- `src/midi/pl_midi_out.c` (D2 legato `PL_BEND_CENTER` emission + `f0Fast > 0` guard)
- `hosts/dpf/PitchLabDpfPlugin.hpp`, `hosts/dpf/PitchLabDpfPlugin.cpp` (D2 256-event preallocated MIDI staging buffer passed to core)
- `src/dsp/pl_freeze.c` (D3 power-of-2 ring mask, 3-stage coarse→medium→fine correlation, atomic setters + 25-ms `xfadePct` debounce, 2-grain Smooth-Pad reconfig cursor)
- `src/dsp/pl_multires.c` (D4 16-slot bit-reverse table)
- `src/core/pl_harmony.h`, `src/core/pl_harmony.c` (D5 `btCand`/`btMask` zero-init + safe `finalC < 0` fallback, remove dead `PL_REVOICE_HOLD_MS`, unvoiced `choir_anchor_update`)
- `src/dsp/pl_wsola.c` (D6 adaptive Hann cosine recurrence + 16-sample sub-block glide stepping)
- `src/dsp/pl_mix.c` (D6 16-sample Choir-Shelf coefficient throttle)
- `src/dsp/pl_voice_char.h`, `src/dsp/pl_voice_char.c` (D6 precompute 5 `expf()` coefficients in `prepare()`)
- `tests/mode_switch_stress_test.c`, `tests/dpf_adapter_test.cpp`, `tests/CMakeLists.txt` (D7)
