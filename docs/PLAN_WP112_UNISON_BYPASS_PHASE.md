# Plan WP-112: Multi-Voice Transient-Bypass Level Coupling & WSOLA Unison Phase Resync

**Branch:** `feat/wp112-unison-bypass-phase` (branch off `main` at `fa88349`)
**Dependencies:** `main` (post-`WP-111`, 84 host parameters)
**Host Parameters:** **0 new parameters** (`84` unchanged; `src/core/pl_params.{h,c}`, `docs/PARAMETERS.md`, and `tests/baseline/params_golden.txt` MUST remain untouched).
**Extra Audio Latency:** **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
**Extra CPU:** **~0 %** (two scalar 1-pole RMS trackers in `poly_mix_sample_agc_swell` when `gsum > 1.01f`; WSOLA resync crossfade runs ONLY during the 10.7 ms re-lock event after drift returns to 0 ct).
**Audio & Golden Baselines:** `ab_null`, `offline_render.txt`, `instance_render.txt`, `latency_matrix.txt`, and `params_golden.txt` MUST remain **100 % bit-identical** (`git diff -- tests/baseline/` MUST be empty!).

### Strict Rules (`AGENTS.md` / `OPEN_TOPICS.md`)
- **Do NOT touch:** `datasets/`, `third_party/`, `build-dg/`, `sparta_pitch_shift.c`, `src/core/pl_params.{h,c}`, `tests/baseline/*`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md`.
- **No `-march=native`, no `-ffast-math`, no `git push`, no merge to `main`.**
- **Pure C11 in `src/dsp/`:** zero C++ / DPF / ImGui headers, zero allocations/locks/logs/file-IO in the audio thread, denormal/NaN safe.
- **ZERO existing test thresholds may be relaxed.**
- **1-voice (`gsum <= 1.01f`) and un-drifted / distinct-pitch paths MUST remain 100 % bit-identical** to `main`.
- **Do NOT commit anything from `tmp/`.**

---

## 0. Phase-0 Empirical Reproduction (`tmp/wp112_phase0/`)

Live testing on 16-voice `Fixed Stack: Unison` (`+9 st`, `Formant = Preserve`, `Cepstrum LPC`) uncovered and Phase-0 measurements confirmed **two concrete multi-voice DSP bugs**:

### Bug 1 — Transient Bypass (`tbR`) jumps `+6.6 .. +16.0 dB` too loud under `1/N` on multi-voice decorrelated engines
Measured on `datasets/speech/Nicolas Speech 2b - Am schwarzen Tisch zischt heißer Fisch...` (`16 voices`, `+9 st`, `Voice Gain = 1/N` vs `1/sqrt(N)` vs `Auto AGC`):

| Setup (16 voices, +9 st, `2b_sch`) | Voiced RMS vs Dry | Sibilant RMS vs Dry | Sibilant Excess vs Dry |
|---|---:|---:|---:|
| *Phase Vocoder 16v `1/N` (no TB, ref)* | `-14.51 dB` | `-13.76 dB` | **`+0.75 dB`** |
| **Multi-Res FFT 16v `1/N`** | `-14.62 dB` | `-0.92 dB` | **`+13.70 dB`** |
| **Pitch-Sync FFT 16v `1/N`** | `-7.49 dB` | `-0.86 dB` | **`+6.64 dB`** |
| **WSOLA 16v `1/N` (`0 %` Humanize)** | `-5.78 dB` | `-0.62 dB` | **`+5.16 dB`** |
| **WSOLA 16v `1/N` (`+15 ms` Timing)** | `-16.84 dB` | `-0.88 dB` | **`+15.96 dB`** |
| **WSOLA 16v `1/N` (`+15 ct` Drift)** | `-14.63 dB` | `-0.88 dB` | **`+13.75 dB`** |

**Root cause (`src/dsp/pl_poly_engine.c:3074-3086`):**
16 phase-decorrelated voices (hop-stagger in Multi-Res, allpass decorrelation, or Humanize Timing/Drift) sum incoherently as `sqrt(16) = 4`; dividing by `1/N = 1/16` puts the voiced wet bus at `-12..-16 dB`. However, `tbR` (unvoiced transient bypass) is blended in **after** `wet[ch] *= norm` at unscaled `0 dB` unity (`wet[ch] = (1 - tbE)*wet[ch] + tbE*tbR`), causing sibilants to jump out by up to `+16 dB`!

### Bug 2 — WSOLA 16-voice Unison stays permanently `-11.63 dB` quieter & comb-filtered after `Pitch Drift` returns to `0.0 ct`
Measured on `3 × Jajajaja.wav` (`WSOLA`, `16v Unison`, `+9 st`, `Humanize = 100 %`, live `pl_instance_set_param(DETUNE)` `0 ct → 15 ct → 0 ct`, no reset):

| Voice Gain Mode | Pass 1 (`0 ct`) | Pass 2 (`15 ct`) | Pass 3 (back to `0 ct`) | Permanent Drop (`P3 − P1`) |
|---|---:|---:|---:|---:|
| **`1/N`** | `-3.02 dB` | `-14.94 dB` | **`-14.64 dB`** | **`-11.63 dB`** |
| **`1/sqrt(N)`** | `+5.10 dB` | `-2.90 dB` | **`-2.60 dB`** | **`-7.70 dB`** |
| **`Auto AGC`** | `+0.21 dB` | `-0.47 dB` | `-0.26 dB` | *(AGC jumps `+8..+11 dB` hotter, amplifying residual noise!)* |

**Root cause (`src/dsp/pl_wsola.c`):**
While `Pitch Drift > 0 ct`, each WSOLA voice advances `tsmReadPos` at a slightly different speed (`factorCur`), drifting hundreds of samples apart. When `Pitch Drift` returns to `0.0 ct`, all 16 voices share the exact same `factorTarget == factorCur` again, so their `tsmReadPos` and `prevGrainStart` stay **permanently frozen** at 16 random static offsets (a static 16-tap comb filter causing `-11.6 dB` loss under `1/N` and forcing `Auto AGC` to boost by `+10 dB`) until the user forces a reset.

---

## 1. Exact Implementation Specification

### 1.1 Fix 1 — Multi-Voice Transient-Bypass Level Coupling (`src/dsp/pl_poly_engine.c`)

Keep `src/dsp/pl_transient_bypass.{h,c}` unchanged. Inside `src/dsp/pl_poly_engine.c`:

1. **Struct fields in `struct PL_PolyEngine`** (next to `tbActive` / AGC fields):
   ```c
   /* WP-112: Multi-Voice-Pegelnachfuehrung fuer den Transienten-Bypass
    * (bei gsum <= 1.01f exakt 1.0 -> 100 % bit-identisch fuer 1-Stimmen-Tests). */
   float  tbDryRmsSq;
   float  tbWetRmsSq;
   float  tbGainCur;
   float  tbRmsCoef;   /* tau = 60 ms (per-sample) */
   float  tbGainCoef;  /* tau = 30 ms (per-sample) */
   int    tbRmsPrimed;
   ```
2. **Initialize in `pl_poly_engine_prepare()` & `pl_poly_engine_reset()`:**
   - In `prepare()`:
     ```c
     eng->tbRmsCoef  = (float)(1.0 - exp(-1.0 / (0.060 * eng->sampleRate)));
     eng->tbGainCoef = (float)(1.0 - exp(-1.0 / (0.030 * eng->sampleRate)));
     ```
   - In `reset()` (and `prepare()`):
     ```c
     eng->tbDryRmsSq  = 0.0f;
     eng->tbWetRmsSq  = 0.0f;
     eng->tbGainCur   = 1.0f;
     eng->tbRmsPrimed = 0;
     ```
3. **Level tracking & scaling in `poly_mix_sample_agc_swell()`** (right after `for (ch = 0; ch < nCh; ch++) wet[ch] *= norm;`):
   - Compute `tbScale = 1.0f;`
   - **Strict 1-voice bit-identity guard:**
     - If `gsum <= 1.01f`: reset `eng->tbGainCur = 1.0f; eng->tbRmsPrimed = 0;` and leave `tbScale = 1.0f` (ZERO change for any single-voice path!).
   - Otherwise (`gsum > 1.01f && !bbActive && eng->motor != PL_VOICE_MOTOR_VOCODER`):
     - Read latency-aligned dry sample `dryD = (eng->mix != NULL) ? pl_mix_last_dry(eng->mix) : dryMono;`
     - Compute `drySq = dryD * dryD;` and post-normalized wet mean square `postWetSq = wetSqLocal * norm * norm;`.
     - Update trackers **ONLY during active voiced / non-TB audio** (`tbE <= 0.05f && drySq > 9.0e-6f && postWetSq > 1.0e-8f && eng->swellPos >= 0.95`):
       ```c
       if (!eng->tbRmsPrimed) {
           eng->tbDryRmsSq  = drySq;
           eng->tbWetRmsSq  = postWetSq;
           eng->tbRmsPrimed = 1;
       } else {
           eng->tbDryRmsSq += eng->tbRmsCoef * (drySq - eng->tbDryRmsSq);
           eng->tbWetRmsSq += eng->tbRmsCoef * (postWetSq - eng->tbWetRmsSq);
       }
       ```
     - Target gain:
       - If `eng->tbRmsPrimed`:
         ```c
         float tgt = sqrtf(eng->tbWetRmsSq / (eng->tbDryRmsSq + 1.0e-12f));
         if (!isfinite(tgt)) tgt = 1.0f;
         if (tgt < 0.125f) tgt = 0.125f; /* -18 dB floor */
         if (tgt > 1.25f)  tgt = 1.25f;  /* +2 dB cap */
         eng->tbGainCur += eng->tbGainCoef * (tgt - eng->tbGainCur);
         if (!isfinite(eng->tbGainCur)) eng->tbGainCur = 1.0f;
         tbScale = eng->tbGainCur;
         ```
       - Else (cold-start before first voiced vowel — e.g. sentence starting with `"Schatten"`):
         ```c
         const int mm = PL_ATOMIC_LOAD_RLX(&eng->mixMode);
         tbScale = (mm == PL_MIX_SUM_1_OVER_N) ? (1.0f / sqrtf(gsum)) : 1.0f;
         if (tbScale < 0.125f) tbScale = 0.125f;
         eng->tbGainCur = tbScale;
         ```
   - Apply at line ~3085:
     ```c
     } else if (tbE > 0.0f && activeVoices > 0) {
         const float tbScaled = tbR * tbScale;
         for (ch = 0; ch < nCh; ch++)
             wet[ch] = (1.0f - tbE) * wet[ch] + tbE * tbScaled;
     }
     ```
   - *(Note: `bbActive` Beatbox Bypass stays untouched at `+0 dB` unity as documented in Paket G/S.3.)*

---

### 1.2 Fix 2 — Click-Free WSOLA Unison Phase Resync (`src/dsp/pl_wsola.{h,c}`, `src/dsp/pl_poly_engine.c`)

**Design goal:** When two or more active WSOLA voices converge back to the **exact same pitch factor** (e.g., `Pitch Drift` turned back to `0.0 ct` in Unison / Fixed Stack), they smoothly crossfade over **4 frames (`512` samples = `10.7 ms @ 48 kHz`)** onto the unison leader's shifted residual and then snap their WSOLA TSM phase state (`tsmRing`, `overlapTail`, `tsmWritePos`, `tsmReadPos`, `prevGrainStart`, `aaZ1/aaZ2`) identically to the leader — **BEFORE** per-voice `Voice Character` and `pl_lpc_synthesize` (so per-voice `Formant Spread` and `Voice Character` remain 100 % preserved!).

1. **Two lightweight helpers in `src/dsp/pl_wsola.{h,c}`:**
   ```c
   /* WP-112: Returns 1 if voice `v` and unison leader `ref` have drifted out of
    * WSOLA TSM phase (> 0.5 samples read-phase offset or different grain start)
    * while sharing the same buffer geometry. Read-only, O(1), audio-thread safe. */
   int pl_wsola_voice_phase_differs(const PL_WsolaVoice* v,
                                    const PL_WsolaVoice* ref);

   /* WP-112: Copies WSOLA TSM phase & AA state from unison leader `ref` into `v`
    * (called at the end of a raised-cosine crossfade when output == leader ->
    * 0-step, click-free re-lock). All buffers preallocated; zero allocs. */
   void pl_wsola_voice_copy_phase_from(PL_WsolaVoice* v,
                                       const PL_WsolaVoice* ref);
   ```
   - **`pl_wsola_voice_phase_differs(v, ref)` implementation:**
     - Return `0` if `v == NULL || ref == NULL || v == ref || !v->prepared || !ref->prepared || v->hopLen != ref->hopLen || v->tsmRingLen != ref->tsmRingLen || v->inWritePos != ref->inWritePos`.
     - Compute each voice's read offset relative to its grain start:
       `double pV = v->tsmReadPos - (double)v->tsmWritePos;`
       `double pR = ref->tsmReadPos - (double)ref->tsmWritePos;`
     - Return `1` if `fabs(pV - pR) > 0.5 || v->prevGrainStart != ref->prevGrainStart`, else `0`.
   - **`pl_wsola_voice_copy_phase_from(v, ref)` implementation:**
     - Validate `v != NULL && ref != NULL && v != ref && v->prepared && ref->prepared && v->nChannels == ref->nChannels && v->tsmRingLen == ref->tsmRingLen && v->hopLen == ref->hopLen`.
     - Copy per-channel `tsmRing[ch]` (`tsmRingLen` floats) and `overlapTail[ch]` (`hopLen` floats).
     - Copy `tsmWritePos`, `tsmReadPos`, `prevGrainStart`, `factorCur`, `aaLastFactor`, `aaB0..aaA2`, `aaZ1`, `aaZ2`, `fresh = ref->fresh`.
     - *(Note: `inRing` and `refRing` already hold identical input samples because both voices receive the exact same shared input/residual frame! Still, copy `inRing[ch]` only if `v->inRingLen == ref->inRingLen`? Better: in `pl_lpc_analyze`, both voices share `lpcShared->aCur` and identical `factorCur` so their residuals are already identical; copying `inRing[ch]` (`8192` floats) is unnecessary, or copying the last `2 * (winLen + wSearch)` samples around `inWritePos` is only ~3500 floats if needed — actually since `inWritePos == ref->inWritePos` and `factorCur == ref->factorCur` for >= 40 ms already, `inRing` already holds identical audio! Copying `tsmRing` + `overlapTail` + scalars is ~4.5 KB = < 1 µs once per resync event!)*

2. **Leader tracking & 4-frame raised-cosine crossfade in `src/dsp/pl_poly_engine.c`:**
   - Add per-voice resync state in `struct PL_PolyEngine` (preallocated fixed arrays of size `PL_MAX_VOICES` = 16, zero allocations):
     ```c
     /* WP-112: WSOLA Unison Phase-Resync (nur aktiv wenn >=2 aktive Stimmen
      * denselben Pitch-Faktor >= 40 ms teilen und auseinander gedriftet sind). */
     int   wsolaMatchFrames[PL_MAX_VOICES];   /* consecutive frames matching leader factor */
     int   wsolaResyncLeader[PL_MAX_VOICES];  /* leader voice index (-1 = idle) */
     int   wsolaResyncPos[PL_MAX_VOICES];     /* sample progress [0..512] */
     float wsolaLeaderBuf[PL_MAX_VOICES][PL_POLY_FRAME_SIZE]; /* leader's post-WSOLA buffer */
     int   wsolaLeaderValid[PL_MAX_VOICES];   /* 1 = wsolaLeaderBuf[v] valid this frame (1=LPC, 2=direct) */
     ```
     - Constant `#define PL_POLY_WSOLA_RESYNC_MATCH_FRAMES ( 15 )` (`15 * 128 / 48000 = 40 ms` settle time — brief vibrato/drift zero-crossings NEVER false-trigger!).
     - Constant `#define PL_POLY_WSOLA_RESYNC_SAMPLES ( 512 )` (`4` frames = `10.7 ms @ 48 kHz`).
     - Zero all arrays in `pl_poly_engine_reset()` / `prepare()`, and clear `wsolaLeaderValid[]` at the start of each frame before the voice loop.
   - Inside the voice loop (`for (v = 0; v < nV; v++)`, ONLY when `eng->motor == PL_VOICE_MOTOR_WSOLA`):
     - **Find unison leader** for voice `v`: scan earlier active voices `u < v` (`pl_voice_pool_voice_needs_process(eng->pool, u) && eng->wsolaLeaderValid[u] != 0`) for the FIRST voice `u` with:
       - `fabsf(eng->frameFactor[v] - eng->frameFactor[u]) < 1.0e-5f` (within `~0.017 cents`), AND
       - same active path (`LPC` vs `Direct`).
     - If no matching leader `u < v` exists:
       - Reset `eng->wsolaMatchFrames[v] = 0; eng->wsolaResyncLeader[v] = -1; eng->wsolaResyncPos[v] = 0;`.
     - If a matching leader `u < v` exists:
       - Check `PL_WsolaVoice* wv = useLpcPath ? vo->wsolaLpc : vo->wsola;` and `PL_WsolaVoice* wr = useLpcPath ? voU->wsolaLpc : voU->wsola;`.
       - If `eng->wsolaResyncLeader[v] != u`:
         - Cancel any stale crossfade if leader changed (`eng->wsolaResyncPos[v] = 0;`).
         - If `pl_wsola_voice_phase_differs(wv, wr)`:
           - Increment `eng->wsolaMatchFrames[v]`.
           - Once `eng->wsolaMatchFrames[v] >= PL_POLY_WSOLA_RESYNC_MATCH_FRAMES`: arm `eng->wsolaResyncLeader[v] = u; eng->wsolaResyncPos[v] = 0;`.
         - Else:
           - `eng->wsolaMatchFrames[v] = 0;` (already locked!).
     - **Apply crossfade right after WSOLA produces its frame** (in `poly_process_voice_lpc_motor` right after `ops->processLpc(...)` on `vo->lpcOut[0]` — BEFORE `pl_voice_char_process` and `pl_lpc_synthesize`! — and similarly after `ops->processDirect(...)` on `eng->voiceFrame[0]` when `Formant = Off`):
       - Save `vo`'s post-WSOLA buffer into `eng->wsolaLeaderBuf[v]` and set `eng->wsolaLeaderValid[v] = (useLpc ? 1 : 2);` so later voices `> v` can use `v` as their leader if `v` is the first voice at its pitch!
       - If `eng->wsolaResyncLeader[v] >= 0` (let `u = eng->wsolaResyncLeader[v]`):
         - For `j = 0..PL_POLY_FRAME_SIZE-1`:
           ```c
           const int rp = eng->wsolaResyncPos[v];
           const float ph = (rp < PL_POLY_WSOLA_RESYNC_SAMPLES)
               ? ((float)rp / (float)PL_POLY_WSOLA_RESYNC_SAMPLES) : 1.0f;
           const float w = 0.5f - 0.5f * cosf(3.14159265358979323846f * ph);
           buf[j] = (1.0f - w) * buf[j] + w * eng->wsolaLeaderBuf[u][j];
           if (eng->wsolaResyncPos[v] < PL_POLY_WSOLA_RESYNC_SAMPLES)
               eng->wsolaResyncPos[v]++;
           ```
         - When `eng->wsolaResyncPos[v] >= PL_POLY_WSOLA_RESYNC_SAMPLES`:
           - Call `pl_wsola_voice_copy_phase_from(wv, wr);`
           - Reset `eng->wsolaResyncLeader[v] = -1; eng->wsolaResyncPos[v] = 0; eng->wsolaMatchFrames[v] = 0;`
   - **Check bit-identity:**
     - Single voice (`v == 0`): no `u < 0` → never runs!
     - Chords / Harmony (different factors): `|f_v - f_u| >= 1e-5` → never runs!
     - Unison with `Pitch Drift == 0` from start: `phase_differs == 0` → never runs!
     - Unison with `Pitch Drift > 0` active: `|f_v - f_u| > 1e-5` → never runs!
     - Unison after `Pitch Drift` returns to `0.0 ct` for `40 ms`: smoothly re-locks in `10.7 ms` with ZERO clicks and recovers the full `+11.6 dB` coherence!

