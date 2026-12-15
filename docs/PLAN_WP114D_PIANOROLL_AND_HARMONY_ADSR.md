# WP-114d — Piano-Roll Freeze Visualization & Per-Voice Harmony ADSR Retrigger

## Context & Goal

Final targeted polish commit on **`feat/wp114-audio-freeze`** (on top of `2f43d5d`, before merging to `main`), addressing the two remaining UX/musical issues reported in the user's DAW check:

1. **Piano Roll & Spectrum Analyzer under Freeze (`Pitch Follow = Live In`):**
   - Today `DpfVizStage::pushHistory()` computes audible output voice tracks from `ui.voiced && ui.f0 * ui.voiceFactor[v]`. When Freeze is active with `Pitch Follow = Live Input`, `ui.f0`/`ui.voiced` come from the live mic — so silence hides all audible output voices, and live singing draws output voices at the wrong pitch (`liveF0 * factor` instead of `freezeCapturedF0 * factor`)!
   - **Fix:** Use `sourceF0 = ui.freezeCapturedF0` (and `sourceVoiced = true`) whenever Freeze is active (`ui.freezeState == PL_FREEZE_STATE_FROZEN && ui.freezeCapturedF0 > 20.0f`) to compute all audible output voice tracks (`voiceOutMidi[v]`) and Spectrum/Formant indicators, **AND** draw the frozen source pitch as its own distinct dashed ice-blue/frost line + `FRZ` badge in the Piano Roll (alongside the live cyan input line and the emerald/violet/amber output voices!).
2. **Per-Voice ADSR Retrigger on Harmony Note Changes & Chord Changes (`MIDI Chord` & `Scale`):**
   - Today ADSR only triggers when a harmony slot activates from `IDLE`/`RELEASING`. When a chord changes legato (e.g. `C → F/C` with `C` held) or when `Live Input` / `Choir Motion` moves harmony voices to new target notes, ADSR never re-triggers (especially broken at `Sustain = 0 %`, where new chords remain silent, or at `Attack > 0 ms / Sustain = 100 %`, where new notes never swell in!).
   - **Fix:**
     - Enable per-voice ADSR in **both `MIDI Chord` and `Scale`** (still 100 % bit-identical bypass whenever ADSR is at default `0 / 0 / 100 % / 20 ms`, and still off in `Free`, `Sidechain`, `Fixed Stack`).
     - Re-trigger a voice slot's ADSR whenever its **target MIDI note changes (`newNote != prevNote`)** (covers chord changes AND single-voice moves driven by `Live Input` / `Choir Motion`, naturally protected from vibrato chatter by `pl_harmony`'s 30-ct hysteresis & onset debounce!).
     - In `MIDI Chord`, when the **committed chord itself changes** (`rootPc / bassPc / quality / pcMask`), also re-trigger kept chord tones (e.g. the held bass `C` in `C → F/C`) so a chord change at `Sustain = 0 %` plays the complete chord instead of dropping the bass!
     - **Click-free re-attack even at `Sustain = 100 %` (while keeping Glide active!):**
       - When `envAttackMs > 0.5f` and the voice is currently sounding above `0.05`: enter a brief **15 ms soft re-attack dip** (`PL_ENV_RETRIGGER_DIP`, ramping `vo->gain` smoothly down to `0.0f` over `15 ms` without touching pitch/Glide!), then immediately transition to `PL_ENV_ATTACK` (`0 → 1` over `envAttackMs`) → `PL_ENV_DECAY` → `PL_ENV_SUSTAIN`.
       - When `vo->gain <= 0.05` (e.g. `Sustain = 0 %`, already faded out): go **straight into `PL_ENV_ATTACK`** from current `vo->gain` (0 ms dip delay!).
       - When `envAttackMs <= 0.5f` (percussive/plucked synth, `Decay > 0` / `Sustain < 100 %`): ramp quickly (`5 ms` anti-click) from current `vo->gain` up to `1.0` and run `PL_ENV_DECAY` → `PL_ENV_SUSTAIN`!

**Zero new parameters (`PL_PARAM_COUNT` remains 95), 0 ms extra latency, zero baseline changes (`tests/baseline/*` untouched).**

---

## Hard Constraints (`AGENTS.md`)

- **Branch:** Continue on **`feat/wp114-audio-freeze`** (commit on top of `2f43d5d`). Do **not** merge to `main` and do **not** `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`, `build-dg/`, `third_party/`, or `tests/baseline/*`.
- **Scope is scope:** Only Piano-Roll/Spectrum freeze visualization + Harmony ADSR retrigger + tests + brief doc/help note. Do **not** touch `docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`, or commit anything from `tmp/`.

---

## File-by-File Plan

