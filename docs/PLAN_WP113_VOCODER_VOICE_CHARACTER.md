# Plan WP-113: Voice Character in Phase Vocoder (Hybrid Spectral Tilt & Pre-Formant Air + Post-OLA Grit/Fry)

**Branch:** `feat/wp113-vocoder-voice-character` (branch off `main` at `7ec3bfe`)
**Dependencies:** `main` (post-`WP-76`, 84 host parameters)
**Host Parameters:** **0 new parameters** (`84` unchanged; `tests/baseline/params_golden.txt` MUST remain **100 % untouched** — only the human-readable description string of `PL_PARAM_VOICE_CHARACTER` in `src/core/pl_params.c` is updated and `docs/PARAMETERS.md` regenerated via `scripts/gen_parameters_doc.py`).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Extra CPU:** **0.00 %** at `Voice Character = 0 %` / `Humanize = 0 %` / `Formant = Off` (bit-identical bypass); measured **+2.07 %** (`+55 µs / 2667 µs` budget, Release `-O3`) at full 16-voice polyphony with all voices running Tilt + Air + Post-OLA Grit/Fry (`10.9 % → 13.0 %`, 87 % headroom; spectral Tilt+Air alone is `~0.1 %`).
**Audio & Golden Baselines:** `ab_null`, `offline_render.txt`, `instance_render.txt`, `latency_matrix.txt`, and `params_golden.txt` MUST remain **100 % bit-identical and untouched** (`git diff -- tests/baseline/` MUST be empty!).

### Strict Rules (`AGENTS.md` / `OPEN_TOPICS.md`)
- **Do NOT touch:** `datasets/`, `third_party/`, `build-dg/`, `tests/baseline/*`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
- **No `-march=native`, no `-ffast-math`, no `git push`, no merge to `main`.**
- **Pure C11 in `src/dsp/`:** zero C++ / DPF / ImGui headers, zero allocations/locks/logs/file-IO in the audio thread, denormal/NaN safe.
- **ZERO existing test thresholds may be relaxed.**
- **Strict isolation:**
  - `pl_voice_char_process()` (the existing 4-LPC-motor residual path) MUST remain **100 % bit-identical**.
  - `Multi-Res FFT` (`pl_multires.c`) uses `sparta_pitchShift` internally AND already runs `pl_voice_char_process()` on its LPC residual: `sparta_pitchShift`'s Voice Character MUST default to `OFF` (`effAmount01 = 0.0f`) and ONLY `PL_VOICE_MOTOR_VOCODER` in `pl_poly_engine.c` may enable it — zero double application!
  - `Voice Character = 0 %` OR `Humanize Amount = 0 %` OR `Formant = Off` MUST remain a **100 % bit-identical bypass**.
- **Do NOT commit anything from `tmp/`.**

---

## 0. Phase-0 Empirical Calibration (`tmp/wp113_phase0/`)

Phase-0 measurements on real vocals (`Vowel A`, `Vowel U`, `E4 Grace`, `Chest Voice`, `16× Unison`, `FFT 2048/4096`) calibrated **Option A (Hybrid)** directly against our `WP-110` `WSOLA + Cepstrum LPC` reference:

| Clip / Scenario | Reference (`WSOLA WP-110 100 %`) | Vocoder Option A (`kAir = 0.42`, `grit = 1.0`) |
|---|---|---|
| Soprano `Vowel A` (`+12 st`, `Preserve`) | `ΔRMS −0.17`, `ΔAir −1.30 dB`, Flatness `→ −11.77 dB` | `ΔRMS −0.20`, `ΔAir −1.21 dB`, Flatness `→ −12.3 dB` |
| Soprano `Vowel U` (`+12 st`, `Preserve`) | `ΔRMS −0.12`, `ΔAir −2.15 dB` (dark U-vowel shades air!) | `ΔRMS −0.17`, `ΔAir −1.55 dB` (pre-formant `fenv` shades U!) |
| Soprano `Vowel A` (`+12 st`, `Flat`) | `ΔAir −0.44 dB` | `ΔAir −0.47 dB` (`0.03 dB` match!) |
| Bass `Chest Voice` (`−7 st`, `Preserve`) | `ΔLow −1.89`, `ΔMid −0.24`, `ΔAir +1.53`, `ΔHF +1.65 dB` | `ΔLow −1.94`, `ΔMid −0.41`, `ΔAir +1.21`, `ΔHF +1.88 dB`, `DC 5e-4` |
| `16× Unison` (`+7 st`, `Preserve`) | `N^-0.25` anti-hiss + per-slot fan-out | **`4.70 dB`** per-slot `2–6.5 kHz` spread, `ΔRMS −0.26 dB`, no hiss carpet |
| CPU (`16v`, `-O3`, Quantum 128) | `~0.74 %` on LPC | `FFT 2048/4096`: `10.95 % → 13.02 %` (`+2.07 %`, spectral alone `~0.1 %`) |

