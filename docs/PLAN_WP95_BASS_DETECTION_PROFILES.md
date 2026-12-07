# Plan WP-95: Detection Profiles (`Vocal` / `Bass`), Level Gate & Detection Quick-Presets

**Branch:** `feat/package-wp95-bass-detection-profiles` (branch off `main`)
**Dependencies:** WP-93 / WP-93b (`src/analysis/pl_pitch_detect.{h,c}`), WP-62-Rest (`Pitch Min/Max`, `Tracking Smoothing`), WP-92 (`pl_params` = 59 parameters), WP-94 (`hosts/dpf` Preset System)
**Scope:** Eliminate bass octave-jump artifacts (attack sub-octave drops, false attack octave-up spikes, and string-damping flageolet spikes) while reducing bass tracking latency and preserving 100 % of WP-93b Vocal-Fry & Whistle performance:
- **Part A — Always-On Source-Matched Goertzel Alignment (`src/analysis/pl_pitch_detect.c`):** Fix the 40 ms stale-window bug where Goertzel harmonic checks read `d->work[0..1023]` even when `cand` came from the short window `ws` (`!longOK && shortOK`).
- **Part B — `Detection Profile` (`Vocal` [default] / `Bass`) & `Level Gate` (`-66..-20 dBFS`, default `-66 dBFS`):** Add 2 new host parameters (strictly appended at the end of `PL_ParamId`, total **61** parameters), wire thread-safely (atomic) into `PL_PitchDetector` and `PL_Instance`, and implement dedicated `Bass` profile heuristics (Vocal-Fry bypass, sub-octave pluck-thump attack guard, and bidirectional string-damping guard).
- **Part C — Detection Quick-Presets in DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`):** Add 4 pure-UI quick-preset buttons (`Vocal`, `Bass`, `Whistle`, `Full`) inside the `Detection` deck card (matching the Humanizer quick-preset pattern — zero extra host parameters) plus the two new parameter controls.

---

## 0. Step-0 Root-Cause Diagnosis & Pre-Measured Ablation (Evidence)

Probed `src/analysis/pl_pitch_detect.c` (`main` after WP-94) on the new user recording `datasets/Bass Small Riff 1.wav` (`Pitch Min = 25 Hz`, `Pitch Max = 756 Hz`, defaults) and across all 11 Bass WAVs plus the full WP-93b Vocal/Fry/Whistle benchmark:

### 0.1 Root Causes Found on `main`
1. **Stale 40.2 ms Goertzel window in `pl_analyse_frame()` (always-on bug, affects both Vocal & Bass):**
   - `d->work[0..1023]` holds the *oldest* 85.3 ms of the ring buffer (`bufLen = 1506`), ending 482 samples (**40.2 ms**) *behind* the newest sample, whereas the short path `ws = d->work + (bufLen - sLen)` tracks fresh attacks immediately.
   - At `Bass Small Riff 1.wav` `t = 1.096 s` (fresh **E2 = 82.4 Hz** attack), `shortOK` correctly detected `81.6 Hz` (`H1(82) = 0.228, H2(165) = 0.197`, ratio `1.16` on the newest 512 samples), while `longOK` was still `0`. WP-93b's stateless fry check (`pl_pitch_detect.c:1590-1610`) ran Goertzel on stale `d->work[0..1023]` (still silence/bleed: `H1 = 0.006, H2 = 0.023`, ratio `0.26 < 0.35`), misclassified E2 as Vocal Fry, doubled it to **E3 = 163.2 Hz** on `on = 1`, and locked `octPending` for 4 frames (~21 ms).
   - Same bug also caused `Bass High Slap.wav` `t = 0.221 s` (`E2 -> E3 -> E2`).
2. **Vocal-Fry heuristics physically conflict with real electric bass strings:**
   - Real electric bass strings (especially bridge/jazz pickups) naturally exhibit weak fundamentals: `datasets/Bass E1.wav` (`41.1 Hz`, `c = 0.999`) has `H1/H2 = 0.27..0.34`, `oddR = 0.30..0.38` for 301 steady frames, and `datasets/Bass G2.wav` (`98.0 Hz`) hits `H1/H2 = 0.27..0.32`, `oddR = 0.69..0.72` for 79 frames. On `main`, WP-93b's stateless fry check (`h1h2 < 0.35 && oddR < 0.72`) actually misfires on those frames and only avoids locking the wrong octave by accident because line 1607 resets `octPending = 0` every frame before line 1716 divides back by 2.
   - WP-93b's held fry guard also slows synthetic `E-Bass A2->A1` transitions from **76 ms -> 119 ms** (+43 ms latency).
3. **Bass sub-octave pluck-thump at note attacks (`100..150 Hz`):**
   - On `Bass Small Riff 1.wav` attacks `t = 1.731 s` (A2), `3.437 s` (C#3), `4.136 s` (B2), and `4.808 s` (A2), `cmndf[tau]` (true note) is `0.24..0.33` (> `thr = 0.15`), so YIN falls back to the global minimum and picks `2*tau` (`54.8 / 69.6 / 61.0 / 54.8 Hz`, where `cmndf[2*tau]` dips `0.01..0.11` lower). The existing reverse bass-halving guard (`pl_pitch_detect.c:1020`: `cmH < thr * 1.5 && cmH < 0.25`) rejects them because `cmH = 0.24..0.33 >= 0.225`.
   - **Clean physical separator (10x margin):** On every *real* low bass note (`B0`, `E1`, `A1`, `B1`, `D2`, `E2`, `G2`), `cmndf[tau/2] >= 1.00` (anti-correlated half-period). On every *fake* sub-octave attack, `cmndf[tau/2]` is a deep local minimum (`0.05..0.33`) AND on the newest `W` samples (`w + tauMax`) the odd harmonic `H3(3*fSub) / H2(2*fSub)` is `< 0.10` (`0.02..0.07`) with `H1(fSub) / H2(2*fSub) < 0.30` (`0.22..0.29`).
4. **String-damping flageolet / muted-tail octave jumps & fixed `-66 dBFS` gate:**
   - When the bassist lifts a fretting finger to stop a note (`t = 1.91..2.03 s` after A2, `rms` drops `-15..-25 dB` from `0.17` to `0.03..0.01`), the fundamental (`110 Hz`) dies while the 2nd harmonic (`220 Hz`, A3) rings quietly (`-32 dBFS`), causing a huge +12 st spike (sending harmonizer voices to C5). Similarly at `t = 5.42 s` (muted G#2 tail, `rms = 0.023 = -33 dBFS`), pitch dips `-12 st` to `57.8 Hz`.
   - Blocking harmonic octave jumps (`ratio > 1.85 || ratio < 0.55`) during sharp level decay (`rmsShort < 0.55 * rmsSlow`, `!pluckOnset`) eliminates both glitches even at `-66 dBFS`; exposing `Level Gate` (`-66..-20 dBFS`) lets players cleanly trim quiet pickup/string bleed per instrument.

### 0.2 Pre-Measured Ablation Summary (`tmp/pl_pitch_detect_wp95.c`)

| Configuration | `Bass Small Riff 1` (`sameRun / gap`) | Riff 1 Avg Note Hit Latency | `EB A2->A1` | `11 Bass WAVs` (`same / gap / 1-note wrong`) | `Vocal Fry` (`VFOO / VFOO2 / VFOO3` `out`) |
|---|---|---|---|---|---|
| **Baseline (`main`)** | `10 / 3` | `53.0 ms` (6 bad first-frames) | `119 ms` | `23 / 13 / 31` | `0 / 2 / 15` |
| **`Vocal` + Part A (Source-Matched Alignment)** | `5 / 1` | `41.8 ms` (3 bad) | `119 ms` | `15 / 10 / 31` | **`0 / 2 / 9`** (strictly better/equal!) |
| **`Bass` Profile @ `-66 dBFS` (default gate)** | **`1 / 1`** (0 false; only real B1→B2 & E1→E2!) | **`38.1 ms`** (-15 ms avg, -21..-37 ms on attacks) | **`76.1 ms`** (-43 ms!) | **`13 / 9 / 33`** | n/a (`Bass` profile) |
| **`Bass` Profile @ `-30 dBFS` (gated)** | **`1 / 1`** (0 false) | `41.3 ms` | `76.1 ms` | **`10 / 10 / 0`** (0 single-note errors!) | n/a (`Bass` profile) |

*Note:* Fast octave confirmation (`needFrames = 2` instead of `4`) was tested and **rejected** — it caused `sameRun` jumps across the 11 Bass WAVs to explode from `13` to `40`. Keep `needFrames = 4 / 5` unchanged; the latency win comes cleanly from removing wrong-octave attacks and Vocal-Fry hold delay.

---

## 1. Strict Guardrails

- **Pure C11 in `src/analysis/` and `src/core/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero allocations, zero locks, zero logging in `pl_pitch_detect_process` and `pl_instance_process`. Make both `d->profile` (`PL_ATOMIC_INT`) and `d->rmsGate` (`PL_ATOMIC_FLOAT`) atomic so live parameter changes are TSan-clean (`param_race`).
- **No `-march=native`, no `-ffast-math`.**
- **Parameter contract (append-only, total 61 parameters):**
  Append the 2 new parameters strictly at the END of `PL_ParamId` (after `PL_PARAM_PORTAMENTO_MODE`, right before `PL_PARAM_COUNT`). NEVER reorder or rename existing IDs or choice indices:
  1. `PL_PARAM_DETECTION_PROFILE`:
     - `id`: `"detectionProfile"`
     - `label`: `"Detection Profile"`
     - `type`: `PL_PARAM_CHOICE`
     - `min`: `0.0`, `max`: `1.0`, `def`: `0.0`, `step`: `1.0`, `automatable`: `0`
     - `choices`: `kDetectionProfileChoices[] = { "Vocal", "Bass" }`, `numChoices = 2`
     - `unit`: `""`
     - `description`: `"Pitch detector profile: Vocal (with vocal-fry guard) or Bass (low-latency pluck & damping guard)."`
     - `group`: `"Detection"`
     - `target`: `PL_TARGET_DETECTOR`
  2. `PL_PARAM_LEVEL_GATE_DB`:
     - `id`: `"levelGateDb"`
     - `label`: `"Level Gate"`
     - `type`: `PL_PARAM_FLOAT`
     - `min`: `-66.0`, `max`: `-20.0`, `def`: `-66.0`, `step`: `0.5`, `automatable`: `1`
     - `choices`: `NULL`, `numChoices = 0`
     - `unit`: `"dBFS"`
     - `description`: `"Minimum input level for pitch detection (-66 dBFS = legacy default)."`
     - `group`: `"Detection"`
     - `target`: `PL_TARGET_DETECTOR`
