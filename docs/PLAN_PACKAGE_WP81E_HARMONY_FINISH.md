# Implementation Plan — Package WP-81e: Zero-Spike Target Glide, Scale Implied Triads, Choir Motion (0–100 %) & -3..+4 Octave Range

- **Target branch:** Continue directly on `feat/package-wp81c-choir-registers` (from `0701651`). Do **not** create a new branch, do **not** push.
- **Goal:** Resolve the remaining musical & DSP edge cases discovered in live testing so `WP-81` is completely studio-ready for merge to `main`:
  1. Restore full **`-3..+4` octaves (`0.125f .. 16.0f`)** internal pitch-factor range in `pl_harmony.c` (matching `PL_FACTOR_MIN`/`PL_FACTOR_MAX`), keeping `Pitch Offset` unchanged at `-24..+24`.
  2. **Eliminate pitch spikes on melody note changes:** Separate target-note debounce from live `inputMidiF` pitch-factor computation, and apply the `>= 22 ms` legato glide to **`smoothTargetMidi[v]`** instead of lagging `vo->factor` in `PL_PolyEngine`.
  3. **Fix `Scale`-mode register voicings (`D3 + E3 + C#4 + D4` freeze bug):** In `Scale` mode, register voicings derive a consonant **3-note diatonic triad** from the sung note (`I, ii, iii, IV, V, vi`, using `V` on the 7th leading-tone degree) so the choir is always consonant and moves harmonically with the melody.
  4. Add an automatable **`Choir Motion` (`0..100 %`, default `50 %`)** parameter so users can smoothly dial between static pad-like chords (`0 %`) and dynamic upper-voice movement following the melody within each vocal register (`100 %`), while keeping `Bass` anchored in `G1–D3`.
