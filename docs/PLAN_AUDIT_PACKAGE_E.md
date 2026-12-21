# PLAN — Audit Package E: Pre-1.0 Slimming, State Contract & RT/UI Hygiene

**Source:** [AUDIT.md](../AUDIT.md) — Package E (`P1.5`, `P1.8`, `P3.1`, `P3.3`) + [OPEN_TOPICS.md](../OPEN_TOPICS.md) § 4 minor CI/test cleanups  
**Goal:** Allocate only the active voice motor in `PL_VoicePool` and eliminate the 3× sequential engine rebuild on DPF startup (`P1.5`), migrate the host-neutral core state format to forward-/backward-compatible UTF-8 JSON (`schemaVersion: 2`) with automatic legacy `PLST` v1 loading and align `PitchLabDpfPlugin` `schemaVersion` (`P1.8a`), eliminate SSOT drift (`PL_ParamDesc::structural`, core latency formula in `DpfPresets`, unique temp files) (`P1.8b`), fix OpenGL texture leak & GL state pollution in `DpfVizStage` and split it into 5 cohesive files (`P1.8c`), remove >3,000 LOC of dead/obsolete production modules and their legacy tests while extracting shared sibilant acoustic features (`P3.1`), and close the remaining RT-Guard allocator hooks & minor CI/test warnings (`P3.3`).  
**Estimated Effort:** M–L · **Regression Risk:** Low–Medium

