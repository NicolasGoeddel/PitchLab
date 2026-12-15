# WP-114 — Audio Freeze / Playable Vocal Synth & Voice ADSR Envelope

## Context & Goal

Turn PitchLab into a zero-latency, live-playable **Vocal Synth & Seamless Phrase Looper** while preserving 100 % compatibility with all 5 pitch engines (`Phase Vocoder`, `PSOLA`, `Pitch-Sync FFT`, `WSOLA`, `Multi-Res FFT`), all 7 pitch modes (`Free`, `Sidechain`, `MIDI Mono`, `MIDI Poly`, `Scale`, `MIDI Chord`, `Fixed Stack`), Formants (`Classic LPC`, `Cepstrum LPC`, `NN`, `Cepstrum`), `Voice Character`, and the 16-voice `Humanizer`.

**Core architecture decision (approved by user):**
Place the freeze/looper module **upfront before the pitch/formant/humanizer chain** (`PL_Freeze` in `pl_instance`), feeding the frozen loop into the wet engine and pitch detector while keeping the **Dry signal on the live microphone** (`in[0]`) so the performer can sing live over a frozen choir/pad (or set `Dry/Wet = 100 %` for a pure playable vocal synth). Combine this with:
- **Automatic capture level normalization (`Auto Level`)** so quiet and loud captured vowels play at a consistent synth level,
- **Two musical capture/loop families** on one pre-allocated 8-second double buffer:
  - **Tone modes** (short vowel freeze: `Ping-Pong` default + `Phase Loop` forward correlation-aligned),
  - **Phrase modes** (up to 8 s seamless loop: `Hold Rec` default — hold to record, release to loop — plus `Retro` retrospective capture of the last `0.5..8.0 s`),
- **Full per-voice ADSR envelope** (`Attack / Decay / Sustain / Release`) in `PL_VoicePool` for MIDI notes (`MIDI Mono` / `MIDI Poly`) so frozen sustained tones play like an expressive vocal synthesizer rather than an abrupt organ,
- **Dedicated Freeze control & flexible MIDI routing:** host-automatable `Freeze` toggle, selectable `Sustain Pedal (CC64)` role in `MIDI & Expr` (`Hold Notes` default / `Freeze Hold` / `Freeze Latch`), and an optional dedicated `Freeze MIDI CC` (`Off` or `CC 1..119`).

**Explicitly out of scope for WP-114 (parked for future work / discarded):**
- **Polyphonic 3-stage syllable sampler ("Ba-aaah": Attack + Sustain Loop + Release per voice):** deferred as a potential Stage-2 follow-up package (requires per-voice playheads and per-voice LPC history inside `pl_poly_engine`).
- **Dual-slot Vowel Morph (A ↔ B):** deferred as a future follow-up idea.
- **Overdub looping & Preset sample export:** explicitly rejected by user (belongs to external loopers/samplers).

**Hard real-time & quality invariants:**
- **0 ms (0 samples) extra latency** — reported latency (`pl_instance_latency`) and dry PDC remain unchanged across all 5 motors and 7 modes; no engine rebuild or swap when toggling Freeze or changing ADSR.
- **100 % bit-identical bypass** at default parameter values (`freezeActive = Off`, `sustainMode = Hold Notes`, `freezeMidiCc = Off`, `envAttackMs = 0`, `envDecayMs = 0`, `envSustainPct = 100 %`, `envReleaseMs = 20 ms`). All existing audio goldens (`offline_render.txt`, `instance_render.txt`, `ab_null`) and all 112 existing core tests must stay bit-identically green.
- **Zero audio-thread allocations, locks, logs, or large `memcpy` spikes:** double-buffered pointer swap (`O(1)`) on capture; phase-alignment correlation runs in `< 20 µs` once per capture edge; RMS normalization reads a pre-accumulated 128-sample block-energy ring (`< 3 µs`).
- **Zero NaN/Inf/Denormal leaks** across all sample rates (`44.1 / 48 / 88.2 / 96 kHz`) and block sizes (`1 / 64 / 128 / 256 / 512 / 1024`).

---

## Hard Constraints (`AGENTS.md`)

- **Branch:** Implement on a dedicated feature branch `feat/wp114-audio-freeze` branched from `main`. Do **not** merge to `main` and do **not** `git push`.
- **Forbidden:** No `-march=native` / `-ffast-math`; never touch `datasets/`, `build-dg/`, `third_party/`, or audio baseline files in `tests/baseline/*` (the **only** authorized baseline update is appending the 11 new parameter lines at the end of `tests/baseline/params_golden.txt`).
- **Scope is scope:** Do not modify any of the 5 pitch motors' core synthesis math (`sparta_pitch_shift.c`, `pl_psola.c`, `pl_psync.c`, `pl_wsola.c`, `pl_multires.c`, `pl_lpc.c`), no unrelated refactors, no new factory presets, no extra host parameters beyond the 11 specified below (`84 → 95`).
- **Pure C11 in `src/dsp/` and `src/core/`:** No C++, no DPF/ImGui includes, public symbols prefixed with `pl_`.
- **Do NOT commit anything from `tmp/`.**

---

## Architecture & File-by-File Plan

### 1. New Pure-C11 DSP Module: `src/dsp/pl_freeze.h` & `src/dsp/pl_freeze.c`

Self-contained, RT-safe audio freeze & seamless loop engine with public prefix `pl_freeze_`.

