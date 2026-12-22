# Changelog

All notable user-facing changes to PitchLab are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and PitchLab uses [Semantic Versioning](https://semver.org/spec/v2.0.0.html)
(stored centrally in [`VERSION`](VERSION)).

## [Unreleased]

## [1.0.0] - 2026-12-22

First public open-source release of PitchLab under **AGPLv3**.

### Added
- **Pure C11 Real-Time DSP Core (`src/`):** Host-neutral, allocation-free, lock-free pitch-shifting, harmonizing, pitch-detection, and audio-to-MIDI engine with zero external audio-framework dependencies.
- **DPF + Dear ImGui Plugin Interface (`hosts/dpf/`):** Single build targeting **CLAP**, **LV2**, **VST3**, and **Standalone** with an interactive 7-stage signal chain, always-visible Quick Bar, 8 contextual deck tabs, JSON preset management, and built-in help for all 103 parameters.
- **5 Pitch Engines:** Phase Vocoder (with phase-locking and transient sharpening), PSOLA, Pitch-Sync FFT, WSOLA, and Multi-Res FFT (adjustable low/high band split).
- **7 Pitch Modes:** `Free`, `Sidechain (Input 2)`, `MIDI Mono`, `MIDI Poly`, `Scale` (diatonic key/scale harmonizer), `MIDI Chord` (real-time chord detection with Chord Hold), and `Fixed Stack` (8 independent semitone offset slots).
- **Up to 16 Voices & Choir Voicings:** SATB, Big Choir, Gospel, Custom Choir (16 configurable voice roles), unison doubling, pitch-ordered stereo spread, Choir Bass/Air shelving EQ, and `1/N` / `1/sqrt(N)` / `Auto AGC` gain management.
- **Formant Preservation:** Classic LPC, Cepstrum LPC, and optional Neural Net formant mapping (`PL_ENABLE_FORMANT_NN`), with Formant Lock, Formant Depth, LPC Order, and optional centered lookahead.
- **Humanizer & Voice Character:** Per-voice micro-timing, organic pitch/formant drift, onset scoop, breath/air, chest grit, and vocal fry controls.
- **Beatbox Bypass:** Automatic transient/percussion separation routing drums cleanly around the pitch engine.
- **Audio Freeze & MIDI ADSR:** Hold-to-sample live capture loop with correlation-matched crossfading, Smooth Pad mode, and per-voice MIDI ADSR envelopes.
- **Switchable Pitch Detection & Audio-to-MIDI Out:** YIN, YIN Fast, and MPM detectors with Vocal/Bass/Auto profiles, octave/subharmonic guards, and latency-compensated MIDI note + 14-bit pitch-bend output.
- **Real-Time Visualizers:** `Pitch & Piano` (6 s piano-roll + clickable preview keyboard + zoom), `Spectrum & Formant` (live formant envelopes + draggable Multi-Res split), `Waterfall`, and `Engine X-Ray`.
- **Documentation & Verification:** Automated parameter contract (`docs/PARAMETERS.md`), generated UI controls guide (`docs/CONTROLS.md`), signal-path diagrams (`docs/SIGNAL_PATHS.md`), and a 106-test `ctest` + ASan/UBSan/TSan CI suite (`scripts/ci.sh`).
