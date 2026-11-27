# Implementation Plan — Package D.4: Physics-Based Odd-Harmonic Octave Verification (`Amazing Grace` Fix)

- **Target branch:** `feat/package-d-wsola-transient-bypass` (on top of D + D.1–D.3 commit `4b1c150`)
- **Context:** Live singing of *Amazing Grace* (`datasets/Nicolas Amazing Grace.wav`, `MIDI_POLY` + `Snap to Note`) triggered **13 false `+11..+14 st` octave jumps** during **continuous voiced** syllable transitions (e.g., *"Ama-zing"*, *"zing-Grace"*: `252 → 526 → 290 Hz`, `290 → 605 → 290 Hz`, `290 → 576 → 249 Hz`, `185 → 428 → 216 Hz`, all with `unvGap = 0` and lasting `32..101 ms`).
- **Root cause:**
  - At vowel/nasal transitions in chest/mixed voice (`185..300 Hz`), the vocal tract's first formant (F1 ≈ `450..600 Hz`) amplifies the **2nd harmonic (`2 * f0`)** above the fundamental.
  - YIN's first-minimum search locks onto `tau0 = T/2` (`cm0 ≈ 0.06..0.11`).
  - The current subharmonic check (`pl_pitch_detect.c:713`) requires `cmM < 0.55 * cm0` (almost 2× cleaner than `tau0`), which fails during moving transitions, and the post-YIN octave-continuity guard (`octPending < 3` = only `16 ms`) gives up after 3 frames and accepts the false `+12 st` jump.
- **Goal:** Eliminate false 2nd-harmonic octave locks on singing (`Amazing Grace`) **WITHOUT** introducing a "human speed limit" that would block or slow down genuine rapid `+1 octave` leaps on instruments (bass, guitar, synth) or voices!

---

## 0. Mandatory Guardrails & Scope Boundaries

1. **No unauthorized scope expansion:**
   - Do **NOT** implement Phase Vocoder Phase-Locking (Package E) or Beatbox harmonic/percussive separation.
   - Do **NOT** add or modify plugin parameters in `src/core/pl_params.c` (must be 100 % automatic!).
   - Do **NOT** touch `tests/engine_stability_test.c` T2 threshold, `-ffast-math`, `-march=native`, or any golden files (`ab_null`, `offline_render`, `instance_render`, `params` must stay 100 % bit-identical!).
   - Do **NOT** run `git push`.
   - Do **NOT** commit, modify, or delete any file inside `./datasets/` or `tmp/`.
2. **Real-time audio-thread rules (`AGENTS.md`):**
   - Pure C11 in `src/analysis/pl_pitch_detect.c`; zero heap allocations, locks, I/O, or logging in `pl_pitch_detect_process()`.
   - Must pass `pl_rt_guard` with `0` violations and negligible CPU overhead (`O(win)` Goertzel runs ONLY when a `2 * tau0` CMNDF candidate exists!).
3. **Measure BEFORE editing (mandatory `AGENTS.md` rule):**
   - Step 0 MUST produce quantitative baseline measurements on `datasets/Nicolas Amazing Grace.wav`, ALL other vocal & bass WAVs in `./datasets/`, and synthetic true/false octave-jump probes BEFORE editing `src/analysis/pl_pitch_detect.c`.

---

## Step 0 — Baseline Measurements (`tmp/pkg_d4_bench.c`, NO `src/` edits yet)

Build and run `tmp/pkg_d4_bench.c` linked against `build-test` (`libpl_analysis.a`, `libpl_fft.a`) measuring BEFORE numbers on:

1. **B1 — `datasets/Nicolas Amazing Grace.wav` (`pitchMin = 70 Hz`, `pitchMax = 1200 Hz`, default `gate = 0.70`, `thr = 0.15`):**
   - Measure over active singing (`rms > 0.02`):
     - `voicedPct (%)`, `activeVoicedFrames`, `octaveJumpCount` (consecutive voiced jumps `>= 8 st`), `highOutlierFrames` (`f0 > 400 Hz` — note: Amazing Grace here is sung roughly `D3..F4`, `145..350 Hz`; inspect actual f0 histogram in Step 0 to confirm exact singing range!).
   - Also print the exact timestamps of any `>= 8 st` jumps (and whether the `2 * tau0` CMNDF valley + H1/H3 Goertzel energy are present at those timestamps!).
