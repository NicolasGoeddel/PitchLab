# Package F Implementation Plan — 2-Band Multi-Resolution FFT Engine (`PL_VOICE_MOTOR_MULTIRES = 4`)

- **Target branch:** `feat/package-f-multires-fft` (branched from `main` at `9001ac9`)
- **Reference audit:** `docs/DSP_AUDIT_2026-11-26.md` (§4 Package F)
- **Prerequisite:** Packages A, B+B.1, C+C.1, D+D.1–D.4b, E+E.1, M, and S are merged into `main`.
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first (Step 0), then edit.** Record reproducible baseline measurements in `tmp/pkg_f_before.txt` before touching `src/`.
  - **Strict scope:** Implement the 2-band Multi-Resolution FFT engine (`src/dsp/pl_multires.{h,c}`) reusing `sparta_pitchShift` with a spectral synthesis band mask, integrate it cleanly as Choice `4` (`"Multi-Res FFT"`) in `engineMotor` with full shared LPC/NN formants, Phase-Locking (`Aus / Phase-Lock / Gebiet`), Transient Bypass, and `0.125..16.0` pitch range.
  - **Zero new host parameters** (only Choice `4 = "Multi-Res FFT"` appended to `engineMotor` in `src/core/pl_params.c`; existing Choice indices `0..3` untouched!). Update `tests/baseline/params_golden.txt`, `tests/params_test.c`, `docs/PARAMETERS.md`, and `docs/SIGNAL_PATHS.md`, and explicitly note the single-line `params_golden.txt` update in the final report.
  - **100 % bit-identity for existing motors:** `ab_null`, `offline_render`, and `instance_render` remain bit-identical with ZERO audio golden changes. Do NOT modify `./datasets/`, do NOT commit `tmp/*` or `build*/*`, and do NOT run `git push`.

---

## Architecture & Key Design Decisions

### Why 2-Band Spectral-Crossover STFT Reusing `sparta_pitchShift`?
- A single-window Phase Vocoder always faces the time–frequency trade-off:
  - Long window (`4096` / `2048` samples): crisp separation of bass and vocal fundamentals (`41–350 Hz`), but `45–88 ms` transient smearing ("pre-echo") on consonants, plosives, and attacks.
  - Short window (`1024` / `512` samples): `4×` sharper transients and high-frequency clarity, but wide frequency bins (`47–94 Hz`) blur bass and low vocal harmonics into roughness.