- **Hard constraints (`AGENTS.md`):**
  - Pure C11 in `src/core/` and `src/dsp/`; zero host/JUCE/DPF includes; zero audio-thread allocations/locks/logs; zero added audio latency.
  - Existing modes `0..3` and audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`) must remain **100 % bit-identical**.
  - Append `PL_PARAM_HARMONY_MOTION` strictly at the end of `PL_ParamId` (total `51` parameters); keep all existing IDs, ranges, and choice indices unchanged.
  - Zero changes to `third_party/DPF/`; nothing from `tmp/`/`build*/` committed.

---

## Workstream 1 — Restore Internal `-3..+4` Octave Pitch Factor Range (`src/core/pl_harmony.c`)

1. In `src/core/pl_harmony.c` (lines ~802–803), replace the overly tight `0.25f .. 4.0f` clamp with **`0.125f .. 16.0f`** (`-3 .. +4` octaves, matching `PL_FACTOR_MIN` / `PL_FACTOR_MAX` in `src/midi/pl_factor_resolver.h`).
2. Clamp register candidate MIDI notes to `[lockedMidi - 36, lockedMidi + 48]` (`-3 .. +4` octaves around the singer) so voices never exceed the real engine range (`0.125 .. 16.0`) and high Sopranos (`C6` over `C3`, `+36 st = 8.0x`) no longer hit a `4.0x` wall!
3. Keep `PL_PARAM_PITCH_SEMITONES` (`Pitch Offset`) unchanged at `-24..+24` (symmetrical around `0`, zero preset impact).
4. Verify in `src/dsp/pl_poly_engine.c` (`poly_apply_offset_and_clamp_ex`) that `PL_FACTOR_MIN` (`0.125f`) and `PL_FACTOR_MAX` (`16.0f`) are already respected (no extra clamp down to `4.0f`).

---

## Workstream 2 — Zero-Spike Target-Note Legato Glide & Live Factor Computation (`src/core/pl_harmony.{h,c}`, `src/core/pl_instance.c`)

### Root Cause of the Upward Pitch Spikes
Previously:
1. During the 28-ms debounce window, `pl_harmony_resolve_ex()` returned early without recomputing `out->factor[v]` against the new live `inputMidiF` — freezing `factor` for 28 ms so `f0_new * factor_old` spiked by the full melody step!
2. `pl_instance.c` forced `effGlideMs = max(userGlideMs, 22 ms)` on **`vo->factor`** inside `PL_PolyEngine` — causing another 22 ms of factor lag whenever the singer moved, even when the choir's target note (`C5`) did NOT change!

### Exact Fix (Spike-Free + Click-Free Simultaneously!)
1. Add `float smoothTargetMidi[PL_MAX_VOICES];` (initialized to `-1.0f` in `pl_harmony_init`/`reset`) and `float glideMs;` to `PL_HarmonyConfig`.
2. **Debounce ONLY `st->lockedMidi` and `out->targetMidi[]` (NEVER freeze `out->factor[]` while `voiced == 1`!):**
   - Keep the exact 28-ms / 24-ms debounce logic for committing `st->lockedMidi` and re-running chord/scale target assignment (`out->targetMidi[]`, `out->role[]`, `out->pan[]`).
   - Even on blocks where debounce is still counting (so `out->targetMidi[]` has NOT changed yet), **ALWAYS fall through to Step 3–4 below when `voiced == 1` and `out->nVoices > 0`** so `out->factor[]` tracks live `inputMidiF` on every single block!
3. **Apply the `>= 22 ms` legato glide to `st->smoothTargetMidi[v]` (the choir voice's TARGET PITCH, NOT its ratio!):**
   - `const float effTargetGlideMs = (cfg->glideMs > 22.0f) ? cfg->glideMs : 22.0f;`
   - For each active voice `v = 0 .. out->nVoices - 1`:
     - If `st->smoothTargetMidi[v] < 0.0f` (cold start / newly active slot) OR `dtMs <= 0.0f`:
       `st->smoothTargetMidi[v] = (float)out->targetMidi[v];`
     - Else:
       ```c
       const float a = 1.0f - expf(-dtMs / effTargetGlideMs);
       st->smoothTargetMidi[v] += ((float)out->targetMidi[v] - st->smoothTargetMidi[v]) * a;
       ```
   - Reset `st->smoothTargetMidi[v] = -1.0f` for inactive slots `v >= out->nVoices`.
4. **Compute `out->factor[v]` against LIVE `inputMidiF` on every voiced block:**
   - Compute `dev` relative to `st->lockedMidi` (clamped cleanly to `[-1.0f, +1.0f]` — note: when `inputMidiF` has moved far away during debounce before `lockedMidi` updates, clamp `dev` to `[-0.5f, +0.5f]` or keep `keptDev = 0` when `snapPct >= 99.5 %` so `Snap = 100 %` has **strictly ZERO spike** regardless of how far `inputMidiF` jumps!).
   - Formula:
     ```c
     const float semitoneShift = (st->smoothTargetMidi[v] - inputMidiF) + keptDev;
     out->factor[v] = clampf(powf(2.0f, semitoneShift / 12.0f), 0.125f, 16.0f);
     ```
5. **In `src/core/pl_instance.c` (inside `harmonyScaleMode` and `harmonyChordMode`):**
   - Pass `cfg.glideMs = bget(s, PL_PARAM_GLIDE_MS);` into `pl_harmony_resolve_ex()`.
   - Set `pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);` while in harmony modes (since `smoothTargetMidi[]` now performs the exact click-free `max(Glide, 22 ms)` legato glide on target pitches, while `vo->factor` must follow live `inputMidiF` instantaneously without lagging!).
   - On leaving harmony modes, continue restoring `pl_poly_swap_set_glide_ms(s->polySwap, bget(s, PL_PARAM_GLIDE_MS));` so modes `0..3` stay 100 % bit-identical!

---

## Workstream 3 — `Scale`-Mode Implied Diatonic Triad for Register Voicings (`src/core/pl_harmony.c`)

When `cfg->isChordGrid == 0` (`Scale` mode) AND a choir register voicing (`PL_HVOICE_SATB_CHOIR` .. `PL_HVOICE_BIG_CHOIR_8V`, i.e. any voicing with `Bass`/`Baritone`/`Tenor`/`Alto`/`Soprano` slots) is active:
1. Snap `st->lockedMidi` to the nearest pitch inside `cfg->gridMask` (`int d0 = snap_to_mask(st->lockedMidi, cfg->gridMask);`).
2. Step diatonically inside `cfg->gridMask` to get `d2 = step_degree(d0, cfg->gridMask, +1, 2)` and `d4 = step_degree(d0, cfg->gridMask, +1, 4)`.
3. **Leading-tone / diminished guard (musicality!):**
   - If `(d2 - d0) == 3 && (d4 - d0) == 6` (diminished triad, e.g. `C#dim` on the 7th degree of `D Major`), substitute the **Dominant triad (`V`)** containing `d0`:
     `d0 = step_degree(d0, cfg->gridMask, -1, 2);` (e.g. `A`), `d2 = step_degree(d0, cfg->gridMask, +1, 2);` (`C#`), `d4 = step_degree(d0, cfg->gridMask, +1, 4);` (`E`).
