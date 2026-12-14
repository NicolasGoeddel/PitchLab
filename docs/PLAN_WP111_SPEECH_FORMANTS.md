# Plan WP-111: Speech-Grade Cepstrum-LPC Formant Tracking, Low-Band Voicing Guard & Optional +6.7 ms Formant Lookahead

**Branch:** `feat/wp111-speech-formants` (branch off `main`)
**Dependencies:** `main` (post-`WP-110b`, 83 host parameters)
**Host Parameters:** **+1 new parameter** (`83 → 84`), appended strictly at the end: `PL_PARAM_FORMANT_LOOKAHEAD` (`"formantLookahead"`, index `83`, `PL_PARAM_BOOL`, default `0.0` = `Off`, non-automatable).
**Extra Audio Latency:**
- Default (`Formant Lookahead = Off`): **0 ms** (`tests/baseline/latency_matrix.txt` 100 % unchanged).
- Optional (`Formant Lookahead = On`, active on all 4 LPC motors: WSOLA, PSOLA, Pitch-Sync FFT, Multi-Res FFT; 0 ms / ignored on Phase Vocoder): **`+320` samples @ 48 kHz (`+6.67 ms`)**, sample-rate scaled.
**Extra CPU:** **~0–1 %** (reuses existing 2048-point Cepstrum RFFT and existing O(128) transient-bypass loop; zero new FFTs; zero audio-thread allocations).
**Audio & Golden Baselines:**
- `ab_null`, `offline_render.txt`, `instance_render.txt`, and `latency_matrix.txt` MUST remain **100 % bit-identical**!
- `tests/baseline/params_golden.txt`: ONLY append the single line for `formantLookahead` at the end. No other file under `tests/baseline/` may change!

### Strict Rules (`AGENTS.md` / `OPEN_TOPICS.md`)
- **Do NOT touch:** `datasets/`, `third_party/`, `build-dg/`, `sparta_pitch_shift.c`, `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` (coordination docs are updated on review/merge).
- **No `-march=native`, no `-ffast-math`, no `git push`, no merge to `main`.**
- **Pure C11 in `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`:** zero C++ / DPF / ImGui headers, zero allocations/locks/logs/file-IO in the audio thread, denormal/NaN safe.
- **ZERO existing test thresholds may be relaxed** (including `staccato_dynamics`, `lpc_attack_sweep`, `lpc_cepstrum`, `lpc_env`, `lpc_inverse`, `lpc_jitter`, `package_d`).
- **Classic LPC (`cepstrumEnabled == 0`) & NN models (`nnEnabled == 1`) MUST remain 100 % bit-identical** to `main` when `Formant Lookahead = Off`.
- **Do NOT commit anything from `tmp/`.**

---

## 0. Phase-0 Root-Cause Findings & Verified Benchmark (`tmp/speech_mickey/`)

Offline analysis across all 13 German speech recordings in `datasets/speech/` at `+12 st` (Dry vs. Phase Vocoder ref vs. WSOLA / PSOLA) proved four coupled causes for time-domain "Mickey Mouse" artifacts:

1. **H3 (Primary cause, >50 % of total error): 50 ms reflection smoothing + 42.7 ms window lag in Cepstrum LPC.**
   - On steady `/a/` (`2.40 s`), Cepstrum LPC already tracks Dry within `±1.5 dB` (residual flat within `±1–2 dB`).
   - During rapid voiced formant transitions (`Jajajaja` `/j/ ↔ /a/`, CV transitions, nasals), `PL_LPC_KSMOOTH_MS = 50 ms` and the 2048-sample window lag by `>60 ms` because `lpc_onset_track_block()` only triggers on silence `< -50 dBFS` or `+11 dB` RMS jumps.
   - Lagged whitening boosts the new vowel's formants by `+10 dB` instead of flattening them; `2×` resampling shifts that mountain up an octave (`1.4–2 kHz → 2.8–4 kHz`), and lagged synthesis amplifies it there (`+23..+30 st` centroid spikes lasting 150 ms per syllable).
2. **H2 (WSOLA up-pitch delay mismatch: `-9.1 ms`):**
   - `pl_wsola_nominal_latency(48000)` is `1272` samples (`26.5 ms`), but at `factor = 2.0` WSOLA's NCC template pulls `bestStart` against the causal boundary `inWritePos - 2*H`, yielding an actual group delay of **`836` samples (`17.4 ms`, `r = 0.985`)**. Synthesis and Transient Bypass thus read `9.1 ms` too far in the past during up-pitching.