---

## 1. Exact Implementation Specification

### 1.1 Shared Breath-Gain Helper & Post-OLA Grit/Fry Path (`src/dsp/pl_voice_char.{h,c}`)

Keep `pl_voice_char_process()` **100 % bit-identical** for the 4 LPC motors!

1. **Header (`src/dsp/pl_voice_char.h`):**
   - Add 2 tiny state fields to `PL_VoiceChar` for the post-OLA 20-Hz DC blocker (cleared automatically in `pl_voice_char_prepare()` / `pl_voice_char_reset()` via `memset(vc, 0, sizeof(*vc))`):
     ```c
     /* WP-113: 20-Hz DC blocker for post-OLA asymmetric grit on Phase Vocoder */
     float    dcX1;
     float    dcY1;
     ```
   - Declare two new C11 functions:
     ```c
     /* Shared single source of truth for air-band breath gain (WP-110 / WP-113).
      * Pure math, no state, audio-thread safe. */
     float pl_voice_char_breath_gain(float effAmount01, float targetF0Hz,
                                     int nActiveVoices, float randBreathAmt);

     /* WP-113: Post-OLA time-domain Bass-Grit (< 2.5 kHz, DC-blocked) and
      * Bass-Fry (f0/2 AM < ~147 Hz) for the Phase Vocoder output (already
      * de-emphasized audio; Tilt & Pre-Formant Air run inside sparta_pitchShift).
      * effAmount01 <= 1e-6f -> immediate exact bit-identical no-op bypass. */
     void pl_voice_char_process_post_audio(PL_VoiceChar* vc,
                                           float* audio,
                                           int nSamples,
                                           float effAmount01,
                                           float targetF0Hz,
                                           int voiced,
                                           float randGritAmt);
     ```

