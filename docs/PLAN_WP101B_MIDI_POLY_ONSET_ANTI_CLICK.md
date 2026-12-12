# Plan WP-101b: MIDI-Poly Note-On Anti-Click (4 ms Live-Gated Input Entry Fade & Missing Vocoder Reset)

**Branch:** `feat/package-wp101b-midi-poly-onset-anti-click` (branch off `main`)
**Dependencies:** WP-101 (`main` @ `a1ce773`), `pl_voice_pool`, `pl_poly_engine`, `sparta_pitch_shift`
**Host Parameters:** **0 new parameters** (`82` unchanged; `src/core/pl_params.c` and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Latency:** **0 ms** (`latency_matrix.txt` 100 % unchanged).

---

## 0. Root Cause & Phase-0 Empirical Evidence (Measured in `tmp/wp101b_*.c`)

Reproduced in `MIDI Poly` mode on continuous vocal singing + live MIDI Note-On triggers (Formant `Off` & `Preserve`):

1. **Input step discontinuity (`0 → live vocal peak`) into freshly zeroed per-voice DSP buffers (all 5 motors):**
   - When a voice starts from `IDLE` (fresh, reused, or post-steal) while the user is already singing, sample 0 entering the newly zeroed engine buffer (`wsola->inRing` + 4th-order AA filter, `sparta_pitchShift->gInFIFO`, `psola`/`psync`/`multires`, `lpc->invState`) jumps instantaneously from `0.0` to the live vocal sample `in[t]`.
   - Because `vo->gain` starts ramping during silent motor latency (fresh voice / post-steal) or slightly before a down-pitched WSOLA/Vocoder first grain arrives (`factor < 1.0` shifts WSOLA's first non-zero sample `+130` samples past `primeSamples = 1400`), that step edge reaches the output with `vo->gain > 0.25..1.0`:
     - **WSOLA (Formant Off, note on peak `in = +0.30`):** `+0.0000 → -0.0006 → +0.0101 → +0.0499` (**1.83×** steady-state max slope; **2.39×** on fresh start + Detector Sync). Same test on a zero-crossing (`in = 0.00`): **1.00×** (click-free).
     - **Phase Vocoder (Formant Off, reused voice):** **2.52×** impulse at onset (`+4751` samples).
2. **Missing `sparta_pitchShift_reset(vo->engine)` in `voice_reset_dsp_state()` (`src/dsp/pl_voice_pool.c` lines 253–270):**
   - `voice_reset_dsp_state()` resets `psola`, `psolaLpc`, `psync`, `psyncLpc`, `wsola`, `wsolaLpc`, `multires`, `multiresLpc`, and `lpc`, but **never calls `sparta_pitchShift_reset(vo->engine)`**.
   - On rapid re-trigger (`10 ms` after Note-Off) or voice steal in Phase Vocoder mode, stale `gInFIFO`/`gOutputAccum`/`gSumPhase` collides with the new note → measured **4.79×** click (`-0.0349 → -0.0759 → -0.0383`) on FastRetrig and **2.37×** on VoiceSteal.

---

## 1. Per-Voice 4 ms Live-Gated Half-Cosine Input Entry Fade (`src/dsp/pl_voice_pool.{h,c}`, `src/dsp/pl_poly_engine.c`)

### 1.1 Constant & `PL_Voice` Fields (`src/dsp/pl_voice_pool.h`)
1. Define the input anti-click fade length next to `PL_PRIME_FADE_MS` (approved at `4.0f` ms after P4 verification: `0.3522 < 0.5` with 30 % margin, vs. `0.5183` at `2.0f` ms):
   ```c
   /** WP-101b: kurze Eingangs-Einblendung (4 ms Halbkosinus) fuer jede frisch
    *  gestartete oder zurueckgesetzte Stimme. Verhindert die harte Sprungkante
    *  0 -> Live-Signal in frisch genullten Motor-Puffern/AA-Filtern (0 ms
    *  Zusatzlatenz, motor- und formantunabhaengig). */
   #define PL_VOICE_IN_FADE_MS  ( 4.0f )
   ```
2. Append two lightweight per-voice counters to `struct PL_Voice`:
   ```c
   /* WP-101b: Eingangs-Einblendzaehler (0..inFadeLen Samples; inFadePos >=
    * inFadeLen = durchgelaufen, 0 % Dauer-CPU). */
   int    inFadePos;
   int    inFadeLen;
   ```

### 1.2 Arming the Input Fade & Adding the Missing Vocoder Reset (`src/dsp/pl_voice_pool.c`)
1. In `pl_voice_pool_prepare()` (for every voice `v = 0..PL_MAX_VOICES - 1`):
   ```c
   {
       int fadeLen = (int)lround((double)PL_VOICE_IN_FADE_MS * 0.001
                                 * pool->sampleRate);
       if (fadeLen < 1)
           fadeLen = 1;
       vo->inFadeLen = fadeLen;
       vo->inFadePos = 0;
   }
   ```
2. In `voice_reset_dsp_state()` (~line 253):
   - Add the missing Phase Vocoder reset right alongside the other 4 motor resets:
     ```c
     if (vo->engine != NULL)
         sparta_pitchShift_reset(vo->engine);
     ```
     *(Verified: `sparta_pitchShift_reset` is 100 % allocation-/lock-free and preserves `hopPhaseOffset`, `formantMode`, `formantShift`, `formantMix`, and `formantScale`.)*
   - Arm the input fade:
     ```c
     vo->inFadePos = 0;
     ```
3. In every fresh-voice allocation site (when `!vo->ranSinceReset`, where `voice_reset_dsp_state()` is skipped because buffers are already zero):
   - `pl_voice_pool_note_on_vel()` (`freeV >= 0`, `else` branch of `if (vo->ranSinceReset)` ~line 1631): set `vo->inFadePos = 0;`.
   - `pool_alloc_slot_for_note()` (`freeV >= 0`, `else` branch of `if (vo->ranSinceReset)` ~line 1948): set `vo->inFadePos = 0;`.
   - `pl_voice_pool_set_harmony_voice()` (`!reuse`, `else` branch of `if (vo->ranSinceReset)` ~line 2676): set `vo->inFadePos = 0;`.
   - **Important:** Do **NOT** reset `vo->inFadePos` on in-place legato / harmony pitch retuning of an already-running voice (`reuse == 1` or MIDI Mono takeover), so legato/harmony transitions never dip!

### 1.3 Live-Signal-Gated 4 ms Half-Cosine Fade Before Per-Voice Engines (`src/dsp/pl_poly_engine.c`)
Track `float prevFramePeak;` on `PL_PolyEngine` (reset to `0.0f` in `prepare()`/`reset()`, updated after the `for (v = 0; v < nV; v++)` loop to `max_{0..127} |voiceIn[i]|`). Inside the per-voice frame loop (right after `if (!pl_voice_pool_voice_needs_process(eng->pool, v)) continue;`, and **strictly AFTER** `pl_lpc_shared_process()` so shared LPC analysis is undisturbed):

- If `vo->inFadeLen > 0 && vo->inFadePos == 0 && eng->prevFramePeak <= 1.0e-4f` (`-80 dBFS`, i.e., cold start from silence / sample-0 Dirac impulse / key held before singing): immediately disarm (`vo->inFadePos = vo->inFadeLen;`) and pass `voiceIn` untouched (preserves 100 % bit-identity on all cold-start / sample-0 impulse tests).
- Otherwise, while `vo->inFadePos < vo->inFadeLen`, apply the `4 ms` (`192` samples @ `48 kHz`) half-cosine fade (`0.5 - 0.5 * cos(pi * ph)`) into stack scratch `vInFadeBuf[PL_POLY_FRAME_SIZE]` and pass `vIn` to all 5 motor branches.

Replace `voiceIn` with `vIn` in **all 5 motor branches inside that `for (v = 0; v < nV; v++)` loop**:
- **PSOLA** (`lpcIn[0] = vIn`, `pin[0] = vIn`, `warmInRms`/`removeGain` fallback `vIn`, non-LPC `pin[0] = vIn`)
- **PSYNC** (`lpcIn[0] = vIn`, `pin[0] = vIn`, `warmInRms`/`removeGain` fallback `vIn`, non-LPC `pin[0] = vIn`)
- **WSOLA** (`lpcIn[0] = vIn`, `pin[0] = vIn`, `pl_wsola_voice_process_with_ref(..., vIn, ...)`, `warmInRms`/`removeGain` fallback `vIn`, non-LPC `pin[0] = vIn`)
- **Multi-Res** (`lpcIn[0] = vIn`, `pin[0] = vIn`, `warmInRms`/`removeGain` fallback `vIn`, non-LPC `pin[0] = vIn`)
- **Phase Vocoder** (`sparta_pitchShift_apply(vo->engine, frameF, PL_POLY_FRAME_SIZE, (float*)vIn, eng->voiceFrame[0])`)

Keep `pl_lpc_shared_process(lpcShared, &voiceIn, ...)` at line 2909 on the **un-faded** `voiceIn`.

---

## 2. Approved Reference & Test Updates (User-Approved Side Effect)

Because the live-gated `4 ms` fade only activates when live audio was present in the preceding frame:
- **100 % bit-identical (untouched):**
  - `tests/baseline/ab_null*`, `tests/baseline/latency_matrix.txt`, `tests/baseline/params_golden.txt`, `tests/router_test.c` (R3), `factor_source` (S7), `poly` (P6), `poly_reinit` (Q1), `unified_mode`, `free_mode`, and the `mono_unity` / `mono_seven` rows of `offline_render.txt` & `instance_render.txt`.
- **Intentionally updated (user-approved):**
  - `tests/baseline/offline_render.txt` & `tests/baseline/instance_render.txt`: only `poly_midi` and `mix_drywet` (where Note 72 starts mid-signal at sample `512`/`1024` and now receives the click-free `4 ms` entry fade; steady-state RMS `0.282842716` unchanged).
  - `tests/poly_test.c` P4: silence-floor gate raised from `1e-9` (`-180 dBFS`, denormal floor) to `1e-5` (`-100 dBFS`) so the clean zero reset from `sparta_pitchShift_reset()` does not divide by denormals; click-ratio threshold `0.5` remains strictly untouched (`P4 = 0.3522 < 0.5`).

---

## 3. New Unit Test & Verification

### 3.1 New Pure-C11 Test: `tests/midi_poly_onset_test.c`
Register in `tests/CMakeLists.txt` as `pl_midi_poly_onset_test` (`ctest` name `midi_poly_onset`, label `core`, links `pl_instance pl_dsp m`, `pl_add_rt_guard`). Verify:
- **MO1 — WSOLA (Formant Off & Preserve) peak-phase Note-On (fresh + reused, up-pitch, unity, down-pitch `-7 st`, + `DetSync=Auto`):**
  - Continuous 150 Hz vocal triggered at peak amplitude (`|in[on]| >= 0.25`).
  - Max 1-sample step in the first `25 ms` around onset is `<= 1.25×` steady-state max step (previously `1.83×..2.39×`), and the first 16 samples after `firstNZ` ramp smoothly with no impulse spike.
- **MO2 — Phase Vocoder (Formant Off & Preserve) peak-phase Note-On (fresh + reused, down-pitch `-7 st`):**
  - Max 1-sample step around onset is `<= 1.35×` steady-state max step (previously `2.52×`).
- **MO3 — Phase Vocoder Rapid Re-Trigger (`10 ms` after Note-Off) & Voice Steal:**
  - Verifies the new `sparta_pitchShift_reset()` eliminates the `4.79×` FastRetrig / `2.37×` VoiceSteal collision click (`<= 1.40×` steady-state max step, zero NaN/Inf).
- **MO4 — PSOLA / PSYNC / Multi-Res peak-phase Note-On:**
  - Clean finite onset across all remaining motors (`0` NaN/Inf, bounded onset slope).
- **MO5 — Legato / Mono-Takeover non-regression & RT-Guard:**
  - In-place MIDI Mono legato transition does NOT dip to zero (`inFadePos` not re-armed on in-place retune).
  - `pl_rt_guard` reports `0` allocations and `0` locks across all Note-On/Off/Steal cycles on both WSOLA and Phase Vocoder.

### 3.2 Full Regression Check
1. Core build & tests (`build-core`, `PL_WITH_JUCE=OFF`, `ctest --test-dir build-core -L core --output-on-failure`):
   - Verify `midi_poly_onset` PASS, `ab_null`, `offline_render`, `latency_matrix`, `params_contract`, `parameters_doc_up_to_date`, `core_include_hygiene`, `staccato_dynamics`, `poly_portamento`, `voice_unison`, `formant_depth_shift`, `router`, `instance_render`, `unified_mode`, `free_mode` all PASS (only the 5 documented pre-existing altlasten `psync_mod`, `psola_shift`, `psola_mix`, `package_d`, `package_e` unchanged).
2. DPF build & tests (`make dpf`, `make test-dpf`, plus `dpf_viz` and `dpf_presets` in `build-dpf-test`).
3. Do NOT edit `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (updated during review/merge). Commit cleanly on `feat/package-wp101b-midi-poly-onset-anti-click` and do NOT run `git push`.