4. Build the consonant 3-note triad mask:
   ```c
   uint16_t triadMask = (uint16_t)(PL_HB(wrap_pc(d0)) | PL_HB(wrap_pc(d2)) | PL_HB(wrap_pc(d4)));
   int triadRootPc = wrap_pc(d0);
   ```
   and pass `(triadMask, triadRootPc, triadRootPc)` to the register voice allocator (while keeping `out->activeMask = cfg->gridMask` so the Piano-Roll still highlights the full scale!).
- **Result in `D Major` + `Gospel SATB`:** Singing `D3` produces strictly `{D, F#, A}` (never `E3` or `C#4`!); singing `D3 → G3 → A3` moves the entire choir smoothly through **D Major → G Major → A Major**!

---

## Workstream 4 — Automatable `Choir Motion` (`0..100 %`) Parameter & UI

1. **Parameter (`src/core/pl_params.{h,c}` — total `51` parameters):**
   - Append `PL_PARAM_HARMONY_MOTION` at the end of `PL_ParamId` before `PL_PARAM_COUNT`:
     - `id = "harmonyMotion"`, `label = "Choir Motion"`, `type = PL_PARAM_FLOAT`, `min = 0.0`, `max = 100.0`, `def = 50.0`, `step = 1.0`, `automatable = 1`, `unit = "%"`, `target = PL_TARGET_POLY_ENGINE`, `group = "Harmony"`, concise Studio-English `doc`.
2. **Algorithm in `src/core/pl_harmony.c` (`float motionPct` on `PL_HarmonyConfig`):**
   - Let `m = clampf(cfg->motionPct * 0.01f, 0.0f, 1.0f)`.
   - **`Bass` slots (`PL_HSLOT_BASS`)** ignore `motionPct` and ALWAYS stay anchored in `G1..D3` (`31..50`)!
   - **Upper register slots (`Baritone`, `Tenor`, `Alto`, `Soprano`):**
     - Define natural relative melody offset per register so stacked voices stay open when following the lead:
       - `Baritone`: `-5 st`, `Tenor`: `0 st`, `Alto`: `+4 st`, `Soprano`: `+9 st`
     - Compute `melodyTarget = clampf((float)st->lockedMidi + regRelBias, (float)lo, (float)hi);`.
     - Compute `desiredCenter = (1.0f - m) * (float)regCenter + m * melodyTarget;`.
     - Score candidate `c` inside `[lo, hi]` (intersected with `[lockedMidi - 36, lockedMidi + 48]`):
       - Voice-leading stickiness weight: `wStick = 2.0f * (1.0f - 0.85f * m)` (`2.0` at `0 %`, `1.15` at `50 %`, `0.30` at `100 %`).
       - Melody/center attraction weight: `wCenter = 0.25f + 2.25f * m` (`0.25` at `0 %`, `1.375` at `50 %`, `2.50` at `100 %`).
       - Base score = `wStick * |c - prevMidi| + wCenter * |c - desiredCenter|` + existing anti-collision / `Avoid Lead` / anti-crossing terms.
     - Behavior:
       - **`0 %` (`Static Pad`):** Voices stay ultra-calm on their first chord tones (classic Imogen-Heap pad).
       - **`50 %` (Default):** Balanced choir — holds steady on small melody ornaments, moves smoothly to higher/lower chord inversions when the singer shifts register.
       - **`100 %` (`Dynamic Follow`):** Upper choir voices actively climb and descend through chord tones with the melody while staying strictly inside their vocal ranges and keeping `Bass` anchored deep in `G1–D3`!
