# WP-110 — `Voice Character` (Residual-Timbre-Shaping for LPC Engines)

## Context & Goal

Add a musical, zero-latency **`Voice Character`** macro parameter (`0..100 %`,
default `0 %`) that shapes each voice's pitch-shifted LPC **excitation residual**
*after* pitch shifting and *before* re-imposing the vocal tract formant filter
(`pl_lpc_synthesize`), making multi-voice choirs sound like distinct real singers
rather than copies of a single vocal tract:

- **Low voices (Bass / Baritone, `< ~C3`):** firmer chesty glottal tilt, gentle
  warm asymmetric saturation (grit), and subtle period-doubling AM (`f0/2` vocal
  fry / creak below `~150 Hz`).
- **High voices (Alto / Soprano, `> ~E4`):** softer, rounder negative glottal
  tilt plus subtle, `voiced`-gated, vocal-tract-filtered aspiration breath above
  `1.8 kHz` (gently scaled against choir hiss build-up).
- **Mid voices (`~C3..E4`):** smooth, largely neutral transition with subtle,
  deterministic per-slot singer variance (zero-mean across the 16 voice slots).
- **Formant-mode behavior (explicit user decision):**
  - `Formant = Off` (`IGNORE`): **completely inactive** (`0 %` extra CPU,
    bit-identical bypass).
  - `Formant = Preserve` (`PRESERVE` — Classic LPC, Cepstrum LPC, or NN):
    **active** on the pitched residual immediately before `pl_lpc_synthesize()`,
    so the vocal tract filter sits naturally over tilt, grit, fry, and breath.
  - `Formant = Flat` (`REMOVE`): **active** directly on the pitched flattened
    residual, so the residual shaping is both audible and immediately visible in
    the UI Spectrum Analyzer.
- **Engine scope (this package):** All 4 unified LPC motors (**WSOLA, PSOLA,
  Pitch-Sync FFT, Multi-Res FFT**) via a single shared call site in
  `poly_process_voice_lpc_motor()`. Classic **Phase Vocoder** (`motor == 0`,
  STFT-only Cepstrum without a time-domain residual) is intentionally out of
  scope for WP-110 (control disabled in UI with clear reason, zero changes to
  `sparta_pitch_shift.c`).

**Hard real-time & quality invariants:**
- **0 ms (0 samples) extra latency** — reported latency and dry PDC stay
  unchanged; no motor rebuild or swap when changing `Voice Character`.
- **0 % CPU & 100 % bit-identical bypass** when `voiceCharacter == 0 %` (or
  when `Formant = Off`).
- **Negligible CPU at 16 voices @ 48 kHz / 128-sample quantum:** offline
  prototype in `tmp/eval_voice_character.c` measured **19.8 µs / block**
  (`0.74 %` of the `2666.7 µs` real-time budget).
- **Zero audio-thread allocations, locks, logs, or NaN/Denormal leaks.**

---

## Reference Prototype & Offline Evaluation Findings

A working standalone reference prototype is already available in the workspace
(untracked, do **not** commit):

- [`tmp/eval_voice_character.c`](../tmp/eval_voice_character.c) — tested on
  `datasets/Nicolas Amazing Grace.wav` and `datasets/Nicolas Vocal Riff.wav`
  (4V SATB, 16V Big Choir + Humanizer, Flat mode, Solo Bass, Solo Soprano).

**Two key DSP findings already validated in `tmp/eval_voice_character.c` (MUST
be preserved in the production module):**

1. **Pre-Emphasis round-trip around Bass Grit `tanh` saturation:**
   `pl_lpc_analyze()` outputs a *pre-emphasized* residual (`+6 dB/oct` above
   `50 Hz`, `preAlpha = pl_lpc_preemphasis_alpha(sr)`), and `pl_lpc_synthesize()`
   undoes it via De-Emphasis at the end. Running nonlinear `tanh` directly on
   the pre-emphasized residual causes high-frequency intermodulation to leak
   into `50–150 Hz` and get boosted by `+3..+5 dB` by De-Emphasis.
   **Solution (validated):** Before `tanh`, run a 1-pole De-Emphasis
   (`deSt = y + preA * deSt`), apply RMS-normalized asymmetric `tanh` on `deSt`
   so the true fundamental drives warm musical 2nd/3rd harmonics, then re-apply
   Pre-Emphasis (`y = deMix - preA * rePx1`). This eliminates sub-bass mud and
   automatically removes any DC offset without needing a separate DC blocker!