- **Bit-identity invariant at defaults (`Vocal`, `-66.0 dBFS`):**
  - `pl_pitch_detect_setRmsGateDb(d, db)` MUST map `db <= -66.0f + 1e-4f` to the exact legacy linear constant `0.0005f` (otherwise `powf(10.0f, db / 20.0f)`).
  - Verify **`git diff -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **completely empty**!
- **Regenerate `docs/PARAMETERS.md` via `scripts/gen_parameters_doc.py` and update `tests/baseline/params_golden.txt`** (expected and required for the 2 appended parameters; report exact diff).
- **Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.**
- **Commit locally on `feat/package-wp95-bass-detection-profiles`; do NOT `git push`.**

---

## 2. Part A & Part B — Core Pitch Detector (`src/analysis/pl_pitch_detect.{h,c}`)

### 2.1 Public API (`src/analysis/pl_pitch_detect.h`)
Add profile constants and thread-safe setters/getters:
```c
/* WP-95: Detection profile (source-specific octave & transient rules). */
#define PL_DETECT_PROFILE_VOCAL ( 0 ) /* Default: Vocal-Fry immunity & Melisma */
#define PL_DETECT_PROFILE_BASS  ( 1 ) /* Electric bass / plucked low instruments */

void pl_pitch_detect_setProfile(PL_PitchDetector* d, int profile);
int  pl_pitch_detect_getProfile(const PL_PitchDetector* d);
void pl_pitch_detect_setRmsGateDb(PL_PitchDetector* d, float gateDb);
```
Document that `pl_pitch_detect_setRmsGate()` and `pl_pitch_detect_setRmsGateDb()` are thread-safe (atomic) and that `gateDb <= -66.0f` maps to the exact legacy linear gate `0.0005f`.

### 2.2 Atomics & Struct State (`src/analysis/pl_pitch_detect.c`)
- Add `PL_ATOMIC_INT` alongside `PL_ATOMIC_FLOAT`:
  - With C11 atomics: `#define PL_ATOMIC_INT _Atomic int`, `PL_ATOMIC_LOAD_INT(p)`, `PL_ATOMIC_STORE_INT(p, v)` (`memory_order_relaxed`).
  - Fallback without `<stdatomic.h>`: `int`, direct read/write.
