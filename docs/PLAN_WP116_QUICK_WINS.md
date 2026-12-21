# PLAN — WP-116: Quick-Win Package (Freeze+AGC Fix, 16-Voice Custom Choir `+/-` & Pitch Offset Snapping)

**Source:** [OPEN_TOPICS.md](../OPEN_TOPICS.md) § 2 A & § 2 B (Quick-Win Package)  
**Goal:** Deliver three cleanly scoped improvements on a dedicated feature branch (`feat/wp116-quick-wins`):
1. **Q1 — Bugfix: Audio-Freeze + `Auto AGC` level drop:** Reference the actual frozen source signal (`rawDry`) instead of the live dry-override (`pl_mix_last_dry()`) inside `Auto AGC` and multi-voice transient-bypass gain tracking while Audio Freeze is active.
2. **Q2 — 16-Voice `Custom Choir` with `+/-` controls per register/follow type & per-register symmetric panning:** Extend Custom Choir from 8 to 16 voices (`PL_HARMONY_MAX_CUSTOM_SLOTS = 16`, `PL_VL_MAX_REG = 16`, appending `harmonySlot9..16` at the end of `PL_ParamId` for 100 % backward compatibility: `95 → 103` host parameters), replace the 8 dropdowns with a compact 2×4 `[-]` / count / `[+]` grid covering all 8 categories (`Bass`, `Baritone`, `Tenor`, `Alto`, `Soprano`, `-3rd`, `+3rd`, `+5th`), gray out `+` once the available voice budget (`Max Voices`, up to 16) is full without ever locking `Max Voices`, and apply per-register symmetric L/R stereo panning (even count → symmetric L/R pairs; odd count → first `X-1` in symmetric L/R pairs + remaining singletons paired symmetrically across roles or centered when odd, preserving `SATB` / `Big Choir (8v)` bit-identically).
3. **Q3 — `Pitch`/`Offset` (`pitchSemitones`) semitone snapping:** Snap both the Quick Bar `PITCH`/`OFFSET` knob and the Core Deck `Pitch Offset` slider to whole semitones (`1.0 st`) by default, switching smoothly to fine cent control (`0.01 st`) while `Shift` or `Ctrl` is held, while preserving DAW edit gestures (`beginParamEdit`/`endParamEdit`), double-click reset (`0.00 st`), arrow-key stepping, and exact text entry.

**Estimated Effort:** S–M · **Regression Risk:** Low

---

## Pre-Change Measurement Baseline (Q1 — Measured on `main`, `tmp/repro_freeze_agc`)

Reproduced with `tmp/repro_freeze_agc.c` on `datasets/Nicolas Vocal 4. octave long note.wav` (`48 kHz`, `Scale / SATB Choir`, `WSOLA`, `Voice Mix = Auto AGC`, `Dry/Wet = 100 %`, Freeze held `0.8 s..1.8 s`, frozen playback `1.8 s..6.0 s`, live input change at `2.2 s`):

| Scenario (live input after `2.2 s`) | Pre-Freeze (`1.5 s`) `outRMS` / `agcGain` | Early Freeze (`2.5 s`) `outRMS` / `agcGain` | Settled Freeze (`4.0..6.0 s`) `outRMS` / `agcGain` | Observed Defect |
| :--- | :--- | :--- | :--- | :--- |
| **Room Noise `−42 dBFS`** | `−7.28 dB` / `1.389 (+2.85 dB)` | `−15.65 dB` / `1.966 (+5.87 dB)` | **`−30.25 dB` / `0.350 (−9.12 dB)`** | `−14.6 dB` drop, stuck at AGC floor |
| **Quiet Live `−20 dB`** | `−7.28 dB` / `1.389 (+2.85 dB)` | `−15.93 dB` / `1.490 (+3.46 dB)` | **`−30.25 dB` / `0.350 (−9.12 dB)`** | `−14.3 dB` drop, stuck at AGC floor |
| **0.3 s Fade-to-Silence** | `−7.28 dB` / `1.389 (+2.85 dB)` | `−15.65 dB` / `1.966 (+5.87 dB)` | `−17.74 dB` / `1.484 (+3.43 dB)` | `−2.4 dB` drift during short tail, stuck forever |
| **Hard-Cut Silence (`0.0`)** | `−7.28 dB` / `1.389 (+2.85 dB)` | `−15.83 dB` / `1.812 (+5.16 dB)` | `−16.00 dB` / `1.812 (+5.16 dB)` | Wrongly boosted to `+5.2 dB` against `Auto Level` before cut |

Re-run `tmp/repro_freeze_agc` after **Q1** and verify that across all four scenarios `agcGain` and `outRMS` remain stable (independent of live-input amplitude) and never collapse toward `0.35`.

---

