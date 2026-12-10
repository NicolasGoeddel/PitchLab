# WP-96c — Bass High-Note Subharmonic Guard (`m = 2, 3, 4` up to 300 Hz)

**Target branch:** `feat/package-wp96-detector-sync-and-attack-swell` (append directly on top of `3a36c4d` — WP-96b)
**Scope:** Small, surgical C11 fix inside the `Bass` detection profile (`src/analysis/pl_pitch_detect.c`) + 2 deterministic unit tests (`BP8`, `BP9`) in `tests/pitch_octave_stability_test.c`.
**Zero** new host parameters (stays at 64), **zero** UI changes, **zero** Vocal-profile behavior changes (100% bit-identical on `offline_render.txt` and `instance_render.txt`).

---

## 1. Problem & Measured Evidence

Recorded test file: `datasets/Bass High Notes.wav` (48 kHz, 17.935 s, Bass Quick-Preset: `Profile = Bass`, `25..600 Hz`, `Level Gate = -36 dBFS`, `Confidence = 0.70`, `YIN Threshold = 0.15`, `Responsiveness = 0.60`).

### Measured failure before WP-96c (`3a36c4d`)
- **11 of 13 higher bass notes (`B2`..`G#3`, `123..207 Hz`)** glitch on attack for **22–54 ms**:
  - **9× `f0 / 3` (-19 semitones, 32–54 ms):** `E3` (164 Hz) attacks at `A1` (54.8 Hz), `F3` (174 Hz) at `A#1` (57.9 Hz), `F#3` (185 Hz) at `B1` (61.5 Hz), `G3` (195 Hz) at `C2` (65.0 Hz), `G#3` (207 Hz) at `C#2` (68.9 Hz).
  - **2× `f0 / 2` (-12 semitones, 22–26 ms):** `C#3` (138.6 Hz) attacks at `C#2` (68.9 Hz), `B2` (123.3 Hz) attacks at `B1` (61.4 Hz).
- **Root cause (verified via CMNDF + newest-window Goertzel inspection in `pl_analyse_window`):**
  1. For notes `123..207 Hz` (`tau = 58..97` at 12 kHz decimated), `2 * tau` and `3 * tau` (`174..219`) still fit inside the short window's `tauMax = 219` (`54.8 Hz`).
  2. On the first attack frame, `cmndf[tau_true]` is `0.26..0.43` (above `thr = 0.15`), so YIN sets `foundBelowThr = 0` and falls back to the **global minimum** across `[tauMin..tauMax]`, which picks `3 * tau` (`cm = 0.17..0.29`) or `2 * tau` (`cm = 0.26..0.28`).
  3. The existing WP-95 reverse subharmonic guard (`src/analysis/pl_pitch_detect.c`, lines 1060–1106) has three gaps:
     - It only checks `m = 2` (`tau0 / 2`), never `m = 3` (`tau0 / 3`) or `m = 4` (`tau0 / 4`). For `tau0 = 3 * tau_true`, `tau0 / 2 = 1.5 * tau_true` is an anti-correlation peak, so the guard does nothing.
     - Its `cmH < 0.38` ceiling narrowly missed `C#3` (`cmH = 0.384`) and `B2` (`cmH = 0.401`), even though newest-window Goertzel showed almost zero odd-3rd partial (`g3 / gMain = 0.01..0.03`).
     - Its `< 100.0 Hz` frequency ceiling skips any `f0 / 2` attack candidate for bass notes above `G3` (`> 200 Hz`, where `f0 / 2 >= 100 Hz`).
  4. Once the single wrong onset frame (`on = 1`) latches `stableF0 = f0 / 3` or `f0 / 2`, `octPending` (`needFrames = 4..5`) holds the wrong pitch for 22–54 ms even after the short window already recovered to the true fundamental on the very next frame.

### Why steady-state guard gating matters (`Bass Deep Slap.wav` finding)
- Allowing `m = 3` unconditionally (even when `foundBelowThr == 1` and `cm0Cur < thr`) caused 2 false jumps on `Bass Deep Slap.wav` (`t = 3.187..3.208 s`, sustained `D2 = 73.4 Hz` decaying into a slap harmonic at `217 Hz`, where `foundBelowThr == 1` and `cm0Cur = 0.128 < 0.15`).
- Gating the extended attack rule (`m = 3, 4` and the relaxed `cmH < 0.48` ceiling for `m = 2`) on **`!foundBelowThr`** while preserving the existing WP-95 `m = 2 && cmH < 0.38` rule eliminates all 11 glitches on `Bass High Notes.wav` **and** keeps `Bass Deep Slap.wav` at `sameRun = 0`!

