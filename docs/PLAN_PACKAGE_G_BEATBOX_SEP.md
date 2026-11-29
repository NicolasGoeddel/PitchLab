# Package G Implementation Plan — Real-Time Causal Beatbox / Vocal Stem Separation (`Beatbox Bypass` + Tiny C11 GRU-NN)

- **Target branch:** `feat/package-g-beatbox-separation` (branched from `main` at `48a98cf`)
- **Reference audit:** `docs/DSP_AUDIT_2026-11-26.md` (§4 Package G)
- **Hardware available:** NVIDIA GeForce RTX 3080 Ti (12 GB VRAM), Python `uv` workspace in `ml/` (`torch>=2.15`, `numpy`).
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first & gate on real Ground-Truth SDR:** Ground-Truth baseline already established on `datasets/Nicolas Beatbox voiced only long.wav` (`H_true`, 127.6 s) + `datasets/Nicolas Beatbox unvoiced only long.wav` (`P_true`, 125.4 s):
    - Current `PL_TransientBypass`: `SDR_H = +3.03 dB`, `OvlH = -0.23 dB`, `OvlP = +0.10 dB`, `P->H Leak L/M/H = 95.8 / 94.8 / 93.8 %`.
    - Improved DSP v2 (`N=1024`): `SDR_H = +5.22 dB`, `OvlH = +4.52 dB`, `OvlP = +4.85 dB`, `P->H Leak = 5.7 / 3.4 / 0.9 %`, `Hkeep = 64.4 %`.
    - Oracle STFT IRM ceiling (`N=1024`): `SDR_H = +17.04 dB`, `OvlH = +12.57 dB`, `OvlP = +12.90 dB`, `P->H Leak = 3.1 / 2.0 / 0.3 %`, `Hkeep = 97.4 %`.
  - **Strict scope:**
    1. **G.1 — GPU Training & Weight Export in `ml/`** (PyTorch CUDA, full GPU saturation, live line-buffered log file `tmp/beatbox_train.log` watchable via `tail -F`, holdout Ground-Truth evaluation + real simultaneous audition WAVs in `tmp/`).
    2. **G.2 — Pure-C11 Real-Time Separator (`src/dsp/pl_beatbox_sep.{h,c}` + `src/dsp/pl_beatbox_weights.h`)**: exact PyTorch-to-C11 numerical parity (`max diff < 1e-4`), zero audio-thread allocs, `< 80 µs/block` total (STFT + GRU + iSTFT) at `48 kHz` block `128`, perfect reconstruction `harm + perc == input`, plus clean DSP fallback when `PL_ENABLE_FORMANT_NN == 0`.
    3. **G.3 — Switchable Plugin Integration (`beatboxBypass`, Default `Aus`)**: `0 ms` extra latency, `0 %` CPU, and **100 % bit-identity** when `Aus`! When `An`: pre-voice mono split (`harm -> pitch-shifter + LPC/NN formants`, `perc -> motorDelay ring -> +0 dB post-mix unity`), reported latency cleanly includes `+N_sep` via `pl_poly_swap`, and old `pl_transient_bypass` pauses while `beatboxBypass == An` so both don't conflict.
  - **Parameter contract:** Append exactly **1 new host parameter** (`PL_PARAM_BEATBOX_BYPASS`, ID `"beatboxBypass"`, `Choice`: `0 = Aus`, `1 = An`, Default `0 = Aus`; `PL_PARAM_COUNT: 33 -> 34`, `vst3_param_probe: 35` total / `0` MIDI CC). Do NOT modify any existing parameter ID, index, or choice index! Explicitly report the 1 appended line in `tests/baseline/params_golden.txt`.
  - **Zero audio golden changes** (`ab_null`, `offline_render`, `instance_render` 100 % bit-identical!). Do NOT modify `./datasets/`, do NOT commit `tmp/*`, `build*/*`, or `build-dg/*`, and do NOT run `git push`.

---

## Phase G.1 — GPU Training Pipeline in `ml/` (RTX 3080 Ti Saturated + Live `tail -F` Log)

