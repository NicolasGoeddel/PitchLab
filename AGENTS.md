# AGENTS.md — PitchLab

## Project
DPF-based real-time pitch-shifting and vocal harmonizing plugin (CLAP/LV2/VST3/Standalone) with a Dear ImGui interface. The core DSP engine is pure C11 with zero host dependencies.

## Task Clarification (Mandatory)
- Answer **questions** with answers only. Do not implement, create sub-tasks, or call file-modifying tools.
- Implementation (code, tests, documentation edits, commits, refactorings, sub-tasks) starts **only** after explicit user approval.
- Before starting any implementation, **ask** whether to begin—even when the next step seems obvious.
- Proposals are welcome and encouraged (recommendation, alternatives, effort, risk). Executing without approval is not.
- For ambiguous requests, ask first, then act.
- A "yes" / "go ahead" / "continue" applies **only** to the stated scope, not to follow-up packages.

## Execution Rules
- **STRICTLY NO SUBAGENTS:** Do NOT use `invoke_subagent` or spawn any background subagents (`research`, `self`, etc.).
- Execute all file reads, code searches, planning, and edits directly in the main context thread.
- Only spawn a subagent if the user explicitly types the word "subagent" in their prompt.

### Scope Discipline & Asking First
- **Scope is scope.** A request for two named fixes delivers exactly those two—no extra mechanisms, no drive-by "improvements," and no second workstreams, even if they appear technically tempting.
- **Anything outside scope gets asked, not done.** A constraint not in the task warrants a question, not a silent expansion.
- **Behavior-changing constants are design changes.** Time constants, pre-roll times, crossfade lengths, and thresholds change audible behavior and must be approved before editing.
- **Measure first, change second.** Every behavioral change needs evidence collected **before** the edit. Changing behavior without prior measurement is a bug even if it happens to work afterward.
- **State side effects before building.** Latency, CPU cost, startup behavior, and sonic trade-offs belong in the proposal, not in the post-mortem.
- **A fix that introduces a new problem is not a fix.** A workaround for a click that adds audible delay is a trade-off—weigh it beforehand.

## Sub-Tasks & Reporting
- A sub-task runs in its own context; the orchestrator only sees its final report, not the dialog with the user.
- Every sub-task report must explicitly record:
  - which decisions and approvals the user gave during that dialog,
  - which reference/golden files changed, with rationale and delta,
  - which commitments were deferred (e.g. "will be completed in WP-X"),
  - which items remain open.
- Never assume missing details mean "not done"—inspect the code/working tree and ask the user before reverting anything.

## Communication
- Lead with impact: first state what changes when listening, operating, or measuring, then the mechanism. File, function, and field names are evidence, not explanations.
- Explain technical jargon in a short clause or everyday analogy on first use (e.g. seqlock, in-place, deterministic, golden/reference file).
- Provide context and the mental model before quoting numbers, thresholds, or specialized DSP terms.
- Keep answers concise: lead with at most five core sentences, followed by at most five bullets; provide detail on request.
- Offer recommendations (preferred option, 1–2 alternatives, S/M/L effort, risk) rather than exhaustive inventories when a single decision is needed.
- End substantive answers with a short "What does this mean for you?" summary (1–3 lines).
- Ask clarifying questions in plain language, not code dumps.

## Build & Tests
Prerequisites: CMake >= 3.22, C11/C++17 compiler, and submodules `third_party/DPF` and `third_party/imgui` (`git submodule update --init --recursive`). Detailed options and sanitizer commands live in [`docs/BUILDING.md`](docs/BUILDING.md).

- Release:      `make` (builds CLAP, LV2, VST3, and Standalone in `build-dpf/`)
- Debug:        `make debug` (separate directory `build-dpf-debug/`)
- Tests:        `make test` (configures `-DPL_BUILD_TESTS=ON`, runs `ctest -L core` in `build-core/`; `NN=0` disables neural formant mapping, default is `NN=1`)
  - `engine_stability` is **not** in `make test` (label `slow`, behind `PL_ENABLE_ENGINE_STABILITY_TEST=OFF`); it runs only once at the end of `scripts/ci.sh` (step 4).
- DPF tests:    `make test-dpf` (`dpf_adapter`, `dpf_presets`, `dpf_viz` under ASan/UBSan)
- Install:      `make install` / `make uninstall`
- Pure core:    `cmake -S . -B build-core -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON && cmake --build build-core --parallel`
- CI script:    `./scripts/ci.sh [--fast] [--no-sanitizers] [--jobs N]`

### Key CMake Options
- `PL_WITH_DPF` (default `ON`): builds the DPF adapter (`hosts/dpf`) and Dear ImGui UI.
- `PL_DPF_FORMATS` (default `clap;lv2;vst3;jack`): plugin targets (`jack` = Standalone).
- `DPF_PATH` / `IMGUI_PATH`: override submodule paths.
- `PL_ENABLE_FORMANT_NN` (default `OFF`; `make` sets `NN=1`): enables neural formant mapping.
- `PL_ENABLE_COVERAGE` (default `OFF`): instruments core C11 targets with `--coverage -g` for `gcov`/`gcovr` reports (run with `-DCMAKE_BUILD_TYPE=Release -DPL_RT_CHECK=OFF`).

