# WP-99e — LPC High-Pitch Formant Stability, Retrigger-Off Fix, PV Warp Cap & Swarm Label Polish

**Branch:** `feat/package-wp99-multi-voice-free-unison` (builds on `51a2aab`)  
**Parameter contract:** **0 new parameters** (`81` unchanged; `tests/baseline/params_golden.txt` untouched)  
**Audio goldens:** **0 changes** (`ab_null`, `offline_render`, `instance_render`, `latency_matrix` untouched)

---

## 1. Phase-0 Measurements (Root Causes Verified Before Editing)

All findings were reproduced directly on the user's real DAW recording (`datasets/Nicolas Vocal Glide up.wav` → `datasets/Nicolas Vocal Glide up (output).wav`, WSOLA, MIDI Poly C4, Gospel Loose, Auto AGC, Choir Bass +2.8 dB / Air -5.2 dB, Dry/Wet 74.4 %, Classic LPC & Formant NN) and cross-checked against `datasets/Formants Nicolas/Nicolas Vowel {A,I,U}.wav` and `datasets/Nicolas Vowel A (D2 to A4).wav`.

### 1.1 LPC Needle Poles + `SpecWarp512` Transients + Burst Half-Block Leak
- Input `Nicolas Vocal Glide up.wav`: `inPk = 0.350 (-9.1 dBFS)`, glides from `326 Hz` (`E4`) up to `773 Hz` (`G5`) while MIDI Poly holds `C4 (261.6 Hz)` (`factor = 0.34..0.57`, down-pitch > 1 octave).
- Recorded DAW output: `outPk = 1.299 (+2.3 dBFS)`, `2910` samples `>= 0.50`, `309` samples `>= 0.95`, severe pumping (`outRms` swinging `0.330 -> 0.052`, 16 dB drop).
- Offline reproduction (`51a2aab`) matched the exact timestamps (`2.45s`, `4.66s`, `7.09s`):
  - **Root cause A (Unbounded needle poles on down-pitch & high `f0`):** Default `LPC Order = 64`, `PL_LPC_BWE_BASE = 1.00`, and `pl_lpc_set_factor()` (`src/dsp/pl_lpc.c:1365`) computes `g = 1.0 - 0.02 * (factor - 1.0)`. For `factor <= 1.0` (down-pitch!), `g` clamps to **`1.000` (zero bandwidth expansion)**. On `Nicolas Vocal Glide up.wav`, measured LPC-64 synthesis peak gain `max |1/A(e^jw)|` at `gamma = 1.00` reached **`+51.4 dB` (469 Hz)**, **`+60.4 dB` (656 Hz)**, and **`+63.2 dB` (1547 Hz)** — spurious needle poles locked onto individual harmonics. When down-pitched `C4` harmonics (`3×C4 = 785 Hz`, `5×C4 = 1308 Hz`) sweep across those needles, the IIR filter blows up (`minBurst = 0.067` Classic LPC, `0.032` Formant NN).
  - **Root cause B (`lpc_spec_warp` instability):** In `Gospel Loose`, just `5.5 %` Formant Spread increased `>= 0.50` samples **7× (`65 -> 473`)** and pushed peak from `0.588` to **`0.966` (limiter ceiling)**. `lpc_spec_warp()` inverted the undamped `+63 dB` spectrum with floor `1e-8f`, clamped reflection coefficients only at `±0.995`, allowed `wGain` up to `4.0`, and slammed unsmoothed `aWarp` directly into `aRev` every 128 samples (2.67 ms), exciting massive IIR switching transients.
  - **Root cause C (`burstGain` half-block leak + slow `gammaCur` attack):** In `pl_lpc_synthesize()` (`src/dsp/pl_lpc.c:2288-2300`), a burst drop (`1.0 -> 0.067`) ramped linearly across all 128 samples (`2.67 ms`), letting the first ~1.3 ms of the resonance spike blast through at `50..100 %` gain straight into the `-0.3 dBFS` ceiling. Meanwhile, `gammaCur` smoothed downward with 20 ms tau, leaving the first ~10 ms of Note-On undamped.
