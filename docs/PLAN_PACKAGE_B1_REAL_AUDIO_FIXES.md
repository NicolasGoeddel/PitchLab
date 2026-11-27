# Implementation Plan — Package B.1: Real-Audio Pitch-Sync FFT & Bass Subharmonic Fixes

- **Branch:** `feat/package-b-bass-tracking` (continuing directly on top of Package B commits `2d1c8d9..06f592d`)
- **Context:** Measurements on the user's real 5-string E-Bass and vocal recordings in `./datasets/` (gitignored, DO NOT commit and DO NOT delete or modify anything in `./datasets/`) uncovered two concrete bugs in `pl_psync.c` and `pl_pitch_detect.c`:
  1. **Pitch-Sync FFT (`src/dsp/pl_psync.c`) crossfade / OLA blowup (+45 dBFS spikes into limiter) and attack thrashing:**
     - On 7 of 10 real recordings (`Bass B0`, `Bass E1`, `Bass Slow Riff`, `Basse Fast Riff`, `Bass Deep Slap`, `Nicolas Vowel A`, `Nicolas Vocal Riff`), `pl_psync` spikes up to **`181.4` (+45 dBFS)**, slamming the output limiter (`±0.966`, up to 222 clipped samples in `Basse Fast Riff`, `maxJump = 1.189` on `Bass B0`).
     - **Three interlocking root causes:**
       1. `psync_geometry()` allows `hop = 0.5 * P` up to `L / 2` (only 2× overlap, e.g., `hop = 782` for `L = 1920` on B0), whereas Hann analysis × Hann synthesis (`w²`) requires **`hop <= L / 4`** (≥ 4× overlap) for constant OLA sum (`∑ w² ≥ 1.0`). Worse, during a `1024 → 2048` crossfade, `xfadeOldPipe` (`oldN = 1024`, `Lold = 1024`) was stepped by `hop = 782 > Lold / 2`, leaving literal uncovered gaps!
       2. `psync_pipe_out()` divides `acc[pos] / norm[pos]` whenever `nv > 1.0e-8f`. At any partial Hann-window edge (first frame of a newly cleared crossfade pipe or gap edge), `w` is tiny (`~1e-3`), so `nv = w² ≈ 1e-6 > 1e-8`, causing `acc / nv = td / w` to amplify edge samples by **100×–2000×** (`181.4`!).
       3. When unvoiced (`period <= 0.0`), `psync_geometry()` immediately drops to `PL_PSYNC_FALLBACK_HZ = 200 Hz` (`L = 720`, `Nfft = 1024`), so every brief pause between bass notes thrashes `2048 → 1024` and then slams `1024 → 2048` right in the middle of the next bass attack (smearing/fading the attack and triggering crossfades on every note).
  2. **Pitch Detector (`src/analysis/pl_pitch_detect.c`) spurious `55 Hz → 27.5 Hz` subharmonic drop on decaying bass tails:**
     - On `datasets/Bass D2.wav` (tail at `t = 2.445..2.504 s`, 12 frames) and `datasets/Bass Slow Riff.wav` (`t = 2.60 s`), a quiet/beating 55 Hz signal is falsely halved to `27.5 Hz` because the new `pl_analyse_window()` subharmonic check (`cmM < 0.70 * cm0` with no absolute ceiling on `cmM`) accepts a muddy dip at `2 * tau0` even when no real 27.5 Hz fundamental exists.