**New files in `ml/src/pitchlab_ml/` (register CLI scripts in `ml/pyproject.toml`):**
- `ml/src/pitchlab_ml/beatbox_features.py` — Shared STFT (`N=1024`, `hop=128`, periodic Hann window, exact COLA scaling) + **`B = 40` perceptual band filterbank** (exact bin-to-band & band-to-bin interpolation weights shared identically with C11!).
- `ml/src/pitchlab_ml/beatbox_train.py` — CLI entry `pitchlab-train-beatbox`
- `ml/src/pitchlab_ml/beatbox_export.py` — CLI entry `pitchlab-export-beatbox` (writes `src/dsp/pl_beatbox_weights.h`, matching `export_weights.py` style!)

### 1. Dataset Split & On-The-Fly GPU Mixing (Zero Leakage!)
- **Vocal/Harmonic Pool (`H`):**
  - Primary: **first 80 %** of `datasets/Nicolas Beatbox voiced only long.wav` (`~102 s`)
  - Auxiliary clean vocal & bass WAVs from `datasets/`: `Nicolas Amazing Grace.wav`, `Nicolas Bah Legato.wav`, `Nicolas Bah Staccato.wav`, `Nicolas Bah Staccato Legato.wav`, `Nicolas Chest Voice.wav`, `Nicolas Head Voice.wav`, `Nicolas E4 Grace.wav`, `Nicolas G4 Many Overtones.wav`, `Nicolas Melisma.wav`, `Nicolas Slide from Vocal Fry to Head Voice.wav`, `Nicolas Vocal Fry.wav`, `Nicolas Vocal Riff.wav`, `Nicolas Vowel A/E/I/O/U (D2 to A4).wav`, plus clean E-Bass WAVs (`Bass *.wav`) weighted ~20 % so the model stays general on vocals AND bass!
- **Percussive/Beatbox Pool (`P`):**
  - Primary: **first 80 %** of `datasets/Nicolas Beatbox unvoiced only long.wav` (`~100 s`) + `datasets/Nicolas Beatbox unvoiced.wav` (`18 s`).
- **Strict Unseen Holdout Validation Set (NEVER touched during training!):**
  - **Last 20 %** of `datasets/Nicolas Beatbox voiced only long.wav` (`~25 s`) mixed against **last 20 %** of `datasets/Nicolas Beatbox unvoiced only long.wav` (`~25 s`) at `-6 dB`, `0 dB`, `+6 dB` SNR (plus pure-H and pure-P holdout slices!).
  - **Real-world simultaneous audition check (unseen):** `datasets/Nicolas Beatbox voiced.wav` (`22.5 s`) & `datasets/Nicolas Beatbox HiHat and some hums.wav` (`9.5 s`).
- **Pre-load ALL audio tensors directly into GPU VRAM (`< 50 MB` total on 12 GB RTX 3080 Ti!!):**
  - Zero CPU dataloader bottleneck! Every training step slices `B_batch` random `2.0 s` (`96000` samples = `750` STFT frames) chunks directly on CUDA, applies fast GPU augmentations:
    - Random SNR in `[-12 .. +12 dB]`, random global gain `[-18 .. +0 dB]`, random polarity flip (`±1`), mild random spectral tilt (`±4 dB/oct` in STFT domain),
    - **15 % pure-vocal (`P = 0`)** and **15 % pure-beatbox (`H = 0`)** examples (so pure singing never gets chewed up and pure beatbox drops cleanly into `perc`!),
    - Optional short random micro-pauses / silence gating so silent gaps behave neutrally.

### 2. Model & Feature Design (100 % Causal, Fast C11 Inference)
- **STFT:** `N = 1024`, `hop = 128` (`2.67 ms` hop, `21.3 ms` window @ `48 kHz`), periodic Hann window (`w[n] = 0.5*(1 - cos(2*pi*n/N))`), exact COLA synthesis scaling `hop / sum(w^2)`.
- **40 Perceptual Bands (`0..512` bins at `48 kHz`):**
  - Fine 1-bin resolution in the critical Kick-vs-Bass zone (`k = 0..15`, i.e., `0..703 Hz` -> 16 single-bin bands so `47, 94, 141, 188 Hz` are NEVER blurred together!).
  - Remaining `24` bands log-spaced from `750 Hz` up to Nyquist (`24 kHz`), covering every bin continuously with triangular / piecewise-linear bin-to-band and band-to-bin interpolation weights (exact closed-form formula reproducible in 15 lines of C11!).
