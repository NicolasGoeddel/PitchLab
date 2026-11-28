# Package E Implementation Plan — Phase-Vocoder Tracked Phase-Locking, Transient Reset, Mode Cleanup & Frequency-Scaled Cepstrum

- **Target branch:** `feat/package-e-phase-vocoder-locking` (branched from `main` at `e6dcc24`)
- **Reference audit:** `docs/DSP_AUDIT_2026-11-26.md` (§3.1 Cepstrum scaling, §4 Package E)
- **Prerequisite:** Packages A, B+B.1, C+C.1, and D+D.1–D.4b are merged into `main`.
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first (Step 0), then edit.** Collect reproducible baseline numbers into `tmp/` before touching `src/`.
  - **Strict scope:** Only the four deliverables below (E.1–E.4). Do NOT add new APVTS host parameters, do NOT change `src/core/pl_params.c` or `tests/baseline/params_golden.txt`, do NOT touch `datasets/`, and do NOT run `git push`.
  - Keep `SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF (0)` **100 % bit-identical** so `ab_null`, `offline_render`, and `instance_render` remain bit-identical with zero golden-file changes.
  - Never tune test thresholds to hide failures. The 3 pre-existing failing tests on `main` (`psync_mod`, `psola_shift`, `psola_mix`) are unrelated and must remain untouched.

---

## Context & Root Causes

1. **Static-bin phase accumulation breaks across bin boundaries (`src/dsp/sparta_pitch_shift.c`):**
   - Today, all active WP-45 phase-locking modes advance `h->gSumPhase[ch][k]` strictly from the static synthesis bin index `k` (`acc = h->gSumPhase[ch][k] + tmp`).
   - Whenever vibrato, pitch glide, or factor modulation moves a harmonic synthesis peak from bin `k` to `k ± 1` (or further), the new leader bin inherits stale, unrelated phase from `gSumPhase[ch][k']` instead of continuing the tracked peak's synthesis phase.
   - Furthermore, `sparta_pitch_shift.c` applies a non-`fftshift`ed `0..N-1` Hann window (centered at `N/2`), meaning adjacent bins `k` and `k + 1` have a `pi`-radian window-center sign flip (`(-1)^k`) that must be accounted for whenever a peak crosses a bin boundary.
2. **No transient / attack phase reset (`src/dsp/sparta_pitch_shift.c`):**
   - Sharp attacks (vocal plosives *t/k/p*, bass plucks, percussion) accumulate running phase across the attack, smearing impulse energy across the full FFT window ("pre-echo" / soft transient).
   - Resetting synthesis phases to vertical phase coherence on detected transient frames restores crisp attacks without altering steady-state harmonics.
3. **Redundant experimental WP-45 modes & wrong live default (`sparta_pitch_shift.h`, `PluginEditor.cpp`, `PluginProcessor.cpp`):**
   - Four of the five experimental WP-45 modes (`Voll`, `Schmal`, `Träge`, `Gradient`) are minor variants of the same incomplete static-bin phase-lock and sound nearly indistinguishable (`Gradient` is even documented as mathematically identical to `Voll` on strong partials).
   - `Phase-Lock (exp.)` is NOT an APVTS host parameter and is NOT persisted in presets, so thinning it to 3 clean choices (`0 = Aus`, `1 = Phase-Lock`, `2 = Gebiet`) breaks zero presets and zero golden parameter baselines.
   - Currently, the live plugin secretly starts in `OFF (0)` because `SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT = 0`. Keep `SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT = 0` in the C core (preserving bit-identity of `ab_null`, `offline_render`, and `instance_render`), while initializing the live JUCE `PluginProcessor` to `SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL (1)` ("Phase-Lock") in its constructor.
4. **FFT-size-coupled Cepstrum formants (`src/dsp/pl_formant.h`, `src/dsp/pl_formant.c`):**
   - Currently `lifterLen = fftSize / 16` and `PL_FORMANT_PEAK_WIN = 6` bins. That works well at `4096 @ 48 kHz` (`lifterLen = 256` = `5.33 ms`, `peakWin = ±6 bins` ≈ `±70.3 Hz`), but degrades severely at `1024 @ 48 kHz` (`peakWin = ±281 Hz` blurs formants, `lifterLen = 1.33 ms`) and `8192 @ 48 kHz` (`lifterLen = 10.67 ms` lets 100–180 Hz pitch ripples bleed into the formant envelope, `peakWin = ±35 Hz` fails to bridge vocal harmonics).

