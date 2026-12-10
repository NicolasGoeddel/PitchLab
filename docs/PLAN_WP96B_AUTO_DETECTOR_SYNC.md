# Plan WP-96b: Automatic & Mode-Aware Detector Sync (`Off` / `Auto` / `Manual`)

**Branch:** `feat/package-wp96-detector-sync-and-attack-swell` (continue on top of `06583fb`; not yet merged to `main`)
**Dependencies:** WP-96 (`06583fb`), WP-95 (`ff669a9`), WP-33 (`pl_poly_swap` reconfigure & single latency authority)
**Scope:** Upgrade WP-96's manual `Detector Sync` slider into a **mode-aware, automatic synchronization system** (`Off` / `Auto` / `Manual`) so users never have to dial in lookahead milliseconds manually and NEVER pay extra latency in modes that do not depend on pitch detection (`Free`, `Fixed Root`):
1. **Mode-aware gating (for both `Auto` and `Manual`):** Whenever the active pitch mode does NOT depend on `detF0` (`PL_SRC_FREE`, or `PL_SRC_MIDI_MONO`/`PL_SRC_MIDI_POLY` with `PL_REF_FIXED`), `syncDelaySamples` is automatically **`0`** (zero extra latency!). Switching between `Free`/`Fixed Root` and `Scale`/`MIDI Chord`/`Sidechain`/`Target Note`/`Relative` smoothly swaps latency via `pl_poly_swap` (15 ms crossfade) and updates `pl_instance_latency()` atomically.
2. **Analytical `Auto` target calculation (`pl_pitch_detect_nominal_sync_ms`):** Derives the target sync latency directly from non-automatable detector geometry (`Detection Profile` + `Pitch Min`), subtracting the active motor's own base latency (`max(0, autoTargetSamp - poly_base_latency)` -> **0 ms extra** on Phase Vocoder `88 ms`, **~25 ms** on WSOLA `29.2 ms`, **~40 ms** on PSOLA `13 ms`).
3. **Clean 3-way UI control (`Off` | `Auto` | `Manual`):** Shows a live computed status readout in `Auto` (e.g. `Auto: 54 ms (+25 ms)` or `Auto: 0 ms (Free)`), shows the `Sync Target (ms)` slider ONLY in `Manual`, and hides it in `Off`/`Auto`.

---

## 0. Analytical Derivation & Real-Audio Verification (Measured on `06583fb`)

### 0.1 Why the Exact Delay Is a Tight Predictable Window (~35–54 ms) Rather Than One Single Constant
Inside `src/analysis/pl_pitch_detect.c`:
- **Fixed analysis components:** 64-tap anti-alias FIR (`0.66 ms` @ 48 kHz) + short YIN window (`W = 512 / 12 kHz = 42.67 ms`) + hop granularity (`5.33 ms`) + Median-5 (`0..10.67 ms` depending on onset vs. legato).
- **Signal-dependent component:** Actual lock time varies slightly with the frequency of the next note (`~30 ms` for high vocals/whistle, `~38–48 ms` for mid-bass `B1..C#3`, `~60–75 ms` for very low `E1`/`B0` on the 85.3 ms long window). Because a causal real-time plugin cannot know the next note's frequency *before* it arrives, setting the lookahead too high (> 55 ms) makes mid-bass transitions overshoot into the previous note's tail.
- **Measured optimum across real recordings on `06583fb` (`tmp/wp96_auto_check.c`, WSOLA `29.2 ms`):**

| Recording | `0 ms` (Off) `>0.75st / >1.5st / mean` | `50 ms` | **`52 ms`** | **`54 ms`** |
|---|---|---|---|---|
| `Bass Small Riff 1.wav` (`Bass`, `min=25 Hz`) | `33 / 10 / 0.168 st` | `10 / 5 / 0.182 st` | `7 / 4 / 0.167 st` | **`1 / 1 / 0.125 st`** |
| `Bass Slow Riff.wav` (`Bass`, `min=25 Hz`) | `69 / 31 / 0.228 st` | `28 / 8 / 0.165 st` | `32 / 7 / 0.165 st` | **`24 / 3 / 0.157 st`** |
| `Nicolas Vocal Riff.wav` (`Vocal`, `min=60 Hz`) | `518 / 178 / 0.771 st` | `227 / 69 / 0.467 st` | **`214 / 62 / 0.496 st`** | `261 / 113 / 0.803 st` |

