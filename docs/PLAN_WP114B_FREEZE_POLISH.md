# WP-114b — Audio Freeze Polish: Seamless Loops, Hold-to-Sample UX, Live Pitch Follow, Waveform & Proportional ADSR

## Context & Goal

Follow-up polish directly on the existing feature branch **`feat/wp114-audio-freeze`** (before merging to `main`), addressing all six findings from the user's real-world DAW & controller listening test and backed by Step 0 offline measurements (`tmp/eval_freeze_loops.c` on synthetic 220 Hz vowel and real vocals from `datasets/Nicolas Amazing Grace.wav`).

### Step 0 Measurement Findings (Already Verified in `tmp/eval_freeze_loops.c`)

1. **Why old `Phase Loop` had an audible loop thump:** It used equal-power `cos/sin` weights on phase-aligned coherent audio, causing a **`+3.0 dB` loudness swell** (`RMS span 3.61 dB`, `std 1.16 dB`) on every loop wrap.
2. **Why old `Ping-Pong` sounded hard / choppy:** It replaced the turnaround crossfade with raw 1-sample waveform reflection, causing a **20× second-difference slope-reversal click** (`maxD2/rms 0.158` vs. `0.008`) and **`89.9 ct`** pitch wobble on real vocals.
3. **Why naive start-aligned crossfades dipped on real vocals:** Aligning phase at sample `0` of a long crossfade allows natural vocal vibrato to drift out of phase by the crossfade midpoint (`u = 0.5`).
4. **Validated solution (`eval_freeze_loops` v3):**
   - **Center-aligned phase correlation** (aligning at `xf/2` where overlap weight peaks) + **exact energy-preserving raised-cosine crossfade**:
     $$h_{\text{in}} = \tfrac{1}{2}(1 - \cos(\pi u)), \quad h_{\text{out}} = 1 - h_{\text{in}}, \quad w_{\text{out,in}} = \frac{h_{\text{out,in}}}{\sqrt{h_{\text{out}}^2 + h_{\text{in}}^2 + 2\rho\, h_{\text{out}} h_{\text{in}}}}$$
     (exact `0.0 dB` RMS flatness for every correlation `rho` from `+1.0` coherent down to `-0.5`!).
   - **New default `Smooth Pad` mode** (WSOLA-style Rate-0 wandering phase-aligned overlapping Hann grains + per-grain RMS leveling):
     - Synthetic 220 Hz vowel: `RMS span 0.73 dB (std 0.22 dB)`, `maxD2/rms 0.008`, `f0 std 0.1 ct`.
     - Real vocal (`Nicolas Amazing Grace`, 250 ms): `RMS std` cut in half (`1.16 → 0.63 dB`), `f0 std` cut by 2.6× (`89.9 → 35.1 ct`).
     - Real vocal (`Nicolas Amazing Grace`, 500 ms): `RMS span 4.15 → 2.81 dB` (`std 0.82 → 0.45 dB`), `f0 std 20.1 → 14.9 ct`.
   - **New `Ping-Pong` v3** (center-aligned forward↔reverse crossfade + energy-preserving weights): `maxD2/rms 0.158 → 0.008` (20× click reduction!), `RMS span 0.68 dB` on tonal vowel.
   - **New `Phase Loop` v3** (center-aligned forward crossfade + energy-preserving weights): `RMS span 3.61 → 0.65 dB` (`std 1.16 → 0.22 dB`), `f0 std 0.0 ct` on tonal vowel.

---

## Hard Constraints (`AGENTS.md`)

- **Branch:** Continue on **`feat/wp114-audio-freeze`** (commit on top of `9251510`). Do **not** merge to `main` and do **not** `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`, `build-dg/`, `third_party/`, or audio baseline files (`offline_render.txt`, `instance_render.txt`, `ab_null`).
- **Parameter contract:** `PL_PARAM_COUNT` stays **`95`** (indices `0..83` remain 100 % unchanged; we refine only the new WP-114 indices `84..94` before merging to `main` and update those lines in `tests/baseline/params_golden.txt`).
- **Zero extra latency (`0 ms`)**, **100 % bit-identical bypass** at defaults, **zero audio-thread allocations/locks/logs/large `memcpy`**.
- **Do NOT commit anything from `tmp/`.**