## Temporary & Local-Only Files
- Measurement programs, prototypes, one-off scripts, intermediate outputs, and scratch binaries go in `tmp/` at the repo root (gitignored except `tmp/.gitkeep`). Do not use `/tmp`.
- Internal planning notes and audit reports belong in local-only **`plans/`** and **`audit/`** folders (both gitignored). Never commit plans or completed audit reports.

## Layering Rules
- `src/core`, `src/dsp`, `src/analysis`, `src/midi`: **pure C11 only**. No includes from DPF, Dear ImGui, or host SDKs. No C++ features, exceptions, or RTTI.
- Public symbols use the `pl_` prefix; new files use `pl_<module>.{c,h}`.
- Host-specific code lives exclusively under `hosts/dpf`.
- New parameters are added first in the descriptor (`src/core/pl_params.c`), then UI and documentation are derived from it.

## Realtime Rules (Audio Thread)
- No allocation, no `free`, no locks, no logging, no file I/O, no string lookup (and no `getRawParameterValue` per block).
- Pre-allocate all buffers in `prepare()` / `service()`.
- Read parameters in the audio thread exclusively from the per-block snapshot.
- Reconfiguration (FFT, oversampling, channels, routing) is request-only and executes on the message thread.
- Compute and report latency from a single source of truth.
- Guard against denormals and NaNs; disallow unbounded/infinite state.

## Testing Rules (Mandatory)
- Every new C file gets a test target in `tests/CMakeLists.txt` and a `ctest` entry.
- `engine_stability` runs only at the end of `scripts/ci.sh` (label `slow`), never in `make test` / `ctest -L core`; do not alter the T2 threshold.
- Every new parameter requires: descriptor entry, UI binding, `docs/PARAMETERS.md` (`scripts/gen_parameters_doc.py`), and `docs/CONTROLS.md` (`scripts/gen_controls_doc.py`).
- Every routing change must update `docs/SIGNAL_PATHS.md`.
- Golden/reference tests: bit-identity is a means to an end, not a goal in itself. Intentional DSP changes may regenerate golden/reference files provided the delta is justified (inaudible or intentionally better) and **the user is explicitly informed before commit** which reference files change.
- T2 (14–16 kHz, 1.2554 dB) is an accepted limitation: do **not** adjust the threshold.
- GitHub CI (`.github/workflows/ci.yml`): runs Core C11, DPF Build & Tests, Code Coverage (`-DPL_ENABLE_COVERAGE=ON`), and PR diff-formatting on Node 24 actions (`actions/checkout@v7`, `actions/upload-artifact@v7`).
- Cross-platform float tolerances: `router` and `instance_render` check same-machine determinism and cross-libm tolerances by default; set `PL_STRICT_BIT_HASH=1` locally for strict GCC-16 bit-hash identity.
- Formatting: follow `.clang-format` (and `.clang-format-ignore`) for newly added/changed lines in `src/`, `hosts/dpf/`, and `tests/`. Do not reformat `third_party/` or generated weight headers.

## Documentation Rules
- `VERSION` (repo root): single source of truth for the SemVer version (`MAJOR.MINOR.PATCH`, each `0..255` for DPF `d_version()`). Update via `python3 scripts/bump_version.py <X.Y.Z>`.
- `CHANGELOG.md` & `docs/RELEASE_TEMPLATE.md`: user-facing English release history and release-notes template (generated from `git log <last-tag>..HEAD`).
- `OPEN_TOPICS.md` (repo root, **German** internal log): central handoff and open-topics list for new chats. Read it alongside `AGENTS.md` at the start of every new feature/work package chat; update it after merging a feature to `main`.
- `STATUS.md` (repo root, **German** internal log): chronological milestone/progress history.
- `docs/PARAMETERS.md`: generated parameter contract table (`scripts/gen_parameters_doc.py --check`).
- `docs/CONTROLS.md`: generated English UI controls guide (`scripts/gen_controls_doc.py --check`).
- `docs/SIGNAL_PATHS.md`: routing and mode architecture diagrams.
- `ROADMAP.md`: maintain status markers (`✅️` done, `🚧` in progress, `⬜` planned) in both the status table and section heading.
- Never duplicate latency values; the reported latency is the single reference.
- Keep `plans/` and `audit/` strictly local (gitignored).

## GitHub & Release Rules
- `main` history is public: **never** rewrite history or force-push `main`.
- Prefer feature branches and Pull Requests for larger changes so `.github/workflows/ci.yml` (including PR diff format checking) runs before merging.
- Releases use `python3 scripts/bump_version.py <X.Y.Z>`, `CHANGELOG.md`, `docs/RELEASE_TEMPLATE.md`, annotated tags (`vX.Y.Z`), and `gh release create` — only after explicit user approval.

## Forbidden
- No `add_subdirectory` in the SPARTA root; do not modify external SDK directories.
- No host, DPF, or ImGui dependencies in core modules.
- No threshold tuning to make failing tests pass.
- No changes to parameter IDs or choice indices without migration.
- No commits of `build*/`, binaries, `dist/`, `plans/`, `audit/`, or editor temp files.
- No `git push`, force-push, history rewrite on `main`, or release without explicit user approval.