### 0.2 Single-Source-of-Truth Formula: `pl_pitch_detect_nominal_sync_ms(int profile, float minHz)`
Place a pure deterministic helper in `src/analysis/pl_pitch_detect.{h,c}` (derived strictly from detector window geometry — **uses only non-automatable parameters** `profile` and `minHz`, NEVER automatable `Tracking Smoothing`, so DAW automation never triggers latency rebuilds!):
- **High-pitch / Whistle (`minHz >= 250.0f`):** **`35.0f ms`** (ultra-short / high-pitch path locks rapidly; `+5.8 ms` on WSOLA).
- **Deep / Bass (`profile == PL_DETECT_PROFILE_BASS || minHz < 55.0f`):** **`54.0f ms`** (`W_short 42.7 ms + 2 hops 10.7 ms + FIR 0.7 ms = 54.0 ms`; hits the exact measured optimum on both `Bass Small Riff 1` (`1/1`) and `Bass Slow Riff` (`3`)!).
- **Standard Vocal (`profile == PL_DETECT_PROFILE_VOCAL && minHz >= 55.0f && minHz < 250.0f`):** **`52.0f ms`** (hits the exact measured optimum on `Nicolas Vocal Riff.wav`!).

---

## 1. Strict Guardrails

- **Pure C11 in `src/analysis/`, `src/dsp/`, and `src/core/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero allocations, zero locks, zero logging in `process()`.
- **Single latency authority:** `poly_latency(eng)` remains the ONLY latency calculation; `pl_mix` dry tap and `pl_instance_latency()` consume it exclusively.
- **Parameter contract (append-only after WP-95's 61 parameters -> total 64 on `feat/package-wp96-detector-sync-and-attack-swell`):**
  Since WP-96 (`06583fb`) has NOT been merged to `main` yet, keep the existing WP-95 parameters `0..60` untouched and organize the 3 WP-96 parameters cleanly at indices `61..63`:
  1. `PL_PARAM_DETECTOR_SYNC_MODE` (`"detectorSyncMode"`, `"Detector Sync"`, Choice `{"Off", "Auto", "Manual"}`, `0..2`, **default `0 = Off`**, `step = 1`, `automatable = 0`, group `"Detection"`, target `PL_TARGET_POLY_ENGINE`).
  2. `PL_PARAM_DETECTOR_SYNC_MS` (`"detectorSyncMs"`, `"Sync Target"`, Float `0.0..80.0`, **default `54.0`**, `step = 1.0`, `automatable = 0`, unit `"ms"`, group `"Detection"`, target `PL_TARGET_POLY_ENGINE`). *(Used ONLY when `detectorSyncMode == Manual`; default `54.0 ms` gives an immediate sweet-spot starting point when switching to `Manual`!)*
  3. `PL_PARAM_WET_ATTACK_SWELL_MS` (`"wetAttackSwellMs"`, `"Wet Attack Swell"`, Float `0.0..60.0`, default `0.0`, `step = 1.0`, `automatable = 1`, unit `"ms"`, group `"Detection"`, target `PL_TARGET_POLY_ENGINE`).
- **Bit-identity at defaults (`Off`, `54.0 ms` unused, `0.0 ms` swell):**
  - When `detectorSyncMode == PL_POLY_SYNC_OFF (0)`, `syncDelaySamples == 0` regardless of `detectorSyncMs` -> **100 % bit-identical** to `main`!
  - Verify **`git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **completely empty**!
  - Verify `latency_matrix`, `package_d`, `offline_render`, `instance_render` ALL PASS unchanged!
- **Update `docs/PARAMETERS.md` (`scripts/gen_parameters_doc.py`), `tests/baseline/params_golden.txt` (64 params), `docs/SIGNAL_PATHS.md`, and `63 -> 64` assertions in tests.**
- **Commit locally on `feat/package-wp96-detector-sync-and-attack-swell`; do NOT `git push`.**

---

## 2. Core Implementation Details

### 2.1 Detector Nominal Sync Helper (`src/analysis/pl_pitch_detect.{h,c}`)
Add pure helper to `pl_pitch_detect.h`:
```c
/* WP-96b: Nominal lookahead sync target (ms) derived from detector window
 * geometry (profile + Pitch Min). Pure, allocation-free, deterministic. */
float pl_pitch_detect_nominal_sync_ms(int profile, float minHz);
```
Implementation in `pl_pitch_detect.c`:
```c
float pl_pitch_detect_nominal_sync_ms(int profile, float minHz)
{
    if (!isfinite(minHz) || minHz <= 0.0f)
        minHz = (float)PL_F_MIN_HZ;
    if (minHz >= 250.0f)
        return 35.0f;
    if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
        return 54.0f;
    return 52.0f;
}
```

