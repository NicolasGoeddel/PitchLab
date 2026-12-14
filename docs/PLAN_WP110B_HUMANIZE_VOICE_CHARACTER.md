# WP-110b — Move `Voice Character` into Humanizer with Per-Voice Randomization & Expressive Range

## Context & Current Branch State (Read First — Fresh Agent Brief)

You are continuing work on the existing feature branch
**`feat/wp110-voice-character`** (currently containing uncommitted WP-110
changes on top of `main`). **Do NOT create a new branch, do NOT merge to `main`,
and do NOT `git push`.**

Inspect `git status` and `git diff --stat` first to see the exact WP-110 files
already in place:
- Pure-C11 residual shaper: `src/dsp/pl_voice_char.{h,c}`
- Parameter contract (`83` host parameters, index `82` = `PL_PARAM_VOICE_CHARACTER` /
  `"voiceCharacter"`): `src/core/pl_params.{h,c}`, `tests/baseline/params_golden.txt`
- Engine hook (all 4 LPC motors: WSOLA, PSOLA, Pitch-Sync FFT, Multi-Res FFT;
  active in `Formant = Preserve` and `Formant = Flat`; off in `Formant = Off`
  and `Phase Vocoder`): `src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`,
  `src/core/pl_instance.c`
- DPF UI + Spectrum Analyzer tilt display: `hosts/dpf/PitchLabDpfUIDeckCore.cpp`,
  `hosts/dpf/PitchLabDpfUIControls.cpp`, `hosts/dpf/PitchLabDpfUIHelp.cpp`,
  `hosts/dpf/DpfVizStage.cpp`
- Tests & docs: `tests/voice_character_test.c`, `tests/params_test.c`,
  `tests/dpf_adapter_test.cpp`, `tests/dpf_viz_test.cpp`, `docs/PARAMETERS.md`,
  `docs/SIGNAL_PATHS.md`.

### Why This Refactor (Option A, Approved by User)

Live testing of WP-110 showed two musical insights:
1. High voices (`+12 st`) sound pleasantly softer and multi-voice harmony sounds
   less organ-like, **but `Fixed Stack` and `Unison` showed almost no effect**,
   because all unison voices sit in the neutral mid-register (`wLow = wHigh = 0`)
   where only the narrow fixed `±2.6 dB` slot table applied.
2. Conceptually, individual singer timbre variation belongs in the **Humanizer**
   (whose right card is already titled `VOCAL CHARACTER`), right alongside
   `Formant Spread`!

**Goal of WP-110b:**
- Move `Voice Character` (`0..100 %`, same host parameter ID `"voiceCharacter"`,
  index `82`, total still **`83`**) from the `Formant Stage` card into the
  **`Humanize` deck (`VOCAL CHARACTER` card)** and couple it to the master
  **`Humanize Amount`** (`effChar = humanizeAmount01 * voiceCharacter01`),
  exactly like `Formant Spread`.
- Draw **per-voice deterministic random values** (tilt, breathiness, chest grit)
  inside `pl_humanize` — initialized from well-spread zero-mean/balanced base
  tables (so continuous `Fixed Stack` / `Unison` / `Free` work immediately) and
  re-jittered smoothly (`tau = 35 ms`) on every note-on / Attack Retrigger.
- Use `Voice Character` as the **maximum strength** with a **more expressive
  range** (clearly audible even in `Unison` and `Fixed Stack`), while keeping
  the register keytracking (low = chesty/gritty/fry, high = soft/airy) as a
  musical bias underneath.
- Preserve **0 ms extra latency**, **100 % bit-identical bypass** (when
  `humanizeAmount == 0 %` OR `voiceCharacter == 0 %` OR `Formant = Off` OR
  `Phase Vocoder`), **zero crackle** (keep the 2.5 kHz low-pass on Bass Grit
  delta and the 2.0–6.5 kHz band-pass on Breath), and **100 % bit-identity of
  all existing Humanizer tests** (by using a separate PRNG field in
  `PL_HumanizeVoice`!).

---

## Hard Constraints (`AGENTS.md`)

- **Same branch:** Work on `feat/wp110-voice-character`. No merge, no `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`,
  `build-dg/`, `third_party/`, `sparta_pitch_shift.c`, or audio baseline files.
  Do **not** change `PL_PARAM_VOICE_CHARACTER`'s ID, index (`82`), range
  (`0..100`), default (`0`), step (`1`), or `tests/baseline/params_golden.txt`!