3. **DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`), JUCE & Contract Sync:**
   - Add `Choir Motion` slider (`PL_PARAM_HARMONY_MOTION`, fmt `"%.0f %%"`) in the `Harmony` tab right card (`VOICING & FEEL`) — enabled whenever a choir register voicing (`>= 10`) is selected (or always editable with clear rich `?` popover).
   - Keep **ZERO scrollbars** at `1140x800` across ALL 6 Deck tabs (including `Custom Choir` with the 2×4 8-slot grid + `Pitch Snap` + `Pitch Pull` + `Choir Motion` + `Avoid Lead`: e.g. place `Pitch Snap` & `Pitch Pull` cleanly or put `Avoid Lead` compactly beside `Choir Motion` / adjust `deckPreferred` by ~16 px if needed, verified via screenshot!).
   - Bind `harmonyMotion` in JUCE `src/gui/PluginEditor.{h,cpp}`, sync `tests/baseline/params_golden.txt` (`51`), `docs/PARAMETERS.md`, `tests/params_test.c` (`51`), `tests/dpf_adapter_test.cpp` (`51`).

---

## Step 5 — Verification Gate (New Regression Tests, Full Build & Safe Headless Screenshots)

1. **New unit tests in `tests/harmony_test.c`:**
   - **`H15` (`Scale`-Mode Implied Triad):** `D Major` + `Gospel SATB` on `D3` → ALL 4 voices belong to `{D, F#, A}` (zero `E` or `C#`!), then stepping to `G3` moves the choir into `{G, B, D}`!
   - **`H16` (Zero-Spike Factor Tracking During Melody Step):** Hold `C Major` chord (`SATB Choir`, `snapPct = 100 %`, `motionPct = 0 %`), jump `inputMidiF` abruptly from `60.0 (C4)` to `64.0 (E4)` across `5.33 ms` blocks → assert on **block 1** (mid-debounce!) AND after debounce that `inputMidiF + 12 * log2(factor[v])` stays within `< 0.05` semitones of the held choir note (ZERO +4-semitone spike!).
   - **`H17` (`-3..+4` Octave Internal Range):** Singing `C3 (48)` with `Soprano` target `C6 (84)` yields `factor ≈ 8.0f` (NOT clamped to `4.0f`!), and low Bass down to `G1` stays within `[0.125f, 16.0f]`.
   - **`H18` (`Choir Motion` 0 % vs 100 %):** Over held `C Major` chord, step singer from `C3` to `C5`: at `motionPct = 0 %`, `Tenor`/`Alto` hold their initial notes; at `motionPct = 100 %`, `Tenor`/`Alto`/`Soprano` climb to higher chord tones within their ranges while `Bass` remains anchored in `G1–D3`!
2. **DPF Integration test (`tests/dpf_adapter_test.cpp`):**
   - Update parameter count to `51` and verify in `DPF9`/`DPF10` that jumping the vocal input frequency (`C4 → E4`) over a held `MIDI Chord` (`SATB Choir`, `Glide = 0 ms`, `Pitch Snap = 100 %`, `Choir Motion = 0 %`) produces **zero pitch spike** in `ui.voiceFactor[]` (`|f0 * voiceFactor[v] - targetHz| < 2 %` immediately on the new pitch!) AND smooth click-free chord changes (`0` RT-Guard violations!).
3. **Full Build & Test Gate:**
   - `make dpf`, `make test-dpf` (ASan/UBSan PASS, `DPF1..DPF10`).
   - `cmake --build build-test --parallel` & `ctest --test-dir build-test -R "harmony_test|chord_detect|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure` (all PASS; audio goldens bit-identical!).
   - `make` (JUCE Release PASS).
4. **Safe Headless Screenshots (`Xvfb :95` + `vglrun -d egl`, strictly `< 99` or `> 106` — NEVER `:99..:106`!)** in `tmp/wp81e_after/`:
   - `01_harmony_satb_motion_1140.png` (`Harmony` tab with `Choir Motion` slider, ZERO scrollbar!)
   - `02_harmony_custom_8slots_motion.png` (`Custom Choir` 2×4 8-slot grid + `Choir Motion`, ZERO scrollbar!)
   - `03_scale_d_major_gospel.png` (`Scale` + `D Major` + `Gospel SATB` showing clean `{D, F#, A}` roles, no `E3`/`C#4`!)
   - Terminate ONLY own PIDs (`PitchLab`, `Xvfb :95`).
5. **Local Commit** on `feat/package-wp81c-choir-registers` (no `git push`, nothing from `tmp/`/`build*/`, `third_party/DPF` clean, explicitly report `params_golden.txt` diff).
