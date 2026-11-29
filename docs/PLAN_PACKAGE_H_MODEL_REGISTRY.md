# Package H Implementation Plan — Multi-Model Compile-Time Registry, Unified Dropdowns & One-Command CLI Training Tools

- **Target branch:** `feat/package-h-model-registry` (branched from `main` at `61bee4f`)
- **Reference audit:** `docs/DSP_AUDIT_2026-11-26.md` (§4 Package H)
- **Designed for:** Unambiguous step-by-step execution (suitable for Hydrogen `Medium`/`High` OR DeepSeek — every file, struct, parameter index, migration rule, and test gate is explicitly specified below).
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/dsp`, `src/core`, `src/analysis`, `src/midi`) is **pure C11**, zero JUCE/host includes, zero audio-thread allocations/locks/logs/file-IO.
  - All neural network models are **compiled directly into the plugin** via generated C headers (`src/dsp/pl_formant_weights.h`, `src/dsp/pl_beatbox_weights.h`) — NO runtime file loading dialog, NO filesystem IO on the audio thread!
  - Switching models at runtime ONLY swaps a `const` struct pointer (`0` extra CPU, `0` extra RAM, click-free).
  - **Parameter contract & DAW preset migration (`AGENTS.md`):**
    - `formantMode` drops legacy choice `3` (`"bewahren (NN)"`) → choices become `0 = Aus`, `1 = Bewahren`, `2 = Entfernen` (existing indices `0, 1, 2` UNCHANGED!).
    - **Mandatory DAW state migration** in `src/PluginProcessor.cpp::setStateInformation()`: if an existing saved DAW project has `formantMode == 3`, migrate cleanly to `formantMode = 1 (Bewahren)` + `formantModel = 1` (first compiled NN model, or `0` if `NN=0` build)!
    - Append **1 new host parameter** at the end of `PL_ParamId` (`PL_PARAM_FORMANT_MODEL`, index `34`, `PL_PARAM_COUNT: 34 -> 35`, `vst3_param_probe: 36` total / `0` MIDI CC): Choice `0 = "Nativ"`, `1..N = <compiled Formant NN model names>`.
    - Extend `beatboxBypass` (existing index `33`, keeping `0 = "Aus"` UNCHANGED!) to: `0 = "Aus"`, `1 = "Nativ"` (DSP fallback), `2..M = <compiled Beatbox NN model names>`.
    - Update `tests/baseline/params_golden.txt` (explicitly report the exact diff in the final summary!), `tests/params_test.c`, `tests/CMakeLists.txt`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`.
  - **Zero audio golden changes** (`ab_null`, `offline_render`, `instance_render` 100 % bit-identical!). Do NOT touch `./datasets/`, do NOT commit `tmp/*`, `build*/*`, or `build-dg/*`, and do NOT run `git push`.

---

## Deliverable H.1 — Versioned `models/` Directory & Filename-Based Multi-Model Export

### 1. Create Versioned `models/` Folder Structure (Committed in Git)
- Create two directories in the repo root:
  - `models/formant/`
  - `models/beatbox/`
- Populate initial baseline models from the existing trained JSONs in `build-dg/models/`:
  - Copy `build-dg/models/formant_model_48000.json` → `models/formant/Default.json` (662 KB)
  - Copy `build-dg/models/beatbox_sep_48000.json` → `models/beatbox/Nicolas.json` (715 KB)
- **Naming convention (automatic from filename — NEVER edit JSON internals to rename!):**
  - Display name = filename stem with `_` replaced by space (e.g., `Default.json` → `"Default"`, `Nicolas_Voice.json` → `"Nicolas Voice"`).
  - Deterministic sort order: `"Default"` first (if present), then case-insensitive alphabetical by stem.
  - Add a short `models/README.md` explaining: drop any trained `.json` into `models/formant/` or `models/beatbox/`, run the exporter (`uv run pitchlab-export-weights` / `uv run pitchlab-export-beatbox`), and rebuild (`make buildnn`) — the new model appears automatically in the dropdown!