- **Measured Phase-0 Prototype (`EXP_MODE=5`) Before vs. After:**
  - `Nicolas Vocal Glide up.wav` (EXACT user config, WSOLA + Gospel Loose + Auto AGC):
    - Peak: `0.966` → **`0.449`**; samples `>= 0.50`: `473` → **`0`**; samples `>= 0.95`: `19` → **`0`**
    - `minBurst`: `0.067` → **`0.873`** (`1.000` continuously from `1.82s` to `7.90s`)
    - `Auto AGC`: `0.85..2.00` (+7.4 dB pumping) → **`1.16..1.38`** (matches `Formant = Off` `1.16..1.34`)
  - `PSOLA + Gospel`: peak `0.814` → **`0.433`**, `>= 0.50`: `430` → **`0`**, `minBurst`: `0.108` → **`1.000`**
  - `WSOLA + Formant NN=1`: peak `0.785` → **`0.436`**, `>= 0.50`: `286` → **`0`**, `minBurst`: `0.032` → **`0.642`**
  - `datasets/Formants Nicolas/Nicolas Vowel U.wav` (MIDI Poly C4, `f0 ≈ 700 Hz`): `> 0.94` clips dropped from `6..15` across all LPC engines to **`0` across every engine**.
  - Existing test gates verified PASS with `EXP_MODE=5`: `lpc_inverse` (`-93.1 dB`, RMS `1.000`), `lpc_env`, `lpc_jitter`, `psola_formant` (`preserve +13.5 dB`, `F4=0.89`, `F6=0.85`), `formant_humanize` (`FH1..FH4` incl. `FH2d`), `staccato_dynamics` (`S1..S9`).

### 1.2 `Attack Retrigger = Off` Still Retriggered in Fixed Stack
- `src/dsp/pl_poly_engine.c:1302-1320` contains a legacy WP-82/WP-82b onset loop inside `pl_poly_engine_set_detected_f0_ex()` that unconditionally calls `pl_humanize_trigger_voice()` whenever `onset != 0 && !eng->detVoiced`, ignoring `humRetriggerMs == 0`.
- `FS7c` in `tests/fixed_stack_test.c` missed this because `fs7_pump` called `pl_poly_engine_set_detected_f0()` (`onset = 0`) instead of `pl_poly_engine_set_detected_f0_ex(..., onset = 1)` as `pl_instance.c:2455` does.

### 1.3 Phase Vocoder WP-99b `gMax` Destination Envelope Mismatch
- In `src/dsp/sparta_pitch_shift.c:1003-1037`, `eDest` was read from unwarped `gFormantSynEnv[round(k * fEnd)]` **before** `gFormantWarpedEnv` (WP-98 Formant Spread) was built at lines `1106-1124`, and ignored `binAxisInterp` (`fStart..fEnd`).
- Pre-computing `gFormantWarpedEnv` once before the analysis flattening loop and indexing with `fkCap` (`binAxisInterp`) reduced `sc=1.5` peaks on `Nicolas Vowel A` (`0.794 -> 0.694`) and `Vowel U` (`0.621 -> 0.540`, jump `2.92x -> 2.10x`) while keeping `FS6` (`-0.01 dB / -0.69 dB`) and `formant_test` green and avoiding duplicate warp work.

### 1.4 Voice Swarm Canvas Axis Label Readability
- In `hosts/dpf/PitchLabDpfUI.cpp:3630-3656`, labels `"SWARM"`, `"-Fmt"`, `"+Fmt"`, `"0 ms"`, `"Delay →"` use `7.0f` px and `"%dv"` uses `7.5f` px — too small compared to the rest of the UI (`9.5–11 px`).

---

## 2. Concrete Implementation Changes (Strict Scope)

### Change 1 — `src/dsp/pl_lpc.c`: Symmetric & High-F0 BWE, Safe Smoothed `SpecWarp512`, Fast `burstGain` Attack
1. **Struct fields in `struct PL_Lpc` (fixed-size, zero RT allocation):**
   - Add `double kWarpCur[PL_LPC_ORDER + 1];`, `double warpGainCur;`, `int kWarpValid;`, `double sourceF0Hz;`.
   - Reset all four in `pl_lpc_reset()` (`kWarpValid = 0`, `warpGainCur = 1.0`, `sourceF0Hz = 0.0`, `memset(kWarpCur, 0, sizeof(kWarpCur))`).