2. **B2 — Regression Suite on Existing Real `./datasets/` WAVs:**
   - `Nicolas Melisma.wav` (`70..1200 Hz`): `voicedPct`, `dropouts`, `octaveJumps` (must stay `>= 99 %`, `0` dropouts, `0` octave jumps!).
   - `Nicolas G4 Many Overtones.wav` (`70..1200 Hz`): `inBandPct` around `392 Hz`, `octUp`, `octDown` (must stay `>= 99 %`, `0` mid-tone jumps!).
   - `Nicolas Chest Voice.wav`, `Nicolas Vocal Riff.wav` (`70..1200 Hz`): `voicedPct`, `octaveJumps`.
   - `Bass B0.wav` (`30.9 Hz`), `Bass E1.wav` (`41.2 Hz`), `Bass A1.wav` (`55.0 Hz`), `Bass Slow Riff.wav` (`25..1200 Hz`): `voicedPct`, `inBandPct`, `0` `27.5 Hz` tail halvings!
3. **B3 — Synthetic True vs. False Octave Leap Probes:**
   - **False octave jump (strong H2 vocal transition):** `2.0 s` continuous tone (`250 → 290 Hz` smooth legato glide) where H2 (`500..580 Hz`) rises to `2.2×` fundamental amplitude while H1 (`250..290 Hz`) and H3 (`750..870 Hz`) remain present (`1.0×` and `0.6×`). Measure false octave jumps (`> 420 Hz`).
   - **True instrument octave leap (fast bass/synth):** `1.0 s` at `220 Hz` (harmonic sawtooth, `H1..H8`) → instantaneous step to `440 Hz` (`H1..H8` of `440 Hz`, **ZERO** energy at `220 Hz` or `660 Hz`!). Measure lock-on latency (ms) to reach `440 Hz ± 0.5 st`!

---

## Step 1 — Implement Physics-Based Odd-Harmonic Octave Verification (`src/analysis/pl_pitch_detect.c`)

### 1.1 Exact Physical Principle (No "Human Speed Limit" Compromise!)
When YIN locks onto `tau0` (`fCand = fsDec / tau0`), how do we know whether `fCand` is a **genuine note** or merely the **2nd harmonic (`2 * f0`)** of `fHalf = fCand / 2`?

- A **genuine note at `fCand`** (e.g., `580 Hz` on bass, guitar, synth, or voice) ONLY has spectral energy at integer multiples of `fCand` (`580, 1160, 1740 Hz`). Its energy at the **odd subharmonics** `fHalf = 0.5 * fCand` (`290 Hz`, H1) and `1.5 * fCand` (`870 Hz`, H3) is **near zero** (`< −22 dB` relative to `fCand`)!
- A **lower-octave note at `fHalf`** whose 2nd harmonic (`fCand`) temporarily dominates (like *Amazing Grace* transitions or resonant chest voice) ALWAYS has clear physical energy at **`fHalf` (H1) and/or `3 * fHalf` (H3)**, AND a clean YIN valley at `tau2 ≈ 2 * tau0`!

### 1.2 Required Changes in `src/analysis/pl_pitch_detect.c`
1. **Add a tiny zero-allocation Hann-windowed Goertzel magnitude helper:**
   ```c
   static double pl_goertzel_mag(const float* x, int n, double fs, double hz)
   ```
   - Uses a lightweight Hann recurrence (`cos`/`sin` step, 0 heap alloc, ~`n` MACs) to measure exact spectral amplitude at frequency `hz` on `x[0..n-1]` (the decimated analysis window, `win = 512` or `192` or `1024`).
   - Guard: return `0.0` if `hz <= 0.0 || hz >= 0.48 * fs || n < 16`.
