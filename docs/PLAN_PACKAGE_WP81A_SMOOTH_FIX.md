# Implementation Plan — Package WP-81a Fix: Click-Free Legato Transitions, Onset Debounce & Snap-to-Note Default

- **Target branch:** Continue directly on `feat/package-wp81a-scale-harmonizer` (from `a73107f`). Do **not** create a new branch, do **not** push.
- **Root causes being fixed (confirmed in code & user screenshots):**
  1. **Hard clicks & ~30 ms audio dropouts on every harmony note change (`src/dsp/pl_voice_pool.c:1331-1373`):** `pl_voice_pool_activate_slot()` only treated a slot as in-place update when `vo->note == note`. Whenever the harmony target moved by even 1 semitone on an already-`ACTIVE` voice, it fell into `!reuse`, slammed `vo->gain = 0.0f`, wiped the DSP ring buffer (`voice_reset_dsp_state()`), and sent the voice back to silent `PL_VOICE_PRIMING` — causing hard clicks and visible chopped dashes in the Piano-Roll!
  2. **Brief overshoot jump on `unvoiced -> voiced` onset:** Singing scoops / detector settling during the first ~20 ms of a syllable immediately triggered a wrong scale step and jumped back 20 ms later.
  3. **Hard factor steps at `Glide = 0 ms`:** Even after fixing the slot reset bug, an instantaneous 3–4 semitone factor jump when global `Glide = 0 ms` can still cause a pitch thump in time-domain engines (WSOLA/PSOLA).
  4. **Default `Voice Pitch` mode:** Defaulted to `Follow Vibrato` instead of snapped harmonies (`Snap to Note`), which made the Scale mode feel like `Relative` instead of snapping cleanly to target notes.