- **Pure C11 in `src/dsp/` and `src/core/`:** No C++, no host/DPF/ImGui
  includes, no allocations/locks/logs in audio thread, denormal/NaN safe.
- **Bit-identity of existing Humanizer RNG:** NEVER consume `v->rng` inside
  `pl_humanize.c` for Voice Character — add a dedicated `uint32_t vcRng` field
  to `PL_HumanizeVoice` so existing `humanize_test`, `formant_humanize_test`,
  and `fixed_stack_test` remain 100 % bit-identical!
- **Do NOT commit anything from `tmp/`.**

---

## Detailed File-by-File Implementation Plan

### 1. Per-Voice Random Character in `src/dsp/pl_humanize.{h,c}`

1. **`src/dsp/pl_humanize.h`:**
   - Extend `PL_HumanizeParams` with:
     ```c
     float voiceCharacterPct; /* 0..100 % Pro-Stimme-Residual-Charakter (WP-110b) */
     ```
     (Default `0.0f` when zero-initialized — zero impact on existing callers.)
   - Add small value struct and getter:
     ```c
     typedef struct {
         float tiltNorm;   /* [-1, +1] * effChar (0.0 at bypass) */
         float breathAmt;  /* [ 0, +1] * effChar (0.0 at bypass) */
         float gritAmt;    /* [ 0, +1] * effChar (0.0 at bypass) */
     } PL_HumanizeChar;

     /* WP-110b: Geglaettete Pro-Stimme-Charakterwerte (exakt 0 bei Bypass
      * oder voiceCharacterPct <= 0). Audio-Thread, allokationsfrei. */
     void pl_humanize_voice_char(const PL_Humanize* h, int voice,
                                 PL_HumanizeChar* out);

     /* WP-110b: Deterministische 16-Slot-Basis-Tilt-Norm [-1..+1] (Mittelwert 0
      * fuer N = 2, 4, 8, 16) fuer die UI-Analyzer-Vorschau (0 % Audio-CPU). */
     float pl_humanize_char_base_tilt_norm(int slot);
     ```

2. **`src/dsp/pl_humanize.c`:**
   - Add to `struct PL_HumanizeVoice`:
     ```c
     /* WP-110b: eigener deterministischer PRNG fuer Voice Character, damit
      * v->rng aller bestehenden Humanize-Tests 100 % bit-identisch bleibt. */
     uint32_t vcRng;
     float vcTiltNorm;    /* [-1, +1] Basis + Onset-Jitter */
     float vcBreathNorm;  /* [ 0, +1] Basis + Onset-Jitter */
     float vcGritNorm;    /* [ 0, +1] Basis + Onset-Jitter */
     float vcTiltCur;     /* geglaettet (tau = 35 ms), skaliert mit effChar */
     float vcBreathCur;   /* geglaettet (tau = 35 ms), skaliert mit effChar */
     float vcGritCur;     /* geglaettet (tau = 35 ms), skaliert mit effChar */
     ```
   - Define three decorrelated 16-slot base tables (decorrelated from
     `kFormantBase16` so Formant Spread and Voice Character vary independently!):
     - `kCharTiltBase16[16]` in `[-1.0, +1.0]`, **strictly zero-mean for every
       prefix N = 2, 4, 8, 16** (e.g. `{+0.85, -0.85, -0.45, +0.45, +1.00,
       -1.00, -0.20, +0.20, -0.70, +0.70, +0.55, -0.55, -0.95, +0.95, +0.30,
       -0.30}`).
     - `kCharBreathBase16[16]` in `[0.08, 0.95]`, paired inversely with tilt
       (darker/softer slots lean slightly airier, brighter slots clearer, well
       spread across slots `0..15`).
     - `kCharGritBase16[16]` in `[0.08, 0.95]`, paired with positive-tilt slots
       (firmer slots lean slightly grittier, soft slots smooth).
   - Dedicated RNG helpers `hum_vc_rng_next(v)`, `hum_vc_rng_unit(v)`,
     `hum_vc_rng_signed(v)` operating strictly on `v->vcRng` (seeded in
     `create()` / `reset()` with `hum_seed(voice) ^ 0xA5A55A5Au`).
   - Initialize `vcTiltNorm = 0.75f * kCharTiltBase16[v]`,
     `vcBreathNorm = kCharBreathBase16[v]`, `vcGritNorm = kCharGritBase16[v]`
     and `vc*Cur = 0.0f` in `create()` and `reset()`.
   - In `pl_humanize_trigger_voice(h, voice)`:
     - Let `vcEff = hum_clampf(h->params.voiceCharacterPct * 0.01f, 0.0f, 1.0f) * amount;`.
     - If `amount <= 1e-6f` or `vcEff <= 1e-6f`: zero `vc*Cur` and keep base
       norms (`0.75f * kCharTiltBase16[voice]`, etc.) without advancing `v->rng`.
     - Otherwise re-draw jitter using ONLY `v->vcRng`:
       - `v->vcTiltNorm   = hum_clampf(0.65f * kCharTiltBase16[voice] + 0.35f * hum_vc_rng_signed(v), -1.0f, 1.0f);`
       - `v->vcBreathNorm = hum_clampf(0.65f * kCharBreathBase16[voice] + 0.35f * hum_vc_rng_unit(v), 0.0f, 1.0f);`
       - `v->vcGritNorm   = hum_clampf(0.65f * kCharGritBase16[voice] + 0.35f * hum_vc_rng_unit(v), 0.0f, 1.0f);`
   - In `pl_humanize_tick_frame(h, nSamples, activeMask)`:
     - Let `vcEff = hum_clampf(h->params.voiceCharacterPct * 0.01f, 0.0f, 1.0f) * amount;`.
     - When `amount <= 1e-6f` or `vcEff <= 1e-6f`: zero `vcTiltCur`,
       `vcBreathCur`, `vcGritCur` cleanly.
     - Otherwise smoothly glide each active voice's `vcTiltCur`, `vcBreathCur`,
       `vcGritCur` toward `vc*Norm * vcEff` with `tau = 35 ms` (`cVc = 1 - exp(-dt / 0.035f)`),
       flushing denormals (`< PL_HUM_DENORMAL_EPS`).
   - Implement `pl_humanize_voice_char()` (returns `{0,0,0}` when bypassed) and
     `pl_humanize_char_base_tilt_norm(slot)` (returns `0.75f * kCharTiltBase16[slot & 15]`).