### 1. Piano-Roll & Spectrum Freeze Visualization (`hosts/dpf/DpfVizStage.{hpp,cpp}`)

1. **Extend `PitchSample` (`hosts/dpf/DpfVizStage.hpp`):**
   - Add `float freezeF0;` (`0.0f` when not frozen) and `uint8_t freezeActive;` (`1` when `ui.freezeState == PL_FREEZE_STATE_FROZEN && ui.freezeCapturedF0 > 20.0f`).
2. **Accurate audible output pitch in `DpfVizStage::pushHistory()` (`DpfVizStage.cpp:654–691`):**
   - Determine motor audio source pitch:
     ```cpp
     const bool frozenSource = (ui.freezeState == PL_FREEZE_STATE_FROZEN
                                && ui.freezeCapturedF0 > 20.0f);
     const double srcF0 = frozenSource
         ? static_cast<double>(ui.freezeCapturedF0)
         : static_cast<double>(ui.f0);
     const bool srcVoiced = frozenSource || (ui.voiced != 0 && ui.f0 > 0.0f);
     s.freezeF0 = frozenSource ? ui.freezeCapturedF0 : 0.0f;
     s.freezeActive = frozenSource ? 1u : 0u;
     ```
   - Compute `s.voiceOutMidi[v]` using `srcVoiced && srcF0 > 0.0`:
     ```cpp
     if (srcVoiced && srcF0 > 0.0 && ui.voiceFactor[v] > 0.0f
         && ui.voiceState[v] != PL_VOICE_IDLE
         && ui.voiceState[v] != PL_VOICE_PRIMING)
         s.voiceOutMidi[v] = static_cast<float>(hzToMidi(
             srcF0 * static_cast<double>(ui.voiceFactor[v]), a4d));
     ```
   - Now, even when `Pitch Follow = Live In` and the live mic is silent (or singing a different pitch!), every audible voice track renders at its **exact audible pitch**!
3. **Include `freezeF0` in Auto-Fit viewport (`DpfVizStage::drawPitch`, ~line 1742) & Draw Dedicated Freeze Source Track:**
   - When `s.freezeActive && s.freezeF0 > 20.0f`, include `hzToMidi(s.freezeF0, a4)` in the Auto-Fit range (`consider(...)`) alongside input and output voices.
   - Draw the Freeze source pitch history across the timeline in its own distinct **ice-blue/frost color** (e.g. `IM_COL32(148, 226, 255, 220)` — clearly distinct from live cyan, emerald/violet/amber voices, and muted grid!) as a clean dashed/crisp `1.8 px` horizontal track with a compact right-edge pill/tag **`FRZ <Note>`** (e.g. `FRZ C3`) when currently frozen!
   - Also keep the live mic input line (`s.voiced && s.inF0 > 0`) drawn in its normal color so when singing over Freeze (`Live In`), the user simultaneously sees: live vocal line + frozen source line + all shifted output voices!
   - On the left mini-keyboard, optionally give the frozen source note a subtle ice-blue marker outline if no active output voice is already highlighting that key.
4. **Keep Spectrum / Formant curves alive when Frozen + `Live In` (`DpfVizStage::computeSpectra`, ~lines 950, 1007, 1157):**
   - Define `const bool frozenSource = (ui.freezeState == PL_FREEZE_STATE_FROZEN && ui.freezeCapturedF0 > 20.0f);`
   - Use `const bool voiceActive = (frozenSource || (ui.voiced != 0 && ui.f0 > 0.0f)) && (ui.activeVoices > 0);`
   - Use `const float effSrcF0 = frozenSource ? ui.freezeCapturedF0 : ((ui.voiced != 0 && ui.f0 > 0.0f) ? ui.f0 : 0.0f);` for `pl_formant_set_f0(cepFormant_, effSrcF0)` and spectrum voice-pitch markers (`effSrcF0 * ui.voiceFactor[v]`).

---

### 2. Per-Voice Harmony ADSR Retrigger (`MIDI Chord` & `Scale`)