- **Mandatory Rules (`AGENTS.md`):**
  - **Measure first, then change (Step 0):** Run the BEFORE baseline diagnostic on `./datasets/` (if present locally) AND synthetic equivalents BEFORE editing any code.
  - **Scope is scope:** Fix ONLY these two bugs (+ regression tests & `docs/STATUS.md`). Do NOT touch PSOLA/WSOLA (planned as a later package), do NOT touch Package C (`pl_lpc.c` clipping/NN wiring, 128-sample PDC latency offset, pre-existing `psync_mod` / `psola_shift` / `psola_mix` failures), and do NOT modify `src/core/pl_params.c` or `docs/PARAMETERS.md`.
  - **NEVER commit, modify, or delete `./datasets/`!** Keep `tmp/` throwaway files uncommitted.
  - **Zero RT violations:** No allocations, locks, logs, or file I/O in audio thread; pure C11 in `src/{core,dsp,analysis,midi}`; no `-march=native` / `-ffast-math`.
  - **Golden & Test integrity:** `ab_null`, `offline_render`, `instance_render` MUST stay bit-identical. Never relax existing test thresholds (`psync` P1–P14, `detection` D1–D7, `deep_pitch` V1/V2/V5, `bass_tracking` BT1–BT8).
  - **No `git push`** without explicit user approval.

---

## Success Criteria

1. **Pitch-Sync FFT (`pl_psync.c`) — Zero Blowups, Clean Crossfades, Snappy Bass Riffs:**
   - Across ALL real recordings in `./datasets/` (`Bass B0`, `Bass E1`, `Bass A1`, `Bass Slow Riff`, `Basse Fast Riff`, `Bass Deep Slap`, `Bass Slide`, `Nicolas Chest Voice`, `Nicolas Vowel A`, `Nicolas Vocal Riff`) rendered at `+12 st` with `PL_VOICE_MOTOR_PSYNC` (`windowMs = 40`):
     - Standalone `pl_psync` output peak stays strictly `< 1.0` (eliminating the `181.4` / `3.37` / `1.77` explosions completely!).
     - Full `PL_Instance` output has **`0` limiter clips** (`peak < 0.95`) on ALL bass & vocal recordings where dry peak `< 0.90`!
     - `Bass Slow Riff` does NOT thrash `2048 → 1024 → 2048` on brief unvoiced gaps between bass notes.
     - `Basse Fast Riff` output periodicity (`voiced %` / `meanConf`) improves dramatically back near dry/vocoder levels (from `59.6 %` → `≥ 80 %`).
   - Reported latency (`pl_psync_nominal_latency`) and all `psync` tests **P1–P14** stay 100 % green (including P3/P10 latency, P12 crossfade click, P13 vibrato hysteresis, P14 bidirectional formant switch).
   - Package A realtime performance preserved (verify 4-voice & 8-voice Pitch-Sync FFT @ Block 128 stays well within 2667 µs budget with 0 misses!).
2. **Pitch Detector (`pl_pitch_detect.c`) — Zero False 27.5 Hz Drops While Keeping 5-String Bass Rock-Solid:**
   - `datasets/Bass D2.wav` and `datasets/Bass Slow Riff.wav`: **0** spurious `27.5 Hz` subharmonic drop frames!
   - `datasets/Bass B0.wav` (30.87 Hz, H2 +5.1 dB > H1), `Bass E1.wav` (41.20 Hz, H2 +5.0 dB > H1), `Bass A1.wav`, `Bass G2.wav`: still **0 octave errors** and steady mean error ≤ ±10 cents!
   - `detection` (D1–D7), `deep_pitch` (V1/V2/V5), and `bass_tracking` (BT1–BT8) ALL PASS!
3. **Automated Regression Coverage (Independent of Private `./datasets/`):**
   - Because `./datasets/` is gitignored and local-only, add deterministic **synthetic** regression tests to `tests/psync_test.c` (or `tests/bass_tracking_test.c`) that reproduce BOTH exact failure modes without external WAV files:
     - **PSYNC low-bass FFT switch (`1024 → 2048` at 30.9 Hz B0 & unvoiced-gap riff):** assert `peak < 1.0`, `maxJump < 0.25`, no `2048 → 1024` thrash during brief unvoiced pause, RT-Guard = 0.
     - **Quiet beating 55 Hz decay tail:** assert 0 false `27.5 Hz` halving frames while synthetic weak-fundamental 30.9 Hz B0 still locks with 0 octave errors.

---

## Step 0 — Baseline Measurement (BEFORE any code changes)

