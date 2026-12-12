# Plan WP-100c: Continuous `Portamento` Slider (`Off · Overlap 0 ms · 1..500 ms · Always`) & Legato Bugfixes

**Branch:** `feat/package-wp100-unison-doubling-and-voice-fill` (commit on top of WP-100b `bdfc271`)
**User-Approved Design Decisions:**
1. **Replace the 3-choice `Portamento` (`Off / Legato / Always`) with a single continuous integer slider (`PL_PARAM_INT`, `-1 .. 501`, step `1`, Default `-1`):**
   - **`-1`**: **`Off`** (Default — never glides, 100 % bit-identical to all existing audio goldens!)
   - **`0`**: **`Overlap (0 ms)`** (strict legato: glides ONLY while a previous key is still held down; `0 ms` gap tolerance)
   - **`1 .. 500`**: **`Legato (X ms)`** (gap tolerance in ms between `Note-Off` and `Note-On` in `MIDI Poly` / `MIDI Mono`, and vocal/chord pause tolerance in `Scale` / `MIDI Chord`; quadratic UI slider curve so `0..125 ms` uses the first half of the slider!)
   - **`501`**: **`Always`** (right stop: glides even after arbitrarily long pauses)
   - Zero new parameters (`82` unchanged!), zero extra UI space.
2. **Fix Same-Chord Sibling Gliding (`src/dsp/pl_voice_pool.c`):**
   - Voices born `< 40 ms` ago (`vo->activeAgeMs < PL_PORTAMENTO_CLUSTER_MS`) are siblings of the same chord strike, NOT a previous held note. Skipping them in `pool_find_portamento_start_factor()` eliminates the bug where pressing a 3- or 4-note chord after a long pause in `Legato` still glided notes 2..N out of note 1!
3. **Fix `MIDI Chord` Absence Gap (`src/core/pl_harmony.{h,c}`, `src/core/pl_instance.c`):**
   - When `MIDI Chord` (with `Chord Hold = Off`) has no active chord for longer than the configured `Portamento` legato window (`> portamentoMode ms`), reset Legato (`snapAfterPause = 1`) just like a vocal pause.
4. **Preset Migration (`hosts/dpf/DpfPresets.cpp`, `schemaVersion 1 -> 2`):**
   - Old `schemaVersion < 2` JSON presets migrate `"portamentoMode"` losslessly: `0 -> -1` (`Off`), `1 -> 150` (`Legato 150 ms`), `2 -> 501` (`Always`).
   - Update the 5 factory presets from `1.0` to `150.0`.