3. **H1 (Up-pitch low-frequency shelf cap & conservative floor in Cepstrum LPC):**
   - `lpc_ceps_refine_acf()` unconditionally applied the `bFirst` low-frequency shelf capped at `0.35 * ref` (`-9 dB`) even on up-pitch (unlike Phase Vocoder, which only applies the shelf for `factor < 1.0`), clipping low nasal and bass fundamentals.
   - Raising the valley resolution (`PL_LPC_CEPS_FLOOR_REL: 1.8e-3 → 3.0e-4`, `PL_LPC_CEPS_GAMMA: 0.998 → 0.999`) and capping `f0Est <= 450 Hz` passed to `pl_formant_set_f0()` prevents lifter collapse on fricatives and improves bass & nasal fidelity.
4. **Voiced-onset leak in `pl_transient_bypass.c` (`OrigTB` = 969–982 leaked frames across 13 files):**
   - Even the existing `OrigTB` let unpitched word onsets bleed through (`"Langsam"`, `"Klang"`, `"Gang"`, `"entlang"`, `"kräftig"`, `"Kopf"`) because `Cue B`'s 14 ms hold kept passing raw audio after a voiced vowel had already begun, and `detVoiced` takes `25–40 ms` to lock.
   - Adding a 1-pole **850 Hz low-band voicing guard (`lfRatio`)** drops voiced leaks from **`982 → 0` frames** (`0.0 %` on sustained singing `SingE4` and bass `D2`) within a single `2.67 ms` block.

### Verified Phase-0 Results (+12 st, all 13 speech files, 0.2–6 kHz envelope MAE)

| Variant | ALL 13 | `Jajajaja` | `ch` (1a–c) | `sch/s` (2a–b) | Plos (3a–c) | Nas (4a–b) | Voiced Leak | Latency | CPU |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| *Phase Vocoder (Ref)* | *2.48 dB* | *2.02 dB* | *2.49 dB* | *2.42 dB* | *2.54 dB* | *2.66 dB* | — | *88.0 ms* | — |
| **WSOLA Base (`main`)** | 5.66 dB | 5.73 dB | 5.84 dB | 5.11 dB | 5.47 dB | 6.34 dB | 982 fr | 26.5 ms | 89.0 µs |
| **WP-111 Default (`0 ms`, `LowGuard`)** | **2.90 dB** | **2.82 dB** | **2.90 dB** | **2.61 dB** | **2.90 dB** | **3.28 dB** | **0 fr** | **26.5 ms** | ~89 µs |
| **WP-111 Lookahead (`+6.7 ms`, `LowGuard`)** | **2.26 dB** | **2.25 dB** | **2.25 dB** | **2.05 dB** | **2.21 dB** | **2.64 dB** | **0 fr** | **33.2 ms** | ~89 µs |

Sustained Singing E4 (+12 st, 2 % breath noise + vibrato) MAE improves `3.81 → 2.95 dB` (`0 ms`) / `2.73 dB` (`+6.7 ms`), and Bass D2 (73.4 Hz) MAE improves `11.68 → 8.12 dB` / `8.00 dB`, both with `0.0 %` false bypass triggers.

---

## 1. File-by-File Implementation Specification

### 1.1 Cepstrum-LPC Error-Driven Tracking, Adaptive Window & Lookahead Support (`src/dsp/pl_lpc.{h,c}`)

**CRITICAL INVARIANT:** All changes in §1.1 apply **ONLY when `cepstrumEnabled != 0`** (except the optional lookahead window shape helper and `pl_lpc_lookahead_samples()`). When `cepstrumEnabled == 0` (Classic LPC and NN models), the analysis window, reflection smoothing, and coefficients MUST remain **100 % bit-identical** to `main`!

1. **Public API additions in `src/dsp/pl_lpc.h`:**
   ```c
   /* WP-111: Nominal centered-whitening lookahead in samples (~6.67 ms = 320 @ 48 kHz).
    * Single source of truth used by pl_poly_engine (delay ring + latency reporting)
    * and pl_lpc (centered 68 %-peak short window alignment). Pure math, no alloc. */
   int pl_lpc_lookahead_samples(double sampleRate);

   /* WP-111: Inform LPC/LpcShared whether centered lookahead is active (0 = 75 %-peak
    * zero-latency window, 1 = 68 %-peak window aligned to +6.67 ms lookahead).
    * Survives reset(). No allocation in audio thread. */
   void pl_lpc_set_lookahead_enabled(PL_Lpc* l, int enabled);
   int  pl_lpc_get_lookahead_enabled(const PL_Lpc* l);
   void pl_lpc_shared_set_lookahead_enabled(PL_LpcShared* s, int enabled);
   int  pl_lpc_shared_get_lookahead_enabled(const PL_LpcShared* s);

   /* WP-111: Inform PL_LpcShared whether any active voice is pitching downward
    * (factor < 0.995). When 0 (unison / up-pitch), Cepstrum LPC skips the
    * -9 dB low-frequency shelf cap (matching Phase Vocoder). Default 1
    * (down-pitch safe). Audio-thread safe, O(1). */
   void pl_lpc_shared_set_allow_low_shelf(PL_LpcShared* s, int allow);
   ```