---

### 2. Expressive Residual Shaper: `src/dsp/pl_voice_char.{h,c}`

Update `pl_voice_char_process()` and `pl_voice_char_tilt_db()` to consume the
per-voice random coordinates from `pl_humanize` plus `effAmount01` (register
bias):

1. **Updated API in `src/dsp/pl_voice_char.h`:**
   ```c
   /* Analytical target glottal tilt in dB (shared truth between DSP and UI
    * Spectrum Analyzer, 0 % audio CPU).
    * effAmount01  : effective Voice Character strength (humanize01 * char01)
    * targetF0Hz   : voice target F0 in Hz (<= 0 -> neutral mid register)
    * randTiltNorm : per-voice tilt coordinate in [-1, +1] * effAmount01
    */
   float pl_voice_char_tilt_db(float effAmount01, float targetF0Hz,
                               float randTiltNorm);

   /* Magnitude response in dB of the 800-Hz 1-pole bilinear tilt shelf. */
   float pl_voice_char_tilt_mag_db(float tiltDb, float freqHz, double sampleRate);

   /* Process pitched pre-emphasized LPC residual in-place (Audio-thread, RT-safe).
    * effAmount01 <= 1e-6f -> immediate bit-identical no-op bypass.
    */
   void pl_voice_char_process(PL_VoiceChar* vc,
                              float* resid,
                              int nSamples,
                              float effAmount01,
                              float targetF0Hz,
                              int voiced,
                              int nActiveVoices,
                              float randTiltNorm,
                              float randBreathAmt,
                              float randGritAmt);
   ```

