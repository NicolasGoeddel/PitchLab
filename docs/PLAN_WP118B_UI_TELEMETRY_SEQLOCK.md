# PLAN — WP-118b (Mini-Fix): Atomic Seqlock for UI Pitch/Factor Telemetry (`uiF0` ↔ `uiVoiceFactor[]`)

**Branch:** `feat/wp118-unified-pitch-snap` (commit directly on top of `c4e61b2`)  
**Goal:** Eliminate the 1-frame synchronous V-notches on the Piano-Roll green voice lines (`DpfVizStage::pushSample` computing `ui.f0 * ui.voiceFactor[v]`) during rapid vocal vibrato with `Pitch Snap = 100 %`.

**Estimated Effort:** XS · **Regression Risk:** Very Low

---

## Root Cause (Verified in `src/core/pl_instance.c`)

Inside `pl_instance_process()`:
1. At line ~2870 (immediately after pitch detection, **before** `pl_poly_swap_process()` runs), the audio thread publishes the **new** `res.f0` into `s->uiF0` via `memory_order_relaxed`.
2. The full audio block then executes (`pl_poly_swap_process()` computes PSOLA/WSOLA/Vocoder + LPC for all active voices).
3. Only at line ~4178 (at the **end** of the block), the audio thread publishes the matching new `uiVoiceFactor[v]` (`target_f / new_f0`).

When the 60 Hz UI thread calls `pl_instance_get_ui()` in between (relaxed loads, no snapshot bracket), it reads **new `uiF0`** paired with **old `uiVoiceFactor[v]`**, producing `new_f0 * (target_f / old_f0)` — visible as synchronized 1-frame V-notches on all green voice lines along steep vibrato flanks (pure display artifact; the audio output itself is unaffected).

---

## Strict Scope Lock

