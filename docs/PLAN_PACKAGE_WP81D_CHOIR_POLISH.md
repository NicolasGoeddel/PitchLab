# Implementation Plan — Package WP-81d: Expanded Vocal Ranges, 8 Choir Slots, Center-Bass Stereo Panning & Harmony Spread Enablement

- **Target branch:** Continue directly on `feat/package-wp81c-choir-registers` (from `36f90c6`). Do **not** create a new branch, do **not** push.
- **Goal:** Polish the Choir Arranger based on live testing feedback:
  1. Expand vocal register ranges to real-world choral / a-cappella spans (`Bass G1–D3` through `Soprano C4–F6`, naturally overlapping, with comfortable voice-leading centers).
  2. Expand `Custom Choir` from 4 to **8 configurable voice slots** + add **`Big Choir (8v)`** preset (`2× Bass, 2× Tenor, 2× Alto, 2× Soprano`) with clean unison/octave doubling support for lush stereo choirs and future `WP-82` Humanizing.
  3. Add **Center-Anchored Choir Stereo Panning** in `Scale` / `MIDI Chord` modes: Bass stays centered (`0.0`, or tight `±0.15` for dual bass), while upper voices spread symmetrically L/R scaled by `Stereo Spread` (`MIDI Poly` keeps its exact bit-identical pitch-based pan!).
  4. Enable `Max Voices` and `Stereo Spread` in the UI for `Scale` and `MIDI Chord` modes (fix the `source == 3` UI gate bug).
- **Hard constraints (`AGENTS.md`):**
  - Pure C11 in `src/core/` and `src/dsp/`; zero host/JUCE/DPF includes; zero audio-thread allocations/locks/logs; zero added audio latency.
  - Existing modes `0..3` and audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`) must remain **100 % bit-identical**.
  - Existing parameter IDs and choice indices remain unchanged; append `"Big Choir (8v)"` as choice index `16` on `PL_PARAM_HARMONY_VOICING`, and append `PL_PARAM_HARMONY_SLOT_5..8` at the end of `PL_ParamId` (total `50` parameters).
  - Zero changes to `third_party/DPF/`; nothing from `tmp/`/`build*/` committed.

---

## Workstream 1 — Expanded Vocal Ranges, 8 Choir Slots & Symmetric Choir Pan (`src/core/pl_harmony.{h,c}`)

### 1.1 Updated Vocal Register Ranges (`C4 = MIDI 60`)
Replace the overly narrow `WP-81c` register bounds with real-world overlapping choral/a-cappella spans and musical voice-leading centers:

| `PL_HarmonySlotType` | Range (Notes) | MIDI `[lo, hi]` | Center MIDI |
|---|---|---|---|
| `PL_HSLOT_BASS` | `G1 – D3` | `31 – 50` | `38` (`D2`) |
| `PL_HSLOT_BARITONE` | `E2 – A3` | `40 – 57` | `48` (`C3`) |
| `PL_HSLOT_TENOR` | `A2 – F4` | `45 – 65` | `55` (`G3`) |
| `PL_HSLOT_ALTO` | `F3 – D5` | `53 – 74` | `62` (`D4`) |
| `PL_HSLOT_SOPRANO` | `C4 – F6` | `60 – 89` | `72` (`C5`) |

- Note on `Bass` (`31..50`): covers every single one of the 12 pitch classes at least once cleanly below `D3` (so Bass NEVER has to jump an octave up!).
- Note on `Soprano` (`60..89`, center `72 = C5`): voice-leading naturally stays in the sweet choral range around `C5`, while allowing full soprano height up to `F6` when needed!

### 1.2 8 Choir Slots & `Big Choir (8v)` Preset (`src/core/pl_harmony.{h,c}`)
1. Define `#define PL_HARMONY_MAX_CUSTOM_SLOTS 8`.
2. Append `PL_HVOICE_BIG_CHOIR_8V = 16` (`"Big Choir (8v)"`) to `PL_HarmonyVoicing` (indices `0..15` UNCHANGED!):
   - Slots: `[Bass, Bass, Tenor, Tenor, Alto, Alto, Soprano, Soprano]` (8 voices, capped cleanly to `maxVoices`).