---

## Step 0 — Baseline Measurement (MANDATORY before any edits in `src/`)

Build a disposable diagnostic program in `tmp/pkg_e_bench.c` (do NOT commit `tmp/`), linking against `pl_dsp` + `pl_fft`, and record baseline metrics (`48 kHz`, block `128`, `FFT = 2048` & `4096`, `osamp = 4`):

1. **Vibrato / Glide Phase Continuity (Peak Bin-Crossing Test):**
   - Synthetic multi-harmonic tone (`220 Hz`, `8` harmonics, `±1.5 st` vibrato at `6 Hz`, shifted `+5 st`, AND slow pitch-factor sweep `1.0 → 1.5` over `1.0 s`).
   - Measure: short-time RMS ripple (`max/min` in `10 ms` windows, dB), interharmonic SNR (harmonic peak energy vs. valley energy, dB), and max 1-sample jump / click ratio (`max|Δy| / rms`) for `OFF (0)`, old `VOLL (1)`, and old `GEBIET (4)`.
2. **Transient Crispness / Pre-Echo Test:**
   - Periodic sharp impulse / plucked attack (`5 ms` attack burst + decaying harmonic tail, shifted `+5 st` and `-5 st`, `FFT = 2048` & `4096`) + real recordings (`datasets/Bass Deep Slap.wav`, `datasets/Nicolas Amazing Grace.wav`, `datasets/Nicolas Melisma.wav`).
   - Measure: **pre-echo ratio** (energy in the `15 ms` immediately *before* the shifted transient peak vs. energy in the `10 ms` *at* the transient peak, in dB) and **attack crest factor** (`peak / rms` around the onset).
   - Also verify **0 false transient triggers** on a steady vibrato vowel (`Nicolas Melisma.wav`, `Nicolas E4 Grace.wav`).
3. **Cepstrum Formant Consistency across FFT Sizes (`1024`, `2048`, `4096`, `8192` @ `48 kHz`):**
   - Synthetic 2-formant vowel (`f0 = 150 Hz`, `F1 = 700 Hz`, `F2 = 1800 Hz`, shifted `+7 st` and `-7 st` with `PL_FORMANT_PRESERVE`).
   - Measure: formant peak tracking error (cents) and harmonic ripple in the estimated envelope (dB peak-to-valley at `f0` spacing) for `FFT = 1024, 2048, 4096, 8192`.
4. **CPU Overhead (Release, 1 voice & 4 voices, `FFT = 2048`, block `128`, `48 kHz`):**
   - Measure `us/block` and `%` of `2.67 ms` budget for `OFF`, `Phase-Lock`, and `Gebiet`.

Save the Step-0 output to `tmp/pkg_e_before.txt`.

---

## Deliverable E.1 — Tracked / Scaled Peak-Phase Locking Across Bin Boundaries

**Files:** `src/dsp/sparta_pitch_shift.h`, `src/dsp/sparta_pitch_shift.c`

### Design
1. **Preallocated per-channel state in `sparta_pitchShift_data`** (allocated in `sparta_pitchShift_create()`, freed in `sparta_pitchShift_destroy()` — zero audio-thread allocation):
   - `double** gPrevSynPhase` (`nCH x (N/2+1)`) — previous frame's actual synthesis phase per synthesis bin (after locking/reset).
   - `float** gPrevSynMagn` (`nCH x (N/2+1)`) — previous frame's synthesis magnitude per bin (used to match previous synthesis peaks).
   - `int* gPrevSynValid` (`nCH`) — `0` on the very first frame (or after reset), `1` once `gPrevSynPhase/Magn` are populated.
   - Remove dead `TRAEGE` arrays (`gPrevLeader`, `gPrevLeadMagn`) and dead `pl_sparta_hold_leaders()` / `pl_sparta_apply_gradient()`.