2. **Enhance the subharmonic check in `pl_analyse_window()` (around lines 684–724):**
   - Pass the optional continuity hint `double prevF0` (`d->stableValid && d->prevVoiced ? d->stableF0 : 0.0`) into `pl_analyse_window()` (so the function remains clean and self-contained!).
   - Keep the existing bass `m = 2, 3` check (`cm0 > 0.04 && cmM < 0.08 && cmM < 0.55 * cm0`) for weak-fundamental bass tones.
   - **Add the Odd-Harmonic Spectral Verification for `m = 2` (`tau2 ≈ 2 * tau0`, inside `[tauMin .. tauMax]`):**
     - Whenever `foundBelowThr` (or even if `tau0` is below `0.25`) AND `2 * tau0 <= tauMax`:
       - Find the local CMNDF minimum `tau2` in `[0.94 * 2 * tau0 .. 1.06 * 2 * tau0]` with interpolated value `cm2`.
       - Check whether `fHalf = d->fsDec / (double)tau2` is **above `lo`** (respect user's `pitchMinHz` so we never pull down below `Pitch Min` into Vocal Fry!).
       - Determine if `fHalf` is continuous with the ongoing note (`const int nearPrev = (prevF0 > 0.0) && (fabs(12.0 * pl_log2(fHalf / prevF0)) < 4.5);`).
       - If `isLocalMin2` AND `cm2 < (nearPrev ? 0.24 : thr)` AND `(cm2 < cm0 * (nearPrev ? 1.6 : 1.15))`:
         - Measure `magH1 = pl_goertzel_mag(x, win, d->fsDec, fHalf)`, `magH2 = pl_goertzel_mag(x, win, d->fsDec, fCand)`, and `magH3 = pl_goertzel_mag(x, win, d->fsDec, 3.0 * fHalf)`.
         - Compute `oddRatio = hypot(magH1, magH3) / (magH2 + 1.0e-12)`.
         - **Decision rule:**
           - If `nearPrev` (we were JUST singing/playing near `fHalf`, and `fCand` would be a sudden `+1 octave` jump!): accept `tau2` whenever `oddRatio >= 0.16` (clear physical H1/H3 energy ≥ −16 dB relative to H2 — impossible on a true upper-octave note!)!
           - If `!nearPrev` (fresh onset or no continuity): accept `tau2` whenever `cm2 < thr && cm2 <= cm0 * 1.10 && oddRatio >= 0.25` (strong physical H1/H3 energy ≥ −12 dB relative to H2 AND `tau2` is at least nearly as clean as `tau0`!).
         - **Verify on `datasets/Nicolas Amazing Grace.wav` AND `datasets/Nicolas G4 Many Overtones.wav` AND `datasets/Nicolas Melisma.wav` AND `datasets/Bass B0/E1/A1.wav`!**
           - Tune the exact `oddRatio` / `cm2` thresholds ONLY based on Step 0 + Step 1 real-data measurements across ALL recordings (never loosening any existing test thresholds!), ensuring:
             - `Amazing Grace`: false octave jumps drop from `13+` to **`0`** (or near-0, verify every remaining transition!).
             - `Bass A1` / `B0` / `E1` / `G4` / `Melisma`: **0 regressions** (and note: on `G4 Many Overtones`, `392 Hz` has zero energy at `196 Hz`, so `oddRatio ≈ 0` → `G4` stays rock-solid at `392 Hz`!).
             - True rapid `+1 octave` instrument leap (`220 → 440 Hz`): `oddRatio ≈ 0` → locks onto `440 Hz` immediately (`<= 40 ms`)!
3. **Check `pl_analyse_frame()` Ultra-Short Window Interaction:**
   - Remember `pl_analyse_frame()` runs the 16-ms ultra-short window (`winUltra = 192`, `tauMaxUltra`) when the 42.7-ms short window fails `shortOK`.
   - Because `pl_analyse_window()` now receives `prevF0` and runs the same odd-harmonic check inside `winUltra` too, make sure `tauMaxUltra` covers down to `>= 120 Hz` (`100` samples @ 12 kHz) so `2 * tau0` fits inside `tauMaxUltra` even for `180–300 Hz` transitions!
   - Also check `tau0` vs `d->stableF0` inside the `octPending` continuity block (`lines 1064–1088`): keep `octPending` intact as the clean secondary safety net for non-harmonic single-frame glitches.

---

## Step 2 — Synthetic Regression Tests (`D11a`, `D11b` in `tests/package_d_test.c`)

Append two synthetic tests to `tests/package_d_test.c` (Label `core`, `pl_rt_guard` = `0` violations):

- **`D11a` — Strong-H2 Vocal Syllable Transitions (False Octave Jump Rejection):**
  - Synthesize a `2.0 s` continuous vocal melody (`250 Hz` → smooth glide to `290 Hz` → glide to `220 Hz` → `260 Hz`) where the 2nd harmonic (`2*f0`) periodically swells to **`2.5×` the fundamental** (`H1 = 1.0`, `H2 = 2.5`, `H3 = 0.7`, `H4 = 0.4`) during transitions.
  - Run through `PL_PitchDetector` (`pitchMin = 70 Hz`, default `gate = 0.70`, `thr = 0.15`) with `pl_rt_guard` active.
  - Assert: **`0` false octave-up frames (`f0 > 400 Hz`)**, **`>= 98 %` voiced**, **`0` RT-Guard violations**!
- **`D11b` — Rapid True `+1 Octave` Instrument Leap (No Artificial Speed Limit!):**
  - Synthesize `1.0 s` of a harmonic `220 Hz` tone (`H1..H8`, amplitude `1/k`), then **instantaneously step** to a true `440 Hz` harmonic tone (`H1..H8` of `440 Hz`, ZERO `220/660 Hz` energy!) for `1.0 s`.
  - Run through `PL_PitchDetector` (`pitchMin = 70 Hz`) with `pl_rt_guard` active.
  - Assert: detector locks onto `440 Hz ± 0.5 st` within **`<= 40 ms`** of the step (and stays locked `>= 99 %` for the remaining second), **`0` RT-Guard violations**!

---

## Step 3 — Post-Change Benchmark, Full QA, Documentation & Commits

1. **Re-run `tmp/pkg_d4_bench.c` (same exact benchmark from Step 0!)** on `datasets/Nicolas Amazing Grace.wav`, ALL other `./datasets/` vocal & bass WAVs, and the synthetic true/false octave probes — record the complete **Before vs. After** comparison!
2. **Run full verification suite:**
   - `make test` (`NN=0`) and `make testnn` (`NN=1`) — verify `detection`, `deep_pitch`, `bass_tracking`, `package_d`, `package_c`, `wsola`, `state_host`, `params`, `ab_null`, `offline_render`, `instance_render` all **PASS**!
   - Core-only build (`-DPL_WITH_JUCE=OFF -L core`).
   - Full plugin builds: `make` (`NN=0`) AND `make buildnn` (`NN=1`) — VST3, LV2, Standalone all green!
   - Sanitizers: **ASan/UBSan** on `detection`, `deep_pitch`, `bass_tracking`, `package_d`, `package_c`, `wsola`; **TSan** on `detection`, `package_d`, `instance`.
3. **Update documentation:**
   - `docs/STATUS.md`: concise Package D.4 section with Before/After numbers on `Nicolas Amazing Grace.wav`, all regression WAVs, `D11a/D11b`, and build/sanitizer status.
   - `docs/DSP_AUDIT_2026-11-26.md`: mark **Paket D (+ D.1–D.4)** as `✅ umgesetzt auf feat/package-d-wsola-transient-bypass`.
4. **Clean local commits on `feat/package-d-wsola-transient-bypass` (NO `git push`!, `./datasets/` untouched, `tmp/` untracked).**

---

## Success Criteria Checklist

- [ ] Step 0 baseline measured on `datasets/Nicolas Amazing Grace.wav` and all regression WAVs BEFORE any `src/` edit.
- [ ] `datasets/Nicolas Amazing Grace.wav` false octave jumps during active singing drop from `13+` to **`0`** (or every remaining transition explained/verified).
- [ ] Zero regressions on `Nicolas Melisma.wav`, `Nicolas G4 Many Overtones.wav`, `Bass B0/E1/A1.wav`, `detection`, `deep_pitch`, `bass_tracking`.
- [ ] Genuine instantaneous `+1 octave` instrument leap (`220 → 440 Hz`, `D11b`) locks within `<= 40 ms` (no artificial speed limit!).
- [ ] `D11a` & `D11b` pass with `0` RT-Guard violations; `ab_null`, `offline_render`, `instance_render`, `params` unchanged; ASan/UBSan & TSan clean; `make` & `make buildnn` green; `datasets/` untouched; nothing pushed.