5. **Explicit Parameter-Contract Notice (User-Approved):**
   - `tests/baseline/params_golden.txt` changes **ONLY line 62 (`portamentoMode`)** from `choice 0 2 0 1 0 POLY_ENGINE Off, Legato, Always` to `int -1 501 -1 1 1 POLY_ENGINE` (Wait: keep `automatable = 0` or `1`? Keep `automatable = 0` unchanged to match `is_automatable()` in `params_test.c` and keep diff minimal — or `1`? Changing Portamento gap tolerance requires zero rebuild, zero alloc; keeping `automatable = 1` or `0` is fine — let's keep `automatable = 0` to stay 100 % consistent with WP-92 and minimize test churn!).
   - All audio baselines (`offline_render.txt`, `instance_render.txt`, `ab_null`, `latency_matrix.txt`, and `router_test.c` R3 hashes) MUST remain **100 % bit-identical (0 bytes diff)**!

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/`, `src/midi/` MUST be pure C11 (zero C++, zero JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O.
- **CRITICAL NEGATIVE-INT ROUNDING GUARD:** Because `PL_PORTAMENTO_OFF == -1`, NEVER convert float → int with `(int)(val + 0.5f)` (which truncates `-0.5f` toward zero to `0` = `Overlap`!). ALWAYS use `(int)floorf(val + 0.5f)` (in C) or `static_cast<int>(std::lround(val))` (in C++)!
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/` or `third_party/`.
- **Xvfb:** NEVER use displays `:99..:106`. Use `:95`.
- No `git push`.

---

## 1. Constants & Parameter Descriptor (`src/dsp/pl_voice_pool.h`, `src/core/pl_params.c`)

### 1.1 `src/dsp/pl_voice_pool.h`
Update the Portamento constants (lines 62–79):
```c
/** WP-92 / WP-100c: Portamento-Parameter (`portamentoMode`, Ganzzahl -1..501):
 *   -1       = Off (Default: neue Noten snappen sofort, bit-identischer Bestand)
 *    0       = Overlap (0 ms Lücke: gleitet nur bei echt überlappenden Tasten)
 *    1..500  = Legato-Lückentoleranz in ms (Note-Off -> Note-On bzw. Pause)
 *   501      = Always (gleitet auch nach beliebig langen Pausen) */
#define PL_PORTAMENTO_OFF         ( -1 )
#define PL_PORTAMENTO_OVERLAP     ( 0 )
#define PL_PORTAMENTO_LEGATO_MAX  ( 500 )
#define PL_PORTAMENTO_ALWAYS      ( 501 )

/** Standard-Legato-Fenster (150 ms) — zugleich Komfort-Alias für Presets/Tests. */
#define PL_PORTAMENTO_LEGATO      ( 150 )
#define PL_PORTAMENTO_LEGATO_MS   ( 150.0f )

/** Akkord-Anschlag-Cluster (40 ms): Töne innerhalb dieses Fensters gelten als
 *  Geschwister desselben Akkords (keine Portamento-Quelle füreinander). */
#define PL_PORTAMENTO_CLUSTER_MS  ( 40.0f )
```

### 1.2 `src/core/pl_params.c`
1. Remove the now-unused `kPortamentoChoices[]` table.
2. Update `[PL_PARAM_PORTAMENTO_MODE]` (`line 527`, index `58`):
   - `id = "portamentoMode"`, `label = "Portamento"`, `type = PL_PARAM_INT`
   - `min = -1.0`, `max = 501.0`, `def = -1.0`, `step = 1.0`, `automatable = 0`
   - `choices = NULL`, `nChoices = 0`, `unit = "ms"`, `uiGroup = "Pitch"`
   - `doc = "Portamento gap tolerance across MIDI Mono, MIDI Poly, Scale and MIDI Chord: -1 = Off (always snap), 0 = Overlap (0 ms gap, overlapping keys only), 1..500 ms = Legato gap/pause window, 501 = Always (glide after any pause)."`
3. Also update `[PL_PARAM_GLIDE_MS]` `doc` string briefly so it accurately reflects WP-100b (Portamento / Offset glide; in `Target Note`/`Relative`, live vocal pitch tracking locks immediately instead of dragging behind `Glide`).
4. Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py` and update line 62 of `tests/baseline/params_golden.txt` (verify diff shows ONLY line 62 changing!).

---

## 2. Voice Pool, Poly Engine & Swap Layer (`src/dsp/pl_voice_pool.{h,c}`, `pl_poly_engine.c`, `pl_poly_swap.c`)

### 2.1 Per-Voice Age Tracking (`src/dsp/pl_voice_pool.{h,c}`)
1. Add two plain float fields to `PL_Voice` in `src/dsp/pl_voice_pool.h`:
   ```c
   /* WP-100c: Alter der aktiven Stimme (ms seit Note-On/Steal-Uebernahme) fuer
    * den Akkord-Geschwister-Schutz (< 40 ms = gleicher Akkord, keine
    * Portamento-Quelle), sowie Zeit seit Eintritt in PL_VOICE_RELEASING (ms)
    * fuer exakte Overlap-/Kurz-Luecken-Pruefung bei MIDI-Mono-Takeover. */
   float  activeAgeMs;
   float  releaseAgeMs;
   ```
   Initialize both to `0.0f` in `create()`, `reset()`, `pool_assign_slot()` (IDLE start), `pl_voice_pool_note_on_vel()` (IDLE start), `pl_voice_pool_tick()` (`STEALING -> ACTIVE` completion & `-> IDLE` cleanup).
   When a voice transitions into `PL_VOICE_RELEASING` (in `note_off` / `all_off` / `release_slot`), set `vo->releaseAgeMs = 0.0f;`.
2. In `pl_voice_pool_tick_recent(PL_VoicePool* pool, float dtMs)`:
   Advance `vo->activeAgeMs` for `ACTIVE`/`PRIMING` voices and `vo->releaseAgeMs` for `RELEASING` voices (clamped to `1.0e6f`), zero alloc, O(16).

### 2.2 Portamento Lookup & Legato Rules (`src/dsp/pl_voice_pool.c`)
1. **`pl_voice_pool_set_portamento_mode()`** (and mirrors in `pl_poly_engine.c` + `pl_poly_swap.c`):
   - Clamp to `[PL_PORTAMENTO_OFF, PL_PORTAMENTO_ALWAYS]` (`-1 .. 501`).
   - **CRITICAL:** Fix default initializers in `pl_poly_engine_create()` (`eng->portamentoMode = PL_PORTAMENTO_OFF;`, was `0`!) and `pl_poly_swap_create()` (`atomic_init(&s->portamentoMode, PL_PORTAMENTO_OFF);`, was `0`!) and `pl_voice_pool_create()` (`pool->portamentoMode = PL_PORTAMENTO_OFF;`).
2. **`pool_find_portamento_start_factor()` (`src/dsp/pl_voice_pool.c:1347-1441`):**
   - `if (mode < 0 || pool->glideMs <= 0.0f) return targetFactor;`
   - **Loop `(1)` — Held/active voices (`ACTIVE` / `PRIMING`):**
     - Keep `if (vo->isClone) continue;`
     - **Add same-chord sibling guard:**
       ```c
       /* WP-100c: Stimmen aus demselben Akkord-Anschlag (< 40 ms alt) sind
        * Geschwister, keine vorher gehaltenen Portamento-Quellen. */
       if (vo->activeAgeMs < PL_PORTAMENTO_CLUSTER_MS)
           continue;
       ```
   - **Loop `(2)` — Recently released notes (`pool->recent[]`):**
     - **Skip completely when `mode == PL_PORTAMENTO_OVERLAP` (`0`):** strict overlap means NO released notes can trigger a glide!
     - When `mode > 0 && mode < PL_PORTAMENTO_ALWAYS`:
       ```c
       if (rn->ageMs > (float)mode)
           continue;
       ```
     - When `mode >= PL_PORTAMENTO_ALWAYS` (`501`): accept all valid `recent[]` entries regardless of `ageMs`!
3. **`pl_voice_pool_takeover_note_vel()` & `pl_voice_pool_takeover_unison_vel()` (`MIDI Mono`):**
   - Remember: `vo` may be `ACTIVE`/`PRIMING` (true overlap!) OR `RELEASING` (recently released within the 20-ms fade-out!).
   - Helper condition `int allowPortamento`:
     - If `pool->portamentoMode < 0`: `0` (`Off`).
     - Else if `pool->portamentoMode >= PL_PORTAMENTO_ALWAYS`: `1` (`Always`).
     - Else if `wasReleasing`: `1` ONLY if `pool->portamentoMode > 0 && oldReleaseAgeMs <= (float)pool->portamentoMode` (so `Overlap (0 ms)` NEVER glides from a released key, and `1..19 ms` respects the exact ms window!).
     - Else (`ACTIVE` / `PRIMING`, true overlap): `1`!
   - Also check `note_on_vel` & `note_on_unison`: guard `pool_recent_new_cluster(pool)` with `if (pool->portamentoMode >= 0)` (instead of `!= 0`, since `PL_PORTAMENTO_OFF` is now `-1`).
   - Also on `takeover` (when a mono voice switches from `oldNote` to `note` in-place): keep `vo->activeAgeMs` untouched (or `>= PL_PORTAMENTO_CLUSTER_MS`) because it's a continuing mono voice, not a fresh chord sibling.

---

## 3. Harmony & `MIDI Chord` Pause Handling (`src/core/pl_harmony.{h,c}`, `src/core/pl_instance.c`)

### 3.1 `src/core/pl_harmony.{h,c}`
1. Add `float chordGapMs;` to `PL_HarmonyState` (cleared to `0.0f` in `pl_harmony_init()` / `pl_harmony_reset()`).
2. Add pure-C11 helper declaration in `src/core/pl_harmony.h` & implementation in `src/core/pl_harmony.c`:
   ```c
   /* WP-100c: Im MIDI-Chord-Modus aufrufen, solange kein gueltiger Akkord
    * anliegt. Zaehlt die Akkord-Pause wie eine Stimmpause fuer Legato. */
   void pl_harmony_notify_chord_gap(PL_HarmonyState* st, float dtMs,
                                    int portamentoMode);
   ```
   Implementation:
   - Advance `st->chordGapMs += dtMs;` (clamped at `10000.0f`).
   - If `portamentoMode >= 0 && portamentoMode < PL_PORTAMENTO_ALWAYS && st->chordGapMs > (float)portamentoMode`: set `st->snapAfterPause = 1;`.
3. Update `src/core/pl_harmony.c`:
   - In `apply_live_factors()` (`line 925`):
     `const int doSnap = (cfg->portamentoMode < 0) || !(cfg->glideMs > 0.0f) || (snapNow != 0);`
   - In `pl_harmony_resolve_ex()` (`lines 1055-1078`):
     - When `voiced == 0`: advance `st->unvoicedMs += dtMs` (clamp at `10000.0f`). Check against live `cfg->portamentoMode`:
       - If `cfg->portamentoMode >= 0 && cfg->portamentoMode < PL_PORTAMENTO_ALWAYS && st->unvoicedMs > (float)cfg->portamentoMode`: set `st->snapAfterPause = 1;`.
       - Notice: at `0 ms` (`Overlap`), ANY unvoiced block (`unvoicedMs > 0.0f`) triggers `snapAfterPause = 1`!
     - When `voiced != 0`:
       - Reset `st->chordGapMs = 0.0f;` (a valid chord/scale frame is running).
       - Evaluate `snapNow`:
         ```c
         if (cfg->portamentoMode < 0) {
             snapNow = 1;
             st->snapAfterPause = 0;
         } else if (cfg->portamentoMode >= PL_PORTAMENTO_ALWAYS) {
             snapNow = 0;
             st->snapAfterPause = 0;
         } else {
             /* 0..500 ms Legato window: also check current unvoicedMs in case
              * the user tightened the slider during the pause. */
             if (st->unvoicedMs > (float)cfg->portamentoMode)
                 st->snapAfterPause = 1;
             snapNow = (st->snapAfterPause != 0) ? 1 : 0;
         }
         ```
   - In `pl_harmony_resolve_grid_dt()` & `pl_harmony_resolve_chord_dt()` (`line 1245`):
     Set `cfg.portamentoMode = PL_PORTAMENTO_OFF;` (`-1`, NOT `0`!).

### 3.2 `src/core/pl_instance.c`
1. **Fix negative rounding everywhere `PL_PARAM_PORTAMENTO_MODE` is read:**
   - `apply_parameter_from_params()` (`line 688`):
     `pl_poly_swap_set_portamento_mode(s->polySwap, (int)floorf(value + 0.5f));`
   - `harmonyChordMode` (`line 2966`) & `harmonyScaleMode` (`line 3126`):
     `hcfg.portamentoMode = (int)floorf(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);`
2. **In `harmonyChordMode` `else` branch (`line 3016`, no valid chord held):**
   - Call `pl_harmony_notify_chord_gap(&s->harmonyState, dtMs, (int)floorf(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f));`!
   - Wait: when `s->harmonyHeld` clears on chord release, `s->harmonyState` is NOT reset (good — so `Always` and short `Legato` gaps retain `smoothTargetMidi[]` and glide into the next chord!), while `pl_harmony_notify_chord_gap()` sets `snapAfterPause = 1` once the chord-off gap exceeds `portamentoMode` ms!

---

## 4. DPF UI, Preset Migration & JUCE Parity

### 4.1 DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`)
1. **`DeckVoices` (`line 3858`, left card `##vmA` `"Pitch Control & Glide"`):**
   - Replace `drawParamControl(PL_PARAM_PORTAMENTO_MODE, t.emerald, cw)` with `drawLabeledSlider("Portamento", PL_PARAM_PORTAMENTO_MODE, t.emerald, cw)`!