2. **Peak-Phase Inheritance with Window-Center Compensation (for both `PHASE_LOCK (1)` and `REGION (2)`):**
   - In `sparta_pitchShift_apply()`, because `window[k]` is a non-`fftshift`ed `0..N-1` Hann window centered at `N/2`, shifting a sinusoid's bin index from `kMatch` to `leaderSyn` introduces an exact `(leaderSyn - kMatch) * pi` phase offset.
   - For every synthesis bin `k` that is a **synthesis leader peak** (`leaderSyn` corresponding to an analysis peak `peakA`):
     - Compute the predicted previous synthesis bin using the previous frame's factor `h->factorPrevFrame` vs current `fPeak`:
       - `kPrevEst = clamp(round((double)peakA * h->factorPrevFrame), 0, n2)` (when `gPrevSynValid[ch]` is `1`).
     - Search `gPrevSynMagn[ch]` in a small bounded window around `kPrevEst` and `leaderSyn`:
       - Let `lo = max(0, min(leaderSyn, kPrevEst) - 3)`, `hi = min(n2, max(leaderSyn, kPrevEst) + 3)` (clamped so search span is at most `±8` bins around `leaderSyn` — strictly `O(1)` per peak!).
       - Find the strongest local peak (or strongest bin if narrow) `kMatch` in `[lo..hi]` with `gPrevSynMagn[ch][kMatch] >= 0.15f * gSynMagn[ch][leaderSyn]` and `> 1e-12f`.
       - If `kMatch >= 0`:
         - Inherit `basePhase = h->gPrevSynPhase[ch][kMatch]`.
         - Compensate window-center bin-shift parity: if `((leaderSyn - kMatch) & 1) != 0`, add `SAF_PId`.
         - Advance using the synthesis bin's true frequency phase advance:
           `omegaStep = 2.0 * SAF_PId * ((double)h->gSynFreq[ch][leaderSyn] / (double)h->sampleRate) * (double)h->stepSize;`
           `leadPhase = pl_sparta_wrap_phase(basePhase + omegaStep);`
         - Store `h->gSumPhase[ch][leaderSyn] = leadPhase`.
       - Else (brand-new peak emerging from silence / unmatched):
         - Initialize cleanly from the window-center-compensated analysis phase:
           `leadPhase = pl_sparta_wrap_phase((double)h->gLastPhase[ch][peakA] + ((peakA - leaderSyn) & 1 ? SAF_PId : 0.0));`
           Store `h->gSumPhase[ch][leaderSyn] = leadPhase`.
   - **Region Locking (Follower Bins):**
     - For every non-leader bin `k` belonging to peak `peakA` (synthesis leader `leaderSyn`):
       - Lock identically to its leader's updated synthesis phase:
         `rel = pl_sparta_wrap_phase((double)h->gLastPhase[ch][src] - (double)h->gLastPhase[ch][peakA]);`
         `locked = pl_sparta_wrap_phase(h->gSumPhase[ch][leaderSyn] + rel);`
         Note: verify the window-center parity of `rel` when `src - peakA != k - leaderSyn` (e.g. under fractional mapping with `factor != 1.0`). In `REGION (2)` (`dest = src + offset`), `k - leaderSyn == src - peakA` holds *exactly*, so `rel` needs zero parity adjustment. In `PHASE_LOCK (1)` (fractional mapping), check in Step 0 whether adding `(((src - peakA) - (k - leaderSyn)) & 1 ? SAF_PId : 0.0)` improves main-lobe coherence at large pitch factors (`+7 st`, `-7 st`) — verify numerically on a pure shifted sine + multi-harmonic tone!
   - **End-of-frame snapshot:**
     - After computing all `gSumPhase[ch][k]` and `gFFTworksp_fd[ch][k]` for the frame, copy `gPrevSynPhase[ch][k] = gSumPhase[ch][k]` and `gPrevSynMagn[ch][k] = gSynMagn[ch][k]` (pre-formant or post-formant? Use pre-formant `gSynMagn[ch][k]` consistently with `gSynMagn[ch][leaderSyn]`!), and set `gPrevSynValid[ch] = 1`.
   - **OFF mode (`SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF = 0`):**
     - Must execute the **exact** existing `OFF` branch untouched — 100 % bit-identical for `ab_null`, `offline_render`, and `instance_render`.

---

## Deliverable E.2 — Automatic Transient / Attack Phase Reset ("Vertical Phase Coherence")

**Files:** `src/dsp/sparta_pitch_shift.h`, `src/dsp/sparta_pitch_shift.c`