**Constants (`src/dsp/pl_freeze.h`):**
```c
#define PL_FREEZE_MAX_SEC             ( 8.0 )
#define PL_FREEZE_TONE_MS             ( 250.0f )  /* default vowel capture window */
#define PL_FREEZE_TONE_LOOKBACK_MS    ( 350.0f )  /* fallback lookback if tail dipped */
#define PL_FREEZE_MIN_PHRASE_MS       ( 100.0f )  /* minimum hold-rec duration */
#define PL_FREEZE_ENGAGE_XFADE_MS     ( 15.0f )   /* click-free Live <-> Frozen blend */
#define PL_FREEZE_MIN_XFADE_MS        ( 5.0f )
#define PL_FREEZE_MAX_XFADE_MS        ( 250.0f )
#define PL_FREEZE_AUTO_TARGET_RMS     ( 0.12589254f ) /* -18 dBFS */
#define PL_FREEZE_AUTO_NOISE_FLOOR    ( 0.002f )      /* -54 dBFS: do not boost silence */
#define PL_FREEZE_AUTO_GAIN_MIN       ( 0.25f )       /* -12 dB */
#define PL_FREEZE_AUTO_GAIN_MAX       ( 8.0f )        /* +18 dB */
#define PL_FREEZE_AUTO_PEAK_CEIL      ( 0.89125f )    /* -1 dBFS safety cap */
#define PL_FREEZE_RMS_BLOCK           ( 128 )

typedef enum {
    PL_FREEZE_MODE_TONE_PINGPONG = 0, /* Default: smooth forward/backward vowel pad */
    PL_FREEZE_MODE_TONE_PHASE    = 1, /* Forward phase-aligned vowel loop */
    PL_FREEZE_MODE_PHRASE_REC    = 2, /* Hold-to-record seamless phrase loop (up to 8 s) */
    PL_FREEZE_MODE_PHRASE_RETRO  = 3, /* Retrospective seamless phrase loop (0.5..8 s) */
    PL_FREEZE_MODE_COUNT         = 4
} PL_FreezeMode;

typedef enum {
    PL_FREEZE_STATE_LIVE      = 0,
    PL_FREEZE_STATE_RECORDING = 1,
    PL_FREEZE_STATE_FROZEN    = 2
} PL_FreezeState;
```

**Public API (`src/dsp/pl_freeze.h`):**
```c
typedef struct PL_Freeze PL_Freeze;

/* Control-Thread (allocation only here). */
PL_Freeze* pl_freeze_create(void);
void       pl_freeze_destroy(PL_Freeze** f);
int        pl_freeze_prepare(PL_Freeze* f, double sampleRate);
void       pl_freeze_reset(PL_Freeze* f);

/* Configuration (Audio-Thread or Control-Thread, allocation-/lock-free). */
void pl_freeze_set_mode(PL_Freeze* f, int mode);
void pl_freeze_set_phrase_sec(PL_Freeze* f, float sec);   /* 0.5..8.0 s */
void pl_freeze_set_xfade_ms(PL_Freeze* f, float ms);      /* 5..250 ms */
void pl_freeze_set_auto_level(PL_Freeze* f, int enabled); /* 0/1 */

/* Transport / Capture triggers (Audio-Thread, allocation-/lock-free).
 *  - capture_retro : immediately captures from liveBuf (Tone or Phrase Retro)
 *                    and transitions to PL_FREEZE_STATE_FROZEN.
 *  - record_start  : enters PL_FREEZE_STATE_RECORDING (Phrase Hold Rec).
 *  - record_stop   : finishes recording; if recorded >= PL_FREEZE_MIN_PHRASE_MS,
 *                    commits seamless loop and enters FROZEN; otherwise returns
 *                    to LIVE (short tap = clean stop/unfreeze).
 *  - unfreeze      : crossfades smoothly back to LIVE over 15 ms. */
void pl_freeze_capture_retro(PL_Freeze* f);
void pl_freeze_record_start(PL_Freeze* f);
void pl_freeze_record_stop(PL_Freeze* f);
void pl_freeze_unfreeze(PL_Freeze* f);

/* Process one mono block (Audio-Thread, allocation-/lock-free).
 *  - liveIn  : sanitized input_1 samples [nSamples].
 *  - wetOut  : destination buffer [nSamples] (may alias liveIn only if needed,
 *              prefer separate freezeScratch in pl_instance).
 *  - Returns 1 if freeze output is actively contributing (FROZEN or fading out
 *    to LIVE), 0 if strictly LIVE (wetOut[i] == liveIn[i] bit-identically). */
int pl_freeze_process(PL_Freeze* f, const float* liveIn, float* wetOut,
                      int nSamples);

/* Diagnostics / Telemetry (Audio-Thread or relaxed atomic reads). */
int   pl_freeze_get_state(const PL_Freeze* f);        /* PL_FreezeState */
float pl_freeze_get_loop_sec(const PL_Freeze* f);     /* active loop or rec len */
float pl_freeze_get_play_pos01(const PL_Freeze* f);   /* normalized 0..1 playhead */
float pl_freeze_get_norm_gain(const PL_Freeze* f);    /* applied auto-level gain */
```