2. **Implementation (`src/dsp/pl_voice_char.c`):**
   - **`pl_voice_char_breath_gain()`:** Extract the exact existing `activeNorm` + `breathGain` computation from `pl_voice_char_process()` (lines ~264–270) into `pl_voice_char_breath_gain()` and call it from `pl_voice_char_process()` so LPC and Phase Vocoder share one exact formula (verify bit-identity on existing `VC1–VC6`!).
     ```c
     float pl_voice_char_breath_gain(float effAmount01, float targetF0Hz,
                                     int nActiveVoices, float randBreathAmt)
     {
         float midi, wHigh, rnd, activeNorm;
         if (!isfinite(effAmount01) || !(effAmount01 > 0.0f))
             return 0.0f;
         if (effAmount01 > 1.0f)
             effAmount01 = 1.0f;
         midi  = vc_midi_from_f0(targetF0Hz);
         wHigh = vc_smoothstepf(58.0f, 69.0f, midi);
         rnd   = isfinite(randBreathAmt) ? vc_clampf(randBreathAmt, 0.0f, 1.0f)
                                         : 0.0f;
         activeNorm = powf((float)((nActiveVoices > 1) ? nActiveVoices : 1),
                           -0.25f);
         return vc_clampf(
             (effAmount01 * wHigh * 0.65f
              + rnd * (0.50f + 0.50f * wHigh)) * 0.58f * activeNorm,
             0.0f, 0.90f);
     }
     ```
   - **`pl_voice_char_process_post_audio()`:**
     - Immediate exact bypass if `vc == NULL || audio == NULL || nSamples <= 0 || !isfinite(effAmount01) || !(effAmount01 > 1.0e-6f)`.
     - Clamp `effAmount01 <= 1.0f`, `rndGrit = clamp(randGritAmt, 0, 1)`.
     - Compute `midi = vc_midi_from_f0(targetF0Hz)`, `wLow = 1.0f - vc_smoothstepf(43.0f, 54.0f, midi)`, `wFry = 1.0f - vc_smoothstepf(43.0f, 50.0f, midi)`.
     - Compute exact same `gritAmt` (`clamp(effAmount01 * wLow * 0.65f + rndGrit * (0.55f + 0.45f * wLow), 0.0f, 1.35f)`) and `fryDepthTarget` (`clamp(wFry * (0.08f * effAmount01 + 0.10f * rndGrit), 0.0f, 0.18f)`).
     - `doGrit = (gritAmt > 1.0e-4f)`, `doFry = (fryDepthTarget > 1.0e-4f)`. If `!doGrit && !doFry`, return early (saves CPU on pure-soprano voices with zero grit!).
     - Exact same `satDrive`, `satBias`, `satOff`, `sech2`, `satComp`, `satMix`, `rmsCoef` (`25 ms`), `vAtkCoef` (`12 ms`), `vRelCoef` (`20 ms`), `satLpCoef` (`2500 Hz`), `phaseInc` (`targetF0Hz / sr`) as `pl_voice_char_process()`, plus 20-Hz DC blocker coefficient `dcR = expf(-2.0f * (float)PL_VC_PI * 20.0f / (float)vc->sr)`.
     - Per-sample loop on `audio[i]` (already de-emphasized):
       1. Update `rmsSq` (`x*x`), `vEnv` (`voiced ? 1 : 0`), `ph` (`[0..2)`).
       2. If `doGrit`: compute RMS-normalized asymmetric `tanh` delta `satDelta` when `vEnv > 1e-4f` (else `0.0f`), run 20-Hz DC blocker (`dc = satDelta - dcX1 + dcR * dcY1; dcX1 = satDelta; dcY1 = dc;`), run 2.5-kHz 1-pole LPF (`satLp += (dc - satLp) * satLpCoef`), and when `vEnv > 1e-4f`, add `(satMix * vEnv) * satLp` to `y`.
       3. If `doFry && vEnv > 1e-4f`: apply exact same energy-compensated `f0/2` cosine AM (`mod * norm`).
       4. Sanitize `y` (`!isfinite(y) -> 0.0f`) and write `audio[i] = y`.
     - Save & denormal-clean (`vc_clean`) `rmsSqEnv`, `satLpState`, `dcX1`, `dcY1`, `voicedEnv`, `f0Phase`.

---

### 1.2 Spectral Glottis-Tilt & Pre-Formant Air-Band Breath (`src/dsp/sparta_pitch_shift.{h,c}`)

**CRITICAL INVARIANTS:**
- Default `vcEffAmount = 0.0f` → **100 % bit-identical bypass** (zero impact on `ab_null`, `Multi-Res FFT`, `offline_render`, `instance_render`, `package_e`, `vocoder_transients`).
- Zero allocations, zero locks, zero `cosf`/`sinf`/`logf`/`powf` inside the bin loop!

1. **Header (`src/dsp/sparta_pitch_shift.h`):**
   - Include `<stdint.h>` (or use `unsigned int` — `<stdint.h>` is standard C11).
   - Declare:
     ```c
     /* WP-113: Spectral Voice Character (800 Hz glottal tilt + pre-formant
      * 2.0-6.5 kHz air-band breath) for Phase Vocoder.
      * Default effAmount01 = 0.0f is an exact bit-identical bypass (keeps
      * ab_null and Multi-Res FFT completely untouched). Active only when
      * formantMode != IGNORE. slotSeed != 0 binds the deterministic PRNG
      * seed once (never re-seeds on repeated identical calls). Audio-thread
      * safe, O(1), zero allocations. */
     void sparta_pitchShift_setVoiceChar(void* hSmb,
                                         float effAmount01,
                                         float tiltDb,
                                         float breathGain,
                                         int voiced,
                                         uint32_t slotSeed);
     ```