### Design
1. **Preallocated per-channel transient detector state in `sparta_pitchShift_data`:**
   - `float** gPrevAnaMagn` (`nCH x (N/2+1)`) — previous frame's **raw** analysis magnitude (captured *before* WP-60 formant flattening!).
   - `float* gFluxEma` (`nCH`) — slow running EMA of spectral flux (`tau ~ 100 ms`).
   - `float* gRmsEma` (`nCH`) — slow running EMA of frame magnitude energy (`tau ~ 100 ms`).
   - `int* gTransientCooldown` (`nCH`) — refractory hop counter (`~45 ms` in hops, `>= 2` hops).
   - `int lastTransientReset` — diagnostic counter/flag (for testing/verification via `sparta_pitchShift_debug_lastTransientCount()`).
2. **Causal Spectral-Flux Transient Detector** (runs only when `phaseLockMode != OFF`):
   - Compute on raw `gAnaMagn[ch]` (before formant flattening):
     - Total magnitude energy `curE = sum_k gAnaMagn[ch][k]^2`, and high-frequency-weighted positive spectral flux `flux = sum_k w_k * max(0, mag[k] - prevMag[k])` (where `w_k = 0.5 + 0.5 * (k / n2)` gently emphasizes attack brilliance, or L1 positive flux normalized by `sqrt(curE)` — validate best separation between real plosives/plucks vs. vibrato vowels in Step 0!).
     - Trigger condition (`isTransient = 1`) only when ALL hold:
       1. `gPrevSynValid[ch] != 0` (not the uninitialized startup frame),
       2. `gTransientCooldown[ch] == 0` (outside refractory window),
       3. Frame is clearly audible above silence floor (`curE > 1e-8`),
       4. Sharp spectral onset: `flux > K_FLUX * (gFluxEma[ch] + 1e-6f)` (e.g. `K_FLUX ≈ 2.8..3.5`, tuned on Step-0 real data so **0 false triggers** occur on `Nicolas Melisma.wav` and `Nicolas E4 Grace.wav`, while **100 % of sharp plucks/attacks** trigger!), AND frame energy is rising (`curE > 1.35 * prevE` or `flux / (sumMag + 1e-9) > 0.35`).
     - Update `gPrevAnaMagn`, `gFluxEma`, `gRmsEma`, and decrement/set `gTransientCooldown`.
3. **Vertical Phase Coherence Reset Action (when `isTransient == 1`):**
   - Instead of advancing `gSumPhase` from `gPrevSynPhase`, reset every active synthesis bin `k` (with mapped analysis bin `src`) to align vertically at the window center `N/2`:
     `resetPhase = pl_sparta_wrap_phase((double)h->gLastPhase[ch][src] + (((src - k) & 1) ? SAF_PId : 0.0));`
     `h->gSumPhase[ch][k] = resetPhase;`
   - Double-check mathematically & acoustically:
     - When `factor == 1.0` (`src == k`), `resetPhase == gLastPhase[ch][k]` (exact impulse reconstruction).
     - When `factor != 1.0`, an impulse centered at `N/2` has `gLastPhase[ch][src] = -src * pi`, giving `resetPhase = -k * pi` across ALL bins `k` — locking every frequency vertically at the exact Hann window center `N/2` with zero pre-echo smearing.
   - Store the reset phases into `gPrevSynPhase[ch]` at end of frame so subsequent frames seamlessly track forward from the crisp attack!
   - Also check `sparta_pitchShift_resetFactor()` / `reset`: ensure transient detector state resets cleanly without NaN/Inf.

---

## Deliverable E.3 — Simplify Phase-Locking Modes to 3 Clean Choices (`Aus` / `Phase-Lock` / `Gebiet`)

**Files:**
- `src/dsp/sparta_pitch_shift.h`
- `src/dsp/sparta_pitch_shift.c`
- `src/dsp/pitch_shifter_codec.c`
- `src/dsp/pl_voice_pool.c`
- `src/dsp/pl_poly_engine.c`
- `src/dsp/pl_poly_swap.c`
- `src/core/pl_instance.c`
- `src/PluginProcessor.cpp`, `src/PluginProcessor.h`
- `src/gui/PluginEditor.cpp`
- `tests/phase_coherence_test.c`