### 2. Multi-Model Formant Weight Exporter (`ml/src/pitchlab_ml/export_weights.py`)
Update `export_weights.py` (`pitchlab-export-weights`) to scan `models/formant/*.json` (default `--models-dir ../models/formant`, fallback `--input <single.json>` kept compatible!) and emit `src/dsp/pl_formant_weights.h` with:
```c
typedef struct PL_FormantModelWeights {
    const char*  name;
    const float* inMean;  /* [65] */
    const float* inStd;   /* [65] */
    const float* outMean; /* [64] */
    const float* outStd;  /* [64] */
    const float* w0;      /* [65 * 64] */
    const float* b0;      /* [64] */
    const float* w1;      /* [64 * 128] */
    const float* b1;      /* [128] */
    const float* w2;      /* [128 * 64] */
    const float* b2;      /* [64] */
    const float* w3;      /* [64 * 64] */
    const float* b3;      /* [64] */
} PL_FormantModelWeights;

#define PL_FNN_MODEL_COUNT ( /* N >= 1 */ )
static const PL_FormantModelWeights PL_FNN_MODELS[PL_FNN_MODEL_COUNT] = { ... };
```
- Validate every JSON's layer shapes (`65->64->128->64->64`) on export; fail clearly with filename if a JSON has incompatible dimensions.
- Keep bit-identical `float` precision (`%.8e` or exact hex/decimal float literals) so `formant_nn` tests remain bit-identical for `Default.json`!

### 3. Multi-Model Beatbox Weight Exporter (`ml/src/pitchlab_ml/beatbox_export.py`)
Update `beatbox_export.py` (`pitchlab-export-beatbox`) to scan `models/beatbox/*.json` (default `--models-dir ../models/beatbox`) and emit `src/dsp/pl_beatbox_weights.h` with:
```c
typedef struct PL_BeatboxModelWeights {
    const char*  name;
    int          fftSize;
    int          hopSize;
    int          nBands;
    int          hiddenSize;
    const float* featMean;   /* [2 * nBands] */
    const float* featInvStd; /* [2 * nBands] */
    /* fc_in, gru1, gru2, fc_out weight/bias pointers matching current pl_beatbox_weights.h */
    ...
} PL_BeatboxModelWeights;

#define PL_BBNN_MODEL_COUNT ( /* M >= 1 */ )
static const PL_BeatboxModelWeights PL_BBNN_MODELS[PL_BBNN_MODEL_COUNT] = { ... };
```
- Validate every JSON's dimensions (`fftSize=1024, hopSize=128, nBands=40, hiddenSize=48`) on export.
- Keep bit-identical `float` values so `beatbox_sep` parity (`1.49e-6`) stays unchanged for `Nicolas.json`!

---

## Deliverable H.2 — Easy One-Command CLI Training Scripts (Optional `--log-file`)

**Files:** `ml/src/pitchlab_ml/beatbox_train.py`, `ml/src/pitchlab_ml/train.py`, NEW `ml/src/pitchlab_ml/train_formant_dir.py`, `ml/pyproject.toml`, `ml/README.md`

### 1. Unified Logging Behavior (BOTH Training Scripts)
- `--log-file <path>` is **OPTIONAL** (default: `None`):
  - When omitted: log directly to `stdout` (`flush=True` every epoch).
  - When provided: write live-flushed (`flush=True`) to BOTH `<path>` AND `stdout` so `tail -F <path>` works anytime.

### 2. Upgrade `pitchlab-train-beatbox` (`ml/src/pitchlab_ml/beatbox_train.py`)
- Add clean folder-based CLI options (keeping the existing default PitchLab `datasets/` mode working if folders are omitted!):
  - `--voiced-dir <path>`: load ALL `.wav` files recursively from `<path>` as the Harmonic/Vocal pool (`H`).
  - `--unvoiced-dir <path>`: load ALL `.wav` files recursively from `<path>` as the Beatbox/Percussive pool (`P`).
  - `--name <ModelName>` (e.g., `Nicolas`, `StudioDrums`): saves best checkpoint directly to `models/beatbox/<ModelName>.json` (default output dir `../models/beatbox`).
  - `--export` (default `True`, `--no-export` to skip): automatically runs `pitchlab-export-beatbox` after training finishes so `src/dsp/pl_beatbox_weights.h` is immediately ready for `make buildnn`!
  - `--log-file <path>` (optional, default `None` → `stdout` only).
  - Keep automatic 80/20 leak-free holdout split per file (last 20 % of every file held out for validation), full GPU VRAM preloading, and auto-batching for RTX 3080 Ti!