## 0. Strict Scope Lock & Invariants

Implement **exclusively** tasks **Q1 through Q4** below.

**Explicitly OUT OF SCOPE:**
- No changes to any non-Freeze DSP path, pitch detector, LPC/Formant model, Humanizer, or Freeze loop engine (`pl_freeze.c`).
- No edits to `tests/baseline/instance_render.txt`, `tests/baseline/dataset_golden.csv`, or `ab_null` audio references (they MUST stay **100 % bit-identical**!).
- Note on `tests/baseline/params_golden.txt`: ONLY the 8 newly appended lines (`harmonySlot9`..`harmonySlot16`, indices 95..102) may be added via `PL_UPDATE_BASELINES=1 ./build-core/tests/pl_params_contract_test`; lines 1..95 MUST stay **100 % byte-identical**. Explicitly report this baseline update in the final summary.
- No changes to existing parameter IDs, enum indices `0..94`, choice indices, defaults, or ranges.
- No locking or clamping of `Max Voices` when Custom Choir has more active voices than `Max Voices`.
- No edits to `datasets/`, `third_party/`, or `engine_stability` T2 threshold.
- No `git push`, no version bump, no `-march=native` / `-ffast-math`.
- Any temporary probes remain in `tmp/` and MUST NOT be committed.

**Hard Invariants:**
- Non-Freeze `Auto AGC` and multi-voice transient-bypass paths remain **100 % bit-identical**.
- All existing fixed voicings (`3rd Above`..`Cluster`, `SATB Choir`..`Big Choir (8v)`) produce **100 % identical** notes and stereo pans (`harmony_test` H1–H14 pass untouched).
- `python3 scripts/gen_parameters_doc.py --check` and `python3 tests/ui_param_coverage.py` pass **103/103** with 0 findings.
- `make test`, `make test-dpf`, `make`, and `./scripts/ci.sh` (including `NN=1`, ASan, TSan, `engine_stability`) pass with **0 warnings** on own C/C++ code.
- Audio-thread RT rules strictly enforced (0 allocations, 0 locks, 0 logs, 0 NaN/denormal propagation).

---

## Q1 — Bugfix: Audio-Freeze + `Auto AGC` Pegelabfall

### Root Cause
In `src/dsp/pl_poly_engine.c`, `poly_mix_sample_agc_swell()` receives `dryOverrideActive` and `dryOverrideValue` (live microphone input) whenever Audio Freeze is active (`pl_instance.c` passes `s->liveDryScratch` so the Dry bus stays live). `pl_mix_push(eng->mix, dryMono)` pushes `dryOverrideValue` into `eng->mix`. However:
- Line 3442 (`AUTO_AGC`) reads `pl_mix_last_dry(eng->mix)` instead of `rawDry` (the frozen loop feeding the pitch-shift motor).
- Line 3498 (`WP-112` multi-voice transient-bypass level coupling `tbGainCur`) has the exact same bug: it compares the frozen `postWetSq` against `pl_mix_last_dry(eng->mix)` (live mic).

When the live mic fades out, drops to room noise (`−42 dBFS`), or plays quietly while Freeze loops, `inRmsSlow` drops while `wetRmsSlow` stays at the frozen loop level, driving `eng->agcGain` down to its floor (`0.35`, `−9.12 dB`) and freezing it there once the mic drops below `−50 dBFS`.

### Implementation
1. **`src/dsp/pl_poly_engine.c` (`poly_mix_sample_agc_swell`):**
   - At line ~3442 (`AUTO_AGC`):
     ```c
     const float dryD = (!dryOverrideActive && eng->mix != NULL)
         ? pl_mix_last_dry(eng->mix) : rawDry;
     ```
   - At line ~3498 (`WP-112` multi-voice transient-bypass level coupling):
     ```c
     const float dryD = (!dryOverrideActive && eng->mix != NULL)
         ? pl_mix_last_dry(eng->mix) : rawDry;
     ```
   - Add a brief comment at both lines explaining that when `dryOverrideActive != 0` (Audio Freeze), `eng->mix` carries the live dry override while the motor processes `rawDry` (already sanitized at line 4121).
   - Verify no other place in `src/dsp/pl_poly_engine.c` or `src/core/` reads `pl_mix_last_dry()` during Freeze.

