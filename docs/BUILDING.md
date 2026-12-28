# Building, Testing, and Host Notes

This guide covers all build options, test suites, sanitizer runs, CI scripts, and host compatibility notes for PitchLab.

## Prerequisites

- CMake >= 3.22
- C11 and C++17 compiler (GCC or Clang)
- Git (for submodules under `third_party/DPF` and `third_party/imgui`)
- No SAF, OpenBLAS, or LAPACKE is required—the FFT backend uses vendored KissFFT (`third_party/kissfft/`) via `src/dsp/pl_fft.c`.

Fetch submodules once after cloning:

```sh
git submodule update --init --recursive
```

## Makefile Shortcuts

The root [`Makefile`](../Makefile) wraps the common CMake workflows:

```sh
make                 # Release build (CLAP, LV2, VST3, Standalone) -> build-dpf/
make NN=0            # Release build without neural formant mapping
make UI=minimal      # Release build with the starter frontend (hosts/dpf/ui_minimal/)
make debug           # Debug build -> build-dpf-debug/
make test            # Build with PL_BUILD_TESTS=ON and run ctest -L core (build-core/)
make test NN=0       # Run core tests without neural formant mapping
make test-dpf        # Run dpf_adapter, dpf_presets, dpf_viz under ASan/UBSan
make test-rtsan      # Run core tests under Clang RealtimeSanitizer (RTSan)
make validate        # Validate CLAP (clap-validator) and VST3 (pluginval L5 headless)
make validate-strict # Strict validation: CLAP fuzz + VST3 L10 + VST3 L5 GUI (Xvfb)
make install         # Install CLAP/VST3/LV2/Standalone into $(DESTDIR)$(INSTALL_*)
make uninstall       # Remove installed artifacts
make clean           # Remove build-dpf*/ and build-core/ (leaves build-dg/ intact)
make help            # Print available targets
```

`make install` respects `HOME`/`PREFIX` and `DESTDIR` (e.g. `make install DESTDIR=$(mktemp -d)`).

At configure time, CMake automatically writes `build*/generated/pl_buildinfo.h` (untracked) containing the version, short Git commit hash, and dirty flag (no timestamp, keeping incremental rebuilds fast).

## CMake Build Options

| Option | Default | Effect |
|---|---|---|
| `PL_WITH_DPF` | `ON` | Builds the DPF host adapter under `hosts/dpf` (CLAP/LV2/VST3/Standalone + Dear ImGui). When `OFF`, only the pure C11 core (`pl_core`, `pl_dsp`, `pl_analysis`, `pl_midi`) and C tests build—no DPF, OpenGL, or ImGui required. |
| `PL_DPF_FORMATS` | `clap;lv2;vst3;jack` | Feeds `dpf_add_plugin(TARGETS ...)`. `jack` builds the Standalone binary. |
| `PL_DPF_UI` | `lab` | Selects the DPF UI frontend directory `hosts/dpf/ui_<name>/` (e.g. `lab`, `minimal`). |
| `DPF_PATH` | `third_party/DPF` | Override path to the DPF submodule. |
| `IMGUI_PATH` | `third_party/imgui` | Override path to the Dear ImGui submodule. |
| `PL_ENABLE_FORMANT_NN` | `OFF` | Enables neural formant mapping in the LPC path (`make` and `make test` set this via `NN=1` by default). |
| `PL_ENABLE_COVERAGE` | `OFF` | Instruments core C11 targets with `--coverage -g` for `gcov`/`gcovr` reports (use with `-DCMAKE_BUILD_TYPE=Release -DPL_RT_CHECK=OFF`). |
| `PL_ENABLE_RTSAN` | `OFF` | Enables Clang RealtimeSanitizer (`-fsanitize=realtime`) on annotated audio entry points (`PL_RT_NONBLOCKING`). Requires Clang >= 20 or AppleClang >= 17; forces `PL_RT_CHECK=OFF`. |
| `PL_ENABLE_ENGINE_STABILITY_TEST` | `OFF` | Enables the slow long-run stability test (`pl_engine_stability_test`, label `slow`). |