---

## File-by-File Specification

### 1. Refined Parameters (`84..94`, still `PL_PARAM_COUNT = 95`): `src/core/pl_params.{h,c}`

Keep indices `0..83` untouched. Refine indices `84..94` as follows (Retro mode and `freezePhraseSec` removed; `freezePitchFollow` added in slot `86`; `freezeXfadeMs` becomes percentage `freezeXfadePct` in slot `87`; `sustainMode` simplified to 2 choices):

| Index | Enum ID | `id` | Label | Type | Range | Default | Step | Auto | Unit | Target | Choices |
|---:|---|---|---|---|---|---|---:|---:|---|---|---|
| 84 | `PL_PARAM_FREEZE_ACTIVE` | `freezeActive` | `Freeze` | `BOOL` | `0..1` | `0` | `1` | `1` | `""` | `POLY_ENGINE` | — |
| 85 | `PL_PARAM_FREEZE_MODE` | `freezeMode` | `Freeze Mode` | `CHOICE` | `0..2` | `0` | `1` | `0` | `""` | `POLY_ENGINE` | `Smooth Pad`, `Phase Loop`, `Ping-Pong` |
| 86 | `PL_PARAM_FREEZE_PITCH_FOLLOW` | `freezePitchFollow` | `Pitch Follow` | `CHOICE` | `0..1` | `0` | `1` | `0` | `""` | `FACTOR_RESOLVER` | `Frozen`, `Live Input` |
| 87 | `PL_PARAM_FREEZE_XFADE_PCT` | `freezeXfadePct` | `Loop Crossfade` | `FLOAT` | `2.0..50.0` | `30.0` | `1.0` | `1` | `"%"` | `POLY_ENGINE` | — |
| 88 | `PL_PARAM_FREEZE_AUTO_LEVEL` | `freezeAutoLevel` | `Auto Level` | `BOOL` | `0..1` | `1` | `1` | `1` | `""` | `POLY_ENGINE` | — |
| 89 | `PL_PARAM_SUSTAIN_MODE` | `sustainMode` | `Sustain Pedal (CC64)` | `CHOICE` | `0..1` | `0` | `1` | `0` | `""` | `FACTOR_RESOLVER` | `Hold Notes`, `Freeze` |
| 90 | `PL_PARAM_FREEZE_MIDI_CC` | `freezeMidiCc` | `Freeze MIDI CC` | `INT` | `0..119` | `0` | `1` | `0` | `""` | `FACTOR_RESOLVER` | — |
| 91 | `PL_PARAM_ENV_ATTACK_MS` | `envAttackMs` | `Env Attack` | `FLOAT` | `0.0..2000.0` | `0.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |
| 92 | `PL_PARAM_ENV_DECAY_MS` | `envDecayMs` | `Env Decay` | `FLOAT` | `0.0..2000.0` | `0.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |
| 93 | `PL_PARAM_ENV_SUSTAIN_PCT` | `envSustainPct` | `Env Sustain` | `FLOAT` | `0.0..100.0` | `100.0` | `1.0` | `1` | `"%"` | `POLY_ENGINE` | — |
| 94 | `PL_PARAM_ENV_RELEASE_MS` | `envReleaseMs` | `Env Release` | `FLOAT` | `20.0..4000.0` | `20.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |

Update `tests/baseline/params_golden.txt` (lines `85..95`) and regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py`.

---

### 2. Upgraded DSP Loop Engine: `src/dsp/pl_freeze.{h,c}`