3. Expand `PL_HarmonyConfig.customSlots` from `[4]` to `[PL_HARMONY_MAX_CUSTOM_SLOTS]` (`8`).
4. **Clean doubling for 6–8 voice choirs:**
   - When multiple slots share the same register (e.g. `2× Bass` or `2× Soprano` in `Big Choir (8v)`):
     - For `Bass` slots: pick `bassPc` (or `rootPc`) in `[31..50]` (`G1..D3`) — a second `Bass` slot may either double the exact bass note (preferred for tight unison stereo foundation when `bassPc` is low, ready for `WP-82` Humanize!) or take an octave if clearly inside `[31..50]`. Specifically: **allow clean unison doubling on the 2nd Bass slot** (same bass note, opposite ±0.15 pan) so the low end stays tight and punchy!
     - For upper register slots (`Tenor`, `Alto`, `Soprano`): keep preferring distinct chord tones inside the register first (`+20` pitch-class duplicate penalty, `+40` exact-note penalty instead of `+200` so when a 3-note triad has 6 upper voices, the remaining voices cleanly double chord tones inside their comfortable register around `centerMidi` instead of getting pushed to extreme octaves!).

### 1.3 Center-Anchored Choir Panning (`PL_HarmonyResult.pan[]`)
1. Add `float pan[PL_MAX_VOICES];` (`-1.0f .. +1.0f`, unscaled by `Stereo Spread`) to `PL_HarmonyResult`.
2. Compute `out->pan[0..nVoices-1]` deterministically at the end of `pl_harmony_resolve_ex()`:
   - **Bass voices (`role[v] == PL_HROLE_BASS`):**
     - If `nBass == 1`: `pan = 0.0f` (dead center!).
     - If `nBass >= 2`: spread tightly around center across `[-0.15f .. +0.15f]` (for 2 basses: `-0.15f, +0.15f`).
   - **Non-Bass voices (`nUpper` voices, processed in slot order):**
     - If `nUpper == 1`: `pan = 0.0f`.
     - If `nUpper` is **even** (`2, 4, 6, ...`): form `P = nUpper / 2` symmetric L/R pairs `(0, 1), (2, 3), ...`; pair `p` (`0..P-1`) gets width `w = (P == 1) ? 1.0f : (0.45f + 0.55f * (float)p / (float)(P - 1))`, with first member `-w` (left) and second member `+w` (right)!
       *(Check `Big Choir (8v)`: Bass `(-0.15, +0.15)`, Tenors `(-0.45, +0.45)`, Altos `(-0.725, +0.725)`, Sopranos `(-1.0, +1.0)` — textbook studio choir staging!)*
     - If `nUpper` is **odd** (`3, 5, 7, ...`): assign the highest solo upper voice (or middle voice) `0.0f` (center), and pair the remaining `nUpper - 1` voices symmetrically `(-w, +w)` across `[0.55f .. 1.0f]`!
       *(Check `SATB Choir` 4v: Bass `0.0`, Tenor `-0.90`, Alto `+0.90`, Soprano `0.0` — perfectly balanced stereo image!)*
   - Note: `out->pan[v]` is unit-range `[-1, +1]`; `PL_PolyEngine` multiplies it by `Stereo Spread` (`0..1`)!

---

## Workstream 2 — Wire Choir Panning into `PL_PolyEngine` / `PL_PolySwap` / `PL_Instance`

1. In `src/dsp/pl_poly_engine.{h,c}`:
   - Add `int harmonyPanActive;` and `float harmonyPan[PL_MAX_VOICES];` to `struct PL_PolyEngine` (initialized to `0`).
   - Add:
     ```c
     void pl_poly_engine_set_harmony_pans(PL_PolyEngine* eng, int nVoices,
                                          const float* pans);
     void pl_poly_engine_clear_harmony_pans(PL_PolyEngine* eng);
     ```
     (and thin forwarders `pl_poly_swap_set_harmony_pans` / `pl_poly_swap_clear_harmony_pans` in `pl_poly_swap.{h,c}`).
   - In `refresh_pans()` (`src/dsp/pl_poly_engine.c:419-459`):
     - If `eng->harmonyPanActive != 0`: for each sounding voice `v`, set `pos = eng->harmonyPan[v] * PL_ATOMIC_LOAD_RLX(&eng->spread);` (clamped to `[-1.0f, 1.0f]`) and call `pl_voice_pool_set_pan_position(eng->pool, v, pos);`.
     - Else (`eng->harmonyPanActive == 0`): execute the **exact existing pitch-based pan code unchanged** (100 % bit-identical for `MIDI Poly` and all audio goldens!).