2. **Pre-Allocated LUTs & State in `sparta_pitchShift_data` (`src/dsp/sparta_pitch_shift.c`):**
   ```c
   #define PL_SPARTA_VC_K_AIR ( 0.42f ) /* Phase-0 calibrated against WSOLA WP-110 */
   ```
   Struct fields:
   ```c
   /* WP-113: Spectral Voice Character (vorallokierte LUTs, Default AUS). */
   float*   gCosBin;        /* cos(2*pi*k / N), Laenge N/2 + 1 */
   float*   gAirBandShape;  /* normiertes Luftband 2,0..6,5 kHz, sum(W^2)=1 */
   double   vcTiltK;        /* tan(pi * 800 / sr) */
   float    vcEffAmount;    /* 0 = bit-identischer Bypass */
   float    vcTiltTargetDb; /* Ziel-Tilt in dB (aus pl_voice_char_tilt_db) */
   float    vcTiltCurDb;    /* 20-ms-geglaetteter Tilt */
   float    vcBreathGain;   /* Ziel-Hauch (aus pl_voice_char_breath_gain) */
   float    vcVoicedEnv;    /* 12-ms/20-ms-Voiced-Gate */
   int      vcVoiced;       /* 1 = voiced, 0 = unvoiced */
   uint32_t vcRng;          /* deterministischer xorshift32 */
   uint32_t vcSeedInit;     /* Start-Seed pro Stimmen-Slot */
   int      vcAirLoBin;     /* erster aktiver Luftband-Bin (W > 1e-4) */
   int      vcAirHiBin;     /* letzter aktiver Luftband-Bin (W > 1e-4) */
   ```
   - **In `sparta_pitchShift_create()`:**
     - Allocate `gCosBin` (`N/2 + 1`) and `gAirBandShape` (`N/2 + 1`, `calloc`).
     - Compute `vcTiltK = tan(SAF_PId * 800.0 / sr)`.
     - Fill `gCosBin[p] = (float)cos(2.0 * SAF_PId * (double)p / (double)fftFrameSize)` for `p = 0 .. N/2`.
     - For `p = 1 .. N/2`, compute `fHz = p * sr / N`, 2-pole Butterworth HPF @ 2000 Hz `hp = 1 / sqrt(1 + (2000/fHz)^4)`, 1-pole LPF @ 6500 Hz `lp = 1 / sqrt(1 + (fHz/6500)^2)`, store `shape = hp * lp`, accumulate `sumW2 += shape * shape`.
     - Normalize `gAirBandShape[p] /= sqrt(sumW2)` and record `[vcAirLoBin .. vcAirHiBin]` where `gAirBandShape[p] > 1.0e-4f`.
     - Initialize `vcSeedInit = 0x9E3779B9u`, `vcRng = vcSeedInit`, `vcEffAmount = 0.0f`.
   - **In `sparta_pitchShift_destroy()`:** `free(h->gCosBin); free(h->gAirBandShape);`.
   - **In `sparta_pitchShift_reset()`:** `h->vcTiltCurDb = 0.0f; h->vcVoicedEnv = 0.0f; h->vcRng = h->vcSeedInit;` (keeps `vcSeedInit` intact so reactivated voices stay decorrelated!).
   - **`sparta_pitchShift_setVoiceChar()`:**
     - Sanitize inputs (`!isfinite -> 0.0f`, clamp `effAmount01` to `[0, 1]`, `tiltDb` to `[-18, 14]`, `breathGain` to `[0, 0.90]`).
     - **CRITICAL:** Only update `vcSeedInit` & `vcRng` when `slotSeed != 0u && slotSeed != h->vcSeedInit`! Never re-seed `vcRng` on every audio block.