### Regression Test (`tests/freeze_test.c`)
Add test **`F16`** (`test_f16_freeze_auto_agc_isolation`):
- Pure synthetic vowel (`gen_vowel` at 220 Hz, amplitude `0.55f`, deterministic — no `datasets/` file dependency).
- Config: `PL_SRC_HARMONY_SCALE`, `PL_HVOICE_SATB_CHOIR`, `maxVoices = 4`, `engineMotor = WSOLA` (3), `voiceMix = Auto AGC` (2), `dryWet = 100 %`, `freezeAutoLevel = On`.
- Sequence:
  1. Warmup `0.5 s` live vocal, then hold Freeze `0.6 s` (`pl_instance_freeze_ui_hold(inst, 1)`), then release → Frozen state (`freezeState == 2`).
  2. Measure reference steady frozen wet RMS & `agcGain` over `0.5 s..1.0 s` post-freeze (while live input continues).
  3. Run three live-input disturbance phases while Freeze stays active (each `1.5 s`):
     - Phase A: live input drops to `-42 dBFS` deterministic PRNG room noise.
     - Phase B: live input drops to `-20 dB` quiet vocal (`amp = 0.055f`).
     - Phase C: `0.4 s` linear fade to `0.0` silence followed by `1.1 s` silence.
  4. Verify:
     - `agcGain` stays healthy (`>= 0.70f && <= 1.65f`, never collapsing toward `0.35f`) in every phase.
     - Frozen output RMS in Phases A, B, and C stays within `±1.5 dB` of the reference frozen output RMS.
     - All output samples finite; 0 RT-Guard violations (`pl_rt_guard`).
  5. Repeat a short check with `dryWet = 50 %` and a quiet/silent live input to confirm `Dry` still tracks live input (drops when live input is silent) while the `Wet` component does not collapse.

---

## Q2 — 16-Voice `Custom Choir` (`harmonySlot9..16`, `+/-` per All 8 Categories, Per-Register Symmetric Panning)

### 2.1 Parameter Contract Extension (`95 → 103`, 100 % Backward Compatible)
1. **`src/core/pl_params.h`:**
   - Append **8 parameters** at the **end** of `PL_ParamId` (immediately before `PL_PARAM_COUNT`, indices `95..102`):
     ```c
     /* WP-116: Custom Choir slots 9..16 (total 16 voices matching PL_MAX_VOICES).
      * Appended at the end (total 103); existing IDs/indices 0..94 unchanged.
      * Default 0 (Off) keeps all existing presets and audio baselines 100 %
      * bit-identical. */
     PL_PARAM_HARMONY_SLOT_9,
     PL_PARAM_HARMONY_SLOT_10,
     PL_PARAM_HARMONY_SLOT_11,
     PL_PARAM_HARMONY_SLOT_12,
     PL_PARAM_HARMONY_SLOT_13,
     PL_PARAM_HARMONY_SLOT_14,
     PL_PARAM_HARMONY_SLOT_15,
     PL_PARAM_HARMONY_SLOT_16,
     ```
   - Provide a clean inline helper in `src/core/pl_params.h` (critical because slots `1..8` and `9..16` are **NOT contiguous** in `PL_ParamId`!):
     ```c
     static inline PL_ParamId pl_params_harmony_slot_id(int slotIndex)
     {
         return (slotIndex < 8)
             ? (PL_ParamId)(PL_PARAM_HARMONY_SLOT_1 + slotIndex)
             : (PL_ParamId)(PL_PARAM_HARMONY_SLOT_9 + (slotIndex - 8));
     }
     ```
2. **`src/core/pl_params.c`:**
   - Add `[PL_PARAM_HARMONY_SLOT_9]` .. `[PL_PARAM_HARMONY_SLOT_16]` in `kParams[]`:
     - IDs: `"harmonySlot9"` .. `"harmonySlot16"`
     - Labels: `"Voice 9"` .. `"Voice 16"`
     - Type: `PL_PARAM_CHOICE`, min `0.0`, max `8.0`, default `0.0` (`"Off"`), step `1.0`, automatable `1`, choices `kHarmonySlotChoices`, `nChoices = 9`, unit `""`, doc `"Voice slot N of Custom Choir (default Off)."`, group `"Harmony"`, structural `PL_PARAM_STRUCTURAL_NO`.
   - Add `[PL_PARAM_HARMONY_SLOT_9]` .. `[PL_PARAM_HARMONY_SLOT_16] = PL_TARGET_POLY_ENGINE` in `kTargets[]`.
3. **Regenerate Docs & Parameter Golden:**
   - Run `python3 scripts/gen_parameters_doc.py` to update the generated table in `docs/PARAMETERS.md`.
   - Run `PL_UPDATE_BASELINES=1 ./build-core/tests/pl_params_contract_test` to append the 8 new rows to `tests/baseline/params_golden.txt` (verify with `git diff tests/baseline/params_golden.txt` that ONLY lines 96..103 were appended and lines 1..95 are untouched).