2. **Breath calibration (updated from user listening feedback):**
   In the solo Soprano evaluation (`22_amazing_grace_soprano_solo_100.wav`), the
   prototype's `0.48f` base breath factor was slightly too breathy solo.
   **Production starting value:** reduce the base breath gain from `0.48f` to
   **`0.32f`** (`~-3.5 dB`), keeping the `N^(-0.25)` choir scaling (since
   `pl_poly_engine` voice mixing already normalizes by `1/sqrt(N)`), the
   `1.8 kHz` 2-pole Butterworth HPF + matching `1 - preA * z^-1` Pre-Emphasis,
   strict `voiced` gating, and weak `f0`-synchronous modulation.

---

## Hard Constraints (`AGENTS.md`)

- **Branch:** Implement on a dedicated feature branch `feat/wp110-voice-character`
  branched from `main`. Do **not** merge to `main` and do **not** `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`,
  `build-dg/`, `third_party/`, or audio baseline files in `tests/baseline/*`
  (the **only** authorized baseline update is appending the single new parameter
  line for `voiceCharacter` at the end of `tests/baseline/params_golden.txt`).
- **Scope is scope:** No changes to `sparta_pitch_shift.c`, no new UI presets,
  no unrelated refactors, no extra host parameters beyond the single new
  `PL_PARAM_VOICE_CHARACTER` (total host parameters: **`82 → 83`**).
- **Pure C11 in `src/dsp/` and `src/core/`:** No C++, no DPF/ImGui includes,
  public symbols prefixed with `pl_`.
- **Audio-thread rules:** Zero `malloc`/`free`, locks, logs, file IO, or
  non-finite outputs in `pl_voice_char_process()`.
- **Do NOT commit anything from `tmp/`.**

---

## Architecture & File-by-File Plan

### 1. New Pure-C11 DSP Module: `src/dsp/pl_voice_char.h` & `src/dsp/pl_voice_char.c`

Create a self-contained, zero-allocation (stack/struct-embeddable) C11 module
with public prefix `pl_voice_char_` (mirroring `tmp/eval_voice_character.c`
with production hygiene and denormal/NaN guards):

**Public API (`src/dsp/pl_voice_char.h`):**
```c
#define PL_VOICE_CHAR_MAX_VOICES ( 16 )

typedef struct {
    int      slot;
    double   sr;
    double   preAlpha;
    double   tiltK;       /* tan(pi * 800 / sr) */

    /* 1-pole / 1-zero bilinear glottal tilt shelf (0 dB @ 800 Hz) */
    float    tiltDbCur;
    float    tiltX1;
    float    tiltY1;

    /* Aspiration: per-slot xorshift32 + 2-pole Butterworth HPF @ 1.8 kHz + pre-emph */
    uint32_t rng;
    float    hpB0, hpB1, hpB2, hpA1, hpA2;
    float    hpX1, hpX2, hpY1, hpY2;
    float    hpPreX1;

    /* Envelopes, voiced gate, f0/fry phase, de-/re-emphasis for grit */
    float    rmsSqEnv;
    float    deState;
    float    deRmsSqEnv;
    float    rePreX1;
    float    voicedEnv;
    double   f0Phase;     /* [0..2) for f0/2 sub-period AM and f0 breath AM */
} PL_VoiceChar;

/* Configure coefficients & deterministic slot seed/phase (Control/prepare). */
void pl_voice_char_prepare(PL_VoiceChar* vc, int slot, double sampleRate);

/* Clear filter/envelope state while keeping sr, slot, and coefficients.
 * Resets PRNG and f0Phase to deterministic slot defaults. Audio-thread safe. */
void pl_voice_char_reset(PL_VoiceChar* vc);

/* Process pitched pre-emphasized LPC residual in-place (Audio-thread, RT-safe).
 *
 * amount01      : 0.0 .. 1.0 (<= 1e-6f -> immediate exact no-op bypass)
 * targetF0Hz    : voice's target fundamental frequency in Hz
 * voiced        : 1 = voiced vowel/note, 0 = unvoiced consonant/silence
 * nActiveVoices : active sounding voices (>= 1) for gentle anti-hiss scaling
 * humVariance01 : 0.0 .. 1.0 (Humanizer master amount, scales slot variance)
 */
void pl_voice_char_process(PL_VoiceChar* vc,
                           float* resid,
                           int nSamples,
                           float amount01,
                           float targetF0Hz,
                           int voiced,
                           int nActiveVoices,
                           float humVariance01);
```

