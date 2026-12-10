# Plan WP-96: Detector Sync (Lookahead) & Optional Wet-Attack-Swell

**Branch:** `feat/package-wp96-detector-sync-and-attack-swell` (branch off `main` after WP-95 `ff669a9`)
**Dependencies:** WP-95 (`pl_pitch_detect` Bass profile), WP-24/26 (`pl_mix`), WP-33 (`pl_poly_swap` reconfigure & single latency authority), WP-94 (`hosts/dpf` presets)
**Scope:** Solve the time-alignment mismatch between fast pitch-shifter motors (WSOLA ~29.2 ms, PSOLA ~13 ms) and pitch-detector convergence (~38–55 ms on E-Bass, ~30–45 ms on vocals) in detector-driven modes (`Target Note`, `Relative`, `Scale`, `MIDI Chord`) with two independent, user-selectable tools:
- **Part A — `Detector Sync` (Target-Latency Lookahead, `0..80 ms`, default `0 ms = Off`):** Pre-delays only the audio stream entering the pitch-shifter engine by `max(0, targetSyncSamples - motorBaseLatency)` while the pitch detector continues reading the undelayed live input. Keeps crisp harmonizer attacks 100 % intact, adds **0 ms** extra delay on already-slow motors (e.g. Phase Vocoder 88 ms), and keeps Dry/Wet 100 % sample-aligned via the single latency authority (`poly_latency` -> `pl_mix` & `pl_instance_latency`).
- **Part B — `Wet Attack Swell` (`0..60 ms`, default `0 ms = Off`, **0 samples extra latency**):** Ducks only the **Wet** harmonizer bus smoothly during detector-uncertainty transitions (`!detVoiced`, sharp pluck transient before pitch lock, brief WSOLA grain flush) in detector-driven pitch modes, then blooms back in via a C1 smoothstep ramp over `wetAttackSwellMs`. Dry remains 100 % untouched with 0 ms extra latency.
- **Part C — Host Parameter Wiring, DPF UI & Verification:** Append 2 new parameters strictly at the end of `PL_ParamId` (total **63**), update DPF UI (`Detection` deck), `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `params_golden.txt`, unit tests (`DS1..DS7`), and real-audio verification on Bass & Vocal riffs.

---

## 0. Step-0 Measurements (Baseline vs. Lookahead vs. Swell on `main` `ff669a9`)

Measured `PL_PolyEngine` (`WSOLA`, `Bass` profile, `25..756 Hz`, `Level Gate = -36 dBFS`, `Smoothing = 0.6x`, `Glide = 0 ms`, `Target Note C3 = 130.81 Hz`, `Dry/Wet = 100 %`) on real recordings (`tmp/wp96_wsola_sync_probe.c`, `tmp/wp96_sync_sweep.c`, `tmp/wp96_swell_probe.c`):

### 0.1 Exact Timing Gap Measured on `datasets/Bass Small Riff 1.wav`
- WSOLA reported latency: `1400 samples` = **`29.2 ms`** @ 48 kHz.
- Note transitions (`t_det - t_wsola_audio_out`):
  - **E2 (`t = 1.043 s`):** WSOLA outputs full-volume E2 at `1.069 s` (+26 ms) using old factor from E1 (`41.5 Hz -> 3.15x` = **257 Hz, +11.7 st wrong!**); detector confirms E2 at `1.096 s` (+53 ms) -> **27 ms wrong-pitch gap**.
  - **F#2 (`t = 1.389 s`):** WSOLA outputs F#2 at `1.405 s` (+16 ms) with old E2 factor; detector updates at `1.421 s` -> **16 ms gap**.
  - **A2 (`t = 1.683 s`):** WSOLA outputs A2 at `1.715 s` (+32 ms) with old F#2 factor; detector updates at `1.731 s` -> **16 ms gap**.

### 0.2 Measured Sweep — Part A (`Detector Sync` Target Latency)

| Recording | `0 ms` (Off, `29.2 ms`) `>0.75st / >1.5st / max` | `45 ms` (`+15.8 ms`) | `50 ms` (`+20.8 ms`) | `55 ms` (`+25.8 ms`) |
|---|---|---|---|---|
| `Bass Small Riff 1.wav` (Bass) | `33 / 10 / 12.04 st` | **`10 / 1 / 12.02 st`** *(at `+20.0 ms`: `7 / 0 / 0.88 st`)* | `10 / 5 / 12.03 st` | `11 / 11 / 12.15 st` *(overshoots into previous note tail!)* |
| `Bass Slow Riff.wav` (Bass) | `69 / 31 / 3.15 st` | `29 / 8 / 2.53 st` | `28 / 8 / 2.32 st` | **`25 / 0 / 1.37 st`** |
| `Bass Fast Riff.wav` (Bass) | `394 / 228 / 12.03 st` | `281 / 144` | `239 / 123` | **`217 / 98`** *(60 ms: `158 / 60`, -74 %)* |
| `Nicolas Vocal Riff.wav` (Vocal) | `518 / 178 / 16.96 st` | `347 / 95` | `227 / 69` | **`182 / 40 / 11.90 st`** *(-78 %)* |

*Key insight:* Because the optimal target depends on playing style and lowest note (`45–50 ms` for mid-bass, `55–65 ms` for deep B0/E1 or vocals, `0 ms` for live `Free`/`Fixed Root`), exposing **`Detector Sync`** as a continuous `0..80 ms` target-latency slider (`0 = Off`) follows `ROADMAP.md` §1 (*"Grenzen werden Regler"*) and avoids over-delaying any engine (`syncDelay = max(0, targetSamp - baseLat)` -> **0 ms extra on Phase Vocoder**!).

### 0.3 Measured Sweep — Part B (`Wet Attack Swell`, 0 ms Extra Latency)
On `datasets/Bass Small Riff 1.wav` (`sync = 0 ms`, WSOLA `29.2 ms`):
- `swell = 0 ms` (Off): `>0.75st = 33`, `>1.5st = 10`, **`maxErr = 12.04 st`**
- `swell = 15..25 ms`: `>0.75st = 27`, `>1.5st = 9`, **`maxErr = 1.79 st`** (all 12-semitone detached attack spikes eliminated at **0 ms extra latency**; remaining `<= 1.79 st` frames are smooth legato finger slides).

---

## 1. Strict Guardrails

- **Pure C11 in `src/dsp/` and `src/core/`:** No C++, no JUCE/DPF includes, no exceptions, no RTTI.
- **Audio-thread RT rules:** Zero allocations, zero locks, zero logging in `pl_poly_engine_process`, `pl_poly_swap_process`, and `pl_instance_process`. Preallocate `syncRing` in `pl_poly_engine_prepare()`.
- **Single latency authority (`AGENTS.md` / WP-23 / WP-33):**
  - `poly_latency(eng)` is the ONLY place where `syncDelaySamples` is added to engine latency.
  - `pl_mix` dry tap and `pl_instance_latency()` automatically consume `poly_latency(eng)` — NEVER duplicate latency math in UI, adapters, or `pl_instance.c`.
  - Changing `detectorSyncMs` changes latency -> MUST be non-automatable and applied as a reconfigure request on the Control/Service thread via `pl_poly_swap` (`desiredSeq++`), activating cleanly with a 15 ms crossfade.
- **No `-march=native`, no `-ffast-math`.**
- **Parameter contract (append-only, total 63 parameters):**
  Append the 2 new parameters strictly at the END of `PL_ParamId` (after `PL_PARAM_LEVEL_GATE_DB`, right before `PL_PARAM_COUNT`). NEVER reorder or rename existing IDs or choice indices:
  1. `PL_PARAM_DETECTOR_SYNC_MS`:
     - `id`: `"detectorSyncMs"`
     - `label`: `"Detector Sync"`
     - `type`: `PL_PARAM_FLOAT`
     - `min`: `0.0`, `max`: `80.0`, `def`: `0.0`, `step`: `1.0`, `automatable`: `0`
     - `choices`: `NULL`, `numChoices = 0`
     - `unit`: `"ms"`
     - `description`: `"Minimum target latency for detector-to-engine sync lookahead (0 ms = Off). Adds delay only when motor latency is lower."`
     - `group`: `"Detection"`
     - `target`: `PL_TARGET_POLY_ENGINE`
  2. `PL_PARAM_WET_ATTACK_SWELL_MS`:
     - `id`: `"wetAttackSwellMs"`
     - `label`: `"Wet Attack Swell"`
     - `type`: `PL_PARAM_FLOAT`
     - `min`: `0.0`, `max`: `60.0`, `def`: `0.0`, `step`: `1.0`, `automatable`: `1`
     - `choices`: `NULL`, `numChoices = 0`
     - `unit`: `"ms"`
     - `description`: `"Soft wet-only swell after pitch-detector attack transitions (0 ms = Off, 0 samples extra latency)."`
     - `group`: `"Detection"`
     - `target`: `PL_TARGET_POLY_ENGINE`
- **Bit-identity invariant at defaults (`detectorSyncMs = 0.0`, `wetAttackSwellMs = 0.0`):**
  - Both features MUST execute exact bypasses when `<= 0.0f`.
  - Verify **`git diff -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** is **completely empty**!
