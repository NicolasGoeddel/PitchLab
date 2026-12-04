# Plan WP-92: Wet-Bus Choir Tone (Shelf-EQ) & Glide-Fix / Polyphonic Portamento

**Branch:** `feat/package-wp92-choir-tone-and-poly-portamento` (branch off `main`)
**Dependencies:** WP-24/26 (`pl_mix`), WP-20/21 (`pl_params`), WP-48/49 (`pl_voice_pool`), WP-70/71 (`hosts/dpf`)
**Scope:** Two cohesive, well-isolated improvements in one package:
- **Part A — Wet-Bus Tone-Shaping („Choir Tone“):** Two lightweight RBJ 2nd-order shelving biquads (`Choir Bass` Low-Shelf @ 150 Hz, `Choir Air` High-Shelf @ 3500 Hz, `−12..+12 dB`, default `0.0 dB`) on the Wet bus in `pl_mix` before the Dry/Wet mix (0 samples extra latency, dry lead untouched, bit-identical bypass at `0.0 dB`).
- **Part B — Glide-Fix & Polyphonic Portamento (`MIDI_POLY` & `MIDI_MONO`):** Fix the root cause of `glideMs` having no audible effect in `MIDI_POLY` (every `IDLE` voice snapped its DSP factor straight to the new target note in `pl_voice_pool_note_on_vel`), and add nearest-note polyphonic portamento with `Portamento` mode (`Off` [default] / `Legato` / `Always`).

---

## 0. Audit Findings (Root Causes & Constraints)

1. **Why `glideMs` has no audible effect in `MIDI_POLY`:**
   - In `src/dsp/pl_voice_pool.c:1207-1238`, `pl_voice_pool_note_on_vel()` assigns every new note to an `IDLE` voice and calls `voice_reset_dsp_state(pool, vo, factor)` or `voice_reset_all_factors(vo, factor)`. Starting a voice directly at its target `factor` leaves 0 semitones to glide, so `glideMs` (default 80 ms) has no effect in `MIDI_POLY`.
   - In `MIDI_MONO`, `pl_voice_pool_takeover_note_vel()` glides on overlapping legato notes, but once a voice finishes releasing (`IDLE`), detached notes snap straight to the new target.
   - All four motors (`sparta_pitchShift`, `pl_wsola`, `pl_psola`/`pl_psync`, `pl_multires`) already implement `reset_factor(startFactor)` + `set_glide_ms(ms)` + per-block target smoothing.
2. **Why `Portamento = Off` MUST be the default (0):**
   - `PL_PARAM_GLIDE_MS` defaults to `80.0 ms` (`src/core/pl_params.c:179`).
   - Existing golden tests (`offline_render`, `instance_render`) run `MIDI_POLY` at default settings; keeping `PL_PARAM_PORTAMENTO_MODE` default `0 = Off` guarantees **100 % bit-identical audio goldens** and avoids unintended chord slides when users load PitchLab with default `Glide = 80 ms`.
3. **Why `Choir Bass` / `Choir Air` at `0.0 dB` MUST bypass the biquads:**
   - Bypassing when `|curDb| < 1e-4f && |targetDb| < 1e-4f` guarantees **100 % bit-identical audio goldens** at defaults and zero wasted CPU when neutral.

---

## 1. Strict Guardrails