---

### 1.3 Concise UI Context Hints (`hosts/dpf/`, 0 new parameters)

1. **`hosts/dpf/PitchLabDpfUIDeckHumanize.cpp`** (in the existing dynamic hint block below the sliders around line 303):
   - When `pitchSource == PL_SRC_FIXED_STACK` (6) AND `humOn` AND `values[PL_PARAM_HUMANIZE_SCOOP] > 0.5f` AND `values[PL_PARAM_HUMANIZE_RETRIGGER_MS] < 0.5f`:
     show a concise muted amber note:
     `"Tip: Fixed Stack voices run continuously — raise Attack Retrigger (> 0 ms) so Onset Scoop re-fires on new syllables."`
2. **`hosts/dpf/PitchLabDpfUIHelp.cpp`**:
   - In `PL_PARAM_VOICE_MIX` help text, clarify `1/N` (phase-coherent headroom; quieter on decorrelated 16-voice engines), `1/sqrt(N)` (constant power for decorrelated choruses/unison), and `Auto AGC` (matches dry loudness automatically).

---

## 2. New Unit & Integration Test Suite (`tests/unison_bypass_phase_test.c`)

Add `tests/unison_bypass_phase_test.c` and register it in `tests/CMakeLists.txt` with label `core` (`< 2 s`, self-contained synthetic signals — no dependency on `datasets/`).

