# PitchLab Screenshot Generator

Headless capture tool that renders the real PitchLab plugin UI (`PitchLabDpfPlugin` + `PitchLabDpfUI` via OpenGL3 / Dear ImGui) into the full and cropped PNG screenshots under [`docs/images/`](../../docs/images/).

## Requirements

- Linux with a built `build-dpf/` tree (run `make` first)
- `xvfb-run` (headless X11 display) and software OpenGL (`LIBGL_ALWAYS_SOFTWARE=1`)
- ImageMagick (`magick` or `convert`)

## Usage

```sh
./tools/screenshots/generate.sh            # build if needed, capture, crop -> docs/images/
./tools/screenshots/generate.sh --rebuild  # force recompile before capturing
```

All intermediate object files, the capture binary, and raw `.ppm` frames are written inside gitignored `tmp/screenshots_build/`, keeping `tools/screenshots/` clean.

## Audio Input

- If `datasets/Nicolas Amazing Grace.wav` and `datasets/Nicolas Vowel A (D2 to A4).wav` are present in the repository root, they are used for realistic vocal telemetry.
- Otherwise, `capture.cpp` automatically falls back to a built-in synthetic vocal-formant phrase and sustained vowel so external contributors can regenerate screenshots cleanly without private datasets.

## Notes

- Headless capture runs under `xvfb-run -a -n 120 -s "-screen 0 1280x900x24"`.
- The Waterfall view fills all 256 spectrogram columns at its native ~30 Hz update cadence (~9 seconds wall-clock time).