**DSP specification (keep constants clearly documented at top of `pl_voice_char.c`):**
- **Bypass:** If `vc == NULL || resid == NULL || nSamples <= 0 || amount01 <= 1.0e-6f` → return immediately without touching `resid`.
- **Deterministic 16-slot zero-mean variance tables:**
  - `kSlotTiltDb[16]` in `[-1.4, +1.4] dB`
  - `kSlotBreathMul[16]` in `[0.78, 1.24]`
  - `kSlotGritMul[16]` in `[0.78, 1.22]`
  - Initial `f0Phase = (double)(slot & 15) * (2.0 / 16.0)` so unison basses never dip in phase.
  - Variance scale: `varScale = 0.5f + 0.5f * clamp(humVariance01, 0, 1)` (provides subtle individual singer differentiation even with Humanizer off, widening gently with Humanizer).
- **Register keytracking from `targetF0Hz` (`midi = 69 + 12 * log2(f0 / 440)`):**
  - `wLow  = 1.0f - smoothstep(43.0f, 54.0f, midi)` (`<= G2` full, `C3` ~50%, `>= F#3` 0%)
  - `wFry  = 1.0f - smoothstep(45.0f, 52.0f, midi)` (`<= A2` full, `C3` ~50%, `>= E3` 0%)
  - `wHigh = smoothstep(58.0f, 69.0f, midi)` (`<= Bb3` 0%, `E4` ~55%, `>= A4` full)
- **Block 1 — Glottis-Tilt (1-pole/1-zero bilinear shelf @ `800 Hz`, exact 0 dB pivot):**
  - `tiltTargetDb = clamp(amount01 * (wLow * 4.0f + wHigh * (-7.5f) + kSlotTiltDb[slot] * varScale), -14.0f, 10.0f)`
  - Smooth `tiltDbCur` per block with `tau = 20 ms`.
  - Bilinear transform: `g = 10^(tiltDbCur / 40)`, `K = tan(pi * 800 / sr)`, `a0 = 1 + g*K`, `b0 = (g + K)/a0`, `b1 = (K - g)/a0`, `a1 = (g*K - 1)/a0`.
- **Block 2 — Bass Grit (asymmetric `tanh` in de-emphasized space):**
  - `gritAmt = clamp(amount01 * wLow * (1.0f + (kSlotGritMul[slot] - 1.0f) * varScale), 0.0f, 1.5f)`
  - Always track `deSt = y + preA * deSt` and `deRmsSq` smoothly (`tau = 25 ms`) so toggling grit across register boundaries is click-free.
  - When `gritAmt > 1e-4f && vEnv > 1e-4f`:
    - `satDrive = 0.85f + 1.25f * gritAmt`, `satBias = 0.42f * gritAmt`
    - `u = clamp(deSt / (deRms + 1e-4f), -6.0f, 6.0f)`
    - `s = (tanhf(satDrive * (u + satBias)) - tanhf(satDrive * satBias)) * satComp`
      where `satComp = 1.0f / (satDrive * sech^2(satDrive * satBias) + 1e-5f)`
    - Blend `deMix = deSt + (satMix * vEnv) * (s * (deRms + 1e-4f) - deSt)` (`satMix = clamp(gritAmt * 0.85f, 0, 1)`)
    - Re-emphasize: `y = deMix - preA * rePx1; rePx1 = deMix;`
  - Otherwise: `rePx1 = deSt;` (keep state aligned!).