Test cases:
1. **`UB1` — Multi-Voice Transient-Bypass Level Balance (`1/N`, 16 voices):**
   - Synthesize alternating voiced vowel (`140 Hz` harmonic) + bright unvoiced sibilant (`5 kHz` noise burst at `-5 dB` relative to vowel).
   - Run through `PL_Instance` in `Fixed Stack: Unison` (`16 voices`, `+9 st`, `Voice Gain = 1/N`, `Formant = Preserve`, `Cepstrum LPC`) on **Multi-Res FFT**, **Pitch-Sync FFT**, and **WSOLA (`+15 ms` Timing)**.
   - Assert sibilant excess vs. voiced output stays within **`<= +3.5 dB`** (down from `+13.7..+16.0 dB`!).
2. **`UB2` — 1-Voice Bit-Identity Preservation:**
   - Verify 1-voice (`Free` mode, `gsum == 1.0`) produces finite, identical transient-bypass behavior (sibilant passes cleanly at `~0 dB` relative to Dry, no unintended attenuation).
3. **`UB3` — WSOLA 16-Voice Unison Phase Resync (`0 ct → 15 ct → 0 ct`, no reset):**
   - Feed continuous `3.6 s` voiced harmonic signal (`130 Hz`) through `WSOLA` (`16v Unison`, `+9 st`, `Voice Gain = 1/N`, `Humanize = 100 %`, all other Humanize sliders `0`):
     - Pass 1 (`0..1.0 s`): `Pitch Drift = 0.0 ct` → measure `dbA`.
     - Pass 2 (`1.0..2.0 s`): `pl_instance_set_param(DETUNE, 15.0f)` → voices decorrelate (`dbB < dbA - 6.0 dB`).
     - Pass 3 (`2.0..3.6 s`): `pl_instance_set_param(DETUNE, 0.0f)` → assert voices re-lock cleanly (`|dbC - dbA| < 1.5 dB`, recovering from the `-11.6 dB` permanent drop!).
   - Verify **click-free resync transition**: max sample-to-sample jump during the `2.0..2.3 s` re-lock window is bounded (no discontinuity spike > `0.35`).