Create a disposable measurement program `tmp/b1_bench.c` (do NOT commit `tmp/`). Build against Release `build-core`:

```sh
cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=OFF
cmake --build build-core --parallel
cc -O3 -std=c11 -Isrc/core -Isrc/dsp -Isrc/analysis -Isrc/midi -Ithird_party/md_malloc -Ithird_party/saf_minimal \
  tmp/b1_bench.c \
  build-core/libpl_instance.a build-core/libpl_engine.a build-core/libpl_midi.a \
  build-core/libpl_analysis.a build-core/libpl_dsp.a build-core/libpl_fft.a \
  build-core/libpl_params.a -lm -o tmp/b1_bench
./tmp/b1_bench
```

Measure and record exact BEFORE numbers for:
1. **R1 (Standalone `PL_Psync` +12 st on `./datasets/`):** `Bass B0`, `Bass E1`, `Bass Slow Riff`, `Basse Fast Riff`, `Bass Deep Slap`, `Nicolas Vowel A (D2 to A4)` → `maxPeak`, `maxJump`, number of `Nfft` switches.
2. **R2 (Full `PL_Instance` `FREE` +12 st PSYNC 40 ms on `./datasets/`):** same 6 files → `peak`, `clips (> 0.95)`, `maxJump`, output `voiced %`, `meanConf`, and 5-ms attack RMS ratio at `t = 0..20 ms` on `Bass E1` & `Bass Deep Slap`.
3. **R3 (Detector on real `./datasets/`):** `Bass B0`, `Bass E1`, `Bass A1`, `Bass D2`, `Bass G2`, `Bass Slow Riff` → steady mean cents error, octave errors, count of `< 30 Hz` false drops on `Bass D2` & `Bass Slow Riff`.
4. **R4 (Performance Guard, Block 128, 48 kHz Stereo, 3 s after 1 s warmup):** Pitch-Sync FFT + Formant Preserve, 4 voices & 8 voices multi-octave glide (same S1/S3 setup as Package A) → mean µs, max µs, misses (ensure `hop <= L / 4` stays well within the 2666.7 µs budget!).

---

## Step 1 — Fix Pitch-Sync FFT OLA/Crossfade Blowup & Unvoiced Thrashing (`src/dsp/pl_psync.c`)

Read `src/dsp/pl_psync.c` completely around `psync_geometry`, `psync_choose_level`, `psync_start_crossfade`, `psync_pipe_out`, and `pl_psync_process` before editing.

### Exact Changes in `src/dsp/pl_psync.c`

1. **Enforce ≥ 4× Hann² Overlap (`hop <= L / 4`):**
   - In `psync_geometry(const PL_Psync* p, int* outL, int* outHop)`:
     - Keep `L = (int)(PL_PSYNC_PERIODS * P + 0.5)` clamped to `[16, min(capSamples, Nfft)]`.
     - Compute `hop = (int)(0.5 * P + 0.5)`, clamped to `p->maxHop` AND **`if (hop > L / 4) hop = L / 4;`** (instead of `L / 2`!). Keep `if (hop < 1) hop = 1;`.
     - **CRITICAL:** Do NOT change `pl_psync_nominal_latency()` or `p->maxHop` / `p->delay` — reported latency (`3009` @ 40 ms / 48 kHz) stays 100 % identical so `P3`, `P10`, and `lpcDelay` stay exact!
     - Why this is safe for CPU: `hop = 0.5 * P` is ONLY greater than `L / 4` when `L` hits the `capSamples` cap (i.e., low bass notes `< 75 Hz` where `L = 1920`, so `hop` goes from `586–782` to `480` = only 100 frames/s instead of 61–82 frames/s — tiny CPU delta compared to 660 Hz high notes which already run at ~1300 frames/s!). Still verify in Step 4 benchmark R4!