2. **Constants in `src/dsp/pl_lpc.c` (update top-of-file overview comment §2 as well):**
   - Update Cepstrum-LPC constants:
     ```c
     #define PL_LPC_CEPS_GAMMA          ( 0.999 )   /* was 0.998; sharper Cepstrum-LPC valleys */
     #define PL_LPC_CEPS_FLOOR_REL      ( 3.0e-4 )  /* was 1.8e-3; -70 dB valley floor */
     #define PL_LPC_CEPS_MAX_F0_HZ      ( 450.0f )  /* cap bFirst f0 so fricatives don't collapse lifter */
     #define PL_LPC_CEPS_SMOOTH_STEADY_MS ( 30.0 )  /* steady-state Cepstrum-LPC smoothing */
     #define PL_LPC_CEPS_SMOOTH_FAST_0MS  ( 1.5 )   /* high-flux fast smoothing (lookahead off) */
     #define PL_LPC_CEPS_SMOOTH_FAST_LA   ( 1.0 )   /* high-flux fast smoothing (lookahead on) */
     #define PL_LPC_CEPS_ERR_LO_DB      ( 1.8 )     /* tracking-error flux ramp start (dB) */
     #define PL_LPC_CEPS_ERR_HI_DB      ( 5.0 )     /* tracking-error flux ramp full-fast (dB) */
     #define PL_LPC_CEPS_SHORT_WIN      ( 1024 )    /* right-aligned short window during motion */
     #define PL_LPC_LOOKAHEAD_SEC       ( 320.0 / 48000.0 )
     ```
   - Implement `pl_lpc_lookahead_samples(double sampleRate)`:
     ```c
     int pl_lpc_lookahead_samples(double sampleRate)
     {
         int n;
         if (!(sampleRate > 0.0) || !isfinite(sampleRate))
             sampleRate = 48000.0;
         n = (int)lround(sampleRate * PL_LPC_LOOKAHEAD_SEC);
         if (n < 64) n = 64;
         if (n > 2048) n = 2048;
         return n;
     }
     ```

3. **Fields in `PL_LpcCepsWork` (preallocated — zero audio-thread allocations):**
   ```c
   float  envCurDb[PL_LPC_WIN_SAMPLES / 2 + 1]; /* smoothed normalized dB envelope (200..6000 Hz) */
   float  envNewDb[PL_LPC_WIN_SAMPLES / 2 + 1]; /* latest normalized dB envelope scratch */
   int    envCurValid;
   double lastErrDb;                            /* RMS dB tracking lag (envNewDb vs envCurDb) */
   double lastSmoothC;                          /* smoothing coef c used on last Cepstrum update */
   ```
   - Add a helper `lpc_ceps_reset(PL_LpcCepsWork* w)` that zeroes `envCurDb`, `envNewDb`, `envCurValid = 0`, `lastErrDb = 0.0`, `lastSmoothC = 1.0`, and calls `pl_formant_reset(w->formant)`. Call `lpc_ceps_reset()` from `pl_lpc_reset()` and `pl_lpc_shared_reset()`!

4. **Adaptive short/long windows in `PL_Lpc` and `PL_LpcShared`:**
   - Add to both `struct PL_Lpc` and `struct PL_LpcShared`:
     ```c
     int    lookaheadEnabled;                     /* survives reset(), default 0 */
     double hammingShort0[PL_LPC_WIN_SAMPLES];    /* 1024-sample right-aligned, 75 %-peak */
     double hammingShortLA[PL_LPC_WIN_SAMPLES];   /* 1024-sample right-aligned, 68 %-peak */
     ```
   - Add `int allowLowShelf;` (default `1` on create/reset) to `PL_LpcShared`.
   - Helper `lpc_fill_window_right(double* dst, int totalN, int winLen, double peakFrac)`:
     - Zeroes `dst[0 .. totalN - winLen - 1]`.
     - Fills `dst[totalN - winLen .. totalN - 1]` with the raised-cosine Hamming (`0.08 + 0.92 * 0.5 * (1 - cos(pi * t))`) peaking at `peak = (int)(winLen * peakFrac)`.
   - Populate `hammingShort0` (`winLen = 1024, peakFrac = 0.75`) and `hammingShortLA` (`winLen = 1024, peakFrac = 0.68`) in `pl_lpc_prepare()` and `pl_lpc_shared_prepare()`.
   - In `lpc_autocorrelation()` and `lpc_shared_autocorrelation()`:
     - When `cepstrumEnabled == 0`: use `hamming` identically as before (bit-identical!).
     - When `cepstrumEnabled != 0 && ceps != NULL`:
       - Select `const double* win = (ceps->envCurValid && ceps->lastErrDb >= PL_LPC_CEPS_ERR_LO_DB) ? (lookaheadEnabled ? hammingShortLA : hammingShort0) : hamming;`
       - *(Note: On steady vowels / singing / bass, `lastErrDb < 1.8 dB`, so the full 2048-sample window is used for maximum bass resolution. On speech formant transitions, `lastErrDb >= 1.8 dB`, so the 1024-sample right-aligned window activates immediately!)*
       - Also check `winFill >= PL_LPC_WIN_SAMPLES` as before (cold-start behavior unchanged).