### 2.2 Mode-Aware Sync Delay in `PL_PolyEngine` (`src/dsp/pl_poly_engine.{h,c}`)
Add constants in `pl_poly_engine.h`:
```c
#define PL_POLY_SYNC_OFF    ( 0 )
#define PL_POLY_SYNC_AUTO   ( 1 )
#define PL_POLY_SYNC_MANUAL ( 2 )

void  pl_poly_engine_set_detector_sync_mode(PL_PolyEngine* eng, int mode);
int   pl_poly_engine_get_detector_sync_mode(const PL_PolyEngine* eng);
void  pl_poly_engine_set_detector_sync_auto_ms(PL_PolyEngine* eng, float autoMs);
void  pl_poly_engine_set_sync_active_for_mode(PL_PolyEngine* eng, int active);
```
*(Keep existing `pl_poly_engine_set_detector_sync_ms` / `get_detector_sync_ms` / `get_sync_delay_samples`!)*

In `pl_poly_engine.c`, update `poly_sync_delay_samples(const PL_PolyEngine* eng)`:
```c
static int poly_sync_delay_samples(const PL_PolyEngine* eng)
{
    int base, target, extra, maxExtra;
    float effMs = 0.0f;
    if (eng == NULL || !(eng->sampleRate > 0.0))
        return 0;
    if (eng->detectorSyncMode == PL_POLY_SYNC_OFF)
        return 0;
    if (!eng->syncActiveForMode)
        return 0; /* 0 ms in Free / Fixed Root! */
    if (eng->detectorSyncMode == PL_POLY_SYNC_AUTO)
        effMs = eng->detectorSyncAutoMs;
    else
        effMs = eng->detectorSyncMs;
    if (!(effMs > 0.5f))
        return 0;
    base = poly_base_latency(eng);
    target = (int)llround((double)effMs * 0.001 * eng->sampleRate);
    if (target <= base)
        return 0;
    extra = target - base;
    maxExtra = PL_MIX_MAX_LATENCY - base;
    if (maxExtra < 0)
        maxExtra = 0;
    if (extra > maxExtra)
        extra = maxExtra;
    if (eng->syncRingLen > 0 && extra >= eng->syncRingLen)
        extra = eng->syncRingLen - 1;
    return extra;
}
```
*Note for standalone unit tests (`PL_PolyEngine` used directly without `PL_Instance`):* Initialize `eng->syncActiveForMode = 1` in `pl_poly_engine_create()` so direct `PL_PolyEngine` tests keep working smoothly, while `PL_Instance` / `PL_PolySwap` sets `syncActiveForMode` explicitly from `(mode, refMode)`!
Also add `int pl_poly_engine_get_effective_sync_ms(...)` (or let UI compute live readout directly from `pl_pitch_detect_nominal_sync_ms` + `syncDelaySamples` — even cleaner: expose `syncDelaySamples` in `PL_UiState` if helpful, or compute in UI from `pl_pitch_detect_nominal_sync_ms(profile, minHz)` and `ui_.latencySamples`!).

### 2.3 Reconfigure Triggering in `PL_PolySwap` & `PL_Instance` (`src/dsp/pl_poly_swap.{h,c}`, `src/core/pl_instance.c`)
1. **What defines `syncActiveForMode` (`isSyncModeNeeded`) in `PL_Instance`?**
   ```c
   static int instance_sync_needed_for_mode(int src, int ref)
   {
       if (src == PL_SRC_FREE)
           return 0;
       if ((src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY)
           && ref == PL_REF_FIXED)
           return 0;
       /* Scale, MIDI Chord, Sidechain (Reference), MIDI Mono/Poly Target/Relative */
       return 1;
   }
   ```
   *(Notice: `Sidechain` / `PL_SRC_REFERENCE` also depends on pitch detection on both inputs and benefits from sync, while `Free` and `Fixed Root` always get `0`!)*