- **Block 3 — Bass Fry / Creak (Sub-Period AM at `f0/2`):**
  - `fryDepth = clamp(amount01 * wFry * 0.28f * (1.0f + (kSlotGritMul[slot] - 1.0f) * varScale), 0.0f, 0.50f)`
  - When `fryDepth > 1e-4f && vEnv > 1e-4f`:
    - `d = fryDepth * vEnv`
    - `mod = 1.0f - d * 0.5f * (1.0f - cosf(PI * ph))`
    - `y *= mod / (1.0f - 0.5f * d)` (energy-compensated, smooth, click-free).
- **Block 4 — Aspiration / Breath (high voices, `voiced`-gated):**
  - `activeNorm = powf((float)max(1, nActiveVoices), -0.25f)`
  - `breathGain = clamp(amount01 * wHigh * 0.32f * (1.0f + (kSlotBreathMul[slot] - 1.0f) * varScale) * activeNorm, 0.0f, 0.75f)`
  - When `breathGain > 1e-5f && vEnv > 1e-4f && rms > 1e-5f`:
    - `xorshift32` white noise in `[-1, +1]` → 2-pole Butterworth HPF @ `1800 Hz` → matching Pre-Emphasis `nPre = hp - preA * hpx1`
    - `f0Mod = 0.78f + 0.22f * sinf(2 * PI * ph)`
    - `y += nPre * (rms / 0.78f) * breathGain * vEnv * f0Mod`
- **Denormal / NaN safety:** Clamp/zero any non-finite filter state (`!isfinite(...)`) and flush tiny denormals (`fabsf(s) < 1e-20f ? 0.0f : s`) on saved states at block end.
- **CMake registration:** Add `src/dsp/pl_voice_char.c` to `pl_dsp` in [`CMakeLists.txt`](../CMakeLists.txt) (right alongside `src/dsp/pl_humanize.c`).

---

### 2. Host Parameter Contract (`82 → 83`): `src/core/pl_params.{h,c}`

- Append `PL_PARAM_VOICE_CHARACTER` at the **very end** of `PL_ParamId` in
  [`src/core/pl_params.h`](../src/core/pl_params.h) (index `82`, directly after
  `PL_PARAM_VOICE_UNISON`; `PL_PARAM_COUNT` becomes `83`).
- Descriptor in [`src/core/pl_params.c`](../src/core/pl_params.c):
  - `id`: `"voiceCharacter"`
  - `label`: `"Voice Character"`
  - `type`: `PL_PARAM_FLOAT`
  - `min`: `0.0`, `max`: `100.0`, `def`: `0.0`, `step`: `1.0`
  - `automatable`: `1`
  - `choices`: `NULL`, `nChoices`: `0`
  - `unit`: `"%"`
  - `uiGroup`: `"Formants"`
  - `doc`: `"Residual timbre shaping (0 % = bit-identical bypass): firmer gritty basses, softer airy sopranos, subtle per-voice variance (active in Formant Preserve & Flat on LPC engines, 0 ms latency)."`
  - `target`: `PL_TARGET_POLY_ENGINE`
- Update [`tests/baseline/params_golden.txt`](../tests/baseline/params_golden.txt):
  append the single line:
  ```
  voiceCharacter	float	0	100	0	1	1	POLY_ENGINE	-
  ```
  (all 82 existing lines remain untouched).

---

### 3. Lock-Free Engine Plumbing: `pl_instance` → `pl_poly_swap` → `pl_poly_engine`

Follow the exact same lock-free atomic pattern used by `formantMix` / `humFormantSpreadPct` (no rebuild, no swap, live audio-thread read):

