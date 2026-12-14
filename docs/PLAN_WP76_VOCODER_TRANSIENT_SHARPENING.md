# Plan WP-76: Phase-Vocoder Transient Sharpening (LowGuard Bypass + True-Time Multi-Hop Phase Reset)

**Branch:** `feat/wp76-vocoder-transient-sharpening` (branch off `main` at `2e0c34b`)
**Dependencies:** `main` (post-`WP-112`, 84 host parameters)
**Host Parameters:** **0 new parameters** (`84` unchanged; `src/core/pl_params.{h,c}`, `docs/PARAMETERS.md`, and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Extra CPU:** **~0 %** (`pl_transient_bypass` is a single O(128) call per frame shared across all voices; the time-domain onset tracker in `sparta_pitch_shift.c` scans the newest hop in 128-sample sub-blocks once per hop, and true-time phase reset / gap-free magnitude interpolation runs ONLY on transient hops).
**Reference / Golden Policy (approved by user 2026-12-14):**
- `ab_null` (direct `sparta_pitchShift` with `Phase-Lock = OFF`), `tests/baseline/params_golden.txt`, and `tests/baseline/latency_matrix.txt` MUST remain **100 % bit-identical and untouched**.
- Because Option A enables `LowGuard` Transient Bypass for `PL_VOICE_MOTOR_VOCODER` unconditionally (consistent with all 4 LPC motors, even when `Phase-Lock = OFF`), poly-engine golden baselines that contain broadband white-noise segments (`offline_render.txt`, `instance_render.txt`, and/or hardcoded hashes in `router_test.c` / `factor_source_test.c`) may legitimately shift on those noise/transient segments.
  - **Procedure:** First run `ctest` *before* touching any baseline and log the exact failing scenarios and RMS/peak deltas. Verify that pure steady-state tonal scenarios remain unaffected. Regenerate ONLY the affected audio baseline files (`PL_UPDATE_BASELINES=1` for `offline_render` / `instance_render`, and update any changed hash + comment in `router_test.c` / `factor_source_test.c`) and report EVERY changed baseline file and its exact before/after delta in the final handoff summary.
- **ZERO acoustic/quality test thresholds may be relaxed** (including `T2`, `package_e`, `multires`, `staccato_dynamics`, `unison_bypass_phase`, `poly`).

### Strict Rules (`AGENTS.md` / `OPEN_TOPICS.md`)
- **Do NOT touch:** `datasets/`, `third_party/`, `build-dg/`, `src/core/pl_params.{h,c}`, `docs/PARAMETERS.md`, `tests/baseline/params_golden.txt`, `tests/baseline/latency_matrix.txt`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
- **No `-march=native`, no `-ffast-math`, no `git push`, no merge to `main`.**
- **Pure C11 in `src/dsp/`:** zero C++ / DPF / ImGui headers, zero allocations/locks/logs/file-IO in the audio thread, denormal/NaN safe.
- **Do NOT commit anything from `tmp/`.**

---

## 0. Phase-0 Empirical Diagnosis (`tmp/wp76_phase0/`)

Phase-0 measurements across 11 real audio recordings (`datasets/speech/3a–3c`, `2a–2b`, `Jajajaja`, `Nicolas Vocal A2 hard attack`, `Bah Staccato`, `E4 Grace`, `Bass Deep/High Slap`) plus synthetic 3-ms bursts, burst+tone (`+7 st`, `-5 st`), and vibrato probes uncovered **three concrete causes** of smeared transients in the Phase Vocoder:

1. **Exact Delay Verified (Option A prerequisite):** `sparta_pitchShift_apply` has **exact `fftSize` samples delay (`diff = +0`)** across all tested FFT sizes (`1024, 2048, 4096, 8192`), oversamplings (`4x, 8x`), and WP-85b hop-stagger offsets (`0, step/2, 7*step/8`). `poly_motor_delay(eng)` already returns `fftSize` for `PL_VOICE_MOTOR_VOCODER`, and `PL_TB_RING_SIZE = 32768` covers FFT sizes up to `16384`. Yet `pl_poly_engine.c` explicitly disabled `pl_transient_bypass` for `PL_VOICE_MOTOR_VOCODER`.
2. **Premature Trigger + Self-Lockout in Paket E.2 (`pl_sparta_detect_transient`):** When a plosive or burst arrives after silence (or stop closure before *p, t, k*), the Hann-windowed spectral-flux detector fires on the tiny right-tail entry hop (where `eRatio = curE / prevE` spikes) and immediately sets a 45-ms cooldown — **blocking the phase reset on the actual main burst hop 21 ms later!**
3. **`1/f` Group-Delay Time-Warp + Odd-Bin Mirror Hole in `else if (isTransient)`:**
   - Copying `gLastPhase[ch][src] + parity` (where `src ≈ k / f`) to synthesis bin `k` warps the transient's arrival offset inside the window from `d` to `d / f` (landing early on up-shift, late on down-shift), splitting a crisp attack into a double-echo.
   - In `Phase-Lock` (`mode == 1`) at `+12 st`, fractional mapping leaves every odd synthesis bin at `0.0f`, creating an `N/2` mirror echo and a `-6 dB` peak drop.
   - On a 3-ms synthetic burst (`FFT=4096, +12 st, Phase-Lock`), current `main` produces a **`-49.64 dB` hole** at the burst center `[-3..+5 ms]` flanked by **`-32.9 dB` pre-echo** and **`-33.6 dB` post-echo**!

### Phase-0 Prototype Results (`Option A + B`, `FFT=4096, Formant=Preserve`)

| Signal / Scenario | Metric | Current `main` (`P0`) | Prototype (`Option A + B`) | Delta |
|---|---|---:|---:|---:|
| 3-ms Burst (`+12 st`, `PL=FULL`) | Main `[-3..+5 ms]` / `PkRet` | `-57.7 dB` / `-49.64 dB` | **`-23.5 dB` / `-0.36 dB`** | **+49.3 dB** |
| 3-ms Burst (`+12 st`, `PL=FULL`) | Pre-Echo `[-10..-3 ms]` / Post `[+5..+15]` | `-32.9` / `-33.6 dB` | **`-56.2` / `-59.1 dB`** | **−23 / −25 dB** |
| 3-ms Burst (`-7 st`, `PL=FULL`) | Pre-Echo `[-10..-3 ms]` / `PkRet` | `-34.2 dB` / `-6.35 dB` | **`-55.5 dB` / `+0.07 dB`** | **−21.3 / +6.4 dB** |
| Burst+Tone (`+7 st`, `PL=FULL`) | Burst `PkRet` / Tone F0 Err | `-8.25 dB` / `0.1 ct` | **`-3.13 dB` / `0.1 ct`** | **+5.1 dB**, 0 ct loss |
| Burst+Tone (`-5 st`, `PL=FULL`) | Burst `PkRet` / Tone F0 Err | `-15.42 dB` / `0.1 ct` | **`-2.97 dB` / `0.1 ct`** | **+12.5 dB**, 0 ct loss |
| `Bass Deep Slap` (`+12 st`, `PL=FULL`) | Pre-Echo / `PkRet` | `-17.87` / `-6.14 dB` | **`-23.93` / `-0.47 dB`** | **−6.1 / +5.7 dB** |
| `Bass High Slap` (`+12 st`, `PL=FULL`) | Pre-Echo / `PkRet` | `-18.39` / `-6.21 dB` | **`-23.62` / `-0.54 dB`** | **−5.2 / +5.7 dB** |
| `Bah Staccato` (`+12 st`, `PL=FULL`) | Pre-Echo / `PkRet` | `-26.26` / `-5.91 dB` | **`-31.32` / `-1.56 dB`** | **−5.1 / +4.4 dB** |
| `3c Plosive` (`+12 st`, `PL=FULL`) | Pre-Echo / `PkRet` | `-21.61` / `-6.04 dB` | **`-25.16` / `-1.97 dB`** | **−3.6 / +4.1 dB** |
| `2a Sibilant` (`+12 st`, `PL=FULL`/`REG`) | Unvoiced HF (`>2.5 kHz`) | `-4.51` / `-1.68 dB` | **`-1.12` / `-0.27 dB`** | **+3.4 / +1.4 dB** |
| `Jajajaja` / `A2 HardAtk` / `E4 Grace` | `LowGuard` TB voiced leak | `0 %` | **`0.0 %` / `0.0 %` / `0` vib triggers** | Clean |

---

## 1. Exact Implementation Specification

### 1.1 Option A — Enable `LowGuard` Transient Bypass + Multi-Voice Level Coupling on Phase Vocoder (`src/dsp/pl_poly_engine.c`, `src/dsp/pl_transient_bypass.h`)

Keep `src/dsp/pl_transient_bypass.c` **unchanged** (all WP-108/WP-111 constants remain untouched).

1. **In `src/dsp/pl_poly_engine.c` — remove the 4 `eng->motor != PL_VOICE_MOTOR_VOCODER` exclusions on the Transient Bypass / AGC-Hold path:**
   - **Line ~3422 (`poly_process_frame`):** Change:
     ```c
     } else if (eng->tb != NULL && eng->motor != PL_VOICE_MOTOR_VOCODER) {
     ```
     to:
     ```c
     } else if (eng->tb != NULL) {
     ```
     Verify `motorDelay`: for `PL_VOICE_MOTOR_VOCODER`, `poly_motor_delay(eng)` returns `eng->fftSize`, and `eng->lpcLookSamples` is already `0` on the Vocoder (line 1214, DO NOT change line 1214 — LPC lookahead stays off on Vocoder!). Thus `motorDelay == eng->fftSize` (exact 0-sample alignment verified in Phase 0).
   - **Line ~3210 (`poly_mix_sample_agc_swell`):** Change:
     ```c
     const float tbE = (!bbActive && eng->tbActive
                        && eng->motor != PL_VOICE_MOTOR_VOCODER)
         ? eng->tbEnv[eng->fifoIdx] : 0.0f;
     ```
     to:
     ```c
     const float tbE = (!bbActive && eng->tbActive)
         ? eng->tbEnv[eng->fifoIdx] : 0.0f;
     ```
   - **Line ~3252 (`poly_mix_sample_agc_swell`, Auto-AGC onset hold):** Change:
     ```c
     if (activeNow && !eng->agcWasActive
         && eng->motor != PL_VOICE_MOTOR_VOCODER) {
         eng->agcHoldLeft = (int)(0.020 * eng->sampleRate);
     }
     ```
     to:
     ```c
     if (activeNow && !eng->agcWasActive) {
         eng->agcHoldLeft = (int)(0.020 * eng->sampleRate);
     }
     ```
   - **Line ~3293 (`poly_mix_sample_agc_swell`, WP-112 Multi-Voice TB level coupling):** Change:
     ```c
     } else if (!bbActive && eng->motor != PL_VOICE_MOTOR_VOCODER) {
     ```
     to:
     ```c
     } else if (!bbActive) {
     ```
   - **KEEP untouched** the two LPC-only checks at lines ~1214 (`lpcLookSamples`) and ~3493 (`lpcShared`): Phase Vocoder still does NOT run LPC analysis or LPC lookahead.

2. **Comment & Routing Doc updates:**
   - `src/dsp/pl_transient_bypass.h` (header doc comment): update `(nicht fuer Phase Vocoder)` so it reflects all 5 engines (Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA, Multi-Res FFT).
   - `docs/SIGNAL_PATHS.md` (line ~156): update `Für **PSOLA, Pitch-Sync FFT, WSOLA und Multi-Res FFT** (nicht Phase Vocoder)` to `Für **alle fünf Motoren** (Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA und Multi-Res FFT)`.

---

### 1.2 Option B — Early Time-Domain Multi-Hop Tracking & True-Time Phase Reset (`src/dsp/sparta_pitch_shift.c`)

**CRITICAL INVARIANT:** When `h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF` (`0`), the entire path MUST remain **100 % bit-identical** to `main` (`ab_null` MUST pass without any tolerance change).

#### A. Per-Channel Pre-Allocated State in `sparta_pitchShift_data`
Add 5 `nCH`-sized arrays (NO fixed `[2]` limit — must support arbitrary `nCH`):
```c
/* WP-76: early unwindowed time-domain transient tracker in gInFIFO[ch] */
float* gTdRmsEma;      /* slow 60-ms RMS envelope per channel */
float* gTdPrevSubRms;  /* previous 128-sample sub-block RMS (slope gate) */
int*   gTdCooldown;    /* refractory cooldown in samples (~45 ms) */
int*   gTdTransPos;    /* active transient sample index inside gInFIFO [0..N-1], -1 = none */
int*   gTdPrimed;      /* 0 until first sub-block primes EMA */
```
- **In `sparta_pitchShift_create()`:** `calloc((size_t)nCH, ...)` for all 5 arrays; initialize `h->gTdTransPos[i] = -1` for `i = 0 .. nCH - 1`.
- **In `sparta_pitchShift_destroy()`:** `free()` all 5 pointers.
- **In `sparta_pitchShift_reset()`:** zero `gTdRmsEma[ch]`, `gTdPrevSubRms[ch]`, `gTdCooldown[ch]`, `gTdPrimed[ch]`, and set `gTdTransPos[ch] = -1` for every channel.
- **In `sparta_pitchShift_apply()`, `PHASE_LOCK_OFF` branch (lines ~1295–1297):** also reset `gTdRmsEma[ch] = 0.0f; gTdPrevSubRms[ch] = 0.0f; gTdCooldown[ch] = 0; gTdTransPos[ch] = -1; gTdPrimed[ch] = 0;` so live switching `OFF → FULL/REGION` starts clean.

#### B. Causal Early Time-Domain Onset Tracking + Unified Event Counting
Add a static helper `pl_sparta_track_td_transient(sparta_pitchShift_data* h, int ch, int specFluxTriggered)` called right after `pl_sparta_detect_transient()` when `h->phaseLockMode != SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF`:

1. **Remove the direct `h->lastTransientCount++` inside `pl_sparta_detect_transient()`** (lines ~716–717) so transient events are counted in ONE place without double-counting when both TD and spectral flux see the same attack.
2. **Inside `pl_sparta_track_td_transient()`:**
   - Constants:
     - `sub = 128` (sub-block size; clamps cleanly to `N - p` if `stepSize < 128`)
     - `tauSec = 0.060` (60 ms slow RMS envelope; `coef = 1.0f - expf(-(float)m / (0.060f * sr))`)
     - `cdSamples = (int)(0.045f * sr)` (45 ms refractory cooldown, minimum `h->stepSize`)
   - First, advance any currently tracked transient position across the FIFO shift:
     ```c
     if (h->gTdTransPos[ch] >= 0)
         h->gTdTransPos[ch] -= h->stepSize;
     if (h->gTdTransPos[ch] < 0)
         h->gTdTransPos[ch] = -1;
     ```
   - Scan ONLY the newly arrived hop `gInFIFO[ch][N - stepSize .. N - 1]` in `sub = 128`-sample chunks:
     - Compute sub-block `rms` (sanitizing non-finite samples to `0.0f`) and `pkIdx` (index in `[p .. p + m - 1]` with largest `fabsf(x)`).
     - **Warmup / Startup Guard (CRITICAL for `package_e` `E2c` vibrato = 0 false triggers!):**
       - If `!h->gTdPrimed[ch]`:
         ```c
         h->gTdRmsEma[ch] = rms;
         h->gTdPrevSubRms[ch] = rms;
         h->gTdPrimed[ch] = 1;
         continue;
         ```
       - Decrement cooldown: `if (h->gTdCooldown[ch] > 0) h->gTdCooldown[ch] -= m;`
       - Trigger ONLY when **synthesis is already primed** (`h->gPrevSynValid[ch] != 0`) AND `h->gTdCooldown[ch] <= 0` AND:
         ```c
         rms > 0.008f
         && rms > 3.5f * (h->gTdRmsEma[ch] + 0.004f)
         && rms > 1.8f * (h->gTdPrevSubRms[ch] + 0.003f)
         ```
         (The `1.8×` sub-block slope gate rejects smooth fade-ins and vibrato AM while catching every sharp plosive, pluck, staccato attack, and bass slap.)
       - On trigger:
         ```c
         h->gTdTransPos[ch] = pkIdx;
         h->gTdCooldown[ch] = cdSamples;
         tdNewEvent = 1;
         ```
       - Update trackers:
         ```c
         h->gTdPrevSubRms[ch] = rms;
         h->gTdRmsEma[ch] += coef * (rms - h->gTdRmsEma[ch]);
         if (!isfinite(h->gTdRmsEma[ch])) h->gTdRmsEma[ch] = 0.0f;
         ```
   - **Spectral-flux fallback:** If `specFluxTriggered != 0 && h->gTdTransPos[ch] < 0` (e.g., high-frequency transient embedded inside an already loud low-frequency drone, such as `multires_test` MR3 or gentle HF plosive):
     - Locate the sample peak `pkIdx` inside the active center half `[N / 4 .. (3 * N) / 4]` of `gInFIFO[ch]`, set `h->gTdTransPos[ch] = pkIdx`, and set `fluxNewEvent = 1`.
   - **Unified counter:** If `ch == 0 && (tdNewEvent || fluxNewEvent)`: `h->lastTransientCount++;`.
   - **Return value (`isTransient`):** Return `1` whenever `(h->gTdTransPos[ch] >= 0 && h->gTdTransPos[ch] < h->fftFrameSize)` (so the transient stays phase-coherent on its entry/pre-echo hop, its center hop, and its exit/post-echo hop!). Otherwise `0`.

   *(Double-check `E2c` vibrato & `MR3` drone+pluck!)*
   - On `E2c` (`synth_vibrato`, full amplitude from sample 0): on hop 0, `gTdPrimed` initializes `gTdRmsEma = rms` and `gPrevSynValid == 0` blocks triggering; on hops 1+, RMS varies by `< 1.2×`, so `tdNewEvent == 0` AND `specFluxTriggered == 0` → `lastTransientCount == 0` (PASS!).
   - On a 50-ms linear fade-in from silence into vibrato: each 2.67-ms sub-block increases by `< 1.3×`, so the `1.8×` slope gate blocks false triggers → `0` triggers!
   - On a sharp pluck/burst/slap: `rms` jumps `> 5–50×` in 2.67 ms → `tdNewEvent == 1` on the **entry hop**, eliminating pre-echo immediately AND holding coherence across the center and exit hops!

#### C. True-Time Phase Reset + Linear-Phase Fallback + Gap-Free Transient Magnitude (`else if (isTransient)`)
Replace the synthesis loop inside `else if (isTransient)` (lines ~1342–1392) with:

1. Compute `maxRawMag` over `k = 0 .. fftFrameSize2` from `rawMag = (h->gPrevAnaMagn != NULL && h->gPrevAnaMagn[ch] != NULL) ? h->gPrevAnaMagn[ch] : h->gAnaMagn[ch]`.
2. Let `transPos = h->gTdTransPos[ch]` (valid in `[0 .. fftFrameSize - 1]`).
3. For each synthesis bin `k = 0 .. fftFrameSize2`:
   - **Magnitude:**
     - If `h->phaseLockMode == SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION`:
       keep the existing region check (`src = h->gGebietSrc[ch][k]`; if `src < 0`, zero out `gSumPhase/gWorkMag/gWorkPhase` and `continue`) and `magn = h->gSynMagn[ch][k]`.
     - Else (`SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL`):
       compute **gap-free linear interpolation** of `h->gAnaMagn[ch]` at `srcPos = (double)k / fk` (eliminates odd-bin zero comb and `N/2` mirror echo on up-shifts!):
       ```c
       double fk = pl_sparta_bin_factor(h, k, fftFrameSize2, fStart, fEnd);
       double srcPos = (double)k / fk;
       if (srcPos >= 0.0 && srcPos <= (double)fftFrameSize2) {
           int b0 = (int)floor(srcPos);
           double fr = srcPos - (double)b0;
           int b1 = (b0 < fftFrameSize2) ? (b0 + 1) : b0;
           magn = (float)((double)h->gAnaMagn[ch][b0] * (1.0 - fr)
                        + (double)h->gAnaMagn[ch][b1] * fr);
           if (anaEnergy <= 0.0)
               magn /= sqrtf((float)fk);
       } else {
           magn = 0.0f;
       }
       ```
       Also update `h->gSynMagn[ch][k] = magn;` (pre-formant, consistent with `gPrevSynMagn` snapshot right below!).
   - **True-Time Phase (`resetPhase`):**
     - If `transPos >= 0 && rawMag[k] < 0.015f * maxRawMag`:
       use analytical linear phase aligned to exact sample `transPos` inside the window:
       ```c
       double linPh = -2.0 * SAF_PId * (double)k * (double)transPos
                      / (double)h->fftFrameSize;
       resetPhase = pl_sparta_wrap_phase(linPh);
       ```
       (Essential for non-octave shifts like `+7 st` / `-5 st`, where shifted harmonics fall into quiet valleys of the input spectrum!)
     - Else:
       use true-time analysis phase at synthesis bin `k` itself:
       ```c
       resetPhase = pl_sparta_wrap_phase((double)h->gLastPhase[ch][k]);
       ```
     - Sanitize `!isfinite(resetPhase) -> 0.0`, store into `h->gSumPhase[ch][k]`.
   - **Formant Envelope (unchanged):**
     ```c
     if (fenv != NULL)
         magn *= fenv[k] * fenvInv;
     ```
   - Write `h->gWorkMag[k] = magn;` and `h->gWorkPhase[k] = (float)resetPhase;`.
4. Keep the existing `gPrevSynPhase` / `gPrevSynMagn` / `gPrevSynValid = 1` snapshot right after the loop (so the next non-transient frame transitions smoothly back into tracked Phase-Lock!).

---

## 2. New Deterministic Test Suite (`tests/vocoder_transients_test.c`)

Add a new pure-C11, 100 % synthetic, headless test target `pl_vocoder_transients_test` (ctest name `vocoder_transients`, label `core`) in `tests/CMakeLists.txt` with **6 deterministic checks (`VT1–VT6`)**:

- **`VT1` — Impulse Delay Invariance (`diff == 0`):** Verify `sparta_pitchShift_apply` impulse delay equals `fftSize` (`±0` samples) for `FFT = {1024, 2048, 4096}`, `osamp = {4, 8}`, and `hopPhaseOffset = {0, step/2, 7*step/8}`.
- **`VT2` — 3-ms Broadband Burst Sharpness & Pre-/Post-Echo (`FFT=4096`, `+12 st` & `-7 st`, `Formant=Preserve`, `PL=FULL` & `PL=REGION`):**
  - Burst center `[-3..+5 ms]` Peak Retention `>= -4.5 dB` (catches the old `-49.6 dB` hole in `PL=FULL` and `-11.8 dB` drop in `PL=REGION`).
  - Pre-echo `[-10..-3 ms]` at least `25 dB` below burst center (`<= -48 dB` vs `-23 dB` burst).
  - Post-echo `[+5..+15 ms]` at least `25 dB` below burst center.
- **`VT3` — Non-Octave Burst+Tone (`+7 st` & `-5 st`, `FFT=4096`, `PL=FULL` & `PL=REGION`):**
  - Burst Peak Retention `>= -5.0 dB` (proves analytical linear-phase fallback works on shifted harmonics).
  - Pitch accuracy on the sustained 220-Hz tone immediately following the burst (`[+60..+250 ms]`): mean `|F0 error| < 5.0 ct`.
- **`VT4` — Zero False Triggers on Vibrato & Smooth Fade-In (`FFT=2048` & `4096`, `PL=FULL` & `PL=REGION`):**
  - Abrupt-start steady vibrato (`220 Hz, ±1.5 st @ 6 Hz`) → `lastTransientCount == 0`.
  - Smooth 50-ms fade-in into vibrato (`220 Hz, ±0.5 st @ 5.5 Hz`) → `lastTransientCount == 0`.
- **`VT5` — Phase Vocoder `LowGuard` Transient Bypass & Multi-Voice Level Coupling (`PL_PolyEngine`, `PL_VOICE_MOTOR_VOCODER`):**
  - Synthetic sibilant burst (`3–8 kHz` noise, unvoiced) + steady voiced vowel (`220 Hz`) in **1-voice** (`+12 st`): verify `tbActive` triggers on the sibilant (HF energy within `±3.0 dB` of dry) and stays `0` on the voiced vowel (`tbEnvPeak == 0` during steady vowel).
  - **8-voice Unison (`1/N`, `+7 st`):** verify WP-112 level coupling keeps sibilant-vs-voiced excess `< +4.5 dB` (no `+12 dB` sibilant jump!).
  - **`Phase-Lock = OFF` Direct Bit-Identity (`sparta_pitchShift`):** verify `sparta_pitchShift` at `mode == 0` stays finite, deterministic, and triggers `0` resets.
- **`VT6` — RT-Guard & Sanitizer Safety:** Run `VT2` + `VT5` under `pl_rt_guard_enter/exit` with `0` allocations/locks, `0` NaN/Inf, and multi-channel (`nCH = 2`) lifecycle test (`create / apply / reset / destroy`).

---

## 3. Verification Gate (Before Handoff)

Run and report **all** of the following:
1. **Before updating any baseline:** Build Core (`cmake --build build-core --parallel`) and run `ctest --test-dir build-core -L core --output-on-failure`. Record every failing baseline test and its exact delta.
2. **Baseline update (ONLY if justified by Option A on `PL_VOICE_MOTOR_VOCODER`):**
   - Confirm `ab_null`, `latency_matrix`, `params_contract`, `params_descriptor`, `parameters_doc_up_to_date`, `package_e` (`E1–E5`), `multires` (`MR1–MR5`), `staccato_dynamics`, `unison_bypass_phase`, and `lpc_speech_formant` are **100 % PASS** without touching any thresholds!
   - Regenerate ONLY affected Vocoder poly baselines (`offline_render` / `instance_render` / `router` / `factor_source`) if their noise/transient segments shifted due to Option A, and document every changed line & delta in your report.
3. **Full Test Suites:**
   - `make test` (`NN=1`) and `make test NN=0`: **100 % PASS** (including new `vocoder_transients` `VT1–VT6`, `ui_param_coverage` `84/84`, `core_include_hygiene`, `package_e`, `multires`, `ab_null`).
   - `make test-dpf` (ASan/UBSan): **3/3 PASS**.
   - ASan/UBSan on `vocoder_transients`, `package_e`, `multires`, `unison_bypass_phase`: **0 errors / 0 leaks**.
   - `make` (Release DPF build): **0 compiler warnings**, all 4 artifacts (CLAP, LV2, VST3, Standalone) built.
4. **Real-Audio Verification (`tmp/wp76_phase0/measure_wp76` recompiled against the real `build-core/libpl_dsp.a`):**
   - Re-run on `datasets/speech/3a–3c`, `2a–2b`, `Jajajaja`, `A2 hard attack`, `Bah Staccato`, `E4 Grace`, `Bass Deep/High Slap` and include the before/after summary numbers in the handoff report.
5. **Git Hygiene:**
   - Verify `git status` contains zero files from `tmp/`, zero `build*/` artifacts, and zero unintended changes to `params_golden.txt`, `latency_matrix.txt`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
   - Commit cleanly on `feat/wp76-vocoder-transient-sharpening`. Do NOT merge to `main` and do NOT `git push`.