2. In `src/core/pl_instance.c`:
   - Inside `harmonyScaleMode` and `harmonyChordMode`: pass `customSlots[0..7]` from `PL_PARAM_HARMONY_SLOT_1..8`, and call `pl_poly_swap_set_harmony_pans(s->polySwap, nApply, s->lastHarmony.pan);`.
   - On leaving harmony modes (`!harmonyAnyMode && s->harmonyHeld`) and on `harmonyReset`: call `pl_poly_swap_clear_harmony_pans(s->polySwap);`.

---

## Workstream 3 — Parameters (`harmonySlot5..8` + `Big Choir (8v)`), Contract & JUCE Sync

1. In `src/core/pl_params.{h,c}` (total **`50`** parameters):
   - Append `"Big Choir (8v)"` (index `16`) to `kHarmonyVoicingChoices[]` (`max = 16.0`, `nChoices = 17`).
   - Append `PL_PARAM_HARMONY_SLOT_5` .. `PL_PARAM_HARMONY_SLOT_8` at the end of `PL_ParamId` before `PL_PARAM_COUNT`:
     - IDs `"harmonySlot5"`..`"harmonySlot8"`, labels `"Voice 5"`..`"Voice 8"`, `PL_PARAM_CHOICE` (`0..8`, same `kHarmonySlotChoices[]`), default `0.0` (`"Off"`), automatable `1`, target `PL_TARGET_POLY_ENGINE`, group `"Harmony"`, clean English `doc`.
2. Update `src/gui/PluginEditor.{h,cpp}` to bind `harmonySlot5..8` (keeping `ui_param_coverage` and JUCE Release build 100 % green!).
3. Regenerate `tests/baseline/params_golden.txt` (`PL_UPDATE_BASELINES=1`), `docs/PARAMETERS.md` (`gen_parameters_doc.py`), update `tests/params_test.c` (`50`) and `tests/dpf_adapter_test.cpp` (`50`).

---

## Workstream 4 — DPF UI: Enable `Max Voices` & `Stereo Spread` in Harmony Modes + 8-Slot `Custom Choir` (`hosts/dpf/PitchLabDpfUI.cpp`)

1. **Enable `Max Voices` & `Stereo Spread` in `Scale` and `MIDI Chord` (`PitchLabDpfUI.cpp`):**
   - In `paramEnabled()`:
     ```cpp
     case PL_PARAM_MAX_VOICES:
     case PL_PARAM_SPREAD:
         return isOneOf(source, 3, 4) || source == 5; /* MIDI Poly, Scale, MIDI Chord */
     ```
   - In `paramContextHint()`: update to `"Only in MIDI Poly / Scale / MIDI Chord"`.
   - Update `Stereo Spread` `?` quick-help popover to explain both behaviors: `"In MIDI Poly, low notes pan left and high notes right. In Scale / MIDI Chord modes, bass stays centered while upper choir voices spread symmetrically left and right."`.