5. **Refinements inside `lpc_ceps_refine_acf()`:**
   - Pass `int allowLowShelf` parameter (`l->factor < 0.995` in unshared `PL_Lpc`; `s->allowLowShelf` in `PL_LpcShared`).
   - Cap `f0Est`:
     ```c
     float f0Est = (bFirst > 0) ? (float)((double)bFirst * df) : 0.0f;
     if (f0Est > PL_LPC_CEPS_MAX_F0_HZ)
         f0Est = 0.0f;
     pl_formant_set_f0(w->formant, f0Est);
     ```
   - Gate the low-frequency shelf on `allowLowShelf`:
     ```c
     if (allowLowShelf && bFirst > 1 && ref > 1.0e-9f) {
         /* existing shelf code unchanged for down-pitch */
     }
     ```
   - Compute normalized `w->envNewDb[k]` (mean-zero over `200..6000 Hz`) and tracking error `w->lastErrDb = sqrt(mean((envNewDb - envCurDb)^2))` over `200..6000 Hz` (if `!w->envCurValid`, set `w->lastErrDb = 0.0`).
   - Use updated `PL_LPC_CEPS_FLOOR_REL` (`3.0e-4`).

6. **Error-driven reflection smoothing for Cepstrum LPC:**
   - Add a dedicated helper `lpc_smooth_reflection_ceps(double* kCur, int* kValid, const double* kNew, int order, double sampleRate, PL_LpcCepsWork* ceps, int lookaheadEnabled)`:
     - If `!*kValid`: copy `kNew` → `kCur`, `*kValid = 1`, copy `ceps->envNewDb` → `ceps->envCurDb`, `ceps->envCurValid = 1`, `ceps->lastSmoothC = 1.0`, return.
     - Compute ramp `t = clamp((ceps->lastErrDb - PL_LPC_CEPS_ERR_LO_DB) / (PL_LPC_CEPS_ERR_HI_DB - PL_LPC_CEPS_ERR_LO_DB), 0.0, 1.0)`.
     - Let `fastMs = lookaheadEnabled ? PL_LPC_CEPS_SMOOTH_FAST_LA : PL_LPC_CEPS_SMOOTH_FAST_0MS;`
     - Log-interpolate: `tauMs = exp(log(PL_LPC_CEPS_SMOOTH_STEADY_MS) * (1.0 - t) + log(fastMs) * t);`
     - `c = 1.0 - exp(-(double)PL_LPC_UPDATE_SAMPLES / (tauMs * 0.001 * sampleRate));`
     - Smooth `kCur[k] += (kNew[k] - kCur[k]) * c;` for `k = 1..order`.
     - Advance `ceps->envCurDb[k]` with the **exact same `c`** over `200..6000 Hz` (or copy if `!ceps->envCurValid`, then set `ceps->envCurValid = 1`).
   - Call `lpc_smooth_reflection_ceps()` in both `pl_lpc_shared_process()` and `pl_lpc_analyze()` **ONLY when `cepstrumEnabled && ceps != NULL`**; otherwise call existing `lpc_smooth_reflection()` untouched!

---

### 1.2 Factor-Accurate WSOLA Delay Helper (`src/dsp/pl_wsola.{h,c}`)