- **Regenerate `docs/PARAMETERS.md` via `scripts/gen_parameters_doc.py`, update `tests/baseline/params_golden.txt` (63 parameters), and update `docs/SIGNAL_PATHS.md`** (documenting the optional `syncRing` lookahead before `inFIFO` and the wet-only attack swell before `pl_mix`).
- **Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.**
- **Commit locally on `feat/package-wp96-detector-sync-and-attack-swell`; do NOT `git push`.**

---

## 2. Part A — Detector Sync (Lookahead) in `PL_PolyEngine` & `PL_PolySwap`

### 2.1 Public API (`src/dsp/pl_poly_engine.h`, `src/dsp/pl_poly_swap.h`)
In `pl_poly_engine.h`:
```c
#define PL_POLY_SYNC_MAX_MS      ( 80.0f )
#define PL_POLY_SWELL_MAX_MS     ( 60.0f )

void  pl_poly_engine_set_detector_sync_ms(PL_PolyEngine* eng, float syncMs);
float pl_poly_engine_get_detector_sync_ms(const PL_PolyEngine* eng);
int   pl_poly_engine_get_sync_delay_samples(const PL_PolyEngine* eng);
```
In `pl_poly_swap.h`:
```c
void  pl_poly_swap_set_detector_sync_ms(PL_PolySwap* s, float syncMs);
float pl_poly_swap_get_detector_sync_ms(const PL_PolySwap* s);
```