- Example usage for Nicolas:
  ```sh
  cd ml
  uv run pitchlab-train-beatbox --voiced-dir /path/to/vocals --unvoiced-dir /path/to/beatbox --name MeinBeatbox
  # Optional with live tail -F log:
  uv run pitchlab-train-beatbox --voiced-dir ... --unvoiced-dir ... --name MeinBeatbox --log-file ../tmp/bb.log
  ```

### 3. New One-Command Formant Trainer: `pitchlab-train-formant-dir` (`ml/src/pitchlab_ml/train_formant_dir.py`)
Register `pitchlab-train-formant-dir = "pitchlab_ml.train_formant_dir:main"` in `ml/pyproject.toml`:
- CLI options:
  - `--wav-dir <path>` (required): folder full of clean vocal `.wav` files (recursive scan; supports 44.1 / 48 / 96 kHz, resampled or filtered to `--rate 48000` by the existing C extractor `pl_dataset_gen`!).
  - `--name <ModelName>` (required, e.g., `Nicolas`): saves best model directly to `models/formant/<ModelName>.json`.
  - `--epochs <int>` (default `150`), `--batch-size <int>` (default `0` = auto-select large GPU batch `4096..32768` for 85–100 % GPU saturation!), `--rate <int>` (default `48000`).
  - `--log-file <path>` (optional, default `None` → `stdout` only; live `flush=True`!).
  - `--export` (default `True`, `--no-export` to skip): automatically invokes `pitchlab-export-weights` at the end!
- End-to-end automated pipeline inside `train_formant_dir.py`:
  1. Locate (or build via `cmake --build ../build-dsgen --target pl_dataset_gen`) the C LPC feature extractor `pl_dataset_gen` (check `tools/pl_dataset_gen.c` and existing `build-dsgen/` to pass exact CLI flags!).
  2. Run `pl_dataset_gen` on `--wav-dir` into a temp working dir (`build-dg/custom_<name>/`) to produce the exact 64-order reflection-coefficient CSV (`dataset_48000.csv`).
  3. Run `prepare` logic on that CSV to create `frames_48000.npz` + `pairs_48000.npz` (80/20 split by file or time block so even a single long WAV splits cleanly without leakage!).
  4. Run GPU-saturated `train.py` (`--hidden-sizes 64,128,64`, continuum pairing, spectral envelope dB loss, optional `--log-file` with live `flush=True` — add `--log-file` support directly to `train.py` too!).
  5. Copy best `formant_model_48000.json` → `models/formant/<ModelName>.json` and run `pitchlab-export-weights`!
- **Verify H.2 with a fast 3-epoch smoke test** (NOT overwriting `models/formant/Default.json` or `models/beatbox/Nicolas.json` — use `--no-export` + `--out-dir ../tmp/smoke_models` and delete temp files after verifying!).

---

## Deliverable H.3 — Runtime Multi-Model Selection in C11 Core (`pl_formant_nn`, `pl_lpc`, `pl_beatbox_sep`)

### 1. Formant NN Model Selection (`src/dsp/pl_formant_nn.{h,c}`, `src/dsp/pl_lpc.{h,c}`)
- In `pl_formant_nn.h`:
  - `int pl_formant_nn_model_count(void);` (returns `PL_FNN_MODEL_COUNT` when `PL_ENABLE_FORMANT_NN == 1`, else `0`).
  - `const char* pl_formant_nn_model_name(int index);` (returns `PL_FNN_MODELS[index].name` for `0 <= index < count`, else `NULL`).
  - `void pl_formant_nn_set_model(PL_FormantNN* nn, int modelIndex);` (clamps `modelIndex` to `[0 .. count-1]`; stores `nn->modelIndex` — `pl_formant_nn_predict()` simply reads `const PL_FormantModelWeights* m = &PL_FNN_MODELS[nn->modelIndex];`! `smoothK` keeps smoothing across model changes so switching models live while singing is 100 % click-free!).