1. Keep `pl_wsola_nominal_latency(double sampleRate)` **100 % unchanged** (`halfL + wSearch = 1272 @ 48 kHz`) so host latency reporting and `tests/baseline/latency_matrix.txt` stay bit-identical.
2. Add pure helper in `src/dsp/pl_wsola.h` & `src/dsp/pl_wsola.c`:
   ```c
   /* WP-111: Effective audio group delay of WSOLA as a function of pitch factor.
    * At factor <= 1.02 returns pl_wsola_nominal_latency(sampleRate) unchanged.
    * For up-pitch (1.02..2.0+), WSOLA's NCC template tracks the causal boundary
    * (inWritePos - 2*H), shifting actual delay smoothly down to ~836 samples
    * @ 48 kHz (17.4 ms vs 26.5 ms nominal). Pure math, audio-thread safe. */
   int pl_wsola_effective_delay(double sampleRate, double factor);
   ```
   Implementation:
   ```c
   int pl_wsola_effective_delay(double sampleRate, double factor)
   {
       const int nom = pl_wsola_nominal_latency(sampleRate);
       int upDelay;
       double t;
       if (!(sampleRate > 0.0) || !isfinite(sampleRate))
           sampleRate = 48000.0;
       if (!isfinite(factor) || factor <= 1.02)
           return nom;
       upDelay = (int)lround(836.0 * (sampleRate / 48000.0));
       if (upDelay > nom)
           upDelay = nom;
       t = (factor - 1.02) / (2.0 - 1.02);
       if (t > 1.0)
           t = 1.0;
       return (int)lround((double)nom + ((double)upDelay - (double)nom) * t);
   }
   ```

---

### 1.3 Low-Band Voicing Guard in Transient Bypass (`src/dsp/pl_transient_bypass.c`)

Keep the public API (`pl_transient_bypass.h`) **100 % unchanged**. Inside `src/dsp/pl_transient_bypass.c`:

1. Add constants:
   ```c
   #define PL_TB_LP_VOICE_HZ   ( 850.0 )
   #define PL_TB_LF_GUARD_CUES ( 0.40f ) /* block Cue A/B if strong voiced LF energy present */
   #define PL_TB_LF_CANCEL_HLD ( 0.38f ) /* immediately cancel Cue-B hold when vowel starts */
   ```
2. Add fields to `struct PL_TransientBypass`:
   ```c
   float lpA;   /* 1-pole LP coef @ 850 Hz */
   float lpY1;  /* LP filter state */
   ```
   - Compute `tb->lpA = (float)(1.0 - exp(-2.0 * PL_TB_PI * PL_TB_LP_VOICE_HZ / sr));` in `tb_update_rates()`.
   - Zero `tb->lpY1 = 0.0f;` in `pl_transient_bypass_reset()`.
3. Inside `pl_transient_bypass_push()` (existing O(128) sample loop):
   - Compute 1-pole LP sample:
     ```c
     tb->lpY1 += tb->lpA * (x - tb->lpY1);
     if (fabsf(tb->lpY1) < 1.0e-20f) tb->lpY1 = 0.0f;
     sumLf += (double)tb->lpY1 * (double)tb->lpY1;
     ```
   - Compute `lfRatio = (float)sqrt(sumLf / (double)nSamples) / (fullRms + 1.0e-9f);`
   - Gate `cueA`: add `&& (lfRatio < PL_TB_LF_GUARD_CUES)` (unless extreme pure sibilant `hfRatio > 0.85f && zcr > 0.24f * srScale` — keeps Beatbox Hi-Hat / extreme sibilants safe).
   - Gate `cueB` trigger: add `&& (lfRatio < PL_TB_LF_GUARD_CUES)` (keeping `hfRatio > 0.45f` from WP-108 intact!).
   - **Instant hold-cancel on vowel onset:**
     ```c
     if (tb->holdLeft > 0 && lfRatio > PL_TB_LF_CANCEL_HLD)
         tb->holdLeft = 0;
     ```
   - **Verification note for DeepSeek:** Verify `staccato_dynamics` (`S5-Pres-Att` "Hi", `S3a`, `S2a`), `lpc_attack_sweep`, and `package_d` (`D4a`/`D4b`) with ZERO threshold relaxations. If `"Hi"` in `S5-Pres-Att` has slightly higher `lfRatio` during its breathy `"H"` onset (check by printing `lfRatio` in `tmp/` if needed), adjust `PL_TB_LF_GUARD_CUES` within `[0.35f, 0.45f]` so BOTH `S5-Pres-Att` passes cleanly AND voiced word onsets (`lfRatio ~ 0.65..0.95`) have `0` leaks.

---

### 1.4 Optional `+6.7 ms` Formant Lookahead Parameter & Engine Wiring

#### A. Parameter Contract (`src/core/pl_params.{h,c}`, `tests/baseline/params_golden.txt`)
1. **`src/core/pl_params.h`:** Append `PL_PARAM_FORMANT_LOOKAHEAD,` right after `PL_PARAM_VOICE_CHARACTER` (index `83`, `PL_PARAM_COUNT == 84`).
2. **`src/core/pl_params.c`:**
   ```c
   /* WP-111: optionaler zentrierter Whitening-Lookahead (+6,7 ms @ 48 kHz)
    * fuer die vier LPC-Motoren. Default 0 (Aus) haelt Latenz und Referenzen
    * bit-identisch. Nicht automatisierbar (Latenzwechsel via Poly-Swap). */
   [PL_PARAM_FORMANT_LOOKAHEAD] =
   { "formantLookahead", "Formant Lookahead", PL_PARAM_BOOL,
     0.0, 1.0, 0.0, 1.0, 0, NULL, 0,
     "", "Centers LPC formant analysis on the audio (+6.7 ms latency on "
         "WSOLA/PSOLA/Pitch-Sync/Multi-Res; 0 ms on Phase Vocoder) for "
         "zero-lag speech formant preservation. Off = 0 ms extra latency.",
     "Formant" }
   ```
   - Add `[PL_PARAM_FORMANT_LOOKAHEAD] = PL_TARGET_POLY_ENGINE` in `kParamTargets[]`.