3. **Processing inside `sparta_pitchShift_apply()` (right around `pl_simd_polar_to_cart`, lines ~1738–1752):**
   - Check `const int vcOn = (h->formantMode != SPARTA_PITCH_SHIFT_FORMANT_IGNORE && h->vcEffAmount > 1.0e-6f) ? 1 : 0;`.
   - If `!vcOn`:
     - If `ch == 0 && (h->vcTiltCurDb != 0.0f || h->vcVoicedEnv != 0.0f)`: zero `vcTiltCurDb = 0.0f; vcVoicedEnv = 0.0f;` so re-enabling starts cleanly (while normal 0 % operation executes zero writes!).
     - Run existing `pl_simd_polar_to_cart(...)` **completely untouched** (100 % bit-identical!).
   - If `vcOn`:
     1. Smooth per-hop (on `ch == 0`):
        - `hopSec = (double)h->stepSize / sr;`
        - `vcTiltCurDb` with `tau = 20 ms`, `vcVoicedEnv` with `12 ms` attack / `20 ms` release (clamped `[0, 1]`, NaN-safe).
     2. If `h->vcBreathGain > 1.0e-5f && h->vcVoicedEnv > 1.0e-4f`:
        - Compute pre-formant flattened energy `flatEnergy = sum_{k=1}^{N/2} gSynMagn[ch][k]^2` (skipping DC bin 0).
     3. **Glottis-Tilt (BEFORE `pl_simd_polar_to_cart`):**
        - If `fabsf(h->vcTiltCurDb) > 1.0e-3f && h->gCosBin != NULL`:
          compute exact 800-Hz bilinear coefficients (`gTilt = pow(10, tilt/40)`, `K = vcTiltK`, `a0`, `b0`, `b1`, `a1`), precompute `num0 = b0² + b1²`, `num1 = 2*b0*b1`, `den0 = 1 + a1²`, `den1 = 2*a1`, and scale `h->gWorkMag[k] *= sqrtf((num0 + num1 * cs) / (den0 + den1 * cs))` for `k = 0 .. N/2`.
     4. Run `pl_simd_polar_to_cart(h->gWorkMag, h->gWorkPhase, fftFrameSize2 + 1, (float*)h->gFFTworksp_fd[ch])`.
     5. **Pre-Formant Air-Band Breath (AFTER `pl_simd_polar_to_cart`, BEFORE `anaEnergy` normalization):**
        - Note: Breath intentionally **bypasses Glottis-Tilt** (just like `pl_voice_char.c` where Aspiration is step 4 after Tilt step 1, so `-11 dB` soprano tilt does not suppress soprano air!) and **is shaped by `fenv[k] * fenvInv`** when `fenv != NULL` (`Preserve`)!
        - If `h->vcBreathGain > 1.0e-5f && h->vcVoicedEnv > 1.0e-4f && flatEnergy > 1.0e-10 && h->gAirBandShape != NULL`:
          - `airRms = sqrtf((float)flatEnergy) * h->vcBreathGain * h->vcVoicedEnv * PL_SPARTA_VC_K_AIR * 1.2247449f;` (where `1.2247449f = sqrt(3/2)` gives unit complex variance for independent `u, v ∈ [-1, 1]`).
          - For `k = h->vcAirLoBin .. h->vcAirHiBin`:
            - `nMag = airRms * h->gAirBandShape[k];`
            - `if (fenv != NULL) nMag *= fenv[k] * fenvInv;`
            - Draw two independent `xorshift32` values `u, v ∈ [-1, 1]` and add `re += nMag * u; im += nMag * v;` to `h->gFFTworksp_fd[ch][k]`.
     6. Existing `anaEnergy` normalization right below runs unchanged and keeps overall frame energy neutral!

---

### 1.3 Wire Phase Vocoder Path in `src/dsp/pl_poly_engine.c`

In `poly_process_frame()` inside the `else` branch for `PL_VOICE_MOTOR_VOCODER` (lines ~3678–3690):
- Compute the exact same `effVc = humAmt * (vcPct * 0.01f)`, `vcModeActive = (eng->formantMode == PRESERVE || eng->formantMode == REMOVE)`, `vcActive = (effVc > 1.0e-5f && v >= 0 && v < PL_MAX_VOICES && vcModeActive)`.
- If `vcActive`:
  - If `!eng->voiceCharWasActive[v]`: call `pl_voice_char_reset(&eng->voiceChar[v])`.
  - Compute `targetF0` identically to lines ~2805–2811 (`detVoiced && detF0 > 20 ? detF0 * frameF : (vo->note valid ? midiToHz(vo->note) : 220 * frameF)`).
  - Compute `vcVoiced = (!eng->detSeen || eng->detVoiced != 0) ? 1 : 0`.
  - Read smoothed per-voice coordinates `pl_humanize_voice_char(eng->humanize, v, &hc)`.
  - Compute `tiltDb = pl_voice_char_tilt_db(effVc, targetF0, hc.tiltNorm)` and `breathGain = pl_voice_char_breath_gain(effVc, targetF0, nActiveVoices, hc.breathAmt)`.
  - Compute deterministic slot seed `slotSeed = 0x9E3779B9u ^ (uint32_t)(v + 1) * 0x85EBCA6Bu`.
  - Call `sparta_pitchShift_setVoiceChar(vo->engine, effVc, tiltDb, breathGain, vcVoiced, slotSeed)`.
  - Call `sparta_pitchShift_apply(vo->engine, frameF, PL_POLY_FRAME_SIZE, (float*)vIn, eng->voiceFrame[0])`.
  - Call `pl_voice_char_process_post_audio(&eng->voiceChar[v], eng->voiceFrame[0], PL_POLY_FRAME_SIZE, effVc, targetF0, vcVoiced, hc.gritAmt)`.
  - Set `eng->voiceCharWasActive[v] = 1`.