2. **`Harmony` Deck Tab Right Card (`VOICING & FEEL`) — 8-Slot Compact `Custom Choir` Grid:**
   - When `Voicing == Custom Choir`:
     - Render all 8 slots (`PL_PARAM_HARMONY_SLOT_1..8`) in a super-compact **2×4 grid** (`V1..V4` on line 1, `V5..V8` on line 2, each combo `22 px` tall with `3 px` vertical gap → `47 px` total height for all 8 slots!), followed cleanly by `Pitch Snap`, `Pitch Pull`, and `Avoid Lead`!
     - Ensure **ZERO scrollbar** at `1140x800` in BOTH `SATB Choir` / `Big Choir (8v)` AND `Custom Choir` (adjust `deckPreferred` slightly by `~10–14 px` ONLY if needed so all 6 tabs remain 100 % scrollbar-free at `1140x800`!).
   - Also update `Voice 1..8` `?` popovers and Help modal cards with the updated vocal ranges (`Bass G1–D3`, `Baritone E2–A3`, `Tenor A2–F4`, `Alto F3–D5`, `Soprano C4–F6`), and remember to include `PL_PARAM_HARMONY_SLOT_5..8` in `kHarmonyIds[]` in `drawHelpModal()`.
   - Hint when `Voicing == Big Choir (8v)` and `Max Voices < 8`: show a tiny muted hint in the live role line (e.g. `"(4/8 active — raise Max Voices in Voices & Mix)"`) so the user immediately sees why only `Max Voices` slots are sounding!

---

## Step 5 — Verification Gate (Unit Tests, Sanitizer, Audio Regression & Headless Screenshots)

1. **Unit tests in `tests/harmony_test.c`:**
   - Update `H9..H12` range bounds to the new spans (`Bass 31..50`, `Tenor 45..65`, `Alto 53..74`, `Soprano 60..89`).
   - Add **`H14` (`Big Choir (8v)`, 8 Custom Slots & Center-Bass Panning):**
     - `Big Choir (8v)` with `maxVoices = 8` on `C Major`: outputs `8` voices (`2` Bass in `31..50`, `2` Tenor in `45..65`, `2` Alto in `53..74`, `2` Soprano in `60..89`); Bass pans stay within `[-0.16, +0.16]`, upper voices pair symmetrically (`|sum(pan)| < 1e-4`, outer Sopranos at `±1.0`).
     - `SATB Choir` (4 voices): Bass pan is `0.0`, Tenor/Alto pan symmetrically (`-0.90 / +0.90`), Soprano `0.0`.
     - `Custom Choir` with 6 active slots (`slot1..6` on, `slot7..8` off): outputs `6` voices cleanly.
2. **DPF Integration test (`DPF10` in `tests/dpf_adapter_test.cpp`):**
   - Verify `SATB Choir` with `Stereo Spread = 100 %`: solo Bass voice (or `Octave Bass` / `Bass` custom slot alone) outputs **identical L and R** (`|rmsL - rmsR| < 1e-4`, dead center!), while `Triad Close` / `SATB` upper voices spread symmetrically in stereo; `Big Choir (8v)` with `Max Voices = 8` runs finite, non-silent, **0 RT-Guard violations**!
3. **Full Build & Test Gate:**
   - `make dpf`, `make test-dpf` (ASan/UBSan PASS, `DPF1..DPF10`).
   - `cmake --build build-test --parallel` & `ctest --test-dir build-test -R "harmony_test|chord_detect|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure` (all PASS; audio goldens bit-identical!).
   - `make` (JUCE Release PASS).
4. **Safe Headless Screenshots (`Xvfb :95` + `vglrun -d egl`, strictly `< 99` or `> 106` — NEVER `:99..:106`!)** in `tmp/wp81d_after/`:
   - `01_harmony_custom_8slots.png` (`Custom Choir` 2×4 8-slot grid at `1140x800`, ZERO scrollbar!)
   - `02_harmony_big_choir.png` (`Big Choir (8v)` at `1140x800`, ZERO scrollbar!)
   - `03_voices_spread_enabled.png` (`Voices & Mix` tab with `Pitch Mode = MIDI Chord` proving `Max Voices` & `Stereo Spread` are **enabled**, ZERO scrollbar!)
   - `04_formant_no_scrollbar.png` (`Formant & Beatbox` at `1140x800`, ZERO scrollbar!)
   - Terminate ONLY own PIDs (`PitchLab`, `Xvfb :95`).
5. **Local Commit** on `feat/package-wp81c-choir-registers` (no `git push`, nothing from `tmp/`/`build*/`, `third_party/DPF` clean, explicitly report `params_golden.txt` diff).