4. **Update Parameter-Count & Slot-Loop Sites:**
   - `src/core/pl_instance.c`:
     - In `apply_parameter_from_params()`: add `case PL_PARAM_HARMONY_SLOT_9:` .. `case PL_PARAM_HARMONY_SLOT_16:` alongside `PL_PARAM_HARMONY_SLOT_1..8`.
     - In BOTH `PL_SRC_HARMONY_CHORD` (~line 3351) and `PL_SRC_HARMONY_SCALE` (~line 3573): replace `(PL_ParamId)(PL_PARAM_HARMONY_SLOT_1 + k)` with `pl_params_harmony_slot_id(k)`!
   - `hosts/dpf/PitchLabDpfPlugin.cpp`: update comment `// 103 parameters`.
   - `hosts/dpf/PitchLabDpfUIHelp.cpp`:
     - Add `case PL_PARAM_HARMONY_SLOT_9:` .. `case PL_PARAM_HARMONY_SLOT_16:` in `paramHelp()` alongside slots 1..8.
     - Add `PL_PARAM_HARMONY_SLOT_9` .. `PL_PARAM_HARMONY_SLOT_16` to the Harmony deck help array (~line 664).
   - `tests/params_test.c`: add `"harmonySlot9"` .. `"harmonySlot16"` to `kExpectedIds[]`, `is_automatable()`, and the Harmony slot choice-verification list (~line 688).
   - `tests/dpf_adapter_test.cpp`: update `PL_PARAM_COUNT == 103` assertions (~lines 88, 144, 1863) AND replace `static_cast<PL_ParamId>(PL_PARAM_HARMONY_SLOT_1 + k)` at ~line 1144 with `pl_params_harmony_slot_id(k)`.
   - `tests/freeze_test.c`: replace `PL_PARAM_HARMONY_SLOT_1 + k` at ~line 1835 with `pl_params_harmony_slot_id(k)`.
   - `tests/state_test.c`: check `vals110[110]` (still `> 103`); update test labels from `95` to `103` where they refer to `PL_PARAM_COUNT`, AND add/verify a legacy 95-param `PLST v1` check confirming that loading a 95-parameter blob cleanly defaults `harmonySlot9..16` to `0.0` (`Off`).

### 2.2 Harmony Engine: 16 Slots & Per-Register Symmetric Panning
1. **`src/core/pl_harmony.h`:**
   - Change `#define PL_HARMONY_MAX_CUSTOM_SLOTS 16` (was `8`; matches `PL_MAX_VOICES = 16`).
   - Update comment on `PL_HarmonySlotType` to mention `harmonySlot1..16`.