### 2.2 Latency Computation (`src/dsp/pl_poly_engine.c`)
Split `poly_latency(eng)` cleanly into base latency + sync pre-delay:
```c
static int poly_base_latency(const PL_PolyEngine* eng)
{
    int base;
    if (eng != NULL && (eng->motor == PL_VOICE_MOTOR_PSOLA
                        || eng->motor == PL_VOICE_MOTOR_PSYNC
                        || eng->motor == PL_VOICE_MOTOR_WSOLA
                        || eng->motor == PL_VOICE_MOTOR_MULTIRES)) {
        base = PL_POLY_FRAME_SIZE + poly_motor_delay(eng);
    } else {
        base = pl_latency_samples(poly_motor_delay(eng));
    }
    if (eng != NULL && eng->beatboxBypass != 0)
        base += pl_beatbox_sep_nominal_latency(eng->sampleRate);
    return base;
}

static int poly_sync_delay_samples(const PL_PolyEngine* eng)
{
    int base, target, extra, maxExtra;
    if (eng == NULL || !(eng->detectorSyncMs > 0.5f) || !(eng->sampleRate > 0.0))
        return 0;
    base = poly_base_latency(eng);
    target = (int)llround((double)eng->detectorSyncMs * 0.001 * eng->sampleRate);
    if (target <= base)
        return 0;
    extra = target - base;
    maxExtra = PL_MIX_MAX_LATENCY - base;
    if (maxExtra < 0)
        maxExtra = 0;
    if (extra > maxExtra)
        extra = maxExtra;
    if (eng->syncRingLen > 0 && extra >= eng->syncRingLen)
        extra = eng->syncRingLen - 1;
    return extra;
}

static int poly_latency(const PL_PolyEngine* eng)
{
    return poly_base_latency(eng) + poly_sync_delay_samples(eng);
}
```
*Invariant check:*
- At `detectorSyncMs = 0.0`: `poly_sync_delay_samples(eng) == 0`, so `poly_latency(eng)` is 100 % identical to `main`.
- At `detectorSyncMs = 50.0`, `48 kHz`:
  - WSOLA (`base = 1400 = 29.17 ms`): `extra = 1000 samples (+20.83 ms)` -> total `2400 samples (50.00 ms)`.
  - PSOLA (`base = 128 + ~624 = ~752`): `extra = ~1648 samples` -> total `2400 samples (50.00 ms)`.
  - Phase Vocoder `FFT=4096` (`base = 4224 = 88.0 ms`): `target (2400) <= base (4224)` -> `extra = 0` -> total `4224 samples (88.0 ms)`.