**Approved Design Decisions:**
1. **`P3.1` Complete Dead-Code & Legacy-Test Removal:** Remove **all** obsolete zero-production-caller modules (`pl_factor_resolver`, `pl_factor_source`, `pl_factor_chain`, `pitch_shifter_codec`, `pl_engine`, `pl_output_gate`) and replace the runtime DFS/BFS graph engine in `pl_router` with a compact lookup table. Delete their pure legacy unit tests — including the obsolete 1-voice-codec tests `offline_render_test` (+ `tests/baseline/offline_render.txt`) and `latency_matrix_test` (+ `tests/baseline/latency_matrix.txt`). Keep active production baselines (`tests/baseline/instance_render.txt`, `tests/baseline/params_golden.txt`, `tests/baseline/dataset_golden.csv`) **100% untouched** and add a small dedicated `tests/reference_track_test.c` so `pl_reference_track.c` retains direct unit coverage.
2. **`P1.8` Core State as UTF-8 JSON v2 + Legacy `PLST` Reader:** Switch `pl_instance_state_save()` to deterministic, locale-independent UTF-8 JSON (`schemaVersion: 2`, keyed by canonical parameter ID strings). `pl_instance_state_load()` accepts both UTF-8 JSON (filling missing keys with defaults, ignoring unknown future keys, migrating v1 `portamentoMode`) and legacy binary `PLST` v1 blobs (length-tolerant with default-fill). Align `PitchLabDpfPlugin` `schemaVersion` to `"2"` while cleanly accepting `"1"`.
3. **`P1.8` `DpfVizStage` Scope (Option A):** Fix GL texture release and GL state save/restore, and split `DpfVizStage.cpp` into 5 clean `.cpp` files. Explicitly **defer** cross-platform OS porting (macOS/Windows fonts, `std::filesystem` directory scanning, GLX wrapper alternatives) to the dedicated Cross-Platform / GitHub Actions release package ([OPEN_TOPICS.md](../OPEN_TOPICS.md) #8).
4. **`P1.1` Explicitly Out of Scope:** The 4-layer parameter-mirroring refactor is deferred to a post-v1.0 package (recorded in [OPEN_TOPICS.md](../OPEN_TOPICS.md) #10).

---

## Pre-Change Baseline (`P1.5` — Measured on `main` / `5dba9eb`, Release `-O2`/`-O3`)

Measured with `tmp/p1_5_measure.c` linked against Release `build-dpf/libpl_*.a` (`FFT = 4096`, `16-voice pool`, median of 5 runs; RAM = live glibc `mallinfo2().uordblks + hblkhd` delta of one prepared `PL_Instance`):

| Motor | RAM @ 48 kHz | RAM @ 96 kHz | Prepare 1× (48 / 96 kHz) | DAW Start 3× (48 / 96 kHz) | Live Swap `service()` (48 / 96 kHz) |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **Phase Vocoder** | 30.09 MB | 50.07 MB | 12.93 / 23.28 ms | 38.80 / 69.85 ms | 11.10 / 19.22 ms |
| **PSOLA** | 30.09 MB | 50.07 MB | 12.29 / 22.43 ms | 36.88 / 67.28 ms | 11.24 / 18.93 ms |
| **Pitch-Sync FFT** | 36.07 MB | 61.98 MB | 14.86 / 26.19 ms | 44.59 / 78.57 ms | 13.20 / 23.17 ms |
| **WSOLA** | 34.28 MB | 56.43 MB | 13.86 / 23.19 ms | 41.58 / 69.56 ms | 12.48 / 23.06 ms |
| **Multi-Res FFT** | 52.07 MB | 76.30 MB | 31.27 / 38.27 ms | 93.81 / 114.80 ms | 23.29 / 29.71 ms |

DPF Startup Simulation (Vocoder, 48 kHz, FFT = 4096):
- `3x prepareCore` (current `sampleRateChanged` + `bufferSizeChanged` + `activate`): **38.89 ms**
- `1x prepareCore` (target): **13.24 ms** (and further reduced by lazy motor allocation!)

Re-run `tmp/p1_5_measure.c` against the post-change Release `build-dpf/libpl_*.a` in **E7** and report the full before/after table.

---

## 0. Strict Scope Lock

Implement **exclusively** tasks **E1 through E7** below.

**Explicitly OUT OF SCOPE for Package E:**
- No `P1.1` parameter-mirroring / `pl_instance_process` refactoring (tracked in `OPEN_TOPICS.md` #10).
- No macOS/Windows cross-platform porting (`DpfGlxKeepCurrent.c`, `/usr/share/fonts/...`, `<dirent.h>` → tracked in `OPEN_TOPICS.md` #8).
- No DSP algorithm, filter, threshold, or audible behavior changes!
- No parameter additions, removals, ID renames, or Choice-index changes (host contract stays at **95 parameters**).
- No edits to `tests/baseline/instance_render.txt`, `tests/baseline/params_golden.txt`, or `tests/baseline/dataset_golden.csv` (they MUST stay **100% bit-identical**!).
- No edits to `datasets/`, `third_party/`, or `engine_stability` T2 threshold.
- No `git push`, no version bump, no `-march=native` / `-ffast-math`.
- Any temporary measurement programs remain in `tmp/` and must NOT be committed.

**Hard Invariants:**
- `instance_render`, `ab_null`, and `params_contract` remain **100% bit-identical** against their untouched baselines (`instance_render.txt`, `params_golden.txt`).
- `python3 tests/ui_param_coverage.py` passes **95/95** with zero drift.
- Audio-thread RT rules remain strictly enforced (zero allocations, zero locks, zero logs, zero NaN/denormal propagation).
- All own C/C++ targets compile with **0 warnings** under `-Wall -Wextra` in `NN=1`, `NN=0`, ASan, and TSan builds.

---

## E1 — Active-Motor-Only Allocation & Single-Rebuild DPF Activation (`P1.5`)

### Problem
1. **`src/dsp/pl_voice_pool.c:863-1045`:** Every `pl_voice_pool_prepare()` unconditionally allocates for all 16 voices: `vo->engine` (Phase Vocoder + Formant), `vo->psync` (multi-level FFT), `vo->psola`, `vo->psolaLpc`, `vo->lpc`, plus `pool->lpcShared` — even when only one motor is active (every motor switch already builds a fresh `PL_PolyEngine` via `PL_PolySwap`). Additionally, at `:893-898`, destroying `vo->lpc` was accidentally nested inside `if (vo->psola != NULL)`.
2. **`hosts/dpf/PitchLabDpfPlugin.cpp:528-566`:** CLAP/VST3/LV2 hosts call `sampleRateChanged()`, `bufferSizeChanged()`, and `activate()` sequentially during startup; `PitchLabDpfPlugin` currently calls `prepareCore()` in all three, rebuilding the entire DSP core **3× in a row**.

### Implementation
1. **`src/dsp/pl_voice_pool.c` (Active-motor-only allocation):**
   - Fix cleanup bug first: in `pl_voice_pool_prepare()` teardown loop (`:875-915`), destroy `vo->lpc` unconditionally whenever `vo->lpc != NULL` (independent of `vo->psola != NULL`).
   - Allocate `pool->lpcShared` **only** when `pool->motor != PL_VOICE_MOTOR_VOCODER` (Phase Vocoder uses its built-in cepstral formant path in `sparta_pitchShift`, never `lpcShared`; verify all callers of `pool->lpcShared` already handle `NULL` cleanly — confirmed in `pl_voice_pool.c` and `pl_poly_engine.c:3632`).
   - Inside the `for (v = 0; v < PL_MAX_VOICES; v++)` loop in `pl_voice_pool_prepare()`:
     - **`PL_VOICE_MOTOR_VOCODER`:** allocate **only** `vo->engine` (+ hop stagger + vocoder parameter sync). Do NOT allocate `psync`, `psyncLpc`, `psola`, `psolaLpc`, `wsola`, `wsolaLpc`, `multires`, `multiresLpc`, or `lpc`.
     - **`PL_VOICE_MOTOR_PSOLA`:** allocate **only** `vo->psola`, `vo->psolaLpc`, and `vo->lpc`.
     - **`PL_VOICE_MOTOR_PSYNC`:** allocate **only** `vo->psync`, `vo->psyncLpc`, and `vo->lpc`.
     - **`PL_VOICE_MOTOR_WSOLA`:** allocate **only** `vo->wsola`, `vo->wsolaLpc`, and `vo->lpc`.
     - **`PL_VOICE_MOTOR_MULTIRES`:** allocate **only** `vo->multires`, `vo->multiresLpc`, and `vo->lpc`.
   - Audit EVERY place in `pl_voice_pool.c` and `pl_poly_engine.c` that touches `vo->engine`, `vo->psola`, `vo->psync`, `vo->wsola`, `vo->multires`, `vo->lpc`, or `pool->lpcShared` to guarantee safe `NULL` handling when another motor is active (in particular: `pool_voice_current_factor()`, `voice_reset_all_factors()`, `voice_apply_glide_ms()`, `pl_voice_pool_reset()`, `pl_voice_pool_set_phase_lock()`, `pl_voice_pool_set_formant_*()`, `pl_voice_pool_get_formant_src_diag()`, and `poly_process_frame()` — remove any stale fallback that tried to fall back to `vo->engine` when `pool->motor != PL_VOICE_MOTOR_VOCODER` and `vo->engine == NULL`, instead outputting silence cleanly if allocation fails).
   - Verify `pl_voice_pool_set_motor()` + `pl_voice_pool_prepare()` in any direct unit tests (such as `psola_motor_test`, `package_c_test`, `package_d_test`, `package_f_test`, `wsola_test`, `multires_test`, `psync_test`): if any unit test calls `pl_voice_pool_set_motor()` *after* `pl_voice_pool_prepare()` without re-preparing, check and fix! (In production, `PL_PolySwap` always sets the motor *before* `pl_poly_engine_prepare()`.)
2. **`hosts/dpf/PitchLabDpfPlugin.hpp` & `hosts/dpf/PitchLabDpfPlugin.cpp` (Eliminate 3× rebuild on startup):**
   - Add `std::atomic<bool> active_{false};` and `std::atomic<uint32_t> prepareCount_{0};` (with a small test getter `uint32_t testPrepareCount() const noexcept` and test wrappers `testActivate()`, `testDeactivate()`, `testSampleRateChanged(double)`, `testBufferSizeChanged(uint32_t)` for `dpf_adapter_test.cpp`).
   - In `sampleRateChanged(double newSampleRate)`:
     - Guard `if (!(newSampleRate > 0.0)) return;`
     - Under `controlMutex`: store `sampleRate.store(newSampleRate, std::memory_order_relaxed)` and `dspLoadReset_.store(true, std::memory_order_relaxed)`.
     - Only call `prepareCore(newSampleRate, maxBlock.load(std::memory_order_relaxed))` if `active_.load(std::memory_order_acquire)` is `true` AND (`!prepared` or `newSampleRate != preparedSampleRate_`).
   - In `bufferSizeChanged(uint32_t newBufferSize)`:
     - Compute `const uint32_t block = (newBufferSize < 32u) ? 1024u : newBufferSize;`
     - Under `controlMutex`: store `maxBlock.store(block, std::memory_order_relaxed)`.
     - Only call `prepareCore(sampleRate.load(std::memory_order_relaxed), block)` if `active_.load(std::memory_order_acquire)` is `true` AND (`!prepared` or `block != preparedMaxBlock_`).
   - In `activate()`:
     - Query `getSampleRate()` (fallback to stored `sampleRate` if `<= 0`, else `48000.0`) and `getBufferSize()` (fallback to stored `maxBlock` if `< 32`, else `1024u`).
     - Under `controlMutex`: set `active_.store(true, std::memory_order_release)`, set `dspLoadReset_`, call `prepareCore(sr, block)` (incrementing `prepareCount_` and recording `preparedSampleRate_` / `preparedMaxBlock_`).
     - Call `startServiceThread()`.
   - In `deactivate()`:
     - Set `active_.store(false, std::memory_order_release)`, call `stopServiceThread()`, under `controlMutex` call `releaseCore()`.
3. **Tests (`tests/dpf_adapter_test.cpp`):**
   - Add **DPF18**: simulate host boot sequence `testSampleRateChanged(48000.0)` → `testBufferSizeChanged(512)` → `testActivate()` and assert `testPrepareCount() == 1` (single build, not 3×!) and `Plugin::getLatency() > 0`. Then call `testSampleRateChanged(96000.0)` while active and assert `testPrepareCount() == 2`; call `testSampleRateChanged(96000.0)` again (unchanged) and assert `testPrepareCount() == 2` (no redundant rebuild); call `testDeactivate()` then `testBufferSizeChanged(256)` and assert `testPrepareCount() == 2`.

---

## E2 — UTF-8 JSON Core State Format (`schemaVersion: 2`) + Legacy `PLST` Reader + DPF Alignment (`P1.8a`)

### Problem
1. **`src/core/pl_instance.c:4774-4990`:** The binary `PLST` state format hard-rejects any blob with `paramCount != PL_PARAM_COUNT` as `PL_STATE_ERR_CORRUPT`. Adding parameter #96 after v1.0 would break every saved core state.
2. **`hosts/dpf/PitchLabDpfPlugin.cpp:309,421,485`:** Reports `schemaVersion = "1"` and ignores it on load, while `DpfPresets.cpp` writes `schemaVersion: 2` (migrating v1 `portamentoMode` `0/1/2 → -1/150/501`).

### Implementation
1. **`src/core/pl_instance.h` & `src/core/pl_instance.c`:**
   - Update `PL_STATE_VERSION` from `1u` to `2u` (`pl_instance_state_version()` returns `2u`). Keep `PL_StateResult` enum values (`PL_STATE_OK`, `PL_STATE_ERR_MAGIC`, `PL_STATE_ERR_VERSION`, `PL_STATE_ERR_TRUNCATED`, `PL_STATE_ERR_CORRUPT`) intact for API compatibility.
   - **`pl_instance_state_save(const PL_Instance* inst, void* dst, size_t cap)` — UTF-8 JSON v2:**
     - Pure C11, zero heap allocation, deterministic output (identical state → byte-identical UTF-8 output).
     - Format (compact single-line UTF-8 JSON, no trailing NUL required in the returned byte count; if `dst == NULL` or `cap < needed` return `0` — same capacity contract as before; note typical size for 95 params is ~2.4 KB, so callers with `4096`+ byte buffers like `param_race_test` fit comfortably — double-check buffer size in `state_test.c`, `param_race_test.c`, `overload_test.c` and bump to `8192` if needed!):
       ```json
       {"schemaVersion":2,"params":{"pitchSemitones":0,"fftSize":2,...}}
       ```
     - **Locale-independent float formatting (CRITICAL):** Host DAWs on European locales can set `LC_NUMERIC` to `,`. Format floats with `snprintf(buf, sizeof(buf), "%.9g", (double)v)` and replace any `','` with `'.'` (and reject non-finite values by clamping to descriptor default), and format `-0` as `0` so output is always valid RFC-8259 JSON and deterministic across locales.
   - **`pl_instance_state_load(PL_Instance* inst, const void* src, size_t n)` — Dual Loader (JSON v2 + Legacy `PLST` v1):**
     - Guard `inst == NULL || src == NULL` → `PL_STATE_ERR_MAGIC`; `n == 0` → `PL_STATE_ERR_TRUNCATED`.
     - **Branch A — Legacy binary `PLST` v1** (`n >= 4 && memcmp(p, "PLST", 4) == 0`):
       - Keep header validation (`ver != 1u` → `PL_STATE_ERR_VERSION`, `total > n` → `PL_STATE_ERR_TRUNCATED`, `total < n` → `PL_STATE_ERR_CORRUPT`, `paramCount == 0` → `PL_STATE_ERR_CORRUPT`).
       - **Make length-tolerant:** Pre-fill `vals[0..PL_PARAM_COUNT-1]` with `pl_params_at(i)->def`. In `PL_REC_PARAMS`, require `len == paramCount * 4u` (reject mismatch as `CORRUPT`), validate every stored float is `isfinite()`, copy `min(paramCount, PL_PARAM_COUNT)` floats (clamped to `[d->min, d->max]`), leaving any missing trailing parameters at their defaults and cleanly ignoring extra trailing parameters!
       - Apply `PL_REC_ENGINE` overrides (same range validation as before).
     - **Branch B — UTF-8 JSON** (skip optional UTF-8 BOM `\xEF\xBB\xBF` and JSON whitespace; if first non-ws byte is `'{'`):
       - Pure-C11 bounded recursive-descent JSON parser (max nesting depth e.g. `16`, zero `malloc`, locale-independent float parser — do NOT rely on `strtod` with locale comma; parse JSON numbers directly in C11 or copy token into a stack buffer with locale-safe decimal handling!).
       - Validate strict JSON syntax (reject trailing garbage after closing `}`, unterminated strings/objects → `PL_STATE_ERR_TRUNCATED` or `PL_STATE_ERR_CORRUPT`).
       - Top-level object MUST contain integer `"schemaVersion"` (`>= 1`; if `< 1` or non-integer → `PL_STATE_ERR_VERSION`, if `> 2` return `PL_STATE_ERR_VERSION`? Wait — **forward-compat decision:** reject `schemaVersion < 1` or `schemaVersion > 99` as `PL_STATE_ERR_VERSION`, or follow `state_test` S3 which expects future unsupported schema versions like `99` to return `PL_STATE_ERR_VERSION` while unknown *parameter keys* inside supported versions v1/v2 are ignored! Let's be explicit: accept `schemaVersion == 1 || schemaVersion == 2`, return `PL_STATE_ERR_VERSION` for any other version so S3 remains crisp and unambiguous!).
       - Top-level object MUST contain `"params"` as a JSON object (if missing → `PL_STATE_ERR_CORRUPT`). Unknown top-level keys (like `"meta"`, `"futureSection"`) are cleanly skipped (forward-compatible!).
       - Pre-fill `vals[i]` from `pl_params_at(i)->def` for all `0..PL_PARAM_COUNT-1`.
       - For each `"key": value` inside `"params"`:
         - Look up `int idx = pl_params_index_of(key)`.
         - If `idx < 0`: skip the JSON value cleanly (forward-compatible with future params #96+!).
         - If `idx >= 0`: require a JSON number (or boolean `true`/`false` for `PL_PARAM_BOOL`), verify `isfinite(val)` (else `PL_STATE_ERR_CORRUPT`).
         - If `schemaVersion == 1` and `idx == PL_PARAM_PORTAMENTO_MODE`: apply the exact same migration as `DpfPresets.cpp` (`0 → -1`, `1 → 150`, `2 → 501`).
         - Clamp to `[d->min, d->max]` and store into `vals[idx]`.
     - **Otherwise** (neither `"PLST"` nor JSON `'{'`): return `PL_STATE_ERR_MAGIC` (if `n < 4` return `PL_STATE_ERR_TRUNCATED`).
     - Apply validated `PL_ParamBlock` via `pl_instance_resync(inst, &block)` + `pl_instance_request_panic(inst)` and return `PL_STATE_OK`.
2. **`hosts/dpf/PitchLabDpfPlugin.hpp` & `hosts/dpf/PitchLabDpfPlugin.cpp` (DPF State Alignment):**
   - Update `initState(1)` `"schemaVersion"` `defaultValue` from `"1"` to `"2"` and `getState("schemaVersion")` to return `"2"`.
   - In `setState("schemaVersion", value)`: parse and store `loadedSchemaVersion_.store(v, std::memory_order_relaxed)` (accept `"1"` and `"2"` cleanly without error; unknown future values clamp/ignore gracefully).
   - Update `tests/dpf_adapter_test.cpp` checks expecting `"1"` → `"2"`, and add an explicit check that `testSetState("schemaVersion", "1")` is accepted cleanly and `testGetState("schemaVersion")` still reports `"2"`.
3. **Tests (`tests/state_test.c`, `tests/overload_test.c`, `tests/param_race_test.c`):**
   - Ensure `stateBlob` buffers in `state_test.c`, `overload_test.c`, `param_race_test.c` are `8192` bytes (plenty of headroom for 95-param UTF-8 JSON ~2.4 KB).
   - Update `tests/state_test.c` to verify:
     - **S1/S2:** JSON v2 round-trip (deterministic, exact param restoration, valid UTF-8 starting with `{"schemaVersion":2,`).
     - **S3:** Bad `schemaVersion` (e.g. `0`, `99`) returns `PL_STATE_ERR_VERSION`.
     - **S4:** Truncated JSON, bad magic/junk, NaN/non-numeric param values return error without mutating instance state.
     - **S5:** Forward-compatibility (JSON with extra unknown top-level key + unknown param `"futureParam96": 42.5` loads `PL_STATE_OK`) AND backward-compatibility (partial JSON with only 3 params fills the remaining 92 with their defaults!) AND v1 JSON `portamentoMode` migration (`0 → -1`, `1 → 150`, `2 → 501`).
     - **S6:** Legacy binary `PLST` v1 backward-compatibility: handcrafted `PLST` v1 blobs with (a) exact 95 params, (b) shorter 20 params (remaining 75 default-filled), (c) longer 110 params (extra 15 skipped safely) all load `PL_STATE_OK`, while corrupt `PLST` (NaN, bad `len`, bad version) still fails cleanly.
   - Update `tests/overload_test.c` around line 581 (the corrupt-state-load check) so it corrupts a real JSON value (e.g., replaces a numeric value with `"NaN"` or breaks JSON syntax) and verifies `PL_STATE_ERR_CORRUPT`.

---

## E3 — SSOT Fixes: `PL_ParamDesc::structural`, Core Latency in `DpfPresets`, Unique Temp Files (`P1.8b`)

### Problem
1. **`hosts/dpf/PitchLabDpfUI.cpp:315-334`:** `PitchLabDpfUI::isStructural()` maintains a manual switch list that forgot `PL_PARAM_FORMANT_LOOKAHEAD`.
2. **`hosts/dpf/DpfPresets.cpp:717-730`:** `finaliseFactoryMeta()` duplicates a Vocoder-only latency formula (`pl_latency_samples(fft) + beatbox`) that produces wrong latency metadata for WSOLA, PSOLA, PSYNC, Multi-Res, or Lookahead presets.
3. **`hosts/dpf/DpfPresets.cpp:117`:** Atomic save uses a fixed `path + ".tmp"` filename, causing a race if two plugin instances save the same preset concurrently.

### Implementation
1. **`src/core/pl_params.h` & `src/core/pl_params.c` (`PL_ParamDesc::structural`):**
   - Define:
     ```c
     typedef enum {
         PL_PARAM_STRUCTURAL_NO          = 0,
         PL_PARAM_STRUCTURAL_YES         = 1,
         PL_PARAM_STRUCTURAL_CONDITIONAL = 2  /* e.g. detectorSyncMs in Manual mode */
     } PL_ParamStructural;
     ```
   - Append `int structural;` as the **14th (last) field** of `struct PL_ParamDesc` (strictly AFTER `uiGroup`, so `tests/ui_param_coverage.py` positional parsing `fields[0..9]` and `tests/params_contract_test.c` / `tests/baseline/params_golden.txt` remain **100% untouched**!).
   - Populate the 14th field on all 95 entries of `kParams[]` in `src/core/pl_params.c` (zero `-Wmissing-field-initializers` warnings under `-Wextra`):
     - `PL_PARAM_STRUCTURAL_YES`: `PL_PARAM_ENGINE_MOTOR`, `PL_PARAM_FFT_SIZE`, `PL_PARAM_OVERSAMPLING`, `PL_PARAM_PSYNC_WINDOW_MS`, `PL_PARAM_MULTIRES_SHORT_FFT`, `PL_PARAM_BEATBOX_BYPASS`, `PL_PARAM_FORMANT_LOOKAHEAD`, `PL_PARAM_DETECTOR_SYNC_MODE`.
     - `PL_PARAM_STRUCTURAL_CONDITIONAL`: `PL_PARAM_DETECTOR_SYNC_MS`.
     - `PL_PARAM_STRUCTURAL_NO`: all other 86 parameters.
   - Add helper in `pl_params.{h,c}`:
     ```c
     int pl_params_is_structural(PL_ParamId id, int detectorSyncMode);
     ```
     returning `1` for `PL_PARAM_STRUCTURAL_YES`, `1` for `PL_PARAM_STRUCTURAL_CONDITIONAL` when `id == PL_PARAM_DETECTOR_SYNC_MS && detectorSyncMode == 2` (`PL_POLY_SYNC_MANUAL`), else `0`.
   - Update `hosts/dpf/PitchLabDpfUI.cpp`: `PitchLabDpfUI::isStructural(int index)` becomes a 3-line delegation to `pl_params_is_structural(static_cast<PL_ParamId>(index), syncMode)`.
   - Add assertions in `tests/params_test.c` checking `PL_PARAM_FORMANT_LOOKAHEAD` and all structural/conditional flags.
2. **Core nominal latency helper + `hosts/dpf/DpfPresets.cpp`:**
   - Export a single pure-C11 helper in `src/dsp/pl_poly_engine.{h,c}`:
     ```c
     int pl_poly_engine_nominal_latency_for_config(
         int motor, int fftSize, int psyncWindowMs, double sampleRate,
         int beatboxEnabled, int formantLookahead, int formantMode,
         int pitchSource, int detectorSyncMode, float detectorSyncMs);
     ```
     (or reuse the exact internal motor-delay + beatbox + lookahead + detector-sync calculation from `pl_poly_engine.c:365-415` so there is literally ONE formula in the entire repo!).
   - In `hosts/dpf/DpfPresets.cpp`: `finaliseFactoryMeta(DpfPreset& p)` calls `pl_poly_engine_nominal_latency_for_config(...)` using the preset's parameters at `kFactorySampleRate` — zero duplicate formula!
   - In `hosts/dpf/DpfPresets.cpp` (`writeTextFileAtomic`, line ~117): replace `path + ".tmp"` with a unique per-save temp path:
     ```cpp
     static std::atomic<uint64_t> sTmpSeq{0};
     const uint64_t seq = sTmpSeq.fetch_add(1u, std::memory_order_relaxed);
     const std::string tmp = path + ".tmp."
         + std::to_string(static_cast<unsigned long>(getpid()))
         + "." + std::to_string(seq);
     ```
     (Note: `listDir` already requires `endsWith(fileName, ".json")`, so `.json.tmp.<pid>.<seq>` is automatically ignored; clean up `tmp` on write/rename failure via `std::remove(tmp.c_str())`.)
   - Update/add assertion in `tests/dpf_presets_test.cpp` verifying factory presets using non-Vocoder motors (e.g. WSOLA or Lookahead) report exact core latency rather than Vocoder FFT latency, and atomic save leaves no `.tmp.*` files behind.

---

## E4 — `DpfVizStage` GL Resource & State Safety + 5-File Split (`P1.8c`)

### Problem
1. **`hosts/dpf/DpfVizStage.cpp:651-653, 1364-1381, 1450-1452`:** Waterfall GL texture `tex_` is leaked on every UI close, and `ensureWaterfallTexture()` / `uploadWaterfallColumn()` overwrite `GL_TEXTURE_BINDING_2D` and `GL_UNPACK_ALIGNMENT` without saving/restoring previous GL state.
2. **`hosts/dpf/DpfVizStage.cpp` (3,095 LOC):** Monolithic UI file mixing FFT/LPC analyzer math, Pitch Piano-Roll, Spectrum, Waterfall, and X-Ray tabs.

### Implementation
1. **GL state preservation & texture cleanup:**
   - Add `void releaseGlResources();` to `pldpf::DpfVizStage` in `hosts/dpf/DpfVizStage.hpp`:
     ```cpp
     void DpfVizStage::releaseGlResources()
     {
         if (tex_ != 0)
         {
             GLuint id = static_cast<GLuint>(tex_);
             glDeleteTextures(1, &id);
             tex_ = 0;
         }
     }
     ```
   - Call `viz_.releaseGlResources();` in `PitchLabDpfUI::~PitchLabDpfUI()` right BEFORE `ImGui_ImplOpenGL3_Shutdown()` (while the GL context is still current and valid!). Keep `~DpfVizStage()` safe when `tex_ == 0` (headless `dpf_viz_test` has no GL context and never allocates a GL texture).
   - In `ensureWaterfallTexture()` and `uploadWaterfallColumn()`: save and restore `GL_TEXTURE_BINDING_2D` (`GLint prevTex = 0; glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);`) and `GL_UNPACK_ALIGNMENT` (`GLint prevAlign = 4; glGetIntegerv(GL_UNPACK_ALIGNMENT, &prevAlign);`) before returning!
2. **Clean 5-file split of `DpfVizStage.cpp`:**
   - Create private internal helper header `hosts/dpf/DpfVizStageInternal.hpp` holding the shared constants (`kFMin`, `kFMax`, `kDbMin`, `kDbMax`, etc.) and small inline math/formatting helpers (`clampf`, `lerp`, `freqToNorm`, `midiToHz`, `hzToMidi`, note-name helpers) currently in the anonymous namespace of `DpfVizStage.cpp`.
   - Split `DpfVizStage` method definitions cleanly across 5 `.cpp` files (zero change to the public `DpfVizStage` class API in `DpfVizStage.hpp`!):
     1. `hosts/dpf/DpfVizStage.cpp` — constructor/destructor, `setTab`, `cancelSplitDrag`, `ensureCepFormant`, `pushHistory`, `ensureFft`, `rebuildTables`, `computeLpcEnvelopeDb`, `decayToFloor`, `envelopeVisible`, `allAtFloor`, `computeSpectra`, `drawStageHeader`, `draw`, plus `#ifdef PL_VIZ_TEST_HOOKS` test helpers.
     2. `hosts/dpf/DpfVizPitch.cpp` — `computePitchBounds`, `pitchZoomSpanSemis`, `nearestPitchZoomStep`, `computePitchFitTarget`, `stepPitchFitViewport`, `syncPitchScrollFromView`, `applyPitchScrollToView`, `setPitchZoomMode`, `disengagePitchFit`, `stepPitchZoom`, `drawPitch`.
     3. `hosts/dpf/DpfVizSpectrum.cpp` — `drawSpectrum` (and Spectrum-only static helpers).
     4. `hosts/dpf/DpfVizWaterfall.cpp` — `ensureWaterfallTexture`, `waterfallColor`, `uploadWaterfallColumn`, `releaseGlResources`, `drawWaterfall`.
     5. `hosts/dpf/DpfVizXray.cpp` — `drawXray` (and X-Ray-only static helpers).
   - Register all 5 `.cpp` files in:
     - `hosts/dpf/CMakeLists.txt` (`FILES_UI` AND `set_source_files_properties(... -Wall -Wextra)`),
     - `tests/CMakeLists.txt` (`pl_dpf_viz_test` source list + `-Wall -Wextra`).
   - Verify `make test-dpf` (`dpf_viz`, `dpf_presets`, `dpf_adapter` under ASan/UBSan) and `make` (all 4 plugin formats) compile cleanly with 0 warnings!

---

## E5 — Dead Code & Legacy Test Cleanup + Shared Sibilant Helper (`P3.1`)

### Problem
Over 3,100 LOC of obsolete early-milestone infrastructure (`pl_factor_resolver.c`, `pl_factor_source.c`, `pl_factor_chain.c`, `pitch_shifter_codec.c`, `pl_engine.c`, `pl_output_gate.c`, runtime DFS/BFS graph validator `pl_router.c`, unused `inMean`/`inStd` arrays in `pl_formant_weights.h`) and duplicate sibilant-feature DSP code between `pl_transient_bypass.c` and `pl_pitch_detect.c` remain in the build with zero production callers.

### Implementation
1. **Extract shared MIDI/Pitch-Source types into a minimal header:**
   - Create `src/midi/pl_midi_types.h` (pure C11, header-only, zero implementation needed) containing ONLY the actively used constants & types previously living in `pl_factor_resolver.h`:
     - `PL_FACTOR_MIN` (`0.125f`), `PL_FACTOR_MAX` (`16.0f`)
     - `PL_PitchSource` (`PL_SRC_FREE` .. `PL_SRC_FIXED_STACK`)
     - `PL_PitchReference` (`PL_REF_SNAP_TO_NOTE` .. `PL_REF_FIXED_A4`)
     - `PL_MidiInType` (`PL_MIDIIN_NOTE_ON` .. `PL_MIDIIN_CC`)
     - `PL_MidiInEvent` struct
   - Replace all `#include "pl_factor_resolver.h"` across `src/`, `hosts/dpf/`, and remaining `tests/` with `#include "pl_midi_types.h"`.
2. **Delete obsolete production modules & update `CMakeLists.txt`:**
   - Delete:
     - `src/midi/pl_factor_resolver.c`, `src/midi/pl_factor_resolver.h`
     - `src/midi/pl_factor_source.c`, `src/midi/pl_factor_source.h`
     - `src/midi/pl_factor_chain.c`, `src/midi/pl_factor_chain.h`
     - `src/dsp/pitch_shifter_codec.c`, `src/dsp/pitch_shifter_codec.h`
     - `src/dsp/pl_engine.c`, `src/dsp/pl_engine.h`
     - `src/dsp/pl_output_gate.c`, `src/dsp/pl_output_gate.h`
   - In `src/core/pl_instance.c`:
     - Remove `#include "pl_engine.h"`, `#include "pl_factor_chain.h"`, and `s->swapEngine`.
     - Replace the 2 wrapper calls (`pl_engine_latency(s->swapEngine)` → `pl_poly_swap_latency(s->polySwap)` and `pl_engine_process(s->swapEngine, &b)` → direct `pl_poly_swap_process(...)` call!).
   - In `CMakeLists.txt`:
     - Remove the deleted `.c` files from `pl_dsp` and `pl_midi` targets (and their `-Wall -Wextra` property lists).
     - Remove the `pl_engine` static library target and drop `pl_engine` from `pl_instance` / `pl_core` link lists.
     - Check `src/dsp/pl_compat.h` and `src/core/pl_params.{h,c}` comments/includes for stale references to `pitch_shifter_codec.h` (note: `pl_params_fft_option_from_index` / `pl_params_oversampling_option_from_index` in `pl_params.{h,c}` can remain as pure integer helpers so `params_test.c` stays green without needing `pitch_shifter_codec.h`).
3. **Replace `src/core/pl_router.{h,c}` DFS/BFS graph engine with a compact table:**
   - Keep `PL_RoutePlan` struct and `PL_ROUTE_SLOT_*` bits in `src/core/pl_router.h` (used by `pl_instance.h` / `pl_instance.c`).
   - Replace the 310-line runtime DFS/BFS validator in `src/core/pl_router.c` with a ~35-line pure `O(1)` lookup table function:
     ```c
     void pl_router_plan_for_source(int pitch_source, PL_RoutePlan* plan);
     ```
     mapping each of the 7 `PL_PitchSource` values (unknown → `PL_SRC_FREE`) directly to the exact same `PL_RoutePlan` field values as before!
   - Update `pl_instance.c` (`:2545`, `:4450`) to call `pl_router_plan_for_source(...)` directly — zero DFS/BFS per audio block!
4. **Remove unused `inMean`/`inStd` in `src/dsp/pl_formant_weights.h`:**
   - Remove `inMean` and `inStd` fields from `struct PL_FormantModelWeights`, remove the 6 unused `pl_fnn_m{0,1,2}_input_{mean,std}` static arrays, and remove them from the `PL_FNN_MODELS[]` initializer rows.
   - Verify both `NN=1` and `NN=0` builds compile with 0 warnings and `formant_nn` + `package_h` tests pass bit-identically.
5. **Extract shared full-rate sibilant feature helper (`src/dsp/pl_sibilant_feat.h`):**
   - Create a small header-only (inline `static`) C11 helper `src/dsp/pl_sibilant_feat.h` encapsulating the identical 1-pole HP (~3.5 kHz) + 1-pole LP (850 Hz) + ZCR + RMS block accumulator shared between `src/dsp/pl_transient_bypass.c` (`:197-220`) and `src/analysis/pl_pitch_detect.c` (full-rate sibilant hop guard).
   - **Critical bit-identity rule:** Keep the exact floating-point filter coefficients, order of operations, denormal clamp (`1.0e-20f`), `double` energy sums, and `1.0e-9f` denominator unchanged so `instance_render`, `lpc_cepstrum`, `lpc_speech_formant`, `vocoder_transients`, `hard_attack_deep_pitch`, and `pitch_detectors` remain **100% bit-identical**! (Check both files' exact HP cutoff/coefficients before merging: if `pl_pitch_detect.c` and `pl_transient_bypass.c` use different HP cutoffs, pass the cutoff Hz into `pl_sibilant_feat_prepare(state, sr, hpHz, lpHz)` so each caller keeps its exact original filter response!)
6. **Legacy test cleanup & replacement coverage (`tests/` & `tests/CMakeLists.txt`):**
   - **Delete pure legacy tests + their CTest entries:**
     - `tests/factor_source_test.c`
     - `tests/factor_chain_test.c`
     - `tests/engine_test.c`
     - `tests/gate_test.c`
     - `tests/latency_test.c`
     - `tests/offline_render_test.c` + `tests/baseline/offline_render.txt`
     - `tests/latency_matrix_test.c` + `tests/baseline/latency_matrix.txt` (also remove `latency_matrix` from `foreach(_pl_ref_test ...)` in `tests/CMakeLists.txt` so only `ab_null` remains in `-L ref`!)
     - `tests/reference_note_test.c`
     - `tests/reference_test.c`
     - `tests/reference_mode_test.c`
     - `tests/midi_in_test.c`
   - **Add dedicated unit test `tests/reference_track_test.c`** (registered in `tests/CMakeLists.txt` with `pl_add_rt_guard` and label `core`):
     - Tests `pl_reference_track.c` directly: initial silence → inactive, 100 ms occupancy onset → active, 5 s steady-signal flicker-free hysteresis, drop below off-threshold → inactive, reset, and P0.10 loud-signal-then-silence NaN/catastrophic-cancellation protection (ensures `sumSq` never goes NaN and track cleanly deactivates!).
   - **Prune dead codec/resolver code from mixed tests (preserving all active production test assertions!):**
     - `tests/mono_chain_test.c`: remove dead `pitch_shifter_codec` comparison in T0 (keep `pl_latency_samples(4096) == pl_instance_latency()` and T1–T6 intact).
     - `tests/p7_lifecycle_test.c`: remove L1 (codec), keep L2 (`PL_PolyEngine`), L3 (`PL_MidiDelay`), L4 (`PL_PitchDetect` + `PL_MidiOut`).
     - `tests/load_profile_test.c`: remove dead codec job (scenarios 1 & 2 on codec), keep `PL_PolyEngine` / `PL_Bend` / `PL_MidiDelay` / `PL_MidiOut` audio-thread load & overload checks under RT-Guard (or run scenario 1 block-size matrix on `PL_PolyEngine`!).
     - `tests/mixer_test.c`: replace the single `pitch_shifter_codec` helper block (`:840-884`) with `sparta_pitchShift` or `PL_PolyEngine`, keeping X1–X7 intact.
     - `tests/regression_test.c`: remove R2 (dead codec), keep R3–R6 (`PL_PolyEngine` + `PL_Bend`).
     - `tests/bend_repro_test.c`: keep P1 (`PL_PolyEngine` + `PL_Bend`) and convert M1 to `PL_PolyEngine` with `voiceCeiling = 1` + `PL_Bend` (verifying MIDI Mono bend on the real production path!).
     - `tests/attack_test.c`: keep A1 (`PL_PolyEngine` attack snap), remove dead `PL_FactorResolver` A2–A5.
     - `tests/router_test.c`: adapt to test the new compact `pl_router_plan_for_source()` table for all 7 `PL_PitchSource` modes + unknown fallback + R3 `PL_Instance` determinism & R4 RT-Guard!
   - **Double-check:** `tests/baseline/instance_render.txt`, `tests/baseline/params_golden.txt`, and `tests/baseline/dataset_golden.csv` MUST show zero diff in `git status` / `git diff`!

---

## E6 — RT-Guard Allocator Hooks & Remaining CI/Test Cleanups (`P3.3` + `OPEN_TOPICS.md` § 4)

### Problem
1. **`tests/support/pl_rt_guard.c` & `tests/CMakeLists.txt:523-539`:** `--wrap` currently intercepts only `malloc`, `calloc`, `realloc`, `free`. Aligned allocators (`aligned_alloc`, `posix_memalign`, `memalign`, `valloc`) bypass the RT-Guard trap.
2. **`OPEN_TOPICS.md` § 4 minor warnings / test leftovers:**
   - `-Wtsan` warning on `atomic_thread_fence` in `src/dsp/pl_poly_swap.c` (and `pl_instance.c` / `DpfTelemetryBridge.hpp`) during TSan builds.
   - Redundant `plugin.testService()` call inside the audio thread loop of `DPF16` in `tests/dpf_adapter_test.cpp` (the service thread is already running concurrently).
   - 3 minor pre-existing warnings in `tests/voice_unison_test.c`, `tests/instance_test.c`, and `hosts/dpf/PitchLabDpfUIDeckHarmony.cpp`.

### Implementation
1. **Extend RT-Guard (`tests/support/pl_rt_guard.c`, `tests/CMakeLists.txt`, `tests/rt_guard_test.c`):**
   - In `tests/CMakeLists.txt` (`pl_add_rt_guard`): add linker wraps `--wrap=aligned_alloc`, `--wrap=posix_memalign`, `--wrap=memalign`, `--wrap=valloc` alongside `malloc/calloc/realloc/free`.
   - In `tests/support/pl_rt_guard.c`: implement `__wrap_aligned_alloc`, `__wrap_posix_memalign`, `__wrap_memalign`, `__wrap_valloc` forwarding to `__real_*` and calling `pl_rt_guard_record(...)` when `t_depth > 0`. (Guard `_GNU_SOURCE` / `<stdlib.h>` cleanly with zero warnings under `-Wall -Wextra`.)
   - In `tests/rt_guard_test.c`: add self-test assertions verifying that `aligned_alloc` and `posix_memalign` inside `pl_rt_guard_enter`/`exit` are caught and counted as violations, and pass cleanly outside the guarded region.
2. **TSan `-Wtsan` fence hygiene (`src/dsp/pl_poly_swap.c`, `src/core/pl_instance.c`, `hosts/dpf/DpfTelemetryBridge.hpp`):**
   - Note: `atomic_thread_fence` is needed on real weak-memory hardware (ARM64), while GCC emits `-Wtsan` because TSan models synchronization via atomic variables rather than standalone fences (our seqlocks already pair `seq` loads/stores with `memory_order_acquire`/`memory_order_release`).
   - Guard standalone `atomic_thread_fence(...)` calls in the seqlock helpers with `#if !defined(__SANITIZE_THREAD__)` (in C/C++: `#if !defined(__SANITIZE_THREAD__) && !(defined(__has_feature) && __has_feature(thread_sanitizer))`) so real Release/ARM64 builds keep full fences while TSan builds produce **0 `-Wtsan` warnings**!
3. **`tests/dpf_adapter_test.cpp` (`DPF16`):**
   - Remove the redundant `plugin.testService();` inside the audio-thread loop (around line 2353) — keep only the dedicated service thread calling `testService()` concurrently with audio + UI threads.
4. **Fix the 3 pre-existing minor warnings (`OPEN_TOPICS.md` § 4):**
   - Inspect and cleanly silence the 3 pre-existing compiler warnings in `tests/voice_unison_test.c`, `tests/instance_test.c`, and `hosts/dpf/PitchLabDpfUIDeckHarmony.cpp` without changing any logic or test assertions.

---

## E7 — Verification, Post-Change Benchmark & Acceptance Gates

### 1. Post-Change `P1.5` Benchmark (in `tmp/`)
Recompile and run `tmp/p1_5_measure.c` against the post-change Release `build-dpf/libpl_*.a` (note: remove `libpl_engine.a` from the link line since `pl_engine` is deleted!) and compare against the pre-change baseline:
- **RAM @ 48 kHz & 96 kHz** for all 5 motors: expected dramatic drop (especially Phase Vocoder, PSOLA, WSOLA — no longer carrying 16× unused PSYNC/PSOLA/Vocoder/LPC allocations!).
- **Prepare 1× & Live Swap `service()` ms**: expected measurable drop across all motors.
- **DPF Startup**: `1×` build instead of `3×` build (verified both via `DPF18` `prepareCount == 1` and wall-clock timing).

### 2. Mandatory Automated Gates (ALL MUST BE GREEN)
Run in this exact order on the feature branch:
1. `make test` (`NN=1`, all remaining `ctest -L core` tests green, incl. `state`, `params`, `params_contract`, `reference_track`, `rt_guard`, `router`, `instance_render`, `multi_sr_block`, `mode_switch_stress`, `dpf_adapter` w/ `DPF18`, `dpf_presets`, `dpf_viz`)
2. `make test NN=0` (all tests green without Formant-NN)
3. `make test-dpf` (ASan + UBSan on `dpf_adapter`, `dpf_presets`, `dpf_viz`: **3/3 green**, 0 leaks, 0 UB)
4. `make` (Release DPF build producing all 4 plugin artifacts CLAP/LV2/VST3/Standalone in `build-dpf/bin/`, **0 warnings** on own code)
5. `python3 tests/ui_param_coverage.py` (**95/95 green**)
6. `./scripts/ci.sh` (full CI pipeline: pure core, DPF build, ASan/UBSan + TSan with `NN=1` & `dpf_adapter` & `PL_RACE_STRESS=1`, `ab_null`, and `engine_stability` slow test — **0 TSan reports**, **0 `-Wtsan` warnings**)
7. **Baseline & Hygiene Verification:**
   - `git diff -- tests/baseline/instance_render.txt tests/baseline/params_golden.txt tests/baseline/dataset_golden.csv` → **empty**!
   - Only `tests/baseline/offline_render.txt` and `tests/baseline/latency_matrix.txt` are deleted (per approved E5 decision).
   - `git status` shows no untracked build artifacts or `tmp/` files staged.

---

## Summary of Files Changed / Deleted / Added

| Task | Created | Modified | Deleted |
| :--- | :--- | :--- | :--- |
| **E1 (`P1.5`)** | — | `src/dsp/pl_voice_pool.c`, `src/dsp/pl_poly_engine.c`, `hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`, `tests/dpf_adapter_test.cpp` | — |
| **E2 (`P1.8a`)** | — | `src/core/pl_instance.{h,c}`, `hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`, `tests/state_test.c`, `tests/overload_test.c`, `tests/param_race_test.c`, `tests/dpf_adapter_test.cpp` | — |
| **E3 (`P1.8b`)** | — | `src/core/pl_params.{h,c}`, `src/dsp/pl_poly_engine.{h,c}`, `hosts/dpf/PitchLabDpfUI.cpp`, `hosts/dpf/DpfPresets.cpp`, `tests/params_test.c`, `tests/dpf_presets_test.cpp` | — |
| **E4 (`P1.8c`)** | `hosts/dpf/DpfVizStageInternal.hpp`, `hosts/dpf/DpfVizPitch.cpp`, `hosts/dpf/DpfVizSpectrum.cpp`, `hosts/dpf/DpfVizWaterfall.cpp`, `hosts/dpf/DpfVizXray.cpp` | `hosts/dpf/DpfVizStage.{hpp,cpp}`, `hosts/dpf/PitchLabDpfUI.cpp`, `hosts/dpf/CMakeLists.txt`, `tests/CMakeLists.txt` | — |
| **E5 (`P3.1`)** | `src/midi/pl_midi_types.h`, `src/dsp/pl_sibilant_feat.h`, `tests/reference_track_test.c` | `CMakeLists.txt`, `src/core/pl_router.{h,c}`, `src/core/pl_instance.{h,c}`, `src/dsp/pl_formant_weights.h`, `src/dsp/pl_transient_bypass.c`, `src/analysis/pl_pitch_detect.c`, `hosts/dpf/*.cpp` (include update), `tests/CMakeLists.txt`, `tests/{mono_chain,p7_lifecycle,load_profile,mixer,regression,bend_repro,attack,router}_test.c` | `src/midi/pl_factor_{resolver,source,chain}.{c,h}`, `src/dsp/{pitch_shifter_codec,pl_engine,pl_output_gate}.{c,h}`, `tests/{factor_source,factor_chain,engine,gate,latency,offline_render,latency_matrix,reference_note,reference,reference_mode,midi_in}_test.c`, `tests/baseline/{offline_render,latency_matrix}.txt` |
| **E6 (`P3.3`)** | — | `tests/support/pl_rt_guard.c`, `tests/CMakeLists.txt`, `tests/rt_guard_test.c`, `src/dsp/pl_poly_swap.c`, `src/core/pl_instance.c`, `hosts/dpf/DpfTelemetryBridge.hpp`, `tests/dpf_adapter_test.cpp`, `tests/voice_unison_test.c`, `tests/instance_test.c`, `hosts/dpf/PitchLabDpfUIDeckHarmony.cpp` | — |