- Else:
  - Call `sparta_pitchShift_setVoiceChar(vo->engine, 0.0f, 0.0f, 0.0f, 0, 0u)`.
  - If `v >= 0 && v < PL_MAX_VOICES && eng->voiceCharWasActive[v]`:
    call `pl_voice_char_reset(&eng->voiceChar[v]); eng->voiceCharWasActive[v] = 0;`.
  - Call `sparta_pitchShift_apply(...)` unchanged.

---

### 1.4 UI, Live Spectrum Analyzer & Docs

1. **`hosts/dpf/DpfVizStage.cpp` (lines ~1140–1218):**
   - Close the `else if (voiceActive && fmode != 0 && (showSrcK_ || showNnK_))` block right **before** `if (targetValid && effVc > 0.001f)` so the existing `WP-110b` Voice Character tilt curve and multi-voice tilt corridor apply identically to **both** `isVocoder` and the 4 LPC motors (0 % audio CPU, 0 new atomics). Update the comment above line ~1145 (`in the target curve (all 5 engines, Preserve & Flat)`).
2. **`hosts/dpf/PitchLabDpfUIDeckHumanize.cpp` (lines ~311–323):**
   - Remove the `motor == 0` exclusion from the amber warning:
     ```cpp
     else if (charOn && fMode == 0)
         ImGui::TextColored(toVec4(t.amber),
             "Voice Character requires Formant Preserve/Flat");
     ```
   - Remove now-unused local `const int motor = ...;` if unused so Release build stays **0 warnings**!
3. **`hosts/dpf/PitchLabDpfUIHelp.cpp` (line ~383):**
   - Update `Active in Formant Preserve and Flat on WSOLA, PSOLA, Pitch-Sync FFT and Multi-Res FFT` → `Active in Formant Preserve and Flat across all 5 engines (Phase Vocoder, WSOLA, PSOLA, Pitch-Sync FFT and Multi-Res FFT)`.
4. **`src/core/pl_params.c` (line ~623) + `docs/PARAMETERS.md` + `docs/SIGNAL_PATHS.md`:**
   - Update `on LPC engines` → `across all 5 engines` in `PL_PARAM_VOICE_CHARACTER`'s description string (verify `tests/baseline/params_golden.txt` stays 100 % unchanged!).
   - Regenerate `docs/PARAMETERS.md` with `python3 scripts/gen_parameters_doc.py` so `parameters_doc_up_to_date` passes.
   - Update the `voiceCharacter` row in `docs/SIGNAL_PATHS.md` (line ~266) to list all 5 engines (Phase Vocoder: spectral Glottis-Tilt + Pre-Formant air band `2–6.5 kHz` + post-OLA Grit/Fry; LPC engines: residual shaping before LPC synthesis).

---

## 2. Test Coverage

