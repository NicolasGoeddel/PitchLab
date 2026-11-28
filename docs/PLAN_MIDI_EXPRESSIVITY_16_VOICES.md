# Package M Implementation Plan — MIDI Expressivity (Velocity, Organic Mod-Wheel, Aftertouch, Independent Pitch-Wheel) & 16-Voice Polyphony

- **Target branch:** `feat/midi-expressivity-16-voices` (branched from `main` at `e63050d`)
- **Reference:** `docs/DSP_AUDIT_2026-11-26.md` (§4 Package M)
- **Prerequisite:** Packages A, B+B.1, C+C.1, D+D.1–D.4b, and E+E.1 are merged into `main`.
- **Rules (`AGENTS.md` — binding):**
  - Core DSP & MIDI (`src/core`, `src/dsp`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Keep `JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS=0` in `CMakeLists.txt` UNCHANGED!** (User explicitly chose LV2/Standalone for native MIDI CC/Pitch-Wheel/Aftertouch and rejected VST3's 2080 fake CC parameters.)
  - **Strict backwards compatibility & bit-identity:**
    - Never reorder or rename existing parameter IDs or Choice indices in `src/core/pl_params.c`. Append the 4 new parameters at the end of `PL_ParamId` and the descriptor table.
    - All new expressive controls start neutral at default (`velocityDepth = 0 %`, `aftertouchMode = 0 (Aus)`, `modWheel = 0`, `pitchWheel = center 8192`) and voices `0..7` keep identical allpass decorrelation coefficients (`0.22..0.64`) so `ab_null`, `offline_render`, and `instance_render` remain **100 % bit-identical**!
    - Update `tests/baseline/params_golden.txt`, `tests/params_test.c`, `docs/PARAMETERS.md` (to satisfy `parameters_doc_up_to_date`), and verify `vst3_param_probe` expected count (`0` MIDI CC params). Explicitly note the `params_golden.txt` update in the final report.
  - **Measure first (Step 0), then edit.** Do NOT touch `datasets/`, do NOT commit `tmp/*` or `build*/*`, and do NOT run `git push`.

---

## Step 0 — Baseline Check (before any edits in `src/`)

1. Verify current `main` baseline passes `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `state_host`, `vst3_param_probe`, `ab_null`, `offline_render`, `instance_render`, `unified_mode`, `p7_lifecycle`, `midi_in`, `bend_repro`.
2. Measure current memory footprint / prepare time & 16-voice idle overhead (8 voices currently) and record baseline in `tmp/pkg_m_before.txt`.

---

## Deliverable M.1 — 16-Voice Polyphony (`PL_MAX_VOICES = 16`)

**Files:** `src/dsp/pl_voice_pool.h`, `src/dsp/pl_voice_pool.c`, `src/core/pl_params.c`, `src/gui/PluginEditor.cpp`

1. Raise `#define PL_MAX_VOICES ( 16 )` in `src/dsp/pl_voice_pool.h` (was `8`).
2. Update `maxVoices` descriptor in `src/core/pl_params.c`:
   - Range `1.0 .. 16.0`, Default stays `4.0`, step `1.0` (ID `"maxVoices"` unchanged).
   - Ensure `PluginEditor.cpp` updates the `Max Voices` ComboBox/Slider range to `1..16` (and keeps proper attachment sync).
3. **Allpass stability & 0..7 bit-identity in `src/dsp/pl_voice_pool.c` (`ap_coef_for`):**
   - Previous linear formula `0.22f + 0.06f * voice` reaches `1.00` (unstable!) at voice `13`!
   - Replace with:
     ```c
     static float ap_coef_for(int voice)
     {
         if (voice < 0)
             return 0.0f;
         if (voice < 8)
             return 0.22f + 0.06f * (float)voice;  /* 0.22..0.64: bit-identical for voices 0..7 */
         return 0.67f + 0.03f * (float)(voice - 8); /* 0.67..0.88: strictly < 1.0 for voices 8..15 */
     }
     ```
4. Audit all fixed-size arrays/loops indexed by `PL_MAX_VOICES` across `src/dsp/pl_voice_pool.c`, `src/dsp/pl_poly_engine.c`, `src/dsp/pl_poly_swap.c`, `src/core/pl_instance.c` (and `tests/`) to ensure zero hardcoded `8`-voice assumptions remain (and verify idle voices consume `0` engine runs via `ctrSkipped`).

---

## Deliverable M.2 — New Host Parameters & Extended MIDI Input Pipeline

**Files:** `src/core/pl_params.h`, `src/core/pl_params.c`, `src/midi/pl_factor_resolver.h`, `src/PluginProcessor.cpp`, `src/core/pl_instance.{h,c}`, `src/gui/PluginEditor.{h,cpp}`, `docs/PARAMETERS.md`

### 1. Four New Descriptor Parameters (appended at end of `PL_ParamId` in `pl_params.h` / `pl_params.c`)
All four are real APVTS host parameters (automatable / persisted in DAW state):
- **`PL_PARAM_PITCH_WHEEL_RANGE`** — ID `"pitchWheelRange"`, Label `"Pitch-Wheel Range"`, `PL_PARAM_INT`, range `0..24`, default `2`, step `1`, unit `"st"`, automatable `0`, category `"MIDI"`:
  - Controls **incoming** MIDI Pitch-Wheel range in semitones (`0 = Aus`, `1..24 = ±N st`).
  - Completely **independent** from existing `"bendRange"` (`1..24 st`, default `2`), which now controls **MIDI Out** exclusively (update UI label of `"bendRange"` to `"MIDI Out Bend"` for clarity, keeping ID `"bendRange"` unchanged!).
- **`PL_PARAM_VELOCITY_DEPTH`** — ID `"velocityDepth"`, Label `"Velocity Depth"`, `PL_PARAM_FLOAT`, range `0.0..100.0`, default `0.0`, step `1.0`, unit `"%"`, automatable `1`, category `"MIDI"`:
  - Continuous velocity-to-volume depth (`0 % = Aus`, `100 % = volle Dynamik`).
- **`PL_PARAM_MOD_DEPTH_CENTS`** — ID `"modDepthCents"`, Label `"Mod Depth"`, `PL_PARAM_FLOAT`, range `0.0..200.0`, default `50.0`, step `1.0`, unit `"ct"`, automatable `1`, category `"MIDI"`:
  - Maximum pitch vibrato depth driven by Mod-Wheel (`CC1`) and Aftertouch (`Vibrato` mode): `0..200 cents` (`0 = Aus`, default `±50 ct`).
- **`PL_PARAM_AFTERTOUCH_MODE`** — ID `"aftertouchMode"`, Label `"Aftertouch"`, `PL_PARAM_CHOICE`, choices `{"Aus", "Lautstaerke", "Vibrato"}` (0..2), default `0` (`Aus`), automatable `0`, category `"MIDI"`.

*(Check `src/PluginProcessor.cpp` formatting helpers for `"%"`, `"ct"`, `"st"`, and ensure `PluginEditor.cpp` lays out all 4 new controls cleanly in the MIDI/Poly section without clipping or overlapping, expanding window height slightly if needed!)*

### 2. Extend `PL_MidiInEventType` (`src/midi/pl_factor_resolver.h`) & `PluginProcessor.cpp`
Add three new incoming MIDI event types (existing `1..5` unchanged):
- `PL_MIDIIN_MOD_WHEEL = 6` (`value = 0..127`, from CC1)
- `PL_MIDIIN_CHANNEL_PRESSURE = 7` (`value = 0..127`, from Channel Aftertouch)
- `PL_MIDIIN_POLY_AFTERTOUCH = 8` (`note = 0..127`, `value = 0..127`, from Polyphonic Key Pressure)

In `src/PluginProcessor.cpp::processBlock()`:
- Parse `msg.isController() && msg.getControllerNumber() == 1` → `PL_MIDIIN_MOD_WHEEL`, `ev.value = msg.getControllerValue()`.
- Parse `msg.isChannelPressure()` → `PL_MIDIIN_CHANNEL_PRESSURE`, `ev.value = msg.getChannelPressureValue()`.
- Parse `msg.isAftertouch()` → `PL_MIDIIN_POLY_AFTERTOUCH`, `ev.note = msg.getNoteNumber()`, `ev.value = msg.getAfterTouchValue()`.
- In `pl_instance.c` event-overflow prioritization (lines 1666–1674): treat `PL_MIDIIN_MOD_WHEEL`, `PL_MIDIIN_CHANNEL_PRESSURE`, `PL_MIDIIN_POLY_AFTERTOUCH` at the same lower priority tier as `PL_MIDIIN_PITCH_BEND` so Note-On/Off/Sustain/All-Notes-Off always take precedence under overload!

---

## Deliverable M.3 — Independent Incoming Pitch-Wheel Across ALL Modes (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`)

**Files:** `src/core/pl_instance.c`, `src/midi/pl_bend.{h,c}`

1. Route `PL_PARAM_PITCH_WHEEL_RANGE` (`0..24 st`, default `2`) to `pl_bend_set_range(&s->bend, range)` (and remove `pl_bend_set_range` from `PL_PARAM_BEND_RANGE`, which now drives `pl_midi_out_setBendRange` exclusively!).
   - Also update `s->bend` range block-locally from `bget(s, PL_PARAM_PITCH_WHEEL_RANGE)` or via `apply_param` so state restore & parameter changes take effect immediately.
2. **Apply Pitch-Wheel in ALL four Pitch Source modes (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`):**
   - Before the mode branch (`freeMode` / `refPolyMode` / `polyMode || monoPolyMode`), scan `sel[0..nSel-1]` for `PL_MIDIIN_PITCH_BEND` (updating `pl_bend_set_bend14(&s->bend, val)`), call `pl_bend_advance(&s->bend, nSamples)`, and compute `bendSemis = pl_bend_get_semis(&s->bend)`.
   - Add `bendSemis` onto `block_semitones(s)` in:
     - **`FREE`:** `pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis + bendSemis + (float)a4Comp)` (and snap factors when `pl_bend_is_active(&s->bend)`!).
     - **`REFERENCE`:** `pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis + bendSemis)` (and snap factors when `pl_bend_is_active(&s->bend)`!).
     - **`MIDI_MONO` / `MIDI_POLY`:** `pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis + bendSemis)` (already done, now unified!).
   - When `pitchWheelRange == 0`: `bendSemis == 0.0f` and `pl_bend_is_active(&s->bend) == 0` → zero effect, completely off.
   - When no Pitch-Wheel event has been received (`target14 == 8192`): `bendSemis == 0.0f` → 100 % bit-identical to existing renders!

---

## Deliverable M.4 — Continuous Velocity Depth, Organic Per-Voice Mod-Wheel Vibrato & Aftertouch

**Files:** `src/dsp/pl_voice_pool.{h,c}`, `src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`, `src/core/pl_instance.c`

### 1. Continuous Velocity-to-Volume (`velocityDepth`, `0..100 %`, Default `0 %`)
- Store `int velocity` (`1..127`, default `127`) and `int pendingVelocity` (for voice stealing) on `PL_Voice`.
- Compute voice velocity gain with musical quadratic curve + continuous depth `d = clamp(velocityDepth * 0.01f, 0.0f, 1.0f)`:
  ```c
  float vn = (float)clamp_int(vo->velocity, 1, 127) / 127.0f;
  float velGain = (1.0f - d) + d * (vn * vn);
  ```
  - At `d = 0 %`: `velGain == 1.0f` identically (bit-identical to legacy!).
  - At `d = 50 %`: `vel 127 -> 1.00 (0 dB)`, `vel 64 -> 0.627 (-4.1 dB)`, `vel 1 -> 0.500 (-6.0 dB)`.
  - At `d = 100 %`: `vel 127 -> 1.00 (0 dB)`, `vel 64 -> 0.254 (-11.9 dB)`, `vel 32 -> 0.063 (-24.0 dB)`.
- Smooth the effective expressive gain per voice (`exprGainCur` → `exprGainTarget`, `tau ~ 15–20 ms`, snapped cleanly on fresh Note-On / steal handoff so attacks start at the exact velocity gain without ramping from an old note's gain!).

### 2. Organic Per-Voice Mod-Wheel Vibrato (`CC1` + `modDepthCents`)
- Maintain smoothed `modWheel` (`0.0..1.0`, `tau ~ 20 ms`) on `PL_PolyEngine` (reset to `0.0` on prepare/reset/all-notes-off-panic? Reset on prepare/reset; keep current wheel position across normal notes, just like real synths!).
- Per voice `v ∈ [0..PL_MAX_VOICES-1]`, maintain a deterministic, slightly distinct vibrato LFO:
  - Rate: `lfoHz[v] = 5.0 + 0.08 * (double)v` (`5.00 .. 6.20 Hz` across 16 voices — subtle organic choir spread!).
  - Initial phase on `prepare`/`reset`: `lfoPhase[v] = 2.0 * PI * fmod((double)v * 0.61803398875, 1.0)` (golden-ratio phase stagger — 100 % deterministic, zero randomness, chords never wobble in lockstep!).
  - Advance `lfoPhase[v]` per block (`2 * PI * lfoHz[v] * nSamples / sampleRate`, wrapped to `[0, 2*PI)`).
  - Effective vibrato depth for voice `v`:
    - `effMod = modWheelCur;`
    - If `aftertouchMode == PL_AFTERTOUCH_VIBRATO (2)`: `effMod = max(effMod, voiceAtCur[v]);`
    - `vibSemis = (modDepthCents / 100.0) * effMod * sin(lfoPhase[v]);`
  - Apply `vibSemis` multiplicatively (`* exp2(vibSemis / 12.0)`) to voice `v`'s target factor inside `voice_target_factor()` in `pl_poly_engine.c`!
    - Because `voice_target_factor()` feeds ALL 4 engines (`VOCODER`, `PSOLA`, `PSYNC`, `WSOLA`) AND all 4 modes (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`), organic vibrato works everywhere automatically!
    - When `effMod == 0.0` (or `modDepthCents == 0.0`): `vibSemis == 0.0` → zero factor change, 100 % bit-identical!