4. **`UB4` — Chord / Active-Drift Non-Interference:**
   - Verify that when `Pitch Drift = 15 ct` stays ON, voices remain genuinely decorrelated (resync does NOT collapse active drift).
   - Verify that a 3-voice chord (`0, +4, +7 st`) stays unaffected and deterministic.
5. **`UB5` — Determinism, RT-Guard & NaN/Inf Safety:**
   - Run `UB1` and `UB3` under `pl_rt_guard_enter`/`exit` → **0 allocations**, **0 NaN/Inf**, **100 % bit-identical** across two runs.

---

## 3. Verification Gates (All Mandatory Before Reporting Done)

1. `make test` (`NN=1`): **100 % PASS** (including new `unison_bypass_phase`, `fixed_stack`, `humanize_test`, `voice_character`, `staccato_dynamics`, `lpc_speech_formant`, `package_d`, `wsola`, `multires`).
2. `make test NN=0`: **100 % PASS**.
3. `make test-dpf`: **3/3 PASS** under ASan/UBSan.
4. `make` (Release CLAP/LV2/VST3/Standalone): **0 errors, 0 new warnings**.
5. `python3 tests/ui_param_coverage.py`: **`84/84` PASS**.
6. `git diff -- tests/baseline/`: **COMPLETELY EMPTY** (0 baseline changes).
7. Clean `git status`: no build artifacts, no files from `tmp/`, no edits to `docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`, `src/core/pl_params.{h,c}`, `datasets/`, or `third_party/`.