2. **`src/core/pl_harmony.c`:**
   - Raise `#define PL_VL_MAX_REG 16` (was `8`).
     - Stack budget check: `btCand[16][24][32]` + `btMask[16][24][32]` + `dpPrev`/`dpCurr` ≈ `31 KB` total stack (well within RT audio-thread stack limits). Zero heap allocations!
   - `kChoirSlotMap[7][PL_HARMONY_MAX_CUSTOM_SLOTS]`: C zero-initializes indices `8..15` to `PL_HSLOT_OFF (0)` — verify zero warnings (`-Wmissing-field-initializers` is off or explicitly padded cleanly if needed; check compiler output!).
   - Verify `resolve_choir()`:
     - Collects all active slots (`!= PL_HSLOT_OFF && < PL_HSLOT_COUNT`) from `cfg->customSlots[0..15]`.
     - Caps `if (slotCount > maxV) slotCount = maxV;` — surplus voices above `Max Voices` simply do not sound.
     - Duplicate registers (e.g. 5 Tenors, or 16 Sopranos) spread their `slotCenters` evenly via `dupCursor[r] / (dupTotal[r] - 1) - 0.5f` and solve cleanly in DP up to `R = 16`.
     - Duplicate Follow slots (e.g. `3× Follow +5th`): verify `resolve_choir()` assigns `follow_target()` and `follow_slot_role()` cleanly to EVERY Follow slot regardless of count (multiple Follow slots of the same type each get their own voice index and pan position — verify lines 1055–1095 of `pl_harmony.c`!).
   - **Per-Register Symmetric Stereo Panning (`compute_harmony_pans()` in `src/core/pl_harmony.c`):**
     Replace the flat `upperPos[]` index pairing with role-grouped symmetric pairing that preserves all existing voicings bit-identically AND cleanly handles arbitrary Custom Choir counts:
     - **Step 1 — Bass voices (`PL_HROLE_BASS`):**
       - Collect indices `bassPos[0..nBass-1]`.
       - `nBass == 1`: `pan = 0.0f`.
       - `nBass >= 2`: let `nPairs = nBass / 2`.
         - For `p = 0 .. nPairs - 1`:
           - `w = (nPairs == 1) ? 0.15f : (0.08f + 0.07f * (float)p / (float)(nPairs - 1))`
           - `out->pan[bassPos[2 * p]]     = -w;`
           - `out->pan[bassPos[2 * p + 1]] = +w;`
         - If `nBass` is odd (`nBass % 2 == 1`): `out->pan[bassPos[nBass - 1]] = 0.0f;` (center).
         - Check: 1 Bass → `0.0`; 2 Basses → `−0.15, +0.15` (identical to `Big Choir (8v)`); 3 Basses → `−0.15, +0.15, 0.0`.
     - **Step 2 — Non-Bass voices grouped by role (`out->role[v]`):**
       - Scan `v = 0 .. out->nVoices - 1` (skipping `PL_HROLE_BASS`).
       - Preserve first-appearance role order (since Custom Choir slots are packed canonically low-to-high, this naturally orders `Baritone → Tenor → Alto → Soprano → -3rd → +3rd → +5th`; and for non-choir voicings preserves their exact slot order!).
       - For each distinct non-Bass role encountered, collect its voice indices `rv[0..cnt-1]`:
         - For `k = 0 .. (cnt / 2) - 1`: push symmetric same-role pair `(rv[2*k], rv[2*k + 1])` into `pairL[] / pairR[]`.
         - If `cnt % 2 == 1`: push the last voice `rv[cnt - 1]` into `singles[]`.
       - Next, handle `singles[0..nSing-1]`:
         - Pair up `singles[0 .. 2*(nSing / 2) - 1]` into symmetric pairs `(singles[2*k], singles[2*k + 1])` appended to `pairL[] / pairR[]` (this prevents multi-register singletons like `SATB` = `1T + 1A + 1S` from collapsing into mono!).
         - `hasCenter = (nSing % 2 == 1)`: if `hasCenter`, set `out->pan[singles[nSing - 1]] = 0.0f` (the last/highest odd singleton stays dead center — e.g. 5th Tenor in `5T+1B`, 3rd voice in `3× +5th`, Soprano in `SATB`).
       - Finally, fan out all `P` pairs (`pairL[p]`, `pairR[p]`):
         - If `P == 1`: `w = hasCenter ? 0.90f : 1.0f;`
         - Else (`P > 1`):
           - `w = hasCenter ? (0.55f + 0.45f * (float)p / (float)(P - 1)) : (0.45f + 0.55f * (float)p / (float)(P - 1));`
         - `out->pan[pairL[p]] = -w;`
         - `out->pan[pairR[p]] = +w;`
     - **Verify invariants:**
       - `SATB` (`1B, 1T, 1A, 1S`): `B=0.0, T=-0.90, A=+0.90, S=0.0` (100 % identical to `H14`).
       - `Big Choir (8v)` (`2B, 2T, 2A, 2S`): `B=±0.15, T=±0.45, A=±0.725, S=±1.0` (100 % identical to `H14`).
       - `5 Tenors + 1 Bass`: `B=0.0`, 4 Tenors = `−0.55, +0.55, −1.0, +1.0`, 5th Tenor = `0.0`.
       - `3× Follow +5th`: 2 voices = `−0.90, +0.90`, 3rd voice = `0.0`.
       - `sum(out->pan[0..nVoices-1]) == 0.0f` for EVERY voice configuration!

### 2.3 UI: 8-Category `+/-` Custom Choir Grid (`hosts/dpf/PitchLabDpfUIDeckHarmony.cpp`)
1. **Card Header Badge (`Voicing & Feel`):**
   - Compute `voicingNow`, `maxVNow` (`clamp(round(values[PL_PARAM_MAX_VOICES]), 1, PL_MAX_VOICES)`), and (when `voicingNow == PL_HVOICE_CUSTOM_CHOIR`) count active slots `totalSlots` across all 16 slots (`kSlotParams[0..15]`).
   - When `voicingNow == PL_HVOICE_CUSTOM_CHOIR`, display a compact status badge in the `Voicing & Feel` card header:
     - If `totalSlots > maxVNow`: `"%d/%d (%d muted)"` in `t.amber` (clear visual hint without ever locking `Max Voices`!).
     - Else: `"%d/%d voices"` in `t.emerald` (or `t.textSecond` if `totalSlots == 0`).