2. **Helper `static void lpc_update_gamma(PL_Lpc* l)`:**
   - Computes target `l->gamma` from `l->factor`, `l->formantScale`, and `l->sourceF0Hz`:
     ```c
     const double shiftOct = fabs(log2(l->factor));
     const double warpOct  = (l->formantScale > 0.0)
                             ? fabs(log2(l->formantScale)) : 0.0;
     double f0Bonus = 0.0;
     if (l->sourceF0Hz > 220.0) {
         double t = (l->sourceF0Hz - 220.0) / 380.0;
         if (t > 1.0) t = 1.0;
         f0Bonus = 0.012 * t;
     }
     if (shiftOct <= 0.01 && (warpOct <= 0.001 || f0Bonus <= 0.0)) {
         g = PL_LPC_BWE_BASE;
     } else {
         const double actOct = (shiftOct > warpOct) ? shiftOct : warpOct;
         double ramp = (actOct - 0.01) / 0.14;
         if (ramp < 0.0) ramp = 0.0;
         if (ramp > 1.0) ramp = 1.0;
         g = PL_LPC_BWE_BASE - (0.008 + f0Bonus) * ramp - 0.012 * shiftOct;
     }
     if (g > 1.0) g = 1.0;
     if (g < PL_LPC_BWE_MIN) g = PL_LPC_BWE_MIN;
     l->gamma = g;
     ```
   - Call `lpc_update_gamma(l)` at the end of `pl_lpc_set_factor()`, `pl_lpc_set_formant_scale()`, and `pl_lpc_set_tracking_f0()` (where `l->sourceF0Hz = (f0OutHz > 0.0 && l->factor > 0.05) ? (f0OutHz / l->factor) : 0.0`).
   - Note: `PL_LPC_BWE_BASE` (`1.00`) in `pl_lpc.h` stays unchanged so `factor == 1.0` without warp remains an exact inverse (`lpc_inverse_test` `-93.1 dB`).
3. **Asymmetric `gammaCur` smoothing (`src/dsp/pl_lpc.c:~1600`):**
   - Use fast downward attack `gTau = (l->gamma < l->gammaCur) ? 0.003 : 0.020;` so pole damping engages within ~3 ms on Note-On / pitch jump, while relaxing smoothly in 20 ms.
4. **Hardened, smoothed `lpc_spec_warp()` (`src/dsp/pl_lpc.c:1821-1926`, `2050-2066`):**
   - Pass `nSamples` into `lpc_spec_warp()`.
   - Raise spectral inversion denominator floor from `1.0e-8f` to `1.0e-6f` (prevents singular Toeplitz on needle peaks while preserving `+60 dB` dynamic headroom).
   - Clamp warped reflection coefficients `rc` to `±0.992` (was `±0.995`) and store into local `kNew[1..order]` (zeroing `kNew[i+1..order]` on early break).
   - Clamp `g` (`wGain`) to `[0.35, 2.5]` (was `[0.25, 4.0]`).
   - Smooth `kNew` → `l->kWarpCur` and `g` → `l->warpGainCur` with block-invariant 25 ms EMA (`alpha = 1.0 - exp(-(double)nSamples / (0.025 * l->sampleRate))`), initializing directly from `kNew`/`g` when `!l->kWarpValid`, then reconstruct `aOut` via `lpc_from_reflection(l->kWarpCur, aOut, order)` and output `*outGain = l->warpGainCur`.
   - When the warp branch is NOT taken (`else`), reset `l->kWarpValid = 0; l->warpGainCur = 1.0;` so re-enabling warp starts cleanly from the current envelope.
5. **Fast click-free attack for `burstGain` drops in `pl_lpc_synthesize()` Pass 2 (`src/dsp/pl_lpc.c:2285-2310`):**
   - Keep `gStart`/`gEnd` for `gainCur` separate from `bStartVal = bgStart` / `bEndVal = l->burstGain`.
   - In Pass 2: if `bEndVal < bStartVal` (burst drop), ramp `bgSample` linearly from `bStartVal` to `bEndVal` over `attackN = (nSamples < 8) ? nSamples : 8` samples (~0.17 ms @ 48 kHz, C0 click-free) and hold `bEndVal` for the rest of the block; if `bEndVal >= bStartVal` (recovery), ramp smoothly over all `nSamples` as before. Multiply `gSample *= bgSample`.