- **Hard constraints (`AGENTS.md`):**
  - Pure C11 in `src/core/` and `src/dsp/`; zero audio-thread allocations/locks/logs; zero added audio latency.
  - Existing modes `0..3` (`Free`, `Sidechain`, `MIDI Mono`, `MIDI Poly`) and audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`) must remain **100 % bit-identical**.
  - Zero changes to `third_party/DPF/`; nothing from `tmp/`/`build*/` committed.

---

## Workstream 1 — Click-Free In-Place Legato Updates on Active Harmony Slots (`src/dsp/pl_voice_pool.c`)

In `pl_voice_pool_activate_slot()` (`src/dsp/pl_voice_pool.c:1312-1375`):
1. If the slot is **already** `PL_VOICE_ACTIVE` or `PL_VOICE_PRIMING`, update it **in-place regardless of whether `vo->note` changed** — NEVER zero `vo->gain`, NEVER call `voice_reset_dsp_state()`, and NEVER re-enter `PL_VOICE_PRIMING`!
   ```c
   /* Active/priming harmony slot: legato update in-place without resetting
    * gain or DSP ring buffers (prevents hard clicks and priming dropouts). */
   if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) {
       vo->note = note;
       vo->pendingNote = -1;
       vo->factor = factor;
       vo->pendingFactor = factor;
       vo->velocity = vel;
       vo->pendingVelocity = vel;
       return voice;
   }
   ```
2. Keep the existing cold-start path ONLY for `vo->state == PL_VOICE_IDLE` (first activation when entering Scale mode or increasing voice count) and smooth reuse for `PL_VOICE_RELEASING` / `PL_VOICE_STEALING`.
3. Verify `pl_poly_engine_set_harmony_voices()` calls `refresh_pans()` (or updates pan targets smoothly via the existing ~100 ms pan smoother) so changing `vo->note` glides Stereo Spread cleanly too!

---

## Workstream 2 — Smooth Minimum Anti-Click Glide in Harmony Mode (`src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`, `src/core/pl_instance.c`)

1. Verify how `PL_PolyEngine` glides `vo->factorOverride` when `vo->factorOverrideValid == 1`:
   - Confirm that the per-frame factor smoother (`eng->glideMs`) is applied to `vo->factorOverride` in `PL_PolyEngine` (NOT snapped on every block!).
   - If `eng->glideMs` is currently `0 ms` (user turned Glide down to 0), a sudden 3–4 semitone step in Harmony mode can still produce an audible pitch jump/thump.
2. Add a clean minimum-glide floor **exclusively while in `harmonyScaleMode`** (e.g. `22.0f ms`):
   - In `pl_instance.c` inside `harmonyScaleMode`: pass `effGlideMs = (userGlideMs < 22.0f) ? 22.0f : userGlideMs;` to `pl_poly_swap_set_glide_ms(s->polySwap, effGlideMs);`.
   - On leaving `harmonyScaleMode` (in the `!harmonyScaleMode && s->harmonyHeld` cleanup block AND when entering other modes): restore `pl_poly_swap_set_glide_ms(s->polySwap, bget(s, PL_PARAM_GLIDE_MS));` immediately so `Free`, `Sidechain`, `MIDI Mono`, and `MIDI Poly` behave 100 % identically to before!
   - When `pl_bend_is_active(&s->bend)` is true, existing bend snap behavior stays unchanged.

---

## Workstream 3 — Note-Change Debounce (~28 ms) & Onset Stabilization (`src/core/pl_harmony.{h,c}`, `src/core/pl_instance.c`)

Prevent short 15–20 ms vocal scoops or pitch-detector overshoots at `unvoiced -> voiced` transitions from triggering bogus harmony jumps:

1. Extend `PL_HarmonyState` in `src/core/pl_harmony.h`:
   ```c
   typedef struct {
       int   lockedMidi;     /* committed quantized input MIDI note (-1 = none) */
       int   initialized;
       int   candMidi;       /* candidate new note awaiting debounce (-1 = none) */
       float candHoldMs;     /* accumulated time inside candidate note zone */
       float unvoicedMs;     /* consecutive unvoiced time (detects syllable pauses) */
       int   onsetPending;   /* 1 right after a pause (>40 ms unvoiced) */
   } PL_HarmonyState;
   ```
2. Add a time-aware function `pl_harmony_resolve_grid_dt(...)` (passing `float dtMs` and `int voiced`, while keeping `pl_harmony_resolve_grid(...)` as a thin wrapper with `dtMs = 100.0f, voiced = 1` so existing unit tests `H1..H5` stay green!):
   - **When `!voiced`:**
     - Accumulate `st->unvoicedMs += dtMs;` (clamped at `1000.0f`).
     - If `st->unvoicedMs >= 40.0f`, set `st->onsetPending = 1;` and clear `st->candMidi = -1; st->candHoldMs = 0.0f;`.
     - Return without changing `st->lockedMidi` (existing frozen-harmony behavior during consonants/pauses).
   - **When `voiced`:**
     - Reset `st->unvoicedMs = 0.0f;`.
     - Define `kDebounceMs = 28.0f` (for normal note transitions) and `kOnsetDebounceMs = 24.0f` (for fresh `unvoiced -> voiced` syllable onsets after a pause).
     - Compute `int rawMidi = (int)lroundf(inputMidiF);`.
     - **Case A — Not yet initialized (`!st->initialized`):**
       - Require `rawMidi` to hold stably for `kOnsetDebounceMs` (`24 ms`, using `candMidi`/`candHoldMs`, tolerance `<= 0.65f` around `candMidi`) before setting `st->lockedMidi = st->candMidi; st->initialized = 1; st->onsetPending = 0;` — OR if `dtMs >= kOnsetDebounceMs` (single-call unit tests), commit immediately!
       - While still waiting during those first ~24 ms, output neutral `1.0f` factors (or current voicing around `rawMidi`? Better: if `!st->initialized`, wait until settled OR keep `out->nVoices = 0` for those 24 ms on first cold onset; once `st->initialized == 1` on subsequent syllables, hold previous `lockedMidi` smoothly during the 24 ms settle window so there is NEVER a dropout or overshoot jump!).
     - **Case B — Already initialized (`st->initialized == 1`):**
       - If `st->onsetPending`:
         - If `fabsf(inputMidiF - (float)st->lockedMidi) <= 0.65f`: same note as before pause → clear `st->onsetPending = 0; st->candMidi = -1; st->candHoldMs = 0.0f;`.
         - Else track `candMidi` (accepting frames within `0.65f` semitones of `candMidi` as staying in the same candidate zone!): once `st->candHoldMs >= kOnsetDebounceMs` (`24 ms`), commit `st->lockedMidi = st->candMidi; st->onsetPending = 0; st->candMidi = -1; st->candHoldMs = 0.0f;`.
       - Else (steady voiced singing):
         - Existing 30-cent deadband hysteresis: if `fabsf(inputMidiF - (float)st->lockedMidi) <= 0.65f`, reset `st->candMidi = -1; st->candHoldMs = 0.0f;`.
         - Else (crossed `> 0.65` semitones away from `lockedMidi`): track `candMidi` (frames within `0.65f` of `candMidi` accumulate `st->candHoldMs += dtMs;`); commit `st->lockedMidi = st->candMidi` ONLY once `st->candHoldMs >= kDebounceMs` (`28 ms`)!
3. In `src/core/pl_instance.c` inside `harmonyScaleMode`:
   - Compute `const float dtMs = (s->sampleRate > 0.0) ? (1000.0f * (float)nSamples / (float)s->sampleRate) : 2.67f;`.
   - Call `pl_harmony_resolve_grid_dt(...)` on **every** block (both `voiced == 1` and `voiced == 0`) so `unvoicedMs` and debounce timers advance accurately!

---

## Workstream 4 — Rename `Quantized` -> `Snap to Note` & Make It the Default (`src/core/pl_params.c`, `hosts/dpf/PitchLabDpfUI.cpp`)

1. In `src/core/pl_params.c`:
   - Update `kHarmonyTrackChoices[]` from `{ "Follow Vibrato", "Quantized" }` to **`{ "Follow Vibrato", "Snap to Note" }`** (choice indices `0` and `1` UNCHANGED!).
   - Change `PL_PARAM_HARMONY_TRACK` default (`def`) from `0.0` to **`1.0`** (`"Snap to Note"`), since snapped choir harmonies are the expected default behavior; users who want expressive vibrato following can switch to `"Follow Vibrato"` in 1 click.
   - Update `doc` string for `PL_PARAM_HARMONY_TRACK` accordingly.
2. Update `hosts/dpf/PitchLabDpfUI.cpp` quick-help popover text for `PL_PARAM_HARMONY_TRACK` (`Snap to Note` vs. `Follow Vibrato`).
3. Sync `tests/baseline/params_golden.txt` (`PL_UPDATE_BASELINES=1`), `docs/PARAMETERS.md` (`python3 scripts/gen_parameters_doc.py`), and `tests/params_test.c`.
   - Report the exact 1-line `params_golden.txt` diff explicitly in the final summary!

---

## Step 5 — Verification Gate (Click-Free Audio Test, Debounce Tests, Full Build & Visual Check)

1. **New unit tests in `tests/harmony_test.c`:**
   - **`H6` (Onset Overshoot Rejection):** After a 60 ms unvoiced pause, feed 18 ms of `C#4` (+1 st overshoot) followed by steady `C4` (`dtMs = 5.33 ms` blocks) → assert `lockedMidi` NEVER jumps to `C#4` and locks cleanly to `C4`!
   - **`H7` (Real Note Transition):** From steady `C4`, feed `D4` for 40 ms (`dtMs = 5.33 ms` blocks) → assert `lockedMidi` stays `C4` for `< 28 ms` and cleanly commits `D4` once `>= 28 ms`!
   - **`H8` (Brief Glitch Mid-Note):** From steady `C4`, inject a 15 ms spike to `E4` then back to `C4` → assert `lockedMidi` NEVER leaves `C4`!