**Modes (`PL_FreezeMode`):**
```c
typedef enum {
    PL_FREEZE_MODE_SMOOTH_PAD = 0, /* Default: wandering phase-aligned overlapping grains */
    PL_FREEZE_MODE_PHASE_LOOP = 1, /* Forward center-aligned seamless loop */
    PL_FREEZE_MODE_PING_PONG  = 2, /* Forward<->reverse center-aligned phase-matched loop */
    PL_FREEZE_MODE_COUNT      = 3
} PL_FreezeMode;
```

**Key Constants:**
- `PL_FREEZE_HOLD_MIN_MS (180.0f)`: hold threshold separating short tap (`< 180 ms` → clear/no-op) from sample capture (`>= 180 ms` → commit & loop).
- `PL_FREEZE_MAX_SEC (8.0)`: maximum recording duration (auto-commits seamlessly at 8.0 s).
- `PL_FREEZE_WAVE_BINS (128)`: pre-allocated min/max waveform preview bins.

**Exact DSP Algorithms (matching Step 0 validated prototype `tmp/eval_freeze_loops.c`):**

1. **Exact Energy-Preserving Crossfade Helper:**
   ```c
   static void freeze_energy_xfade(float u, float rho, float* wOut, float* wIn)
   {
       const float cu = freeze_clampf(u, 0.0f, 1.0f);
       const float cr = freeze_clampf(rho, -0.5f, 1.0f);
       const float hIn  = 0.5f - 0.5f * cosf(PL_FREEZE_PI_F * cu);
       const float hOut = 1.0f - hIn;
       const float denom = sqrtf(hOut * hOut + hIn * hIn
                                 + 2.0f * cr * hOut * hIn + 1.0e-12f);
       *wOut = hOut / denom;
       *wIn  = hIn  / denom;
   }
   ```
2. **Mode 0 — `Smooth Pad` (WSOLA-style Rate-0 Wandering Overlapping Grains):**
   - Grain hop `H`: maps `xfadePct` (`2..50 %`) smoothly to `25..90 ms` (`hopMs = 25.0f + ((xfadePct - 2.0f) / 48.0f) * 65.0f`), clamped to `[256, loopLen / 3]`; grain length `grainLen = 2 * H`.
   - Two alternating grains `g = 0, 1` offset by `H` samples (`gAge[0] = 0`, `gAge[1] = H`).
   - Whenever a grain reaches `grainLen`, respawn it:
     - Advance deterministic wandering anchor `wander` inside `[0.10 .. 0.90]` of `maxStart = loopLen - grainLen` with gentle deterministic xorshift jitter (`±0.08`) so no rigid periodic loop rhythm forms.
     - Search `anchor ± searchMax` (`searchMax = min(22 ms, maxStart / 2)`) for the position maximizing **center-of-overlap normalized correlation** against the currently active grain (`refPos + cOff` vs. `candidate + cOff`, where `cov = min(H, 512)`, `cOff = (H - cov) / 2`), 2-stage coarse stride 4 → fine stride 1.
     - Compute per-grain RMS `rG` (over `grainLen`, strided by 4 if `grainLen > 1024`) and set `gGain[g] = clamp(loopRms / rG, 0.5f, 2.0f)` so natural crescendos/decrescendos inside the recorded vowel stay rock-solid flat!
     - Store `gCorr[g] = bestC` and mix `out = sOut * gGain[outG] * wOut + sIn * gGain[inG] * wIn` using `freeze_energy_xfade(u, gCorr[inG], &wOut, &wIn)`.
   - Telemetry: report `playPos01` = primary grain position `(gStart[inG] + gAge[inG]) / loopLen` and `playPos2` = outgoing grain position `(gStart[outG] + gAge[outG]) / loopLen` (for dual-cursor waveform visualization!).