### Change 2 — `src/dsp/pl_poly_engine.c`: Make `Attack Retrigger = Off` Truly Off
- In `pl_poly_engine_set_detected_f0_ex()` (`src/dsp/pl_poly_engine.c:1302-1320`), **remove** the legacy WP-82/WP-82b `if (!eng->detVoiced && eng->pool != NULL) { ... pl_humanize_trigger_voice(...); }` loop.
- Keep `eng->detOctPend = 0; eng->attackSnap = 1; eng->periodSnap = 1;` untouched.
- Voice humanize triggers now occur exclusively on:
  1. MIDI Note-On (`pl_poly_engine_note_on`),
  2. Harmony voice activation / target-note change (`pl_poly_engine_set_harmony_voices`),
  3. Universal `Attack Retrigger` when `humRetriggerMs > 0.5f` (`pl_poly_engine_process:2169-2190`).

### Change 3 — `src/dsp/sparta_pitch_shift.c`: Single-Pass Warped Envelope & `binAxisInterp`-Consistent `gMax`
- Move the WP-98 `gFormantWarpedEnv` computation (`lines 1106-1124`) to just before the analysis flattening loop (`line 976`, inside `if (h->formantMode != SPARTA_PITCH_SHIFT_FORMANT_IGNORE)`), computing it once into `h->gFormantWarpedEnv` when `SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(h->formantMode) && h->gFormantWarpedEnv != NULL && fabsf(h->formantScale - 1.0f) > 1.0e-4f`.
- In the `gMax` lookup (`lines 1003-1036`):
  - Compute `fkCap = h->binAxisInterp ? (fStart + (fEnd - fStart) * (double)k / (double)fftFrameSize2) : fEnd;` and `kd = clamp((int)((double)k * fkCap + 0.5), 0, fftFrameSize2)`.
  - Read `eDest = synEnvForCap[kd]` where `synEnvForCap` is `gFormantWarpedEnv` (if warped), else `gFormantSynEnv` (if present), else `env`.
  - Keep `QUIET_BOOST * (ref / denom)` capped at `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST` (`denom = max(eDest, ref * 1e-5f)`) so `FS6` vocal highs stay flat (`-0.01 / -0.69 dB`).
- At lines `1097-1124`, simply reuse `h->gFormantWarpedEnv` when `warpedReady` is set (no second warp loop!).

### Change 4 — `hosts/dpf/PitchLabDpfUI.cpp`: Larger, Readable Swarm Canvas Labels
- In the Voice Swarm canvas (`hosts/dpf/PitchLabDpfUI.cpp:3590-3656`):
  - Increase label font sizes from `7.0f / 7.5f` to `compactCard ? 8.5f : 9.5f` for `"SWARM"`, `"-Fmt"`, `"+Fmt"`, `"0 ms"`, `"Delay →"`, and `compactCard ? 9.0f : 10.0f` for the `"%dv"` voice count pill.
  - Adjust inner plot padding so dots/trails never overlap labels:
    - `padT = compactCard ? 13.0f : 16.0f;`
    - `padB = compactCard ? 15.0f : 18.0f;`
    - Legend spacing scaled cleanly (`lx = x0 + (compactCard ? 46.0f : 52.0f)`, `ly = cmin.y + (compactCard ? 6.5f : 7.5f)`, dot radius `2.8f`, `"+Fmt"` dot at `lx + (compactCard ? 36.0f : 42.0f)`), bottom labels at `cmax.y - (compactCard ? 12.5f : 14.0f)`.
  - Verify visually via Xvfb (`:95` only — NEVER touch `:99..:106`) at both `1140×800` and `760×640` with zero clipping or overlap.

---

## 3. New Regression Tests (Mandatory)