1. **Extend `tests/voice_character_test.c` with `VC7–VC10` (all existing `VC1–VC6` MUST stay untouched and green!):**
   - **`VC7` — Phase Vocoder Bit-Identical Bypass & Multi-Res Isolation:**
     - `Phase Vocoder` (`Formant = Preserve` / `Flat`) at `VC = 0 %` is deterministic & bit-identical across runs; `Humanize = 0 % & VC = 100 %` == `VC = 0 %` (`maxDiff == 0.0`); `Formant = Off & VC = 100 %` == `VC = 0 %` (`maxDiff == 0.0`).
     - `Multi-Res FFT` (`Preserve`, `VC = 100 %`): confirm its internal `sparta_pitchShift` engines remain unaffected (exact match to pre-WP-113 behavior, zero double-tilt).
   - **`VC8` — Phase Vocoder Spectral Glottis-Tilt & Pre-Formant Air-Band Breath (Preserve & Flat, 0 ms latency):**
     - Soprano (`+12 st`, `Preserve` & `Flat`, `VC = 100 %` vs `0 %`): measurable effect (`diffDb > -25 dB && < 12 dB`), `0` clips, `0` NaN/Inf, latency `lat0 == lat100`.
     - Soprano vs Bass (`+12 st` vs `−12 st`, `Flat`): verify high target F0 tilts spectral balance (`2.5–5 kHz` minus `150–400 Hz`) downward relative to 0 % while low target F0 tilts upward (`bassTiltDiff > sopranoTiltDiff + 3.0 dB`).
     - Voiced-gated air band: verify silence/unvoiced input produces no spurious hiss (`rms < 1e-4`), while voiced soprano input raises air-band spectral flatness (`2–6.5 kHz`).
   - **`VC9` — Phase Vocoder Post-OLA Bass Grit, Fry & DC/HF Safety:**
     - Direct `pl_voice_char_process_post_audio` on 100-Hz sine: `VC = 0 %` is exact bit-identical no-op; `VC = 100 %` adds measurable 2nd/3rd harmonics (`200/300 Hz`), keeps `|DC| < 1e-3`, keeps HF (`> 6.5 kHz`) clean (`< -45 dB` relative to fundamental), and keeps `0` NaN/Inf.
     - 16-voice Unison (`Phase Vocoder`, `+7 st`, `VC = 100 %`): verify per-slot spectral spread across slots (`> 1.5 dB` difference between brightest and darkest slot) and bounded total RMS (`|ΔRMS| < 3.0 dB`).
   - **`VC10` — Phase Vocoder Live Toggle, Multi-SR (`44.1 / 48 / 96 kHz`) & RT-Guard (`0` violations):**
     - Toggle `0 % ↔ 100 %` and `Formant Off ↔ Preserve ↔ Flat` live on `PL_Instance` (`PL_VOICE_MOTOR_VOCODER`) under `pl_rt_guard_enter/exit` → `0` violations, `0` NaN/Inf, `peak <= 1.0f`.

2. **Extend `tests/dpf_viz_test.cpp` with `V8` — Voice Character Tilt in Phase Vocoder Spectrum Analyzer:**
   - Mirror `V7` with `PL_PARAM_ENGINE_MOTOR = 0` (`Phase Vocoder`), testing both `Formant = Flat` (`2`) and `Formant = Preserve` (`1`):
     - `+12 st`, `Humanize = 100 %`, `VC = 100 %` vs `0 %`: target curve tilts downward (`downDelta < -2.0 dB`).
     - `−12 st`, `Humanize = 100 %`, `VC = 100 %` vs `0 %`: target curve tilts upward (`upDelta > 1.0 dB`).
     - `Humanize = 0 %`, `VC = 100 %`: `maxDiff < 0.05 dB` (no tilt when Humanize is off).

---

## 3. Verification Gate (Before Handoff)

Run and report **all** of the following:
1. `make test` (`NN=1`) and `make test NN=0`: **100 % PASS** (including extended `voice_character` `VC1–VC10`, `ab_null`, `offline_render`, `instance_render`, `vocoder_transients`, `multires`, `package_e`, `parameters_doc_up_to_date`, `params_contract`, `ui_param_coverage` `84/84`, `core_include_hygiene`).
2. `make test-dpf` (ASan/UBSan): **3/3 PASS** (including new `V8` in `dpf_viz`, `dpf_adapter`, `dpf_presets`).
3. ASan/UBSan on `voice_character`, `humanize_test`, `formant_humanize`, `vocoder_transients`: **0 errors / 0 leaks**.
4. `make` (Release DPF build): **0 compiler warnings**, all 4 artifacts (CLAP, LV2, VST3, Standalone) built.
5. **Baseline Guarantee:** `git diff -- tests/baseline/` MUST be **completely empty**.
6. **Real-Audio Verification:** Re-run a quick check on real vocals (`Vowel A`, `Vowel U`, `Chest Voice`, `16× Unison`) via `PL_Instance` (`PL_VOICE_MOTOR_VOCODER`) confirming spectral tilt, pre-formant air, bass grit, and 0 clips/NaN, and report the summary numbers.
7. **Git Hygiene:** Commit cleanly on `feat/wp113-vocoder-voice-character` (do NOT commit `tmp/` or `build*/`, do NOT touch `docs/STATUS.md`/`ROADMAP.md`/`OPEN_TOPICS.md`, do NOT merge to `main`, do NOT `git push`).