2. **Expressive Musical Calibration in `src/dsp/pl_voice_char.c`:**
   - **Keytracking (unchanged smooth curves):**
     - `wLow  = 1.0f - vc_smoothstepf(43.0f, 54.0f, midi)` (`G2..F#3`)
     - `wFry  = 1.0f - vc_smoothstepf(43.0f, 50.0f, midi)` (`G2..D3`, `~98..147 Hz`)
     - `wHigh = vc_smoothstepf(58.0f, 69.0f, midi)` (`Bb3..A4`)
   - **Block 1 — Glottis Tilt (`800 Hz` 1-pole bilinear shelf):**
     - `tiltTargetDb = vc_clampf(effAmount01 * (wLow * 5.0f + wHigh * (-11.0f)) + randTiltNorm * 7.5f, -18.0f, +14.0f);`
     - Effect at `100 %`: Unison/Fixed Stack voices fan across **`±7.5 dB`** (`15 dB` spread!), Sopranos soften cleanly (`−11 dB` bias, down to `−18 dB`), Basses firm up (`+5 dB` bias, up to `+12.5 dB`).
   - **Block 2 — Warm Chest Grit (preserve the 2.5 kHz anti-crackle delta low-pass!):**
     - `gritEff = vc_clampf(effAmount01 * wLow * 0.65f + randGritAmt * (0.55f + 0.45f * wLow), 0.0f, 1.35f);`
     - Keep the clean, non-crackly parameters from the follow-up:
       - `satDrive = 0.55f + 0.70f * gritEff`
       - `satBias  = 0.28f * gritEff`
       - `satMix   = vc_clampf(gritEff * 0.55f, 0.0f, 0.65f)`
       - 1-pole low-pass at `2500 Hz` applied ONLY to `satDelta = deSat - deSt` before mixing and re-emphasizing!
     - Result: Even in Unison/Fixed Stack (`wLow = 0`), individual gritty singers gain warm 2nd-harmonic chest presence (`gritEff` up to `0.55`), while basses stay rich and warm up to `1.35` with ZERO vinyl-dust crackle.
   - **Block 3 — Bass Fry (`f0/2` Sub-Period AM, strictly low register):**
     - `fryDepthTarget = vc_clampf(wFry * (0.08f * effAmount01 + 0.10f * randGritAmt), 0.0f, 0.18f);`
     - Subtle, organic, varied per bass singer, never rattling.
   - **Block 4 — Silky Air Breath (preserve the `2.0..6.5 kHz` band-pass + pre-emph!):**
     - `activeNorm = powf((float)((nActiveVoices > 1) ? nActiveVoices : 1), -0.25f);`
     - `breathGain = vc_clampf((effAmount01 * wHigh * 0.65f + randBreathAmt * (0.50f + 0.50f * wHigh)) * 0.58f * activeNorm, 0.0f, 0.90f);`
     - Keep 2-pole Butterworth HPF @ `2000 Hz` + 1-pole LPF @ `6500 Hz` + matching Pre-Emphasis (`nPre = bp - preA * hpx1`), normalized by `1.0f / 0.45f`, strictly `voiced`-gated and weakly `f0`-modulated.
   - Keep exact `effAmount01 <= 1.0e-6f` no-op bypass and all NaN/denormal guards!

---

### 3. Unified Humanizer Plumbing: `pl_instance` → `pl_poly_swap` → `pl_poly_engine`

Route `PL_PARAM_VOICE_CHARACTER` through `PL_HumanizeParams` (1:1 identical to
`PL_PARAM_HUMANIZE_FORMANT_SPREAD`!), removing the separate standalone
`voiceCharacter` setter chain so there is ONE single clean path:

1. **`src/core/pl_params.c`:**
   - Keep `PL_PARAM_VOICE_CHARACTER` descriptor at index `82` (`"voiceCharacter"`,
     `"Voice Character"`, `PL_PARAM_FLOAT`, `0.0..100.0`, default `0.0`, step
     `1.0`, `automatable = 1`, `unit = "%"`, `PL_TARGET_POLY_ENGINE`).
   - Update only `uiGroup` from `"Formants"` to `"Humanize"` and `doc` to reflect
     Humanizer coupling (`Humanize Amount × Voice Character`, per-voice random
     timbre + register bias, active in Formant Preserve & Flat on LPC motors,
     0 ms latency).
   - `tests/baseline/params_golden.txt` does **not** change (already has the
     exact line for `voiceCharacter`).
2. **`src/core/pl_instance.c`:**
   - In `apply_humanize_params()` (around line 592, right next to
     `hp.formantSpreadPct`):
     ```c
     hp.voiceCharacterPct = pl_clampf(pget(s, PL_PARAM_VOICE_CHARACTER),
                                      0.0f, 100.0f);
     ```
   - Route `case PL_PARAM_VOICE_CHARACTER:` in `apply_parameter_from_params()`
     to `apply_humanize_params(s);` (same group as
     `PL_PARAM_HUMANIZE_FORMANT_SPREAD`).
   - Keep `apply_parameter_from_params(s, PL_PARAM_VOICE_CHARACTER, PL_MODE_RESYNC);`
     in resync.
3. **`src/dsp/pl_poly_swap.{h,c}`:**
   - Store `_Atomic float humVoiceCharPct;` alongside `humFormantSpreadPct` in
     `struct PL_PolySwap`, synced inside `pl_poly_swap_set_humanize()` and
     propagated on engine swap alongside `humFormantSpreadPct`.
   - Remove the now-redundant `pl_poly_swap_set_voice_character()` (check no
     other caller uses it).