- **2-Band Spectral Crossover (Post-Shift Synthesis Masking):**
  - Both bands run on the **same mono input** (reusing our hardened `sparta_pitchShift` with Package E's tracked peak phase-locking, window-center `pi`-parity, and causal transient phase reset — zero duplicated STFT/OLA code!):
    - **Low Band (`longEng`):** FFT length `N_long` coupled directly to the existing `FFT Size` parameter (`1024 / 2048 / 4096 / 8192`, clamped to `[1024 .. 8192]`), `osamp` from existing `Oversampling` parameter (`4` default).
    - **High Band (`shortEng`):** FFT length `N_short = N_long / 4` (`256 / 512 / 1024 / 2048`), same `osamp`.
  - **Synthesis-Spectrum Crossover Mask (NOT pre-filter IIR crossover!):**
    - Instead of splitting the input with an IIR crossover *before* pitch-shifting (which creates spectral holes when shifting up or double-energy overlaps when shifting down!), each engine multiplies its **post-shift synthesis spectrum** `gFFTworksp_fd[ch][k]` by a precomputed smooth raised-cosine mask `bandGain[k]` right before `pl_fft_backward()`:
      - Default crossover band: **`[800 Hz .. 1200 Hz]`** (`fSplit = 1000 Hz`, transition width `±200 Hz`; verify flatness & optimal transition width in Step 0!).
      - Low band (`longEng`): `1.0` for `f <= 800 Hz`, raised-cosine taper `0.5 * (1 + cos(pi * u))` across `800..1200 Hz`, `0.0` for `f >= 1200 Hz`.
      - High band (`shortEng`): `0.0` for `f <= 800 Hz`, complementary raised-cosine taper `0.5 * (1 - cos(pi * u))` across `800..1200 Hz`, `1.0` for `f >= 1200 Hz`.
    - Because masking happens **after pitch-shifting**:
      - Every shifted harmonic `< 800 Hz` is synthesized 100 % by the long FFT (razor-sharp bass & vocal lows).
      - Every shifted harmonic & transient `> 1200 Hz` is synthesized 100 % by the short FFT (`4×` crisper attack, dramatically less pre-echo).
      - Zero spectral gaps or double-counted bands at **any** pitch factor from `0.125` (`-3` oct) to `16.0` (`+4` oct)!
  - **Exact Sample Delay Alignment (`shortDelay = N_long - N_short`):**
    - Output of `shortEng` passes through a preallocated ring buffer delaying it by `shortDelay` samples so both bands arrive at the **exact same sample instant** (`delta == 0` samples verified by impulse test in Step 0!).
    - Total reported latency of `PL_MultiresVoice` = `pl_multires_nominal_latency(fftLong)` (`== fftLong` samples, matching Phase Vocoder `fftSize`!). Poly engine reports `PL_POLY_FRAME_SIZE + pl_multires_nominal_latency(fftSize)` (`== pl_latency_samples(fftSize)`, identical to Phase Vocoder: `2176` @ `2048`, `4224` @ `4096`!).
  - **Full Shared LPC & NN Formant Preservation (Just Like WSOLA / PSOLA / PSYNC):**
    - Both internal `sparta_pitchShift` instances run with `formantMode = IGNORE`.
    - `pl_poly_engine.c` wraps `PL_MultiresVoice` in the shared LPC/NN formant chain (`vo->multires` direct path + `vo->multiresLpc` residual path + `vo->lpc` with `lpcDelay = pl_multires_nominal_latency(pool->fftSize)` — note `PL_LPC_HISTORY = 256` already holds `32768` samples!).
    - Only the active path runs (when `formantBlend == 0`, skip `vo->multires`; when `formantBlend == 1`, skip `vo->multiresLpc`), AND `vo->multires` / `vo->multiresLpc` are **only allocated when `pool->motor == PL_VOICE_MOTOR_MULTIRES`** (zero extra RAM in other motors!).
    - Also inherits `Phase-Lock` (`Aus / Phase-Lock / Gebiet`), `glideMs`, `0.125..16.0` range, `16` voices, Velocity/Mod-Wheel/Aftertouch/Pitch-Wheel, and Package S's Post-Mix Unity Transient Bypass automatically!

---

## Step 0 — Baseline Measurement & Band-Alignment Verification (MANDATORY before editing `src/`)

Build `tmp/pkg_f_bench.c` (do NOT commit `tmp/`), measuring current single-window **Phase Vocoder** (`FFT = 1024`, `2048`, `4096`, `osamp = 4`, `Phase-Lock = 1`, `48 kHz`, block `128`, Release) as baseline to beat:
1. **Impulse Latency Check:** Measure exact impulse peak position of `sparta_pitchShift(N, osamp)` for `N ∈ {256, 512, 1024, 2048, 4096, 8192}` (`osamp = 4`, `Phase-Lock = 0` & `1`) to confirm the exact `shortDelay = longPeak - shortPeak` formula (`N_long - N_short`) to `0` samples!
2. **Bass Frequency Resolution (`E1 = 41.2 Hz` & `C2 = 65.4 Hz` multi-harmonic, shifted `-7 st` and `+5 st`):** Measure interharmonic SNR (peak-to-valley dB) and RMS ripple (dB) for `PV 1024`, `PV 2048`, `PV 4096` (Multi-Res `4096/1024` must match `PV 4096` bass resolution!).
3. **High-Frequency Transient Pre-Echo (`2–6 kHz` sharp pluck/click + vocal bass tail, shifted `+5 st` and `-5 st`, plus `datasets/Bass Deep Slap.wav`, `datasets/Nicolas Amazing Grace.wav`, `datasets/Nicolas Bah Staccato.wav`):** Measure pre-echo ratio (`15 ms` before peak vs `10 ms` at peak, dB) for `PV 2048`, `PV 4096` (Multi-Res `4096/1024` must dramatically beat `PV 4096` pre-echo, approaching `PV 1024`!).
4. **Crossover Flatness Check:** Sweep / multi-tone across `400..2000 Hz` at `factor = 1.0`, `0.667`, `1.335` comparing amplitude-complementary (`0.5*(1±cos)`) vs power-complementary (`cos/sin`) in `[800..1200 Hz]` so we choose the flattest crossover with minimal phase cancellation!
5. **CPU Budget (`1v` & `4v`, `2048/512` & `4096/1024`, `IGNORE` & `PRESERVE`, block `128` @ `48 kHz`).**

Save output to `tmp/pkg_f_before.txt`.

---

## Deliverable F.1 — Output Spectral Band Mask in `sparta_pitchShift`

**Files:** `src/dsp/sparta_pitch_shift.h`, `src/dsp/sparta_pitch_shift.c`

1. Add preallocated optional mask fields to `sparta_pitchShift_data` (freed in `destroy()`):
   - `float* bandGain` (`N/2 + 1` floats, initialized to `1.0f` in `create()`).
   - `int bandMaskEnabled` (default `0` — zero overhead and **100 % bit-identical** for existing Phase Vocoder & `ab_null`!).
2. Add clean public C11 API in `sparta_pitch_shift.h`:
   - `void sparta_pitchShift_setOutputBandMask(void* hSmb, int mode, float fLoHz, float fHiHz);`
     - `mode == 0`: disable mask (`bandMaskEnabled = 0`).
     - `mode == 1` (low-pass band): `1.0` for `f <= fLoHz`, smooth raised-cosine taper (or Step-0 verified curve) down to `0.0` at `fHiHz`, `0.0` for `f >= fHiHz`.
     - `mode == 2` (high-pass band): exact complement of `mode == 1` (`0.0` for `f <= fLoHz`, smooth taper up to `1.0` at `fHiHz`, `1.0` for `f >= fHiHz`).
   - Precomputes `h->bandGain[0..N/2]` on the control/prepare thread (zero audio-thread allocation, zero trig per frame!).
3. In `sparta_pitchShift_apply()` (right before `pl_fft_backward()`, after synthesis spectrum `gFFTworksp_fd[ch][0..N/2]` is built):
   - If `h->bandMaskEnabled`: multiply `gFFTworksp_fd[ch][k]` by `h->bandGain[k]` for `k = 0..N/2` (and mirror/zero `N/2+1..N-1` cleanly as already done).
   - When `h->bandMaskEnabled == 0`: branch is skipped completely → **100 % bit-identical** legacy Phase Vocoder!

---

## Deliverable F.2 — Pure-C11 2-Band Multi-Resolution Voice Engine (`src/dsp/pl_multires.{h,c}`)

**New Files:** `src/dsp/pl_multires.h`, `src/dsp/pl_multires.c` (register `pl_multires.c` in `CMakeLists.txt` under `pl_dsp`)

### API & Internals
- Pure C11, zero JUCE/host includes, all buffers preallocated in `pl_multires_voice_create()` / `prepare()`, zero audio-thread allocations/locks/logs.
- Constants in `pl_multires.h`:
  - `PL_MULTIRES_MIN_FACTOR = 0.125f`, `PL_MULTIRES_MAX_FACTOR = 16.0f`
  - `PL_MULTIRES_CROSS_LO_HZ = 800.0f`, `PL_MULTIRES_CROSS_HI_HZ = 1200.0f` (or Step-0 optimal verified bounds)
- Struct `PL_MultiresVoice`:
  - `void* longEng` (`sparta_pitchShift` with `fftLong = clamp_pow2(fftSize, 1024, 8192)`, `osamp`, `sampleRate`, `bandMask = LOW`, `formantMode = IGNORE`)
  - `void* shortEng` (`sparta_pitchShift` with `fftShort = fftLong / 4`, `osamp`, `sampleRate`, `bandMask = HIGH`, `formantMode = IGNORE`)
  - `float* longOut`, `float* shortOut` (scratch buffers of `maxBlock` floats, preallocated!)
  - `float* shortDelayBuf` (power-of-2 ring buffer of size `next_pow2(shortDelay + maxBlock + 16)` delaying `shortOut` by `shortDelay = fftLong - fftShort` samples, verified in Step 0!)
  - `int shortDelay`, `int delayMask`, `long long delayWritePos`
  - `float factorTarget`, `int phaseLockMode`, `double glideSec`
- Public functions:
  - `int pl_multires_nominal_latency(int fftSize);` (returns `clamp_pow2(fftSize, 1024, 8192)`)
  - `PL_MultiresVoice* pl_multires_voice_create(int nChannels, double sampleRate, int maxBlock, int fftSize, int osamp);`
  - `void pl_multires_voice_destroy(PL_MultiresVoice** v);`
  - `void pl_multires_voice_reset(PL_MultiresVoice* v);`
  - `void pl_multires_voice_set_factor(PL_MultiresVoice* v, float factor);`
  - `void pl_multires_voice_reset_factor(PL_MultiresVoice* v, float factor);`
  - `void pl_multires_voice_set_glide_ms(PL_MultiresVoice* v, float glideMs);`
  - `void pl_multires_voice_set_phase_lock_mode(PL_MultiresVoice* v, int mode);`
  - `void pl_multires_voice_process(PL_MultiresVoice* v, const float* const* in, float* const* out, int nChannels, int nSamples);`
- **Factor synchronization:** Both `longEng` and `shortEng` receive the **exact same** `factor`, `smoothingTauSec`, `binAxisInterp = 1`, `phaseLockMode`, and `resetFactor()` so both bands track pitch glides, vibrato, and MIDI notes in lockstep!
- **Process loop (`nChannels == 1` mono-internal):**
  1. Run `sparta_pitchShift_apply(v->longEng, factor, nSamples, inMono, v->longOut)`.
  2. Run `sparta_pitchShift_apply(v->shortEng, factor, nSamples, inMono, v->shortOut)`.
  3. Push `v->shortOut[i]` into `shortDelayBuf`, read `delayedShort = shortDelayBuf[(wPos - shortDelay) & mask]`, sum `out[0][i] = v->longOut[i] + delayedShort` (sanitizing NaN/Inf/denormals).

---

## Deliverable F.3 — Integration as Choice 4 (`"Multi-Res FFT"`) Across Core, Poly Engine & UI

**Files:**
- `src/dsp/pl_voice_pool.h`, `src/dsp/pl_voice_pool.c`
- `src/dsp/pl_poly_engine.h`, `src/dsp/pl_poly_engine.c`
- `src/dsp/pl_poly_swap.c`
- `src/core/pl_params.c`
- `src/core/pl_instance.c`
- `src/gui/PluginEditor.cpp` (verify `motorBox` automatically loads all 5 choices from `descriptorChoiceItems("engineMotor")` and check `fftSizeBox` / `osampBox` / `phaseLockBox` visibility/tooltips!)
- `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`
- `tests/baseline/params_golden.txt`, `tests/params_test.c`

### Checklist
1. Add `PL_VOICE_MOTOR_MULTIRES = 4` to `PL_VoiceMotor` enum in `src/dsp/pl_voice_pool.h`.
2. Append `"Multi-Res FFT"` to `kEngineMotorChoices` in `src/core/pl_params.c` (range `0.0 .. 4.0`, count `5`, default remains `0.0` = `"Phase Vocoder"`).
3. Update motor upper clamps (`PL_VOICE_MOTOR_WSOLA` → `PL_VOICE_MOTOR_MULTIRES`) in `pl_instance.c`, `pl_poly_swap.c`, `pl_poly_engine.c`, `pl_voice_pool.c`.
4. **In `pl_voice_pool.c`:**
   - Add `PL_MultiresVoice* multires;` and `PL_MultiresVoice* multiresLpc;` to `PL_Voice` (ONLY allocated when `pool->motor == PL_VOICE_MOTOR_MULTIRES`, destroyed cleanly in `prepare()`/`destroy()` — zero RAM overhead for other motors!).
   - `pool->primeSamples`: for `PL_VOICE_MOTOR_MULTIRES`, `PL_POLY_FRAME_SIZE + pl_multires_nominal_latency(pool->fftSize)` (`== pl_latency_samples(pool->fftSize)`).
   - `lpcDelay` for `vo->lpc`: `pl_multires_nominal_latency(pool->fftSize)`.
   - Forward `set_factor`, `snap_voice_factor`, `reset_factor`, `set_glide_ms`, `set_phase_lock_mode`, `voice_reset_dsp_state` cleanly to `vo->multires` & `vo->multiresLpc`.
5. **In `pl_poly_engine.c`:**
   - `poly_latency()`: for `PL_VOICE_MOTOR_MULTIRES`, `PL_POLY_FRAME_SIZE + pl_multires_nominal_latency(eng->fftSize)`.
   - `motorDelay` for `pl_transient_bypass_push()`: `pl_multires_nominal_latency(eng->fftSize)` (or check whether Multi-Res FFT should use Transient Bypass like WSOLA/PSOLA/PSYNC — yes, with `PL_VOICE_MOTOR_MULTIRES` using LPC/NN formants, Post-Mix Unity Transient Bypass keeps sibilants/hi-hats crisp too!).
   - Voice processing branch for `PL_VOICE_MOTOR_MULTIRES`: identical dual-path optimization as WSOLA/PSOLA/PSYNC (`formantBlend == 0` skips direct `vo->multires`; `formantBlend == 1` skips `vo->multiresLpc`; smooth 20 ms crossfade only when switching formant mode live!).
   - Verify `fftSize` / `osamp` changes trigger clean `pl_poly_swap` rebuild when `motor == PL_VOICE_MOTOR_MULTIRES` (same as `PL_VOICE_MOTOR_VOCODER`!).

---

## Tests & Verification Gate

### New Unit & Integration Suites (register BOTH in `tests/CMakeLists.txt` with label `core`)
1. **`tests/multires_test.c` (`MR1..MR5`)** — dedicated unit test for `src/dsp/pl_multires.c` (per `AGENTS.md`: every new C file gets its own test target!):
   - **MR1 — Sample-Exact Band Alignment (`factor = 1.0`):** Impulse through `PL_MultiresVoice` (`2048/512` & `4096/1024`) lands at `pl_multires_nominal_latency(fftSize)` (`±1` sample), with zero double-impulse ghost peak!
   - **MR2 — Crossover Flatness (`factor = 1.0`, `0.667`, `1.335`):** Sine tones at `250 Hz` (low band), `1000 Hz` (crossover center), and `3000 Hz` (high band) all emerge at accurate shifted frequency and uniform level (within `±2.5 dB`, no spectral hole or `+6 dB` bump at `1000 Hz`).
   - **MR3 — Bass Resolution vs Short FFT & Transient Pre-Echo vs Long FFT:**
     - `65.4 Hz` (`C2`) multi-harmonic shifted `+5 st`: `Multi-Res (4096/1024)` matches `PV 4096` harmonic sharpness (and beats `PV 1024`).
     - `3 kHz` sharp pluck attack shifted `+5 st` & `-5 st`: `Multi-Res (4096/1024)` achieves measurably lower pre-echo than `PV 4096` (by at least `4–6 dB`).
   - **MR4 — Full Pitch Range (`0.125` to `16.0`) & Phase-Lock Modes (`0/1/2`):** Finite, non-silent, accurate output at `0.125` (`-3` oct) and `4.0` (`+2` oct) across `Aus / Phase-Lock / Gebiet`.
   - **MR5 — Real-Time Safety (`PL_RT_GUARD`):** `0` audio-thread allocations/violations.
2. **`tests/package_f_test.c` (`F1..F5`)** — Poly-Engine & Host Integration Suite:
   - **F1 — Motor Switching (`0→1→2→3→4→0`) & Exact Latency Reporting:** Click-free swaps, `poly_latency` matches measured dry/wet impulse alignment (`±1` sample), `rt_viol == 0`.
   - **F2 — Shared LPC & NN Formant Preservation on Multi-Res FFT:** `F1/F2` vowel formant preserved under `+7 st` / `-7 st` (`PRESERVE` and `PRESERVE_NN` when `NN=1`), finite, click-free.
   - **F3 — Real-Time 4-Voice CPU Budget (`2048/512` & `4096/1024`, `IGNORE` & `PRESERVE`, block `128` @ `48 kHz`):** Well under `2666.7 µs` budget, `rt_viol == 0`.
   - **F4 — Polyphonic Chord + Expressivity (`16`-voice pool, Velocity, Mod-Wheel Vibrato, Pitch-Wheel) on Multi-Res FFT:** Clean, finite, `rt_viol == 0`.
   - **F5 — Bit-Identity Guard for `sparta_pitchShift` (`bandMaskEnabled == 0`):** Zero change to legacy Phase Vocoder.

### Required Existing Tests, Real-Dataset Verification & Builds
1. Re-run `tmp/pkg_f_bench` after implementation and report full Before/After table (including `Nicolas Amazing Grace.wav`, `Nicolas Bah Staccato.wav`, `Bass Deep Slap.wav`, `Bass E1.wav`).
2. Targeted `ctest` (all PASS): `multires`, `package_f`, `package_e`, `package_d`, `package_c`, `staccato_dynamics`, `midi_expressivity`, `wsola`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `state_host`, `vst3_param_probe`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only build (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan (`multires`, `package_f`, `package_e`).
6. Update `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, and `docs/DSP_AUDIT_2026-11-26.md`.
7. Clean local commits on `feat/package-f-multires-fft` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