- At `192 kHz`, `detectorSyncMs = 80.0`: `target = 15360 <= PL_MIX_MAX_LATENCY (16512)` -> fits cleanly without modifying `PL_MIX_MAX_LATENCY`.

### 2.3 Preallocated `syncRing` Buffer & Audio Injection (`src/dsp/pl_poly_engine.c`)
- Add fields to `struct PL_PolyEngine`:
  - `float detectorSyncMs;` (configured via `set_detector_sync_ms`, effective on `prepare()` / swap rebuild)
  - `int syncDelaySamples;` (cached in `pl_poly_engine_prepare()` from `poly_sync_delay_samples(eng)`)
  - `float* syncRing;`
  - `int syncRingLen;` (power of 2 `>= max(256, next_pow2(ceil(0.080 * sr) + 16))` — allocated ONLY in `pl_poly_engine_prepare()`, freed in `destroy()`, zeroed in `reset()` and `prepare()`)
  - `int syncRingMask;`
  - `long long syncWritePos;`
- **Sample-loop injection (around line 1928 of `src/dsp/pl_poly_engine.c`):**
  ```c
  float fifoSample = 0.0f;
  if (inValid & 1u)
      fifoSample = raw[0];
  else if (nCh > 1 && (inValid & 2u))
      fifoSample = raw[1];

  if (eng->syncDelaySamples > 0 && eng->syncRing != NULL) {
      const int wIdx = (int)(eng->syncWritePos & (long long)eng->syncRingMask);
      const int rIdx = (int)((eng->syncWritePos - (long long)eng->syncDelaySamples)
                             & (long long)eng->syncRingMask);
      eng->syncRing[wIdx] = fifoSample;
      fifoSample = eng->syncRing[rIdx];
      eng->syncWritePos++;
  }
  eng->inFIFO[0][eng->fifoIdx] = fifoSample;
  ```
- **Why this placement is exact:**
  - `pl_pitch_detect_process()` in `pl_instance.c` ALREADY ran on undelayed `s->monoScratch` -> detector leads the audio by `syncDelaySamples`!
  - `pl_mix_push(eng->mix, dryMono)` pushes undelayed `raw[0]`, and `eng->mix` taps at `poly_latency(eng) = base + syncDelaySamples` -> Dry and Wet stay **sample-exact aligned** (`0`-sample impulse offset!).
  - Beatbox separation, Transient Bypass, LPC Formant, and all voices sit downstream of `eng->inFIFO[0]`, so `poly_motor_delay(eng)` (the delay *after* `inFIFO[0]`) needs ZERO change!

