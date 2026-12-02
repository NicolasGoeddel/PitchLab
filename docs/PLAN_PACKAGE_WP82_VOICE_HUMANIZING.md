# Implementation Plan — Package WP-82: Voice-Humanizing (Micro-Timing, Organic Pitch Drift, Onset Scoop & Voice Dynamics)

- **Base branch:** `main` (at `cd15970` + roadmap/plan commit). Create feature branch `feat/package-wp82-voice-humanizing`.
- **Empirical Calibration (Step 0 — ALREADY MEASURED on real recordings in `datasets/`):**
  Using PitchLab's own `pl_pitch_detect` (`resp = 0.35`, `dt = 5.33 ms`) across 56 steady vocal notes (`Nicolas E4 Grace.wav`, `Nicolas G4 Many Overtones.wav`, `Nicolas Bah Staccato.wav`, `Nicolas Vowel A/E/O (D2 to A4).wav`, `Nicolas Amazing Grace.wav`):
  - **Sustained straight note (`E4 Grace`, 4.75 s):** slow wander `< 2.5 Hz` = **4.1 ct RMS** (`16.8 ct` peak-to-peak), micro-flutter/vibrato = **8.1 ct RMS**.
  - **Steady melodic / vowel notes (`Bah Staccato`, `Vowel A/E/O`):** slow drift = **4..14 ct RMS** (tight notes **3..8 ct RMS**).
  - **Onset scoop-in (`Bah Staccato`, `Vowel A/E/O`, `Chest/Head Voice`):** flat onset **-15..-60 ct** (expressive up to `-100 ct`), settling in **40..120 ms**, frequently with a subtle **+4..+20 ct overshoot** before locking onto target pitch.
  - **Consequence:** Pure C11 stochastic vocal physics calibrated to these measured ranges beats any NN in CPU (< 0.2 % for 8 voices), latency (**0 ms extra latency on Dry/Main**), and determinism.
