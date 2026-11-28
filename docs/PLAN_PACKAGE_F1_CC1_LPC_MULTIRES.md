# Package F.1 Implementation Plan — CC1 Persistence Fix, Nimble LPC Formants & Configurable Multi-Res FFT ("Lab" Controls + Samplerate-Aware Auto)

- **Target branch:** `feat/package-f-multires-fft` (continuing on top of Package F commit `f980209`)
- **Reference audit:** `docs/DSP_AUDIT_2026-11-26.md` (§4 Package F / F.1)
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs.
  - **Measure first (Step 0), then edit.** Record reproducible baseline measurements in `tmp/pkg_f1_before.txt` before touching `src/`.
  - **Strict scope:** Deliver exactly the three approved pillars:
    1. **F.1a — CC1 Mod-Wheel Persistence Fix** (plus full MIDI-controller persistence audit).
    2. **F.1b — Nimble LPC Formants** (eliminate the slow `unvoiced -> voiced` fade-in while keeping Package S's staccato clipping protection and WP-68's steady-vowel jitter protection 100 % intact).
    3. **F.1c — Configurable Multi-Res FFT ("Lab" Controls + Samplerate-Aware Auto)** (`multiResShortFft` with `Auto / 512 / 1024 / 2048` + `multiResSplitHz` live-sweepable crossover `400..4000 Hz` + one-click UI `"Auto"` button).
  - **Parameter contract:** Append exactly **2 new host parameters** (`PL_PARAM_MULTIRES_SHORT_FFT`, `PL_PARAM_MULTIRES_SPLIT_HZ`; `PL_PARAM_COUNT: 31 -> 33`, `vst3_param_probe`: `34` total / `0` MIDI CC). Do NOT touch any existing parameter ID, index, or choice index! Update `tests/baseline/params_golden.txt`, `tests/params_test.c`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, and explicitly report the `params_golden.txt` diff in the final summary.
  - **100 % bit-identity for existing audio goldens:** `ab_null`, `offline_render`, and `instance_render` remain bit-identical with ZERO audio golden changes. Do NOT touch `./datasets/`, do NOT commit `tmp/*` or `build*/*`, and do NOT run `git push`.

---

## Step 0 — Baseline Measurement of LPC Attack Inertia, CC1 Bug & Multi-Res `E3->E4` Modulation (MANDATORY before editing `src/`)

Build `tmp/pkg_f1_bench.c` (do NOT commit `tmp/`), measuring reproducible "Before" metrics saved to `tmp/pkg_f1_before.txt`:

1. **CC1 Persistence Reproduction:**
   - Send `CC1 = 127` (`modWheel = 1.0`), hold note, feed 100 ms voiced audio, then 100 ms silence (`voiced = 0`), then 100 ms voiced audio (and also test releasing all notes + pressing a new note, and triggering `pl_poly_swap_reset()`).
   - Measure vibrato modulation depth (cents peak-to-peak) before and after silence → confirm the bug (`before > 40 ct`, `after == 0.0 ct`).