2. **Non-linear quadratic slider curve in `drawLabeledSlider()` (`PL_PARAM_PORTAMENTO_MODE`):**
   - Follow the exact same clean pattern used for `PL_PARAM_GLIDE_MS` and `PL_PARAM_HUMANIZE_FORMANT_SPREAD`!
   - Value → normalized `t in [0, 1]`:
     - `v <= -1` → `t = 0.0f`
     - `v >= 501` → `t = 1.0f`
     - `0 <= v <= 500` → `t = 0.02f + 0.96f * std::sqrt(static_cast<float>(v) / 500.0f)`
   - Normalized `t` → integer value `[-1..501]`:
     - `t <= 0.015f` → `-1` (`Off`)
     - `t >= 0.985f` → `501` (`Always`)
     - else: `u = clampf((t - 0.02f) / 0.96f, 0.0f, 1.0f)`, `v = clampi(static_cast<int>(std::lround(500.0f * u * u)), 0, 500)`.
   - **Double-click reset:** resets to `-1` (`Off`), the descriptor default.
   - **Text formatting (`formatParamValue(PL_PARAM_PORTAMENTO_MODE)`):**
     - `v <= -1` → `"Off"`
     - `v == 0` → `"Overlap (0 ms)"`
     - `1 <= v <= 500` → `"Legato %d ms"` (e.g. `"Legato 150 ms"`)
     - `v >= 501` → `"Always"`
   - **Tooltip (`paramTooltip(PL_PARAM_PORTAMENTO_MODE)`):** clear musician explanation of `Off` / `Overlap (0 ms)` / `Legato 1..500 ms` / `Always`.
   - **Negative rounding safety:** everywhere `values[PL_PARAM_PORTAMENTO_MODE]` is rounded in `PitchLabDpfUI.cpp`, use `static_cast<int>(std::lround(v))`.