### 2.4 Swap-Layer Reconfigure Wiring (`src/dsp/pl_poly_swap.c`)
Mirror the exact `psyncWindowMs` pattern:
- Store `PL_POLY_ATOMIC_FLOAT detectorSyncMs;` (or `_Atomic int` rounded ms `0..80`, matching `step = 1.0`) and `activeDetectorSyncMs` on `PL_PolySwap`.
- `pl_poly_swap_set_detector_sync_ms(s, syncMs)`: clamp to `[0.0f, PL_POLY_SYNC_MAX_MS]`, snap `<= 0.5f` to `0.0f`; if changed (`fabsf(newVal - oldVal) > 0.25f`), store atomically and increment `desiredSeq` (`memory_order_release`) so the service thread builds a new engine with the updated `syncDelaySamples`, crossfades smoothly over 15 ms, and updates `pl_instance_latency()` atomically at swap activation!
- In `configure_engine()` (around `pl_poly_swap.c:309`): forward `pl_poly_engine_set_detector_sync_ms(e, syncMs)` BEFORE `pl_poly_engine_prepare()`.

---

## 3. Part B — Optional Wet-Attack-Swell (0 ms Extra Latency)

### 3.1 Public API (`src/dsp/pl_poly_engine.h`, `src/dsp/pl_poly_swap.h`)
In `pl_poly_engine.h`:
```c
void  pl_poly_engine_set_wet_attack_swell_ms(PL_PolyEngine* eng, float swellMs);
float pl_poly_engine_get_wet_attack_swell_ms(const PL_PolyEngine* eng);
void  pl_poly_engine_set_detector_driven(PL_PolyEngine* eng, int driven);
```
In `pl_poly_swap.h`:
```c
void  pl_poly_swap_set_wet_attack_swell_ms(PL_PolySwap* s, float swellMs);
float pl_poly_swap_get_wet_attack_swell_ms(const PL_PolySwap* s);
void  pl_poly_swap_set_detector_driven(PL_PolySwap* s, int driven);
```
*Note:* Both are live atomic scalars (ZERO rebuild, ZERO latency change!). Mirror to active + pending engine in `pl_poly_swap` (just like `choirBassDb` / `multiResSplitHz`).

### 3.2 When Is `detectorDriven` Active? (`src/core/pl_instance.c`)
In `pl_instance_process()` (once per block, from the block snapshot `pb`):
```c
const int detDriven = (src == PL_SRC_SCALE || src == PL_SRC_MIDI_CHORD
    || ((src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY)
        && ref != PL_REF_FIXED)) ? 1 : 0;
```
Forward `detDriven` via `pl_poly_swap_set_detector_driven(s->polySwap, detDriven)` (atomic relaxed store; no-op when unchanged).
*Effect:* In `Free`, `Sidechain`, and `MIDI Mono/Poly` with `Fixed Root`, `Wet Attack Swell` does NOT interfere with crisp fixed-interval attacks; it engages automatically whenever voice pitch factors depend on `detF0` (`Target Note`, `Relative`, `Scale`, `MIDI Chord`).

### 3.3 Sample-Accurate Swell Envelope (`src/dsp/pl_poly_engine.c`)
Add preallocated scalar state to `struct PL_PolyEngine` (initialized in `create()`, cleared in `prepare()` / `reset()`):
- `PL_ATOMIC_FLOAT wetAttackSwellMs;` (default `0.0f`)
- `PL_ATOMIC_INT detectorDriven;` (default `0`)
- `double swellPos;` (`0.0..1.0`, initialized to `1.0`)
- `double swellInFast;`, `double swellInSlow;` (5 ms & 50 ms squared-envelope followers)
- `double swellFastCoef;`, `double swellSlowCoef;` (computed in `prepare()` from `sampleRate`)
- `int swellPluckLeft;`, `int swellFlushLeft;` (sample counters)
- `int swellPrevVoiced;` (previous `detVoiced` state seen in `set_detected_f0_ex`)
- `int swellGotOnset;` (cleared after consuming per block)