2. **2×4 Category Counter Grid (replaces the old `V1..V8` dropdowns when `voicingNow == PL_HVOICE_CUSTOM_CHOIR`):**
   - Keep the static 16-entry parameter table:
     ```cpp
     static const int kSlotParams[PL_HARMONY_MAX_CUSTOM_SLOTS] = {
         PL_PARAM_HARMONY_SLOT_1,  PL_PARAM_HARMONY_SLOT_2,
         PL_PARAM_HARMONY_SLOT_3,  PL_PARAM_HARMONY_SLOT_4,
         PL_PARAM_HARMONY_SLOT_5,  PL_PARAM_HARMONY_SLOT_6,
         PL_PARAM_HARMONY_SLOT_7,  PL_PARAM_HARMONY_SLOT_8,
         PL_PARAM_HARMONY_SLOT_9,  PL_PARAM_HARMONY_SLOT_10,
         PL_PARAM_HARMONY_SLOT_11, PL_PARAM_HARMONY_SLOT_12,
         PL_PARAM_HARMONY_SLOT_13, PL_PARAM_HARMONY_SLOT_14,
         PL_PARAM_HARMONY_SLOT_15, PL_PARAM_HARMONY_SLOT_16
     };
     ```
   - **Coverage scanner compatibility (`tests/ui_param_coverage.py` Pattern B):** Ensure the code references `kSlotParams` inside a `pl_params_at(kSlotParams[i])` call (e.g. when reading/clamping/committing slots) so `python3 tests/ui_param_coverage.py` detects all 16 bindings (**103/103**) without modifying the scanner!
   - Define the 8 categories in canonical order matching `PL_HarmonySlotType` `1..8`:
     - Row 0: `Bass` (`PL_HSLOT_BASS`), `Baritone` (short: `Bari`, `PL_HSLOT_BARITONE`), `Tenor` (`PL_HSLOT_TENOR`), `Alto` (`PL_HSLOT_ALTO`)
     - Row 1: `Soprano` (short: `Sop`, `PL_HSLOT_SOPRANO`), `-3rd` (`PL_HSLOT_FOLLOW_LOW_3RD`), `+3rd` (`PL_HSLOT_FOLLOW_HIGH_3RD`), `+5th` (`PL_HSLOT_FOLLOW_HIGH_5TH`)
   - Count current voices `counts[1..8]` from `values[kSlotParams[0..15]]` and compute `total = sum(counts[1..8])`.
   - For each cell `(col = idx % 4, line = idx / 4)` in the exact same `2 * slotH + rowGap` (`46 px`) vertical footprint:
     - Left side: category label (use full name if cell width allows, else short name `Bari`/`Sop`, with hover tooltip showing full name + register range).
     - Right side: compact `[-]` button, numeric count (`%d`, mono font, `t.emerald` when `> 0`, `t.textMuted` when `0`), compact `[+]` button.
     - `canDec = (counts[slotType] > 0)` → disable `[-]` (`ImGui::BeginDisabled(!canDec)`) when `0`.
     - `canInc = (total < maxVNow && total < PL_HARMONY_MAX_CUSTOM_SLOTS)` → disable `[+]` (`ImGui::BeginDisabled(!canInc)`) when voice budget is full (or exceeded after lowering `Max Voices`).
     - On `[-]` click: decrement `counts[slotType]`; on `[+]` click: increment `counts[slotType]`.
     - Immediately repack all 16 slots canonically (`Bass × c1`, `Baritone × c2`, `Tenor × c3`, `Alto × c4`, `Soprano × c5`, `-3rd × c6`, `+3rd × c7`, `+5th × c8`, remaining slots `PL_HSLOT_OFF`), and for each `i = 0..15`, if `newSlot[i] != oldSlot[i]`, validate with `pl_params_at(kSlotParams[i])` and call `commitParamValue(kSlotParams[i], static_cast<float>(newSlot[i]))`.
   - Update `helpDotRich("##slotHelp", ...)` copy to describe all 8 register/follow counters, the 16-voice ceiling, and `Max Voices` budget behavior.

### Tests for Q2 (`tests/harmony_test.c` & `tests/dpf_adapter_test.cpp`)
- In `tests/harmony_test.c`: add test **`H27`** (or next sequential `H`-number):
  1. `5 Tenors + 1 Bass` (`maxVoices = 6`): `nVoices == 6`, 1 Bass (`pan == 0.0`) + 5 Tenors (4 symmetric L/R pairs + 5th centered at `0.0`), `sum(pan) == 0.0`.
  2. `3× Follow +5th` (`maxVoices = 8`): `nVoices == 3`, all `PL_HROLE_HIGH_5TH`, pans `−0.90, +0.90, 0.0`, `sum(pan) == 0.0`.
  3. Full **16-voice Custom Choir** (e.g. `2B + 2Bar + 3T + 3A + 3S + 1×(-3) + 1×(+3) + 1×(+5) = 16`, `maxVoices = 16`): `nVoices == 16`, all notes valid MIDI `12..108`, all factors finite, `fabs(sum(pan)) < 1e-4`, Bass pans `<= 0.16`.
  4. **Budget reduction:** Same 16-voice Custom Choir with `maxVoices = 6` → `nVoices == 6`, zero crash/UB, `fabs(sum(pan)) < 1e-4`, and raising `maxVoices` back to `16` restores all 16 voices cleanly.
  5. Verify `H14` (`SATB` and `Big Choir (8v)`) remains **100 % unchanged and green**.