3. **Mode 1 — `Phase Loop` (Forward Center-Aligned Loop):**
   - `xfLen = clamp(round(xfadePct * 0.01 * loopLen), 64, loopLen / 2)`.
   - Search `delta` in `[-searchMax .. 0]` (`searchMax = min(25 ms, loopLen / 4)`) maximizing normalized correlation **centered at `cOff = (xfLen - cov) / 2`** (`cov = min(xfLen, 1024)`) between head `[cOff .. cOff + cov)` and tail `[nomPeriod + delta + cOff .. + cov)`.
   - Blend tail `[eff - xfLen .. eff)` with head `[0 .. xfLen)` via `freeze_energy_xfade(u, bestCorr, &wO, &wI)`, then wrap `playPhase` to `xfLen` (sample-exact continuity, zero `+3 dB` bump!).
   - Report `playPos2 = -1.0f` (single cursor).
4. **Mode 2 — `Ping-Pong` (Center-Aligned Phase-Matched Forward ↔ Reverse):**
   - `xfLen = clamp(round(xfadePct * 0.01 * loopLen), 64, loopLen / 3)`.
   - Search both turnarounds (`hiRevStart` near `loopLen - 1`, `loFwdStart` near `0`, `searchMax = min(22 ms, loopLen / 6)`) maximizing **center-aligned reverse correlation** (`norm_corr_rev` at `cOff = (xfLen - cov) / 2`, `cov = min(xfLen, 768)`).
   - 4-state playback (`0=fwd`, `1=hi xfade`, `2=rev`, `3=lo xfade`) using `freeze_energy_xfade(u, hiCorr/loCorr, &wO, &wI)` — 100 % click-free, zero slope kink, zero −3 dB dip!
   - Report `playPos2 = -1.0f`.
5. **Live Mode & Crossfade Switching While Frozen:**
   - Changing `freezeMode` or `freezeXfadePct` while already `FROZEN` re-initializes the playback geometry on the existing `playBuf` smoothly (without discarding the captured audio!).
6. **Unified Hold-to-Sample State Machine (`pl_freeze_trigger_edge(f, down)`):**
   - Track `wasFrozenBeforeRec` when entering `RECORDING`.
   - On **press (`down = 1`)**:
     - Remember `wasFrozenBeforeRec = (f->state == PL_FREEZE_STATE_FROZEN)`.
     - Enter `PL_FREEZE_STATE_RECORDING`, reset `recStartAbs = f->liveTotal`, `recLen = 0`, reset live waveform preview bins.
     - While recording, fade `mixEnv` down to `0.0f` over `15 ms` (live through so the singer hears themselves cleanly while sampling!).
   - On **release (`down = 0`)**:
     - If `f->state != PL_FREEZE_STATE_RECORDING`, ignore.
     - If `recLen < round(PL_FREEZE_HOLD_MIN_MS * 0.001 * sr)` (`< 180 ms`):
       - **Short tap!** Call `pl_freeze_unfreeze(f)` — clears the buffer if previously frozen, or stays cleanly in `LIVE` if previously live!
     - Else (`recLen >= 180 ms`):
       - Commit captured segment `[recStartAbs, recStartAbs + recLen)` via `freeze_commit_loop()` → enters `PL_FREEZE_STATE_FROZEN`!
   - **Auto-commit at `8.0 s`**: if `recLen >= cap - 256` while held, automatically commit and enter `FROZEN`.
   - **Clean Unfreeze State Reset (fixes stale UI bar & stale `+18.1 dB` bug!):**
     - In `pl_freeze_unfreeze(f)`: transition `state = PL_FREEZE_STATE_LIVE`, ramp `mixEnv → 0`, and once `mixEnv <= 0.0f` (and immediately for UI getters when `state == LIVE`), report `loopSec = 0.0f`, `playPos01 = 0.0f`, `playPos2 = -1.0f`, `normGain = 1.0f`, and zero waveform bins!
