# Plan WP-115: Hard-Attack Voiced/Bypass Polish, Deep-Downpitch WSOLA & Adaptive Formant-Spread Smoothing

**Branch:** `feat/wp115-hard-attacks-deep-downpitch` (branch off `main` at `85283b3`)
**Dependencies:** `main` (post-`WP-114d`, 95 host parameters)
**Host Parameters:** **0 new parameters** (`95` unchanged; `src/core/pl_params.{h,c}`, `docs/PARAMETERS.md`, and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Extra CPU:** **~0 %** (`pl_pitch_detect`: 4 scalar flops/sample for the full-rate sibilant feature accumulators; `pl_wsola`: for `factor < 0.40`, smaller synthesis hops run at the same ~100 frames/s real-time rate as `factor = 1.0`, while `factor >= 0.40` stays on the fast path; `pl_lpc`: 16-tap L1 norm inside `lpc_spec_warp` only when `Formant Spread > 0`).
**Audio & Golden Baselines:** `ab_null`, `offline_render.txt`, `instance_render.txt`, `latency_matrix.txt`, and `params_golden.txt` MUST remain **100 % bit-identical** (`git diff -- tests/baseline/` MUST be empty!).

### Strict Rules (`AGENTS.md` / `OPEN_TOPICS.md`)
- **Do NOT touch:** `datasets/`, `third_party/`, `build-dg/`, `hosts/`, `src/core/*`, `src/dsp/sparta_pitch_shift.{h,c}`, `tests/baseline/*`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
- **Allowed production files (exactly 4):**
  - `src/analysis/pl_pitch_detect.c`
  - `src/dsp/pl_transient_bypass.c`
  - `src/dsp/pl_wsola.c`
  - `src/dsp/pl_lpc.c`
- **Allowed test files:**
  - New: `tests/hard_attack_deep_pitch_test.c` (self-contained synthetic tests, NO `datasets/` dependency!)
  - Edit: `tests/CMakeLists.txt` (register `pl_hard_attack_deep_pitch_test` with `pl_add_rt_guard` and `add_test(NAME hard_attack_deep_pitch ...)`)
- **No `-march=native`, no `-ffast-math`, no `git push`, no merge to `main`.**
- **Pure C11 in `src/analysis/` and `src/dsp/`:** zero C++ / DPF / ImGui headers, zero allocations/locks/logs/file-IO in the audio thread, denormal/NaN safe.
- **ZERO existing test thresholds may be relaxed.**
- **Do NOT commit anything from `tmp/`.**

---

## 0. Phase-0 Empirical Reproduction & Prototype Validation (`tmp/wp115_proto/`)

Real-world testing on a loud, high belted vocal recording with hard glottal attacks and German sibilants (`datasets/Nicolas Vocal Loud German Riff.wav`, 48 kHz, 6.63 s, peak −2.82 dBFS, RMS −16.74 dBFS, melody D4–G4 / 294–384 Hz) through `MIDI Chord` (D Major: D3/F#3/A3) + `Gospel SATB` (Bass D2, Baritone A2, Alto A3, Soprano F#4) reproduced severe choppiness ("abgehakt") and envelope dropouts on all time-domain engines (`WSOLA`, `PSOLA`, `Pitch-Sync FFT`) while `Phase Vocoder` remained hole-free (`0` holes).

Offline analysis isolated **four interacting root causes**:

### Root Cause A1 — Slow cold-attack lock, octave-up error, and 80–117 ms sibilant hangover (`src/analysis/pl_pitch_detect.c`)
1. On hard, fast-scooping cold vocal attacks (`0.15–0.26 s`, `2.64–2.77 s`), the 42.7 ms YIN window (`d->win = 512` @ 12 kHz) spans the attack + pitch glide and drops below the `0.70` confidence gate (`cS = 0.34..0.66`). The existing 16 ms ultra-short window (`d->winUltra = 192`) was locked out on cold starts because its guard required `d->prevVoiced && d->stableValid` (or `lo >= 140 Hz`). Result: **110 ms** of loud singing (`-12.6 dBFS`) stayed `voiced = 0` (all 4 choir voices stuck at unison `1.00`, +6 dB loud, then slamming 2 octaves apart).
2. At `2.77 s`, the 42.7 ms window cold-locked onto the **octave above** (`586–599 Hz`, `cS = 0.74`) instead of the true `~293–305 Hz` fundamental (where `winUltra` already reported `292.7 Hz`, `cU = 0.96`), causing a 50 ms octave-high burst followed by a hard octave drop.
3. On true German sibilants (`2.83–2.92 s`, `3.14–3.29 s`, `hfRatio = 0.90..0.96`, `lfRatio = 0.13..0.33`, `zcr = 0.28..0.39`), the 5 kHz decimation anti-aliasing filter suppresses the sibilant while the previous loud vowel lingers in the 42.7/85.3 ms decimated ring — keeping `voiced = 1` for **80–117 ms into pure unvoiced sibilant noise**.

### Root Cause A2 — Quiet-noise Cue-A chatter between phrases (`src/dsp/pl_transient_bypass.c`)
- `Cue A` uses a fixed floor `fullRms > 0.002f` (−54 dBFS) with no relative floor. At `2.94–3.01 s`, −50 dBFS breath/room noise specks (`0.003` RMS) between a sibilant and the next vowel toggled `tbEnv` `0 → 1 → 0` three times in 70 ms, bleeding into the next vowel onset after the motor-delay ring.
- **Important constraint (verified in Phase 0):** Do **NOT** tighten `Cue B` (`hfRatio > 0.45f`, `lfRatio < PL_TB_LF_GUARD_CUES = 0.65f`, `PL_TB_LF_CANCEL_HLD = 0.80f`) — tighter `Cue B` rules cause `S5-Pres-Att` ("Hi") in `staccato_dynamics` to clip (`pk = 0.966`) or shift `S3b` impulse alignment.

### Root Cause B1 — 50 ms WSOLA grain stretching at deep down-pitch (`factor < 0.40`, `src/dsp/pl_wsola.c`)
- In `Gospel SATB` on high singing (`F#4 = 372 Hz`), Bass (`D2 = 73.4 Hz`) runs at `factor ≈ 0.20` (−28 st) and Baritone (`A2 = 110 Hz`) at `factor ≈ 0.30` (−21 st).
- With fixed `hopLen = 480` (10 ms) and `winLen = 960` (20 ms), one WSOLA grain played at `factor = 0.20` lasts `480 / 0.20 = 2400` output samples = **50 ms** (with a +40 ms sawtooth latency drift!). Whenever a hard attack follows a brief dip (`0.97 s`, `3.00 s`, `3.65 s`, `4.03 s`, `4.42 s`, `4.91 s`), the Bass voice stays stuck in the quiet dip for up to 50 ms (**−11 to −23 dB holes**; `22` holes in `SOLO BASS CepLPC` and `31` holes even in `SOLO BASS FmtOff`, vs. `0` in PSOLA and PV!). The resulting delay drift against fixed LPC `delay = 1272` also drives `lpcBurstGain` down to `0.020` (−34 dB).

### Root Cause B2 — Fixed 25 ms `lpc_spec_warp` EMA causes 50 ms post-sibilant vowel holes (`src/dsp/pl_lpc.c`)
- Under `Formant Spread > 0` (e.g., `5.5 %` in `Gospel Loose`), `lpc_spec_warp()` smooths all 64 warped reflection coefficients with a fixed **25 ms EMA** (`WP-99e`). Right after a sibilant (`3.14–3.29 s`), `kWarpCur[]` holds the high-pass sibilant filter for ~50 ms into the next loud vowel (`3.31–3.35 s`), producing **−12 to −14 dB holes** across `WSOLA`, `PSOLA`, and `Pitch-Sync FFT` (turning `Formant Spread` off immediately eliminated those holes on `PSOLA`).

### Phase-0 Prototype Results (`tmp/wp115_proto/`, v5 — 14/14 existing core/golden tests PASS)

| Scenario (`Nicolas Vocal Loud German Riff.wav`, `MIDI Chord` D Maj · `Gospel SATB`) | **`main` (Before)** | **`WP-115` Proto (After)** |
|---|---|---|
| `YIN` / `YIN Fast` octave jumps (`2.77 s`) | `1` (`586–599 Hz`) | **`0` / `0`** (`288 Hz` clean lock) |
| `YIN` cold lock on first attack (`0.14 s`) | `110 ms` (`0.259 s`) | **`~45 ms`** (`0.189–0.195 s`) |
| `YIN` sibilant unvoiced drop (`2.83 s` / `3.14 s`) | `80–117 ms` late | **`8–15 ms`** |
| `WSOLA CepLPC` (`1/N`, NoHum) | `0` holes, `3` chop, `std = 1.95 dB`, `pk = 0.601` | **`0` holes, `0` chop, `std = 1.69 dB`, `pk = 0.541`** |
| `WSOLA CepLPC` (`Auto AGC`, NoHum) | `1` hole, `3` chop, `std = 1.90 dB` | **`0` holes, `0` chop, `std = 1.65 dB`** |
| `WSOLA CepLPC` (`Auto AGC + Gospel Loose`) | `11` holes, `4` chop, `std = 2.48 dB`, `d1 = 0.529` | **`3` holes (−73 %), `3` chop, `std = 2.09 dB`, `d1 = 0.449`** |
| `SOLO BASS (WSOLA CepLPC)` (`factor ≈ 0.20`) | `22` holes, `7` chop, `std = 3.76 dB` | **`2` holes (−91 %), `3` chop, `std = 1.92 dB`** |
| `SOLO BARI (WSOLA CepLPC)` (`factor ≈ 0.30`) | `16` holes, `13` chop, `std = 3.37 dB`, `pk = 0.966` | **`6` holes (−63 %), `6` chop, `std = 2.34 dB`, `pk = 0.857`** |
| `PSOLA CepLPC` (`Auto AGC + Gospel Loose`) | `6` holes, `1` chop, `std = 2.39 dB`, `burst = 0.223` | **`2` holes (−67 %), `0` chop, `std = 1.92 dB`, `burst = 0.380`** |
| `PSync CepLPC` (`Auto AGC + Gospel Loose`) | `8` holes, `1` chop, `std = 2.60 dB` | **`3` holes (−63 %), `0` chop, `std = 2.08 dB`** |
| **Regression `Nicolas Vocal Glide up.wav` (WP-99e)** | `pk = 0.449`, `>=0.5: 0`, `minBurst = 0.873` | **`pk = 0.439`, `>=0.5: 0`, `minBurst = 0.967`** |
| **14 Core/Golden tests (`instance_render`, `offline_render`, `staccato_dynamics`, `unison_bypass_phase`, `wsola`, `pitch_octave_stability`, `lpc_speech_formant`, etc.)** | `14/14 PASS` | **`14/14 PASS` (zero threshold changes)** |

---

## 1. Exact Implementation Specification

### 1.1 Paket A1 — Cold-Attack Ultra-Short Rescue, Octave-Up Guard & Fast Sibilant Cutoff (`src/analysis/pl_pitch_detect.c`)

1. **Add full-rate sibilant feature fields to `struct PL_PitchDetector`** (right after `int unvoicedRun;`):
   ```c
   /* WP-115: lightweight full-rate sibilant/fricative guard (4 flops/sample). */
   float  sibHpB0, sibHpA1, sibHpX1, sibHpY1;
   float  sibLpA, sibLpY1, sibPrevX;
   double sibSumFull, sibSumHf, sibSumLf;
   int    sibCross, sibCount;
   float  sibHfRatio, sibLfRatio, sibZcr;
   int    sibValid;
   ```
2. **Add a tiny helper `pl_pitch_update_sib_filters(PL_PitchDetector* d)`** and call it from `pl_pitch_detect_create()` (after `d->fs = 48000.0`) and `pl_pitch_detect_prepare()` (after `d->fs` is set, before `pl_pitch_detect_reset(d)`):
   ```c
   static void pl_pitch_update_sib_filters(PL_PitchDetector* d)
   {
       const double sr = (d->fs > 0.0) ? d->fs : 48000.0;
       const double kHp = tan(M_PI * 2200.0 / sr);
       d->sibHpB0 = (float)(1.0 / (1.0 + kHp));
       d->sibHpA1 = (float)((1.0 - kHp) / (1.0 + kHp));
       d->sibLpA  = (float)(1.0 - exp(-2.0 * M_PI * 850.0 / sr));
   }
   ```
3. **Reset the sibilant state in `pl_pitch_detect_reset()`:**
   ```c
   d->sibHpX1 = 0.0f; d->sibHpY1 = 0.0f; d->sibLpY1 = 0.0f; d->sibPrevX = 0.0f;
   d->sibSumFull = 0.0; d->sibSumHf = 0.0; d->sibSumLf = 0.0;
   d->sibCross = 0; d->sibCount = 0;
   d->sibHfRatio = 0.0f; d->sibLfRatio = 1.0f; d->sibZcr = 0.0f; d->sibValid = 0;
   ```
4. **Accumulate features per full-rate sample in `pl_pitch_detect_process()`** (right after `y = pl_fir_step(d, x);`):
   ```c
   {
       const float yhSib = d->sibHpB0 * (x - d->sibHpX1) + d->sibHpA1 * d->sibHpY1;
       d->sibHpX1 = x;
       d->sibHpY1 = (fabsf(yhSib) < 1.0e-20f) ? 0.0f : yhSib;
       d->sibLpY1 += d->sibLpA * (x - d->sibLpY1);
       if (fabsf(d->sibLpY1) < 1.0e-20f)
           d->sibLpY1 = 0.0f;
       d->sibSumFull += (double)x * (double)x;
       d->sibSumHf   += (double)d->sibHpY1 * (double)d->sibHpY1;
       d->sibSumLf   += (double)d->sibLpY1 * (double)d->sibLpY1;
       if ((x >= 0.0f) != (d->sibPrevX >= 0.0f))
           d->sibCross++;
       d->sibPrevX = x;
       d->sibCount++;
   }
   ```
   And latch/reset them right before `pl_analyse_frame(d);` (inside `if (d->decCount >= (long long)d->bufLen && (d->decCount - d->lastAnalysis) >= (long long)d->hop)`):
   ```c
   if (d->sibCount > 0) {
       const double fullR = sqrt(d->sibSumFull / (double)d->sibCount);
       d->sibHfRatio = (float)(sqrt(d->sibSumHf / (double)d->sibCount) / (fullR + 1.0e-9));
       d->sibLfRatio = (float)(sqrt(d->sibSumLf / (double)d->sibCount) / (fullR + 1.0e-9));
       d->sibZcr     = (float)d->sibCross / (float)d->sibCount;
       d->sibValid   = (fullR > 0.002);
       d->sibSumFull = 0.0;
       d->sibSumHf   = 0.0;
       d->sibSumLf   = 0.0;
       d->sibCross   = 0;
       d->sibCount   = 0;
   }
   ```
5. **Cold-attack ultra-short rescue & cold octave-up cross-check in `pl_analyse_frame()`** (in the `YIN` / `YIN_FAST` ultra-short block around line 1770):
   - Add two guards alongside `uncleanOctJump`:
     ```c
     const int coldHighCheck = !isBass && shortOK && !d->prevVoiced
                            && cS < 0.85 && f0S > 400.0
                            && rmsShort >= 4.0 * rmsGate && rmsShort >= 0.04;
     const int coldAttackRescue = !isBass && !shortOK && !d->prevVoiced
                               && rmsShort >= 4.0 * rmsGate && rmsShort >= 0.08;
     ```
   - Enter the `winUltra` block when `(!shortOK || uncleanOctJump || coldHighCheck) && rmsShort >= 2.0 * rmsGate && ((d->prevVoiced && d->stableValid && d->stableF0 >= 140.0) || lo >= 140.0 || coldAttackRescue || coldHighCheck)`.
   - Compute `gateEff`:
     ```c
     const double coldGate = (gateVal > 0.85) ? gateVal : 0.85;
     const double gateEff = coldAttackRescue ? coldGate
         : (contLoud
             ? ((gateVal > 0.12) ? (gateVal - 0.12) : 0.0)
             : gateVal);
     ```
   - Accept `f0U` when:
     ```c
     if (!shortOK
         || (uncleanOctJump
             && fabs(12.0 * pl_log2(f0U / d->stableF0)) < 4.5
             && cU > cS + 0.03)
         || (coldHighCheck
             && fabs(12.0 * pl_log2(f0S / f0U) - 12.0) < 2.5
             && cU > cS + 0.08))
     ```
   - **Why `rmsShort >= 0.08` and `coldGate >= 0.85`:** Keeps `S2b-NoFadeInDip` (gentle synthetic fade-in) and quiet inter-word dips completely unaffected while locking loud hard belted attacks (`0.18..0.32` RMS) ~65 ms faster with 0 octave errors.
6. **Fast unvoiced sibilant cutoff in `pl_analyse_frame()`** (right at the end of the `if` block before `d->last.confidence = (float)confidence;`, after fry rescue):
   ```c
   /* WP-115: Fast unvoiced sibilant cutoff. If the newest full-rate hop is
    * overwhelmingly high-frequency unvoiced fricative noise, drop voiced
    * immediately instead of waiting 80-117 ms for the stale vowel to scroll
    * out of the decimated window. Thresholds (0.88 / 0.38 / 0.30) stay
    * strictly above narrowband 5-kHz UB1 test noise (zcr ~ 0.264) and well
    * above bright sung vowels (hfR <= 0.78, zcr <= 0.17); disabled for Bass
    * profile and whistle range (hi > PL_F_MAX_HZ). */
   if (voiced && !isBass && hi <= PL_F_MAX_HZ && d->sibValid) {
       const float srScale = 48000.0f
                           / (float)((d->fs > 0.0) ? d->fs : 48000.0);
       if (d->sibHfRatio > 0.88f && d->sibLfRatio < 0.38f
           && d->sibZcr > 0.30f * srScale) {
           voiced = 0;
           confidence = 0.0;
       }
   }
   ```

---

### 1.2 Paket A2 — Quiet-Noise Anti-Chatter Floor for Cue A (`src/dsp/pl_transient_bypass.c`)

In `pl_transient_bypass_push()` (lines ~225–230):
- Change ONLY the `Cue A` level floor from `fullRms > 0.002f` to:
  ```c
  cueA = (fullRms > 0.005f)
      && (fullRms > 0.04f * tb->slowRms)
      && (hfRatio > 0.65f)
      && (zcr > 0.14f * srScale)
      && (lfRatio < PL_TB_LF_GUARD_CUES
          || (hfRatio > 0.85f && zcr > 0.24f * srScale))
      && (!detVoiced || (hfRatio > 0.80f && zcr > 0.22f * srScale));
  ```
- **Do NOT alter `Cue B`**, `PL_TB_LF_GUARD_CUES` (`0.65f`), `PL_TB_LF_CANCEL_HLD` (`0.80f`), or `hold/cooldown/attack/release` constants — all `staccato_dynamics` (`S2a`, `S3a`, `S3b`, `S5-Pres-Att`), `lpc_attack_sweep`, `lpc_speech_formant`, and `unison_bypass_phase` (`UB1..UB5`) contracts remain intact.

---

### 1.3 Paket B1 — Adaptive Deep-Downpitch Synthesis Hop & Window in WSOLA (`src/dsp/pl_wsola.c`)

Keep `pl_wsola_nominal_latency()`, `pl_wsola_effective_delay()`, and all paths with `factor >= 0.40` (≥ −15.9 st, including all `S1..S9`, `UB1..UB5`, `WP-111`, and `WP-99e` tests) **100 % bit-identical**!

1. **Struct fields in `struct PL_WsolaVoice`:**
   - Add:
     ```c
     float*    tsmWsum;         /* WP-115: OLA window sum ring [tsmRingLen] */
     long long tsmClearPos;     /* next ring position to zero-clear ahead   */
     long long firstFullTsmPos; /* first TSM index with overlapping grains  */
     int       lastHopLen;      /* hop length used by previous grain        */
     ```
   - Allocate `v->tsmWsum = (float*)calloc((size_t)v->tsmRingLen, sizeof(float));` in `wsola_alloc()` (check NULL alongside `v->win` / `v->refRing`) and free it in `wsola_free_buffers()`.
   - In `pl_wsola_voice_reset()`: zero `v->tsmWsum`, set `v->tsmClearPos = 0`, `v->firstFullTsmPos = 0`, `v->lastHopLen = v->hopLen`.
   - In `pl_wsola_voice_copy_phase_from()` (WP-112 unison phase resync!): also `memcpy` `v->tsmWsum` from `ref->tsmWsum` and copy `tsmClearPos`, `firstFullTsmPos`, `lastHopLen`.
2. **Update `wsola_find_best_start(const PL_WsolaVoice* v, long long nom, int useRef, int hTpl, int lCur)`:**
   - Use `const int H = hTpl;`, `const int L = lCur;`, and `const long long nat = v->prevGrainStart + (long long)v->lastHopLen;` so the NCC template matches the actual overlap stride of the previous grain.
   - When `factor >= 0.40`, `hTpl == v->hopLen`, `lCur == v->winLen`, and `v->lastHopLen == v->hopLen` — exact same search as `main`.
3. **Update `wsola_produce_frame(PL_WsolaVoice* v, int useRef)`:**
   - Compute adaptive `hCur` and `lCur`:
     ```c
     const int Hnom = v->hopLen;
     const int Lnom = v->winLen;
     int hCur = Hnom;
     int lCur = Lnom;
     int hTpl;

     /* WP-115: Adaptive synthesis hop & grain length for deep down-pitch
      * (factor < 0.40, > 15.9 st down, e.g. Gospel SATB Bass/Baritone at
      * 0.20..0.36). Keeps all >= -15 st paths 100 % bit-identical to main,
      * and ramps smoothly over [0.40 -> 0.28] to H_s = Hnom * factor so
      * the output grain hop stays ~10-12.5 ms instead of stretching to 50 ms. */
     if (v->factorCur < 0.40) {
         int hMin = (int)(0.0025 * v->sampleRate + 0.5); /* 2.5 ms -> L_min = 5 ms */
         double t = (0.40 - v->factorCur) / (0.40 - 0.28);
         double hTarget;
         if (t > 1.0) t = 1.0;
         if (hMin < 32) hMin = 32;
         if (hMin > Hnom) hMin = Hnom;
         hTarget = (double)Hnom * (1.0 - t + t * v->factorCur);
         hCur = (int)lround(hTarget);
         hCur = wsola_clamp_int(hCur, hMin, Hnom);
         lCur = 2 * hCur;
         if (lCur > Lnom) lCur = Lnom;
     }
     hTpl = (hCur < v->lastHopLen) ? hCur : v->lastHopLen;
     if (hTpl < 32) hTpl = 32;
     ```
   - **Center-aligned analysis target:** Keep the grain **center** aligned with `nominalLatency` across all `hCur` (strictly causal because `Hnom - hCur + lCur = Hnom + hCur <= Lnom`):
     ```c
     targetAna = (double)(v->inWritePos - 1 - (long long)v->nominalLatency
                          + (long long)(Hnom - hCur))
               + ((double)v->tsmWritePos - v->tsmReadPos) / v->factorCur;
     nom = llround(targetAna);
     bestStart = wsola_find_best_start(v, nom, useRef, hTpl, lCur);
     ```
   - On the very first grain (`if (v->tsmWritePos == 0)`), record `v->firstFullTsmPos = (long long)hCur;` (preserves the exact cold-start fade-in without dividing by near-zero `win[0]`).
   - Clear `[v->tsmClearPos .. v->tsmWritePos + lCur - 1]` in `tsmRing[ch]` and `tsmWsum`, advance `v->tsmClearPos = clearEnd`, and overlap-add `w * inRing[ch]` into `tsmRing[ch]` and `w` into `tsmWsum` (using precomputed `v->win[k]` whenever `lCur == Lnom`, and `0.5f * (1.0f - (float)cos(2.0 * PL_WSOLA_PI * (double)k / (double)lCur))` when `lCur < Lnom`).
   - Advance `v->prevGrainStart = bestStart; v->lastHopLen = hCur; v->tsmWritePos += (long long)hCur;`.
4. **Normalize Catmull-Rom taps in `pl_wsola_voice_process_with_ref()`:**
   - For each of `p0 = idx - 1`, `p1 = idx`, `p2 = idx + 1`, `p3 = idx + 2`:
     ```c
     const float w = wsum[p & mask];
     const double y = (p >= v->firstFullTsmPos && w > 1.0e-3f
                       && fabsf(w - 1.0f) > 1.0e-6f)
         ? ((double)tsmR[p & mask] / (double)w)
         : (double)tsmR[p & mask];
     ```
   - When `factorCur >= 0.40` (constant `lCur == Lnom`, `hCur == Hnom`), `w == 1.0f` identically, so zero divisions execute and output stays bit-identical!

---

### 1.4 Paket B2 — Error-Driven Adaptive `lpc_spec_warp` Smoothing for Cepstrum LPC (`src/dsp/pl_lpc.c`)

Inside `lpc_spec_warp()` (around line 2675), replace the fixed `0.025` s EMA time constant with an error-driven adaptive `tau` **strictly when `l->cepstrumEnabled && l->kWarpValid`**:
```c
/* WP-99e + WP-115: Keep 25 ms EMA on steady vowels and smooth glides
 * (preserving WP-99e zero-spike stability on Nicolas Vocal Glide up.wav),
 * while accelerating smoothly down to 3 ms on large spectral jumps
 * (e.g. sibilant -> vowel) in Cepstrum LPC so a sibilant high-pass filter
 * cannot linger 50 ms into the next vowel. Classic LPC stays bit-identical. */
{
    double tau = 0.025;
    if (l->cepstrumEnabled && l->kWarpValid) {
        const int mN = (order < 16) ? order : 16;
        double sumDiff = 0.0;
        for (i = 1; i <= mN; ++i)
            sumDiff += fabs(kNew[i] - l->kWarpCur[i]);
        {
            const double meanDiff = (mN > 0) ? (sumDiff / (double)mN) : 0.0;
            if (meanDiff > 0.04) {
                double frac = (meanDiff - 0.04) / 0.12;
                if (frac > 1.0) frac = 1.0;
                tau = 0.025 + (0.003 - 0.025) * frac;
            }
        }
    }
    alpha = (l->sampleRate > 0.0 && nSamples > 0)
                ? 1.0 - exp(-(double)nSamples / (tau * l->sampleRate))
                : 1.0;
}
```
- **Bit-identity guarantee:** Classic LPC (`cepstrumEnabled == 0`) and `Formant Spread == 0 %` (`lpc_spec_warp` not called) are **100 % bit-identical** to `main`.

---

## 2. New Unit Test Suite (`tests/hard_attack_deep_pitch_test.c`)

Create a self-contained, deterministic C11 test target (`pl_hard_attack_deep_pitch_test`, registered in `tests/CMakeLists.txt` with `pl_add_rt_guard` and `add_test(NAME hard_attack_deep_pitch ...)` — NO `datasets/` dependency!):

1. **`HA1` — Cold-attack rapid pitch-scoop lock & no octave-up glitch (`PL_PitchDetector`):**
   - Synthesize 0.30 s silence + 0.25 s loud rapid upward vocal scoop (`255 Hz → 365 Hz` over 100 ms, harmonic spectrum with strong 2nd harmonic, `RMS ≈ 0.20`, followed by steady `365 Hz` vowel).
   - Run `YIN` (`PL_DETECT_ALGO_YIN`) and `YIN Fast` (`PL_DETECT_ALGO_YIN_FAST`):
     - Assert first `voiced == 1` locks within **`<= 65 ms`** of scoop onset (before WP-115: > 95 ms).
     - Assert **0 octave-up jumps** (`f0 < 450 Hz` on every voiced frame; no spurious `~580–600 Hz` lock!).
2. **`HA2` — Fast sibilant unvoiced drop (`PL_PitchDetector`):**
   - Synthesize 0.30 s loud vowel (`340 Hz`, `RMS ≈ 0.18`) immediately followed by 0.20 s unvoiced high-frequency sibilant (`3.5–10 kHz` noise, `hfRatio > 0.92`, `zcr > 0.32`, `RMS ≈ 0.08`).
   - Assert `YIN` drops `voiced` from `1 → 0` within **`<= 25 ms`** of the vowel→sibilant boundary (before WP-115: 80–117 ms!).
   - Also assert a bright high voiced vowel (`372 Hz` with strong upper harmonics, `hfRatio ≈ 0.75`, `zcr ≈ 0.15`) stays **`voiced == 1`** continuously (0 false drops).
3. **`HA3` — Cue-A quiet-noise anti-chatter (`PL_TransientBypass`):**
   - Feed 0.25 s loud vowel (`RMS ≈ 0.18`) → 0.08 s −50 dBFS HF breath noise (`RMS = 0.003`, `hfRatio > 0.90`, `zcr > 0.30`) → 0.25 s loud vowel (`RMS ≈ 0.18`).
   - Assert `tbEnv` stays `0.0` (0 false triggers) during the −50 dBFS noise gap, while a real sibilant burst (`RMS = 0.06`, `hfRatio > 0.90`, `zcr > 0.30`) still reaches `tbEnv > 0.90`.
4. **`HA4` — Deep-downpitch WSOLA attack responsiveness (`factor = 0.20`, −28 st):**
   - Feed silence → short quiet dip (`0.015` RMS, 25 ms) → hard loud `370 Hz` vowel onset (`0.20` RMS, 250 ms) through `PL_WsolaVoice` at `factor = 0.20` (and also verify glide `0.20 → 0.60 → 0.20` for click-free `tsmWsum` transitions).
   - Assert **0 severe attack holes** (latency-aligned RMS in `[onset+10 ms .. onset+40 ms]` is within **`>= -4.5 dB`** of steady-state `[onset+80 ms .. onset+180 ms]`; before WP-115: −12 to −23 dB hole!).
   - Assert click-free glide transition across the `0.40` ramp boundary (`max |y[n] - y[n-1]| < 0.20`, all finite).
   - Assert exact **bit-identity** / nominal behavior at `factor = 0.50` and `factor = 1.00`.
5. **`HA5` — Post-sibilant vowel responsiveness under `Cepstrum LPC` + `Formant Spread = 5.5 %`:**
   - Run `PL_Instance` (`PSOLA` and `WSOLA`, `MIDI Chord` D Major, `Gospel SATB`, `Cepstrum LPC`, `Formant Spread = 5.5 %`, `Voice Mix = Auto AGC`) on synthetic vowel (`350 Hz`, 0.30 s) → sibilant (`0.15 s`, `4–10 kHz` noise, `RMS = 0.08`) → hard loud vowel (`310 Hz`, `RMS = 0.20`, 0.35 s).
   - Assert latency-aligned post-sibilant vowel onset `[+10 ms .. +50 ms]` has **no deep hole** (`>= -5.0 dB` relative to steady vowel `[+100 ms .. +250 ms]`; before WP-115: −12 to −14 dB hole!).
   - Assert peak `< 0.98`, 0 NaN/Inf.
6. **`HA6` — RT-Guard & determinism (`PL_Instance` with WSOLA + `Gospel SATB` + `Gospel Loose`):**
   - Run under `pl_rt_guard_enter` / `pl_rt_guard_exit`: assert **0 allocations/locks**, **0 NaN/Inf**, and **100 % bit-identical** output across two independent runs.

---

## 3. Verification Gate (Required before handoff)

Run and report ALL of the following on `feat/wp115-hard-attacks-deep-downpitch`:
1. `cmake -S . -B build-core -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON && cmake --build build-core --parallel`
2. `ctest --test-dir build-core -L core --output-on-failure` — **ALL tests green (114/114)**, explicitly confirming `hard_attack_deep_pitch`, `staccato_dynamics`, `unison_bypass_phase`, `wsola`, `package_d`, `lpc_attack_sweep`, `lpc_speech_formant`, `lpc_cepstrum`, `pitch_detectors`, `pitch_octave_stability`, `bass_tracking`, `formant_humanize`, `vocoder_transients`, `instance_render`, `offline_render`, `ab_null`, `latency_matrix`, `params_contract`.
3. `make && make test-dpf` — all 4 DPF artifacts (`CLAP`, `LV2`, `VST3`, `Standalone`) build cleanly with zero warnings in touched files, and `dpf_adapter`, `dpf_presets`, `dpf_viz` pass under ASan/UBSan.
4. `./scripts/ci.sh --fast` (or full `./scripts/ci.sh` if time permits) passes.
5. `git diff -- tests/baseline/` is **completely empty**.
6. `git status` shows ONLY the 4 production C files, `tests/hard_attack_deep_pitch_test.c`, and `tests/CMakeLists.txt` (zero `tmp/` files, zero doc edits).