1. **`src/dsp/pl_voice_pool.{h,c}`:**
   - Add envelope stage `PL_ENV_RETRIGGER_DIP = 5` (15 ms smooth click-free ramp down from current `vo->gain` to `0.0f`, then immediate transition to `PL_ENV_ATTACK` starting at `0.0f`).
   - Add per-voice helper `static void voice_trigger_harmony_reattack(const PL_VoicePool* pool, PL_Voice* vo)`:
     - Reads `aMs = PL_ATOMIC_LOAD_RLX(&pool->envAttackMs)`.
     - Sets `vo->isHeldVoice = 0; vo->pendingIsHeldVoice = 0;`.
     - **Case 1 (`aMs > 0.5f`):**
       - Compute `attackInc` from `aMs` (`1.0f / (max(aMs, 5.0f) * 0.001 * sr)`).
       - If `vo->gain <= 0.05f`: go straight to `vo->envStage = PL_ENV_ATTACK;` (`vo->gainInc = attackInc;`).
       - Else (`vo->gain > 0.05f`): enter `vo->envStage = PL_ENV_RETRIGGER_DIP;` with `vo->envRelStep = vo->gain / (0.015f * (float)sr)` (15 ms smooth ramp to `0.0f`) and `vo->gainInc = attackInc;` (ready for `PL_ENV_ATTACK` the instant `gain` hits `0.0f`).
     - **Case 2 (`aMs <= 0.5f`, e.g. percussive `Decay > 0 / Sustain < 100 %`):**
       - Set `vo->envStage = PL_ENV_ATTACK;` with fast 5-ms anti-click `vo->gainInc = 1.0f / (0.005f * (float)sr)` so `gain` zips smoothly from current level up to `1.0f` and immediately enters `PL_ENV_DECAY` → `PL_ENV_SUSTAIN`!
   - In `pl_voice_pool_tick()` (`PL_VOICE_ACTIVE`):
     - Handle `case PL_ENV_RETRIGGER_DIP`: subtract `vo->envRelStep` from `vo->gain`; when `vo->gain <= 0.0f`, clamp `vo->gain = 0.0f` and switch to `vo->envStage = PL_ENV_ATTACK`!
     - Note: pitch (`vo->factor`, `vo->glideCurFactor`) is **never reset** during `PL_ENV_RETRIGGER_DIP` or `PL_ENV_ATTACK`, so Glide continues smoothly!
   - Extend `pl_voice_pool_activate_slot()` (or add `pl_voice_pool_retrigger_harmony_slots(PL_VoicePool* pool, uint16_t slotMask)` — clean and non-breaking!):
     - **Preferred clean API:** Add `void pl_voice_pool_retrigger_harmony_slots(PL_VoicePool* pool, uint16_t slotMask);` (also mirrored via `pl_poly_engine_retrigger_harmony_slots` and `pl_poly_swap_retrigger_harmony_slots`).
     - If `slotMask == 0u || !harmonyEnvEnabled || pool_env_is_default(pool)` → immediate no-op (100 % bit-identical bypass!).
     - For each bit `v` set in `slotMask` where `vo->state == PL_VOICE_ACTIVE` (or `PL_VOICE_PRIMING` — priming voices already start at `PL_ENV_ATTACK` upon finishing prime!): call `voice_trigger_harmony_reattack(pool, vo)`.
   - In `pl_voice_pool_activate_slot()` itself:
     - When `harmonyEnvEnabled && !pool_env_is_default(pool)` and slot was already `ACTIVE`: detect `noteChanged = (vo->note >= 0 && vo->note != note)` — wait: letting `pl_instance.c` compute the exact `retriggerMask` (combining **per-slot `uNotes[v] != prevHarmonyNotes[v]`** AND **chord-change `allActiveMask`** in `MIDI Chord`!) is even cleaner because it handles Unison clones cleanly AND guarantees no double-triggering on the same block!
     - Let's do it cleanly in `pl_instance.c` via `pl_poly_swap_retrigger_harmony_slots(s->polySwap, retriggerMask)`!