### 3. Aftertouch (`aftertouchMode`: `0 = Aus`, `1 = Lautstaerke`, `2 = Vibrato`, Default `0 = Aus`)
- Track `channelPressure` (`0..1`) globally on `PL_PolyEngine` AND `polyAftertouch[v]` (`0..1`, reset to `0` on Note-On / Note-Off / All-Notes-Off) per voice `v` (matched by `vo->note == ev.note` for active/releasing voices).
- Per voice `v`, smooth `voiceAtTarget = max(channelPressure, polyAftertouch[v])` with `tau ~ 20 ms` into `voiceAtCur[v]`.
- Modes:
  - `0 (Aus)`: zero effect.
  - `1 (Lautstaerke)`: smooth musical crescendo from `velGain` upward:
    `exprGainTarget = velGain + (1.41421356f - velGain) * voiceAtCur[v];`
    - When `voiceAtCur == 0`: `exprGainTarget == velGain` (zero unwanted level drop when not pressing aftertouch!).
    - When `velGain == 0.25` (soft note) and aftertouch sweeps `0 → 1`: smoothly swells from `-12 dB` through `0 dB` up to `+3 dB`.
    - When `velGain == 1.0` (velocity off or max hit) and aftertouch sweeps `0 → 1`: smoothly swells `0 dB → +3 dB` (`1.414×`).
    - Multiply voice output by `exprGainCur` (and note: if `AUTO_AGC` is active, keep `voiceMix` behavior clean — `exprGain` scales each voice's contribution *before* voice summing so relative balance between soft & loud voices in a chord is always preserved!).
  - `2 (Vibrato)`: drives per-voice LFO vibrato depth (`effMod = max(modWheelCur, voiceAtCur[v])`).

---

## Tests & Verification Gate

### New Regression Suite: `tests/midi_expressivity_test.c` (register in `tests/CMakeLists.txt` with label `core`)
All audio-path tests wrapped in `PL_RT_GUARD` (`0` violations):
- **M1 — 16-Voice Polyphony & Stability:** Trigger 16 distinct MIDI notes simultaneously (`maxVoices = 16`): all 16 voices sound cleanly, output is finite and stable (including voices `8..15` allpass stability!), `rt_viol == 0`; with 0 notes held, all 16 voices are skipped (`ctrSkipped` increments, `ctrProcessed == 0`).
- **M2 — Continuous Velocity Depth (`0 %`, `50 %`, `100 %`):** Compare output RMS for `vel = 127` vs `vel = 64` vs `vel = 32`:
  - At `0 %`: identical RMS (`< 0.05 dB` diff).
  - At `50 %`: `vel = 64` is ~`-4.0 dB` below `vel = 127` (±`0.5 dB`).
  - At `100 %`: `vel = 64` is ~`-12.0 dB` and `vel = 32` is ~`-24.0 dB` below `vel = 127` (±`0.8 dB`).
- **M3 — Organic Per-Voice Mod-Wheel Vibrato (`CC1` + `modDepthCents`):**
  - Held 2-voice chord with `CC1 = 127`, `modDepthCents = 100`: detected pitch / voice factors oscillate around `±1.0 st` (`±100 ct`), and voice 0 vs voice 1 LFO offsets are measurably distinct (non-identical phases/rates, organic choir!).
  - With `CC1 = 0` or `modDepthCents = 0`: `0` modulation (`bit-identical` to neutral).
- **M4 — Aftertouch (`Aus`, `Lautstaerke`, `Vibrato` — Channel Pressure & Poly Aftertouch):**
  - `Aus`: pressure `127` causes `0` gain/pitch change.
  - `Lautstaerke`: soft note (`vel = 64`, `velocityDepth = 100 %`) swells cleanly (`+10..+15 dB`) under Poly Aftertouch `127` on its note while another held note stays quiet! Channel Pressure swells both. Click-free (`maxJump` bounded).
  - `Vibrato`: Channel Pressure / Poly Aftertouch `127` drives vibrato even with `CC1 = 0`.
- **M5 — Independent `pitchWheelRange` Across ALL Modes (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`):**
  - `pitchWheelRange = 0`: Pitch-Wheel `16383` causes `0` pitch change in all modes.
  - `pitchWheelRange = 7` + `pitchSemitones = +5`: Pitch-Wheel `16383` produces `+12 st` total (`2.0×`) in `FREE`, `MIDI_MONO`, and `MIDI_POLY`!
  - Changing `bendRange` (MIDI Out) from `2` to `12` does **NOT** alter incoming Pitch-Wheel shift when `pitchWheelRange = 2`!
- **M6 — 16-Voice CPU / Memory Sanity & RT-Guard:** `rt_viol == 0` across all events (`NoteOn`, `NoteOff`, `CC1`, `ChannelPressure`, `PolyAftertouch`, `PitchBend`, `Sustain`).

### Required Existing Tests, Docs & Builds
1. Update `tests/params_test.c`, `tests/baseline/params_golden.txt`, `docs/PARAMETERS.md`, and verify `parameters_doc_up_to_date`, `params_descriptor`, `params_contract`, `state_host`, and `vst3_param_probe` (`0` MIDI CC params, total = `pl_params_count() + 1` Bypass).
2. Verify bit-identical golden tests: `ab_null`, `offline_render`, `instance_render`, plus `package_e`, `package_d`, `package_c`, `wsola`, `unified_mode`, `p7_lifecycle`, `midi_in`, `midi_out`, `bend_repro`, `overload`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only build (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan on `pl_midi_expressivity_test`, `pl_params_test`, `pl_p7_lifecycle_test`.
6. Update `docs/STATUS.md` and `docs/DSP_AUDIT_2026-11-26.md`.
7. Clean local commits on `feat/midi-expressivity-16-voices` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