1. **`tests/lpc_high_pitch_test.c` (or new section `FH5` in `tests/formant_humanize_test.c` + `tests/lpc_inverse_test.c` — prefer adding `S10` in `tests/staccato_dynamics_test.c` OR a dedicated `FS8` in `tests/fixed_stack_test.c` so no new CMake target churn is needed, OR add `FS8` + `FS7e` in `tests/fixed_stack_test.c` and `FH5` in `tests/formant_humanize_test.c`):**
   - **High-pitch down-pitch LPC stability (`FH5` in `tests/formant_humanize_test.c`):**
     - Synthesize a realistic high-head-voice vowel glide (`f0 = 330 Hz -> 750 Hz`, 2.5 s, `peak = 0.25`, 3 formants) processed through `PL_Instance` (WSOLA, `MIDI Poly C4`, `Formant = Preserve`, `Gospel Loose` incl. `Formant Spread = 5.5 %`, `Voice Mix = Auto AGC`, `Dry/Wet = 75 %`) — test **both** `Formant Spread = 5.5 %` and `Formant Spread = 0 %`, and **both** `Classic LPC` (`formantModel = 0`) and (when `PL_ENABLE_FORMANT_NN`) `Formant NN` (`formantModel = 1`):
     - Gate `FH5a`: finite, `outPeak < 0.65` (no limiter hit / no headphone spike — previously hit `0.966`), `0` samples `>= 0.80`.
     - Gate `FH5b`: no severe pumping: `maxBlockRms / minBlockRms` across steady glide `< 6.0 dB` (and `agcGain` stays `< 1.65`, previously hit `2.00`).
     - Gate `FH5c`: `PL_RT_GUARD` violations `== 0`.
   - **`Attack Retrigger = Off` with explicit `onset = 1` (`FS7e` in `tests/fixed_stack_test.c`):**
     - Call `pl_poly_engine_set_detected_f0_ex(e, 220.0f, 1, /*onset=*/1)` after a 107 ms unvoiced gap with `retriggerMs = 0.0f` and `scoop = 1.0f`: assert `minCents > -5.0f` (strictly NO retrigger when `Off`, proving the legacy WP-82 path is gone).
   - **PV warped-envelope cap consistency (`FH1f` in `tests/formant_humanize_test.c`):**
     - Pitch-shifted (`factor = 1.68`) + wide `formantScale = 1.50` Phase Vocoder in `REGION` mode: finite, bounded peak (`< 1.8 * inPeak`), `0` NaN/Inf.

---

## 4. Verification Checklist & Gates

1. **Core build without JUCE (`build-core`):** clean, 0 new warnings.
2. **Required Core CTests (all PASS):**
   - `lpc_inverse`, `lpc_env`, `lpc_jitter`, `lpc_tracking`, `psola_formant`, `psola_formant_switch`, `formant_humanize` (incl. `FH1..FH5`), `fixed_stack` (incl. `FS1..FS7`, `FS7e`), `humanize_test`, `formant`, `staccato_dynamics`, `detector_sync`, `harmony`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `offline_render`, `instance_render`.
   - Note: `psync_mod`, `psola_shift`, `psola_mix`, `package_e` remain known pre-existing `main` failures; do not alter their thresholds.
3. **Real-WAV Verification (read-only probe in `tmp/`):**
   - Re-run `tmp/wp99e_repro_glide` on `datasets/Nicolas Vocal Glide up.wav` and confirm:
     - Exact user config (`WSOLA + Gospel Loose + MIDI Poly C4 + Auto AGC`): `outPk < 0.50`, `>= 0.50: 0`, `>= 0.95: 0`, `minBurst >= 0.80`, `agc <= 1.45`.
     - `Formant NN=1` (in DPF build with `PL_ENABLE_FORMANT_NN=ON`): `outPk < 0.50`, `>= 0.50: 0`.
4. **Goldens & Parameter Contract:**
   - `git diff tests/baseline/` MUST be completely empty.
   - `python3 tests/ui_param_coverage.py`: **81/81 PASS**.
5. **DPF Build & Tests (`make dpf`, `make test-dpf`):**
   - `dpf_adapter` (ASan/UBSan), `dpf_presets`, `dpf_viz` PASS.
6. **Sanitizers:**
   - ASan/UBSan clean on `formant_humanize`, `fixed_stack`, `lpc_inverse`, `staccato_dynamics`, `dpf_adapter`.
   - TSan clean on `formant_humanize`, `fixed_stack`.
7. **Visual UI Verification (Xvfb `:95` ONLY — NEVER `:99..:106`):**
   - Capture `tmp/wp99e_ui/01_swarm_1140.png` (`1140×800`) and `tmp/wp99e_ui/02_swarm_760.png` (`760×640`), visually inspect that `"SWARM"`, `"-Fmt"`, `"+Fmt"`, `"16v"`, `"0 ms"`, `"Delay →"` are clearly legible with zero overlap or clipping, and terminate only our own Xvfb/plugin PIDs.
8. **Commit locally on `feat/package-wp99-multi-voice-free-unison` (NO `git push`).** Do NOT edit `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (reserved for post-merge handoff).