2. **LPC Attack Inertia / "Hi" Fade-In Measurement (`48 kHz`, Block `128`, Release):**
   - **Probe 1 — Synthetic short `"Hi"` (`60 ms` unvoiced `2–6 kHz` breath noise + `140 ms` voiced male vowel `165 Hz` with `F1=700 Hz, F2=1200 Hz, F3=2600 Hz` + `150 ms` silence):**
     - Run through `Phase Vocoder (4096)` vs `Multi-Res FFT (4096)` with `Formant = IGNORE`, `Formant = PRESERVE`, and `Formant = PRESERVE_NN` (when `NN=1`) at `factor = 0.5` (`-12 st`) and `factor = 1.0`.
     - Measure:
       - **Attack rise time `t10_90_ms`** (time from vowel onset to reach 10 % and 90 % of steady-state RMS),
       - **First-40ms RMS ratio** (`RMS(0..40 ms) / RMS(80..130 ms)` in dB — directly captures the audible fade-in!),
       - **Formant convergence time** (ms until synthesized `F1/F2` spectral tilt is within 3 dB of steady vowel),
       - **Frame-by-frame diagnostic trace** of `l->gainCur`, `rmsInRef`, `l->rmsOut`, `l->onsetHoldLeft`, and `l->kCur` energy across the `"H" -> "ai"` boundary so we confirm every single contributor to the sluggish fade-in before changing a single line!
   - **Probe 2 — Real datasets (`factor = 0.5` & `4v` chord `C2/C3/E3/G3`, `WSOLA` + `Multi-Res 4096`, `PRESERVE` & `PRESERVE_NN`):**
     - `datasets/Nicolas Bah Staccato.wav` (measure BOTH attack rise time AND Package S clipping guardrails: `clipHits > 0.95`, peak dB, syllable-2 level!),
     - `datasets/Nicolas Bah Legato.wav` (steady-vowel stability, zero clicks, zero jitter regression),
     - `datasets/Nicolas Amazing Grace.wav` (vocal phrasing & formant clarity).