In `pl_poly_engine_set_detected_f0_ex(eng, f0, voiced, onset)`:
- When `!eng->swellPrevVoiced && voiced`: set `eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);` (12 ms grain flush).
- When `onset && voiced`: set `eng->swellPluckLeft = 0;`, `eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);`, `eng->swellGotOnset = 1;`.
- Update `eng->swellPrevVoiced = (voiced && isfinite(f0) && f0 > 0.0f) ? 1 : 0;`.

In `pl_poly_engine_process()` (load `swellMs = PL_ATOMIC_LOAD_RLX(&eng->wetAttackSwellMs)` and `detDriven = PL_ATOMIC_LOAD_RLX(&eng->detectorDriven)` once per block):
- **Bypass invariant:** When `!(swellMs > 0.0f) || !detDriven`:
  - Snap `eng->swellPos = 1.0`, `eng->swellPluckLeft = 0`, `eng->swellFlushLeft = 0`, `eng->swellGotOnset = 0`, and skip ALL swell arithmetic (**100 % bit-identical** to `main`!).
- **Active path (`swellMs > 0.0f && detDriven`):**
  - Precompute per-block `duckStep = 1.0 / (0.004 * eng->sampleRate)` (4 ms down) and `riseStep = 1.0 / ((double)swellMs * 0.001 * eng->sampleRate)` and `pluckHold = (int)(0.030 * eng->sampleRate)` (30 ms max safety timeout).
  - Per sample `s` (applied to `wet[ch]` right AFTER `norm` and Beatbox/TB merge, BEFORE `pl_mix_mix_ch` — **Dry is NEVER touched!**):
    ```c
    const double sx = (double)((inValid & 1u) ? raw[0] : 0.0f);
    const double sx2 = sx * sx;
    int duck;
    double shaped;
    eng->swellInFast += eng->swellFastCoef * (sx2 - eng->swellInFast);
    eng->swellInSlow += eng->swellSlowCoef * (sx2 - eng->swellInSlow);
    if (eng->swellInFast < 1.0e-24) eng->swellInFast = 0.0;
    if (eng->swellInSlow < 1.0e-24) eng->swellInSlow = 0.0;
    if (eng->swellInFast > 4.0 * eng->swellInSlow
        && eng->swellInFast > 4.0e-4 && !eng->swellGotOnset) {
        eng->swellPluckLeft = pluckHold;
    }
    if (eng->swellPluckLeft > 0) eng->swellPluckLeft--;
    if (eng->swellFlushLeft > 0) eng->swellFlushLeft--;
    duck = (eng->detSeen && !eng->detVoiced)
        || (eng->swellPluckLeft > 0)
        || (eng->swellFlushLeft > 0);
    if (duck) {
        eng->swellPos -= duckStep;
        if (eng->swellPos < 0.0) eng->swellPos = 0.0;
    } else {
        eng->swellPos += riseStep;
        if (eng->swellPos > 1.0) eng->swellPos = 1.0;
    }
    shaped = eng->swellPos * eng->swellPos * (3.0 - 2.0 * eng->swellPos);
    for (ch = 0; ch < nCh; ch++)
        wet[ch] *= (float)shaped;
    ```
  - Clear `eng->swellGotOnset = 0;` at end of block.
  - *Note on `AUTO_AGC`:* Apply `shaped` AFTER `AUTO_AGC` norm (or freeze AGC while `eng->swellPos < 0.95`) so ducking Wet does NOT cause `AUTO_AGC` to pump gain upward during the swell! (**Important:** Add `eng->swellPos >= 0.95` to the `AUTO_AGC` update guard at `pl_poly_engine.c:2023`!)

---

## 4. Parameter Wiring, UI & Documentation

### 4.1 Core Parameters & Instance (`src/core/pl_params.{h,c}`, `src/core/pl_instance.c`)
- Append `PL_PARAM_DETECTOR_SYNC_MS` and `PL_PARAM_WET_ATTACK_SWELL_MS` at the end of `PL_ParamId` (total **63**).
- Wire both in `pl_instance.c`:
  - `apply_parameter()` (`PL_PARAM_DETECTOR_SYNC_MS` -> `pl_poly_swap_set_detector_sync_ms`, `PL_PARAM_WET_ATTACK_SWELL_MS` -> `pl_poly_swap_set_wet_attack_swell_ms`).
  - `pl_instance_prepare()` `RESYNC` list.
  - Per-block `detDriven` mirror in `pl_instance_process()`.