2. **Wire in `src/core/pl_instance.{h,c}`:**
   - Enable `harmonyEnvEnabled` for **both `MIDI Chord` and `Scale`**:
     ```c
     pl_poly_swap_set_harmony_env_enabled(s->polySwap,
         (harmonyChordMode || harmonyScaleMode) ? 1 : 0);
     ```
     (`Free`, `Sidechain`, `Fixed Stack` stay `0`!)
   - Track in `struct PL_Instance` (reset on mode exit / panic / `reset()`):
     - `int prevHarmonyNotes[PL_MAX_VOICES];` (init `-1`)
     - `int prevHarmonyCount;` (init `0`)
     - `int prevChordRootPc, prevChordBassPc, prevChordQuality;` + `uint16_t prevChordMask;` (init `-1 / 0`)
   - In **`MIDI Chord`** (right after `pl_poly_swap_set_harmony_voices(s->polySwap, nApply, uNotes, uFactors)`):
     - Detect whether the committed chord changed while already holding a chord:
       ```c
       const int chordChanged = (s->prevHarmonyCount > 0)
           && (chordInfo.pcMask != s->prevChordMask
               || chordInfo.rootPc != s->prevChordRootPc
               || chordInfo.bassPc != s->prevChordBassPc
               || (int)chordInfo.quality != s->prevChordQuality);
       ```
     - Build `uint16_t retriggerMask = 0u;`:
       - If `chordChanged`: set bits `0 .. nApply - 1` (all active chord voices, including held bass like `C` in `C → F/C`, re-trigger so `Sustain = 0 %` plays the complete new chord!).
       - Else: for each slot `v = 0 .. nApply - 1` that was already active (`v < s->prevHarmonyCount && s->prevHarmonyNotes[v] >= 0`): if `uNotes[v] != s->prevHarmonyNotes[v]` (moved by `Live Input` / `Choir Motion`!), set bit `v` in `retriggerMask`!
       - *(Note: freshly activated slots from `IDLE`, i.e. `v >= s->prevHarmonyCount`, already enter `PL_ENV_ATTACK` inside `pl_voice_pool_activate_slot()` — do NOT double-dip them!)*
     - If `retriggerMask != 0u`: call `pl_poly_swap_retrigger_harmony_slots(s->polySwap, retriggerMask)`.
     - Save `prevHarmonyNotes`, `prevHarmonyCount = nApply`, and `prevChord*`!
   - In **`Scale`** (right after `pl_poly_swap_set_harmony_voices()`):
     - Build `uint16_t retriggerMask = 0u;` for each already-active slot `v` where `s->prevHarmonyNotes[v] >= 0 && uNotes[v] != s->prevHarmonyNotes[v]` (and `s->harmonyState.initialized != 0`).
     - If `retriggerMask != 0u`: call `pl_poly_swap_retrigger_harmony_slots(s->polySwap, retriggerMask)`.
     - Save `prevHarmonyNotes`, `prevHarmonyCount = nApply`.
   - On chord release (`else` branch in `MIDI Chord`) or leaving `Scale`/`MIDI Chord`: reset `prevHarmonyCount = 0`, `prevHarmonyNotes[] = -1`, `prevChordMask = 0`.
3. **Update UI Badge, Help & Docs:**
   - `PitchLabDpfUIDeckFreeze.cpp`: Right card badge `"MIDI & Harm."` (instead of `"MIDI & Chord"`).
   - `PitchLabDpfUIHelp.cpp`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`: note that ADSR shapes `MIDI Mono`, `MIDI Poly`, `MIDI Chord`, and `Scale` (re-triggering per voice on note/motion steps and on chord changes; default `0 / 0 / 100 % / 20 ms` = bit-identical bypass).

---

## Verification & Test Plan (Mandatory Gate)

1. **Extend `tests/freeze_test.c` (`F14..F16`):**
   - `F14` (**`MIDI Chord` legato chord change `C → F/C` with `Sustain = 0 %`**): Hold `C3 + E3 + G3`, let ADSR (`Attack = 100 ms, Decay = 100 ms, Sustain = 0 %`) decay completely to silence (`RMS < 1e-3`), then switch legato to `C3 + F3 + A3` (keeping `C3` held!) → verify all voices (including held `C3` bass slot!) re-trigger cleanly and swell back up (`RMS > 0.05`) then decay back down!
   - `F15` (**`MIDI Chord` / `Scale` per-voice `Live In` note-change retrigger at `Attack = 300 ms, Sustain = 100 %`**): Hold one chord (or run `Scale`), freeze 220 Hz vowel with `Pitch Follow = Live Input`, let voices reach full sustain `1.0`, then change live input pitch from 220 Hz to 330 Hz so harmony slots change target note → verify changed voice slots smoothly dip (`15 ms`, zero click) and swell back up over `Attack = 300 ms` (`gain < 0.4` at 50 ms, `gain > 0.85` at 400 ms)! Verify default ADSR (`0 / 0 / 100 % / 20 ms`) stays 100 % bit-identical.
   - `F16` (**`dpf_viz_test` / Piano-Roll Freeze check**): Verify in `tests/dpf_viz_test.cpp` (or `freeze_test.c` + `dpf_viz_test.cpp`) that when `ui.freezeState == PL_FREEZE_STATE_FROZEN`, `ui.freezeCapturedF0 = 220.0f`, `ui.voiced = 0`, `ui.voiceFactor[0] = 1.5f`, `DpfVizStage` renders valid output pitch at `330 Hz` (`E4`) and records `freezeActive = 1` at `220 Hz` (`A3`)!
2. **Full Build, Tests & Sanitizers:**
   - `make` (0 warnings)
   - `make test` (all green, `ui_param_coverage` 95/95, `params_contract` & `parameters_doc_up_to_date` green, zero changes in `tests/baseline/*`)
   - `make test-dpf` (`dpf_adapter`, `dpf_presets`, `dpf_viz` 3/3 under ASan/UBSan)
   - ASan/UBSan & TSan on `pl_freeze_test` (0 findings)
   - Quick screenshot check in `tmp/wp114d_ui/` showing Piano Roll with Frozen `FRZ` dashed line + shifted output voices while live mic is silent (`Pitch Follow = Live In`).