- In `pl_lpc.{h,c}`:
  - Add `void pl_lpc_set_nn_model(PL_Lpc* l, int modelIndex);` and `int pl_lpc_get_nn_model(const PL_Lpc* l);` (forwards to `pl_formant_nn_set_model(&l->nn, modelIndex)`).
  - Keep `pl_lpc_set_nn_enabled(l, enabled)` working cleanly: `formantModel == 0` (`"Nativ"`) → `nnEnabled = 0`; `formantModel >= 1` → `nnEnabled = 1` + `pl_lpc_set_nn_model(l, formantModel - 1)`!
- In `pl_voice_pool.{h,c}`:
  - Add `int formantModel;` (`0 = Nativ`, `1..N = NN model index + 1`) mirrored to every `vo->lpc` AND to `pool->diagNn` (so the analyzer curve in the UI shows the selected NN model!).
  - When `formantMode == PL_FORMANT_PRESERVE`:
    - If `formantModel == 0` (`"Nativ"`): `vo->lpc` runs classic LPC (`nnEnabled = 0`), `vo->engine` (Phase Vocoder) runs Cepstrum `PRESERVE`.
    - If `formantModel >= 1` (`NN` model, when `PL_ENABLE_FORMANT_NN == 1`): `vo->lpc` runs `nnEnabled = 1` with `modelIndex = formantModel - 1` (and for `Phase Vocoder` `vo->engine`, same as before: Cepstrum preserve since Vocoder doesn't run `pl_lpc`).

### 2. Beatbox Separator Multi-Model Selection (`src/dsp/pl_beatbox_sep.{h,c}`)
- In `pl_beatbox_sep.h`:
  - `int pl_beatbox_sep_model_count(void);` (returns `PL_BBNN_MODEL_COUNT` when `PL_ENABLE_FORMANT_NN == 1`, else `0`).
  - `const char* pl_beatbox_sep_model_name(int index);` (returns `PL_BBNN_MODELS[index].name` for `0 <= index < count`, else `NULL`).
  - `void pl_beatbox_sep_set_mode(PL_BeatboxSep* s, int mode);`
    - `mode == 0` (or invalid): inactive (caller skips processing).
    - `mode == 1`: `"Nativ"` → runs pure-C11 DSP fallback separator!
    - `mode >= 2`: NN model `idx = mode - 2` (clamped to `[0 .. count-1]`; if `NN=0` build where `count == 0`, gracefully falls back to `"Nativ"` DSP!).
    - When switching `idx` live between NN models (or `Nativ <-> NN`), reset GRU hidden states `h1, h2` cleanly (or crossfade 1 hop — no clicks, `0` allocs, identical `1024`-sample latency so NO `pl_poly_swap` rebuild needed when switching `Nativ <-> Model A <-> Model B`!).
- In `pl_poly_engine.{h,c}` & `pl_poly_swap.{h,c}`:
  - Update `beatboxBypass` from boolean `0/1` to `int mode` (`0 = Aus`, `1 = Nativ`, `2..M = NN models`).
  - Structural rebuild via `pl_poly_swap` ONLY when crossing `(oldMode == 0) != (newMode == 0)` (because latency changes `0 <-> +1024` only when turning `Aus <-> An`!).
  - Switching between `1 (Nativ)` and `2..M (NN models)` updates `pl_beatbox_sep_set_mode()` live on the active engine with **zero** latency jump and **zero** swap rebuild!

---

## Deliverable H.4 — Parameters, Legacy DAW Migration, UI Dropdowns & Tests

**Files:**
- `src/core/pl_params.h`, `src/core/pl_params.c`
- `src/core/pl_instance.c`
- `src/PluginProcessor.cpp`
- `src/gui/PluginEditor.h`, `src/gui/PluginEditor.cpp`
- `tests/baseline/params_golden.txt`, `tests/params_test.c`, `tests/CMakeLists.txt`
- `tests/formant_nn_test.c`, `tests/beatbox_sep_test.c`, `tests/state_host_test.c` (or `tests/package_h_test.c`)
- `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`

### 1. Parameter Definitions (`src/core/pl_params.{h,c}`)
- **`PL_PARAM_FORMANT_MODE` (existing index `25`, ID `"formantMode"`):**
  - Choices (`3`): **`0 = "Aus"`**, **`1 = "Bewahren"`**, **`2 = "Entfernen"`** (range `0.0 .. 2.0`, default `0.0`).
  - Remove legacy choice `3` (`"bewahren (NN)"`).
  - Also clean up `SPARTA_PITCH_SHIFT_FORMANT_PRESERVE_NN` references cleanly across `src/` and `tests/` (note: keep `SPARTA_PITCH_SHIFT_FORMANT_PRESERVE` = `1`, `REMOVE` = `2`; if any internal test helper passes `3`, update it cleanly to `formantMode = 1` + `formantModel = 1`!).
- **`PL_PARAM_BEATBOX_BYPASS` (existing index `33`, ID `"beatboxBypass"`):**
  - Choices built dynamically at compile time from `PL_BBNN_MODELS` (when `PL_ENABLE_FORMANT_NN == 1`):
    - `0 = "Aus"`
    - `1 = "Nativ"`
    - `2..1+M` = compiled Beatbox NN model names (e.g., `2 = "Nicolas"` when `models/beatbox/Nicolas.json` is exported!).
  - **IMPORTANT for `NN=0` vs `NN=1` parameter contract (`params_golden.txt` & `vst3_param_probe`):**
    - Carefully check how `params_golden.txt` and `params_descriptor` behave in BOTH `make test` (`NN=0`) and `make testnn` (`NN=1`)!
    - Cleanest solution (zero golden-file divergence between `NN=0` and `NN=1`!):
      - Either keep the compiled model name list ALWAYS generated in `pl_formant_weights.h` / `pl_beatbox_weights.h` (with `#if PL_ENABLE_FORMANT_NN` gating the heavy weight arrays only, OR keep `params_test` checking `>= 1` / `>= 2` choices while `params_golden.txt` matches `NN=0` AND `NN=1` identically by exposing the exact same choice list in both builds and falling back to `"Nativ"` if an NN model is chosen in an `NN=0` build — wait: that also guarantees DAW presets saved in `NN=1` load cleanly in `NN=0` without choice-index out-of-range!!).
      - **YES! Do THAT!** Expose the model names (`PL_FNN_MODEL_NAMES[]`, `PL_BBNN_MODEL_NAMES[]`) in BOTH `NN=0` and `NN=1` builds (tiny `< 100` bytes of strings!), gate ONLY the float weight arrays behind `#if PL_ENABLE_FORMANT_NN`, and if an NN choice is selected in an `NN=0` build, fall back silently to `"Nativ"`! That way:
        - `params_golden.txt` is **100 % identical** in `make test` (`NN=0`) and `make testnn` (`NN=1`)!
        - `vst3_param_probe` (`36` total / `0` MIDI CC) is **100 % identical** in both builds!
        - Saved DAW presets are **100 % portable** between `NN=0` and `NN=1`!
- **`PL_PARAM_FORMANT_MODEL` (NEW index `34`, `PL_PARAM_COUNT = 35`, ID `"formantModel"`):**
  - Label: `"Formant Model"`, Type: `PL_PARAM_CHOICE`, Default: **`0 = "Nativ"`**, Automatable: `0`.
  - Choices: `0 = "Nativ"`, `1..N` = compiled Formant NN model names (currently `1 = "Default"` from `models/formant/Default.json`).
  - Group: `"Formant"`, Target: `PL_TARGET_POLY_ENGINE`.

### 2. Legacy DAW State Migration (`src/PluginProcessor.cpp::setStateInformation`)
- Before calling `parameters.replaceState(tree)`:
  - Inspect XML/ValueTree parameter `"formantMode"`: if its stored value rounds to `3` (legacy `"bewahren (NN)"`):
    - Rewrite `"formantMode"` to `1` (`"Bewahren"`), AND
    - If `"formantModel"` is absent or `0`, set `"formantModel"` to `1` (first NN model `"Default"`).
  - Write a dedicated test in `state_host_test` (or `package_h_test.c`) verifying that a legacy state with `formantMode = 3` restores as `formantMode = 1` + `formantModel = 1`!

### 3. UI (`src/gui/PluginEditor.{h,cpp}`)
- **`formantModeBox`:** now shows `Aus / Bewahren / Entfernen`.
- **NEW `formantModelBox`** (`ComboBox`, bound via APVTS to `"formantModel"`, label `"Formant Model"`): shows `Nativ` + all compiled Formant NN models (`Default`, ...). Enable/highlight when `formantMode == Bewahren` (dim when `Aus` or `Entfernen`, keeping `ui_param_coverage` passing!).
- **`beatboxBypassBox`** (`ComboBox`, bound via APVTS to `"beatboxBypass"`, label `"Beatbox Bypass"`): shows `Aus / Nativ / Nicolas / ...` (all compiled Beatbox NN models directly in one clean dropdown!).

---

## Tests & Verification Gate

### New & Updated Tests
1. **Multi-model & registry unit tests (`tests/package_h_test.c` registered in `tests/CMakeLists.txt` with label `core`, PLUS update `formant_nn_test.c`, `beatbox_sep_test.c`, `staccato_dynamics_test.c`, `package_c_test.c`, `package_d_test.c`, `package_f_test.c` wherever old `formantMode == 3` was used!):**
   - **H1 — Formant Model Registry:** `pl_formant_nn_model_count() >= 1`, valid name `"Default"`, switching `Nativ (0) <-> Default (1)` click-free, finite, `rt_viol == 0`.
   - **H2 — Beatbox Model Registry:** `pl_beatbox_sep_model_count() >= 1`, valid name `"Nicolas"`, switching `Aus (0) <-> Nativ (1) <-> Nicolas (2)` click-free, exact latency (`0` for `Aus`, `+1024` for both `Nativ` and `Nicolas`), zero swap rebuild between `Nativ <-> Nicolas`, `rt_viol == 0`.
   - **H3 — Legacy `formantMode == 3` Migration:** Verify legacy XML/state `formantMode = 3` cleanly maps to `formantMode = 1` + `formantModel = 1`.
   - **H4 — CLI Smoke Tests (Python):** Run `pitchlab-export-weights` and `pitchlab-export-beatbox` against `models/` confirming clean deterministic regeneration, plus 2-epoch dry/smoke runs of `pitchlab-train-formant-dir` and `pitchlab-train-beatbox` (both WITHOUT `--log-file` → stdout, and WITH `--log-file tmp/smoke.log` → flushed file) without touching committed models!
2. **Full existing verification gate:**
   - Targeted `ctest` (ALL PASS): `package_h`, `beatbox_sep`, `formant_nn` (`NN=1`), `multires`, `package_f`, `package_e`, `package_d`, `package_c`, `staccato_dynamics`, `midi_expressivity`, `wsola`, `phase_coherence`, `formant`, `ab_null`, `offline_render`, `instance_render`, `params_descriptor`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `state_host`, `vst3_param_probe` (`36` total / `0` MIDI CC).
   - Full `make test` (`NN=0`) and `make testnn` (`NN=1`) — only the 3 pre-existing failures (`psync_mod`, `psola_shift`, `psola_mix`) permitted.
   - `make` (`NN=0`) and `make buildnn` (`NN=1`) — VST3, LV2, Standalone build cleanly.
   - Core-only (`-DPL_WITH_JUCE=OFF`) + ASan/UBSan (`package_h`, `beatbox_sep`, `staccato_dynamics`).
   - Update `tests/baseline/params_golden.txt` (explicitly report the exact 3 changed/added lines!), `tests/params_test.c`, `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `docs/STATUS.md`, `docs/DSP_AUDIT_2026-11-26.md`.
   - Clean local commits on `feat/package-h-model-registry` (include `models/formant/Default.json`, `models/beatbox/Nicolas.json`, `models/README.md`; NEVER commit `tmp/*`, `build*/*`, `build-dg/*`, or `datasets/*`; NO `git push`).
