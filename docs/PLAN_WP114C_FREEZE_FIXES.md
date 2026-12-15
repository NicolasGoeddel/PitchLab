# WP-114c — Audio Freeze Fixes: QuickBar Hold, Live-In Silence Fallback, Click-Free Crossfade & MIDI-Chord ADSR

## Context & Goal

Targeted 4-item bugfix & polish commit directly on **`feat/wp114-audio-freeze`** (on top of `f544d90`, before merging to `main`), addressing every issue found in the user's second DAW listening test.

**Zero new parameters** (`PL_PARAM_COUNT` remains **95**), **0 ms extra latency**, **100 % bit-identical bypass** at defaults, no audio golden changes.

---

## Hard Constraints (`AGENTS.md`)

- **Branch:** Continue on **`feat/wp114-audio-freeze`** (commit on top of `f544d90`). Do **not** merge to `main` and do **not** `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`, `build-dg/`, `third_party/`, or `tests/baseline/*` (neither audio goldens nor `params_golden.txt` change in WP-114c!).
- **Scope is scope:** Only the 4 items below + tests + `SIGNAL_PATHS.md`/`PARAMETERS.md` ADSR note update. Do **not** touch `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`, and do **not** commit anything from `tmp/`.

---

## File-by-File Plan

### Fix 1 — QuickBar `FREEZE` Button Cancelled by Open `Freeze & Env` Deck (`hosts/dpf/`)

**Root cause:** Both `drawQuickBar()` (`PitchLabDpfUIChrome.cpp:841–846`) and `drawDeckFreeze()` (`PitchLabDpfUIDeckFreeze.cpp:326–330`) compare their own `ImGui::IsItemActive()` against the **same** member `freezeHoldActive_` and call `plugin->uiSetFreezeHold(held)` immediately. When the `Freeze & Env` deck is open, holding the QuickBar button sets `true`, and milliseconds later in the same frame the deck button sees `false` and immediately resets it to `false`!

**Fix:**
- Add `bool freezeHoldFrame_ = false;` to `PitchLabDpfUI` (`PitchLabDpfUI.hpp`).
- At the start of `buildUi()` (`PitchLabDpfUI.cpp`), reset `freezeHoldFrame_ = false;`.
- In `drawQuickBar()` (`PitchLabDpfUIChrome.cpp`): remove the direct `uiSetFreezeHold` call and instead set `freezeHoldFrame_ = freezeHoldFrame_ || held;`.
- In `drawDeckFreeze()` (`PitchLabDpfUIDeckFreeze.cpp`): remove the direct `uiSetFreezeHold` call and instead set `freezeHoldFrame_ = freezeHoldFrame_ || held;`.
- At the end of `buildUi()` (after both `drawQuickBar()` and `drawDeck()` have run):
  ```cpp
  if (plugin != nullptr && freezeHoldFrame_ != freezeHoldActive_)
  {
      plugin->uiSetFreezeHold(freezeHoldFrame_);
      freezeHoldActive_ = freezeHoldFrame_;
  }
  ```
- Verify in `PitchLabDpfUI.cpp` destructor / mouse-release edge case that releasing the mouse cleanly transitions `freezeHoldFrame_` back to `false` on the next frame (even if the user collapses the deck or switches tabs while holding!).

---

### Fix 2 — `Pitch Follow = Live Input` Silence Fallback (`src/core/pl_instance.c`)

**Root cause:** When `Pitch Follow = Live Input` and the live microphone is silent, `s->detector` outputs `voiced = 0`. In `MIDI Chord` and `Scale`, `pl_instance_process()` currently passes `s->frame.voiced == 0` straight to `pl_poly_swap_set_detected_f0_ex()` (causing `Wet Attack Swell` to duck the wet bus to silence and `PSOLA`/`Pitch-Sync`/`Voice Character`/`NN` to see unvoiced!) and passes `voicedNow = 0` to `pl_harmony_resolve_ex()` (preventing an uninitialized harmonizer from ever locking onto a chord until the user sings).

**Fix in `src/core/pl_instance.c`:**
1. **Always report the frozen audio as voiced to the pitch motors (`pl_poly_swap_set_detected_f0_ex`):**
   Whenever `freezeFollowLive != 0` (regardless of whether `srcBlock` is `MIDI_POLY`, `MIDI_MONO`, `Scale`, `MIDI Chord`, `Free`, `Fixed Stack`, or `Sidechain`), pass:
   ```c
   polyDetF0     = s->freezeCapturedF0;
   polyDetVoiced = 1;
   ```
   Rationale: the audio actually entering the pitch motors and LPC/transient stages IS the continuously voiced frozen loop at `freezeCapturedF0` — never silence!