3. **`E3 -> E4` (`164.8 Hz -> 329.6 Hz`, `factor = 2.0`) Modulation Measurement (`Multi-Res FFT`, `FFT = 2048` vs `4096`):**
   - Multi-harmonic `E3` (`164.8 Hz`, 15 harmonics with vocal rolloff) shifted `+12 st` (`factor = 2.0`):
   - Measure steady-state **envelope modulation depth (RMS ripple dB over 10 ms windows)** and **harmonic-3 (`989 Hz`) & upper-band (`> 1200 Hz`) AM modulation depth** for:
     - `PV 2048` (reference — should be clean),
     - `Multi-Res 2048/512 @ split 1000 Hz` (current — reproduces user's audible modulation!),
     - `Multi-Res 2048/1024 @ split 1000 Hz` vs `1400 Hz` vs `1600 Hz`,
     - `Multi-Res 4096/1024 @ split 1000 Hz` vs `1400 Hz` vs `1600 Hz`.
   - Use this measurement to confirm the optimal default `Split Hz` (target: **`1400 Hz`** or best measured value in `1200..1600 Hz` with minimal crossover ripple AND strong HF transient separation).

---

## Deliverable F.1a — CC1 Mod-Wheel Persistence Bugfix & MIDI Audit

**Files:** `src/dsp/pl_poly_engine.c`, `src/dsp/pl_poly_swap.c`, `src/core/pl_instance.c`

1. **Remove the 3 misplaced lines in `src/dsp/pl_poly_engine.c` (`pl_poly_engine_set_detected_f0_ex`, lines 698–700):**
   - In the `!voiced || !isfinite(f0) || f0 <= 0.0f` branch, delete:
     ```c
     PL_ATOMIC_STORE_RLX(&eng->modWheelTarget, 0.0f);
     eng->modWheelCur = 0.0f;
     reset_vibrato_lfo(eng);
     ```
   - An unvoiced audio frame or singing pause must NEVER wipe the player's hardware MIDI Mod-Wheel!
2. **Preserve hardware `modWheel` across normal audio resets (`pl_poly_swap_reset` & `pl_poly_engine_reset`):**
   - In `pl_poly_engine_reset()` (`src/dsp/pl_poly_engine.c:601-603`): keep `modWheelTarget` intact and set `eng->modWheelCur = PL_ATOMIC_LOAD_RLX(&eng->modWheelTarget)` (instead of zeroing it), so transport stop/start or engine re-prepare preserves the physical mod-wheel position.
   - In `pl_poly_swap_reset()` (`src/dsp/pl_poly_swap.c:623`): do NOT zero `s->modWheel` (a hardware wheel does not physically snap back to 0 on transport restart; `pl_poly_swap_create()` already initializes it to `0.0f`).
   - On explicit MIDI Panic / `PL_MIDIIN_ALL_NOTES_OFF` (CC 123 / CC 120): keep `s->modWheel` intact too (standard MIDI: CC 123 = All Notes Off does NOT reset CC 1; only CC 121 Reset All Controllers does!).
3. **Verify all other MIDI controllers (read-only audit + test coverage):**
   - `Pitch-Wheel` (`s->bend`): persists across note releases and singing pauses; resets only on Panic/All-Notes-Off.
   - `Sustain` (`CC64`, `s->polySustainDown`): persists across pauses.
   - `Channel Aftertouch`: persists while notes are held / across pauses; clears on `All-Notes-Off` / `reset`.
   - `Poly Aftertouch`: per-voice, clears on that note's `Note-On` / `Note-Off`.

---

## Deliverable F.1b — Nimble LPC Formant Preservation (`src/dsp/pl_lpc.c`)

**Files:** `src/dsp/pl_lpc.c` (and `src/dsp/pl_lpc.h` if named constants are exposed)

Keep **ALL** existing safeguards intact:
- WP-68 steady-vowel jitter stability (`50 ms` reflection-coefficient smoothing on steady voiced tones!),
- Package S staccato clipping protection (`-50 dBFS` pause freeze, `[0.25..3.0]` gain clamp, `staccato_dynamics` `S1..S4` MUST pass with zero regression on `clipHits > 0.95`!),
- Bit-identity of `Phase Vocoder` (`ab_null`, `offline_render`, `instance_render`).

Apply the following physically grounded speedups (verified directly against the Step-0 trace!):

1. **Zero-Phase Window-Center Alignment in `pl_lpc_synthesize()` (`~21.3 ms` free lag reduction!):**
   - The Hamming analysis window (`PL_LPC_WIN_SAMPLES = 2048`) covers `[t - 2047 .. t]`, so its acoustic center is at **`t - PL_LPC_WIN_SAMPLES / 2`** (`-1024` samples = `-21.3 ms` @ 48 kHz), while `lpc_shared_store()` / `lpc_store_coefs()` stamps it with `tAbs = t`.
   - Likewise `s->rmsIn` (`20 ms` causal EMA) lags the actual onset by `~20 ms`.
   - Therefore, when synthesizing output delayed by `l->delay`:
     ```c
     int effDelay = l->delay - (PL_LPC_WIN_SAMPLES / 2);
     if (effDelay < 0)
         effDelay = 0;
     tAna = pl_lpc_shared_time(l->shared) - (long long)effDelay;
     ```
     (same formula in the unshared branch: `tAna = l->tAbs - (long long)effDelay;`).
   - Result: For `Multi-Res 4096` (`delay = 4096 → effDelay = 3072`), `Multi-Res 2048` (`2048 → 1024`), `WSOLA` (`~1344 → 320`), and `PSOLA` (`~1536 → 512`), the synthesis filter & `rmsInRef` are **time-centered on the actual vowel** instead of lagging `21.3 ms` into the preceding silence or `"H"` — with **zero** extra latency!
   - *Verify in Step 0/after:* Confirm `lpc_env_test`, `psola_formant`, `psync_formant`, and `staccato_dynamics` all pass and that `rmsInRef` vs `rmsOut` alignment actually gets *tighter* (fewer overshoot spikes!).

2. **Onset-Accelerated Reflection-Coefficient Smoothing (`kCur`):**
   - Keep `PL_LPC_KSMOOTH_MS = 50.0` ms for steady voiced audio (zero jitter regression on held vowels).
   - Add a lightweight onset-boost state (`kOnsetBoostLeft`, `rmsPrevBlock`, `wasQuiet`) in both `PL_LpcShared` and unshared `PL_Lpc`:
     - Trigger `kOnsetBoostLeft = (int)(0.045 * sampleRate)` (`45 ms`) whenever:
       - Signal emerges from silence/pause (`wasQuiet` and current block RMS `>= 0.004`, i.e., `> -48 dBFS`), OR
       - Steep level rise (`blockRms > 2.2 * rmsPrevBlock` and `blockRms >= 0.004`), OR
       - Rapid spectral transition from unvoiced/flat (`|kCur|` norm small or large `k1` sign/magnitude jump from HF noise `"H"` to low-frequency voiced vowel `"ai"`, e.g. `kNew[1] - kCur[1] > 0.35` when `blockRms >= 0.004`).
     - While `kOnsetBoostLeft > 0`: smooth `kCur` with **`PL_LPC_KSMOOTH_ONSET_MS = 8.0` ms** (instead of `50.0` ms), decrementing `kOnsetBoostLeft` by `PL_LPC_UPDATE_SAMPLES` per update.
     - Additionally, when emerging from true silence (`wasQuiet` and `blockRms >= 0.004` after silence `< -55 dBFS`), seed `kCur` quickly (or snap first valid voiced frame) so stale coefficients from the previous sentence don't smear the new word!
   - Result: Vocal formants lock onto `"ai"` within **`~10–15 ms`** instead of `~70–100 ms`, while sustained vowels keep the exact same smooth `50 ms` stability!

3. **Eliminate Low-Gain Fade-In on Short Attacks (Carefully Preserving Package S Anti-Clipping!):**
   - Inspect the Step-0 trace of `l->gainCur`, `rmsInRef`, `l->rmsOut`, and `l->onsetHoldLeft` on `"Hi"` (`factor = 0.5`, `FFT = 4096`) and `Nicolas Bah Staccato.wav`:
   - Notice two specific failure modes in `pl_lpc.c:1705-1760`:
     - **(a) Pause `gainCur` stuck low (`< 1.0`) or `onsetHoldLeft` freezing gain too long (`30 ms`):**
       - During silence (`!l->gainActive`), `gainCur` was frozen at whatever value the previous note ended on (e.g., `0.55` at high factor or end-of-phrase) — AND during the first `30 ms` of the next syllable (`onsetHoldLeft`), `gainCur` stays stuck at that low value, then takes `40–100 ms` (`gTau`) to climb back up!
       - **Fix (verify in Step 0!):** During silence (`!l->gainActive`), gently decay `l->gainCur` toward neutral **`1.0`** (e.g. `tau ~ 80 ms`, ONLY downward if `> 1.0`? No — both ways toward `1.0`! Because `> 1.0` decaying to `1.0` prevents staccato overshoot AND `< 1.0` returning to `1.0` prevents quiet fade-in!).
       - Furthermore, check whether `onsetHoldLeft` (`30 ms`) is still needed once `effDelay` zero-phase centering aligns `rmsInRef` with `rmsOut` — keep a short guard (e.g., `12–15 ms` instead of `30 ms`, or only hold when `target > l->gainCur` i.e. upward boost guard against overshoot, while allowing quick recovery toward `1.0`!).
     - **(b) Check `l->rmsOut` cold-start lag (`20 ms` EMA starting from `0`):**
       - During silence, `l->rmsOut` decays to `0`. At onset, `l->rmsOut` ramps up with `20 ms` tau (`pl_lpc.c:1863`), which matches `s->rmsIn` (`20 ms` tau) — once `effDelay` aligns them, `rmsInRef / rmsOut` becomes accurate much sooner!
   - **Hard Gate on F.1b:**
     - On synthetic `"Hi"` (`factor = 0.5`, `FFT = 4096`, `PRESERVE` & `PRESERVE_NN`): attack rise time `t10_90_ms` and first-40ms RMS ratio MUST improve substantially (no slow audible fade-in!).
     - On `datasets/Nicolas Bah Staccato.wav`: Package S's clipping protection MUST hold (`clipHits > 0.95` <= Package S baseline + 10 %, `staccato_dynamics` `S1..S4` ALL PASS!).
     - On `datasets/Nicolas Bah Legato.wav`: steady-state stability and jitter MUST NOT regress.

---

## Deliverable F.1c — Configurable Multi-Res FFT ("Lab" Controls + Samplerate-Aware Auto)

**Files:**
- `src/dsp/pl_multires.h`, `src/dsp/pl_multires.c`
- `src/dsp/sparta_pitch_shift.h`, `src/dsp/sparta_pitch_shift.c` (fast live mask update without trig outside transition band!)
- `src/dsp/pl_voice_pool.h`, `src/dsp/pl_voice_pool.c`
- `src/dsp/pl_poly_engine.h`, `src/dsp/pl_poly_engine.c`
- `src/dsp/pl_poly_swap.h`, `src/dsp/pl_poly_swap.c`
- `src/core/pl_params.h`, `src/core/pl_params.c`
- `src/core/pl_instance.c`
- `src/gui/PluginEditor.h`, `src/gui/PluginEditor.cpp`, `src/PluginProcessor.cpp`
- `tests/baseline/params_golden.txt`, `tests/params_test.c`
- `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`

### 1. Two New Lab Parameters (Appended at End of `PL_ParamId`, Indices 31 & 32)
1. **`PL_PARAM_MULTIRES_SHORT_FFT`**
   - ID: `"multiResShortFft"`, Label: `"Multi-Res Short FFT"`, Type: `PL_PARAM_CHOICE`
   - Choices (`4`): `0 = "Auto"`, `1 = "512"`, `2 = "1024"`, `3 = "2048"`
   - Range: `0.0 .. 3.0`, Default: **`0.0` (`"Auto"`)**, Automatable: `0` (structural — triggers click-free background rebuild via `pl_poly_swap` when `motor == PL_VOICE_MOTOR_MULTIRES`, same pattern as `psyncWindowMs`!).
   - Group: `"Engine"`, Target: `PL_TARGET_POLY_ENGINE`.
2. **`PL_PARAM_MULTIRES_SPLIT_HZ`**
   - ID: `"multiResSplitHz"`, Label: `"Multi-Res Split"`, Type: `PL_PARAM_FLOAT`
   - Range: **`400.0 .. 4000.0`**, Default: **`1400.0`** (or Step-0 verified optimal in `1200..1600 Hz`), Step: `10.0`, Unit: `"Hz"`, Automatable: `1` (live-sweepable without engine rebuild!).
   - Group: `"Engine"`, Target: `PL_TARGET_POLY_ENGINE`.

### 2. Pure-C11 Samplerate-Aware Auto Resolver (`pl_multires.h` / `pl_multires.c`)
Add two clean public helpers:
- `int pl_multires_resolve_short_fft(int fftLong, int shortChoice, double sampleRate);`
  - First clamp `fftLong` to power-of-2 in `[1024 .. 8192]`.
  - If `shortChoice == PL_MULTIRES_SHORT_AUTO` (`0`):
    - Compute samplerate-aware floor targeting bin spacing `<= ~50 Hz` so male vocal harmonics (`>= 110–165 Hz`) never collide inside the short Hann window:
      - `minShort = next_pow2_int((int)ceil(sampleRate / 50.0))` → **`1024`** at `44.1 / 48 kHz`, **`2048`** at `88.2 / 96 kHz`, **`4096`** at `192 kHz`.
    - `target = max(fftLong / 4, minShort)`.
    - Clamp strictly below `fftLong`: `if (target > fftLong / 2) target = fftLong / 2;` and `if (target < 256) target = 256;`.
    - Resulting table at `48 kHz`:
      - `FFT 1024 -> Short 512`
      - `FFT 2048 -> Short 1024` (**eliminates `E3->E4` 512-bin modulation!**)
      - `FFT 4096 -> Short 1024` (`4×` sharper HF transients!)
      - `FFT 8192 -> Short 2048` (`4×` sharper HF transients!)
    - Resulting table at `96 kHz`:
      - `FFT 2048 -> Short 1024`, `FFT 4096 -> Short 2048`, `FFT 8192 -> Short 2048` (identical physical resolution in ms/Hz!).
  - If `shortChoice ∈ {1, 2, 3}` (`512`, `1024`, `2048`):
    - Use the requested size, clamped strictly to `[256 .. fftLong / 2]` (so `shortDelay = fftLong - fftShort > 0` ALWAYS holds!).
- `float pl_multires_recommended_split_hz(double sampleRate);`
  - Returns the Step-0 verified optimal crossover center (`1400.0f` Hz, clamped safely below `0.35 * sampleRate`).
- **Crossover Band Geometry (`fSplitHz`):**
  - Transition width scales proportionally to `fSplitHz` so the slope sounds smooth at any frequency from `400 Hz` to `4000 Hz`:
    - `halfWidth = 0.20f * fSplitHz` (clamped to `[100.0f .. 400.0f]` Hz; at `1400 Hz` → `[1120 .. 1680 Hz]`, completely above `E4`'s `989 Hz` 3rd harmonic!).
    - `fLo = fSplitHz - halfWidth`, `fHi = fSplitHz + halfWidth`.
- **Live Split-Hz Update (Zero Rebuild, Zero Allocations, Real-Time Safe):**
  - Add `void pl_multires_voice_set_split_hz(PL_MultiresVoice* v, float splitHz);`
  - Only recomputes `bandGain` on `longEng` & `shortEng` when `fabsf(splitHz - v->splitHz) > 0.5f`.
  - In `sparta_pitchShift_setOutputBandMask()`: only evaluate `cos()` for bins strictly inside `(lo, hi)` (outside is `1.0f` / `0.0f` — typically `~10–25` bins total, `< 1 µs`, zero allocations!).
  - Propagate `multiResSplitHz` live per block from `pl_instance.c` -> `pl_poly_swap` -> `pl_poly_engine` -> `pl_voice_pool` -> `vo->multires` & `vo->multiresLpc` (same pattern as `formantShift` / `formantMix`!).
- **Structural Short-FFT Rebuild (`pl_poly_swap`):**
  - Mirror `multiResShortFft` in `PL_PolySwap` alongside `psyncWindowMs`: when `motor == PL_VOICE_MOTOR_MULTIRES` and `multiResShortFft` changes, request a click-free background engine rebuild via `pl_poly_swap` (when another motor is active, just store the mirror without rebuilding!).
  - Update `pl_multires_voice_create()` (or add `pl_multires_voice_create_ex(...)` keeping the existing signature as a wrapper with `shortChoice = PL_MULTIRES_SHORT_AUTO`, `splitHz = PL_MULTIRES_DEFAULT_SPLIT_HZ` so existing call sites stay clean!).

### 3. UI Integration (`src/gui/PluginEditor.{h,cpp}`)
- Add `multiResShortBox` (`ComboBox`, bound via APVTS to `"multiResShortFft"`), `multiResSplitSlider` (`Slider`, bound via APVTS to `"multiResSplitHz"`), and a compact **`"Auto"` button** (`multiResAutoButton`, NOT a host parameter!) in the Engine section:
  - Clicking **`"Auto"`** sets via APVTS:
    - `multiResShortFft` → `0` (`"Auto"`),
    - `multiResSplitHz` → `pl_multires_recommended_split_hz(sr)` (`1400 Hz`),
    - and `fftSize` → optimal samplerate-aware `FFT Size` (`4096` @ `<= 50 kHz`, `8192` @ `> 50 kHz`) so one click puts Multi-Res FFT into its sweet spot for the host's samplerate!
  - Show/enable `multiResShortBox`, `multiResSplitSlider`, and `multiResAutoButton` cleanly when `engineMotor == Multi-Res FFT` (matching how `psyncWindowSlider` is shown/enabled for Pitch-Sync FFT — keep `ui_param_coverage` passing 100 %!).
  - In the tooltip for `multiResShortBox`, explain that `Auto` chooses `1024 @ 44.1/48 kHz` (`2048 @ 88.2/96 kHz`) so vocal overtones stay clean without bin collisions.

---

## Tests & Verification Gate

### New & Updated Tests (all registered in `tests/CMakeLists.txt` with label `core`)
1. **`tests/midi_expressivity_test.c` (extend with CC1 persistence regressions):**
   - **M-CC1-Silence:** `CC1 = 127` → voiced → 150 ms unvoiced/silence (`detVoiced = 0`) → voiced: vibrato remains full depth after silence!
   - **M-CC1-NotesOff:** `CC1 = 127` → Note-On → Note-Off (all notes released) → Note-On again: vibrato remains full depth on the new note!
   - **M-CC1-SwapReset:** `CC1 = 127` → `pl_poly_swap_reset()` / engine swap → voiced note: `CC1` persists!
2. **`tests/lpc_attack_test.c` (NEW dedicated test target `lpc_attack` or extend `tests/staccato_dynamics_test.c` with `S5..S7`):**
   - **S5 — Short `"Hi"` Attack Responsiveness (`Multi-Res 4096`, `factor = 0.5`, `PRESERVE` & `PRESERVE_NN`):** First-40ms RMS ratio and `t10_90_ms` meet clear improvement target (no slow fade-in vs `Formant = IGNORE`!).
   - **S6 — Zero-Phase Delay Alignment (`pl_lpc`):** Step/vowel onset with `delay = 4096` converges within `< 20 ms` instead of `> 60 ms`.
   - **S7 — Steady-Vowel Stability Guard:** Held noisy vowel maintains WP-68 low jitter & no oscillation, while `S1..S4` (Package S staccato anti-clipping) remain 100 % green!
3. **`tests/multires_test.c` & `tests/package_f_test.c` (extend with F.1c tests):**
   - **MR6 — Samplerate-Aware `Auto` Resolver:** Verify `48 kHz` (`2048->1024`, `4096->1024`, `8192->2048`) and `96 kHz` (`2048->1024`, `4096->2048`, `8192->2048`), plus manual overrides (`512/1024/2048`) clamped `< fftLong`, all with `delta == 0` sample impulse alignment!
   - **MR7 — `E3 -> E4` (`factor = 2.0`, `FFT = 2048`) Modulation Elimination:** Verify envelope ripple with default `Auto (2048/1024 @ 1400 Hz)` is dramatically cleaner than legacy `2048/512 @ 1000 Hz` and close to `PV 2048`!
   - **F6 — Live `multiResSplitHz` Sweep (`400 -> 4000 Hz`) & `multiResShortFft` Hot-Swap (`Auto -> 512 -> 1024 -> 2048`):** Click-free, finite, `rt_viol == 0` under `PL_RT_GUARD`!

### Required Existing Tests, Real-Dataset Verification & Builds
1. Re-run `tmp/pkg_f1_bench` after implementation (`tmp/pkg_f1_after.txt`) and report full Before/After tables for:
   - CC1 persistence (before/after silence & note release),
   - LPC attack inertia on synthetic `"Hi"` + `Nicolas Bah Staccato.wav` (including `clipHits > 0.95`!) + `Nicolas Bah Legato.wav` + `Nicolas Amazing Grace.wav`,
   - `E3 -> E4` (`FFT = 2048`) modulation depth (`2048/512 @ 1000 Hz` vs `Auto 2048/1024 @ 1400 Hz` vs `PV 2048`).
2. Targeted `ctest` (ALL PASS): `multires`, `package_f`, `package_e`, `package_d`, `package_c`, `staccato_dynamics`, `midi_expressivity`, `lpc_env`, `psola_formant`, `psync_formant`, `wsola`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `state_host`, `vst3_param_probe`.
3. Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
4. `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
5. Core-only build (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan (`multires`, `package_f`, `staccato_dynamics`, `midi_expressivity`).
6. Update `tests/baseline/params_golden.txt` (2 new lines for `multiResShortFft`, `multiResSplitHz`), `tests/params_test.c`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, and `docs/DSP_AUDIT_2026-11-26.md`.
7. Clean local commits on `feat/package-f-multires-fft` (no `tmp/*`, no `build*/*`, no `datasets/*`, NO `git push`).