### 4.2 DPF Host & UI (`hosts/dpf/`)
- `hosts/dpf/PitchLabDpfPlugin.cpp`: update parameter count comment `61` -> `63`.
- `hosts/dpf/PitchLabDpfUI.cpp`:
  - Add tooltips in `paramHelp()` for `PL_PARAM_DETECTOR_SYNC_MS` and `PL_PARAM_WET_ATTACK_SWELL_MS`.
  - Add condition notes in `paramConditionText()`:
    - `PL_PARAM_DETECTOR_SYNC_MS`: `"Adds lookahead only when motor latency < target; 0 ms = Off"`
    - `PL_PARAM_WET_ATTACK_SWELL_MS`: `"0 ms extra latency; active in detector-tracked modes"`
  - Add both to `DeckDetection` in the Help modal list.
  - In `##detB` (`"Gating & Tracking"` card): add both sliders right below `Tracking Smoothing`:
    - `drawLabeledSlider("Detector Sync", PL_PARAM_DETECTOR_SYNC_MS, t.cyan, cw, "%.0f ms");`
    - `drawLabeledSlider("Wet Attack Swell", PL_PARAM_WET_ATTACK_SWELL_MS, t.cyan, cw, "%.0f ms");`
    - *(Verify card scrolling/fit cleanly at default and narrow sizes; `##detA` and `##detB` are already scrollable if compact.)*
  - **Quick-Presets (`Vocal`, `Bass`, `Whistle`, `Full`):** Do **NOT** overwrite `Detector Sync` or `Wet Attack Swell` on quick-preset clicks (keep them orthogonal, just like `Tuning (A4)`, so live players switching to `Bass` never receive unintended latency jumps).
  - Note: Also update the `##detA` badge `"0 smp audio latency"` if appropriate (or keep `"0 smp detect latency"` since the detector itself still has 0 audio latency, while `LATENCY` in the header always shows exact `pl_instance_latency()`!).
- `src/gui/PluginEditor.{h,cpp}`: add minimal JUCE parameter bindings for `ui_param_coverage` (63/63).