2. **Swap-layer setters (`pl_poly_swap.{h,c}`):**
   - `pl_poly_swap_set_detector_sync_mode(s, mode)`: clamp `0..2`; if changed, store atomically and `desiredSeq++`.
   - `pl_poly_swap_set_detector_sync_ms(s, ms)`: store atomically; ONLY increment `desiredSeq` if `detectorSyncMode == PL_POLY_SYNC_MANUAL` AND value changed (`fabsf(new - old) > 0.25f`) — so adjusting the unused slider in `Off`/`Auto` never triggers unnecessary rebuilds!
   - `pl_poly_swap_set_detector_sync_auto_ms(s, autoMs)`: store atomically; ONLY increment `desiredSeq` if `detectorSyncMode == PL_POLY_SYNC_AUTO` AND `fabsf(new - old) > 0.25f`!
   - `pl_poly_swap_set_sync_active_for_mode(s, active)`: store atomically; ONLY increment `desiredSeq` if `detectorSyncMode != PL_POLY_SYNC_OFF` AND `active != oldActive`!
   - In `configure_engine()`: forward `syncMode`, `syncMs`, `syncAutoMs`, and `syncActiveForMode` to `e` BEFORE `pl_poly_engine_prepare()`!
3. **Wiring in `src/core/pl_instance.c`:**
   - Helper `sync_auto_target_from_params(s)`: reads `PL_PARAM_DETECTION_PROFILE` and `PL_PARAM_PITCH_MIN_HZ` from `s->param[]`, computes `pl_pitch_detect_nominal_sync_ms(profile, minHz)`, and calls `pl_poly_swap_set_detector_sync_auto_ms(s->polySwap, autoMs)`.
   - Helper `sync_mode_activity_from_params(s)`: reads `PL_PARAM_PITCH_SOURCE` and `PL_PARAM_PITCH_REFERENCE` from `s->param[]`, computes `instance_sync_needed_for_mode(src, ref)`, and calls `pl_poly_swap_set_sync_active_for_mode(s->polySwap, active)`.
   - Call these helpers in `apply_parameter()` whenever `PL_PARAM_DETECTOR_SYNC_MODE`, `PL_PARAM_DETECTOR_SYNC_MS`, `PL_PARAM_DETECTION_PROFILE`, `PL_PARAM_PITCH_MIN_HZ`, `PL_PARAM_PITCH_SOURCE`, or `PL_PARAM_PITCH_REFERENCE` changes, AND in `pl_instance_prepare()` `RESYNC`!
   - **Check `PL_Instance` `RESYNC` / `pl_instance_service()` latency update:** Remember `pl_instance_service()` updates `uiLatency` whenever the swap completes; verify that switching `Pitch Mode` (`Free <-> Scale`) or `Pitch Reference` (`Fixed Root <-> Target Note`) with `Detector Sync = Auto` updates `pl_instance_latency()` cleanly after `pl_instance_service()`!

---

## 3. DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`) & Parameter Surface

- **In `##detB` (`"Gating & Tracking"` card):**
  1. `drawLabeledSlider("Level Gate", PL_PARAM_LEVEL_GATE_DB, t.cyan, cw, "%.1f dBFS");`
  2. `drawLabeledSlider("Confidence Gate", PL_PARAM_CONFIDENCE_GATE, t.cyan, cw, "%.2f");`
  3. `drawLabeledSlider("YIN Threshold", PL_PARAM_PITCH_THRESHOLD, t.cyan, cw, "%.3f");`
  4. `drawLabeledSlider("Tracking Smoothing", PL_PARAM_TRACKING_RESPONSIVENESS, t.cyan, cw, "%.2f x");`
  5. `drawParamControl(PL_PARAM_DETECTOR_SYNC_MODE, t.cyan, cw);` *(3-segment choice: `Off` | `Auto` | `Manual`)*
  6. Conditional block right below `Detector Sync`:
     - If `syncMode == 2` (`Manual`):
       `drawLabeledSlider("Sync Target", PL_PARAM_DETECTOR_SYNC_MS, t.cyan, cw, "%.0f ms");`
     - If `syncMode == 1` (`Auto`):
       Draw a subtle single-line status caption (`t.textSecond` / `t.cyan`) showing the computed target cleanly, e.g.:
       - When `!detNeeded` (`Free` / `Fixed Root`): `"Auto: 0 ms (not needed in Free / Fixed Root)"`
       - When `detNeeded`: compute `autoMs = pl_pitch_detect_nominal_sync_ms(profile, minHz)` and show `"Auto target: %.0f ms (0 ms extra if motor >= %.0f ms)"`!
  7. `drawLabeledSlider("Wet Attack Swell", PL_PARAM_WET_ATTACK_SWELL_MS, t.cyan, cw, "%.0f ms");`
- **Tooltips & Help modal:**
  - Add `PL_PARAM_DETECTOR_SYNC_MODE` to `paramHelp()`, `paramConditionText()` (`"Auto disables in Free / Fixed Root and on slow motors"`), and `DeckDetection` Help modal list.
  - Update `PL_PARAM_DETECTOR_SYNC_MS` condition text to `"Only when Detector Sync = Manual"`.