### 4.2 Preset Migration (`hosts/dpf/DpfPresets.cpp`)
1. Bump `schemaVersion` written in `DpfPresets.cpp` (`line 556`) from `1` to `2`.
2. When loading a preset JSON (`parsePresetJson` / `loadFromFile`):
   - Read `schemaVersion` (default `1` if missing).
   - If `schemaVersion < 2` and `"portamentoMode"` was present in the JSON `params` object:
     - Map legacy Choice value to new integer scale:
       - `val < 0.5` (`0` = Off) → `-1.0`
       - `val < 1.5` (`1` = Legato) → `150.0`
       - `else` (`2` = Always) → `501.0`
   - If `"portamentoMode"` was absent: stays at descriptor default (`-1.0` = Off).
3. Update all 5 factory presets in `DpfPresets.cpp` (lines `743, 767, 784, 812, 836`) from `1.0` to `150.0`.

### 4.3 JUCE Binding & Host Display (`src/gui/PluginEditor.{h,cpp}`, `src/PluginProcessor.cpp`)
1. `src/gui/PluginEditor.{h,cpp}`: replace `portamentoBox` (`ComboBox` + `ComboAttachment`) with `portamentoSlider` (`Slider` + `SliderAttachment`) bound to `"portamentoMode"` so `ui_param_coverage.py` passes **82/82** and JUCE Release builds cleanly.
2. `src/PluginProcessor.cpp` (`makeIntAttributes`): format `"portamentoMode"` nicely (`-1` → `"Off"`, `0` → `"Overlap (0 ms)"`, `1..500` → `"X ms"`, `501` → `"Always"`).