3. **`tests/baseline/params_golden.txt`:** Append one line at the very end:
   ```
   formantLookahead	bool	0	1	0	1	0	POLY_ENGINE	-
   ```
4. Update `PL_PARAM_COUNT == 84` assertions in `tests/params_test.c` (plus expected-ID list & descriptor checks) and `tests/dpf_adapter_test.cpp`.

#### B. Voice Pool, Poly Engine, Poly Swap & Instance Wiring
1. **`src/dsp/pl_voice_pool.{h,c}`:**
   - Add `int formantLookahead;` (default `0`) to `PL_VoicePool`.
   - Add `pl_voice_pool_set_formant_lookahead(PL_VoicePool* pool, int enabled)` and getter.
   - Forward to `pl_lpc_shared_set_lookahead_enabled(pool->lpcShared, enabled)` and every voice's `pl_lpc_set_lookahead_enabled(vo->lpc, enabled)` both in the setter and inside `pl_voice_pool_prepare()`.
2. **`src/dsp/pl_poly_engine.{h,c}`:**
   - Add to `PL_PolyEngine`:
     ```c
     int    formantLookahead;      /* structural config (0 or 1), default 0 */
     int    lpcLookSamples;        /* 0 when Off or Vocoder, else pl_lpc_lookahead_samples(sr) */
     float* lpcLookRing;           /* allocated ONLY when lpcLookSamples > 0 (4096 floats) */
     int    lpcLookPos;
     float  lpcLookAudio[PL_POLY_FRAME_SIZE];
     ```
   - Add `pl_poly_engine_set_formant_lookahead(PL_PolyEngine* eng, int enabled)` and `pl_poly_engine_get_formant_lookahead(const PL_PolyEngine* eng)`.
   - In `pl_poly_engine_prepare()`:
     - Free old `eng->lpcLookRing`.
     - Set `eng->lpcLookSamples = (eng->formantLookahead != 0 && eng->motor != PL_VOICE_MOTOR_VOCODER) ? pl_lpc_lookahead_samples(eng->sampleRate) : 0;`
     - If `eng->lpcLookSamples > 0`: allocate `eng->lpcLookRing = calloc(4096, sizeof(float))` (`lpcLookPos = 0`).
     - Forward `pl_voice_pool_set_formant_lookahead(eng->pool, eng->formantLookahead)`.
   - In `pl_poly_engine_reset()`: zero `eng->lpcLookRing` (if non-NULL), `eng->lpcLookPos = 0`, `memset(eng->lpcLookAudio, 0, ...)`.
   - In `pl_poly_engine_destroy()`: `free(eng->lpcLookRing)`.
   - **Single source of truth for latency (`poly_base_latency()`):**
     - Add `if (eng != NULL && eng->lpcLookSamples > 0) base += eng->lpcLookSamples;` right next to the `beatboxBypass` latency addition! (This automatically updates `pl_poly_engine_latency()`, `pl_instance_latency()`, and `PL_Mix` dry-path alignment!)
   - **Audio frame processing order in `pl_poly_engine.c`:**
     1. **Compute `allowLowShelf` for `lpcShared`** (only when `lpcShared != NULL && eng->motor != PL_VOICE_MOTOR_VOCODER`): scan active voices (`poly_update_frame_factors` runs right before or inspect `eng->frameFactor[v]` — move `poly_update_frame_factors(eng, nV)` directly BEFORE `pl_lpc_shared_process`! Verify no side effect: `poly_update_frame_factors` only reads detector/MIDI/harmony state and writes `eng->frameFactor[]`). Set `allowLowShelf = 1` if any active voice has `eng->frameFactor[v] < 0.995f` (or if `0` active voices), else `0`. Call `pl_lpc_shared_set_allow_low_shelf(lpcShared, allowLowShelf)`.
     2. **Run `pl_lpc_shared_process(lpcShared, &voiceIn, 1, PL_POLY_FRAME_SIZE)` on the UN-DELAYED `voiceIn`!** (So when `lpcLookSamples > 0`, the analysis window is centered on the delayed `lpcLookAudio`!)
     3. **Delay `voiceIn` by `lpcLookSamples` into `eng->lpcLookAudio`** (only when `eng->lpcLookSamples > 0 && eng->lpcLookRing != NULL`; otherwise `voiceAudio = voiceIn`, zero copy, bit-identical!).
     4. **Factor-accurate WSOLA delay alignment (`H2`):**
        - Inside `poly_process_voice_lpc_motor()` (or right before `pl_lpc_analyze` / `pl_lpc_synthesize` when `eng->motor == PL_VOICE_MOTOR_WSOLA`): call `pl_lpc_set_delay((PL_Lpc*)vo->lpc, pl_wsola_effective_delay(eng->sampleRate, (double)frameF));`.
        - For `pl_transient_bypass_push()` when `eng->motor == PL_VOICE_MOTOR_WSOLA`: compute `tbMotorDelay = pl_wsola_effective_delay(eng->sampleRate, minActiveFactor) + eng->lpcLookSamples;` (for other LPC motors: `poly_motor_delay(eng) + eng->lpcLookSamples`).
        - *(Note: When `frameF <= 1.02` and `lpcLookSamples == 0`, `pl_wsola_effective_delay` returns `pl_wsola_nominal_latency` unchanged → 100 % bit-identical for all unison/down-pitch/legacy tests!)*
     5. Pass `voiceAudio` (`eng->lpcLookAudio` when lookahead active, else `voiceIn`) into the per-voice loop (`vIn`).