- **JUCE parity (`src/gui/PluginEditor.{h,cpp}`):** Add binding for `PL_PARAM_DETECTOR_SYNC_MODE` so `ui_param_coverage` passes **64/64**.
- **Contracts & Docs:**
  - Update `63 -> 64` in `tests/params_test.c`, `tests/dpf_adapter_test.cpp`, `tests/dpf_presets_test.cpp`, `tests/state_test.c`, `hosts/dpf/PitchLabDpfPlugin.cpp`.
  - Regenerate `docs/PARAMETERS.md`, update `tests/baseline/params_golden.txt` and `docs/SIGNAL_PATHS.md`.

---

## 4. Verification & Acceptance Gates

### 4.1 Extend `tests/detector_sync_test.c` (`DS8..DS10`)
Keep `DS1..DS7` passing (adjusting `DS2`/`DS3`/`DS4`/`DS6` to set `PL_POLY_SYNC_MANUAL` where manual ms is tested) and add:
- **`DS8` — `Auto` mode analytical target (`pl_pitch_detect_nominal_sync_ms`):**
  - `Vocal, 60 Hz` -> `52 ms`; `Bass, 25 Hz` -> `54 ms`; `Vocal, 350 Hz` -> `35 ms`.
  - On WSOLA (`48 kHz`): `Auto` + `Bass 25 Hz` in `Scale` mode -> `pl_instance_latency() == 2592` (`54.0 ms`); on Phase Vocoder `FFT=4096` -> `4224` (`88.0 ms`, **+0 extra samples**).
- **`DS9` — Mode-aware automatic 0 ms in `Free` and `Fixed Root`:**
  - With `PL_PARAM_DETECTOR_SYNC_MODE = Auto` on WSOLA (`48 kHz`):
    - In `PL_SRC_FREE`: `pl_instance_latency() == 1400` (`29.2 ms`, **0 extra sync delay**!).
    - Switch to `PL_SRC_SCALE` + `service()`: `pl_instance_latency() == 2592` (`54.0 ms`, Bass) or `2496` (`52.0 ms`, Vocal).
    - Switch to `PL_SRC_MIDI_POLY` + `PL_REF_FIXED` + `service()`: drops cleanly back to `1400` (`29.2 ms`)!
    - Switch `PL_PARAM_PITCH_REFERENCE` to `Target Note` (`0`) + `service()`: rises cleanly to `2592` / `2496`!
    - Switch back to `PL_SRC_FREE` + `service()`: returns cleanly to `1400` (`29.2 ms`), 0 NaN/Inf, 0 RT violations!
- **`DS10` — `Auto` live `Pitch Min` / `Detection Profile` update & automation safety:**
  - In `Scale` + `Auto` on WSOLA: switching `Detection Profile` `Vocal (60 Hz) -> Bass (25 Hz)` updates latency `2496 -> 2592`; dragging automatable `Tracking Smoothing` does **NOT** change latency or trigger a swap rebuild!

### 4.2 Full Regression, Real-Audio & Sanitizer Gate
- Core (`build-core`, `ctest -L core`): **94/98 PASS** (only the 4 pre-existing `main` failures); `detector_sync` (`DS1..DS10`), `params`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (**64/64**), `latency_matrix`, `package_d`, `offline_render`, `instance_render` ALL PASS.
- Bit-identity: `git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` is **empty**.
- DPF (`make dpf` + ctest): `dpf_adapter`, `dpf_presets` (64-param roundtrip + legacy preset load), `dpf_viz` **3/3 PASS**.
- Real-audio (`tmp/wp96_verify.c`): verify `Detector Sync = Auto` on `Bass Small Riff 1.wav` (`Bass`, `25 Hz`, `Target Note C3`, WSOLA) yields `>1.5 st <= 2` (`1` measured at `54 ms`), `Bass Slow Riff.wav` `<= 4` (`3` measured at `54 ms`), and `Nicolas Vocal Riff.wav` (`Vocal`, `60 Hz`, `Auto = 52 ms`) cuts `>1.5 st` from `178` down to `<= 70` (`62` measured).
- ASan/UBSan + TSan on `pl_detector_sync_test`, `pl_params_test`, `pl_state_test`, `pl_param_race_test`: 0 new errors/leaks/races.
- Commit locally on `feat/package-wp96-detector-sync-and-attack-swell`; do **NOT** `git push`.