- In `struct PL_PitchDetector`:
  - Change `float rmsGate;` -> `PL_ATOMIC_FLOAT rmsGate;` (initialize to `0.0005f` in `pl_pitch_detect_create()`; load once per frame into local `const double rmsGate = (double)PL_ATOMIC_LOAD_RLX(&d->rmsGate);` in `pl_analyse_frame()`).
  - Add `PL_ATOMIC_INT profile;` (initialize to `PL_DETECT_PROFILE_VOCAL` in `pl_pitch_detect_create()`).
- Implement setters/getters:
  - `pl_pitch_detect_setProfile`: clamp/map `(profile == PL_DETECT_PROFILE_BASS) ? PL_DETECT_PROFILE_BASS : PL_DETECT_PROFILE_VOCAL` and store atomically.
  - `pl_pitch_detect_getProfile`: return `PL_DETECT_PROFILE_VOCAL` if `d == NULL`, else atomic load.
  - `pl_pitch_detect_setRmsGate`: atomic store (clamping NaN/negative to `0.0f`).
  - `pl_pitch_detect_setRmsGateDb`: if `!isfinite(gateDb) || gateDb <= -66.0f + 1e-4f`, store `0.0005f`; else clamp `gateDb` to `[-66.0f, 0.0f]` and store `powf(10.0f, gateDb / 20.0f)`.