- In `tests/dpf_adapter_test.cpp`: verify all 103 parameters including `harmonySlot9..16` roundtrip cleanly and `PL_PARAM_COUNT == 103`.

---

## Q3 — UI: `Pitch`/`Offset` (`pitchSemitones`) Semitone Snapping

### Scope
Both UI controls bound to `PL_PARAM_PITCH_SEMITONES`:
1. **Quick Bar Knob (`PITCH` / `OFFSET`)** in `hosts/dpf/PitchLabDpfUIChrome.cpp` (~line 821) + `hosts/dpf/DpfUiStyle.hpp` / `hosts/dpf/DpfUiStyle.cpp` (`knob()`).
2. **Core Deck Slider (`Pitch Offset`)** in `hosts/dpf/PitchLabDpfUIDeckCore.cpp` (~line 302) + `hosts/dpf/PitchLabDpfUIControls.cpp` (`drawLabeledSlider()`).

### Implementation
1. **Quick Bar Knob (`hosts/dpf/DpfUiStyle.hpp`, `hosts/dpf/DpfUiStyle.cpp`, `hosts/dpf/PitchLabDpfUIChrome.cpp`):**
   - Extend `knob()` with an optional trailing parameter `float coarseStep = 0.0f` (default `0.0f` so all other callers like `qbDryWet` remain 100 % identical in behavior and signature).
   - Inside `knob()` when `coarseStep > 0.0f`:
     - Maintain a small static drag-accumulator keyed by ImGui item ID (`static ImGuiID sDragId = 0; static float sDragRaw = 0.0f; static bool sWasFine = false;`):
       - On `activated`: `sDragId = itemId; sDragRaw = v; sWasFine = fineMod;`
       - While `enabled && active && sDragId == itemId`:
         - `const bool fineMod = io.KeyShift || io.KeyCtrl;`
         - If `fineMod && !sWasFine`: re-anchor `sDragRaw = v;` (prevents a jump of up to ±0.49 st when pressing Shift/Ctrl mid-drag!).
         - `sWasFine = fineMod;`
         - Compute `dv` using existing sensitivity (`io.KeyCtrl ? 0.1f : (io.KeyShift ? 0.25f : 1.0f)`).
         - If `dv != 0.0f`:
           - `sDragRaw = clampf(sDragRaw + dv, min, max);`
           - `const float effStep = fineMod ? step : coarseStep;`
           - `v = (effStep > 0.0f) ? (std::round(sDragRaw / effStep) * effStep) : sDragRaw;`
           - `v = clampf(v, min, max);`
           - Normalize `-0.0f`: `if (std::fabs(v) < 1e-6f) v = 0.0f;`
       - On `ended` or double-click reset: clear `sDragId = 0`.
     - Double-click reset sets `v = def` (`0.0f`), sets `changed = true`, and `beganGesture`/`endedGesture` stay clean for `beginParamEdit`/`endParamEdit`.
   - In `hosts/dpf/PitchLabDpfUIChrome.cpp` (`qbPitch`, ~line 821): pass `coarseStep = 1.0f` (with existing `step = 0.01f`).
   - Also check `beginParamEdit` / `endParamEdit` on double-click of `qbPitch`: ensure double-click commits `def` cleanly inside an edit bracket (existing code activates on click → `began` → sets `v = def` → `kc` → `ended`, verify no leak or double bracket).