3. **`src/dsp/pl_poly_swap.{h,c}`:**
   - Mirror `beatboxBypass` exactly: `_Atomic int formantLookahead;` and `_Atomic int activeFormantLookahead;`.
   - `pl_poly_swap_set_formant_lookahead(PL_PolySwap* s, int enabled)`: on change (`old != on`), store atomic and increment `s->desiredSeq` (triggers click-free background engine rebuild + crossfade on message thread, reporting the new latency cleanly!).
   - Forward `formantLookahead` into newly constructed `PL_PolyEngine` inside the worker/rebuild function and update `activeFormantLookahead` on swap commit.
4. **`src/core/pl_instance.c`:**
   - Handle `case PL_PARAM_FORMANT_LOOKAHEAD:` in `apply_parameter()` calling `pl_poly_swap_set_formant_lookahead(s->polySwap, (value >= 0.5f) ? 1 : 0)` (and latency resync if needed, identical to `PL_PARAM_BEATBOX_BYPASS`).
   - Add `apply_parameter_from_params(s, PL_PARAM_FORMANT_LOOKAHEAD, PL_MODE_RESYNC);` in `pl_instance_prepare()`.

#### C. DPF UI Wiring (`hosts/dpf/`)
1. **`hosts/dpf/PitchLabDpfUIDeckCore.cpp` (`drawDeckFormant()`):**
   - Inside the `"Formant Stage"` card (right below `drawLabeledSlider("LPC Order", ...)`), draw `drawParamControl(PL_PARAM_FORMANT_LOOKAHEAD, t.violet, cw);` (or labeled toggle matching `PitchLabDpfUIDeckHarmony.cpp` style), plus show a subtle badge/suffix `"+6.7 ms"` when enabled (or `"0 ms"` when Off / Phase Vocoder).
2. **`hosts/dpf/PitchLabDpfUIControls.cpp`:**
   - In `isParamActive()` (or equivalent enablement switch next to `PL_PARAM_FORMANT_MODEL` / `PL_PARAM_LPC_ORDER`):
     ```cpp
     case PL_PARAM_FORMANT_LOOKAHEAD:
         return fMode != 0 && motor != 0; /* Active on all 4 LPC motors when Formant Preserve/Flat */
     ```
   - Add formatting / label case if the switch enumerates all params.
3. **`hosts/dpf/PitchLabDpfUIHelp.cpp`:**
   - Add concise help entry for `PL_PARAM_FORMANT_LOOKAHEAD` explaining what it does (`+6.7 ms` centered LPC analysis for crisp rapid speech formants; `Off` = `0 ms` extra latency; inactive on Phase Vocoder) and add `PL_PARAM_FORMANT_LOOKAHEAD` to the Formant help group array right after `PL_PARAM_LPC_ORDER`.
4. **`docs/PARAMETERS.md` & `docs/SIGNAL_PATHS.md`:**
   - Document parameter #84 (`formantLookahead`, default `Off`, non-automatable, `+6.7 ms` on LPC motors) in `docs/PARAMETERS.md`.
   - Note the optional `+6.7 ms` LPC lookahead delay tap & low-band voicing guard in `docs/SIGNAL_PATHS.md`.

---

## 2. New Unit & Integration Test Suite (`tests/lpc_speech_formant_test.c`)