4. **`src/dsp/pl_poly_engine.{h,c}`:**
   - Store `PL_ATOMIC_FLOAT humVoiceCharPct;` synced inside
     `pl_poly_engine_set_humanize()` (and remove redundant standalone
     `pl_poly_engine_set_voice_character` / `get_voice_character`, or keep a
     thin helper only if needed — cleaner to match `humFormantSpreadPct`!).
   - Inside `poly_process_voice_lpc_motor()`:
     - Compute `const float humAmt = PL_ATOMIC_LOAD_RLX(&eng->humAmount);`
     - Compute `const float vcPct  = PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);`
     - Compute `const float effVc  = humAmt * (vcPct * 0.01f);`
     - `vcActive = (effVc > 1.0e-5f && vcSlotOk && vcModeActive) ? 1 : 0;`
     - When `vcActive`:
       - Fetch `PL_HumanizeChar hc = { 0.0f, 0.0f, 0.0f };` via
         `if (eng->humanize != NULL) pl_humanize_voice_char(eng->humanize, voiceIdx, &hc);`
       - Call `pl_voice_char_process(&eng->voiceChar[voiceIdx], vo->lpcOut[0], PL_POLY_FRAME_SIZE, effVc, targetF0, vcVoiced, nActiveVoices, hc.tiltNorm, hc.breathAmt, hc.gritAmt);`
     - When `!vcActive`: exact bit-identical bypass (and reset `eng->voiceChar[voiceIdx]` once when transitioning off).

---

### 4. DPF UI Move & Clean Layout (`hosts/dpf/`)

1. **[`hosts/dpf/PitchLabDpfUIDeckCore.cpp`](../hosts/dpf/PitchLabDpfUIDeckCore.cpp):**
   - Remove the `Voice Character` slider and `rowPitchOverride_` from
     `drawDeckFormant()` so `Formant Stage` returns to its clean 5 controls
     (`Formant Mode`, `Formant Model`, `Formant Shift`, `Formant Depth`,
     `LPC Order`).
2. **[`hosts/dpf/PitchLabDpfUIDeckHumanize.cpp`](../hosts/dpf/PitchLabDpfUIDeckHumanize.cpp):**
   - Update `kPresets[4][7]` → `kPresets[4][8]` (8th column = `PL_PARAM_VOICE_CHARACTER`):
     - `Off`          : `0.0f`
     - `Tight Studio` : `25.0f`
     - `Warm Choir`   : `55.0f`
     - `Gospel Loose` : `80.0f`
     and call `setParamValue(PL_PARAM_VOICE_CHARACTER, kPresets[i][7]);` on
     preset click.
   - Right card (`##humB`, `"VOCAL CHARACTER"`):
     - Move the `"0 ms latency · 1/f drift, scoop & character"` note out of the
       bottom row and into the card header's right badge (`"0 ms latency"`,
       `t.textMuted` — right next to `"VOCAL CHARACTER"`, matching the `"ORGANIC"`
       badge on the left card!).
     - Place `drawLabeledSlider("Voice Character", PL_PARAM_VOICE_CHARACTER, t.amber, cw, "%.0f %%");`
       directly between `Formant Spread` and `Attack Retrigger` (7 sliders total).
     - Use comfortable row spacing (`rowPitchOverride_ = (size.y < 240.0f) ? 20.0f : 23.0f;`,
       reset to `0.0f` afterwards) so all 7 sliders fit cleanly with zero
       clipping or scrollbars at both `1140×800` and `760×640`.
     - Below the 7 sliders, show ONLY a contextual amber warning when relevant:
       - If `humAmt > 0.5 && formSpread > 0.05 && fMode != 1`:
         `"Formant Spread requires Formant Mode: Preserve"`
       - Else if `humAmt > 0.5 && vcPct > 0.5 && (fMode == 0 || motor == 0)`:
         `"Voice Character requires Formant Preserve/Flat (LPC)"`
       - Otherwise leave clean breathing space (the `"0 ms latency"` badge is
         already in the card header!).
3. **[`hosts/dpf/PitchLabDpfUIControls.cpp`](../hosts/dpf/PitchLabDpfUIControls.cpp):**
   - Keep `paramEnabled(PL_PARAM_VOICE_CHARACTER)` as `return fMode != 0 && motor != 0;`
     and `paramDisabledReason` as `"Only when Formant != Off (non-vocoder)"`,
     and `"Off"` formatting for `< 0.5f`.
