# PitchLab

[![CI](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml/badge.svg)](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/NicolasGoeddel/PitchLab)](https://github.com/NicolasGoeddel/PitchLab/releases)
[![License: AGPLv3](https://img.shields.io/badge/License-AGPLv3-blue.svg)](LICENSE)
[![Formats](https://img.shields.io/badge/Formats-AU%20%7C%20CLAP%20%7C%20LV2%20%7C%20VST3%20%7C%20Standalone-informational)](#download--install)

Real-time pitch-shifting, vocal harmonizing, and audio-to-MIDI audio plugin (**AU**, **CLAP**, **LV2**, **VST3**, and **Standalone**) for **Linux** (x86_64 & ARM64 / Raspberry Pi), **Windows** (x86_64), and **macOS** (Universal: Apple Silicon & Intel).  
Built around a host-neutral, real-time-safe **pure C11** DSP core with a lightweight **DPF + Dear ImGui** interface.

**Version:** see [`VERSION`](VERSION) & [`CHANGELOG.md`](CHANGELOG.md)

![PitchLab overview interface](docs/images/overview.png)

## Features

- **5 Pitch Engines:** Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA, and Multi-Res FFT.
- **7 Pitch Modes:** Free, Sidechain (`Input 2`), MIDI Mono, MIDI Poly, Scale, MIDI Chord, and Fixed Stack.
- **Up to 16 Voices:** Polyphonic harmonizer and unison/choir voice pool with stereo pitch spread and gain management (`1/N`, `1/sqrt(N)`, `Auto AGC`).
- **Formant Preservation:** Cepstrum-LPC, Classic LPC, and optional Neural Net formant mapping (with shift, depth, and optional lookahead).
- **Voice Character & Humanizer:** Per-voice micro-timing, organic drift, onset scoop, breath/air, chest grit, and vocal fry controls.
- **Beatbox Bypass:** Automatically routes percussive/beatbox transients around the pitch engine to preserve punch.
- **Audio Freeze:** Hold-to-sample live capture loop with seamless crossfaded looping and MIDI note ADSR playback.
- **Audio-to-MIDI Out:** Latency-compensated pitch tracking outputting MIDI notes, velocity, and 14-bit pitch bend.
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

Click any example below to expand and play it directly in your browser. All demos were recorded live with a single dry vocal track processed by PitchLab.

### 1. Amazing Grace — Live MIDI Chord Harmonizer

Basic chords played live on a MIDI keyboard in **MIDI Chord** mode while singing the melody.

<details>
<summary><strong>a) Original (100 % Dry)</strong> — unprocessed lead vocal</summary>

https://github.com/user-attachments/assets/cd23a200-a9ca-48a1-bc57-8662003fd43a

</details>

<details>
<summary><strong>b) 3 Tenors</strong> — <code>3 Tenors</code> harmony preset, MIDI Chord mode (100 % Wet)</summary>

https://github.com/user-attachments/assets/f9f1dabb-99dc-4ad3-9c9c-d22cc0aef4b8

</details>

<details>
<summary><strong>c) Big Choir</strong> — <code>Big Choir</code> harmony preset, MIDI Chord mode (100 % Wet)</summary>

https://github.com/user-attachments/assets/2d8591d1-9b66-40c3-85f5-2f4a9cbb0e7a

</details>

<details>
<summary><strong>d) Big Choir (50 % Dry/Wet)</strong> — <code>Big Choir</code> blended with the dry lead vocal</summary>

https://github.com/user-attachments/assets/c600d513-05b6-43f3-b53d-d683f95765d9

</details>

### 2. Ode to Joy — Polyphonic MIDI Choir

Single dry vocal driven by a polyphonic MIDI arrangement in **MIDI Poly** mode with the `Warm Choir` humanize preset (MIDI arrangement from [Mutopia Project #528](https://www.mutopiaproject.org/cgibin/piece-info.cgi?id=528)).

<details>
<summary><strong>a) Original (100 % Dry)</strong> — unprocessed lead vocal</summary>

https://github.com/user-attachments/assets/0d313383-86d2-474a-bd54-541a19375b7a

</details>

<details>
<summary><strong>b) WSOLA Engine</strong> — MIDI Poly + <code>Warm Choir</code> humanize preset (100 % Wet)</summary>

https://github.com/user-attachments/assets/1e8f4281-15c5-4e28-ad90-5c10565a9f61

</details>

<details>
<summary><strong>c) Phase Vocoder Engine</strong> — same MIDI Poly + <code>Warm Choir</code> setup with Phase Vocoder (100 % Wet)</summary>

https://github.com/user-attachments/assets/f977be1f-84b3-4f4c-a911-20f6c5420393

</details>

<details>
<summary><strong>d) WSOLA Engine (55 % Dry/Wet)</strong> — <code>WSOLA</code> + <code>Warm Choir</code> blended with the dry lead vocal</summary>

https://github.com/user-attachments/assets/1d5df8d6-29bf-40db-bf7b-2ec2c8e316fb

</details>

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

## Documentation

- [Interface & Visualizers](docs/INTERFACE.md) — header telemetry, 7-stage signal chain, and the 4 real-time views.
- [UI Controls Guide](docs/CONTROLS.md) — deck tabs, quick-bar controls, and plain-English descriptions.
- [Parameter Reference](docs/PARAMETERS.md) — generated contract table of all 103 host parameters.
- [Building & Testing](docs/BUILDING.md) — CMake options, test suites, sanitizers, CI, and host notes.
- [Signal Paths](docs/SIGNAL_PATHS.md) — routing and mode architecture diagrams.
- [Third-Party Components](THIRD_PARTY.md) — vendored and submodule dependencies and licenses.
- [Changelog](CHANGELOG.md) — release history and notable changes.

## License

PitchLab is licensed under **AGPLv3** (see [`LICENSE`](LICENSE)).  
All bundled and submodule dependencies (ISC, MIT, BSD-3-Clause, WOL) are compatible with AGPLv3; see [`THIRD_PARTY.md`](THIRD_PARTY.md) for the full inventory. When distributing binaries, you must make the corresponding source code available.