2. **Keep `oldPipe` at ≥ 4× Overlap During Crossfades:**
   - Inside `pl_psync_process()`: when `p->xfadeActive` is true and `oldN > 0`:
     - Compute `int runHop = hop;`
     - `int oldMaxHop = oldN / 4; if (oldMaxHop < 1) oldMaxHop = 1;`
     - `if (runHop > oldMaxHop) runHop = oldMaxHop;`
     - Use `runHop` in `if (q->hopCount >= runHop)` (and pass `runHop` as the `hop` argument to BOTH `psync_run_frame` calls while `p->xfadeActive` is true so `omega * hopD` phase advance matches the actual elapsed samples between frames!).
     - **IMPORTANT:** Check `q->hopCount`: when `q->hopCount >= runHop` fires, pass the **actual elapsed samples `q->hopCount`** (not a stale `hop`!) as the `hop` argument to `psync_run_frame()` — wait: check if `q->hopCount` can ever exceed `runHop` when `runHop` suddenly shrinks on a block boundary!
       - **YES!! GREAT CATCH!** Suppose `q->hopCount` was `300` from the previous block (`hop = 480`), and on this block `runHop` drops to `256` (`oldN / 4`): then on sample `s = 0`, `q->hopCount` is `301` (`> 256`)! Passing `actualHop = q->hopCount` to `psync_run_frame()` (clamped `>= 1`) guarantees the phase-vocoder `omega * hopD` advance ALWAYS matches the exact number of samples since the previous frame! (Check `psync_test` P1–P14 to confirm zero regression; when `hop` is constant, `q->hopCount == runHop` identically.)
3. **Regularize `psync_pipe_out()` Denominator (Eliminate +45 dBFS `1/w²` Edge Blowup):**
   - In `psync_pipe_out(const PL_PsyncPipe* pp, int pos)`:
     ```c
     static double psync_pipe_out(const PL_PsyncPipe* pp, int pos)
     {
         const float nv = pp->norm[pos];
         if (nv <= 1.0e-8f)
             return 0.0;
         /* Bei voll ueberlappenden Hann^2-Fenstern (hop <= L/4) ist nv >= 1.0
          * (typisch 1.5). An unvollstaendigen Fensterrand-Positionen (z. B.
          * erster Frame einer frischen Crossfade-Pipeline) begrenzt der Floor
          * 0.25 den Teiler, damit 1/w^2 niemals zu Clipping-Spitzen eskaliert. */
         return (double)pp->acc[pos] / (double)((nv < 0.25f) ? 0.25f : nv);
     }
     ```
   - Also check `psync_start_crossfade()`: when a crossfade starts at `startAbs = q->nIn`, ensure `newPipe` fills coverage over `[xfadeStart .. xfadeStart + xfadeLen]` cleanly. Specifically, trace what `frameStart = q->nIn - Ncur` covers when `Ncur = 2048`, `L = 1920`, `runHop = 256`:
     - At `nIn = T`, `newPipe` has `0` frames yet.
     - Wait: `oi` won't read `T` until `T + delay` (`T + 3009`).
     - As `nIn` advances from `T` to `T + 3009`, frames fire at `T + 256, T + 512, T + 768, T + 1024, T + 1280, T + 1536, T + 1792, T + 2048, T + 2304, ...`.
     - For `oi = T`: `frameStart = nIn - 2048` covers `T` for every frame with `nIn ∈ [T + 128 .. T + 2048]` — that's **7 full overlapping frames** (`norm[T] ≈ 2.8`) by the time `oi` reaches `T`!!
     - The ONLY reason `Bass B0` blew up to `181.4` at `t_out = 0.255 s` (`T - 0.006 s`, BEFORE `xfadeStart`!) was `xfadeOldPipe` (`oldN = 1024`) getting stepped by `hop = 782` (leaving a 62-sample hole and `nv = 2.5e-7` edge)! Fixing `hop <= L / 4` + `runHop <= oldN / 4` + `nv < 0.25f` floor solves BOTH pipes completely!