**Internal DSP Specification (`src/dsp/pl_freeze.c`):**
1. **Double-buffered zero-copy storage (allocated once in `prepare()`):**
   - `cap = (int)ceil(PL_FREEZE_MAX_SEC * sr) + 256` (e.g. `384,256` floats @ 48 kHz ≈ 1.54 MB per buffer; two buffers `bufA`, `bufB` ≈ 3.07 MB total).
   - `liveBuf` continuously records `liveIn` as a circular buffer (`liveWritePos`, `liveFilled` clamped to `cap`).
   - Also maintain a lightweight per-128-sample block-energy + peak ring (`liveRmsSq[]`, `livePeak[]`, length `cap / 128 + 2` ≈ 3004 floats each, ~24 KB) updated every 128 samples, plus partial accumulator for the current block.
   - On capture (`capture_retro` or `record_stop`):
     - **O(1) pointer swap** (`float* tmp = f->liveBuf; f->liveBuf = f->playBuf; f->playBuf = tmp;`) — **zero `memcpy` in the audio callback!**
     - Reset `liveWritePos = 0`, `liveFilled = 0`, and live energy accumulators so the newly active `liveBuf` immediately begins warming up with fresh live input.
2. **Retrospective Tone Capture (`TONE_PINGPONG` / `TONE_PHASE`):**
   - Desired window `winLen = clamp(round(PL_FREEZE_TONE_MS * 0.001 * sr), 512, liveFilled)`.
   - **Tail-dip protection:** inspect the last ~350 ms in the block-energy ring. If the most recent 30 ms dropped below `0.35 ×` the peak block RMS of the preceding 300 ms (singer already started fading out or breathing as they pressed Freeze), shift the capture end backwards to the last strong vowel block (still within `liveFilled`) so we capture the clean vowel core instead of silence/breath.
   - Store ring-indexed start offset `loopOrigin` and length `loopLen` in `playBuf` (all reads wrap modulo `cap` via a helper `play_at(f, idx)` — again avoiding any buffer rotation or `memcpy`).
3. **Hold-to-Record Capture (`PHRASE_REC`):**
   - `record_start()`: sets `state = PL_FREEZE_STATE_RECORDING`, resets `recStartPos = liveWritePos`, `recLen = 0`. While recording, `wetOut[i] = liveIn[i]` (or crossfades smoothly from any prior frozen loop to live over 15 ms). If `recLen` reaches `cap - 256` (8.0 s), automatically commits the loop (`record_stop()`).
   - `record_stop()`: if `recLen < round(PL_FREEZE_MIN_PHRASE_MS * 0.001 * sr)` → cancels to `LIVE` (making a quick tap a clean Unfreeze!). Otherwise swaps `liveBuf <-> playBuf`, sets `loopOrigin = recStartPos`, `loopLen = recLen`, runs phase alignment & auto-level, and enters `FROZEN`.
4. **Retrospective Phrase Capture (`PHRASE_RETRO`):**
   - Captures `min(round(phraseSec * sr), liveFilled)` ending at `liveWritePos` (if `liveFilled < MIN_PHRASE`, cancels cleanly to `LIVE`).
5. **Phase-Aligned Loop Seam (`TONE_PHASE`, `PHRASE_REC`, `PHRASE_RETRO`):**
   - Effective crossfade length `xfLen = clamp(round(xfadeMs * 0.001 * sr), 64, loopLen / 3)`.
   - Nominal wrap point: `nomPeriod = loopLen - xfLen`.
   - Search lag `delta` in `[-searchMax, +searchMax]` where `searchMax = min(round(0.020 * sr), loopLen / 6)` (covers pitch periods down to 50 Hz; keep `nomPeriod + delta >= xfLen` and `nomPeriod + delta + xfLen <= loopLen`).
   - Correlation template: `C = 256` samples right after `loopOrigin` (at loop start).
   - **Fast 2-stage search (deterministic, `< 15 µs`):**
     - Coarse pass: step 4 samples (`64`-sample dot product normalized by energy `dot / sqrt(eA * eB + 1e-12f)`).
     - Fine pass: refine `±4` samples around best coarse lag at stride 1.
   - Commit `effPeriod = nomPeriod + bestDelta`.
   - Playback (`playPhase` in `[0, effPeriod)`):
     - In `[0, effPeriod - xfLen)`: `s = play_at(playPhase)`.
     - In `[effPeriod - xfLen, effPeriod)`: equal-power crossfade `u = (playPhase - (effPeriod - xfLen)) / xfLen` (`0..1`), `wOut = cosf(0.5f * PI * u)`, `wIn = sinf(0.5f * PI * u)`, `s = play_at(playPhase) * wOut + play_at(playPhase - effPeriod + xfLen? -> NO, exact math: at start of xfade u=0, outgoing is at effPeriod-xfLen and incoming is at 0! Wait: verify continuity!)`:
       - **EXACT CONTINUITY CHECK:**
         - At `playPhase = effPeriod - xfLen` (`u = 0`): outgoing = `play_at(effPeriod - xfLen)`, incoming = `play_at(0)` weighted by `sin(0) = 0`. Output = `play_at(effPeriod - xfLen)` (continuous with previous sample `effPeriod - xfLen - 1`!).
         - At `playPhase = effPeriod - 1` (`u → 1`): outgoing = `play_at(effPeriod - 1)` weighted by `cos(pi/2) → 0`, incoming = `play_at(xfLen - 1)` weighted by `sin(pi/2) → 1`.
         - Next sample wraps `playPhase` to **`xfLen`** (NOT `0`!): so the next sample is `play_at(xfLen)`, **100 % sample-exact continuous** with `play_at(xfLen - 1)`!
         - And the correlation template `C` compares `play_at(0 .. C-1)` against `play_at(effPeriod - xfLen .. effPeriod - xfLen + C-1)` (or centered at `effPeriod - xfLen/2` vs `xfLen/2`) so the two waveforms are **strictly in phase across the entire crossfade**!
       - **Write a dedicated continuity & phase-coherence unit test for this exact wraparound!**