4. **[`hosts/dpf/PitchLabDpfUIHelp.cpp`](../hosts/dpf/PitchLabDpfUIHelp.cpp):**
   - Move `PL_PARAM_VOICE_CHARACTER` from `kFormantIds[]` into `kHumanizeIds[]`
     (right after `PL_PARAM_HUMANIZE_FORMANT_SPREAD`).
   - Update `case PL_PARAM_VOICE_CHARACTER:` help text to explain Humanizer
     coupling (`Humanize Amount × Voice Character`), per-voice randomized timbre
     (great for Unison & Fixed Stack), register bias (chesty basses, soft airy
     sopranos), `Formant Preserve / Flat` on LPC engines, `0 ms` latency, and
     `0 %` bit-identical bypass.
5. **[`hosts/dpf/DpfVizStage.cpp`](../hosts/dpf/DpfVizStage.cpp):**
   - Compute `const float effVc = humAmt * vcAmt;` (where `humAmt` and `vcAmt`
     are already loaded in `computeSpectra()`).
   - Gate the tilt overlay on `if (targetValid && effVc > 0.001f)` (so when
     `Humanize Amount == 0 %`, the analyzer accurately shows zero tilt!).
   - For each active voice `v`, compute:
     `pl_voice_char_tilt_db(effVc, vf0, pl_humanize_char_base_tilt_norm(v) * effVc)`.
   - Now even in **`Fixed Stack` / `Unison` (all voices at the same F0)**, the
     Spectrum Analyzer displays the symmetric per-voice tilt fan in both `Preserve`
     and `Flat` modes!

---

### 5. Tests & Docs

1. **`tests/voice_character_test.c`:**
   - Update calls to the new `pl_voice_char_process()` / `pl_voice_char_tilt_db()`
     signatures, setting `PL_PARAM_HUMANIZE_AMOUNT = 100.0f` alongside
     `PL_PARAM_VOICE_CHARACTER` in `PL_Instance` tests.
   - Add two new assertions:
     - **Humanize-Off Bypass:** `PL_PARAM_HUMANIZE_AMOUNT = 0 %` with
       `PL_PARAM_VOICE_CHARACTER = 100 %` is **100 % bit-identical** to
       `0 %` baseline!
     - **Unison / Fixed Stack Differentiation:** 4-voice Unison (same `targetF0Hz = 220 Hz`,
       mid-register where `wLow = wHigh = 0`) with `Humanize = 100 %`,
       `Voice Character = 100 %` produces clearly distinct per-voice spectra
       (different tilt, breath, and chest warmth across slots `0..3`) and
       remains 100 % deterministic across repeated runs!
2. **`tests/dpf_viz_test.cpp`:**
   - Update the WP-110 `Flat`-mode tilt test to set `PL_PARAM_HUMANIZE_AMOUNT = 100.0f`
     alongside `PL_PARAM_VOICE_CHARACTER = 100.0f`, AND verify that with
     `PL_PARAM_HUMANIZE_AMOUNT = 0.0f` + `PL_PARAM_VOICE_CHARACTER = 100.0f`
     the `Flat` curve stays completely flat (`0.00 dB`).
3. **Existing Humanizer bit-identity tests (`humanize_test`, `formant_humanize_test`,
   `fixed_stack_test`):** Must stay 100 % green without modifying a single
   existing threshold or golden hash!
4. **`docs/PARAMETERS.md` & `docs/SIGNAL_PATHS.md`:**
   - Update the `voiceCharacter` descriptions to note its home in the
     `Humanize` deck (`VOCAL CHARACTER`), coupling to `Humanize Amount`, and
     per-voice randomized timbre (including `Fixed Stack` & `Unison`).

---

## Mandatory Verification Gates

1. `make test` — all core tests green (109/109, including `voice_character`,
   `humanize`, `formant_humanize`, `fixed_stack`, `params`).
2. `make test-dpf` — 3/3 green under ASan/UBSan (`dpf_adapter`, `dpf_presets`,
   `dpf_viz`).
3. `python3 tests/ui_param_coverage.py` — `83/83`, exit code 0.
4. `make` — Release build (CLAP, LV2, VST3, Standalone), 0 warnings in touched
   files.
5. `./scripts/ci.sh --fast` — clean green pass.
6. Report changed files, test results, and confirm zero audio baselines or
   `params_golden.txt` lines were unexpectedly altered.