1. **[`src/dsp/pl_poly_engine.h`](../src/dsp/pl_poly_engine.h) & [`src/dsp/pl_poly_engine.c`](../src/dsp/pl_poly_engine.c):**
   - Add `PL_ATOMIC_FLOAT voiceCharacterPct;` and `PL_VoiceChar voiceChar[PL_MAX_VOICES];`
     to `struct PL_PolyEngine`.
   - Public setter/getter:
     - `void  pl_poly_engine_set_voice_character(PL_PolyEngine* eng, float pct);`
       (clamps to `[0.0f, 100.0f]`, relaxed atomic store — audio-thread/control-thread safe).
     - `float pl_poly_engine_get_voice_character(const PL_PolyEngine* eng);`
   - Initialize `voiceCharacterPct = 0.0f` in `create()`, call
     `pl_voice_char_prepare(&eng->voiceChar[v], v, sampleRate)` in `prepare()`,
     and call `pl_voice_char_reset(&eng->voiceChar[v])` in `reset()`.
   - In the per-frame voice loop (around line 3100):
     - Count `nActiveVoices` (number of slots `0..nV-1` with
       `pl_voice_pool_voice_needs_process(eng->pool, vv) != 0`, clamped `>= 1`).
     - Pass `v` (`voiceIdx`) and `nActiveVoices` into
       `poly_process_voice_lpc_motor()`.
   - Inside `poly_process_voice_lpc_motor()` (right after `ops->processLpc(...)`
     and inside `if (anyLess || vo->formantWarm > 0 || warmDone)`, **before** the
     `if (usePreserve) ... else /* useRemove (Flat) */` split):
     ```c
     const float vcPct = PL_ATOMIC_LOAD_RLX(&eng->voiceCharacterPct);
     if (vcPct > 1.0e-4f && voiceIdx >= 0 && voiceIdx < PL_MAX_VOICES) {
         float targetF0 = 220.0f * frameF;
         if (eng->detVoiced && eng->detF0 > 20.0f) {
             targetF0 = eng->detF0 * frameF;
         } else if (vo->note >= 0 && vo->note <= 127) {
             targetF0 = 440.0f * powf(2.0f, ((float)vo->note - 69.0f) / 12.0f);
         }
         const int vcVoiced = (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0;
         const float humVar = PL_ATOMIC_LOAD_RLX(&eng->humAmount);
         pl_voice_char_process(&eng->voiceChar[voiceIdx],
                               vo->lpcOut[0], PL_POLY_FRAME_SIZE,
                               vcPct * 0.01f, targetF0, vcVoiced,
                               nActiveVoices, humVar);
     }
     ```
   - **Important edge-case check in `pl_poly_engine.c` (line 3078):**
     Verify that `lpcShared` also runs on the very first frame when
     `modeRemove` (`Flat`) is active (`if (modePreserve || modeRemove || vv_vo->formantWarm != 0 || vv_vo->formantBlend < 1.0f)` — wait: check if `modeRemove` already works cleanly in existing `lpc_cepstrum_test` / `formant_depth_shift_test`; do not break existing tests!).
   - **State reset on `0 %` transition:** If `vcPct <= 1.0e-4f`, do **not** call
     `pl_voice_char_process()` (exact bit-identical bypass!). Optionally track a
     per-voice `vcWasActive` flag so returning from `> 0 %` to `0 %` resets the
     filter state cleanly before the next activation.

2. **[`src/dsp/pl_poly_swap.h`](../src/dsp/pl_poly_swap.h) & [`src/dsp/pl_poly_swap.c`](../src/dsp/pl_poly_swap.c):**
   - Add `_Atomic float voiceCharacterPct;` to `struct PL_PolySwap` (default `0.0f`).
   - Add `void pl_poly_swap_set_voice_character(PL_PolySwap* s, float pct);`
     (stores atomic and forwards to active engine, identical to
     `pl_poly_swap_set_formant_mix()`).
   - Propagate `PL_POLY_LOAD_RLX(&s->voiceCharacterPct)` to newly built engines
     in the engine configuration helper (alongside `formantMix` / `formantShift`
     around line 259 of `pl_poly_swap.c`) so motor/FFT swaps preserve the live
     setting!