---

## 2. Exact Specification

### 2.1 DSP Change (`src/analysis/pl_pitch_detect.c`)
Modify **only** the reverse bass subharmonic guard block inside `pl_analyse_window()` (currently lines 1060–1106):

1. **Vocal profile (`!isBass`):** Keep the **exact** existing `m = 2` logic (`< 100.0 Hz`, `cmH < thr * 1.5 && cmH < 0.25 && !(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH) && cmH <= cm0Cur * 2.5`) completely unchanged — guarantees 100% bit-identity in Vocal mode.
2. **Bass profile (`isBass`):**
   - Raise the candidate ceiling from `100.0 Hz` to **`300.0 Hz`**:
     `if (tau0 >= 2 * tauMin && (d->fsDec / (double)tau0) < (isBass ? 300.0 : 100.0))`
   - Loop divisors from largest to smallest **`for (m = 4; m >= 2 && !corrected; m--)`** so the shortest physically valid period (true fundamental) wins:
     - Skip if `tau0 < m * tauMin`.
     - Search local minimum `tauH` in `[floor(0.94 * round(tau0 / m)), ceil(1.06 * round(tau0 / m))]` clamped to `[tauMin, tauMax]`.
     - Require `isLocalMinH` and compute parabolic-interpolated `cmH = pl_cmndf_interp_min(d->cmndf, tauH, tauMin, tauMax)`.
     - **Branch 1 (existing clean `m = 2` rule, unchanged):**
       If `m == 2 && cmH < thr * 1.5 && cmH < 0.25 && !(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH) && cmH <= cm0Cur * 2.5`: accept `tau0 = tauH; corrected = 1;`.
     - **Branch 2 (Goertzel-verified subharmonic attack guard on newest `W` samples `wNew = w + tauMax`):**
       Enter only if **`((!foundBelowThr && cmH < 0.48) || (m == 2 && cmH < 0.38)) && cmH <= cm0Cur * 2.5`**.
       Compute `gMain = pl_goertzel_mag(wNew, W, d->fsDec, (double)m * fSub)`. If `gMain > 1.0e-12`:
       - **`m == 2`:** `g1 = Goertzel(fSub)`, `g3 = Goertzel(3 * fSub)`; accept if `(g1 / gMain) < 0.45 && (g3 / gMain) < 0.15`.
       - **`m == 3`:** `g1 = Goertzel(fSub)`, `g2 = Goertzel(2 * fSub)`; accept if `(g1 / gMain) < 0.45 && (g2 / gMain) < 0.15`.
       - **`m == 4`:** `g1 = Goertzel(fSub)`, `g2 = Goertzel(2 * fSub)`, `g3 = Goertzel(3 * fSub)`; accept if `(g1 / gMain) < 0.45 && (g2 / gMain) < 0.25 && (g3 / gMain) < 0.15`.

**Physical guarantee against false upward jumps on weak-fundamental low bass (`B0`, `E1`, `A1`, `D2`):**
Even if a real bass note has a weak fundamental (`H1`), electric bass always has strong `H2` (blocks `m = 3, 4` since `g2 / gMain >> 0.15`) and strong `H3` (blocks `m = 2, 4` since `g3 / gMain >> 0.15`). Requiring `!foundBelowThr` for `m = 3, 4` additionally protects clean steady-state/decaying low notes (`Bass Deep Slap`) where `cm0Cur < thr`.

**Realtime & Layer Rules:**
- Pure C11, zero heap allocations, zero locks, zero logs, zero new struct fields.
- Extra cost: at most 2–4 Goertzel scans of `W = 512` samples only when `isBass` and `tau0 / m` is a local minimum `< 0.48` (typically only 1–2 frames per note onset; negligible CPU).

---

### 2.2 New Deterministic Unit Tests (`tests/pitch_octave_stability_test.c`)
Append two deterministic synthetic tests (`BP8`, `BP9`) to `tests/pitch_octave_stability_test.c` and update the summary header/count accordingly:

- **BP8 — High-bass subharmonic attack guard (`m = 3` and `m = 2` up to >200 Hz):**
  Synthesize at 48 kHz (after 150 ms silence, `Bass` profile, `25..600 Hz`, `-66 dBFS`) three short notes with realistic decaying subharmonic pluck thumps:
  1. `E3` (164.8 Hz, H1=1.0, H2=0.8, H3=0.4) + 20 ms decaying `f0 / 3` thump (54.9 Hz) -> 0 voiced frames near 54.9 Hz (`<= 150 ct`) or 82.4 Hz; all voiced frames within ±150 ct of 164.8 Hz.
  2. `G#3` (207.7 Hz, H1=1.0, H2=0.8, H3=0.4) + 20 ms decaying `f0 / 2` thump (103.85 Hz, **above 100 Hz** to prove the 300 Hz ceiling) -> 0 voiced frames near 103.85 Hz; all voiced frames within ±150 ct of 207.7 Hz.
  3. `C#3` (138.6 Hz, H1=1.0, H2=0.8, H3=0.4) + 20 ms decaying `f0 / 2` thump (69.3 Hz) -> 0 voiced frames near 69.3 Hz; all voiced frames within ±150 ct of 138.6 Hz.
- **BP9 — Steady-state H3-dominant low-bass immunity (models `Bass Deep Slap`):**
  Synthesize `D2` (73.4 Hz, 150 ms silence + 600 ms note) with weak fundamental and strong 3rd harmonic (`H1 = 0.25, H2 = 0.45, H3 = 1.0`) in `Bass` profile (`25..600 Hz`, `-66 dBFS`). Verify steady-state (after initial 120 ms convergence) stays locked on 73.4 Hz with **0 frames** jumping to `220.2 Hz` (`3 * f0`).

---

## 3. Acceptance Gates & Verification Checklist

1. **Core tests (`build-core`, `PL_WITH_JUCE=OFF`):**
   - `pitch_octave_stability`: **22/22 PASS** (all `OS1..OS8`, `BP1..BP9`, incl. RT-guard 0 allocs/locks).
   - `ctest -L core`: only the 4 documented pre-existing main-branch failures (`psync_mod`, `psola_shift`, `psola_mix`, `package_e`); **all** detector, sync (`detector_sync`), params (`64/64`), state, and render tests PASS.
   - **Bit-identity:** `git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` is **empty (0 bytes)**.
2. **Real-audio verification (`tmp/` only, never committed):**
   - `datasets/Bass High Notes.wav` (Bass Quick-Preset: `Bass`, `25..600 Hz`, `-36 dBFS`, `conf 0.70`, `thr 0.15`, `resp 0.60`): **`sameRun == 0, shortGap == 0`** (down from `11 / 0`).
   - All 11 existing Bass WAVs (`wp95_bass_check` logic):
     - `-66 dBFS`: `sameRun <= 11`, `shortGap <= 9`, `singleNoteWrong <= 33`, `Bass Deep Slap same == 0`, Riff 1 avg latency `<= 38 ms` (expected **~34.3 ms**).
     - `-36 dBFS`: `sameRun <= 9`, `shortGap <= 10`, `singleNoteWrong <= 2`, `Bass Deep Slap same == 0`, Riff 1 avg latency `<= 41 ms` (expected **~37.5 ms**).
     - `-30 dBFS`: `sameRun <= 9`, `shortGap <= 10`, `singleNoteWrong == 0`, `Bass Deep Slap same == 0`, Riff 1 avg latency `<= 41 ms` (expected **~37.5 ms**).
3. **DPF build & tests:** `make dpf` + `dpf_adapter`, `dpf_presets`, `dpf_viz` **3/3 PASS**.
4. **Sanitizers (ASan/UBSan & TSan):**
   - ASan/UBSan on `pl_pitch_octave_stability_test` and `pl_detector_sync_test`: **0 errors, 0 leaks**.
   - TSan on `pl_pitch_octave_stability_test`: **0 warnings**.
5. **Commit hygiene:**
   - Commit on `feat/package-wp96-detector-sync-and-attack-swell` (do **not** commit `OPEN_TOPICS.md`, `docs/PLAN_*.md`, or anything in `tmp/`).
   - **NEVER** `git push`.
   - Do **not** touch `datasets/`, `third_party/`, `tests/baseline/*`, or Xvfb displays `:99..:106`.
   - No `-march=native`, no `-ffast-math`.