4. **Hold `lastPeriod` Across Unvoiced Gaps (Stop `2048 ↔ 1024` Thrashing Between Bass Notes):**
   - Add `double lastPeriod;` to `struct PL_Psync` (initialized to `0.0` in `pl_psync_create()` and `pl_psync_reset()`).
   - In `pl_psync_set_period(PL_Psync* p, float periodSamples)`:
     - If `isfinite(periodSamples) && periodSamples > 0.0f`: set `p->period = (double)periodSamples; p->lastPeriod = p->period;`.
     - Else: set `p->period = 0.0;` (preserve `p->lastPeriod`!).
   - In `psync_geometry(const PL_Psync* p, int* outL, int* outHop)`:
     - `const double P = (p->period > 0.0) ? p->period : ((p->lastPeriod > 0.0) ? p->lastPeriod : fallback);`
   - Verify `psync_test.c` P5 (silence on fresh instance: `lastPeriod == 0` → still uses `200 Hz` fallback!) and P1–P14!

### Verification for Step 1
- Build and run `psync`, `bass_tracking`, `poly`, `psola_formant_switch`, `ab_null`.
- Re-run `tmp/b1_bench` R1 & R2 on `./datasets/`: confirm **0 explosions**, **0 clips**, **0 unnecessary `2048 ↔ 1024` thrashes** on `Bass Slow Riff`, and clean `Basse Fast Riff` periodicity!

---

## Step 2 — Fix Spurious 27.5 Hz Subharmonic Halving in Pitch Detector (`src/analysis/pl_pitch_detect.c`)

### Background
In `src/analysis/pl_pitch_detect.c` lines 684–721, the subharmonic verification currently accepts `2 * tau0` or `3 * tau0` whenever `cm0 > 0.025 && minVal < thr && cmM < 0.70 * cm0`.
On real bass decays with sympathetic string resonance (`Bass D2.wav` tail at `2.445..2.504 s`, `Bass Slow Riff.wav` at `2.60 s`), a quiet beating `55 Hz` note has `cm0 ≈ 0.14–0.18` and `cm(2*T) ≈ 0.10–0.12` (`< 0.70 * cm0`), causing a spurious drop to `27.5 Hz` even though no real `27.5 Hz` fundamental exists.

### Exact Change in `src/analysis/pl_pitch_detect.c`
- Inspect `cm0` vs `cmM` on `Bass D2.wav` (`t = 2.445..2.504 s`), `Bass Slow Riff.wav` (`t = 2.60 s`), AND `Bass B0.wav` / `Bass E1.wav` / `Bass A1.wav` (both attack and steady!) BEFORE choosing the exact threshold (measure first!).
- Tighten the subharmonic switch inside `pl_analyse_window()`:
  - Require a genuinely deep, unambiguous fundamental valley at `m * tau0`, not merely a slightly less muddy noise dip:
    - Raise `cm0` entry guard from `0.025` to `0.04` (only intervene when `tau0` is noticeably imperfect, as happens when a real lower fundamental is present).
    - Tighten the relative depth ratio from `0.70` to **`0.55`** (`cmM < 0.55 * cm0`, nearly 2× deeper valley) **AND** add an absolute depth ceiling **`cmM < 0.08`** (a true periodic fundamental at `m * tau0` has low CMNDF, whereas a noisy/beating decay tail at `27.5 Hz` sits around `0.10–0.15`!).
    - (If the measurement on `Bass B0` / `Bass E1` shows a real bass attack needs e.g. `0.60` / `0.09`, pick the cleanest value supported by BOTH real bass recordings AND synthetic `bass_tracking` BT1–BT2, and document the measured `cm0`/`cmM` numbers in your report!)

### Verification for Step 2
- Build and run `detection` (D1–D7), `deep_pitch` (V1/V2/V5), `bass_tracking` (BT1–BT8), `reference*`, `attack`, `midi_out2`.
- Re-run `tmp/b1_bench` R3 on `./datasets/`: confirm **0** `27.5 Hz` drops on `Bass D2` & `Bass Slow Riff`, AND **0 octave errors** on `Bass B0`, `Bass E1`, `Bass A1`, `Bass G2`!