7. **Waveform Preview Bins (`128` min/max floats, zero alloc):**
   - On `freeze_commit_loop()`: scan `playBuf[loopOrigin .. +loopLen)` with stride `max(1, loopLen / 2048)` to populate `waveMin[128]` and `waveMax[128]` (`< 10 µs` once on commit).
   - While `RECORDING`: update the active bin `bin = clamp((int)(recLen * 128 / maxRecSamples), 0, 127)` incrementally per sample so the waveform visibly grows left-to-right while holding!
   - Public getter: `int pl_freeze_get_waveform(const PL_Freeze* f, float* outMin, float* outMax, int maxBins);` plus `float pl_freeze_get_play_pos2(const PL_Freeze* f);` and `float pl_freeze_get_xfade_eff_ms(const PL_Freeze* f);`.

---

### 3. Unified Trigger & Live Pitch Follow in `PL_Instance` (`src/core/pl_instance.{h,c}`)

1. **Unified Hold-to-Sample Trigger across ALL 4 Input Sources:**
   - **DAW-mapped `PL_PARAM_FREEZE_ACTIVE` (`freezeActive`):**
     - Detect edges `0 → 1` (`down = 1`) and `1 → 0` (`down = 0`) in `pl_instance_process()` and drive the **exact same** `pl_freeze_trigger_edge(s->freeze, down)`!
     - **Important:** When `freezeActive` is mapped to a momentary MIDI controller button in the DAW, pressing & holding sends `1.0` (starts sampling!) and releasing sends `0.0` (commits loop if `>= 180 ms`, or clears if `< 180 ms`!).
     - Also handle explicit UI Clear (`pl_instance_freeze_ui_clear(s)` atomic request) so a dedicated `×` Clear button works immediately regardless of hold timing.
   - **UI `HOLD TO SAMPLE` / QuickBar `FREEZE` button:** drives `pl_instance_freeze_ui_hold(s, down)` → same `pl_freeze_trigger_edge(s->freeze, down)`.
   - **`Sustain Pedal (CC64)` when `sustainMode == 1` (`Freeze`):** consumes `PL_MIDIIN_SUSTAIN` (releases any previously sustained MIDI notes on mode switch) and drives `pl_freeze_trigger_edge(s->freeze, val >= 64)`.
   - **`Freeze MIDI CC` (`freezeMidiCc` 1..119):** drives `pl_freeze_trigger_edge(s->freeze, val >= 64)`.
   - Combine the 4 momentary sources cleanly with OR-semantics (`anyHoldDown = paramDown || uiHoldDown || cc64FreezeDown || ccFreezeDown`) and trigger `pl_freeze_trigger_edge()` on rising/falling edges of `anyHoldDown`! (Plus explicit `uiClearPending` calls `pl_freeze_unfreeze()` directly.)

