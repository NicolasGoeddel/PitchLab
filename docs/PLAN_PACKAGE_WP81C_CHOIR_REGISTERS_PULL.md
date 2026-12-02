# Implementation Plan — Package WP-81c: Choir Vocal Registers (SATB), Voice-Leading, Pitch Snap/Pull & Deck Scrollbar Fix

- **Target branch:** Create new branch `feat/package-wp81c-choir-registers` from `main` (`7b3c23c`). Do **not** push.
- **Goal:** Upgrade the Harmonizer (`Scale` and `MIDI Chord` modes) from purely melody-relative intervals to a true **Choir Arranger** with fixed vocal registers (`Bass`, `Baritone`, `Tenor`, `Alto`, `Soprano`, plus `Follow` roles), ensemble presets (`SATB Choir`, `3 Tenors`, `3 Altos`, `Gospel SATB`, `Bass + Close`, `Custom Choir`), 4 user-configurable voice slots, minimum-motion Voice-Leading, `Avoid Lead`, continuous `Pitch Snap` (`0..100 %`) + slow `Pitch Pull` intonation gravity (`Off / 0.2..4.0 s`), and remove the unintended scrollbars in `Formant & Beatbox` and `Voices & Mix`.
- **Out of scope (deferred by user):** Per-voice `Choir Color` formant warping (will be its own small follow-up package).
- **Hard constraints (`AGENTS.md`):**
  - Pure C11 in `src/core/` and `src/dsp/`; zero host/JUCE/DPF includes; zero audio-thread allocations/locks/logs; zero added audio latency.
  - **Existing parameter IDs and choice indices remain compatible:**
    - `PL_PARAM_HARMONY_VOICING` keeps indices `0..9` unchanged and appends `10..15`.
    - `PL_PARAM_HARMONY_TRACK` keeps ID `"harmonyTrack"` and its exact position, converting from 2-step `CHOICE (0..1, def 1)` to continuous `FLOAT (0..100 %, def 100.0, label "Pitch Snap")` (normalized `0.0` = Follow Vibrato, `1.0` = 100 % Snap to Note — seamless mapping!).
    - Append the 6 new parameters (`harmonyPullSec`, `harmonyAvoidLead`, `harmonySlot1`..`harmonySlot4`) strictly at the end of `PL_ParamId` before `PL_PARAM_COUNT` (total `46` parameters).
  - **Existing modes `0..3` and audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`)** must remain **100 % bit-identical**.
  - **Zero changes** to `third_party/DPF/`; nothing from `tmp/`/`build*/` committed.

---

## Workstream 1 — Vocal Registers, Voice-Leading, `Avoid Lead` & `Pitch Snap / Pull` (`src/core/pl_harmony.{h,c}`)

### 1.1 New Enums & Voicing Presets (`src/core/pl_harmony.h`)
1. Append 6 choir voicings to `PL_HarmonyVoicing` (indices `0..9` UNCHANGED!):
   - `10`: `PL_HVOICE_SATB_CHOIR` (`"SATB Choir"`) — `[Bass, Tenor, Alto, Soprano]`
   - `11`: `PL_HVOICE_THREE_TENORS` (`"3 Tenors"`) — `[Tenor, Tenor, Tenor]`
   - `12`: `PL_HVOICE_THREE_ALTOS` (`"3 Altos"`) — `[Alto, Alto, Alto]`
   - `13`: `PL_HVOICE_GOSPEL_SATB` (`"Gospel SATB"`) — `[Bass, Baritone, Alto, Soprano]`
   - `14`: `PL_HVOICE_BASS_CLOSE` (`"Bass + Close"`) — `[Bass, Follow -3rd, Follow +3rd]` (hybrid: anchored Bass stays in `E2–C3` even when melody goes high!)
   - `15`: `PL_HVOICE_CUSTOM_CHOIR` (`"Custom Choir"`) — reads the 4 configured `PL_HarmonySlotType` slots (`harmonySlot1..4`)
2. Define `PL_HarmonySlotType` (9 choices for `harmonySlot1..4`):
   - `0`: `PL_HSLOT_OFF` (`"Off"`)
   - `1`: `PL_HSLOT_BASS` (`"Bass"`, range `E2..C3` = MIDI `40..48`, center `44`)
   - `2`: `PL_HSLOT_BARITONE` (`"Baritone"`, range `A2..F3` = MIDI `45..53`, center `49`)
   - `3`: `PL_HSLOT_TENOR` (`"Tenor"`, range `C3..A3` = MIDI `48..57`, center `52`)
   - `4`: `PL_HSLOT_ALTO` (`"Alto"`, range `G3..E4` = MIDI `55..64`, center `59`)
   - `5`: `PL_HSLOT_SOPRANO` (`"Soprano"`, range `C4..C5` = MIDI `60..72`, center `66`)
   - `6`: `PL_HSLOT_FOLLOW_LOW_3RD` (`"Follow -3rd"`)
   - `7`: `PL_HSLOT_FOLLOW_HIGH_3RD` (`"Follow +3rd"`)
   - `8`: `PL_HSLOT_FOLLOW_HIGH_5TH` (`"Follow +5th"`)
3. Add matching role enum values to `PL_HarmonyRole` (`PL_HROLE_BARITONE`, `PL_HROLE_TENOR`, `PL_HROLE_ALTO`, `PL_HROLE_SOPRANO`) and update `pl_harmony_role_short()` (`"Bass"`, `"Bari"`, `"Tenor"`, `"Alto"`, `"Sopr"`).
4. Extend `PL_HarmonyState` (zero dynamic memory!):
   ```c
   int   prevVoiceMidi[PL_MAX_VOICES]; /* last target MIDI per slot (-1 = none) for Voice-Leading */
   float slowDrift;                    /* 1-pole LP of pitch deviation for Pitch Pull (semitones) */
   ```
   Initialize `prevVoiceMidi[] = -1` and `slowDrift = 0.0f` in `pl_harmony_init()` / `pl_harmony_reset()`.

### 1.2 Register Allocation & Minimum-Motion Voice-Leading (`src/core/pl_harmony.c`)
Add a clean config struct `PL_HarmonyConfig` and resolver `pl_harmony_resolve_ex(...)` (keeping existing `pl_harmony_resolve_grid` / `_dt` / `_chord_dt` as thin backward-compatible wrappers so `H1..H8` and `C4` remain 100 % green!):
```c
typedef struct {
    uint16_t          gridMask;       /* 12-bit scale or chord mask */
    int               rootPc;         /* 0..11 */
    int               bassPc;         /* 0..11 (or -1) */
    int               isChordGrid;    /* 0 = Scale, 1 = MIDI Chord */
    PL_HarmonyVoicing voicing;
    uint8_t           customSlots[4]; /* PL_HarmonySlotType when voicing == CUSTOM_CHOIR */
    float             snapPct;        /* 0..100 % (0 = Follow Vibrato, 100 = Snap to Note) */
    float             pullSec;        /* 0.0 = Off, >0 = slow drift pull time constant (s) */
    int               avoidLead;      /* 0 = Off, 1 = avoid duplicating lockedMidi */
    int               maxVoices;
} PL_HarmonyConfig;
```

**Register & Voice-Leading Rules (deterministic, O(1), zero allocation):**
1. For relative voicings `0..9`: preserve exact `WP-81a`/`WP-81b` target note selection (if `avoidLead == 1`, skip `targetMidi == lockedMidi` by nudging 1 grid step in the voice's direction).
2. For choir voicings `10..15` (`SATB Choir`, `3 Tenors`, `3 Altos`, `Gospel SATB`, `Bass + Close`, `Custom Choir`):
   - Expand active slots (`0..k-1`, skipping `PL_HSLOT_OFF` in `Custom Choir`, capped to `maxVoices`).
   - Track `usedMidiMask` (or small `usedMidi[PL_MAX_VOICES]` array) and `uint16_t usedUpperPcMask` (pitch classes already used by upper register slots).
   - **Pass 1 — `Bass` register slots (`E2..C3` = `40..48`):**
     - Target pitch class: `bassPc` (if `0..11`), else `rootPc`.
     - Find the MIDI note with that pitch class inside `[40..48]` (expanding smoothly to `[36..52]` only if needed) closest to `prevVoiceMidi[v]` (or `44` if first lock).
     - Notice: **completely independent of singer's melody octave!** Even if the singer jumps from `C3` to `G4`, the Bass stays rock-steady in `E2..C3`!
   - **Pass 2 — `Baritone / Tenor / Alto / Soprano` register slots (processed low-to-high):**
     - Collect all candidate MIDI notes `c` inside `[lo, hi]` matching `gridMask` (if empty for a tiny 2-note chord, widen to `[lo - 3, hi + 3]`).
     - Score every candidate `c` (lower score = better):
       - **Voice-Leading distance:** `dist = (prevVoiceMidi[v] >= 0) ? abs(c - prevVoiceMidi[v]) : abs(c - centerMidi)` → weight `2 * dist` (strongly prefers 0–2 semitone minimal movement on chord changes!).
       - **Exact note collision penalty:** `+200` if `c` is already assigned to another active slot.
       - **Duplicate pitch-class penalty (across upper register slots):** `+20` if `(usedUpperPcMask & (1 << (c % 12))) != 0` (ensures **3 Tenors** over `C Major` cleanly pick 3 distinct notes `{C3, E3, G3}` instead of doubling `C3`!).
       - **`Avoid Lead` penalty:** if `avoidLead != 0 && c == st->lockedMidi`, add `+60` (smoothly shifts the choir voice to the next free chord/scale tone inside its range while still respecting voice-leading!).
       - **Anti-crossing bias (for equal registers like `3 Tenors`):** if a lower-index slot with the same register already chose `prevLowerMidi`, add `+15` for any `c <= prevLowerMidi` so voices stay cleanly stacked low-to-high (`Tenor 1 < Tenor 2 < Tenor 3`).
     - Assign best `c`, record in `usedMidi[]`, `usedUpperPcMask`, and `st->prevVoiceMidi[v] = c`.
   - **Pass 3 — `Follow` slots (`Follow -3rd`, `Follow +3rd`, `Follow +5th`):**
     - Resolve identically to `WP-81a`/`WP-81b` relative stepping around `st->lockedMidi`, recording `st->prevVoiceMidi[v] = targetMidi[v]`.

### 1.3 Continuous `Pitch Snap` (`0..100 %`) + Slow `Pitch Pull` Gravity (`Off / 0.2..4.0 s`)
- Compute `float dev = clampf(inputMidiF - (float)st->lockedMidi, -1.0f, 1.0f);`.
- **Reset `st->slowDrift = 0.0f`** whenever `st->lockedMidi` changes (new note committed) or a fresh syllable starts after pause (`onsetPending` commits) — so every new note starts **100 % consonant** with the singer's attack!
- **High-pass gravity filter (`pullSec`):**
  ```c
  float devAfterPull = dev;
  if (cfg->pullSec > 0.02f && voiced && dtMs > 0.0f) {
      const float dtSec = dtMs * 0.001f;
      const float alpha = 1.0f - expf(-dtSec / cfg->pullSec);
      st->slowDrift += (dev - st->slowDrift) * alpha;
      devAfterPull = dev - st->slowDrift;
  } else {
      st->slowDrift = 0.0f;
  }
  const float snap01 = clampf(cfg->snapPct * 0.01f, 0.0f, 1.0f);
  const float keptDev = devAfterPull * (1.0f - snap01);
  /* For every voice v: */
  const float semitoneShift = ((float)targetMidi[v] - inputMidiF) + keptDev;
  factor[v] = clampf(powf(2.0f, semitoneShift / 12.0f), 0.25f, 4.0f);
  ```
- **Verify all edge cases:**
  - `snapPct = 100 %` → `keptDev = 0` → exact `Snap to Note` (bit-compatible with previous default!).
  - `snapPct = 0 %`, `pullSec = 0` → `keptDev = dev` → exact `Follow Vibrato`!
  - `snapPct = 0 %`, `pullSec = 2.0 s` → at `t = 0`, `keptDev = dev` (consonant attack); fast 6-Hz vibrato passes through untouched; steady +30-cent intonation drift smoothly pulls to 0 cents over ~2 s!

---

## Workstream 2 — Parameters, Core Wiring & Contract Sync

1. **Update `src/core/pl_params.{h,c}` (total `46` parameters):**
   - `PL_PARAM_HARMONY_VOICING`: append indices `10..15` (`"SATB Choir"`, `"3 Tenors"`, `"3 Altos"`, `"Gospel SATB"`, `"Bass + Close"`, `"Custom Choir"`), `max = 15.0`, `nChoices = 16`.
   - `PL_PARAM_HARMONY_TRACK`: keep ID `"harmonyTrack"` and exact enum index; change to `PL_PARAM_FLOAT`, label `"Pitch Snap"`, `min = 0.0`, `max = 100.0`, `def = 100.0`, `step = 1.0`, `automatable = 1`, `unit = "%"`, clean English `doc`.
   - Append at the end of `PL_ParamId` (before `PL_PARAM_COUNT`):
     - `PL_PARAM_HARMONY_PULL_SEC`: `"harmonyPullSec"`, `"Pitch Pull"`, `PL_PARAM_FLOAT`, `0.0..4.0`, `def = 0.0`, `step = 0.05`, `unit = "s"`, `automatable = 1`, `PL_TARGET_POLY_ENGINE`, `"Harmony"`.
     - `PL_PARAM_HARMONY_AVOID_LEAD`: `"harmonyAvoidLead"`, `"Avoid Lead"`, `PL_PARAM_BOOL`, `0.0..1.0`, `def = 0.0`, `step = 1.0`, `automatable = 1`, `PL_TARGET_POLY_ENGINE`, `"Harmony"`.
     - `PL_PARAM_HARMONY_SLOT_1` .. `PL_PARAM_HARMONY_SLOT_4`: `"harmonySlot1"`..`"harmonySlot4"`, `"Voice 1"`..`"Voice 4"`, `PL_PARAM_CHOICE`, `0..8`, choices `{"Off","Bass","Baritone","Tenor","Alto","Soprano","Follow -3rd","Follow +3rd","Follow +5th"}`, defaults `1` (`Bass`), `3` (`Tenor`), `4` (`Alto`), `5` (`Soprano`), `automatable = 1`, `PL_TARGET_POLY_ENGINE`, `"Harmony"`.
2. **Core `src/core/pl_instance.c`:**
   - Wire `PL_HarmonyConfig` (`snapPct`, `pullSec`, `avoidLead`, `customSlots[0..3]`) into BOTH `harmonyScaleMode` and `harmonyChordMode` using `pl_harmony_resolve_ex(...)`!
   - When `Custom Choir` has all 4 slots set to `Off` (`nVoices == 0`), cleanly release harmony voices without clicks.
3. **JUCE Editor & Contract Sync:**
   - Update `src/gui/PluginEditor.{h,cpp}` for `harmonyTrack` (now slider `0..100 %`) + bind the 6 new parameters (`harmonyPullSec`, `harmonyAvoidLead`, `harmonySlot1..4`) so `ui_param_coverage` and `make` (JUCE Release) stay 100 % green!
   - Regenerate `tests/baseline/params_golden.txt` (`PL_UPDATE_BASELINES=1`), `docs/PARAMETERS.md` (`gen_parameters_doc.py`), update `tests/params_test.c` (`46`) and `tests/dpf_adapter_test.cpp` (`46`).

---

## Workstream 3 — DPF UI: Choir Voicing UI, Snap/Pull Sliders & Deck Scrollbar Fix (`hosts/dpf/PitchLabDpfUI.cpp`)

1. **Fix Scrollbars in `Formant & Beatbox` and `Voices & Mix` (ALL 6 Deck tabs scrollbar-free at `1140x800`!):**
   - Tighten the vertical row pitch in `drawLabeledSlider()`, `drawLabeledSegmented()`, `drawLabeledCombo()`, `drawParamControl()` (`BOOL`), and the `Phase-Lock` row from **`31.0f` to `29.0f`** (and control height `26.0f → 24.0f` / `25.0f`, slider/value-box matching cleanly) — reclaims `10 px` on every 5-row card so `Formant & Beatbox`, `Voices & Mix`, `Harmony`, `Engine`, `MIDI & Expr`, and `Detection` ALL fit cleanly with **ZERO scrollbars** at `1140x800`!
2. **Update `Harmony` Deck Tab — Right Card (`VOICING & FEEL`):**
   Keep cleanly at 5 rows (`5 × 29 = 145 px`, zero scrollbar!):
   - **Row 1:** `Voicing` combo (`PL_PARAM_HARMONY_VOICING`, 16 entries incl. `SATB Choir`, `3 Tenors`, `3 Altos`, `Gospel SATB`, `Bass + Close`, `Custom Choir`).
   - **Row 2:**
     - **When `Voicing == Custom Choir`:** Compact **4-slot horizontal selector row** (`V1 [Bass ▼]  V2 [Tenor ▼]  V3 [Alto ▼]  V4 [Soprano ▼]` — 4 evenly spaced compact combos on one single row, 29 px high, with `?` quick-help tooltip explaining all vocal ranges `Bass E2-C3`, `Baritone A2-F3`, `Tenor C3-A3`, `Alto G3-E4`, `Soprano C4-C5`, and `Follow`!).
     - **When `Voicing != Custom Choir`:** Compact live voice-role summary strip (e.g. `S0 Bass (E2) · S1 Tenor (C3) · S2 Alto (G3) · S3 Sopr (E4)`).
   - **Row 3:** `Pitch Snap` slider (`PL_PARAM_HARMONY_TRACK`, `0..100 %`, fmt `"%.0f %%"`).
   - **Row 4:** `Pitch Pull` slider (`PL_PARAM_HARMONY_PULL_SEC`, `0.0..4.0 s`; display `"Off"` in the value box when `< 0.02f`, otherwise `"%.2f s"`!).
   - **Row 5:** `Avoid Lead` segmented toggle (`Off` | `On`, `PL_PARAM_HARMONY_AVOID_LEAD`).
   - Add rich musician-friendly `?` quick-help popovers + Help modal cards for all new/updated Harmony parameters (`Pitch Snap`, `Pitch Pull`, `Avoid Lead`, `Voice 1..4`)!
   - Update `Parameter Matrix (46)` button label to use dynamic `PL_PARAM_COUNT` (so it never shows stale `35`/`39`!).

---

## Step 4 — Verification Gate (Unit Tests, Sanitizer, Audio Regression & Headless Screenshots)

1. **New unit tests in `tests/harmony_test.c`:**
   - **`H9` (Fixed Register Bass Independence):** In `SATB Choir` / `Bass + Close` on `C Major`, step singer melody from `C3` up to `G4` → assert Bass voice stays inside `E2..C3` (`40..48`, pitch class `C`), NEVER jumping an octave up!
   - **`H10` (`3 Tenors` Distinct Chord Tones & Voice-Leading):** Over `C Major {C, E, G}`, assert `3 Tenors` assigns 3 distinct chord tones inside `C3..A3` (`48..57`), ordered `v0 < v1 < v2`; switch chord to `F Major {F, A, C}` → assert smooth minimal movement (common tone `C` stays put, max voice step `<= 2` semitones!).
   - **`H11` (`Avoid Lead`):** In `SATB Choir` with singer on `C4` (`60`), assert `avoidLead = 1` prevents any choir voice from landing on `60` while still picking valid chord tones!
   - **`H12` (`Custom Choir` Slots):** Set slots to `[Bass, Tenor, Tenor, Off]` → assert `nVoices == 3` with 1 Bass (`E2..C3`) + 2 distinct Tenors (`C3..A3`).
   - **`H13` (`Pitch Snap` Blend + `Pitch Pull` Gravity):**
     - `snap = 0 %, pull = 0 s`: `+30 ct` input yields `+30 ct` on voices; `snap = 50 %` yields `+15 ct`; `snap = 100 %` yields `0 ct`.
     - `snap = 0 %, pull = 1.0 s`: at `t = 0` after onset, voice follows `+30 ct` cleanly; after 3 s of steady `+30 ct`, slow drift pulls voice within `< 3 ct` of exact concert pitch; injecting a 6-Hz `±20 ct` vibrato after pull settles preserves `> 75 %` of the fast vibrato amplitude!
2. **Full Build & Test Gate:**
   - `make dpf`, `make test-dpf` (ASan/UBSan PASS, `DPF1..DPF9` + new `DPF10` verifying `SATB Choir` + `Pitch Pull` end-to-end with 0 RT-Guard violations!).
   - `cmake --build build-test --parallel` & `ctest --test-dir build-test -R "harmony_test|chord_detect|params_test|params_contract|parameters_doc_up_to_date|ui_param_coverage|router|ab_null|offline_render|instance_render|staccato_dynamics" --output-on-failure` (all PASS; audio goldens bit-identical!).
   - `make` (JUCE Release build PASS).
3. **Safe Headless Screenshots (`Xvfb :95` + `vglrun -d egl`, strictly `< 99` or `> 106` — NEVER `:99..:106`!)** in `tmp/wp81c_after/`:
   - `01_harmony_satb_1140.png` — `Harmony` tab with `MIDI Chord` + `SATB Choir` + `Pitch Snap` + `Pitch Pull` + `Avoid Lead` (ZERO scrollbar!)
   - `02_harmony_custom_choir.png` — `Harmony` tab with `Voicing = Custom Choir` showing the 4-slot inline row (`Bass | Tenor | Alto | Soprano`, ZERO scrollbar!)
   - `03_formant_no_scrollbar.png` & `04_voices_no_scrollbar.png` — verify **ZERO scrollbars** in both `Formant & Beatbox` and `Voices & Mix` at `1140x800`!
   - `05_compact_760.png` — verify `760x640` clean layout.
   - Terminate ONLY own PIDs (`PitchLab`, `Xvfb :95`).
4. **Local Commit** on `feat/package-wp81c-choir-registers` (no `git push`, nothing from `tmp/`/`build*/`, `third_party/DPF` clean, explicitly report `params_golden.txt` diff).
