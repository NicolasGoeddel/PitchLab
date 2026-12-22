# PitchLab

[![CI](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml/badge.svg)](https://github.com/NicolasGoeddel/PitchLab/actions/workflows/ci.yml)
[![Release](https://img.shields.io/github/v/release/NicolasGoeddel/PitchLab)](https://github.com/NicolasGoeddel/PitchLab/releases)
[![License: AGPLv3](https://img.shields.io/badge/License-AGPLv3-blue.svg)](LICENSE)
[![Formats](https://img.shields.io/badge/Formats-CLAP%20%7C%20LV2%20%7C%20VST3%20%7C%20Standalone-informational)](#quick-build--install)

Real-time pitch-shifting, vocal harmonizing, and audio-to-MIDI audio plugin (**CLAP**, **LV2**, **VST3**, and **Standalone**).  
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

## Quick Build & Install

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