Add `tests/lpc_speech_formant_test.c` and register it in `tests/CMakeLists.txt` with label `core` (runs under `make test` and `ctest -L core`, fast `< 2 s`, self-contained synthetic signals — no dependency on `datasets/`!).

Test cases:
1. **`SF1` — Parameter & Reset Contract:**
   - `PL_PARAM_COUNT == 84`, `PL_PARAM_FORMANT_LOOKAHEAD == 83`, symbol `"formantLookahead"`, type `PL_PARAM_BOOL`, default `0.0`, non-automatable (`automatable == 0`).
   - `pl_lpc_set_lookahead_enabled(l, 1)` survives `pl_lpc_reset(l)`.
   - `pl_wsola_effective_delay(48000, 1.0) == pl_wsola_nominal_latency(48000)` and `pl_wsola_effective_delay(48000, 2.0) == 836`.
2. **`SF2` — Latency Contract across All 5 Motors:**
   - `Formant Lookahead = Off`: reported latency matches baseline on PV (`4224`), WSOLA (`1400`), PSOLA (`866`), PSYNC, Multi-Res.
   - `Formant Lookahead = On`: reported latency increases by **exactly `+320` samples** @ 48 kHz on WSOLA, PSOLA, PSYNC, Multi-Res, and by **exactly `+0` samples** on Phase Vocoder.
   - Live toggle `Off → On → Off` via `pl_instance_service()` settles cleanly without NaN/Inf or clicks.
3. **`SF3` — Rapid Voiced Formant Sweep (`/j/ ↔ /a/` synthetic speech test, +12 st, WSOLA Cepstrum LPC):**
   - Synthesize a realistic alternating voiced formant sweep (`130 Hz` harmonic source swept between `/j/` `F1=300, F2=2300 Hz` and `/a/` `F1=750, F2=1200 Hz` every `180 ms`).
   - Measure 0.2–6 kHz spectral envelope MAE vs. Dry and peak centroid overshoot:
     - `0 ms` Cepstrum LPC: MAE `< 3.8 dB`, no `+20 st` Mickey-Mouse centroid explosion.
     - `+6.7 ms` Lookahead Cepstrum LPC: MAE strictly improves over `0 ms` mode (target `< 2.8 dB`).
   - Verify Classic LPC (`formantModel = 0`, `lookahead = Off`) stays stable and unaffected.
4. **`SF4` — Low-Band Voicing Guard (`LowGuard`) in `pl_transient_bypass`:**
   - Feed a voiced word onset (`140 Hz` vowel with strong LF energy, `detVoiced = 0` simulating pitch-detector warmup) → `envOut` MUST stay `0.0` (**zero voiced leak**).
   - Feed a sharp voiceless plosive burst (`3 kHz` noise burst, `10 ms`) immediately followed by a voiced vowel (`140 Hz`, `detVoiced = 0`) → bypass triggers on the burst and cancels immediately once the vowel starts (vowel not passed raw!).
   - Feed a pure sibilant (`5 kHz` narrowband noise, `detVoiced = 0`) → bypass DOES trigger cleanly (`envOut > 0.8`).
5. **`SF5` — Determinism, RT-Guard & Singing/Bass Safety:**
   - Run WSOLA + Cepstrum LPC (`Lookahead = On` and `Off`) under `pl_rt_guard_enter` / `pl_rt_guard_exit` → **0 allocations**, **0 NaN/Inf**, **100 % bit-identical** across two runs.
   - Sustained singing E4 (330 Hz + 2 % breath noise) and Bass D2 (73.4 Hz) at `+12 st` → finite, smooth, low envelope MAE, zero false bypass triggers.

---

## 3. Verification Gates (All Mandatory Before Reporting Done)

1. `make test` (`NN=1`): **100 % PASS** (including new `lpc_speech_formant_test`, `params_test`, `lpc_cepstrum_test`, `lpc_attack_sweep_test`, `staccato_dynamics`, `lpc_jitter`, `lpc_inverse`, `package_d`).
2. `make test NN=0`: **100 % PASS**.
3. `make test-dpf`: **3/3 PASS** (`dpf_adapter`, `dpf_presets`, `dpf_viz` under ASan/UBSan).
4. `make` (full Release DPF build: CLAP, LV2, VST3, Standalone): **0 errors, 0 new warnings**.
5. `python3 tests/ui_param_coverage.py`: **`84/84` PASS**.
6. `git diff -- tests/baseline/`: **ONLY** the single appended line `formantLookahead` in `tests/baseline/params_golden.txt` (zero changes to `latency_matrix.txt`, `offline_render.txt`, `instance_render.txt`, or any other baseline).
7. Clean `git status`: no build artifacts, no files from `tmp/`, no edits to `docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`, `datasets/`, or `third_party/`.