6. **Ping-Pong Playback (`TONE_PINGPONG`):**
   - Plays forward from `xfLen` to `loopLen - xfLen`, then blends smoothly into the reversed pass over `xfLen` samples (`cos/sin` equal-power), plays backward to `xfLen`, blends back into forward, etc.
   - At `u = 0` (turnaround start): `fwd` at `loopLen - xfLen` (`cos = 1`), `rev` at `loopLen - 1` (`sin = 0`). At `u → 1`: `fwd` fades to `0`, `rev` reaches `loopLen - xfLen` (`sin → 1`), then continues backward `loopLen - xfLen - 1, ...` — 100 % continuous, zero clicks, zero periodic timbre jumps!
7. **Auto-Level Gain:**
   - Compute loop RMS (`rms`) and peak (`peak`) from the captured region's energy ring entries (or fallback scan of at most `1024` evenly strided samples if `loopLen < 256`).
   - If `autoLevel && rms >= PL_FREEZE_AUTO_NOISE_FLOOR`:
     - `g = clamp(PL_FREEZE_AUTO_TARGET_RMS / rms, PL_FREEZE_AUTO_GAIN_MIN, PL_FREEZE_AUTO_GAIN_MAX)`
     - If `peak * g > PL_FREEZE_AUTO_PEAK_CEIL`: `g = PL_FREEZE_AUTO_PEAK_CEIL / peak`
   - Else: `g = 1.0f`.
   - Note: toggling `autoLevel` live while already frozen smoothly slews `curNormGain` (`tau = 20 ms`) between `1.0f` and `computedNormGain` so toggling it never clicks!
8. **Live ↔ Frozen Crossfade (`15 ms`):**
   - `mixEnv` smoothly ramps `0 → 1` on entering `FROZEN` and `1 → 0` on `unfreeze()` / `record_start()` over `PL_FREEZE_ENGAGE_XFADE_MS` (`15 ms`, equal-power or raised-cosine).
   - While `state == LIVE && mixEnv <= 0.0f`: copy `wetOut[i] = liveIn[i]` (exact bit-identity) and return `0`.
   - Sanitize outputs against NaN/Inf/denormals (`< 1e-20f → 0`).
- **CMake registration:** Add `src/dsp/pl_freeze.c` to `pl_dsp` in [`CMakeLists.txt`](../CMakeLists.txt).

---

### 2. Per-Voice ADSR Envelope in `PL_VoicePool` (`src/dsp/pl_voice_pool.{h,c}`)

Add a clean, click-free, MIDI-note ADSR envelope that is **100 % bit-identical** at its default settings (`A = 0 ms, D = 0 ms, S = 100 %, R = 20 ms`).

**New fields in `PL_VoicePool` (atomic mirrors, set from any thread, no rebuild):**
- `PL_ATOMIC_FLOAT envAttackMs;`  (default `0.0f`, range `0..2000 ms`)
- `PL_ATOMIC_FLOAT envDecayMs;`   (default `0.0f`, range `0..2000 ms`)
- `PL_ATOMIC_FLOAT envSustainPct;` (default `100.0f`, range `0..100 %`)
- `PL_ATOMIC_FLOAT envReleaseMs;` (default `20.0f`, range `20..4000 ms`)

**New fields in `PL_Voice`:**
- `int   envStage;`      (`PL_ENV_LEGACY = 0`, `PL_ENV_ATTACK = 1`, `PL_ENV_DECAY = 2`, `PL_ENV_SUSTAIN = 3`, `PL_ENV_RELEASE = 4`)
- `float envRelStart;`   (gain at release start, for smooth release curve)
- `float envRelStep;`    (per-sample decrement or exponential coeff)
- `int   isHeldVoice;`   (`1` for `hold_note` / `set_harmony_voices` in `Free`/`Sidechain`/`Scale`/`Chord`/`Fixed Stack`; `0` for MIDI `note_on` voices)

**Behavior Specification:**
1. **Bit-identical bypass check (`pool_env_is_default(pool)`):**
   True when `envAttackMs <= 0.5f && envDecayMs <= 0.5f && envSustainPct >= 99.5f && fabsf(envReleaseMs - 20.0f) <= 0.5f`.
   When true — **OR** when `vo->isHeldVoice != 0` — the voice runs the **exact existing `PL_VOICE_ACTIVE` / `PL_VOICE_RELEASING` logic untouched** (`100 % bit-identical`).