2. **Core Deck Slider (`hosts/dpf/PitchLabDpfUI.hpp`, `hosts/dpf/PitchLabDpfUIControls.cpp`):**
   - Add three tiny UI-only fields to `PitchLabDpfUI` in `hosts/dpf/PitchLabDpfUI.hpp`:
     `float pitchSliderDragRaw_ = 0.0f; bool pitchSliderWasFine_ = false;`
   - In `drawLabeledSlider()` (`hosts/dpf/PitchLabDpfUIControls.cpp` ~line 507), add a dedicated `else if (index == PL_PARAM_PITCH_SEMITONES)` branch right before the generic `SliderFloat`:
     - Render `ImGui::SliderFloat("##v", &vEdit, min, max, "", ImGuiSliderFlags_NoInput)` so hover, focus border, active ID, double-click reset, `IsItemActivated()`, and `IsItemDeactivatedAfterEdit()` work identically to all other sliders.
     - `const ImGuiIO& io = ImGui::GetIO();`
     - `const bool fineMod = io.KeyShift || io.KeyCtrl;`
     - On `ImGui::IsItemActivated()`:
       `pitchSliderDragRaw_ = values[index]; pitchSliderWasFine_ = fineMod;`
     - While `ImGui::IsItemActive() && !sliderSuppressed`:
       - If `fineMod`:
         - If `!pitchSliderWasFine_`: `pitchSliderDragRaw_ = values[index]; pitchSliderWasFine_ = true;`
         - Fine relative horizontal drag: `const float sens = io.KeyCtrl ? 0.01f : 0.05f;` (1 ct/px with Ctrl, 5 ct/px with Shift — smooth cent precision even on a 200 px track!).
         - If `io.MouseDelta.x != 0.0f`:
           - `pitchSliderDragRaw_ = clampf(pitchSliderDragRaw_ + io.MouseDelta.x * sens, min, max);`
           - `float nv = clampf(std::round(pitchSliderDragRaw_ * 100.0f) * 0.01f, min, max);`
           - `if (std::fabs(nv) < 1e-6f) nv = 0.0f;`
           - If `nv != values[index]`: `setParamValue(index, nv); ImGui::MarkItemEdited(ImGui::GetItemID());`
       - Else (`!fineMod`):
         - `pitchSliderWasFine_ = false;`
         - If `sliderChanged`:
           - `float nv = clampf(std::round(vEdit), min, max);`
           - `if (std::fabs(nv) < 1e-6f) nv = 0.0f;`
           - If `nv != values[index]`: `setParamValue(index, nv);`
     - Refresh `v = values[index];` for display (`%+.2f st`).
   - **Verify preserved behaviors:**
     - **DAW edit gestures:** `beginParamEdit(index)` on activation (not double-click), `endParamEdit(index)` on deactivation; `ImGui::MarkItemEdited` ensures fine edits always trigger `IsItemDeactivatedAfterEdit()`. (Also note: if a user activates a slider and releases *without* moving, verify `beginParamEdit` / `endParamEdit` stays balanced — if `IsItemDeactivated()` vs `IsItemDeactivatedAfterEdit()` is used, keep existing tested behavior consistent.)
     - **Double-click reset:** resets to `0.00 st` via `commitParamValue(index, d->def)` as before.
     - **Text input box:** typing `+3.25` or `-0.5` commits exact cent value without integer snapping (untouched at lines 643–682).
     - **Arrow keys:** keep existing `Arrow = 1.0 st`, `Shift + Arrow = 12.0 st` (octave), `Ctrl + Arrow = 0.01 st` (1 cent) untouched.
   - Update `hosts/dpf/PitchLabDpfUIHelp.cpp` entry for `PL_PARAM_PITCH_SEMITONES` to mention whole-semitone snapping and `Shift`/`Ctrl` fine cent tuning.

---

## Q4 — Full Verification & Delivery Checklist

Run and verify every gate before finishing the branch:
1. **Re-run pre-change Freeze+AGC reproducer:**
   - Rebuild `tmp/repro_freeze_agc` against the updated `build-core/libpl_*.a` and record the before/after table (all 4 live-input tail scenarios on `datasets/Nicolas Vocal 4. octave long note.wav`).
2. **Parameter & doc consistency:**
   - `python3 scripts/gen_parameters_doc.py --check` → exit 0
   - `python3 tests/ui_param_coverage.py` → `PASS - 103 Parameter geprueft, 0 Befunde`
   - `git diff tests/baseline/params_golden.txt` → ONLY 8 appended rows (`harmonySlot9..16`), 0 changes to rows 1..95.
   - `git diff tests/baseline/instance_render.txt` → empty (100 % bit-identical!).
3. **Builds & Test Suites:**
   - `make` (DPF Release CLAP/LV2/VST3/Standalone, `NN=1`) → 0 warnings
   - `make test` (`NN=1`, all `ctest -L core` incl. `freeze_test` F16, `harmony_test` H27, `params_test`, `params_contract_test`, `state_test`, `instance_render_test`) → 100 % PASS
   - `make test NN=0` → 100 % PASS
   - `make test-dpf` (`dpf_adapter`, `dpf_presets`, `dpf_viz` under ASan/UBSan) → 100 % PASS
   - `./scripts/ci.sh` (full CI incl. ASan, TSan, DPF, `engine_stability`) → 100 % PASS, 0 warnings
4. **Cleanup & Git Hygiene:**
   - Ensure `tmp/` is clean of tracked files (`git status` shows no untracked/temp/build files).
   - Commit cleanly on feature branch `feat/wp116-quick-wins` (do **NOT** merge to `main`, do **NOT** `git push`).
   - Do **NOT** edit `OPEN_TOPICS.md`, `ROADMAP.md`, or `docs/STATUS.md` (updated during review/merge).
   - Report in final summary:
     - Before/after `tmp/repro_freeze_agc` table,
     - Explicit note on `tests/baseline/params_golden.txt` (+8 appended rows, 0 changes to rows 1..95),
     - Test counts & CI status (`make`, `make test`, `make test NN=0`, `make test-dpf`, `./scripts/ci.sh`).