### Direct CMake Examples

```sh
# Pure C11 core without host adapter or GUI dependencies
cmake -S . -B build-core -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON
cmake --build build-core --parallel
ctest --test-dir build-core -L core --output-on-failure

# Build only CLAP and VST3
cmake -S . -B build -DPL_DPF_FORMATS="clap;vst3"
cmake --build build --parallel
```

## Test Suites & Labels

`ctest` entries are grouped by label (usable with both `PL_WITH_DPF=ON` and `OFF`):

| Label | Scope | Command |
|---|---|---|
| `core` | All standard tests (including doc/contract checks and visible SKIP placeholders for optional features). | `ctest --test-dir build-core -L core --output-on-failure` |
| `slow` | `engine_stability` (T1–T7 long-run harness). Excluded from `make test` and `ctest -L core`; runs only at the end of `scripts/ci.sh` (step 4). | `ctest --test-dir build-ci-slow -R engine_stability` |

Key structural checks included in `core`:
- `params_contract` — verifies `src/core/pl_params.c` against `tests/baseline/params_golden.txt`.
- `parameters_doc_up_to_date` — runs `scripts/gen_parameters_doc.py --check`.
- `controls_doc_up_to_date` — runs `scripts/gen_controls_doc.py --check`.
- `ui_param_coverage` — verifies all descriptor parameters match `docs/PARAMETERS.md` and are bound in `hosts/dpf`.
- `core_include_hygiene` — enforces that `src/core`, `src/dsp`, `src/analysis`, and `src/midi` remain pure C11 without host/DPF/ImGui includes.

To regenerate documentation screenshots after UI changes (requires `build-dpf/`, `xvfb-run`, and ImageMagick):

```sh
./tools/screenshots/generate.sh
```

> **Note on `engine_stability` (T2):** The 14–16 kHz noise-band test reports ~1.2554 dB against a 1.0 dB threshold. A deterministic 15 kHz sine measures 0.0000 dB. This is an accepted measurement-noise limitation; do **not** alter the threshold.

## CI Script (`scripts/ci.sh`)

[`scripts/ci.sh`](../scripts/ci.sh) is a POSIX `sh` script requiring no network access and using isolated `build-ci-*` directories:

```sh
./scripts/ci.sh                 # Steps 1–4 (core, full DPF, ASan/UBSan, TSan, engine_stability)
./scripts/ci.sh --fast          # Step 1 only: build-ci-core + ctest -L core
./scripts/ci.sh --no-sanitizers # Steps 1–2 and 4, skipping ASan/TSan
./scripts/ci.sh --jobs 8        # Set parallel build jobs
./scripts/ci.sh --help          # Show all options
```

- **Step 1 (`build-ci-core`):** Pure C11 core (`PL_WITH_DPF=OFF`), runs `ctest -L core`.
- **Step 2 (`build-ci-test`):** Full DPF adapter (`PL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON`), runs `ctest -L core`.
- **Step 3 (`build-ci-asan`, `build-ci-tsan`):** Kernel-only ASan/UBSan and TSan builds.
- **Step 4 (`build-ci-slow`):** Builds and runs only `pl_engine_stability_test` (`-DPL_ENABLE_ENGINE_STABILITY_TEST=ON`).

## Sanitizer Runs

You can build and run the C core tests under ASan/UBSan or TSan manually:

```sh
# ASan + UBSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DPL_BUILD_TESTS=ON -DPL_WITH_DPF=OFF \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target pl_lifecycle_test pl_poly_test pl_midi_test \
  pl_midi_in_test pl_detection_test pl_latency_test --parallel

# TSan
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DPL_BUILD_TESTS=ON -DPL_WITH_DPF=OFF \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan --target pl_lifecycle_test pl_poly_test \
  pl_midi_test pl_midi_in_test --parallel
```

Use `-DPL_RT_CHECK=OFF` when running `rt_guard` or `load_profile` under sanitizers (the default `ON` uses GNU `ld --wrap` on Linux/ELF to trap audio-thread allocations).