- **Pure C11 in `src/core/` and `src/dsp/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero allocations, zero locks, zero logging in `pl_mix_*`, `pl_voice_pool_*`, `pl_poly_engine_*`, and `pl_instance_process`.
- **No `-march=native`, no `-ffast-math`.**
- **Parameter contract:** Append the 3 new parameters strictly at the END of `PL_ParamId` (right before `PL_PARAM_COUNT`) — NEVER reorder or rename existing IDs or choice indices!
  1. `PL_PARAM_CHOIR_BASS_DB` (`"choirBassDb"`, `"Choir Bass"`, Float, `-12.0..+12.0`, default `0.0`, step `0.1`, automatable, unit `"dB"`, target `PL_TARGET_POLY_ENGINE`, group `"Mix"`)
  2. `PL_PARAM_CHOIR_AIR_DB` (`"choirAirDb"`, `"Choir Air"`, Float, `-12.0..+12.0`, default `0.0`, step `0.1`, automatable, unit `"dB"`, target `PL_TARGET_POLY_ENGINE`, group `"Mix"`)
  3. `PL_PARAM_PORTAMENTO_MODE` (`"portamentoMode"`, `"Portamento"`, Choice `{"Off", "Legato", "Always"}`, `0..2`, default `0`, step `1`, automatable = `0`, target `PL_TARGET_POLY_ENGINE`, group `"Pitch"`)
- **Regenerate `docs/PARAMETERS.md` via `scripts/gen_parameters_doc.py` and update `tests/baseline/params_golden.txt`** (expected and required for the 3 new parameters; report the exact diff).
- **Audio goldens (`tests/baseline/offline_render.txt`, `instance_render.txt`, `ab_null`) MUST stay 100 % untouched (`git diff` empty for those files)!**
- **Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.**
- **Commit locally on `feat/package-wp92-choir-tone-and-poly-portamento`; do NOT `git push`.**

---

## 2. Part A — Wet-Bus Tone-Shaping („Choir Tone“)

### 2.1 DSP Implementation in `src/dsp/pl_mix.{h,c}`
- Add fixed corner frequency constants in `pl_mix.h`:
  - `PL_MIX_CHOIR_BASS_HZ (150.0f)`
  - `PL_MIX_CHOIR_AIR_HZ  (3500.0f)`
  - `PL_MIX_CHOIR_MIN_DB  (-12.0f)`
  - `PL_MIX_CHOIR_MAX_DB  ( 12.0f)`
- Add public setters/getters in `pl_mix.h`:
  - `void  pl_mix_set_choir_bass_db(PL_Mix* m, float db);`
  - `float pl_mix_get_choir_bass_db(const PL_Mix* m);`
  - `void  pl_mix_set_choir_air_db(PL_Mix* m, float db);`
  - `float pl_mix_get_choir_air_db(const PL_Mix* m);`
- Internal biquad state in `struct PL_Mix` (preallocated inline, zero `malloc`):
  - Two RBJ 2nd-order shelves (`S = 1.0`, Butterworth slope) in `double` precision Transposed Direct Form II (`b0, b1, b2, a1, a2` + `z1[PL_MIX_MAX_CH]`, `z2[PL_MIX_MAX_CH]`).
  - Smooth `bassCurDb` / `airCurDb` toward `bassTargetDb` / `airTargetDb` once per `pl_mix_process_block()` (or per `pl_mix_tick()` if driven sample-by-sample) using a ~15 ms one-pole smoother, snapping to `targetDb` when `|diff| < 1e-3f`. Only recompute RBJ coefficients when `curDb` actually changes.
  - **Bypass invariant:** When `fabsf(bassCurDb) < 1e-4f`, skip the low-shelf filter completely and keep its `z1/z2` zeroed (same for high-shelf). Thus default `0.0 dB` executes zero filter arithmetic and is **100 % bit-identical** to pre-WP-92.
  - Apply low-shelf then high-shelf to `wet` inside `pl_mix_mix_ch()` right after `wet = mix_sanitize(wet);` and BEFORE `x = dry * (1.0f - w) + wet * g * w;`.
  - Sanitize filter states against NaN/Inf/denormals; clear `z1/z2` and snap `curDb = targetDb` in `pl_mix_reset()` and `pl_mix_prepare()`.
  - Clamp corner frequency `< 0.45 * sr` for safety at low sample rates.

### 2.2 Wiring Through Engine, Swap, Instance, and Host UIs
- `pl_poly_engine.{h,c}`: add `pl_poly_engine_set_choir_bass_db` / `pl_poly_engine_set_choir_air_db` (store on `eng`, forward to `eng->mix` in setter and in `pl_poly_engine_prepare()`).
- `pl_poly_swap.{h,c}`: add `pl_poly_swap_set_choir_bass_db` / `pl_poly_swap_set_choir_air_db` (store + forward to active/pending engine so reconfig/swap preserves values).
- `pl_instance.c`: handle `PL_PARAM_CHOIR_BASS_DB` and `PL_PARAM_CHOIR_AIR_DB` in `apply_parameter` + `RESYNC` list.
- `hosts/dpf/PitchLabDpfUI.cpp`:
  - Add help texts in the tooltip switch (`Choir Bass`: low-shelf at 150 Hz on wet choir bus; `Choir Air`: high-shelf at 3.5 kHz on wet choir bus; `Portamento`: poly/mono glide mode).
  - Place `Choir Bass` (`%+.1f dB`) and `Choir Air` (`%+.1f dB`) sliders in the `Voices & Mix` tab right below `Stereo Spread` / `Dry/Wet` (and include in the tab's parameter list).
  - Verify `PitchLabDpfPlugin.cpp` parameter count comment/handling (uses `PL_PARAM_COUNT` dynamically).
- `hosts/juce/` (if JUCE targets exist): check `applyParameter` / `PluginEditor` / `ui_param_coverage` switch statements (`-Wswitch` without `default:`) and wire the 3 new parameters so JUCE builds and `ui_param_coverage` stay 100 % green!

---

## 3. Part B — Glide-Fix & Polyphonic Portamento

### 3.1 Portamento Modes (`src/dsp/pl_voice_pool.h`)
```c
#define PL_PORTAMENTO_OFF    ( 0 ) /* Default: classic behavior, MIDI_POLY snaps new notes */
#define PL_PORTAMENTO_LEGATO ( 1 ) /* Nearest-note glide from held or recently released (<= 150 ms) notes */
#define PL_PORTAMENTO_ALWAYS ( 2 ) /* Nearest-note glide from last played note/chord even after pauses */
```
Add `void pl_voice_pool_set_portamento_mode(PL_VoicePool* pool, int mode);` and `int pl_voice_pool_get_portamento_mode(const PL_VoicePool* pool);`, mirrored through `pl_poly_engine`, `pl_poly_swap`, and `pl_instance`.

### 3.2 Nearest-Note Matching & Voice Launch (`src/dsp/pl_voice_pool.{h,c}`)
1. **Per-voice `startFactor`:**
   - Add `float startFactor;` and `float pendingStartFactor;` to `PL_Voice` (only used when priming/stealing transitions to `ACTIVE`, so a voice doesn't finish half its glide while muted during `PL_VOICE_PRIMING`!).
   - When `vo->state == PL_VOICE_PRIMING` finishes priming (`primeRemaining <= 0`), ensure the DSP engine factor starts at `vo->startFactor` (`voice_reset_all_factors(vo, vo->startFactor)`) while `vo->factor` holds the final target -> smooth glide begins cleanly right as the attack fade opens!
   - When `vo->state == PL_VOICE_STEALING` finishes fade-out and activates `pendingNote`, initialize DSP factor to `vo->pendingStartFactor` while `vo->factor = vo->pendingFactor`.
2. **Recent-Note History in `PL_VoicePool` (zero allocation, fixed size `PL_MAX_VOICES`):**
   - Track recently active/released notes:
     ```c
     typedef struct {
         int   valid;
         int   note;
         float factor;
         float ageMs;     /* 0 while held/active; increments after note-off */
         int   consumed;  /* prevents two chord notes from stealing the same source in one chord */
     } PL_RecentNote;
     ```
   - Advance `ageMs` in `pl_voice_pool_tick_recent(pool, dtMs)` (called once per block in `pl_poly_engine_process()`).
   - When a voice receives `note_off` (or transitions `ACTIVE -> RELEASING`): record `{valid=1, note=vo->note, factor=current_smoothed_factor(vo), ageMs=0.0f, consumed=0}` into the history table (replacing any existing entry for the same `note`, or the oldest entry if full).
   - Also reset `consumed = 0` on all entries whenever a fresh chord cluster starts (i.e. if `chordClusterAgeMs > 40.0f` since the previous `note_on`), so a new chord `C-E-G -> F-A-C` matches 1-to-1 (`C->C`, `E->F`, `G->A`), and the NEXT chord `F-A-C -> G-B-D` cleanly matches again!
3. **Helper `pool_find_portamento_start_factor(PL_VoicePool* pool, int newNote, float targetFactor)`:**
   - If `pool->portamentoMode == PL_PORTAMENTO_OFF || pool->glideMs <= 0.0f`: return `targetFactor` (bit-identical to today!).
   - Gather candidates:
     - Active voices (`state == PL_VOICE_ACTIVE || state == PL_VOICE_PRIMING`) with `vo->note != newNote`: use `vo->note` and current smoothed factor (fall back to `vo->factor`).
     - Recent released notes:
       - In `PL_PORTAMENTO_LEGATO`: include entries with `valid && ageMs <= 150.0f`.
       - In `PL_PORTAMENTO_ALWAYS`: include all `valid` entries regardless of `ageMs`.
   - Pick the candidate with minimum `abs(candNote - newNote)` (preferring unconsumed candidates first; tie-break by smallest `ageMs`, then lowest index for determinism).
   - If a candidate is found: mark it `consumed = 1` (if from recent table; or track a `usedActiveMask` bitmask for active voices within the 40-ms chord cluster!) and return its factor.
   - If NO candidate qualifies (e.g. cold start, or `Legato` after `> 150 ms` pause with no held notes): return `targetFactor` (clean non-gliding attack).
   - **Important:** When `newNote == candNote` (distance 0, e.g. `C` held/repeated in `C-E-G -> F-A-C`), `startFactor == targetFactor`, so `C` stays rock-steady while `E -> F` and `G -> A` glide!
4. **Apply in `pl_voice_pool_note_on_vel()` and `pl_voice_pool_takeover_note_vel()`:**
   - In `pl_voice_pool_note_on_vel()`: compute `startFactor = pool_find_portamento_start_factor(pool, note, factor)`. Reset DSP engine to `startFactor`, set `vo->startFactor = startFactor`, `vo->factor = factor`.
   - In `pl_voice_pool_takeover_note_vel()` (`MIDI_MONO`):
     - Overlapping legato (`ACTIVE`/`PRIMING`/`RELEASING` voice already exists): keep existing smooth takeover (when `glideMs > 0`, DSP glides from current factor to `factor`).
     - Detached `IDLE` voice: if `portamentoMode == PL_PORTAMENTO_ALWAYS && glideMs > 0.0f`, call `pool_find_portamento_start_factor` so detached mono notes also glide from the last played note!
   - Clear recent-note history in `pl_voice_pool_reset()` and `pl_voice_pool_all_off()`? Wait: do NOT clear recent history on `all_off` (or only mark active notes released into history), DO clear it in `pl_voice_pool_reset()` so deterministic resets are spotless!
5. **Audit `FREE` / `Input 2` / `MIDI_POLY` `attackSnap`:**
   - Verify in `pl_poly_engine.c:1576` that `eng->attackSnap` only fires on vocal silence-to-voiced onset (`!detVoiced -> detVoiced`), NOT on steady voiced singing while playing MIDI chords — and confirm that `FREE` mode pitch-offset changes glide smoothly with `glideMs > 0` across Vocoder, WSOLA, PSOLA, and Multi-Res.
6. **UI (`hosts/dpf/PitchLabDpfUI.cpp`):**
   - Place the `Portamento` choice (`Off / Legato / Always`) right next to `Glide` in the `Voices & Mix` tab (and update the top-bar Pitch/Voices summary if appropriate).

---

## 4. Verification & Acceptance Gates

### 4.1 Unit Tests
1. **`tests/mix_test.c` (or new checks M8–M11):**
   - **M8 (Neutral bit-identity):** `choirBassDb = 0.0`, `choirAirDb = 0.0` is **100 % bit-identical** to untouched `PL_Mix`.
   - **M9 (Low-Shelf @ 150 Hz):** `+6 dB` boosts a 60 Hz sine by `+5.5..+6.5 dB` and leaves 4 kHz within `±0.3 dB`; `-6 dB` attenuates 60 Hz by `-5.5..-6.5 dB`.
   - **M10 (High-Shelf @ 3500 Hz):** `-6 dB` attenuates a 10 kHz sine by `-5.5..-6.5 dB` and leaves 150 Hz within `±0.3 dB`; `+6 dB` boosts 10 kHz by `+5.5..+6.5 dB`.
   - **M11 (Wet-only + 0 latency + smoothing + NaN/RT guard):** Dry signal at `dryWet = 0 %` is bit-identical even with `Choir Bass = +12 dB, Choir Air = -12 dB`; impulse latency unchanged (0 samples added); parameter jump `-12 -> +12 dB` produces no NaN/Inf/blowup; 0 RT-guard violations.
2. **`tests/poly_portamento_test.c` (new test target in `tests/CMakeLists.txt` + `ctest` label `core`, or added to existing `voice_pool_test.c`):**
   - **PP1 (`Off` bit-identity):** With `PL_PORTAMENTO_OFF`, `MIDI_POLY` note-on starts immediately at `targetFactor` (0 glide).
   - **PP2 (`Legato` chord transition `C-E-G -> F-A-C`):** Release `C4-E4-G4` (60, 64, 67), wait 30 ms (`<= 150 ms`), trigger `C4-F4-A4` (60, 65, 69) with `glideMs = 80 ms`:
     - Verify `C4` starts at `C4` (0 st shift), `F4` starts at `E4` and glides monotonically upward to `F4`, `A4` starts at `G4` and glides monotonically upward to `A4` across Vocoder and WSOLA!
   - **PP3 (`Legato` timeout vs `Always`):** Release `C4`, wait `300 ms` (`> 150 ms`), trigger `G4`:
     - In `Legato`: starts immediately at `G4` (no slide after pause).
     - In `Always`: starts at `C4` and glides smoothly upward to `G4` (both in `MIDI_POLY` and `MIDI_MONO`).
   - **PP4 (`FREE` glide audit):** Verify changing `Pitch Offset` in `FREE` mode glides smoothly with `glideMs = 80 ms` vs instant with `glideMs = 0 ms`.
   - **PP5 (RT-guard + Determinism):** 0 allocations/locks under `PL_RT_GUARD`, byte-identical across two runs.

### 4.2 Contract, Build & Regression Gate
- Run `scripts/gen_parameters_doc.py` -> `parameters_doc_up_to_date` and `params_contract` PASS (after updating `tests/baseline/params_golden.txt` for the 3 new parameters).
- Core tests: `mix`, `voice_pool` / `poly_portamento`, `ab_null`, `offline_render`, `instance_render`, `router`, `factor_source`, `harmony`, `load_profile`, `overload`.
- Verify **`git diff -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **completely empty**!
- Build `make dpf` (Release) + run `dpf_adapter`, `dpf_viz`. If JUCE is configured, check `ui_param_coverage` / JUCE compile cleanly.
- ASan + UBSan on `pl_mix_test` and the portamento/voice_pool test binary (0 errors, 0 leaks, 0 RT-guard violations).
- Update `docs/STATUS.md` and `ROADMAP.md` (`WP-92` → `✅️`, mark both §6 entries done). Commit locally on `feat/package-wp92-choir-tone-and-poly-portamento` (no `git push`).