2. **When ADSR is active on a MIDI note (`!vo->isHeldVoice`):**
   - **On `note_on` (and after `PRIMING` finishes, and after `STEALING` finishes):**
     - `vo->envStage = PL_ENV_ATTACK`, `vo->gain = 0.0f`.
     - If `envAttackMs > 0.5f`: linear ramp from `0.0` to `1.0` over `max(envAttackMs, 5.0f)` ms (smooth, predictable synth swell). If `envAttackMs <= 0.5f`: keep the existing `10 ms` (primed) / `85 ms` (cold) anti-click ramp.
     - Upon reaching `1.0f`: if `envDecayMs > 0.5f && sustain01 < 0.999f`, transition to `PL_ENV_DECAY`; else jump straight to `PL_ENV_SUSTAIN` (if `sustain01 < 0.999f`, use a 5 ms anti-click slew down to `sustain01`).
   - **`PL_ENV_DECAY`:** Smooth exponential-like approach (`vo->gain += decayCoef * (sustain01 - vo->gain)` with `tau = envDecayMs / 3.0`, snapping to `sustain01` within `1e-4f`) so the decay reaches ~95 % of `sustain01` in `envDecayMs`.
   - **`PL_ENV_SUSTAIN`:** Smoothly tracks live changes to `envSustainPct` (`tau = 10 ms`) so dragging the Sustain slider while holding a chord never clicks!
   - **On `note_off` (entering `PL_VOICE_RELEASING`):**
     - `vo->envStage = PL_ENV_RELEASE`.
     - Exponential decay from current `vo->gain` toward `0.0f` over `envReleaseMs` (`tau = envReleaseMs / 4.6`, reaches `-40 dB` in `envReleaseMs`, plus a linear floor decrement so it cleanly hits `0.0f` and transitions to `PL_VOICE_IDLE` in finite time `<= 1.15 * envReleaseMs` without hanging forever!).
   - **`PL_VOICE_STEALING`:** Always uses the fast `PL_STEAL_MS` (`20 ms`) fade-out so voice stealing never waits 4 seconds!
   - **Mono Legato Takeover (`note_takeover_vel`):** Does **not** re-trigger Attack (classic monophonic legato).
3. **Mirroring through `pl_poly_engine` and `pl_poly_swap`:**
   - `pl_poly_engine_set_env_adsr(eng, attackMs, decayMs, sustainPct, releaseMs)`
   - `pl_poly_swap_set_env_adsr(swap, attackMs, decayMs, sustainPct, releaseMs)` (mirrored for future rebuilds + live atomic forward to active/pending engines; no rebuild!).

---

### 3. Dry / Frozen-Wet Separation in `PL_PolyEngine` & `PL_PolySwap`

When Freeze is active, `in[0]` passed to `pl_poly_swap_process()` is the **frozen mono stream** (`freezeScratch`), while the **Dry delay ring** in `PL_Mix` must continue to receive the **live microphone** (`liveScratch`) so the user can sing live over their frozen choir/pad.

**Minimal, zero-overhead interface:**
- In `pl_poly_engine.h/.c`:
  - Add `void pl_poly_engine_set_dry_override(PL_PolyEngine* eng, const float* dryMono, int nSamples);`
  - Inside `pl_poly_engine_process()` sample loop: when `eng->dryOverride != NULL && s < eng->dryOverrideLen`, feed `dryVal = pl_poly_sanitize(eng->dryOverride[s])` to `pl_mix_push(eng->mix, ch, dryVal)` (instead of `raw[ch]`), while `inFIFO[0]` and Wet AGC continue reading `raw[0]` (the frozen stream).
  - Clear `eng->dryOverride = NULL; eng->dryOverrideLen = 0;` at the end of `pl_poly_engine_process()`.
- In `pl_poly_swap.h/.c`:
  - Add `void pl_poly_swap_set_dry_override(PL_PolySwap* s, const float* dryMono, int nSamples);`
  - Forward `dryOverride` to the active (and any crossfading pending) engine inside `pl_poly_swap_process()`, then clear it before returning.
- **When Freeze is OFF:** `dryOverride` is `NULL` → **zero extra work, 100 % bit-identical**!
- **Note for `MIDI_MONO`/`MIDI_POLY` MIDI-event sub-slicing in `pl_instance.c`:** Pass `s->liveDryScratch + pos` with slice length `len` right before each `engine_process()` call when Freeze is active!

---

### 4. Host Parameter Contract (`84 → 95`): `src/core/pl_params.{h,c}`

Append **11 new parameters** strictly at the **very end** of `PL_ParamId` in [`src/core/pl_params.h`](../src/core/pl_params.h) (indices `84..94`, `PL_PARAM_COUNT` becomes `95`). All existing IDs, indices, and choice lists remain untouched.