2. **Last-valid live pitch fallback in `MIDI Chord` and `Scale`:**
   When `freezeFollowLive != 0` and the live microphone is currently silent (`!voicedNow`):
   - Compute `fallbackF0 = (s->freezeLiveLastF0 > 20.0f && isfinite(s->freezeLiveLastF0)) ? s->freezeLiveLastF0 : s->freezeCapturedF0;`
   - Set `inputMidiF = 69.0f + 12.0f * log2f(fallbackF0 / a4);`
   - Set `voicedNow = 1;` so `pl_harmony_resolve_ex()` initializes immediately and produces full chord harmonies around the last sung note (or the frozen source note if the user hasn't sung yet!).
   - As soon as the user sings a voiced note into the live mic, `s->freezeLiveLastF0` updates and the harmonies smoothly follow the live melody.
3. **Also ensure `s->freezeLiveLastF0` is initialized to `s->freezeCapturedF0`** inside `freeze_capture_finalize(s)` when transitioning `RECORDING → FROZEN`, so silence immediately after sampling cleanly starts at unison `1.0` without waiting for a first live note.

---

### Fix 3 — Click-Free Live `Loop Crossfade` & `Freeze Mode` Changes (`src/dsp/pl_freeze.{h,c}`)

**Root cause:** `pl_freeze_set_xfade_pct()` and `pl_freeze_set_mode()` (`pl_freeze.c:1110–1135`) immediately call `freeze_setup_playback(f)` while frozen, which resets `playPhase = 0` / `ppPos = 0` / `padAge = {0, H}` and jumps the audio stream discontinuously on every slider step.

**Fix (15 ms zero-allocation internal transition crossfade + safe in-place updates):**
- Add a lightweight internal transition crossfade state to `struct PL_Freeze` (zero extra heap buffers — reads from the already-resident `playBuf`!):
  ```c
  int   reFadeTotal;   /* ~15 ms in samples (0 = inactive) */
  int   reFadePos;     /* 0 .. reFadeTotal */
  int   reOldPos;      /* playBuf offset of outgoing stream */
  int   reOldDir;      /* +1 forward, -1 reverse */
  ```
- Helper `freeze_begin_smooth_reconfig(PL_Freeze* f)`:
  - If already `FROZEN` and `loopLen > 0`:
    - Capture the current exact playback cursor `(curPos, curDir)` from the active mode (`Smooth Pad`: primary grain `padStart[inG] + padAge[inG]`, dir `+1`; `Phase Loop`: `playPhase`, dir `+1`; `Ping-Pong`: current `ppPos` / crossfade position and direction `+1` or `-1`).
    - Only if `reFadeTotal == 0` (not already mid-fade — if already fading, let the ongoing outgoing cursor keep advancing smoothly without jumping!), set `reOldPos = curPos`, `reOldDir = curDir`, `reFadeTotal = clamp(round(0.015 * sr), 64, loopLen / 2)`, `reFadePos = 0`.
  - Call `freeze_setup_playback(f)` (for `Phase Loop` / `Ping-Pong`: if the mode did **not** change and the playhead is safely outside the crossfade seam, preserve the current cursor position in-place instead of rewinding to `0`!).
- Inside `pl_freeze_process()`, whenever `reFadeTotal > 0`:
  - Read `oldS = freeze_loop_at(f, reOldPos)` and advance `reOldPos += reOldDir` (clamping/reflecting safely inside `[0, loopLen - 1]`).
  - Compute `u = (float)reFadePos / (float)reFadeTotal`, raised-cosine blend `wIn = 0.5f - 0.5f * cosf(PI * u)`, `wOut = 1.0f - wIn`, and output `oldS * wOut + newS * wIn` (or `freeze_energy_xfade(u, 0.5f, &wOut, &wIn)` so neither coherent nor incoherent transitions dip!).
  - Advance `reFadePos++`; when `reFadePos >= reFadeTotal`, set `reFadeTotal = 0`.
- Clear `reFadeTotal = 0` on `reset()`, `unfreeze()`, and `freeze_commit_loop()`.
- **Result:** Dragging `Loop Crossfade` rapidly across `2..50 %` OR clicking between `Smooth Pad / Phase Loop / Ping-Pong` live while frozen produces **zero clicks and zero harsh jumps**!

---

### Fix 4 — Per-Voice ADSR in `MIDI Chord` Mode (`src/dsp/pl_voice_pool.{h,c}`, `pl_poly_engine.{h,c}`, `pl_poly_swap.{h,c}`, `pl_instance.c`)

**Goal (confirmed by user):** Enable `Env Attack / Decay / Sustain / Release` for **`MIDI Chord`** voices on activation from silence / release (`Chord Hold = Off` gives full A→D→S→R per chord; overlapping/legato chord changes keep voices sounding smoothly with Glide without re-triggering silence). Leave `Scale`, `Free`, `Sidechain`, and `Fixed Stack` unaffected.

**Exact plumbing:**
1. **`src/dsp/pl_voice_pool.{h,c}`:**
   - Add atomic flag `PL_ATOMIC_INT harmonyEnvEnabled;` (default `0`) to `PL_VoicePool`, plus setter `void pl_voice_pool_set_harmony_env_enabled(PL_VoicePool* pool, int enabled);`.
   - In `pl_voice_pool_activate_slot()`:
     - Read `const int useAdsr = (PL_ATOMIC_LOAD_RLX(&pool->harmonyEnvEnabled) != 0 && !pool_env_is_default(pool)) ? 1 : 0;`.
     - **Already `ACTIVE` or `PRIMING` (legato chord change):**
       - Do **NOT** reset `vo->gain` or `vo->envStage`! Only keep `vo->isHeldVoice = useAdsr ? 0 : 1;` (if switching from `useAdsr = 0` to `1` while already sounding at full gain, keep `vo->envStage = PL_ENV_SUSTAIN` so it smoothly tracks Sustain without dropping to 0!).
     - **Activating from `IDLE` (fresh chord from silence) or `RELEASING` (new chord during release tail):**
       - If `useAdsr`:
         - Set `vo->isHeldVoice = 0; vo->pendingIsHeldVoice = 0;`
         - Start ADSR in `vo->envStage = PL_ENV_ATTACK;` with attack increment derived from `envAttackMs` (identical to `note_on`!). If `!reuse` (`IDLE`), start `vo->gain = 0.0f`; if `reuse` (`RELEASING`), ramp smoothly upward from the current `vo->gain` (click-free!).
       - Else (`!useAdsr`, i.e., `Scale`/`Fixed Stack` or default ADSR):
         - Exact existing code path (`vo->isHeldVoice = 1; vo->envStage = PL_ENV_LEGACY;`) → **100 % bit-identical**!
   - In `pl_voice_pool_release_slot()` (called when `Chord Hold = Off` and the chord is released):
     - If `vo->isHeldVoice == 0 && !pool_env_is_default(pool)`: initialize `vo->envStage = PL_ENV_RELEASE` (same release curve setup as `note_off`!) so the chord fades out smoothly over `Env Release` (`20..4000 ms`)!
     - Otherwise exact existing 20-ms release path!
2. **Mirror through `pl_poly_engine.{h,c}` & `pl_poly_swap.{h,c}`:**
   - Add `pl_poly_engine_set_harmony_env_enabled(eng, enabled)` and `pl_poly_swap_set_harmony_env_enabled(swap, enabled)` (lock-free atomic mirror, inherited by rebuilds, no rebuild triggered!).
3. **Wire in `src/core/pl_instance.c`:**
   - Call `pl_poly_swap_set_harmony_env_enabled(s->polySwap, harmonyChordMode ? 1 : 0);` once per block before harmony voice updates!
4. **Update UI badge/help text (`PitchLabDpfUIDeckFreeze.cpp` & `PitchLabDpfUIHelp.cpp`):**
   - Right card badge: `"MIDI & Chord"` (instead of `"MIDI Notes"`), and update the `?` Help description to state that ADSR shapes `MIDI Mono`, `MIDI Poly`, and `MIDI Chord` (when chords activate from silence / release with `Chord Hold = Off`).
   - Update `docs/PARAMETERS.md` and `docs/SIGNAL_PATHS.md` ADSR descriptions accordingly.

---

## Verification & Test Plan (Mandatory Gate)

1. **Extend `tests/freeze_test.c` (`F11..F13`):**
   - `F11` (**Live-In silence fallback in `MIDI Chord` & `Scale`**): Freeze a 220 Hz vowel, set `Pitch Follow = Live Input`, switch to `MIDI Chord` with `Wet Attack Swell = 30 ms`, play a C-major MIDI chord with **complete silence (`0.0f`) on `in[0]`** → verify Wet output has strong sustained energy (NOT muted!), then feed live 330 Hz on `in[0]` → verify chord harmonies shift up smoothly to follow E4!
   - `F12` (**Click-free live `Loop Crossfade` sweep & `Freeze Mode` switch**): While frozen on a 220 Hz vowel, sweep `freezeXfadePct` across `5 → 45 → 10 %` every block and switch `Smooth Pad → Phase Loop → Ping-Pong → Smooth Pad` → verify zero NaN/Inf and max sample-to-sample jump stays smooth (no hard click/reset jump).
   - `F13` (**`MIDI Chord` ADSR**): With `Chord Hold = Off`, `Env Attack = 300 ms`, `Env Release = 400 ms`, send a C-major chord from silence → verify gain ramps slowly over ~300 ms (at 30 ms still `< 0.25`, at 400 ms `> 0.85`), release chord → verify voice stays active and fades smoothly over ~400 ms (`> 0.05` at 150 ms, `IDLE` after 550 ms); verify `Scale` remains unaffected and default ADSR remains bit-identical!
2. **Full Build, Tests & Sanitizers:**
   - `make` (0 warnings)
   - `make test` (all core tests + `freeze_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` **95/95**, `offline_render`, `instance_render` green; zero baseline changes!)
   - `make test-dpf` (`dpf_adapter`, `dpf_presets`, `dpf_viz` 3/3 under ASan/UBSan)
   - ASan/UBSan & TSan on `pl_freeze_test` (0 findings)
   - Verify QuickBar `FREEZE` button interaction (holding QuickBar while `Freeze & Env` deck is open keeps `freezeHoldActive_ == true`!).