---

## 5. Verification Plan & New Tests

### 5.1 New / Updated Tests
1. **`tests/poly_portamento_test.c` — add `PP12`, `PP13`, `PP14`:**
   - **`PP12` (Same-Chord Sibling Fix after Pause in Legato & Always):**
     - Wait `300 ms` after releasing an old chord (or start cold), then press a 3-note chord `C3 (48), E3 (52), G3 (55)` staggered by `0 ms / 10 ms / 20 ms` with `Portamento = 150 ms` (`Legato`) and `Glide = 500 ms` (both `Unison = Off` and `Unison = 3x`!):
     - Verify **ALL 3 notes** (`48, 52, 55`) start dead-on their exact target factors on frame 1 (ZERO self-glide of `E3`/`G3` out of `C3`!).
     - Also verify held bass + legato top note: hold `C3` for `200 ms` (`>= 40 ms`), THEN press `E3` → `E3` DOES glide cleanly from `C3`!
   - **`PP13` (Continuous Legato Window `Off / Overlap 0 ms / 50 ms / 300 ms / Always`):**
     - Test gaps of `0 ms` (true overlap), `30 ms`, `100 ms`, `400 ms`:
       - `Off (-1)`: NEVER glides (even on `0 ms` overlap).
       - `Overlap (0)`: glides on `0 ms` overlap, snaps (NO glide!) on `30 ms` gap (in both `MIDI Poly` and `MIDI Mono`!).
       - `50 ms`: glides on `30 ms` gap, snaps on `100 ms` gap.
       - `300 ms`: glides on `100 ms` gap, snaps on `400 ms` gap.
       - `Always (501)`: glides even on `400 ms` gap!
   - **`PP14` (`MIDI Chord` Absence Gap):**
     - Via `PL_Instance` in `MIDI Chord` (`Chord Hold = Off`, `Portamento = 100 ms`, `Glide = 500 ms`): play `C major`, lift keys for `250 ms` while continuing to sing (`voiced == 1`), play `F major` → verify `F major` snaps cleanly without gliding from `C major`; repeat with `30 ms` chord gap → verify smooth glide; repeat with `Always (501)` + `250 ms` gap → verify smooth glide!