### Design
1. **Clean mode enum in `src/dsp/sparta_pitch_shift.h`:**
   - `#define SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF    ( 0 )` — bit-identical legacy Phase Vocoder (used by `ab_null`, `offline_render`, `instance_render`).
   - `#define SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL   ( 1 )` — Tracked Phase-Locking + Transient Phase Reset (new primary active mode; `sparta_pitchShift_setPhaseLock(h, 1)` maps here).
   - `#define SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION ( 2 )` — Rigid Region Shifting + Tracked Phase-Locking + Transient Phase Reset.
   - `#define SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX ( SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION )`
   - Remove `NARROW`, `SLOW`, `GRADIENT` macros and their dead constants (`GRADIENT_REL_FLOOR`, `GRADIENT_MAX_DELTA`, `HOLD_REL`).
   - Keep `#define SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT ( SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF )` in the C core so `ab_null`, `offline_render`, and `instance_render` remain **100 % bit-identical** with ZERO golden changes!
2. **Live DAW Plugin Default (`src/PluginProcessor.cpp` & `src/gui/PluginEditor.cpp`):**
   - In `PluginProcessor::PluginProcessor()`, immediately after `instance = pl_instance_create();`, call:
     `pl_instance_set_phase_lock(instance, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);`
   - In `PluginEditor.cpp`:
     - Rename label `"Phase-Lock (exp.)"` → `"Phase-Lock"`.
     - Replace the 6-item list with 3 clear items matching indices `0, 1, 2`:
       - `0`: `"Aus"`
       - `1`: `"Phase-Lock"`
       - `2`: `"Gebiet"`
     - Update tooltip clearly explaining the 3 modes (`Aus`, `Phase-Lock` with Peak-Tracking + Transient-Reset, `Gebiet` rigid regions).
     - Keep it non-APVTS (no change to `pl_params.c` or `params_golden.txt`).
3. **Update `tests/phase_coherence_test.c`:**
   - Remove references to deleted modes `NARROW`, `SLOW`, `GRADIENT` and verify all existing checks pass cleanly for `OFF (0)`, `FULL / Phase-Lock (1)`, and `REGION / Gebiet (2)`.

---

## Deliverable E.4 — Frequency- & Sample-Rate-Scaled Cepstrum Formants

**Files:** `src/dsp/pl_formant.h`, `src/dsp/pl_formant.c`, `src/dsp/sparta_pitch_shift.c`, `tests/formant_test.c`

### Design
1. **Replace FFT-size-coupled constants with time/frequency-based scaling anchored identically at `4096 @ 48 kHz`:**
   - Reference anchor (`4096 @ 48 kHz`):
     - `PL_FORMANT_LIFTER_TIME_SEC = (256.0f / 48000.0f)` (`5.3333 ms` → `lifterLen = 256` @ `48 kHz`).
     - `PL_FORMANT_PEAK_WIN_HZ = (6.0f * 48000.0f / 4096.0f)` (`70.3125 Hz` half-width → `peakWin = 6` bins @ `4096 / 48 kHz`).
   - Add `float sampleRate` (default `48000.0f`) and `int peakWin` to `struct PL_Formant`.
   - In `pl_formant_prepare(f, fftSize, channels)`:
     - Preallocate `lifterW` for the full upper bound `n2 + 1` (instead of `lifterLen + 1`) so changing `sampleRate` later never allocates!
     - Recompute `lifterLen`, `peakWin`, and `lifterW[0..lifterLen]` via helper `pl_formant_update_geometry(f)`:
       - `lifterLen = (int)lroundf(f->sampleRate * PL_FORMANT_LIFTER_TIME_SEC);`
       - Clamp `lifterLen` to `[PL_FORMANT_LIFTER_MIN, min(fftSize / PL_FORMANT_LIFTER_MAX_DIV, n2)]`.
       - `peakWin = (int)lroundf(PL_FORMANT_PEAK_WIN_HZ * (float)fftSize / f->sampleRate);`
       - Clamp `peakWin` to `[1, max(1, fftSize / 16)]`.
       - Rebuild `lifterW[0..lifterLen]`.
   - Add public API in `pl_formant.h`:
     - `void pl_formant_set_sample_rate(PL_Formant* f, float sampleRate);` (clamps invalid `<= 0` to `48000.0f`, calls `pl_formant_update_geometry(f)` — zero allocation!).
     - `int pl_formant_peak_win(const PL_Formant* f);` (diagnostic/test getter).
   - In `src/dsp/sparta_pitch_shift.c` (`sparta_pitchShift_create()`):
     - Immediately after `h->formant = pl_formant_create(fftFrameSize, nCH);`, call `pl_formant_set_sample_rate(h->formant, sampleRate);`.
   - In `pl_formant_estimate()`:
     - Use `const int W = f->peakWin;` instead of hardcoded `PL_FORMANT_PEAK_WIN`.