### 2.3 Always-On Source-Matched Goertzel Alignment (Part A)
In `pl_analyse_frame()`, track whether `cand` originated from the short path when `longOK == 0`:
`const int fromShortOnly = (!longOK && shortOK);`
Use the source-matched window in all three Goertzel call sites (lines 1555–1692, active in `Vocal` profile):
1. **`cand < lo` fry rescue:**
   - `const int gNMin = fromShortOnly ? d->win : d->winLong;`
   - `const float* wG = fromShortOnly ? (d->work + (d->bufLen - d->win)) : d->work;`
   - Pass `(wG, gNMin)` to `pl_goertzel_mag`.
2. **Stateless low-`f0` (`cand < 105.0`) fry rescue:**
   - `const int gN = fromShortOnly ? d->win : d->winLong;`
   - `const float* wG = fromShortOnly ? (d->work + (d->bufLen - d->win)) : d->work;`
   - Pass `(wG, gN)` to `pl_goertzel_mag`.
3. **Held-note fry guard (`d->stableValid`):**
   - `const int useShortH = fromShortOnly || (cand >= 100.0);`
   - `const int gn = useShortH ? d->win : d->winLong;`
   - `const float* gx = useShortH ? (d->work + (d->bufLen - d->win)) : d->work;`
   - Pass `(gx, gn)` to `pl_goertzel_mag`.

*Verification invariant:* When `longOK == 1` (steady deep tones & Vocal Fry), `(d->work, d->winLong)` is still used identically to WP-93b (`VFOO = 100% hold`, `VFOO2 out = 2`, `VFOO3 out = 9`, `M3/M4a/M4b = 100%`). When `!longOK && shortOK` (fresh attacks), Goertzel evaluates the exact fresh 42.7 ms audio that produced `cand` instead of 40.2 ms stale silence.