| Index | Enum ID | `id` | Label | Type | Range | Default | Step | Auto | Unit | Target | Choices |
|---:|---|---|---|---|---|---|---:|---:|---|---|---|
| 84 | `PL_PARAM_FREEZE_ACTIVE` | `freezeActive` | `Freeze` | `BOOL` | `0..1` | `0` | `1` | `1` | `""` | `POLY_ENGINE` | — |
| 85 | `PL_PARAM_FREEZE_MODE` | `freezeMode` | `Freeze Mode` | `CHOICE` | `0..3` | `0` | `1` | `0` | `""` | `POLY_ENGINE` | `Tone (Ping-Pong)`, `Tone (Phase Loop)`, `Phrase (Hold Rec)`, `Phrase (Retro)` |
| 86 | `PL_PARAM_FREEZE_PHRASE_SEC` | `freezePhraseSec` | `Retro Length` | `FLOAT` | `0.5..8.0` | `2.0` | `0.1` | `0` | `"s"` | `POLY_ENGINE` | — |
| 87 | `PL_PARAM_FREEZE_XFADE_MS` | `freezeXfadeMs` | `Loop Crossfade` | `FLOAT` | `5.0..250.0` | `40.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |
| 88 | `PL_PARAM_FREEZE_AUTO_LEVEL` | `freezeAutoLevel` | `Freeze Auto Level` | `BOOL` | `0..1` | `1` | `1` | `1` | `""` | `POLY_ENGINE` | — |
| 89 | `PL_PARAM_SUSTAIN_MODE` | `sustainMode` | `Sustain Pedal (CC64)` | `CHOICE` | `0..2` | `0` | `1` | `0` | `""` | `FACTOR_RESOLVER` | `Hold Notes`, `Freeze (Hold)`, `Freeze (Latch)` |
| 90 | `PL_PARAM_FREEZE_MIDI_CC` | `freezeMidiCc` | `Freeze MIDI CC` | `INT` | `0..119` | `0` | `1` | `0` | `""` | `FACTOR_RESOLVER` | — |
| 91 | `PL_PARAM_ENV_ATTACK_MS` | `envAttackMs` | `Env Attack` | `FLOAT` | `0.0..2000.0` | `0.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |
| 92 | `PL_PARAM_ENV_DECAY_MS` | `envDecayMs` | `Env Decay` | `FLOAT` | `0.0..2000.0` | `0.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |
| 93 | `PL_PARAM_ENV_SUSTAIN_PCT` | `envSustainPct` | `Env Sustain` | `FLOAT` | `0.0..100.0` | `100.0` | `1.0` | `1` | `"%"` | `POLY_ENGINE` | — |
| 94 | `PL_PARAM_ENV_RELEASE_MS` | `envReleaseMs` | `Env Release` | `FLOAT` | `20.0..4000.0` | `20.0` | `1.0` | `1` | `"ms"` | `POLY_ENGINE` | — |

- Update [`tests/baseline/params_golden.txt`](../tests/baseline/params_golden.txt) by appending the 11 lines at the bottom.
- Regenerate the generated section in [`docs/PARAMETERS.md`](../docs/PARAMETERS.md) via `python3 scripts/gen_parameters_doc.py` and document the new Freeze & ADSR section concisely.

---

### 5. Orchestration & MIDI Routing in `PL_Instance` (`src/core/pl_instance.{h,c}`)

1. **Generic MIDI CC support:**
   - Add `PL_MIDIIN_CC` to `PL_MidiInEventType` in `src/core/pl_instance.h` (`note = ccNumber 0..119`, `value = ccValue 0..127`).
   - Keep `CC1` (`MOD_WHEEL`), `CC64` (`SUSTAIN`), `CC120/123` (`ALL_NOTES_OFF`) on their existing event types; forward any other `0xB0` CC `0..119` in `PitchLabDpfPlugin.cpp::translateMidiIn()` as `PL_MIDIIN_CC`.
2. **`PL_Freeze` ownership & pre-allocated scratch buffers in `PL_Instance`:**
   - Add `PL_Freeze* freeze;`, `float* freezeScratch; int freezeScratchCap;`, `float* liveDryScratch; int liveDryScratchCap;` allocated in `pl_instance_prepare()`, freed in `pl_instance_destroy()`, reset in `pl_instance_reset()`.
   - Add lock-free atomic UI trigger bridge (for the UI hold-to-record button in `Phrase (Hold Rec)`):
     - `void pl_instance_freeze_ui_hold(PL_Instance* s, int down);` (relaxed atomic store, audio-thread edge-detected).
   - Add relaxed atomic UI telemetry fields in `PL_Instance` & `PL_UiState`:
     - `int freezeState;` (`0 = Live`, `1 = Recording`, `2 = Frozen`)
     - `float freezeLoopSec;`
     - `float freezePlayPos01;`
     - `float freezeNormGain;`
3. **Sustain (`CC64`) & `Freeze MIDI CC` arbitration (Audio-Thread, before detection & mode dispatch):**
   - Read `sustainMode` (`0 = Hold Notes`, `1 = Freeze Hold`, `2 = Freeze Latch`) and `freezeMidiCc` (`0 = Off`, `1..119`) from the block snapshot.
   - **Critical safety rule:** If `sustainMode != 0` (`CC64` is routed to Freeze), **consume `PL_MIDIIN_SUSTAIN` events** so they do **NOT** reach the note-sustain logic of `MIDI_MONO`, `MIDI_POLY`, or `MIDI Chord`! Also, if `sustainMode` switches away from `0` while `polySustainDown != 0`, release any currently sustained notes cleanly so no note can ever hang!
   - **Trigger edge handling (unified for `freezeActive` param edge, `CC64` when routed, `freezeMidiCc`, and UI hold trigger):**
     - **In `Tone (Ping-Pong)`, `Tone (Phase Loop)`, `Phrase (Retro)`:**
       - `Freeze Hold` pedal (`>= 64` rising → `pl_freeze_capture_retro()`; `< 64` falling → `pl_freeze_unfreeze()`).
       - `Freeze Latch` pedal or `freezeMidiCc` (`>= 64` rising edge → if currently `LIVE`, `capture_retro()`; if `FROZEN`, `unfreeze()`).
       - `freezeActive` host parameter (`0 → 1` rising edge → `capture_retro()`; `1 → 0` falling edge → `unfreeze()`).
     - **In `Phrase (Hold Rec)`:**
       - Pedal / `freezeMidiCc` / UI hold button:
         - Rising edge (`down = 1`) → `pl_freeze_record_start()`.
         - Falling edge (`down = 0`) → `pl_freeze_record_stop()` (commits seamless loop if `>= 100 ms`, or cleanly unfreezes on a quick tap `< 100 ms`!).
       - `freezeActive` host parameter (for DAW automation):
         - `0 → 1` edge when not recording/frozen → falls back gracefully to `capture_retro()` (last `freezePhraseSec` s) so DAW automation always produces sound.
         - `1 → 0` edge while `FROZEN` → `unfreeze()`.
4. **Audio Pipeline Order in `pl_instance_process()`:**
   1. Sanitize `in[0]` into `s->liveDryScratch[0..procN-1]` (exact live input).
   2. Run `freezeActiveNow = pl_freeze_process(s->freeze, s->liveDryScratch, s->freezeScratch, procN)`.
   3. **Feed `s->detector` (`Input 1` pitch detector) with `s->freezeScratch`** (when Freeze is OFF, `freezeScratch == liveDryScratch` bit-identically!).
   4. Pass `s->freezeScratch` as `segIn[0]` to the poly engine (`run_held_poly_block` and `MIDI_MONO`/`MIDI_POLY` slice loop).
   5. When `freezeActiveNow != 0`, call `pl_poly_swap_set_dry_override(s->polySwap, s->liveDryScratch + pos, len)` right before each `engine_process()` call so `PL_Mix`'s Dry delay ring stays on the live microphone while Wet processes the frozen loop!
   6. Note: when `freezeActiveNow == 0`, skip `set_dry_override` (remains `NULL`) so the entire path is 100 % bit-identical to pre-WP-114.
5. **Mirror ADSR parameters:**
   - Apply `envAttackMs`, `envDecayMs`, `envSustainPct`, `envReleaseMs` to `pl_poly_swap_set_env_adsr()` in `apply_parameter()` (live + resync) and block-locally from the snapshot if automated.

---

### 6. DPF Plugin & UI Integration (`hosts/dpf/`)

1. **[`hosts/dpf/PitchLabDpfPlugin.cpp`](../hosts/dpf/PitchLabDpfPlugin.cpp) & [`DpfTelemetryBridge.hpp`](../hosts/dpf/DpfTelemetryBridge.hpp):**
   - Forward generic MIDI CCs (`0..119`, other than `1/64/120/123`) as `PL_MIDIIN_CC` in `translateMidiIn()`.
   - Update `Plugin(PL_PARAM_COUNT, 0, 9)` comment and add `uiSetFreezeHold(bool down)` forwarding to `pl_instance_freeze_ui_hold()`.
   - Expose `freezeState`, `freezeLoopSec`, `freezePlayPos01`, `freezeNormGain` via `PL_UiState` (already polled by UI).
   - Keep `uiDeckTab` state clamping updated from `0..6` to `0..7` (`DeckCount - 1`).
2. **Quick Bar (`hosts/dpf/PitchLabDpfUIChrome.cpp`):**
   - Add a compact **`FREEZE`** button right next to the **Pitch/Offset** knob (user's suggested placement):
     - Shows `FREEZE` (idle), pulsing amber/red `REC 1.8s` (recording), or glowing cyan `FROZEN` (playing loop).
     - In `Tone` / `Phrase (Retro)`: click toggles `PL_PARAM_FREEZE_ACTIVE` via `setParamValue()`.
     - In `Phrase (Hold Rec)`: holding mouse button down calls `plugin->uiSetFreezeHold(true)` and releasing calls `plugin->uiSetFreezeHold(false)` (short tap while frozen stops cleanly).
   - Keep Quick Bar clean down to `760 px` minimum window width (verify via screenshot).
   - On Signal Chain Card 0 (`Input`), show a small `FROZEN` (cyan) or `REC` (amber) status badge when active.
3. **New Deck Tab `DeckFreeze = 7` (`hosts/dpf/PitchLabDpfUIDeckFreeze.cpp`):**
   - Appended at index `7` (so saved `uiDeckTab` states `0..6` stay valid!), label `"Freeze & Env"` / short `"Freeze"`.
   - **Left Card — `Audio Freeze / Vocal Synth`:**
     - `Freeze` toggle (`PL_PARAM_FREEZE_ACTIVE`) + live state badge (`LIVE` / `REC 2.3 s` / `FROZEN 0.25 s`, auto-level dB readout, plus a compact animated playhead progress bar!).
     - `Freeze Mode` (`PL_PARAM_FREEZE_MODE`),
     - `Retro Length` (`PL_PARAM_FREEZE_PHRASE_SEC`, enabled in `Phrase (Retro)`),
     - `Loop Crossfade` (`PL_PARAM_FREEZE_XFADE_MS`),
     - `Freeze Auto Level` (`PL_PARAM_FREEZE_AUTO_LEVEL`).
   - **Right Card — `Voice Envelope (ADSR)`:**
     - `Env Attack` (`PL_PARAM_ENV_ATTACK_MS`),
     - `Env Decay` (`PL_PARAM_ENV_DECAY_MS`),
     - `Env Sustain` (`PL_PARAM_ENV_SUSTAIN_PCT`),
     - `Env Release` (`PL_PARAM_ENV_RELEASE_MS`),
     - Compact live ADSR curve preview drawing (`ImDrawList`, 0 % audio CPU) + note that ADSR shapes MIDI notes (`MIDI Mono` / `MIDI Poly`) while leaving `Free`/`Scale`/`Chord`/`Fixed Stack` unaffected.
4. **`MIDI & Expr` Deck (`hosts/dpf/PitchLabDpfUIDeckCore.cpp`):**
   - Add `Sustain Pedal (CC64)` (`PL_PARAM_SUSTAIN_MODE`) and `Freeze MIDI CC` (`PL_PARAM_FREEZE_MIDI_CC`, formatted as `"Off"` at `0`, `"CC %d"` otherwise) to the left `MIDI-In Expression` card.
5. **Help, CMake & Parameter Coverage:**
   - Add rich help entries for all 11 new parameters and the `Freeze & Env` tab in `hosts/dpf/PitchLabDpfUIHelp.cpp`.
   - Add `PitchLabDpfUIDeckFreeze.cpp` to `hosts/dpf/CMakeLists.txt` AND `DPF_UI_FILES` in [`tests/ui_param_coverage.py`](../tests/ui_param_coverage.py) (must verify **95/95** coverage!).
   - Update `paramValueText()` in `PitchLabDpfUIControls.cpp` so `PL_PARAM_FREEZE_MIDI_CC == 0` formats as `"Off"` and `1..119` as `"CC %d"`.

---

## Verification & Test Plan (Mandatory Gate)

1. **New C11 Unit & Integration Test: `tests/freeze_test.c` (`pl_freeze_test`, ctest label `core`):**
   - `F1`: Bit-identical bypass (`Freeze = Off` produces exact bit-for-bit `wetOut == liveIn` and returns `0`).
   - `F2`: `Tone (Ping-Pong)` continuity & click-free wraparound (220 Hz vowel/sine captured, run for 3 seconds: zero NaN/Inf, max sample-to-sample jump matches continuous signal, no amplitude drop > 1.5 dB at turnarounds, stable detected `f0` within ±10 cents).
   - `F3`: `Tone (Phase Loop)` phase-aligned correlation seam (220 Hz + harmonics captured at arbitrary phase: phase-aligned wraparound has no click / no dip > 1.5 dB, coherent spectrum).
   - `F4`: `Phrase (Hold Rec)` & `Phrase (Retro)` (record 1.5 s phrase, verify loop length, seamless wraparound, quick tap `< 100 ms` cancels/unfreezes, max 8 s auto-commit without buffer overflow).
   - `F5`: `Auto Level` normalization (quiet `-34 dBFS` tone boosted toward `-18 dBFS`; loud `-3 dBFS` tone attenuated without clipping; `-70 dBFS` silence stays unboosted at gain `1.0`).
   - `F6`: End-to-end `pl_instance` integration — **Dry stays live while Wet plays frozen** (`Dry/Wet = 50 %`, freeze 220 Hz tone, then switch live input to 0 / 440 Hz: Wet plays shifted MIDI chord of frozen 220 Hz, Dry outputs live input at exact PDC latency, reported latency unchanged = 0 extra samples!).
   - `F7`: `Sustain Pedal (CC64)` routing (`Hold Notes` holds MIDI notes as before; `Freeze Hold` & `Freeze Latch` control Freeze and do **not** stick MIDI notes; `Freeze MIDI CC` e.g. `CC66` controls Freeze while `CC64` still holds MIDI notes).
   - `F8`: Per-voice `ADSR` envelope (`MIDI Poly` with default ADSR is bit-identical to pre-WP-114; non-default `Attack = 150 ms, Decay = 150 ms, Sustain = 50 %, Release = 300 ms` shapes gain smoothly through A→D→S→R and cleanly returns voice to `IDLE`; `Free`/`Scale` held voices remain unaffected; voice stealing stays fast at 20 ms).
   - `F9`: Realtime stress & multi-SR (`44.1 / 48 / 96 kHz`, block sizes `1 / 64 / 512 / 1024`, rapid Freeze toggles + MIDI storm: zero RT-alloc traps, zero NaN/Inf).
2. **Existing Suite & Contract Checks:**
   - `make` (Release CLAP/LV2/VST3/Standalone builds cleanly with 0 warnings)
   - `make test` (all core tests + new `freeze_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` **95/95**, `offline_render`, `instance_render` 100 % green, audio goldens untouched)
   - `make test-dpf` (`dpf_adapter`, `dpf_presets`, `dpf_viz` 3/3 under ASan/UBSan)
   - ASan/UBSan & TSan run on `pl_freeze_test` (zero findings)
   - Visual UI verification screenshots at `1140×800` and `760×640` (Quick Bar `FREEZE` button beside Offset, `Freeze & Env` deck, `MIDI & Expr` sustain/CC controls — zero overlaps/clipping).
3. **Documentation Updates (part of WP-114):**
   - `docs/PARAMETERS.md` (regenerated table + Freeze & ADSR notes)
   - `docs/SIGNAL_PATHS.md` (document upfront Freeze pre-stage, live Dry split, detector feed, 0 ms latency, and per-voice ADSR)

---

## Future Follow-Ups (Explicitly Parked, NOT in WP-114)

- **Stage 2 — Polyphonic 3-Stage Syllable Sampler ("Ba-aaah"):** Per-voice playhead + automatic Attack/Loop/Release segmentation on Hold-to-Record + per-voice LPC frame lookup.
- **Vowel Morph (Slot A ↔ B):** Two captured vowel slots crossfaded via Mod-Wheel or macro knob.
- **Freeze + Digital Talkbox Synergy:** Combining a frozen vocal carrier with live sidechain formant transfer (`OPEN_TOPICS.md` #2).