- Touch **ONLY** `src/core/pl_instance.c` and **1** small unit test in `tests/midi_expressivity_test.c` (or `tests/instance_test.c`).
- **NO** DSP/audio changes (`pl_poly_engine.c`, `pl_voice_pool.c`, `pl_harmony.c`, `pl_pitch_detect.c` untouched — audio output remains **100 % bit-identical**).
- **NO** UI changes, **NO** parameter changes, **NO** baseline changes, **NO** edits to `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
- **DO NOT run `./scripts/ci.sh`** (explicit user instruction: skip the long CI run for this XS telemetry mini-fix).

---

## Implementation (`src/core/pl_instance.c`)

1. **Add a C11 seqlock counter to `struct PL_Instance`:**
   ```c
   _Atomic uint32_t uiSeq;   /* even = stable, odd = writer active */
   ```
   Initialize in `pl_instance_create()`: `atomic_init(&s->uiSeq, 0u);`
   *(Exact same lock-free pattern already proven in `src/dsp/pl_poly_swap.c` `PL_PolySwapDiag.seq`.)*

2. **Publish `uiF0`..`uiVoiced` together with `uiVoiceFactor[]` at the end of `pl_instance_process()`:**
   - Remove the early `atomic_store_explicit` calls for `uiF0`, `uiConfidence`, `uiDetectedNote`, `uiCents`, `uiVoiced` at line ~2870 (`s->frame.f0`, `s->frame.confidence`, `s->frame.midiNote`, `s->frame.cents`, `s->frame.voiced` are already updated right below line 2870 and persist across blocks when `produced == 0`).
   - At the end-of-block `/* ---- P5/P6: UI-Anzeige ---- */` section (around line ~4157), bracket the publication of the pitch + voice telemetry with `uiSeq`:
     ```c
     const uint32_t uiSeq0 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
     atomic_store_explicit(&s->uiSeq, uiSeq0 + 1u, memory_order_relaxed);
     atomic_thread_fence(memory_order_release);

     /* Detector pitch/voicing published atomically alongside voiceFactor[] so
      * DpfVizStage never multiplies new uiF0 with previous-block uiVoiceFactor. */
     atomic_store_explicit(&s->uiF0, s->frame.f0, memory_order_relaxed);
     atomic_store_explicit(&s->uiConfidence, s->frame.confidence, memory_order_relaxed);
     atomic_store_explicit(&s->uiDetectedNote, s->frame.midiNote, memory_order_relaxed);
     atomic_store_explicit(&s->uiCents, s->frame.cents, memory_order_relaxed);
     atomic_store_explicit(&s->uiVoiced, s->frame.voiced ? 1 : 0, memory_order_relaxed);
     /* ... existing uiEffectiveFactor, uiActiveVoices, uiVoiceNote[],
      *     uiVoiceState[], uiVoiceFactor[], humanize, X-Ray, uiPlayedNote
      *     (both active-engine and dry-fallback branches) ... */

     atomic_thread_fence(memory_order_release);
     atomic_store_explicit(&s->uiSeq, uiSeq0 + 2u, memory_order_relaxed);
     ```
   - Also bracket the reset stores in `pl_instance_reset()` (around line ~1815–1835, where `uiF0`, `uiVoiced`, `uiVoiceFactor[]` etc. are zeroed) with the same `uiSeq` increment (`+1u` + release fence before stores, release fence + `+2u` after stores).
   - Verify no early `return` exists inside the odd-`uiSeq` region so `uiSeq` is **always** restored to an even value.

3. **Read consistently in `pl_instance_get_ui()`:**
   Wrap the loads in `pl_instance_get_ui()` with a bounded seqlock retry loop (max `8` retries so the UI thread can never spin indefinitely even under extreme preemption):
   ```c
   int attempt;
   for (attempt = 0; attempt < 8; ++attempt) {
       uint32_t s1 = atomic_load_explicit(&s->uiSeq, memory_order_acquire);
       uint32_t s2;
       if ((s1 & 1u) != 0u)
           continue;
       /* ... existing atomic_load_explicit(..., memory_order_relaxed) for all fields ... */
       atomic_thread_fence(memory_order_acquire);
       s2 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
       if (s1 == s2)
           break;
   }
   ```
   *(All payload fields remain `_Atomic` with `memory_order_relaxed` so TSan sees zero data races even on a retried read.)*

---

## Regression Test (`tests/midi_expressivity_test.c`)

Add one fast deterministic test **`UNIF5`** (`test_unif5_ui_telemetry_pitch_factor_sync`):
- Configure `PL_Instance` in `PL_SRC_MIDI_POLY`, `PL_REF_SNAP_TO_NOTE` (`Target Note`), `Pitch Snap = 100 %`, `Glide = 34 ms`, `Portamento = 8 ms`, `PSOLA`, hold MIDI chord `C4 (60), E4 (64), G4 (67)`.
- Feed a vocal sine sweeping smoothly across rapid vibrato (`C4 ± 1.5 st` at `5 Hz`, `48 kHz`, block size `128`) for `0.6 s`.
- After every block, call `pl_instance_get_ui(inst, &ui)` and verify that whenever `ui.voiced && ui.f0 > 0.0f`, for every active non-priming voice (`ui.voiceState[v] == PL_VOICE_ACTIVE && ui.voiceFactor[v] > 0.0f`), `1200.0 * log2((ui.f0 * ui.voiceFactor[v]) / targetHz(ui.voiceNote[v]))` stays within `±15 ct` (zero torn-read spikes!) and `pl_rt_guard` reports 0 allocations/locks.

---

## Fast Verification Gate (NO `./scripts/ci.sh`)

1. `make test` — **100 % green** (including new `UNIF5`).
2. `make test-dpf` — **3/3 green** under ASan/UBSan.
3. `make` — Release build of all 4 DPF artifacts, **0 warnings** on own code.
4. Commit cleanly on `feat/wp118-unified-pitch-snap` (no `git push`).