2. **New click-free audio continuity test in `tests/dpf_adapter_test.cpp` (`DPF8`):**
   - Run `PL_SRC_HARMONY_SCALE` (`C Major`, `Triad Close`, `WSOLA`, **`Glide = 0 ms`**) on a continuous 48 kHz sine stepping `C4 (261.63 Hz)` → `D4 (293.66 Hz)` → `E4 (329.63 Hz)` (200 ms each):
     - Assert that across the `C4 → D4` and `D4 → E4` transitions, active harmony voices (`0` and `1`) **NEVER drop to `PL_VOICE_PRIMING` or `PL_VOICE_IDLE`** (zero dropouts!).
     - Assert that the output stays finite, non-silent, and has **no hard step click** (measure peak sample-to-sample jump `max |y[n] - y[n-1]|` during the transition window vs steady-state and assert it stays cleanly bounded, e.g. `< 0.15`, and report exact measured peak jump!).
     - Assert 0 RT-Guard violations!
3. **Full Test & Build Gate:**
   - `make dpf` & `make test-dpf` (ASan/UBSan PASS, `DPF1..DPF8`).
   - `cmake --build build-test --parallel` & `ctest --test-dir build-test -R "harmony_test|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure` (all PASS, audio goldens bit-identical!).
   - `make` (JUCE Release build PASS).
4. **Quick Headless Visual Check (DISPLAY `:95`, strictly `< 99` or `> 106` — NEVER `:99..:106`!):**
   - Capture 2 screenshots in `tmp/wp81a_smooth_after/`:
     - `01_piano_continuous_lines.png` — live pitch stepping across scale notes in `Scale` mode showing **continuous, unbroken green harmony curves** (no chopped dashes/gaps!)
     - `02_harmony_tab_snap_default.png` — `Harmony` tab showing `Voice Pitch: Follow Vibrato | Snap to Note` with `Snap to Note` active by default.
   - Cleanly terminate ONLY own PIDs (`PitchLab`, `Xvfb :95`).
5. **Local commit** on `feat/package-wp81a-scale-harmonizer` (no `git push`, nothing from `tmp/`/`build*/`, `third_party/DPF` clean).
