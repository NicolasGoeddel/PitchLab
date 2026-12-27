# PitchLab — Interface & Visualizers

PitchLab's editor is organized top-to-bottom like a live vocal rack: status and presets at the top, a clickable 7-stage signal chain below it, a full-width real-time Visualization Stage, and finally the [Quick Bar & 8-tab Parameter Deck](CONTROLS.md) at the bottom.

For detailed explanations of every knob, dropdown, and automatable parameter, see [CONTROLS.md](CONTROLS.md) and [PARAMETERS.md](PARAMETERS.md).

## Header & Telemetry Bar

![PitchLab header and telemetry bar](images/section_header.png)

Always visible across the top edge of the window:

- **Brand & Build Tag:** Shows the `PL` mark, plugin name, and the active version/commit tag (`v1.1.0 · <hash>`). On narrow windows the subtitle and build tag automatically hide so controls never overlap.
- **Preset Bar:** Step backward/forward (`<` / `>`) through saved presets, click the preset name to open the preset browser, click the save icon to overwrite the active preset (an amber dot flags unsaved edits), or click **`+`** to save current settings as a new preset.
- **SR (Sample Rate):** Current host sample rate in kHz.
- **LATENCY:** Total reported plugin latency in milliseconds, plus a live breakdown when Beatbox Bypass is active (`engine+beatbox` ms, or raw samples when Beatbox Bypass is off).
- **DSP:** Audio-thread CPU load relative to the host buffer budget—color-coded green (`< 50%`), amber (`50–80%`), and red (`> 80%`).
- **OUT:** Independent stereo (`L`/`R`) peak meters in dBFS with a `CLIP` warning above `-0.2 dBFS`.
- **Offline Bounce Overlay:** During faster-than-realtime DAW exports, PitchLab automatically pauses heavy 60 Hz UI analyzers and displays an `OFFLINE BOUNCE` overlay while audio processing stays bit-identical.

## Interactive Signal Chain

![PitchLab 7-stage interactive signal chain](images/section_signal_chain.png)

The seven cards mirror the actual audio path from input to output:

1. **Input & Detect** — Live detected note, fundamental frequency (`Hz`), tracking confidence, voiced/unvoiced status, and tuning offset (`ct`). Shows a `REC` or `FROZEN` badge while Audio Freeze is active.
2. **Beatbox Pre** — Percussive/transient separation state and added latency. Includes a quick **`ON` / `OFF`** toggle right on the card.
3. **Pitch & Harmony** — Active pitch mode (or key/scale/chord), active-to-max voice count (`4/6`), voicing or glide readout, and unison tag.
4. **Humanize** — Overall humanize percentage with formant spread / timing / detune / retrigger summary and a quick **`ON` / `OFF`** toggle that remembers your last non-zero amount.
5. **Pitch Engine** — Selected pitch-shifting motor plus its key setting (e.g., FFT size, Multi-Res split frequency, oversampling, or Pitch-Sync window).
6. **Formant** — Formant mode (`Preserve` / `Flatten` / `Off`), lock/depth settings, active formant model, and a quick **`ON` / `OFF`** toggle.
7. **Mix & Out** — Dry/Wet blend, voice gain management (`1/N`, `1/sqrt(N)`, `Auto AGC`), and stereo spread.

Each card has a color-coded status LED and acts as a **shortcut button**: clicking any card highlights it, expands the bottom Parameter Deck if collapsed, and jumps straight to that stage's deck tab (`Pitch & Harmony` opens the Harmony tab in Scale/Chord/Fixed Stack modes, and Voices & Mix otherwise). On narrower windows the strip becomes horizontally scrollable with the mouse wheel.

## Visualization Stage

The center pane offers four real-time views. Switch between them with the tabs along the top-left of the stage.

### Pitch & Piano

![Pitch and Piano visualizer](images/viz_pitch_piano.png)

A scrolling **6-second pitch roll** paired with a **clickable preview keyboard** on the left (click and hold keys to audition notes directly into the plugin):

- **Layer pills (`In 1`, `In 2`, `MIDI`, `Voices`):** Toggle the main vocal contour, sidechain reference, incoming MIDI notes, and generated harmony voice tracks independently.
- **Zoom capsule (`-` / readout / `+` / `Fit`):** Step between `1 Oct`–`4 Oct`, `Full` (C1–C8), or automatic **`Fit`** mode that frames visible notes smoothly. Hold `Ctrl` + mouse wheel over the plot to zoom manually.
- In `Scale`, `MIDI Chord`, and `Fixed Stack` modes, a subtle pill identifies the active key/voicing directly inside the plot.

### Spectrum & Formant

![Spectrum and Formant visualizer](images/viz_spectrum.png)

A real-time logarithmic frequency analyzer (`50 Hz`–`16 kHz`, `0` to `-90 dB`) designed for checking vocal tone, collisions, and formant tracking:

- **Layer pills (`In`, `Out`, `Ceps-k64`/`Src-k64`/`Cepstrum`, `Target`/`NN-k64`):** Show or hide the input spectrum, shifted output spectrum, source formant envelope, and effective target formant curve (plus the translucent multi-voice formant corridor when voices spread formants).
- **FFT Bins (`Off`, `Collisions`, `All Bins`):** Highlights low-end harmonic/bin overlap warnings when the fundamental drops below the active FFT main-lobe width, or displays the underlying bin grid.
- **Detection Bounds (`Min` / `Max`):** Dimmed outer regions mark your `Pitch Min` and `Pitch Max` tracking range.
- **Multi-Res Split Handle:** When the `Multi-Res FFT` engine is active, drag the vertical **`Split <Hz> (drag)`** line horizontally to adjust the low/high-band crossover (`400–4000 Hz`) directly on the graph.

### Waterfall

![Waterfall spectrogram visualizer](images/viz_waterfall.png)

A scrolling **time-frequency spectrogram** (dark navy → cyan → amber → white, `-90` to `0 dB`) showing harmonic trajectories, vibrato, transients, and formant movement over time:

- **Source selector (`Output`, `Input 1`, `Harm/Perc`):** Switch between the processed output, raw main vocal input, or the harmonic/percussive difference signal.
- Updates at ~30 columns per second while audio is flowing and automatically pauses when playback stops so the last phrase stays readable.

### Engine X-Ray

![Engine X-Ray visualizer](images/viz_xray.png)

A lock-free diagnostic view of PitchLab's internal DSP state (`PL_UiState`):

- **Voice Pool (16 Slots):** Displays every slot's assigned note, lifecycle state (`IDLE`, `ACT`, `REL`, `STL`, `PRM`), active/max count, and stereo pan position across the active pitch range.
- **Beatbox & Spectrum:** Compares live **Harmonic RMS** (routed to pitch shifting) against **Percussive RMS** (routed around the pitch engine), paired with a 40-band live spectrum bar graph.
- **Protection & MIDI Monitor:** Shows the active `MIDI Out` note, **LPC Attack Guard** attenuation, **Auto AGC Gain**, **Peak Limiter (`-0.3 dBFS`)** ceiling status, **Transient Bypass** LED, and incoming `CC1 Mod Wheel`, `Aftertouch`, `Pitch Wheel`, and `CC64 Sustain` telemetry.