- **Input Features per Frame (`D_in = 80`):**
  - `40` compressed log band magnitudes: `x_mag[b] = log1p(bandMag[b] * 10.0)` (or `log(bandMag[b] + 1e-5)` normalized by fixed dataset mean/std stored in the model header!),
  - `40` first-order causal frame deltas: `x_delta[b] = x_mag[t, b] - x_mag[t-1, b]` (gives instant 1-frame kick/hihat attack detection with zero median lag!).
- **Causal Neural Network (`~34k–50k` parameters — `< 45 µs/block` in C11!):**
  - `fc_in`: `Linear(80 -> 48) + tanh` (`3,888` params)
  - `gru1`: `GRU(48 -> 48)` (`14,112` params, standard PyTorch GRU equations with reset-before-matmul `n = tanh(W_in x + b_in + r * (W_hn h + b_hn))` — verify exact C11 parity!)
  - `gru2`: `GRU(48 -> 48)` (`14,112` params) — *benchmark both 1-layer (`~20k` params) and 2-layer (`~34k` params) if helpful; 2-layer GRU(48) is only ~34k MACs = ~25–35 µs/block in `-O2` C11!*
  - `fc_out`: `Linear(48 -> 40) + sigmoid` (`1,960` params) → harmonic mask `mH[0..39] ∈ [0, 1]`, smoothly interpolated back to all `513` FFT bins (`mP[k] = 1 - mH[k]`).
- **Differentiable End-to-End Loss (computed directly on GPU!):**
  - Apply interpolated complex mask `fdH = fd * mH`, `fdP = fd * (1 - mH)` → exact `irfft` + Hann OLA waveform reconstruction `h_est`, `p_est`.
  - Combined loss:
    - Waveform L1 (`|h_est - h_true| + |p_est - p_true|`)
    - Compressed STFT magnitude L1 (`| |H_est|^0.3 - |H_true|^0.3 | + | |P_est|^0.3 - |P_true|^0.3 |`) with `1.5×` emphasis below `300 Hz` (razor-sharp Kick vs Bass!)
    - Band-level IRM BCE/L1 auxiliary loss for fast early convergence.

### 3. GPU Saturation, Batch Auto-Sizing & Live `tail -F` Logging
- **Batching for RTX 3080 Ti (12 GB):**
  - Run an automatic 3-step micro-benchmark at startup (or default `--batch-size 256` with `T = 750` frames = `192,000` frames/step, `torch.amp.autocast('cuda', dtype=torch.bfloat16)` + `torch.compile` optional if faster) so **GPU utilization hits 85–100 %** and **1 epoch (`~40–60` optimizer steps = `10,000–15,000` random 2-sec mixes!) finishes in `~2–4 seconds`**!
  - Cosine LR schedule (`AdamW`, `lr = 3e-3 -> 1e-4`, `weight_decay = 1e-4`, gradient clip `1.0`), `~80–150` epochs total (~3–6 minutes wall time on RTX 3080 Ti!) with early stopping / best-checkpoint saving to `build-dg/models/beatbox_sep_48000.json` + `.meta.json`.
- **Mandatory Live Log File (`--log-file tmp/beatbox_train.log`):**
  - Open in append/write mode with **explicit `flush()` after EVERY line** (and also echo to stdout), printing:
    - Startup header: GPU model, VRAM, batch size, steps/epoch, total params, dataset split durations.
    - Every epoch (one crisp, grep/tail-friendly line):
      `[HH:MM:SS] ep=012/120 loss=0.0412 | val SDR_H=+10.42 SDR_P=+8.91 | OvlH=+9.15 OvlP=+9.40 | OnlyP=+21.3 | Leak L/M/H=6.1/3.2/0.8% | Hkeep=93.4% | 2.4s/ep *BEST*`
  - User can follow live anytime with `tail -F tmp/beatbox_train.log` or open `tmp/beatbox_train.log` in the IDE!