- **Hard constraints (`AGENTS.md`):**
  - `src/core/`, `src/dsp/` MUST be pure C11 (no C++, no JUCE/DPF includes).
  - Real-time audio thread: zero allocations, locks, logs, or file I/O. All delay buffers preallocated in `prepare()`.
  - Every new C file (`src/dsp/pl_humanize.c`) MUST get a unit test target in `tests/CMakeLists.txt` (`tests/humanize_test.c`, label `core`).
  - Default `humanizeAmount = 0 %` -> **100 % bit-identical bypass**: ALL audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`) MUST remain untouched and bit-identical!
  - Append the 5 new parameters strictly at the END of `PL_ParamId` (`51 -> 56`), regenerate `docs/PARAMETERS.md`, update `tests/baseline/params_golden.txt` (report exact diff!), bind in BOTH DPF UI and JUCE `PluginEditor` (`ui_param_coverage` 56/56!).
  - Do NOT touch `third_party/DPF/` or `datasets/`. No `git push`.
  - **CRITICAL (Xvfb displays):** NEVER use displays `:99..:106` (user's running WebRig DAW). Always use a safe display `< 99` or `> 106` (e.g. `:95`).

---

## 1. Pure-C11 DSP Module: `src/dsp/pl_humanize.{h,c}`

Add `src/dsp/pl_humanize.h` and `src/dsp/pl_humanize.c` (and add `pl_humanize.c` to `pl_dsp` in `CMakeLists.txt`).

### 1.1 Data & Preallocation
```c
#define PL_HUMANIZE_MAX_VOICES   ( 8 )
#define PL_HUMANIZE_MAX_DELAY_MS ( 35.0f ) /* headroom above 30 ms parameter max */
```
Per voice (`PL_HumanizeVoice`):
- **Deterministic PRNG state** (`uint32_t rng`), seeded deterministically from `0x9E3779B9u ^ ((uint32_t)(v + 1) * 0x85EBCA6Bu)` on `init`/`reset` so identical runs are bit-identical (`T7/P5`).
- **Preallocated mono delay ring** (`float* delayBuf`, `int delayCap`, `int writePos`), allocated ONLY in `pl_humanize_prepare(h, sampleRate)` (size `ceil(0.035 * sampleRate) + 16`, ~1696 floats/voice = ~54 KB total for 8 voices).
- **Click-free dual-tap delay crossfade:**
  - `float tapOldSamp;` (previous target delay in samples)
  - `float tapCurSamp;` (current target delay in samples)
  - `float tapFade;` (`0..1`, ramps linearly over `25 ms` on a new voice trigger so changing onset delay NEVER creates pitch glitches or clicks!).
- **Organic pitch drift & static onset intonation (1/f-like, zero LFO cheesiness):**
  - `float staticCents;` — drawn on each voice trigger from a triangular/Gaussian-like sum of 3 deterministic uniforms in `[-1, +1]`, scaled by `0.35f * effDetuneCents`.
  - `float driftSlow;` — 1-pole filtered noise (`tau = 0.55 s`, driven per frame/block) giving slow vocal intonation wander (`< 1 Hz`).
  - `float driftMed;` — 1-pole filtered noise (`tau = 0.14 s`) giving natural micro-flutter (`1..4 Hz`).
  - Combined drift scaled so total steady RMS matches ~`0.45 * effDetuneCents` (e.g. at `10 ct` setting, steady RMS is ~`4.5 ct` with ~`15..18 ct` p2p — matching `E4 Grace.wav`!), hard-clamped to `[-1.6 * effDetuneCents, +1.6 * effDetuneCents]`.
- **2nd-order vocal onset scoop-in:**
  - `float scoopPos;` (current pitch offset in cents)
  - `float scoopVel;` (cents/sec)
  - `float scoopOmega;` (natural angular frequency per voice, randomized per onset for `45..95 ms` settle time)
  - `float scoopZeta;` (damping ratio `~0.68..0.82` -> naturally produces the measured `+4..+18 %` tiny vocal overshoot before settling smoothly to `0 ct`!)
  - `int scoopActive;`
  - On `pl_humanize_trigger_voice(h, v)`:
    - Initial offset `scoopPos = -(15.0f + 40.0f * u) * effScoop` (clamped `-65..0 ct`, different per voice so 8 voices never scoop in lockstep!), `scoopVel = 0.0f`, `scoopActive = 1`.
    - When `fabsf(scoopPos) < 0.05f && fabsf(scoopVel) < 1.0f`: snap to `0.0f`, `scoopActive = 0`.
- **Subtle per-voice dynamics:**
  - `float gainTarget;` — drawn per voice trigger in `[-1.5 dB, +1.5 dB]` scaled by `effDynamics` (linear `powf(10.0f, dB / 20.0f)`), smoothed via 1-pole (`tau = 30 ms`) into `float gainCur;` (exact `1.0f` when `effAmount == 0` or `effDynamics == 0`).
- **Cached readouts (for lock-free UI telemetry):**
  - `float lastTotalCents;` (sum of static + drift + scoop)
  - `float lastDelayMs;` (current active micro-timing delay in ms)

### 1.2 Configuration & API
```c
typedef struct {
    float amount;       /* 0..1   (master scale; 0 = bit-identical bypass) */
    float timingMs;     /* 0..30  ms max voice lag */
    float detuneCents;  /* 0..30  ct organic drift/detune scale */
    float scoop;        /* 0..1   onset scoop depth */
    float dynamics;     /* 0..1   subtle per-voice level variation */
} PL_HumanizeParams;
```
Functions (all allocation-free except `create`/`prepare`/`destroy`):
- `PL_Humanize* pl_humanize_create(void);`
- `void pl_humanize_destroy(PL_Humanize** h);`
- `int  pl_humanize_prepare(PL_Humanize* h, double sampleRate);`
- `void pl_humanize_reset(PL_Humanize* h);`
- `void pl_humanize_set_params(PL_Humanize* h, const PL_HumanizeParams* p);`
- `void pl_humanize_trigger_voice(PL_Humanize* h, int voice);`
- `void pl_humanize_tick_frame(PL_Humanize* h, int nSamples, uint8_t activeMask);`
  - Advances drift, scoop, and gain smoothing cleanly by `dt = nSamples / sampleRate` for active voices. If `amount <= 1e-6f`, resets live offsets cleanly to `0` / `gain = 1.0f` and returns immediately.
- `float pl_humanize_voice_semis(const PL_Humanize* h, int voice);`
  - Returns `0.0f` when `amount <= 1e-6f`, else `lastTotalCents / 100.0f` (finite, denormal-safe).
- `float pl_humanize_voice_gain(const PL_Humanize* h, int voice);`
  - Returns `1.0f` when `amount <= 1e-6f`, else `gainCur`.
- `float pl_humanize_process_sample(PL_Humanize* h, int voice, float raw);`
  - Always writes `raw` into the mono ring when active (or bypasses completely with `return raw;` when `amount <= 1e-6f || timingMs <= 1e-4f` — **bit-identical** at default `0 %`!).
  - Uses linear interpolation on fractional delay samples + smooth `25 ms` crossfade from `tapOldSamp` to `tapCurSamp` when `tapFade < 1.0f`.
- `void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents8, float* outDelayMs8);`

### 1.3 Micro-Timing Distribution Across Voices
When `pl_humanize_trigger_voice(h, v)` computes a new target delay in `[0 .. effTimingMs]`:
- Give each voice `v` a deterministic staggered base slot plus subtle onset jitter so voices spread nicely across the timing window rather than clumping:
  - Example: `baseFrac = ((v * 5 + 1) % 8) / 7.0f` (pseudo-spread across `[0..1]`, e.g. voice 0 gets low lag `~0.14`, voice 1 `~0.86`, voice 2 `~0.57`, etc., or voice 0 `~0.0..0.15` so Bass/first voice stays tight!), blended `70 % baseFrac + 30 % rand01`, clamped to `[0 .. effTimingMs]`.
  - Keep Bass / voice 0 slightly tighter (`0.5x` of max lag) so low-end chord anchors stay punchy while upper choir voices bloom naturally around the lead!

---

## 2. Parameter Descriptor (`51 -> 56` Host Parameters)

In `src/core/pl_params.{h,c}`, append **strictly at the end** of `PL_ParamId` (preserving indices `0..50` untouched!):

| Index | ID | Label | Type | Min | Max | Default | Step | Automatable | Unit | Group | Target |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 51 | `humanizeAmount` | `Humanize` | FLOAT | 0 | 100 | **0** | 1 | 1 | `%` | `Humanize` | `POLY_ENGINE` |
| 52 | `humanizeTimingMs` | `Timing Spread` | FLOAT | 0 | 30 | **12** | 0.5 | 1 | `ms` | `Humanize` | `POLY_ENGINE` |
| 53 | `humanizeDetuneCents` | `Pitch Drift` | FLOAT | 0 | 30 | **10** | 0.5 | 1 | `ct` | `Humanize` | `POLY_ENGINE` |
| 54 | `humanizeScoop` | `Onset Scoop` | FLOAT | 0 | 100 | **35** | 1 | 1 | `%` | `Humanize` | `POLY_ENGINE` |
| 55 | `humanizeDynamics` | `Voice Dynamics` | FLOAT | 0 | 100 | **30** | 1 | 1 | `%` | `Humanize` | `POLY_ENGINE` |

- Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py` (or repo's exact generator command).
- Update `tests/baseline/params_golden.txt` with ONLY these 5 appended lines (verify exact diff!).
- Update `tests/params_test.c` for `PL_PARAM_COUNT == 56`.

---

## 3. Integration into `PL_PolyEngine`, `PL_PolySwap`, and `PL_Instance`

1. **`src/dsp/pl_poly_engine.{h,c}`:**
   - Own `PL_Humanize* humanize;` inside `PL_PolyEngine` (created in `pl_poly_engine_create`, prepared in `pl_poly_engine_prepare`, destroyed in `pl_poly_engine_destroy`, reset in `pl_poly_engine_reset`).
   - Add atomic parameter mirror + setter:
     `void pl_poly_engine_set_humanize(PL_PolyEngine* eng, const PL_HumanizeParams* p);`
     (atomic relaxed float stores, read once per audio block into `pl_humanize_set_params` — zero locks, RT-safe!).
   - **Triggering:**
     - In `pl_poly_engine_note_on`: after `v = pl_voice_pool_note_on_vel(...)`, if `v >= 0`, call `pl_humanize_trigger_voice(eng->humanize, v)`.
     - In `pl_poly_engine_set_harmony_voices`: track `prevHarmonyNote[PL_MAX_VOICES]` / `prevHarmonyActive[PL_MAX_VOICES]`; whenever voice `v` newly activates OR `targetNotes[v] != prevHarmonyNote[v]`, call `pl_humanize_trigger_voice(eng->humanize, v)`.
     - In `pl_poly_engine_set_detected_f0_ex(..., int detOnset)`: when `detOnset != 0`, trigger active voices (for newly sung notes in `Scale` / `MIDI Chord` / `Free`)!
   - **Pitch injection:**
     - Inside `voice_target_factor_note_v()` (`pl_poly_engine.c:385`): add `const float humSemis = pl_humanize_voice_semis(eng->humanize, v);` to `vibSemis` (so both MIDI note math AND harmony `factorOverrideValid` voices receive organic drift + onset scoop!).
     - When `humSemis != 0.0f`, ensure `vibActiveOut` (or an equivalent flag) keeps the voice factor smoothly updated every frame (just like vibrato does!).
   - **Timing & Dynamics injection:**
     - Inside the sample mix loop (`pl_poly_engine.c:1502-1513`):
       ```c
       float vRaw = vo->outFIFO[0][eng->fifoIdx];
       if (humActive) {
           vRaw = pl_humanize_process_sample(eng->humanize, v, vRaw)
                * pl_humanize_voice_gain(eng->humanize, v);
       }
       for (ch = 0; ch < nCh; ch++)
           wet[ch] += pl_voice_pool_voice_sample(eng->pool, v, ch, vRaw);
       ```
       Note: when `humActive == 0` (`humanizeAmount <= 0`), the exact original expression runs untouched -> **bit-identical**!
   - **Telemetry getter:** `void pl_poly_engine_get_humanize_telemetry(const PL_PolyEngine* eng, float* outCents8, float* outDelayMs8);`.

2. **`src/dsp/pl_poly_swap.{h,c}`:**
   - Mirror `PL_HumanizeParams` atomically in `PL_PolySwap` so engine swaps (e.g. WSOLA -> PSOLA) carry the exact humanize settings onto the new engine!
   - Forward `pl_poly_swap_set_humanize` and `pl_poly_swap_get_humanize_telemetry`.

3. **`src/core/pl_instance.{h,c}`:**
   - Wire the 5 new parameters in `apply_parameter` (both `LIVE` and `RESYNC`, `-Wswitch` clean) -> `pl_poly_swap_set_humanize`.
   - Extend `PL_UiState` (append at end of struct) with:
     ```c
     float voiceHumCents[PL_MAX_VOICES];
     float voiceHumDelayMs[PL_MAX_VOICES];
     ```
     and populate them atomically per block in `pl_instance_process` / read in `pl_instance_get_ui`.

---

## 4. UI Integration (DPF 7th Deck Tab `Humanize` + JUCE Editor Bindings)

### 4.1 DPF UI (`hosts/dpf/PitchLabDpfUI.{hpp,cpp}` & `hosts/dpf/PitchLabDpfPlugin.cpp`)
- Update `uiDeckTab` valid clamping in `PitchLabDpfPlugin.cpp` from `0..5` to **`0..6`** (`DeckCount = 7`).
- Add `DeckHumanize` right after `DeckHarmony` (or at index 3: `Engine | Formant & Beatbox | Harmony | Humanize | Voices & Mix | MIDI & Expr | Detection`; narrow labels: `Engine | Formant | Harmony | Human. | Voices | MIDI | Detect`).
  - Verify zero overlap with `? Help` / `Parameter Matrix` / Collapse chevron at BOTH `1140x800` and `760x640`!
- Add Quick-Help popover content for `Humanize` (`? Help: Humanize`).
- Build the two compact cards inside `drawDeckHumanize()` (matching the 29 px row rhythm — **zero scrollbars at `1140x800`**):
  - **Left card (`HUMANIZE & LIVE VOICES`):**
    - Master `Humanize (0..100 %)` slider (with double-click reset, arrow-key step, clickable keyboard edit box — same ergonomics as all other sliders!).
    - 4 one-click studio preset buttons (pure UI parameter shortcuts, zero extra host params):
      - `Off`: `0 %, 12 ms, 10 ct, 35 %, 30 %`
      - `Tight Studio`: `40 %, 8 ms, 6 ct, 20 %, 20 %`
      - `Warm Choir`: `65 %, 15 ms, 11 ct, 40 %, 35 %`
      - `Gospel Loose`: `90 %, 24 ms, 18 ct, 65 %, 55 %`
    - Compact 8-voice live telemetry strip (2x4 mini cells showing active voices `V1..V8`: live `Δms` and centered `Δct` pitch-drift/scoop bar!).
  - **Right card (`VOCAL CHARACTER`):**
    - `Timing Spread` (`0..30 ms`)
    - `Pitch Drift` (`0..30 ct`)
    - `Onset Scoop` (`0..100 %`)
    - `Voice Dynamics` (`0..100 %`)
    - Short footer hint: `"0 ms extra main latency · organic 1/f drift & vocal scoop"`.
- Ensure all 5 new parameters also appear in the `Parameter Matrix (56)` modal!

### 4.2 JUCE Editor (`src/gui/PluginEditor.{h,cpp}`)
- Add slider/attachment bindings for all 5 new parameters so `make` (JUCE Release) compiles cleanly and `tests/ui_param_coverage.py` passes **56/56**!

---

## 5. Verification & Gates

1. **New C11 unit test (`tests/humanize_test.c`, registered in `tests/CMakeLists.txt` with label `core`):**
   - **HM1 (Bit-identical bypass):** With `amount = 0`, `voice_semis == 0.0f`, `voice_gain == 1.0f`, `process_sample(v, x) == x` bit-for-bit.
   - **HM2 (Determinism):** Two freshly initialized `PL_Humanize` instances fed identical triggers & blocks produce bit-identical `semis`, `gain`, and delayed samples.
   - **HM3 (Micro-timing accuracy & click-free crossfade):** Impulse response at `timingMs = 20 ms`, `amount = 1.0` measures delay within `(0, 20.5 ms]`, non-zero spread across voices `0..7`, and re-triggering a voice produces no sample jump/click (`max |y[n]-y[n-1]|` bounded on DC/sine).
   - **HM4 (Organic drift & onset scoop trajectory):** After `trigger_voice` with `scoop = 1.0`, `semis` starts negative (`< -0.10 st`), rises smoothly across `45..100 ms`, settles near `0` (plus small bounded drift), and stays strictly finite & bounded (`|drift| <= 1.6 * detuneCents`).
   - **HM5 (Dynamics bounds & NaN safety):** `gain` stays within `[0.80, 1.25]` and `process_sample` stays finite under `NaN`/`Inf` input.
2. **DPF adapter test (`tests/dpf_adapter_test.cpp`):**
   - Update `DPF12` `uiDeckTab` clamp test (`0..6`) and add **DPF13 (Voice Humanizing E2E)**:
     - With `MIDI Chord` + `SATB Choir` + `Humanize = 0 %` vs `Humanize = 75 %`: verify 0 RT-guard violations under ASan/UBSan, non-zero `voiceHumCents` & `voiceHumDelayMs` telemetry across active voices, distinct output vs `0 %`, and finite click-free audio.
3. **Mandatory builds & tests:**
   - `make dpf` (Release)
   - `make test-dpf` (ASan/UBSan — `DPF1..DPF13`, 0 RT-guard violations)
   - `make` (JUCE Release)
   - Mandatory `ctest` block: `humanize_test`, `harmony_test`, `chord_detect`, `params_test`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (56/56), `ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `dpf_adapter` — ALL PASS!
   - Confirm ALL audio goldens are untouched (`git diff tests/baseline/` shows ONLY the 5 new rows in `params_golden.txt`!).
4. **UI verification screenshots (safe Xvfb display e.g. `:95`, NEVER `:99..:106`!)** saved to `tmp/wp82_after/`:
   - `01_humanize_tab_1140.png` (1140x800, `Humanize` tab active with `Warm Choir` + active voices showing live `Δms`/`Δct` bars, zero scrollbars, zero tab-bar overlap).
   - `02_humanize_tab_760.png` (760x640 compact width, verifying 7 deck tabs fit cleanly with zero overlap).
5. **Docs & commit:**
   - Update `ROADMAP.md` (`WP-82 ✅️`), `docs/STATUS.md`, and `docs/PARAMETERS.md`.
   - Commit locally on `feat/package-wp82-voice-humanizing` (**NO `git push`**).
   - Report exact `tests/baseline/params_golden.txt` diff, `HM1..HM5` & `DPF1..DPF13` & `ctest` results, and screenshot paths.