For real-time safety verification, `make test-rtsan` builds the full core test suite in `build-rtsan/` using Clang >= 20 (or AppleClang >= 17) with `-DPL_ENABLE_RTSAN=ON -DPL_RT_CHECK=OFF` and runs `ctest -L core` with RTSan active on `PL_RT_NONBLOCKING` audio entry points.

## Code Coverage & Formatting

- **Code Coverage (`gcov`/`gcovr`):** Configure a core build with `-DPL_ENABLE_COVERAGE=ON -DPL_RT_CHECK=OFF -DCMAKE_BUILD_TYPE=Release`, run `ctest -L core`, and summarize with `gcovr --root . build-cov --filter '^src/'`. GitHub Actions also runs this automatically on every push and pull request and uploads an HTML report artifact.
- **Formatting (`.clang-format`):** PitchLab ships a `.clang-format` configuration (excluding `third_party/` and generated weight headers via `.clang-format-ignore`). Pull requests check formatting on newly modified lines via `git clang-format --diff`.

## Host Compatibility Notes

### Plugin Validation (`clap-validator` & `pluginval`)

Run both CLAP and VST3 validators locally via [`scripts/validate_plugins.sh`](../scripts/validate_plugins.sh) (wrapped by `make validate` and `make validate-strict`):

```sh
# Standard: clap-validator + pluginval v2 VST3 strictness level 5 (headless)
make validate

# Strict: adds CLAP fuzzing, VST3 strictness level 10, and VST3 level 5 GUI tests (Xvfb :110+)
make validate-strict

# Download pinned pluginval v2.0.0-beta3 into tmp/tools/pluginval/ if not installed
./scripts/validate_plugins.sh --download-pluginval --build-dir build-dpf
```

Direct CLI invocations (v2 syntax):

```sh
# CLAP validation & fuzzing
clap-validator validate --only-failed build-dpf/bin/PitchLab.clap
clap-validator fuzz -j4 -d2m -l5 build-dpf/bin/PitchLab.clap

# VST3 validation (pluginval v2)
pluginval validate --strictness-level 5 --skip-gui-tests --timeout-ms 60000 build-dpf/bin/PitchLab.vst3
pluginval validate --strictness-level 10 --skip-gui-tests --timeout-ms 120000 build-dpf/bin/PitchLab.vst3
xvfb-run --server-num=110 --auto-servernum --server-args="-screen 0 1280x960x24" \
  pluginval validate --strictness-level 5 --timeout-ms 90000 build-dpf/bin/PitchLab.vst3
```

Note: `pluginval` does not include an LV2 loader; use `lv2lint` separately for LV2 bundles.

### Carla Routing (VST3 and LV2)

```sh
# VST3
carla-single vst3 build-dpf/bin/PitchLab.vst3

# LV2
LV2_PATH="$PWD/build-dpf/bin" carla-single lv2 "https://goeddel.net/plugins/pitchlab"
```

When using audio-to-MIDI output in Carla/Reaper/Bitwig:
1. Route your audio source to `Audio In` (and optionally a reference signal to `Input 2` for `Sidechain` mode).
2. Manually connect PitchLab's **MIDI Out** port in the host patchbay to your target instrument's MIDI In.
3. Match PitchLab's `Bend Range` to the receiving instrument.

### Plugin Naming & Identifiers

The plugin product name and identifiers live in:
- `PL_PLUGIN_NAME` in [`CMakeLists.txt`](../CMakeLists.txt)
- `DISTRHO_PLUGIN_NAME`, `DISTRHO_PLUGIN_BRAND`, `DISTRHO_PLUGIN_URI`, `DISTRHO_PLUGIN_BRAND_ID`, and `DISTRHO_PLUGIN_UNIQUE_ID` in [`hosts/dpf/DistrhoPluginInfo.h`](../hosts/dpf/DistrhoPluginInfo.h)

If you fork or rename the plugin, update the URI and unique IDs so hosts rescan it cleanly.
