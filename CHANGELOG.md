# Changelog

All notable user-facing changes to PitchLab are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and PitchLab uses [Semantic Versioning](https://semver.org/spec/v2.0.0.html)
(stored centrally in [`VERSION`](VERSION)).

## [Unreleased]

## [1.2.0] - 2026-12-29

Full MPE and native CLAP Note Expression input (`WP-87b`) paired with critical stability fixes and automated, publicly verifiable cross-platform plugin validation across Linux, Windows, and macOS.

### Added
- **MPE & Native CLAP Note Expression Input:** Play PitchLab with expressive MPE controllers or native CLAP note expressions (per-note pitch tuning, pressure, and choke in `MIDI Poly` and `MIDI Mono`, including Bitwig Studio round-trip workflows) controlled via the new `MPE In` (`Auto` / `MPE ±48 st` / `Off`) parameter (105 → 106 parameters, fully backwards-compatible), plus a live max-voices overflow indicator (`+N!`) in the UI.
- **Publicly Verifiable Cross-Platform Plugin Validation & CI Sanitizers:** Every push and release now runs automated, strict validation across **Linux** (x86_64 & ARM64), **Windows** (x86_64), and **macOS** (Universal & x86_64):
  - **VST3:** `Tracktion/pluginval` (strictness ≥ 5 in CI/Release gates, level 10 + headless GUI locally) including Steinberg's built-in VST3 validator.
  - **CLAP:** `free-audio/clap-validator` in CI/Release gates plus local multi-process fuzzing (`make validate` / `make validate-strict`).
  - **Audio Unit (macOS):** Apple `auval -strict` (`aumf PitL Plab`) and `pluginval`.
  - **Memory & Real-Time Safety:** Automated CI **ASan/UBSan** and **TSan** race-stress runs over the C11 core, opt-in **Clang RTSan** (`make test-rtsan`), live **C11 Coverage** badge (92.2 %), plus subnormal-immunity (`O6`) and stereo mono-sum (`X8`) regression tests.

### Fixed
- **Audio-Thread Infinite Loop in Unison Reconciler:** Fixed a voice-pool loop condition uncovered by multi-process CLAP fuzzing where requesting unison clones with no available victim slot could spin indefinitely on the audio thread.
- **CLAP Host-Lifecycle & Buffered State Loading:** Deferred host note-port dialect queries until after `clap_plugin::init()`, gated `clap_host_latency::changed()` strictly inside `clap_plugin::activate()`, and coalesced short reads on `CLAP_EXT_STATE` streams so hosts using chunked/buffered state reads restore presets reliably.
- **Dense Expressive MIDI/CLAP Streams & Chord Transitions:** Prevented expression-only buffer overflows from triggering `all_notes_off` panics (preserving notes while keeping the latest expression values in timestamp order), fixed same-sample `Note Off`/`Note On` chord transitions so voices are never stolen on re-attached notes, and warmed shared formant analysis when `Formant = Preserve/Remove` is active so cold-start notes preserve formants from the first block.

## [1.1.0] - 2026-12-26

Multi-voice MIDI, MPE, and native 16-voice CLAP Note Expression output (`WP-87a`), paired with a comprehensive DSP audio-quality, high-sample-rate, and large-buffer overhaul across all five pitch engines.

### Added
- **Multi-Voice MIDI-Out & MPE-Out:** Drive external polyphonic synths with all active harmony and choir voices via the new `MIDI Out Mode` (`Pitch Detect`, `Voices (MIDI)` for 16 voices on Channel 1, and `Voices (MPE)` for 15 voices with per-note pitch bend and channel pressure) and `MPE Bend` parameters (103 → 105 parameters, fully backwards-compatible).
- **Native 16-Voice CLAP Note Expression Output:** In CLAP hosts supporting native note expressions (such as Bitwig Studio), `Voices (MPE)` automatically upgrades to full 16-voice per-note tuning, pressure, and brightness output with zero 15-voice channel clipping, while VST3, LV2, AU, and Standalone continue using MIDI/MPE seamlessly.
- **Multi-Frontend Build Switch (`PL_DPF_UI`):** Added `-DPL_DPF_UI=lab|minimal` (`make UI=lab|minimal`) with a clean minimal starter frontend alongside a modularized pure-C11 DSP core for easier maintenance and custom UI builds.

### Changed
- **Faster, More Expressive Audio-to-MIDI Output:** Detector-compensated MIDI delay removes double-counting of pitch-detector latency (cutting live bass-to-synth latency roughly in half), paired with unified MPE legato across all pitch modes, continuous per-voice Channel Pressure envelopes, and a faster 3 ms attack / 30 ms release dynamics follower.
- **Smoother Humanizer Highs:** Upgraded per-voice micro-timing delay interpolation to 4-point Catmull-Rom Hermite, preserving crisp high-frequency detail on humanized choir voices.
- **Extended Sidechain Pitch Range & Cleaner Glide:** Raised the Sidechain guide-track detector ceiling from 1200 Hz to 4000 Hz and applied `Glide` solely to the guide pitch so vocalist pitch changes track without lag or vibrato amplification.
- **Stereo-Linked Output Peak Limiter:** Linked left/right peak limiting with a 5 ms peak hold prevents stereo image drift on asymmetric mixes and dramatically lowers low-frequency limiter distortion on hot signals.
- **Updated DPF Submodule:** Updated `third_party/DPF` to `0d330004`.

### Fixed
- **PSOLA Pitch-Drift Bubbling & Deep-Bass Dropouts:** Fixed phase misalignment and deadzone ratcheting during subtle pitch modulation (`Pitch Drift`) and sub-97 Hz bass notes so sustained tones stay solid without level dips.
- **Pitch-Sync FFT Harmonic Cancellations:** Added zero-phase window centering and peak phase-locking to eliminate severe harmonic notches and hollow timbre on voiced vowels.
- **PSOLA & WSOLA Anti-Aliasing Notch and Up-Pitch Flam:** Replaced parallel dry/LPF blending in the `+34..+133 ct` upward-shift transition with a smooth cutoff sweep (eliminating a −17 to −30 dB high-frequency notch) and fixed WSOLA upward-shift delay compensation (removing a ~9 ms consonant flam at `+12 st`).
- **Mono Dry/Wet High-Frequency Comb Filtering:** Bypassed the Voice-0 choir decorrelation filter in strict single-voice modes (`Free`, `Sidechain`, `MIDI Mono` without Unison) so 50 % Dry/Wet mixes stay phase-coherent up to 20 kHz.
- **Large Host Buffers (`512–2048` Samples) & `96/192 kHz` Sessions:** Switched pitch analysis to per-hop processing (fixing missed MIDI onsets and stuck notes at large buffer sizes), added sub-block MIDI pitch-bend smoothing, dynamically sized Beatbox/Transient Bypass delay rings for 0-sample alignment at 96/192 kHz, and automatically scaled STFT FFT sizes at high sample rates.

## [1.0.2] - 2026-12-24

Seamless repeated-note handling in `MIDI Poly` and a DAW/Bitwig usability bundle covering native sidechain routing, automatic offline-bounce protection, and live window resizing on Linux/X11.

### Added
- **Dedicated Sidechain Aux Input Bus (CLAP / VST3 / LV2):** Exposes `Input 1` as a mono main input (`Audio Input`) and `Input 2` as a separate mono sidechain bus (`Sidechain`, keeping the `input_2` LV2 symbol for session compatibility) instead of a 2-channel stereo input.
- **Format-Independent Offline-Bounce Detection & UI Overlay:** Automatically detects faster-than-realtime DAW exports, pauses heavy 60 Hz UI analyzers, and locks UI input behind an `OFFLINE BOUNCE` status overlay while keeping bounced audio bit-identical to real time.
- **Interactive Synchronized A/B Audio Demo Page:** Added a GitHub Pages listening demo for direct Dry/Wet comparisons.

### Fixed
- **Seamless Same-Note `NoteOff → NoteOn` Re-Attach in `MIDI Poly`:** Back-to-back repeated notes (0–15 ms gap, e.g. quantized chorales) now continue seamlessly on the same voice slot across single-voice, Unison (`2x..Fill`), and Per-Voice ADSR modes without dropouts, cold-start dips, or Humanizer re-rolls; voice stealing now strictly prefers releasing voices over held active voices.
- **Bitwig Linux/X11 Window Resize Lag:** Embedded plugin windows now track the host container size live while dragging instead of showing a black border until clicking the titlebar, while leaving standalone windows and saved window-size restore unaffected.

## [1.0.1] - 2026-12-23

Cross-platform release binaries, macOS Audio Unit (Logic Pro) support, ARM64 NEON acceleration, and improved out-of-the-box vocal defaults.

### Added
- **Pre-Built Release Binaries (`.github/workflows/release.yml`):** Automated release archives with `SHA256SUMS.txt` for **Linux x86_64** (`.tar.gz`), **Linux ARM64 / Raspberry Pi** (`.tar.gz`), **Windows x86_64** (`.zip`, self-contained static MinGW UCRT64 runtime), and **macOS Universal** (`arm64 + x86_64` `.zip`), all built with Neural Formant Mapping enabled.
- **macOS Audio Unit (AUv2) Support:** Builds, ad-hoc signs, and validates `PitchLab.component` via Apple's `auval` (`aumf PitL Plab`) for Logic Pro and GarageBand.
- **ARM64 NEON SIMD Acceleration:** 4-wide `float32x4_t` / 2-wide `float64x2_t` + FMA paths for `pl_simd_math` and Stockham Radix-4/2 `pl_fft_simd`, giving Apple Silicon Macs and Raspberry Pi 4/5 full SIMD acceleration.
- **README Audio Examples & Install Guide:** Embedded browser-playable vocal demos (*Amazing Grace* & *Ode to Joy*) and step-by-step installation instructions for Windows, macOS (including Gatekeeper `xattr -cr` guidance), and Linux.

### Changed
- **Musical Out-of-the-Box Defaults:** Updated factory defaults to **PSOLA**, **Formant = Preserve** (**Cepstrum LPC**), **Max Voices = 8**, **Voice Gain = Auto AGC**, **Pitch Detector = YIN Fast**, and **Pitch Min = 60 Hz** (Vocal preset).
- **Cross-Platform UI & Presets:** Switched Dear ImGui to its portable built-in OpenGL3 loader (`imgl3w`), added Windows/macOS UI font fallbacks, and migrated preset storage to C++17 `std::filesystem` with OS-standard preset folders (`%APPDATA%\PitchLab\presets` on Windows, `~/Library/Application Support/PitchLab/presets` on macOS).

### Fixed
- **ARM64 Harmony Initialization (`pl_harmony_resolve_ex`):** Deterministically initializes `*out` (`nVoices = 0`) on fresh state before the first onset commit instead of leaving uninitialized stack data.
- **Clang/GCC-16 AVX2 Compatibility:** Passed the `_mm256_round_ps` rounding mode as a compile-time immediate in `pl_simd_math.c`.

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