2. **`Pitch Follow` (`PL_PARAM_FREEZE_PITCH_FOLLOW`: `0 = Frozen`, `1 = Live Input`):**
   - **Capture `capturedF0` during recording:**
     - While `pl_freeze_get_state(s->freeze) == PL_FREEZE_STATE_RECORDING`: whenever `s->detector` produces a voiced frame (`res.voiced && res.f0 > 20.0f`), accumulate `recLogF0Sum += log2f(res.f0) * res.rms` and `recLogF0Weight += res.rms`.
     - When transitioning `RECORDING → FROZEN`: compute `s->freezeCapturedF0 = (recLogF0Weight > 1e-6f) ? powf(2.0f, recLogF0Sum / recLogF0Weight) : lastValidDetF0`. (Fallback to `220.0f` only if completely unvoiced.)
     - Reset `s->freezeCapturedF0 = 0.0f` when returning to `LIVE`.
   - **When `freezeActiveNow && freezePitchFollow == 1` (`Live Input`) && `s->freezeCapturedF0 > 20.0f`:**
     - **Detector input:** Feed **`s->liveDryScratch`** (live microphone!) into `s->detector` instead of `s->freezeScratch`!
     - **Track live pitch cleanly:** Maintain `s->freezeLiveLastF0` (updated whenever `s->frame.voiced && s->frame.f0 > 20.0f`, initialized to `s->freezeCapturedF0` on freeze start so silence before singing stays at unison `1.0`).
     - **Exact pitch factor compensation per mode (so the frozen vowel actually lands on the live-followed notes!):**
       - **`Scale` & `MIDI Chord`:** `pl_harmony_resolve_ex()` runs on `liveInputMidiF` (from `liveF0`) as usual, producing `targetMidi[v]` and `factor[v]` (which was computed as `f(target)/liveF0`). Multiply every voice factor by **`liveF0 / s->freezeCapturedF0`** (clamped `[0.125, 16.0]`) so `factor_final = (f(target)/liveF0) * (liveF0/capturedF0) = f(target) / capturedF0`! This preserves `Follow Vibrato`, `Snap %`, `Pitch Pull`, and `Glide` on the live melody while shifting the frozen vowel to the exact target pitches!
       - **`Free` & `Fixed Stack`:** Multiply voice factor (or add `12 * log2(liveF0 / capturedF0)` semitones to the master pitch offset!) so singing a melody makes the frozen vowel / fixed stack choir follow your sung melody!
       - **`MIDI Poly` & `MIDI Mono`:**
         - In `Snap to Note` (`PL_REF_SNAP_TO_NOTE`): pass `s->freezeCapturedF0` to `pl_poly_swap_set_detected_f0_ex()` (since concert-pitch MIDI notes must divide by the frozen source's actual F0!).
         - In `Follow Input` (`PL_REF_FOLLOW_INPUT`): pass `s->freezeCapturedF0` as base F0 AND add `12 * log2(liveF0 / capturedF0)` (or round-to-note delta) so live melody transposes the MIDI chord!
         - In `Fixed Root` (`PL_REF_FIXED_A4`): unchanged (no pitch detector dependency).
       - **`Sidechain` (`Input 2`):** `refTrack` divides `f0_2` by `s->freezeCapturedF0` (follows Input 2 bass using the frozen vowel!).
   - **When `freezePitchFollow == 0` (`Frozen`, Default):**
     - `s->detector` reads `s->freezeScratch` exactly as in WP-114.

3. **UI Telemetry Extensions (`PL_UiState` in `pl_instance.h` & `DpfTelemetryBridge.hpp`):**
   - Add `float freezePlayPos2;` (`-1.0f` when single cursor), `float freezeXfadeEffMs;`, `float freezeCapturedF0;`, `float freezeWaveMin[PL_FREEZE_WAVE_BINS];`, `float freezeWaveMax[PL_FREEZE_WAVE_BINS];` (copied into `DpfTelemetryBridge` atomically via seqlock/snapshot or relaxed float array guarded by a monotonic `uint32_t waveSeq` counter — 0 % allocation, 0 locks!).

---

### 4. Redesigned Zero-Scroll UI & Proportional ADSR (`hosts/dpf/`)

1. **`hosts/dpf/PitchLabDpfUIDeckFreeze.cpp` — Left Card (`Audio Freeze / Vocal Synth`):**
   - **No scrollbar** at `1140×800` OR `760×640`! Remove the clipped bottom explanatory paragraph (keep it in `?` Help modal).
   - **Top Waveform Canvas (`64 px` normal / `48 px` compact):**
     - Draws 128 vertical min–max waveform bars (`ImDrawList::AddLine` / `AddRectFilled`) in cyan (`FROZEN`) or amber (`SAMPLING`, growing left-to-right), or dim center axis (`LIVE THRU`).
     - When `FROZEN`: draws subtle translucent highlight for the crossfade zone (`Phase Loop` / `Ping-Pong`) or active grain span (`Smooth Pad`), plus crisp moving **playhead cursor** line (`playPos01`, plus soft secondary cursor `playPos2` in `Smooth Pad`).
     - Overlay top-left: `LIVE THRU` / `SAMPLING 1.2 s` / `FROZEN 0.85 s · C3` (shows captured note if valid!). Overlay top-right: `Auto +4.2 dB` when frozen (`0.0 dB` when live — never stale!).
   - **Row 1 (Combined Freeze Action + Mode Buttonband on ONE row):**
     - Left (~34 %): Momentary hold button **`HOLD TO SAMPLE`** (amber `REC 0.8s` while held, cyan `FROZEN` when active; press+hold `>= 180 ms` samples, release loops, quick tap `< 180 ms` clears) + compact `×` clear button right next to it when frozen!
     - Right (~64 %): 3-way **Segmented Buttonband** for `PL_PARAM_FREEZE_MODE`: **`Smooth Pad` | `Phase Loop` | `Ping-Pong`** (replaces the ComboBox dropdown!).
   - **Row 2 (`Loop Crossfade` slider):**
     - `PL_PARAM_FREEZE_XFADE_PCT` (`2..50 %`), showing `%` + live effective `ms` when frozen (e.g. `30 % (75 ms)` or `30 %` when live).
   - **Row 3 (Compact dual 2-way toggle row — ONE row for both!):**
     - Left half: `Auto Level` (`Off | On`, `PL_PARAM_FREEZE_AUTO_LEVEL`) with `?` help dot.
     - Right half: `Pitch Follow` (`Frozen | Live In`, `PL_PARAM_FREEZE_PITCH_FOLLOW`) with `?` help dot.
2. **`hosts/dpf/PitchLabDpfUIDeckFreeze.cpp` — Right Card (`Voice Envelope (ADSR)`):**
   - Keep the 4 sliders (`Env Attack`, `Env Decay`, `Env Sustain`, `Env Release`).
   - **Fix ADSR curve preview to be strictly proportional in milliseconds:**
     ```cpp
     const float aMs = clampf(values[PL_PARAM_ENV_ATTACK_MS], 0.0f, 2000.0f);
     const float dMs = clampf(values[PL_PARAM_ENV_DECAY_MS], 0.0f, 2000.0f);
     const float rMs = clampf(values[PL_PARAM_ENV_RELEASE_MS], 20.0f, 4000.0f);
     const float s01 = clampf(values[PL_PARAM_ENV_SUSTAIN_PCT] * 0.01f, 0.0f, 1.0f);
     const float sustainRefMs = std::max(250.0f, 0.25f * (aMs + dMs + rMs));
     const float totalMs = aMs + dMs + sustainRefMs + rMs;
     const float wa = aMs / totalMs;           /* 0.0 at Attack = 0 ms -> vertical jump! */
     const float wd = dMs / totalMs;           /* 0.0 at Decay  = 0 ms -> instant! */
     const float ws = sustainRefMs / totalMs;
     const float wr = rMs / totalMs;
     ```
   - Draw a subtle translucent fill under the curve (`ac(t.violet, 0.14f)`) and small crisp vertex dots at the A/D/S/R transitions so `Attack = 0 ms` clearly shows an instantaneous vertical jump to 100 %!
   - Remove verbose bottom paragraph if it risks scrolling at `760×640` (keep concise 1-line note or `?` help).
3. **QuickBar (`hosts/dpf/PitchLabDpfUIChrome.cpp`):**
   - `FREEZE` button beside Pitch/Offset uses the unified **Hold-to-Sample** interaction (`IsItemActive()` / press+release → `uiSetFreezeHold(true/false)`), showing `FREEZE` (idle), amber `REC 0.9s` (holding), or cyan `FROZEN` (looping; quick tap clears, hold re-samples).
4. **Help & Parameter Coverage:**
   - Update `PitchLabDpfUIHelp.cpp` and `PitchLabDpfUIControls.cpp` for the refined parameter IDs (`PL_PARAM_FREEZE_PITCH_FOLLOW`, `PL_PARAM_FREEZE_XFADE_PCT`, updated choices).
   - Ensure `tests/ui_param_coverage.py` passes **95/95** cleanly (note: `PL_PARAM_FREEZE_ACTIVE` must remain referenced in `PitchLabDpfUIDeckFreeze.cpp` or `PitchLabDpfUIChrome.cpp` so `ui_param_coverage.py` detects its binding!).

---

## Verification & Test Plan (Mandatory Gate)

1. **Update `tests/freeze_test.c` (`F1..F10`):**
   - `F1`: Bit-identical bypass (`Freeze = Off`).
   - `F2`: `Smooth Pad` (220 Hz vowel + multi-harmonic): 0 NaN/Inf, `RMS span < 1.2 dB`, `maxD2/rms < 0.02`, `f0 std < 5 ct`, dual cursor positions valid.
   - `F3`: `Phase Loop` (center-aligned + energy-preserving): `RMS span < 1.2 dB` (proves `+3 dB` bump is gone!), `maxD2/rms < 0.02`.
   - `F4`: `Ping-Pong` (center-aligned + energy-preserving): `RMS span < 1.2 dB`, `maxD2/rms < 0.02` (proves 20× reflection click is gone!), `f0 std < 5 ct`.
   - `F5`: Unified Hold-to-Sample gesture via **DAW parameter `PL_PARAM_FREEZE_ACTIVE`**, UI hold, `CC64` (`sustainMode=1`), and `Freeze MIDI CC`:
     - Hold `>= 180 ms` → release → stays `FROZEN` & looping!
     - Short tap `< 180 ms` while `FROZEN` → clears to `LIVE`, resets `playPos01 == 0`, `loopSec == 0`, `normGain == 1.0`, zeroed waveform!
     - Short tap `< 180 ms` while `LIVE` → stays `LIVE` (no-op)!
     - Hold `>= 180 ms` while `FROZEN` → replaces loop seamlessly!
     - `8.0 s` auto-commit without overflow.
   - `F6`: `Auto Level` normalization & silence guard + `%` crossfade scaling across short (250 ms) and long (2 s) captures.
   - `F7`: Live Dry + Frozen Wet separation & 0 extra latency.
   - `F8`: **`Pitch Follow = Live Input`**: freeze a 220 Hz (A3) vowel, switch to `Scale` (A minor / C major) and feed a live 330 Hz (E4) melody on `in[0]` → verify Wet output shifts to the harmony targets around E4 (not A3!), while Dry outputs live E4!
   - `F9`: Per-voice ADSR envelope (default bit-identical + custom A/D/S/R curve + 20 ms steal).
   - `F10`: Waveform 128-bin preview populated when frozen/recording, zeroed when live + RT stress across `44.1 / 48 / 96 kHz` & block sizes `1 / 64 / 512 / 1024`.
2. **Build, Tests, Sanitizers & Visual Verification:**
   - `make` (0 warnings)
   - `make test` (all core tests + `freeze_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` **95/95**, `offline_render`, `instance_render` green; audio goldens untouched)
   - `make test-dpf` (3/3 under ASan/UBSan)
   - ASan/UBSan & TSan on `pl_freeze_test` (0 findings)
   - Fresh screenshots in `tmp/wp114b_ui/` at `1140×800` and `760×640` proving:
     - **ZERO scrollbar** in `Freeze & Env` deck at both sizes,
     - Waveform box + cursor visible,
     - `HOLD TO SAMPLE` + 3-way `Smooth Pad | Phase Loop | Ping-Pong` buttonband on one row,
     - Proportional ADSR curve (vertical jump at `Attack = 0 ms`).
3. **Documentation:**
   - Update `docs/PARAMETERS.md` (via `gen_parameters_doc.py` + updated Freeze notes) and `docs/SIGNAL_PATHS.md`.
   - Leave `docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md` untouched (updated on review/merge).