2. **Exact invariance & improvements:**
   - `4096 @ 48 kHz`: `lifterLen = 256`, `peakWin = 6` → **100 % bit-identical** to existing `formant_test`!
   - `1024 @ 48 kHz`: `lifterLen = 256` (clamped at `N/4`), `peakWin = 2` (`±93.8 Hz` instead of `±281 Hz`).
   - `2048 @ 48 kHz`: `lifterLen = 256`, `peakWin = 3` (`±70.3 Hz` instead of `±141 Hz`).
   - `8192 @ 48 kHz`: `lifterLen = 256` (`5.33 ms`, no fundamental pitch-ripple bleed!), `peakWin = 12` (`±70.3 Hz` instead of `±35 Hz`).
   - `4096 @ 96 kHz`: `lifterLen = 512` (`5.33 ms`), `peakWin = 3` (`±70.3 Hz`).

---

## Tests & Verification Gate

### New Regression Suite: `tests/package_e_test.c` (register in `tests/CMakeLists.txt` with label `core`)
All tests use `PL_RT_GUARD` (verifying `0` audio-thread allocations/violations):
- **E1 — Peak-Phase Continuity across Bin Boundaries:** Gliding & vibrato multi-harmonic tone (`220 Hz`, 8 harmonics, `±1.5 st` vibrato and `1.0 → 1.5` factor glide) in `PHASE_LOCK (1)` and `REGION (2)`: finite output, no clicks/180° polarity dips (`max|Δy|/rms` bounded), and measurably lower RMS ripple / higher harmonic sharpness than `OFF (0)`.
- **E2 — Automatic Transient Phase Reset (Pre-Echo Reduction):** Sharp attack burst + harmonic tail shifted `+5 st` and `-5 st`: transient reset fires cleanly (`lastTransientCount > 0`), pre-echo ratio improves over `OFF (0)` (measurable dB reduction), and steady-state vibrato tone triggers **`0` false resets**.
- **E3 — Mode Cleanup & `OFF (0)` Bit-Identity:** `PHASE_LOCK_MODE_MAX == 2`; out-of-range modes clamp safely to `[0..2]`; live mode switching `0 → 1 → 2 → 0` is click-free and RT-clean (`rt_viol == 0`); `OFF (0)` output is finite and matches legacy behavior.
- **E4 — Frequency-Scaled Cepstrum across FFT Sizes (`1024, 2048, 4096, 8192` @ `48 kHz` & `4096` @ `96 kHz`):** Verify `pl_formant_lifter_len()` and `pl_formant_peak_win()` scale by frequency/time; verify 2-formant vowel (`150 Hz`, `F1 = 700 Hz`, `F2 = 1800 Hz`) preserves formants cleanly at `FFT = 1024` AND `FFT = 8192` without pitch-ripple bleed or formant blurring.
- **E5 — CPU Budget & RT-Guard (`1v` & `4v` Phase Vocoder, `FFT = 2048`, `128` samples @ `48 kHz`):** `rt_viol == 0`, overhead of `Phase-Lock` / `Gebiet` vs `OFF` small and well within `2.67 ms` budget.

### Required Existing Tests & Builds
1. Re-run Step-0 benchmark (`tmp/pkg_e_bench`) after edits and document full Before/After table (including real recordings `Nicolas Amazing Grace.wav`, `Nicolas Melisma.wav`, `Nicolas E4 Grace.wav`, `Bass Deep Slap.wav`).
2. `ctest --test-dir build-test` for: `package_e`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `package_d`, `package_c`, `wsola`, `params_descriptor`, `params_contract`, `state_host`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only build (`cmake -S . -B build-core -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON`) + ASan/UBSan run on `pl_package_e_test`, `pl_phase_coherence_test`, `pl_formant_test`.
6. Update `docs/STATUS.md` and `docs/DSP_AUDIT_2026-11-26.md` (mark Package E implemented on `feat/package-e-phase-vocoder-locking` with measured Before/After results).
7. Clean local commits on `feat/package-e-phase-vocoder-locking` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