---

## Step 3 — Synthetic Regression Tests (`tests/psync_test.c` & `tests/bass_tracking_test.c`)

Since `./datasets/` is private/gitignored, add self-contained deterministic synthetic regression tests (no WAV file dependencies!) covering both fixes:

1. **In `tests/psync_test.c` (add `P15`):**
   - Feed a 30.9 Hz (B0) harmonic bass tone through `pl_psync` (`windowMs = 40`, `factor = 2.0`), starting with unvoiced `period = 0` for 100 ms, then switching to `period = 48000 / 30.9` (forcing the exact `1024 → 2048` transition with `P = 1553`!), then a 150 ms unvoiced pause (`period = 0`), then another B0 note.
   - Assert:
     - `all_finite` is true, `maxPeak < 1.0f` (previously `181.4f`!), `maxJump < 0.25f`.
     - During the unvoiced pause after B0, `pl_psync_fft_size(p)` remains `2048` (holds `lastPeriod`, no thrash back to `1024`).
     - RT-Guard = 0 violations.
2. **In `tests/bass_tracking_test.c` (extend `BT1` or add `BT9`):**
   - Feed a quiet decaying `55 Hz` tone with slight `27.5 Hz` beating / low-level sympathetic modulation (reproducing the `Bass D2` tail / `Bass Slow Riff` `2.60 s` condition): assert **0** frames below `40 Hz` (no false halving to `27.5 Hz`), while weak-fundamental `30.87 Hz` B0 (with H2 +6 dB > H1) still locks with 0 octave errors.

---

## Step 4 — Post-Change Benchmark, Full QA, Sanitizers, `docs/STATUS.md` & Commits

1. **Re-run `tmp/b1_bench`** (R1–R4) and record exact BEFORE vs AFTER numbers (including the Package A S1/S3 realtime performance guard R4!).
2. **Full Test & Build Verification:**
   - `make test`, `make testnn`, core-only `PL_WITH_JUCE=OFF` (`ctest -L core`), `make`, `make buildnn`.
   - Confirm ZERO new failures (only the 3 known pre-existing Package C tests `psync_mod`, `psola_shift`, `psola_mix`).
   - Confirm `ab_null`, `offline_render`, `instance_render` remain 100 % bit-identical.
   - **ASan/UBSan** (`Debug -O1`) on `psync`, `bass_tracking`, `detection`, `deep_pitch`, `poly`, `reference`.
   - **TSan** (`PL_RACE_STRESS=1`) on `bass_tracking`, `psync`, `detection`, `poly`.
3. **Update `docs/STATUS.md`:** Append a concise Package B.1 subsection directly under Package B with the real-audio BEFORE vs AFTER table (R1–R4) and QA summary.
4. **Clean up & Commit:**
   - Delete temporary build directories (`build-core`, `build-asan`, `build-tsan`, etc.); **NEVER touch `./datasets/`**; NEVER commit `tmp/*` or `build*`.
   - Create clean local commits on `feat/package-b-bass-tracking` (keeping `.gitignore` clean — note `.gitignore` already has `datasets/` staged/unstaged, commit it cleanly if not yet committed).
   - **NEVER run `git push`.**
   - Summarize results in **German** (`AGENTS.md` style: effect first, concise BEFORE vs AFTER table, commit hashes, ending with **„Was heißt das für dich?“**).

---

## Notes for Execution Agent (Hydrogen)

- Read `AGENTS.md` and this plan completely before editing code.
- `./datasets/` contains the user's real 48 kHz mono float WAV recordings — use them read-only in `tmp/b1_bench.c` for Step 0 & Step 4 measurements, and **never modify, move, delete, or commit anything inside `./datasets/`**.
- Never relax existing test thresholds; fix the DSP math cleanly.
- Remember: `git` write operations may require sandbox bypass if `.git/` is read-only; keep build/test commands sandboxed.