### 2.4 `Bass` Profile Heuristics (Part B)
Load `const int profile = PL_ATOMIC_LOAD_INT(&d->profile);` and `const int isBass = (profile == PL_DETECT_PROFILE_BASS);` once at the start of `pl_analyse_frame()` (and pass `isBass` into `pl_analyse_window()`):

1. **Skip Vocal-Fry Rescues in `Bass` profile (`if (!isBass)`):**
   - Guard all three WP-93b Vocal-Fry blocks (`cand < lo` rescue, stateless `cand < 105 Hz` rescue, and mid-phrase held fry rescue) with `if (!isBass)`.
   - Effect: Bridge-pickup low bass notes (`B0`, `E1`, `G2` with `H1/H2 = 0.25..0.35`) can NEVER be falsely doubled; `E-Bass A2->A1` latency returns from `119 ms` to `76.1 ms`.
2. **Bass Sub-Octave Pluck-Thump Guard inside `pl_analyse_window()` (when `isBass`):**
   - Inside the existing reverse bass-halving block (`if (tau0 >= 2 * tauMin && (d->fsDec / (double)tau0) < 100.0)` and `if (isLocalMinH)`):
     Keep the existing condition unchanged, and add an `else if (isBass && cmH < 0.38 && cmH <= cm0Cur * 2.2)` branch:
     ```c
     else if (isBass && cmH < 0.38 && cmH <= cm0Cur * 2.2) {
         const double fSub = d->fsDec / (double)tau0;
         const float* wNew = w + tauMax; /* newest W samples of [0 .. W+tauMax-1] */
         const double g1 = pl_goertzel_mag(wNew, W, d->fsDec, fSub);
         const double g2 = pl_goertzel_mag(wNew, W, d->fsDec, 2.0 * fSub);
         const double g3 = pl_goertzel_mag(wNew, W, d->fsDec, 3.0 * fSub);
         if (g2 > 1.0e-12 && (g1 / g2) < 0.45 && (g3 / g2) < 0.15) {
             tau0 = tauH;
         }
     }
     ```
   - *Safety check:* `w` is guaranteed to have `W + tauMax` valid samples (`pl_analyse_window` precondition, already indexed by `d->prefixSq[W + tauMax]`), so `wNew = w + tauMax` of length `W` is strictly in-bounds. On every genuine low bass note (`B0..G2`), `cmH > 1.0`, so this branch never triggers on real low bass notes.
3. **Bass Bidirectional String-Damping Guard in `pl_analyse_frame()` (when `isBass`):**
   - Placed right before the octave-continuity check (`if (d->stableValid)`):
     ```c
     if (isBass && d->stableValid && !pluckOnset && d->rmsSlow > 0.0
         && rmsShort < 0.55 * d->rmsSlow) {
         const double rJump = cand / d->stableF0;
         if (rJump > 1.85 || rJump < 0.55) {
             cand = d->stableF0;
             d->octPending = 0;
         }
     }
     ```
   - Effect: When a string is damped/muted and level drops sharply (`< 0.55x` of the running 60 ms note envelope, > 5.2 dB drop without a fresh pluck), neither upward flageolet harmonics (`+12/+19/+24 st`) nor downward muted-tail noise dips (`-12 st`) can hijack the pitch; real full-volume octave leaps (`B1 -> B2`, `A2 -> A1`, `rmsShort / rmsSlow ~ 0.9..1.1`) pass unimpeded.

---

## 3. Parameter Descriptor, Core Instance & Host Wiring

### 3.1 `src/core/pl_params.{h,c}`
- Append `PL_PARAM_DETECTION_PROFILE` and `PL_PARAM_LEVEL_GATE_DB` at the end of `PL_ParamId` (before `PL_PARAM_COUNT`, which becomes **61**).
- Add `static const char* const kDetectionProfileChoices[2] = { "Vocal", "Bass" };` in `src/core/pl_params.c`.
- Add both descriptor entries to `kParams[]` and `PL_TARGET_DETECTOR` to `kTargets[]`.
- Update comments mentioning `59` -> `61`.

