# PLAN — WP-117: Direct Scale Tracking & Attack-Overshoot Fix

**Source:** [OPEN_TOPICS.md](../OPEN_TOPICS.md) § 2 A („Direkteres Scale-Tracking & Attack-Overshoot-Fix“)  
**Branch:** `feat/wp117-scale-tracking` (branched from `main`)  
**Goal:** Make `Scale`-mode harmonizer tracking (`PL_SRC_HARMONY_SCALE`, `cfg->isChordGrid == 0`) significantly more stable, direct, and musical on real vocal attacks and glides by implementing three focused, measured improvements inside `pl_harmony`:
1. **S1 — Direct Scale Voronoi Zones + Schmitt-Trigger Hysteresis:** Replace chromatic `lroundf()` + upward tie-break `snap_to_mask()` quantization in `Scale` mode with direct quantization to active scale degrees and gap-proportional Schmitt-trigger hysteresis (`65 %` of the actual diatonic gap for parallel/relative voicings, `70 %` for Choir voicings).
2. **S2 — Pitch-Slope Gate ($df_0/dt$ / „Wait for Landing“):** Track smoothed pitch velocity (`df0/dt` in cents/ms, `tau = 10 ms`) in `Scale` mode to (a) delay fresh-onset locking while pitch is actively sliding steeply (capped at `55 ms` so slow scoops never hang) and (b) veto locking a higher neighbor while pitch is falling (`df0/dt < -0.7 ct/ms`) or a lower neighbor while pitch is rising (`df0/dt > +0.7 ct/ms`).
3. **S3 — Smooth Relative Interval Tracking (`>= 25 ms` interval portamento for `Pitch Snap < 100 %`):** Keep `Pitch Snap = 100 %` strictly bit-identical (hard equal-temperament lock), while expressing the `Scale`-mode non-Choir output factor cleanly as `snap01 * (smoothTarget - inputMidiF) + (1 - snap01) * (smoothInterval - slowDrift)` with a minimum `25 ms` one-pole glide on `smoothInterval` during legato interval changes (`+3 ↔ +4` semitones), even when `Portamento = Off`.

**Estimated Effort:** M · **Regression Risk:** Low–Medium

---

## Pre-Change Measurement Baseline (Measured on `main`, `tmp/scale_track_detail` & `tmp/scale_track_ablation`)

Measured across 6 real vocal recordings in `datasets/` (`48 kHz`, block size `128` = `2.67 ms`, `Vocal` profile, `Scale` mode `3rd Above`, `YIN` and `YIN Fast`):