3. **[`src/core/pl_instance.c`](../src/core/pl_instance.c):**
   - Handle `case PL_PARAM_VOICE_CHARACTER:` in `apply_parameter_from_params()`
     calling `pl_poly_swap_set_voice_character(s->polySwap, pget(s, PL_PARAM_VOICE_CHARACTER))`.
   - Include `apply_parameter_from_params(s, PL_PARAM_VOICE_CHARACTER, PL_MODE_RESYNC);`
     in the full resync block (alongside `PL_PARAM_HUMANIZE_FORMANT_SPREAD`, line 1476).

---

### 4. DPF UI Integration (`hosts/dpf/`)

Keep the UI clean, consistent, and `83/83` covered by `tests/ui_param_coverage.py`:

1. **[`hosts/dpf/PitchLabDpfUIDeckCore.cpp`](../hosts/dpf/PitchLabDpfUIDeckCore.cpp)** (`drawDeckFormant`, `Formant Stage` card):
   - Add `drawLabeledSlider("Voice Character", PL_PARAM_VOICE_CHARACTER, t.violet, cw, "%.0f %%");`
     right below `LPC Order`.
   - Use `rowPitchOverride_ = (size.y < 240.0f) ? 22.0f : 0.0f;` (restoring `0.0f`
     after the card's sliders) so all 6 controls fit cleanly without clipping or
     scrollbars even at the minimum `760×640` window size.
2. **[`hosts/dpf/PitchLabDpfUIControls.cpp`](../hosts/dpf/PitchLabDpfUIControls.cpp):**
   - `paramEnabled(PL_PARAM_VOICE_CHARACTER)`: `return fMode != 0 && motor != 0;`
     (enabled in `Formant = Preserve` AND `Formant = Flat` on all 4 LPC motors;
     disabled when `Formant = Off` or `Phase Vocoder`).
   - `paramDisabledReason(PL_PARAM_VOICE_CHARACTER)`:
     `return "Only when Formant != Off (non-vocoder)";`
   - Value display formatting: `"Off"` when `v < 0.5f`, otherwise `"%.0f %%"`.
3. **[`hosts/dpf/PitchLabDpfUIHelp.cpp`](../hosts/dpf/PitchLabDpfUIHelp.cpp):**
   - Add `case PL_PARAM_VOICE_CHARACTER:` in `paramHelp()` explaining the
     register-based timbre shaping (firmer/grittier basses, softer/airy sopranos,
     subtle per-voice variance; active in Formant Preserve & Flat on LPC engines;
     0 ms latency; 0 % = bit-identical bypass).
   - Add `PL_PARAM_VOICE_CHARACTER` to `kFormantIds[]` in the Help overlay.
4. **No changes to `DpfPresets.cpp`:** All factory presets default `voiceCharacter`
   to `0.0 %` (bit-identical to existing behavior until the user turns it up).

---

### 5. Tests & Documentation

1. **New Unit & Integration Test Target: `tests/voice_character_test.c`**
   (registered in `tests/CMakeLists.txt` with `LABELS "core"`, per `AGENTS.md`):
   - **VC1 — Exact Bit-Identical Bypass:**
     - Direct `pl_voice_char_process()` with `amount01 = 0.0f` leaves buffer bit-for-bit identical (`memcmp == 0`).
     - End-to-end `PL_Instance` (WSOLA + Cepstrum LPC `Preserve`, WSOLA `Flat`, PSOLA `Preserve`, Multi-Res `Preserve`) with `voiceCharacter = 0 %` is bit-identical to baseline (`maxDiff == 0.0`), and `Formant = Off` with `voiceCharacter = 100 %` is bit-identical to `voiceCharacter = 0 %`.
   - **VC2 — Register-Specific Acoustic Direction (Bass vs. Soprano):**
     - Synthetic glottal pulse train at Bass `90 Hz` (`wLow = 1, wFry = 1`): `voiceCharacter = 100 %` produces measurable harmonic enrichment + `f0/2` sub-period modulation without NaN/Inf, clipping, or > +2 dB sub-bass mud blow-up after De-Emphasis.
     - Synthetic pulse train at Soprano `520 Hz` (`wHigh = 1`): negative tilt softens `2.5–5 kHz` harmonics relative to `150–400 Hz`, and `voiced = 1` adds controlled `> 1.8 kHz` aspiration while `voiced = 0` (silence/unvoiced) adds **zero** noise tail (`< -80 dBFS`).
   - **VC3 — Active in Both `Preserve` AND `Flat` (`REMOVE`) on `PL_Instance`:**
     - Run `PL_Instance` (WSOLA + Cepstrum LPC, 4-voice SATB or Fixed Stack `−12 / 0 / +12 st`): verify `voiceCharacter = 100 %` produces a clear, bounded, click-free difference (`diff > -25 dB`, `0` clips, `0` NaN/Inf) in **both** `Formant = Preserve` and `Formant = Flat`, with **0 samples latency change** (`pl_instance_latency()` identical for `0 %` and `100 %`).
   - **VC4 — Multi-Voice Scaling & Determinism:**
     - 16 voices active: breath noise stays bounded (does not blow up vs. 4 voices), distinct slots produce distinct deterministic outputs, and repeating an identical run is 100 % bit-identical.
   - **VC5 — Stress / Safety:**
     - Live `0 % ↔ 100 %` parameter toggling, `44.1 / 48 / 96 kHz` sample rates, and motor switching (`WSOLA ↔ PSOLA ↔ PSYNC ↔ Multi-Res`) produce zero NaN/Inf, zero clicks, and preserve `voiceCharacter` across swaps.

2. **Existing Contract Test Updates (`82 → 83`):**
   - [`tests/params_test.c`](../tests/params_test.c): add `"voiceCharacter"` to
     the expected ID list AND to the automatable-ID helper list, update
     `expectedCount == 83` / `pl_params_count() == 83` / `PL_PARAM_COUNT == 83`,
     and add descriptor checks (`index 82`, `0..100`, default `0`,
     `automatable == 1`, `PL_TARGET_POLY_ENGINE`).
   - [`tests/dpf_adapter_test.cpp`](../tests/dpf_adapter_test.cpp): update
     `PL_PARAM_COUNT == 83` assertions and add a parameter roundtrip check for
     `PL_PARAM_VOICE_CHARACTER` (index `82`).
   - Verify `python3 tests/ui_param_coverage.py` reports **`83/83`**!

3. **Parameter & Signal-Path Documentation:**
   - [`docs/PARAMETERS.md`](../docs/PARAMETERS.md): add `voiceCharacter` entry
     (range `0.0 … 100.0 %`, step `1.0`, default `0.0`, automatable `ja`, target
     `POLY_ENGINE`, active in `Preserve` & `Flat` on LPC motors, `0 ms` latency).
   - [`docs/SIGNAL_PATHS.md`](../docs/SIGNAL_PATHS.md): add `voiceCharacter` row
     to the parameter table in §2.

---

## Verification Checklist (Mandatory Before Handing Back)

1. `make test` — all core tests green (109/109 including new `voice_character`).
2. `make test-dpf` — `dpf_adapter`, `dpf_presets`, `dpf_viz` all green under ASan/UBSan.
3. `python3 tests/ui_param_coverage.py` — `83/83` covered, exit code 0.
4. `make` — full DPF Release build (CLAP, LV2, VST3, Standalone) compiles cleanly with 0 warnings in touched files.
5. `./scripts/ci.sh --fast` — clean green pass (core + DPF + ASan/UBSan + TSan).
6. Report clearly: changed files, `params_golden.txt` diff (1 appended line only), test counts, and any open observations.