### 3.2 `src/core/pl_instance.c`
- In `apply_parameter()`:
  - `case PL_PARAM_DETECTION_PROFILE:`: forward `(int)(value + 0.5f)` via `pl_pitch_detect_setProfile()` to both `s->detector` and `s->refDetector`.
  - `case PL_PARAM_LEVEL_GATE_DB:`: forward `value` via `pl_pitch_detect_setRmsGateDb()` to both `s->detector` and `s->refDetector`.
- In `pl_instance_prepare()` `RESYNC` list (around line 1270):
  - Add `apply_parameter_from_params(s, PL_PARAM_DETECTION_PROFILE, PL_MODE_RESYNC);`
  - Add `apply_parameter_from_params(s, PL_PARAM_LEVEL_GATE_DB, PL_MODE_RESYNC);`

### 3.3 DPF Host & UI (`hosts/dpf/`)
- `hosts/dpf/PitchLabDpfPlugin.cpp`:
  - Update comment `// 59 parameters` -> `// 61 parameters` (uses `PL_PARAM_COUNT` dynamically).
- `hosts/dpf/PitchLabDpfUI.cpp`:
  - **Tooltips (`paramHelp()`):**
    - `PL_PARAM_DETECTION_PROFILE`: `"Selects source-specific pitch detection rules."` / `"Vocal protects against vocal fry and fast melisma. Bass disables vocal-fry rescue for lower latency and guards against pluck-thump and string-damping octave jumps."`
    - `PL_PARAM_LEVEL_GATE_DB`: `"Sets the minimum input loudness for pitch detection."` / `"At -66 dBFS almost everything is tracked. Raise it (-40 to -30 dBFS) to ignore pickup hum, fret noise and quiet ringing strings."`
  - **Active-when note (`paramConditionText()` around line 3222):** default `"Always active"` fits both parameters cleanly (or explicit case if desired).
  - **Help modal tab parameter list (`DeckDetection` around line 3315):** append `PL_PARAM_DETECTION_PROFILE` and `PL_PARAM_LEVEL_GATE_DB`.
  - **`Detection` deck UI (lines 3136–3159):**
    - **Card 1 (`##detA`, `"Pitch Detection (YIN)"`):**
      1. **4 Quick-Preset pills (`Vocal`, `Bass`, `Whistle`, `Full`)** at the top of the card, using the exact same `segButton` strip pattern as Humanizer (`PitchLabDpfUI.cpp:2953-2977`; pure UI shortcuts, zero extra host parameters; calls `setParamValue()` — wrapped properly with `beginParamEdit`/`endParamEdit` or matching Humanizer's `setParamValue` convention so DAW hosts & preset dirty-state update cleanly):

         | Pill | `Detection Profile` | `Pitch Min` | `Pitch Max` | `Level Gate` | `Confidence Gate` | `YIN Threshold` | `Tracking Smoothing` |
         |---|---|---|---|---|---|---|---|
         | **Vocal** | `0` (`Vocal`) | `60 Hz` | `1200 Hz` | `-66.0 dBFS` | `0.70` | `0.15` | `1.00 x` |
         | **Bass** | `1` (`Bass`) | `25 Hz` | `600 Hz` | `-36.0 dBFS` | `0.70` | `0.15` | `0.60 x` |
         | **Whistle** | `0` (`Vocal`) | `350 Hz` | `4000 Hz` | `-54.0 dBFS` | `0.70` | `0.15` | `0.80 x` |
         | **Full** | `0` (`Vocal`) | `25 Hz` | `1200 Hz` | `-66.0 dBFS` | `0.70` | `0.15` | `1.00 x` |

         *Note:* Do NOT touch `Tuning (A4)` when clicking a Detection Quick-Preset (concert pitch tuning is orthogonal to source type).
      2. `drawParamControl(PL_PARAM_DETECTION_PROFILE, t.cyan, cw);` (2-segment choice `Vocal` / `Bass`).
      3. `drawLabeledSlider("Tuning (A4)", PL_PARAM_A4, t.cyan, cw, "%.1f Hz");`
      4. `drawLabeledSlider("Pitch Min", PL_PARAM_PITCH_MIN_HZ, t.cyan, cw, "%.0f Hz");`
      5. `drawLabeledSlider("Pitch Max", PL_PARAM_PITCH_MAX_HZ, t.cyan, cw, "%.0f Hz");`
    - **Card 2 (`##detB`, `"Gating & Tracking"`):**
      1. `drawLabeledSlider("Level Gate", PL_PARAM_LEVEL_GATE_DB, t.cyan, cw, "%.1f dBFS");`
      2. `drawLabeledSlider("Confidence Gate", PL_PARAM_CONFIDENCE_GATE, t.cyan, cw, "%.2f");`
      3. `drawLabeledSlider("YIN Threshold", PL_PARAM_PITCH_THRESHOLD, t.cyan, cw, "%.3f");`
      4. `drawLabeledSlider("Tracking Smoothing", PL_PARAM_TRACKING_RESPONSIVENESS, t.cyan, cw, "%.2f x");`
    - **Layout check:** Verify visually (or via `dpf_viz` / standalone screenshot in `tmp/`) that all 5 rows in `##detA` and 4 rows in `##detB` fit without clipping at default and narrow window sizes.
- `hosts/dpf/DpfPresets.cpp`:
  - Existing 6 factory presets automatically inherit defaults (`Vocal`, `-66.0 dBFS`) via `pl_params_at(i)->def` — zero breaking changes. Older user JSON presets missing the 2 new keys cleanly fall back to their defaults (verify in `dpf_presets_test.cpp`).

### 3.4 Existing Parameter-Count Tests & Goldens
Update explicit `59` -> `61` assertions and expected tables in:
- `tests/params_test.c` (lines 61, 145, 146, 166 + expected ID/group/choice table entries for the 2 new params)
- `tests/dpf_adapter_test.cpp` (lines 85, 86, 141, 1772)
- `tests/dpf_presets_test.cpp` (comments/labels mentioning `59` -> `61`, plus verify roundtrip of `PL_PARAM_DETECTION_PROFILE` and `PL_PARAM_LEVEL_GATE_DB` and backward-compat loading of a JSON preset without those 2 keys!)
- `tests/state_test.c` (comment on line 38; state blob size is already computed from `PL_PARAM_COUNT`)
- `tests/baseline/params_golden.txt` (append the 2 new parameter lines)
- `docs/PARAMETERS.md` (regenerate via `python3 scripts/gen_parameters_doc.py`)
- Check `src/PluginProcessor.*` / `src/gui/*` / `tests/ui_param_coverage.py` only if JUCE is built or if `-Wswitch` requires handling the 2 new enum values cleanly.

---

## 4. Unit Tests & Verification Gates

### 4.1 New Deterministic Unit Tests (`tests/pitch_octave_stability_test.c` and/or `tests/bass_tracking_test.c`)
Add deterministic synthetic tests (no WAV file dependency required for `ctest -L core`, keeping `ctest` self-contained and fast!):
1. **`BP1` — Source-matched Goertzel alignment (Vocal profile, attack after silence):**
   - 200 ms silence followed by a clean synthetic E2 bass note (`82.4 Hz` with `H1 = 1.0, H2 = 0.85, H3 = 0.35`, `minHz = 25, maxHz = 756`, `Vocal` profile):
   - Assert first voiced frames stay within `±1.5 st` of `82.4 Hz` (0 false `164.8 Hz` E3 spikes!).
2. **`BP2` — Weak-fundamental deep bass (`E1 = 41.2 Hz`, `H1/H2 = 0.25`, `Bass` profile):**
   - Synthetic bridge-pickup E1 (`41.2 Hz` amplitude `0.25`, `82.4 Hz` amplitude `1.0`, `123.6 Hz` amplitude `0.15`) starting from silence:
   - In `Bass` profile: locks cleanly onto `41.2 Hz` (`±1.0 st`, 0 frames doubled to `82.4 Hz`).
3. **`BP3` — Sub-octave pluck-thump attack (`A2 = 110 Hz` + transient `55 Hz` thump, `Bass` profile):**
   - 150 ms silence followed by `110 Hz` (`H1 = 1.0, H2 = 0.95, H3 = 0.7`) plus a decaying 25 ms `55 Hz` thump (`0.35 * exp(-t / 0.015)` with zero `165 Hz` component):
   - In `Bass` profile: first voiced frames lock directly onto `110 Hz` (`±1.5 st`, 0 frames at `55 Hz`).
4. **`BP4` — String-damping flageolet guard (`A2 = 110 Hz` -> `-16 dB` `220 Hz` harmonic tail, `Bass` profile):**
   - 300 ms steady `110 Hz` (`amp = 0.20`), then 120 ms decaying `220 Hz` pure flageolet (`amp = 0.03`, `-16.5 dB`):
   - In `Bass` profile: 0 frames jump to `220 Hz` (all voiced frames remain within `±1.5 st` of `110 Hz`).
5. **`BP5` — Fast `E-Bass A2 -> A1` latency in `Bass` profile:**
   - Synthetic `E-Bass 110 Hz -> 55 Hz` transition in `Bass` profile: converges in **`<= 90 ms`** (measured `76.1 ms`, recovering the 43 ms Vocal-Fry penalty) with 0 upward lock errors.
6. **`BP6` — `Level Gate` (`pl_pitch_detect_setRmsGateDb`):**
   - `-66.0 dBFS` sets exact `0.0005f` (bit-identical to default).
   - A `-35 dBFS` (`amp ~ 0.025`) `110 Hz` sine is `voiced = 1` at `gate = -45 dBFS` and `voiced = 0` at `gate = -30 dBFS`.
7. **`BP7` — RT-guard & Determinism:**
   - 0 allocations/locks under `PL_RT_GUARD` in `Bass` profile; byte-identical output across two runs.

### 4.2 Dataset & Regression Verification Gate
1. **Core build & tests (`cmake -S . -B build-core -DPL_WITH_JUCE=OFF`):**
   - Must PASS: `params`, `params_contract`, `parameters_doc_up_to_date`, `state`, `detection`, `deep_pitch`, `bass_tracking`, `high_pitch`, `pitch_octave_stability`, `package_d`, `offline_render`, `instance_render`, `ab_null`, `rt_guard`.
   - Confirm **`git diff -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **empty**.
2. **DPF build & tests (`make dpf` + `ctest --test-dir build-dpf-test --output-on-failure`):**
   - `dpf_adapter`, `dpf_presets`, `dpf_viz` ALL PASS.
   - Verify Detection card UI layout visually (no overlapping/clipped controls in `##detA` / `##detB`, all 4 Quick-Presets visibly rendered and functional).
3. **Real-audio dataset check (in `tmp/`, linked against final `build-core/libpl_analysis.a`):**
   - `Bass Small Riff 1.wav` in `Bass` profile (`25..756 Hz`, `-66 dBFS`): `sameRun <= 1`, `shortGap <= 1` (0 false octave jumps), avg note hit latency `< 42 ms`.
   - `Bass B0 / E1 / A1 / D2 / G2` in `Bass` profile (`-36 dBFS`): `0` octave jumps, `0` single-note errors (`wrong = 0`).
   - Full WP-93b Vocal Fry & Whistle suite in `Vocal` profile (`min = 61` and `min = 40`): no regression vs `WP-93b` (`M3 = 243/243`, `M4a = 225/225`, `M4b = 225/225`, `VFOO2 out <= 2`, `VFOO3 out <= 15`, `VFAttack out <= 15`).
4. **Sanitizers:**
   - ASan + UBSan on `pl_pitch_octave_stability_test`, `pl_bass_tracking_test`, `pl_params_test`, `pl_state_test` (0 errors, 0 leaks).
   - TSan on `pl_pitch_octave_stability_test` and `pl_param_race_test` (confirm 0 new data races on `profile` and `rmsGate`).
5. **Documentation & Local Commit:**
   - Update `docs/PARAMETERS.md` (generated), `tests/baseline/params_golden.txt`, `docs/STATUS.md`, and `ROADMAP.md` (`WP-95`).
   - Commit locally on `feat/package-wp95-bass-detection-profiles` (do **NOT** `git push`).
   - Report exact parameter-golden diff, real-audio before/after table, and sanitizer results in the final handoff report.