### 4.3 Contracts, Goldens & Docs
- Update `61 -> 63` assertions & expected tables in `tests/params_test.c`, `tests/dpf_adapter_test.cpp`, `tests/dpf_presets_test.cpp` (including roundtrip + backward-compat JSON load without the 2 new keys), `tests/state_test.c`.
- Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py` and update `tests/baseline/params_golden.txt`.
- Update `docs/SIGNAL_PATHS.md` to show optional `syncRing` pre-delay before `inFIFO` and optional wet-only `Attack Swell` before `PL_Mix`.

---

## 5. Verification & Acceptance Gates

### 5.1 New Deterministic Unit Test Target (`tests/detector_sync_test.c`, label `core`)
Add `pl_detector_sync_test` to `tests/CMakeLists.txt` (ctest label `core`):
1. **`DS1` — Neutral bit-identity (`0 ms / 0 ms`):** `PL_PolyEngine` with `detectorSyncMs = 0`, `wetAttackSwellMs = 0` is **100 % bit-identical** to a fresh default engine across WSOLA and Vocoder.
2. **`DS2` — Single latency authority & smart motor cap:**
   - WSOLA (`48 kHz`): `sync = 0 ms` -> `1400 smp`; `sync = 50 ms` -> `2400 smp` (`+1000 smp` exact).
   - PSOLA (`48 kHz`): `sync = 50 ms` -> `2400 smp` (exact target).
   - Phase Vocoder `FFT=4096` (`48 kHz`, base `4224 smp = 88 ms`): `sync = 50 ms` -> **`4224 smp` (+0 extra samples!)**.
   - High sample rate (`192 kHz`, `sync = 80 ms`): latency clamped cleanly `<= PL_MIX_MAX_LATENCY (16512)`.
3. **`DS3` — Dry/Wet impulse alignment with `Detector Sync = 50 ms`:**
   - Feed an impulse at `factor = 1.0`, `dryWet = 50 %`, WSOLA + `sync = 50 ms`: measured Dry peak and Wet peak both land at `2400 ± 4` samples (0 relative drift!).
4. **`DS4` — Pitch-transition accuracy improvement with `Detector Sync = 50 ms`:**
   - Synthetic 2-note bass step (`55 Hz -> 110 Hz`, 20 ms silence gap, WSOLA `Target Note C3 = 130.81 Hz`, `Bass` profile, `Glide = 0 ms`): verify `sync = 50 ms` eliminates the wrong-pitch octave spike seen at `sync = 0 ms` (max output pitch error at attack drops below `1.5 st`).
5. **`DS5` — `Wet Attack Swell` (`20 ms`, 0 ms extra latency):**
   - Reported latency stays identical (`1400 smp`, **0 extra samples**).
   - Dry impulse (`dryWet = 0 %`) is **100 % bit-identical** even with `wetAttackSwellMs = 40 ms`.
   - In detector-driven mode (`detDriven = 1`): during `!detVoiced`, Wet ducks cleanly to `< -30 dB` within 10 ms without clicks (`max |Δy|` bounded), and ramps smoothly back to `1.0` after `detVoiced` returns; `AUTO_AGC` gain does NOT pump during ducking (`|agcGain - 1.0| < 0.15`).
   - In non-detector-driven mode (`detDriven = 0`, e.g. `Free` / `Fixed Root`): Wet is **100 % untouched** even when `wetAttackSwellMs = 40 ms`.
6. **`DS6` — Live swap reconfigure (`pl_poly_swap` / `pl_instance`):**
   - Switching `PL_PARAM_DETECTOR_SYNC_MS` `0 -> 50 -> 0 ms` while audio runs produces 0 NaN/Inf, no clicks, and `pl_instance_latency()` updates cleanly only after `pl_instance_service()` activates the swap.
7. **`DS7` — RT-guard & Determinism:**
   - 0 allocations/locks under `PL_RT_GUARD` for both `Detector Sync` and `Wet Attack Swell`; byte-identical output across two runs.

### 5.2 Regression, Real-Audio & Sanitizer Gates
- **Core (`build-core`, `ctest -L core`):** `detector_sync`, `params`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (63/63), `state`, `latency_matrix`, `mix`, `pitch_octave_stability`, `bass_tracking`, `offline_render`, `instance_render`, `ab_null`, `rt_guard` ALL PASS.
- **Bit-identity:** **`git diff -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt`** MUST be **empty**.
- **DPF:** `make dpf` green; `dpf_adapter`, `dpf_presets` (63-param roundtrip + backward-compat JSON), `dpf_viz` **3/3 PASS**.
- **Real-audio check (in `tmp/`, linked against final `build-core`):**
  - `Bass Small Riff 1.wav` (`WSOLA`, `Bass`, `Target Note C3`): confirm `Detector Sync = 50 ms` (`~45–50 ms`) cuts `>1.5 st` frames from `10` down to `<= 2` (at `45..49 ms` `<= 1`), and `Wet Attack Swell = 20 ms` (0 ms extra latency) cuts `maxErr` from `12.04 st` down to `<= 2.0 st`.
  - `Bass Slow Riff.wav`: confirm `Detector Sync = 55 ms` cuts `>1.5 st` from `31` down to `<= 2`.
- **Sanitizers:**
  - ASan + UBSan on `pl_detector_sync_test`, `pl_params_test`, `pl_state_test` (0 errors, 0 leaks).
  - TSan on `pl_detector_sync_test` and `pl_param_race_test` (0 new races on `detectorSyncMs`, `wetAttackSwellMs`, `detectorDriven`).
- **Commit locally on `feat/package-wp96-detector-sync-and-attack-swell`; do NOT `git push`.**