### Real Vocal Attack Characteristics (Measured Raw `f0` Trajectories)
- **Hard-attack overshoots** (`Nicolas Vocal A2 hard attack.wav`, `Nicolas Bah Staccato Legato.wav`, `Nicolas Amazing Grace.wav` #3): start **`+45..+187 ct`** sharp, fall steadily at **`-1.4..-6.0 ct/ms`**, and settle after **`43..64 ms`** (extreme outlier: `101 ms`).
- **Rising vocal scoops** (`Nicolas Amazing Grace.wav`, `Nicolas German Vocal Line 1.wav`, `Nicolas Vocal Loud German Riff.wav`): start **`-50..-420 ct`** flat, climb at **`+2..+66 ct/ms`**, and settle after **`37..117 ms`**.
- **Root Cause #1 (Chromatic Quantization Bug):** Today, `Scale` mode quantizes chromatically (`lroundf`) and then calls `snap_to_mask()` with upward tie-break. Consequently, every scale degree below a whole tone (`C, D, F, G, A` in C Major — 5 of 7 scale tones) loses its upper capture zone (`+50 ct` instead of `+100 ct`). Singing `C + 55 ct` (still `145 ct` away from `D`) locks onto `C#`, snaps UP to `D`, and jumps the harmony a whole tone too high (`F` instead of `E`; or `D minor` instead of `C major` in `SATB`/`Big Choir`, where `25–35 %` of anchor changes hit non-scale notes).

### Quantified Ablation Results (Baseline vs. Target S1+S2+S3)

| Recording (Key, Detector) | Metric | `main` Baseline | Target `S1 + S2` (`Snap=100%`) | Target `S1 + S2 + S3` (`Snap=0%`) |
| :--- | :--- | :--- | :--- | :--- |
| **`Nicolas Bah Staccato Legato.wav`** (C Maj, YIN) | Wrong frames / False locks / Lag | `8.2 %` / `2` / `22.7 ms` | **`0.0 %` / `0` / `6.2 ms`** | `0.0 %` / `0` / max jump `12 ct` |
| **`Nicolas Vocal A2 hard attack.wav`** (Bb Maj, YIN) | Wrong frames / Glitches `<80 ms` / Lag | `21.0 %` / `4` / `52.5 ms` | **`10.0 %` / `0` / `36.1 ms`** | Jumps `>120 ct`: `14 → 0` (max `77 ct`) |
| **`Nicolas Vocal A2 hard attack.wav`** (Bb Maj, YIN Fast) | Wrong frames / Glitches `<80 ms` / Lag | `21.9 %` / `3` / `54.9 ms` | **`11.0 %` / `0` / `38.5 ms`** | Same gain under `YIN Fast` |
| **`Nicolas German Vocal Line 1.wav`** (G Min, YIN) | Wrong frames / Glitches `<80 ms` / Lag | `28.3 %` / `8` / `45.2 ms` | **`15.8 %` / `4` / `30.8 ms`** | Jumps `>120 ct`: `37 → 4` |
| **`Nicolas Amazing Grace.wav`** (C Maj, YIN) | Glitches `<80 ms` / False locks | `11` / `1` | **`8` / `0`** | Jumps `>120 ct`: `27 → 9` |
| **`Nicolas Melisma.wav`** (C Maj, YIN) | Steady plateau hit rate / Lag | `34/35` / `32.5 ms` | **`34/35` / `34.6 ms`** | Jumps `>120 ct`: `33 → 4` |

---

## 0. Strict Scope Lock & Invariants

Implement **exclusively** tasks **S1 through S4** below.

**Explicitly OUT OF SCOPE:**
- **0 new host parameters**, **0 UI changes**, **0 preset changes**. `PL_PARAM_COUNT` stays `103`.
- **NO** changes to `src/analysis/pl_pitch_detect.c` (`YIN`, `YIN Fast`, `MPM` remain untouched).
- **NO** changes to `Wet Attack Swell` (`WP-96` in `src/dsp/pl_poly_engine.c`) — explicitly deferred by the user.
- **NO** changes to `MIDI Tracking` (`Relative` / `Target Note` / `Fixed Root`) or unifying `Pitch Snap` / `Pitch Pull` into `Voices & Mix` — that is the separate follow-up package (WP-118).
- **NO** evidence accumulator (`weight > 1.0` worsened glitches; capped `< 1.0` added `+6..+12 ms` lag on runs) and **NO** tonal gravity bias (triggered on only 2 of 45 real onsets) — explicitly excluded by design decision.
- **NO** changes to `MIDI Chord` mode (`cfg->isChordGrid != 0`): both non-Choir and Choir paths in `MIDI Chord` MUST remain **100 % bit-identical** to `main`.
- **NO** edits to `tests/baseline/params_golden.txt`, `tests/baseline/instance_render.txt`, `tests/baseline/dataset_golden.csv`, or `ab_null` references (all MUST remain **100 % bit-identical**!).
- **NO** edits to `datasets/`, `third_party/`, or `engine_stability` T2 threshold.
- **NO** `git push`, no version bump, no `-march=native` / `-ffast-math`.
- Any temporary probes remain in `tmp/` and MUST NOT be committed.

**Hard Invariants:**
- Pure C11 in `src/core/pl_harmony.{h,c}` (no host/DPF/ImGui includes, no allocations, no locks, no logs, no NaN/Inf/denormal propagation).
- `0` samples additional audio latency.
- `Pitch Snap = 100 %` (`snapPct >= 99.5 %`) remains strictly equal-temperament locked to `targetMidi[]` (all `H4`, `H13`, `H21`, `MSW3b` contracts hold).
- `MIDI Chord` (`cfg->isChordGrid != 0`) remains **100 % bit-identical** (`H10`, `H11`, `H12`, `H16`, `H19`, `H20` part 4, `H21` chord cases, `H23`, `H24` chord case, `H25`, `H28` pass untouched).
- Single-shot compatibility wrapper `pl_harmony_resolve_grid()` (`dtMs = 100.0f`) continues to lock immediately (`H1`, `H2`, `H4`, `H5` pass untouched).
- `make test`, `make test-dpf`, `make`, and `./scripts/ci.sh` (including `NN=1`, ASan, TSan, `engine_stability`) pass with **0 warnings** on own C/C++ code.

---

## S1 — Direct Scale Voronoi Zones & Schmitt-Trigger Hysteresis

### State Additions (`src/core/pl_harmony.h`)
Extend `PL_HarmonyState` with plain POD fields (zero allocations, zeroed/initialized in `pl_harmony_init()` / `pl_harmony_reset()`):
```c
/* WP-117: Pitch-slope tracking (df0/dt in cents/ms) & onset landing timer
 * for direct Scale-mode tracking (unused in MIDI Chord mode). */
float    onsetAgeMs;
float    prevInputMidi;
int      hasPrevInput;
float    slopeCtMs;
/* WP-117: Smoothed diatonic interval (targetMidi - locked) per slot for
 * continuous relative Scale tracking (Pitch Snap < 100 %). Separate valid
 * flag because musical intervals can be negative (e.g. -3, -12). */
float    smoothInterval[PL_MAX_VOICES];
uint8_t  smoothIntervalValid[PL_MAX_VOICES];
```
Initialize in `pl_harmony_init()`:
- `st->onsetAgeMs = 0.0f;`
- `st->prevInputMidi = 0.0f;`
- `st->hasPrevInput = 0;`
- `st->slopeCtMs = 0.0f;`
- For `v = 0..PL_MAX_VOICES-1`: `st->smoothInterval[v] = 0.0f; st->smoothIntervalValid[v] = 0u;`

### Named Constants (`src/core/pl_harmony.c`)
Place directly beside `PL_HDEB_ONSET_MS` / `PL_HDEB_STEP_MS` / `PL_HDEB_SEMIS`:
```c
/* WP-117: Direct Scale Voronoi & Pitch-Slope Gate constants (audible design
 * parameters - do not tune silently). */
#define PL_HSCALE_HYST_FRAC        0.65f /* Schmitt threshold fraction of diatonic gap */
#define PL_HCHOIR_SCALE_HYST_FRAC  0.70f /* Choir vibrato-safe fraction of diatonic gap */
#define PL_HSLOPE_TAU_MS          10.0f  /* EMA time constant for df0/dt (cents/ms) */
#define PL_HSLOPE_CLAMP_CT_MS     40.0f  /* clamp octave-glitch spikes on derivative */
#define PL_HSLOPE_ONSET_CT_MS      1.5f  /* steep onset slide threshold (ct/ms) */
#define PL_HSLOPE_VETO_CT_MS       0.7f  /* directional veto threshold (ct/ms) */
#define PL_HONSET_MAX_WAIT_MS     55.0f  /* hard cap on onset Wait-for-Landing */
#define PL_HINTERVAL_GLIDE_MS     25.0f  /* min interval portamento for Snap < 100 % */
```

### Scale-Geometry Helpers (`src/core/pl_harmony.c`)
Add two small, strictly bounded static helpers:
1. **`nearest_scale_note(float midiF, uint16_t mask)`:**
   - If `mask == 0`, return `clamp_int((int)lroundf(midiF), 0, 127)`.
   - Search candidate integers `c` in `[floor(midiF) - 11 .. floor(midiF) + 11]` (clamped to `[0, 127]`, or if `midiF` is extreme, clamp `midiF` to `[0.0f, 127.0f]` first so extreme inputs like `-20.0f` / `140.0f` in `H5` stay safe!).
   - Keep only candidates where `(mask & PL_HB(wrap_pc(c))) != 0`.
   - Pick the candidate minimizing `fabsf(midiF - (float)c)`.
   - Tie-break (within `1e-5f`): prefer the higher note (`c > best`) so exact midpoints like `61.0f` in C Major (`H5`) remain deterministic and upward-consistent.
2. **`scale_neighbor(int cur, uint16_t mask, int dir)`:**
   - Finds the next scale tone strictly above (`dir > 0`) or below (`dir < 0`) `cur`.
   - Guarded with a hard iteration bound (`for (int k = 1; k <= 12; ++k)`): if no bit matches (defensive against malformed mask), fall back to `cur + dir`.
   - Result clamped to `[0, 127]`.

### Where S1 Applies
Strictly gated by `const int useScaleVoronoi = (cfg->isChordGrid == 0 && cfg->gridMask != 0) ? 1 : 0;`:

1. **Non-Choir `Scale` Mode (`!is_choir_voicing(cfg->voicing)` && `useScaleVoronoi`):**
   - **Live scale/key change safety:** Before evaluating the Voronoi zone when `st->initialized`, if `st->lockedMidi >= 0` and `(cfg->gridMask & PL_HB(wrap_pc(st->lockedMidi))) == 0`, snap `st->lockedMidi = nearest_scale_note((float)st->lockedMidi, cfg->gridMask)` (note: `prevGridMask != cfg->gridMask` will already trigger `revoice = 1`).
   - **First lock (`!st->initialized`) and fresh onset (`st->onsetPending`):**
     - Compute `nearSc = nearest_scale_note(inputMidiF, cfg->gridMask)`.
     - Candidate tracking matches directly against `nearSc` (`st->candMidi == nearSc`), NOT chromatic `lroundf(inputMidiF)` with `±0.65`.
     - Single-shot compatibility: if `dtMs >= PL_HDEB_ONSET_MS` (e.g. `pl_harmony_resolve_grid` passes `dtMs = 100.0f`), commit `nearSc` immediately (no slope gate block on single-shot calls!).
   - **Steady / Legato tracking (`st->initialized && !st->onsetPending`):**
     - Compute immediate scale neighbors:
       ```c
       const int upN = scale_neighbor(st->lockedMidi, cfg->gridMask, +1);
       const int dnN = scale_neighbor(st->lockedMidi, cfg->gridMask, -1);
       const float upGap = (float)((upN > st->lockedMidi) ? (upN - st->lockedMidi) : 1);
       const float dnGap = (float)((st->lockedMidi > dnN) ? (st->lockedMidi - dnN) : 1);
       const float upThresh = (float)st->lockedMidi + PL_HSCALE_HYST_FRAC * upGap;
       const float dnThresh = (float)st->lockedMidi - PL_HSCALE_HYST_FRAC * dnGap;
       ```
     - If `inputMidiF <= upThresh && inputMidiF >= dnThresh`: stay locked on `st->lockedMidi`, reset `st->candMidi = -1; st->candHoldMs = 0.0f; commit = 1;`.
     - Otherwise (outside the Schmitt-trigger zone):
       - Compute `candSc = nearest_scale_note(inputMidiF, cfg->gridMask)`.
       - If `candSc == st->lockedMidi` (defensive guard), set `candSc = (inputMidiF > (float)st->lockedMidi) ? upN : dnN`.
       - Apply directional slope veto (see **S2**).
       - Track `candSc`: if `candSc == st->candMidi`, `st->candHoldMs += dtMs`; else `st->candMidi = candSc; st->candHoldMs = dtMs`.
       - Commit when `st->candHoldMs >= PL_HDEB_STEP_MS` (or `dtMs >= PL_HDEB_STEP_MS` for single-shot calls like `H3`).

2. **Choir Voicings in `Scale` Mode (`is_choir_voicing(cfg->voicing)` && `useScaleVoronoi`):**
   - Pass `uint16_t scaleMask` (set to `cfg->gridMask` when `useScaleVoronoi`, else `0` for `MIDI Chord`!) into `choir_anchor_update()`.
   - When `scaleMask == 0` (`MIDI Chord`): execute the **exact existing chromatic code path untouched** (100 % bit-identical!).
   - When `scaleMask != 0` (`Scale` mode):
     - Ensure `st->choirAnchorNote` is always an active scale degree (on live key/scale change, if anchor is off-scale, re-snap via `nearest_scale_note((float)st->choirAnchorNote, scaleMask)`).
     - On initial lock (`!st->choirAnchorInit`): use `q = nearest_scale_note(inputMidiF, scaleMask)` + onset slope gate (see **S2**, skipped when `dtMs >= PL_HDEB_ONSET_MS` for single-shot calls like `H9`/`H14`/`H15`).
     - On steady tracking:
       - Compute `upN = scale_neighbor(anchor, scaleMask, +1)`, `dnN = scale_neighbor(anchor, scaleMask, -1)`, `upGap`, `dnGap`, and Choir Voronoi thresholds using `PL_HCHOIR_SCALE_HYST_FRAC` (`0.70f`):
         - On a 1-semitone pair (`E–F`, `B–C`), hysteresis is `±0.70 st` (exact match to historical `PL_CHOIR_DEADBAND_SEMIS`, preserving `H24` vibrato immunity!).
         - On a 2-semitone pair (`C–D`, `D–E`, `F–G`, `G–A`, `A–B`), hysteresis is `±1.40 st` (eliminating all chromatic `C#`/`D#`/`F#`/`G#`/`A#` false chord flips!).
       - Large jumps (`fabsf(diff) >= 1.65f` where `diff = inputMidiF - (float)anchor`): set `q = nearest_scale_note(inputMidiF, scaleMask)` (NOT chromatic `lroundf`!), apply directional slope veto (see **S2**), and confirm with `PL_CHOIR_LEAP_CONFIRM_MS` / `PL_CHOIR_MED_CONFIRM_MS` (if `dtMs >= needMs`, commit immediately for single-shot compatibility!).
       - Small steps: check `st->choirVibSmooth` against `[dnThresh, upThresh]`; if inside, clear `choirCandNote` and return `0`. If outside, set `q = nearest_scale_note(st->choirVibSmooth, scaleMask)` (falling back to `upN`/`dnN` if `q == anchor`), apply directional slope veto (see **S2**), and confirm with `PL_CHOIR_SMALL_CONFIRM_MS` (`50 ms`).
     - Also update `onsetPending` check for Choir in `Scale` mode (around line 1545): instead of chromatic `fabsf(inputMidiF - (float)locked) <= PL_HDEB_SEMIS`, check `nearest_scale_note(inputMidiF, cfg->gridMask) == locked && !onsetSlopeWait`!

---

## S2 — Pitch-Slope Gate ($df_0/dt$ / „Wait for Landing“)

### Derivative Estimation (`src/core/pl_harmony.c`)
Maintain `st->slopeCtMs` inside `resolve_grid_impl()` for voiced frames when `st != NULL`:
- On `!voiced`:
  - Reset `st->hasPrevInput = 0; st->slopeCtMs = 0.0f;`
  - When `st->unvoicedMs >= PL_HPAUSE_MS` (`40 ms`): also reset `st->onsetAgeMs = 0.0f;`
- On `voiced`:
  - If `(!st->initialized || st->onsetPending)`: accumulate `st->onsetAgeMs += dtMs;` (clamped to `1000.0f`).
  - If `st->hasPrevInput && dtMs > 0.0f && dtMs < 50.0f`:
    ```c
    float instSlope = (inputMidiF - st->prevInputMidi) * 100.0f / dtMs;
    instSlope = clamp_f(instSlope, -PL_HSLOPE_CLAMP_CT_MS,
                        PL_HSLOPE_CLAMP_CT_MS);
    const float a = 1.0f - expf(-dtMs / PL_HSLOPE_TAU_MS);
    st->slopeCtMs += a * (instSlope - st->slopeCtMs);
    ```
    (Note: `dtMs < 50.0f` guarantees single-shot calls with `dtMs = 100.0f` leave `slopeCtMs = 0.0f` so single-shot unit tests are never gated.)
  - Else: `st->slopeCtMs = 0.0f;`
  - Update `st->prevInputMidi = inputMidiF; st->hasPrevInput = 1;`

### Two Gating Rules (Active ONLY when `useScaleVoronoi != 0` and `dtMs < PL_HDEB_ONSET_MS`)
1. **Fresh-Onset „Wait for Landing“ (`!initialized || onsetPending`):**
   Compute `int onsetSlopeWait = 0;` when `st->onsetAgeMs < PL_HONSET_MAX_WAIT_MS` (`55 ms`):
   - Steep slide either direction: `if (fabsf(st->slopeCtMs) > PL_HSLOPE_ONSET_CT_MS) onsetSlopeWait = 1;`
   - Active overshoot falling from above: `else if (st->slopeCtMs < -PL_HSLOPE_VETO_CT_MS && (float)nearSc > inputMidiF - 0.15f) onsetSlopeWait = 1;`
   - Active scoop rising from below: `else if (st->slopeCtMs > PL_HSLOPE_VETO_CT_MS && (float)nearSc < inputMidiF + 0.15f) onsetSlopeWait = 1;`
   - While `onsetSlopeWait != 0`: do NOT accumulate `candHoldMs` (and reset `candHoldMs = 0.0f` if `candMidi` changes). Do NOT immediately clear `onsetPending` even if `nearSc == st->lockedMidi`.
   - Hard cap safety (`st->onsetAgeMs >= PL_HONSET_MAX_WAIT_MS`): force commit of `(st->candMidi >= 0) ? st->candMidi : nearSc` (same for Choir `choirCandNote`) so a long slow glissando at phrase start never hangs indefinitely!
2. **Steady / Legato Directional Slope Veto (`initialized && !onsetPending`):**
   - Do NOT accumulate candidate hold time toward a **higher** scale note (`candSc > locked`) while pitch is actively **falling** (`st->slopeCtMs < -PL_HSLOPE_VETO_CT_MS`).
   - Do NOT accumulate candidate hold time toward a **lower** scale note (`candSc < locked`) while pitch is actively **rising** (`st->slopeCtMs > PL_HSLOPE_VETO_CT_MS`).
   - Note why this is safe for legitimate note jumps (`H7`, `H22`, fast riffs): a clean upward jump `C4 → D4` produces a *positive* slope (`+`), so it is NEVER vetoed; only an opposing-direction overshoot/undershoot is vetoed!

---

## S3 — Continuous Relative Interval Tracking (`>= 25 ms` Interval Portamento for `Pitch Snap < 100 %`)

### Scope & Mathematical Equivalence
Applies **exclusively** to non-Choir `Scale` voicings (`cfg->isChordGrid == 0 && !is_choir_voicing(cfg->voicing)`). `MIDI Chord` and `Choir` voicings keep the exact existing `apply_live_factors()` code path untouched (`±1 st` clamp, `freezeDev`, `H16`–`H28`).

In `apply_live_factors()`, add an `int wasOnsetCommit` flag (1 when this block just committed a fresh phrase after `onsetPending`, else 0) or pass `snapIntervalNow` explicitly:
- For `snap01 >= 0.995f` (`Pitch Snap = 100 %`):
  - Behavior is **100 % bit-identical** to `main`: `semis = smoothTarget - inputMidiF` (quantized target, `Portamento = Off` / `glideMs = 0` snaps instantaneously).
- For non-Choir `Scale` mode when `snap01 < 0.995f`:
  - Maintain `st->smoothTargetMidi[v]` with `effTargetGlideMs` (`doSnap ? 0.0f : cfg->glideMs`) **as before** (governing the `snap01` quantized component).
  - Maintain `st->smoothLockedMidi` with `effTargetGlideMs` **as before** (governing `dev = inputMidiF - smoothLocked` for `Pitch Pull`'s `slowDrift` filter, keeping `H13` 100 % intact).
  - Maintain `st->smoothInterval[v]` toward `const float targetIv = (float)(out->targetMidi[v] - locked);`:
    - **Cold start / single-shot / fresh-phrase snap (`!st->smoothIntervalValid[v] || dtMs <= 0.0f || dtMs >= 50.0f || (wasOnsetCommit && doSnap)`):**
      snap immediately: `st->smoothInterval[v] = targetIv; st->smoothIntervalValid[v] = 1u;`
    - **During ongoing phrase (`!freezeDev`)**:
      glide smoothly with time constant `const float ivGlideMs = (effTargetGlideMs > PL_HINTERVAL_GLIDE_MS) ? effTargetGlideMs : PL_HINTERVAL_GLIDE_MS;` (at least `25 ms`, even when `Portamento = Off`!):
      ```c
      const float aIv = 1.0f - expf(-dtMs / ivGlideMs);
      st->smoothInterval[v] += (targetIv - st->smoothInterval[v]) * aIv;
      ```
    - **During fresh-onset debounce (`freezeDev != 0`, before the new phrase commits):**
      hold `st->smoothInterval[v]` steady (do NOT update toward old target, and treat `slowDrift = 0.0f`) — so at `Pitch Snap = 0 %`, the harmony immediately moves in parallel with the singer's new vocal pitch at a consonant interval instead of snapping to the previous phrase's absolute note!
  - Combine cleanly:
    ```c
    const float quantSemis = smooth - inputMidiF;
    const float relSemis   = st->smoothInterval[v] - ((freezeDev != 0) ? 0.0f : st->slowDrift);
    semis = snap01 * quantSemis + (1.0f - snap01) * relSemis;
    ```
  - Reset `st->smoothIntervalValid[v] = 0u` for inactive slots `v >= out->nVoices`.
  - Verify edge cases:
    - At `snap01 == 0.0f`, `pullSec == 0.0f`: `semis == st->smoothInterval[v]`, so `f_harm = f_lead * 2^(smoothInterval/12)` (pure relative pitch tracking!). On any same-interval melodic step or glissando (`+3 → +3` or `-3 → -3`), `smoothInterval` does not change at all (`0 ct` bump/dip!). On an interval switch (`+3 ↔ +4`), `smoothInterval` crossfades smoothly over `>= 25 ms`.
    - At `snap01 == 0.5f`: 50 % quantized + 50 % relative with smooth `Pitch Pull` blending (`H13` passes identically).
    - At `snap01 >= 0.995f`: `semis == smooth - inputMidiF` (exact `Pitch Snap = 100 %` contract, `H21` passes identically).

---

## S4 — Tests, Targeted Contract Updates & Verification

### 1. Targeted Updates to Existing Tests (`tests/harmony_test.c`)
Only **3** existing test checks encode the pre-WP-117 chromatic Scale behavior and must be updated cleanly with explicit comments:
1. **`H3` (`test_h3_hysteresis`):**
   - Update C Major (`Scale`) checks to verify **diatonic Voronoi** hysteresis:
     - Downward `C4 → B3` (1-semitone gap): `59.75` and `59.40` stay on `60`; `59.30` (< `59.35`) switches to `59 (B3)`.
     - Upward `C4 → D4` (2-semitone gap): `60.25`, `60.66`, and `61.20` ALL stay on `60 (C4)`; `61.35` (> `61.30`) switches directly to `62 (D4)`.
   - Add an explicit `MIDI Chord` (`isChordGrid = 1`) sub-check in `H3` confirming chromatic `±0.65` hysteresis (`60.60 → 60`, `60.66 → 61`) remains 100 % unchanged for `MIDI Chord`!
2. **`H20` (`test_h20_wp91_scale_glide`, part 2):**
   - For `snap = 0 %, glide = 0 ms, Portamento = Off`: update the assertion from `blockDrop > 0.50` to `blockDrop < 0.15` (proving S3's `25 ms` interval portamento eliminates the hard `100 ct` interval jump even when `Portamento = Off`), AND add a paired check at `snap = 100 %, glide = 0 ms, Portamento = Off` verifying `blockDrop > 0.50` (proving `Pitch Snap = 100 %` + `Glide = 0` STILL snaps instantaneously!).
3. **`H24` (`test_h24_vibrato_immunity`):**
   - In `Scale` mode (`C Major`, `SATB`), `60.0 → 61.0` (`C4 → C#4`) is inside C4's Voronoi zone (`61.30`), so replace `h24_step_case(61.0f)` with:
     - a true **1-semitone diatonic step** `E4 → F4` (`64.0f → 65.0f`, verifying `changes == 1` and `choirAnchorNote == 65`), AND
     - a **sharp-overshoot rejection check** `C4 → 60.85f` (verifying `changes == 0` and `choirAnchorNote == 60`, proving C# never flips the choir to D minor!).
   - Keep `h24_step_case(62.0f)` and `h24_step_case(67.0f)` untouched.

### 2. New Unit Tests (`tests/harmony_test.c`)
Add tests **`H30`–`H34`** (pure synthetic/deterministic, zero `datasets/` dependency, RT-guard verified):
- **`H30` — Direct Scale Voronoi eliminates chromatic mis-snap (Classic + SATB Choir):**
  - C Major, `3rd Above` & `SATB Choir`: feed `C4 + 60 ct` (`60.60`), `C4 + 85 ct` (`60.85`), `D4 + 60 ct` (`62.60`), `F4 + 60 ct` (`65.60`) in `2.67 ms` blocks → verify `lockedMidi` / `choirAnchorNote` NEVER locks onto `C#`, `D#`, `F#` and never flips to the wrong upper scale degree (`targetMidi[0]` stays `E4=64`, `F4=65`, `A4=69`).
  - Also test live key/scale switch (C Major → D Major while locked on `C4`): verify `lockedMidi` / `choirAnchorNote` re-snaps cleanly to a valid D-Major degree without hanging or producing off-scale targets.
- **`H31` — Attack-Overshoot Slope Gate (`df0/dt` Wait-for-Landing):**
  - Simulate a realistic hard vocal attack after `100 ms` silence: starts at `C4 + 135 ct` (`61.35`, inside `D4` Voronoi zone!) and falls linearly at `-2.5 ct/ms` over `55 ms` to `C4` (`60.0`), then holds `C4` for `150 ms`.
  - Verify `lockedMidi` NEVER transiently locks onto `D4 (62)` and lands directly on `C4 (60)` (`targetMidi[0] == 64`), for both `3rd Above` and `SATB Choir`.
  - Also test the `55 ms` max-wait cap: a slow continuous slide lasting `120 ms` MUST still commit by `<= 60 ms` (never starves/hangs).
  - Also test a steady legato downward dip (`D4` falling at `-2 ct/ms` across `61.4`): directional veto prevents upward lock while falling, while a real upward step `C4 → D4` commits normally (`<= 35 ms`).
- **`H32` — Smooth Relative Interval Tracking (`Pitch Snap = 0 %` & `50 %`):**
  - C Major, `3rd Above`, `Portamento = Off`, `Glide = 0 ms`, `Pitch Snap = 0 %`:
    - Step `C4 (60.0)` (`+4 st`) → `D4 (62.0)` (`+3 st`) via legato: verify output pitch has NO single-block jump `> 25 ct`, smoothly glides the interval from `+4` to `+3` over `~25 ms` (within `0.05 st` of `+3` after `150 ms`), and `f_harm / f_lead` tracks continuous vibrato (`±35 ct` @ `6 Hz`) with `< 1 ct` error.
    - Fresh phrase after `100 ms` pause jumping `C4 (60.0)` → `G4 (67.0)` at `Pitch Snap = 0 %`: verify zero backward jump to the old C4 phrase's target during the `24 ms` onset window (`outPitch >= 69.0` throughout, never drops back to `64.0`).
  - Verify `Pitch Snap = 100 %` on the exact same transition stays strictly equal-temperament quantized (`targetMidi` exact, `0 ct` residual).
- **`H33` — `MIDI Chord` Bit-Identity Guard:**
  - Verify `MIDI Chord` (`isChordGrid == 1`, `C Major triad`, both `3rd Above` and `SATB Choir`) retains exact pre-WP-117 chromatic anchor/hysteresis and `±1 st` clamp behavior, unaffected by S1/S2/S3.
- **`H34` — NaN/Inf, Extreme Pitch, Degenerate Mask & RT-Guard Stress:**
  - Feed `NAN`, `INFINITY`, `-20.0f`, `140.0f`, `dtMs = 0.0f`, `dtMs = -5.0f`, `gridMask = 0` under `pl_rt_guard` → all outputs finite, factors in `[0.125, 16.0]`, 0 allocations/locks.

### 3. Real-WAV Verification Check (in `tmp/`, NOT committed)
Before committing, compile and run a small verification check in `tmp/` against the 6 vocal WAVs in `datasets/` (comparing `main` vs. the new `pl_harmony` on `Nicolas Vocal A2 hard attack.wav`, `Nicolas Bah Staccato Legato.wav`, `Nicolas German Vocal Line 1.wav`, `Nicolas Amazing Grace.wav`, `Nicolas Melisma.wav`) and include the before/after table in the final report!

---

## Verification Gate (All Must Pass Before Reporting Done)

1. `make test` — **100 % green** (all core + DPF tests, including updated `harmony_test` H1–H34).
2. `make test-dpf` — **3/3 green** under ASan/UBSan.
3. `make` — Release build of all 4 DPF artifacts (`CLAP`, `LV2`, `VST3`, `Standalone`), **0 warnings** on own code.
4. `python3 scripts/gen_parameters_doc.py --check && python3 tests/ui_param_coverage.py` — **103/103 green**.
5. `./scripts/ci.sh` — Full CI green (core, full DPF, ASan, TSan, `engine_stability` with `NN=1`, `0` warnings).
6. `git status` & `git diff --stat` — verify ONLY `src/core/pl_harmony.h`, `src/core/pl_harmony.c`, and `tests/harmony_test.c` are modified (zero untracked files outside `tmp/`, zero baseline file edits, zero edits to `docs/STATUS.md`, `ROADMAP.md`, or `OPEN_TOPICS.md` — docs are maintained by the reviewer on merge).
7. Commit cleanly on `feat/wp117-scale-tracking` (no `git push`).