- **Phase G.1 Quality Gate (before moving to G.2/G.3):**
  - On unseen 20 % holdout validation mix: **`val OvlH >= +8.0 dB`**, **`val OvlP >= +8.0 dB`**, **`Hkeep >= 85 %`**, **`KickLeak <= 15 %`**, **`HiHatLeak <= 5 %`** (crushing DSP v2's `+4.5 dB / 64 %`).
  - Export audition WAVs in `tmp/` (`tmp/nn_gt_harm.wav`, `tmp/nn_gt_perc.wav`, `tmp/nn_real_voiced_harm.wav`, `tmp/nn_real_voiced_perc.wav`) so Nicolas can immediately hear the neural separation vs DSP v2!

---

## Phase G.2 — Pure-C11 Real-Time Separator (`src/dsp/pl_beatbox_sep.{h,c}` + `pl_beatbox_weights.h`)

**New Files:**
- `src/dsp/pl_beatbox_sep.h`
- `src/dsp/pl_beatbox_sep.c` (register in `CMakeLists.txt` under `pl_dsp`)
- `src/dsp/pl_beatbox_weights.h` (exported static `const float` arrays by `pitchlab-export-beatbox`, guarded by `#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN` — same single build flag `make buildnn` / `make testnn` so `make` stays lightweight and `make buildnn` ships BOTH Formant-NN and Beatbox-NN!)

### API & Internals
- Pure C11, zero JUCE/host includes, all buffers preallocated in `pl_beatbox_sep_create()` / `prepare()`, zero audio-thread allocations/locks/logs.
- `int pl_beatbox_sep_nominal_latency(double sampleRate);` → `1024` (`N = 1024` @ `<= 50 kHz`, `2048` @ `> 50 kHz` — keeps `21.3 ms` physical window; note: map bands in Hz so `44.1 / 48 / 96 kHz` all work cleanly!).
- `PL_BeatboxSep* pl_beatbox_sep_create(double sampleRate, int hopSize);`
- `void pl_beatbox_sep_destroy(PL_BeatboxSep** s);`
- `void pl_beatbox_sep_reset(PL_BeatboxSep* s);`
- `void pl_beatbox_sep_process(PL_BeatboxSep* s, const float* inMono, float* harmOut, float* percOut, int nSamples);`
- **Dual Backend:**
  - When `PL_ENABLE_FORMANT_NN == 1` (and weights compiled in): runs the exact C11 causal GRU network (`< 45 µs` NN + `~35 µs` RFFT/iRFFT = **`< 80 µs/block`** total!).
  - When `PL_ENABLE_FORMANT_NN == 0` (`make` / `make test`): runs the clean pure-C11 DSP v2 spectral mask fallback (using `pl_rfft` + low-band temporal kick detector + HPSS), so `Beatbox Bypass` still works in non-NN builds with the exact same API and latency!
- **Exact PyTorch-to-C11 Parity Test:** Verify `max|C11_out - PyTorch_out| < 1e-4` on a test WAV!

---

## Phase G.3 — Switchable Plugin Integration (`beatboxBypass`), Latency, UI & Tests

**Files:**
- `src/core/pl_params.h`, `src/core/pl_params.c`
- `src/core/pl_instance.c`
- `src/dsp/pl_poly_engine.h`, `src/dsp/pl_poly_engine.c`
- `src/dsp/pl_poly_swap.h`, `src/dsp/pl_poly_swap.c`
- `src/gui/PluginEditor.h`, `src/gui/PluginEditor.cpp`, `src/PluginProcessor.cpp`
- `tests/beatbox_sep_test.c` (NEW dedicated C test target `beatbox_sep` in `tests/CMakeLists.txt`, label `core`)
- `tests/baseline/params_golden.txt` (1 appended line), `tests/params_test.c`, `tests/CMakeLists.txt` (`vst3_param_probe` `34 -> 35`)
- `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`

### Integration Rules
1. **New Parameter (`PL_PARAM_BEATBOX_BYPASS`, index `33`, `PL_PARAM_COUNT = 34`):**
   - ID: `"beatboxBypass"`, Label: `"Beatbox Bypass"`, Type: `PL_PARAM_CHOICE`, Choices: `0 = "Aus"`, `1 = "An"`, Default: **`0 = "Aus"`**, Automatable: `0` (structural — changes reported latency by `+N_sep` via click-free `pl_poly_swap` rebuild!).
   - Group: `"Engine"`, Target: `PL_TARGET_POLY_ENGINE`.
2. **Exact Signal Path in `pl_poly_engine.c`:**
   - **When `beatboxBypass == 0` (`Aus`, default):** `pl_beatbox_sep` is NOT allocated / NOT called; latency is **unchanged**, CPU overhead is **0 %**, existing outputs are **100 % bit-identical**!
   - **When `beatboxBypass == 1` (`An`):**
     - `poly_latency()` returns `baseMotorLatency + pl_beatbox_sep_nominal_latency(sampleRate)` (single source of truth → `pl_mix` Dry-Tap and Host latency reporting stay 100 % sample-exact!).
     - In the 128-sample hop block: `pl_beatbox_sep_process(eng->bbSep, eng->inFIFO[0], eng->bbHarm, eng->bbPerc, PL_POLY_FRAME_SIZE)`.
     - **`eng->bbHarm`** feeds the shared LPC analysis (`pl_lpc_shared_process`) AND all active voices (`Phase Vocoder`, `Multi-Res FFT`, `WSOLA`, `PSOLA`, `Pitch-Sync FFT`) — so kicks, snares, and hihats never enter the pitch shifter OR corrupt the LPC formant filter!
     - **`eng->bbPerc`** is pushed into a preallocated delay ring delayed by `motorDelay` samples (matching the exact latency of the active pitch-shift motor — verified to `0` samples by impulse test!) and summed post-mix at **`0 dB` unity** (`wet[ch] += percDelayed`) whenever `activeVoices > 0` (or `gateOpen`), cleanly bypassing the old `pl_transient_bypass` while `beatboxBypass == 1`.
     - `AUTO_AGC` compares the delayed `harm` reference (or freezes cleanly during percussive bursts) so beatbox hits don't pump vocal gain!
3. **UI (`PluginEditor.{h,cpp}`):**
   - Add `beatboxBypassBox` (`ComboBox`: `Aus / An`, bound via APVTS to `"beatboxBypass"`) in the Engine/Formant area with clear tooltip explaining that drums/kicks/hihats are separated in real time and passed through unpitched (`+21 ms` latency when enabled, `0 ms` when off).

---

## Tests & Verification Gate

### New Test Suite (`tests/beatbox_sep_test.c`, registered as `beatbox_sep` with label `core`)
- **BB1 — Perfect Reconstruction (`harm + perc == input`):** Residual RMS `< -110 dBFS` after latency warmup (`N=1024`).
- **BB2 — Exact Delay & Latency Alignment (`beatboxBypass = An` across `Phase Vocoder`, `Multi-Res FFT`, `WSOLA`):** Impulse through full `PL_PolyEngine` lands at `pl_poly_engine_get_latency()` (`±1` sample), and `perc` delay aligns with `harm` to `0` samples!
- **BB3 — Separation Quality Guard (Synthetic + NN/DSP):** Pure sustained sine/harmonics retain `>= 85 %` energy in `harm`; sharp broadband kick/hihat impulses route `>= 75 %` energy into `perc` (higher bar when `NN=1`!).
- **BB4 — Real-Time Safety (`PL_RT_GUARD`) & CPU Budget:** `0` audio-thread allocations/violations; CPU `< 120 µs/block` (`< 4.5 %` of `2667 µs` budget) in Release.
- **BB5 — Bit-Identity when `beatboxBypass == Aus`:** Exact `0.0` sample difference vs disabled state across all motors, plus click-free `Aus <-> An` hot-swap via `pl_poly_swap`.

### Required Existing Tests & Builds
1. Report complete Before/After Ground-Truth table (Current Bypass vs DSP v2 vs Trained Beatbox-NN vs Oracle IRM) on the unseen 20 % holdout mix, PLUS C11 vs PyTorch parity delta and CPU `µs/block`.
2. Targeted `ctest` (ALL PASS): `beatbox_sep`, `multires`, `package_f`, `package_e`, `package_d`, `package_c`, `staccato_dynamics`, `midi_expressivity`, `wsola`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `state_host`, `vst3_param_probe`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan (`beatbox_sep`, `package_f`, `staccato_dynamics`).
6. Update `tests/baseline/params_golden.txt` (explicitly report the 1 appended line), `tests/params_test.c`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`.
7. Clean local commits on `feat/package-g-beatbox-separation` (no `tmp/*`, no `build*/*`, no `build-dg/*`, no `datasets/*`, NO `git push`).
