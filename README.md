# PitchLab

[![CI](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml)
[![Plugin Validation](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/plugin-validation.yml/badge.svg?branch=main)](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/plugin-validation.yml)
[![C11 Coverage](https://img.shields.io/endpoint?url=https://raw.githubusercontent.com/NicolasGoeddel/PitchLab/badges/coverage.json)](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/NicolasGoeddel/PitchLab)](https://github.com/NicolasGoeddel/PitchLab/releases)
[![License: AGPLv3](https://img.shields.io/badge/License-AGPLv3-blue.svg)](LICENSE)
[![Formats](https://img.shields.io/badge/Formats-AU%20%7C%20CLAP%20%7C%20LV2%20%7C%20VST3%20%7C%20Standalone-informational)](#download--install)
[![VST3](https://img.shields.io/badge/VST3-pluginval%20%E2%89%A55-brightgreen)](#validation--quality)
[![CLAP](https://img.shields.io/badge/CLAP-clap--validator-brightgreen)](#validation--quality)
[![AU](https://img.shields.io/badge/AU-auval%20--strict-brightgreen)](#validation--quality)

Real-time pitch-shifting, vocal harmonizing, and audio-to-MIDI audio plugin (**AU**, **CLAP**, **LV2**, **VST3**, and **Standalone**) for **Linux** (x86_64 & ARM64 / Raspberry Pi), **Windows** (x86_64), and **macOS** (Universal: Apple Silicon & Intel).  
Built around a host-neutral, real-time-safe **pure C11** DSP core with a lightweight **DPF + Dear ImGui** interface.

**Version:** see [`VERSION`](VERSION) & [`CHANGELOG.md`](CHANGELOG.md)

![PitchLab overview interface](docs/images/overview.png)

## Features

- **5 Pitch Engines:** Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA, and Multi-Res FFT.
- **7 Pitch Modes:** Free, Sidechain (dedicated Sidechain Aux-Bus across AU/CLAP/VST3/LV2), MIDI Mono, MIDI Poly, Scale, MIDI Chord, and Fixed Stack.
- **Up to 16 Voices:** Polyphonic harmonizer and unison/choir voice pool with stereo pitch spread and gain management (`1/N`, `1/sqrt(N)`, `Auto AGC`).
- **Formant Preservation:** Cepstrum-LPC, Classic LPC, and optional Neural Net formant mapping (with shift, depth, and optional lookahead).
- **Voice Character & Humanizer:** Per-voice micro-timing, organic drift, onset scoop, breath/air, chest grit, and vocal fry controls.
- **Beatbox Bypass:** Automatically routes percussive/beatbox transients around the pitch engine to preserve punch.
- **Audio Freeze:** Hold-to-sample live capture loop with seamless crossfaded looping and MIDI note ADSR playback.
- **Audio-to-MIDI, MPE & CLAP Note Expression Out:** Latency-compensated pitch tracking outputting mono MIDI, multi-voice polyphonic MIDI (16 voices), MPE (15 voices), or native 16-voice CLAP Note Expressions (tuning, pressure, brightness).
- **Real-Time Visualizers:** Live pitch contour, spectrum, waterfall, X-ray, and voice-stage views.
- **Host-Neutral RT-Safe Core:** Pure C11 engine (`src/core`, `src/dsp`, `src/analysis`, `src/midi`) with zero audio-thread allocations, locks, or host dependencies.

![PitchLab Harmony deck](docs/images/harmony.png)

## Use Cases

- **Live Vocal Harmonizer:** Lock harmonies to a key and scale (`Scale` mode) or dial in instant backing intervals (`Fixed Stack`) with natural humanization.
- **Bass-to-Vocal Sidechain:** Route a bass or melodic instrument into `Input 2` (`Sidechain` mode) to dynamically steer the pitch of your voice on `Input 1`—no MIDI keyboard required.
- **Polyphonic MIDI Choir:** Play chords on a MIDI controller (`MIDI Poly` or `MIDI Chord` mode) to turn a single vocal line into an expressive multi-voice choir.
- **Frozen Vocal Pads:** Hold the `Freeze` button to capture a sustained vocal vowel and play it back as a lush, crossfaded polyphonic pad.
- **Audio-to-MIDI Tracking:** Drive external synthesizers from vocals, bass, or monophonic instruments using the latency-compensated MIDI output.

## Audio Examples

**[▶ Open Interactive A/B Audio Demo Player](https://nicolasgoeddel.github.io/PitchLab/)** — plays with sound on from the first click and lets you switch seamlessly mid-phrase between dry vocals, choir presets, and pitch engines.

| Demo | Variants (Synchronized A/B Comparison) |
|---|---|
| **1. Amazing Grace** *(Live MIDI Chord Harmonizer)* | `Original (100 % Dry)` · `3 Tenors` · `Big Choir` · `Big Choir (50 % Dry/Wet)` |
| **2. Ode to Joy** *(MIDI Poly + `Warm Choir` Humanize)* | `Original (100 % Dry)` · `WSOLA` · `Phase Vocoder` · `WSOLA (55 % Dry/Wet)` *(MIDI: [Mutopia Project #528](https://www.mutopiaproject.org/cgibin/piece-info.cgi?id=528))* |

## Download & Install

Pre-built binaries are available on the [**GitHub Releases**](https://github.com/NicolasGoeddel/PitchLab/releases) page (with `SHA256SUMS.txt` checksums). Choose the archive for your operating system:

| Platform | Archive | Included Formats |
|---|---|---|
| **Windows (64-bit)** | `PitchLab-<ver>-windows-x86_64.zip` | VST3, CLAP, Standalone (`PitchLab.exe`) |
| **macOS (Apple Silicon & Intel)** | `PitchLab-<ver>-macos-universal.zip` | AU (Logic Pro), VST3, CLAP, LV2, Standalone |
| **Linux (PC / x86_64)** | `PitchLab-<ver>-linux-x86_64.tar.gz` | VST3, CLAP, LV2, Standalone |
| **Linux (Raspberry Pi / ARM64)** | `PitchLab-<ver>-linux-arm64.tar.gz` | VST3, CLAP, LV2, Standalone |

### Windows (Windows 10 / 11, 64-bit)

1. Download `PitchLab-<ver>-windows-x86_64.zip` and extract it (Right-click → **Extract All…**).
2. **Automatic install:** Right-click inside the extracted folder → **Open in Terminal** (or PowerShell) and run:
   ```powershell
   PowerShell -ExecutionPolicy Bypass -File .\install.ps1
   ```
   This copies `PitchLab.vst3` to `C:\Program Files\Common Files\VST3` and `PitchLab.clap` to `C:\Program Files\Common Files\CLAP` (if run without administrator rights, it automatically falls back to your per-user folder under `%LOCALAPPDATA%\Programs\Common\`).
3. **Or manual install:** Copy the `PitchLab.vst3` folder into `C:\Program Files\Common Files\VST3\` and `PitchLab.clap` into `C:\Program Files\Common Files\CLAP\`.
4. **Standalone:** Double-click `PitchLab.exe` directly from the extracted folder (no installation or extra DLLs required).
5. Restart your DAW or run a plugin rescan.

### macOS (Apple Silicon M1–M4 & Intel — Universal)

1. Download `PitchLab-<ver>-macos-universal.zip` and double-click it to unzip.
2. **Copy the plugins** into your user plug-ins folder.  
   - **Via Finder:** Press `Cmd + Shift + G`, enter `~/Library/Audio/Plug-Ins`, and drag each bundle into its matching subfolder (create the folder if it does not exist):
     - `PitchLab.component` → `~/Library/Audio/Plug-Ins/Components/` *(for Logic Pro & GarageBand)*
     - `PitchLab.vst3` → `~/Library/Audio/Plug-Ins/VST3/`
     - `PitchLab.clap` → `~/Library/Audio/Plug-Ins/CLAP/`
     - `PitchLab.lv2` → `~/Library/Audio/Plug-Ins/LV2/`
     - `PitchLab` (Standalone) → `/Applications/` *(optional)*
   - **Or via Terminal** (from inside the unzipped folder):
     ```sh
     mkdir -p ~/Library/Audio/Plug-Ins/{Components,VST3,CLAP,LV2}
     cp -R PitchLab.component ~/Library/Audio/Plug-Ins/Components/
     cp -R PitchLab.vst3      ~/Library/Audio/Plug-Ins/VST3/
     cp -R PitchLab.clap      ~/Library/Audio/Plug-Ins/CLAP/
     cp -R PitchLab.lv2       ~/Library/Audio/Plug-Ins/LV2/
     ```
3. **Important — Allowing unsigned open-source plugins (macOS Gatekeeper):**  
   PitchLab is free open-source software and is ad-hoc signed rather than Apple-notarized. When you download a `.zip` from a browser, macOS attaches a quarantine flag and may show *"PitchLab cannot be opened because the developer cannot be verified"* or *"is damaged"*.  
   To allow it once, open **Terminal** and run:
   ```sh
   xattr -cr ~/Library/Audio/Plug-Ins/Components/PitchLab.component \
             ~/Library/Audio/Plug-Ins/VST3/PitchLab.vst3 \
             ~/Library/Audio/Plug-Ins/CLAP/PitchLab.clap \
             ~/Library/Audio/Plug-Ins/LV2/PitchLab.lv2
   ```
   *(If you also copied the Standalone app to `/Applications`, run `xattr -cr /Applications/PitchLab` or right-click → **Open** in Finder. If macOS still asks, open **System Settings → Privacy & Security** and click **Open Anyway**.)*
4. Restart your DAW (for Logic Pro, restart Logic or log out and back in if the Audio Unit does not appear immediately).

### Linux (x86_64 & ARM64 / Raspberry Pi)

1. Download `PitchLab-<ver>-linux-x86_64.tar.gz` (PC) or `PitchLab-<ver>-linux-arm64.tar.gz` (Raspberry Pi / ARM64).
2. Extract and run the included installer script:
   ```sh
   tar -xzf PitchLab-*.tar.gz
   cd PitchLab-*/
   ./install.sh
   ```
   This installs `PitchLab.clap` (`~/.clap`), `PitchLab.lv2` (`~/.lv2`), `PitchLab.vst3` (`~/.vst3`), and the standalone binary (`~/.local/bin/PitchLab`).
3. Rescan plugins in your DAW.

## Build from Source

Requirements: CMake >= 3.22, a C11/C++17 compiler, and Git.

```sh
git submodule update --init --recursive
make
make install
```

Build outputs are written to `build-dpf/bin/` (`PitchLab.clap`, `PitchLab.lv2`, `PitchLab.vst3`, and the `PitchLab` standalone executable).

## Validation & Quality

- **VST3 (Linux, Windows, macOS):** Validated via `Tracktion/pluginval` (strictness ≥ 5 in CI and release gates, including Steinberg's built-in VST3 validator; strictness 10 + headless Xvfb GUI tests locally).
- **CLAP (Linux x86_64/ARM64, Windows, macOS):** Validated via `free-audio/clap-validator` in CI and release gates, plus local multi-process fuzzing (`make validate-strict`).
- **Audio Unit (macOS):** Verified with Apple `auval -strict` (`aumf PitL Plab`) and `pluginval`.
- **Real-Time & Memory Safety:** Automated CI runs of **ASan/UBSan** and **TSan** (`PL_RACE_STRESS=1`) over the C11 core, link-time audio-thread allocation trapping (`PL_RT_CHECK`), and opt-in **Clang RTSan** (`make test-rtsan`).
- **DSP Regression Suite:** 116+ deterministic headless tests covering multi-sample-rate (44.1–192 kHz), variable block sizes (1–1024), dry/wet alignment, mono-sum coherence, NaN/Inf/subnormal hardening, and state/parameter contracts.

See [Building & Testing](docs/BUILDING.md) for local commands (`make test`, `make test-dpf`, `make test-rtsan`, `make validate`, `make validate-strict`).

## Documentation

- [Interface & Visualizers](docs/INTERFACE.md) — header telemetry, 7-stage signal chain, and the 4 real-time views.
- [UI Controls Guide](docs/CONTROLS.md) — deck tabs, quick-bar controls, and plain-English descriptions.
- [Parameter Reference](docs/PARAMETERS.md) — generated contract table of all 105 host parameters.
- [Building & Testing](docs/BUILDING.md) — CMake options, test suites, sanitizers, CI, and host notes.
- [Signal Paths](docs/SIGNAL_PATHS.md) — routing and mode architecture diagrams.
- [Third-Party Components](THIRD_PARTY.md) — vendored and submodule dependencies and licenses.
- [Changelog](CHANGELOG.md) — release history and notable changes.

## License

PitchLab is licensed under **AGPLv3** (see [`LICENSE`](LICENSE)).  
All bundled and submodule dependencies (ISC, MIT, BSD-3-Clause, WOL) are compatible with AGPLv3; see [`THIRD_PARTY.md`](THIRD_PARTY.md) for the full inventory. When distributing binaries, you must make the corresponding source code available.