2. **Update existing tests for new `-1..501` scale:**
   - `tests/params_test.c`: update `portamentoMode` checks from `CHOICE (0..2)` to `INT (-1..501, def -1)`.
   - `tests/harmony_test.c`: replace hardcoded `0 / 1 / 2` literals for `portamentoMode` with `PL_PORTAMENTO_OFF / PL_PORTAMENTO_LEGATO / PL_PORTAMENTO_ALWAYS` (and verify custom `50 ms` gap!).
   - `tests/dpf_presets_test.cpp`: add explicit `schemaVersion = 1` migration test verifying legacy `0 -> -1`, `1 -> 150`, `2 -> 501` AND `schemaVersion = 2` roundtrip (`-1`, `0`, `75`, `501`)!
   - `tests/dpf_adapter_test.cpp`: verify `portamentoMode` int metadata (`-1..501`, default `-1`).

### 5.2 Mandatory Build, Sanitizer & UI Verification Gates
1. **Core Release build (0 warnings):**
   ```bash
   cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF
   cmake --build build-core --parallel
   ctest --test-dir build-core --output-on-failure -R "^(poly_portamento|voice_unison|harmony_test|mono_play|fixed_stack|unified_mode|free_mode|formant_humanize|humanize_test|staccato_dynamics|detector_sync|router|state|params_descriptor|params_contract|parameters_doc_up_to_date|offline_render|instance_render|overload)$"
   ```
2. **Baselines & Coverage:**
   - `git diff bdfc271 -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` MUST be **empty (0 bytes)**!
   - `git diff bdfc271 -- tests/baseline/params_golden.txt` MUST show **ONLY line 62 (`portamentoMode`)** changing!
   - `python3 tests/ui_param_coverage.py` → **82/82 PASS**.
3. **DPF + JUCE + Sanitizers:**
   - `make dpf` + `make test-dpf` + `dpf_adapter` / `dpf_presets` / `dpf_viz` **3/3 PASS**.
   - `make` (JUCE Release VST3/LV2/Standalone) builds cleanly.
   - ASan/UBSan (`-O1`, `PL_RT_CHECK=OFF`) & TSan (`-O1`, `PL_RT_CHECK=OFF`) on `poly_portamento`, `voice_unison`, `harmony_test`, `unified_mode`, `dpf_adapter` → **0 errors / 0 leaks / 0 data races**.
4. **Visual UI Verification (Xvfb `:95` — NEVER `:99..:106`):**
   Capture screenshots to `tmp/wp100c_ui/` at `1140×800` and `760×640` showing the new `Portamento` slider in `Voices & Mix` displaying `Off`, `Overlap (0 ms)`, `Legato 150 ms`, and `Always` with zero clipping or text overlap.
5. Commit cleanly on `feat/package-wp100-unison-doubling-and-voice-fill` (include `docs/PLAN_WP100C_CONTINUOUS_PORTAMENTO_AND_LEGATO_FIX.md` in the commit; do NOT merge to `main`, do NOT update `docs/STATUS.md`/`ROADMAP.md`/`OPEN_TOPICS.md`, do NOT `git push`).
