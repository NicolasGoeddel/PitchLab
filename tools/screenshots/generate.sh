#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
BUILD="$ROOT/tmp/screenshots_build"
RAW="$BUILD/raw"
OUT="$ROOT/docs/images"
DPF_BUILD="$ROOT/build-dpf"

REBUILD=0
for arg in "$@"; do
  case "$arg" in
    --rebuild) REBUILD=1 ;;
    -h|--help)
      echo "Usage: $(basename "$0") [--rebuild]"
      echo "Builds (if needed) and runs the headless PitchLab UI screenshot tool,"
      echo "writing full and cropped PNGs directly into docs/images/."
      exit 0
      ;;
    *)
      echo "Unknown option: $arg" >&2
      exit 1
      ;;
  esac
done

if [ ! -f "$DPF_BUILD/hosts/dpf/libPitchLab-ui.a" ] || [ ! -f "$DPF_BUILD/libpl_instance.a" ]; then
  echo "Error: $DPF_BUILD artifacts not found." >&2
  echo "Please build PitchLab first with: make" >&2
  exit 1
fi

if command -v magick >/dev/null 2>&1; then
  IM_CMD=(magick)
elif command -v convert >/dev/null 2>&1; then
  IM_CMD=(convert)
else
  echo "Error: ImageMagick ('magick' or 'convert') is required." >&2
  exit 1
fi

if ! command -v xvfb-run >/dev/null 2>&1; then
  echo "Error: xvfb-run is required for headless OpenGL capture." >&2
  exit 1
fi

mkdir -p "$BUILD" "$RAW" "$OUT"

BIN="$BUILD/capture"
if [ "$REBUILD" -eq 1 ] || [ ! -x "$BIN" ] \
   || [ "$SCRIPT_DIR/capture.cpp" -nt "$BIN" ] \
   || [ "$DPF_BUILD/hosts/dpf/libPitchLab-ui.a" -nt "$BIN" ] \
   || [ "$DPF_BUILD/libpl_instance.a" -nt "$BIN" ] \
   || [ "$ROOT/hosts/dpf/PitchLabDpfPlugin.cpp" -nt "$BIN" ]; then

  DBUS_INC=(-I/usr/include/dbus-1.0 -I/usr/lib/dbus-1.0/include)
  if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists dbus-1; then
    read -r -a DBUS_INC <<< "$(pkg-config --cflags dbus-1)"
  fi

  FORMANT_NN_DEF=0
  if [ -f "$DPF_BUILD/CMakeCache.txt" ] && grep -q "PL_ENABLE_FORMANT_NN:BOOL=ON" "$DPF_BUILD/CMakeCache.txt"; then
    FORMANT_NN_DEF=1
  fi

  INC=(
    -I"$ROOT/third_party/DPF/distrho"
    -I"$ROOT/third_party/DPF/distrho/src"
    -I"$ROOT/hosts/dpf"
    -I"$DPF_BUILD/generated"
    "${DBUS_INC[@]}"
    -I"$ROOT/src/dsp"
    -I"$ROOT/third_party/kissfft"
    -I"$ROOT/third_party/md_malloc"
    -I"$ROOT/src/analysis"
    -I"$ROOT/src/midi"
    -I"$ROOT/src/core"
    -I"$ROOT/third_party/DPF/dgl"
    -I"$ROOT/third_party/DPF/dgl/src/pugl-upstream/include"
    -I"$ROOT/third_party/imgui"
    -I"$ROOT/third_party/imgui/backends"
  )

  DEFS=(
    -DDGL_OPENGL
    -DDGL_USE_FILE_BROWSER
    -DDGL_USE_OPENGL3
    -DDGL_USE_WEB_VIEW
    -DHAVE_ALSA -DHAVE_DBUS -DHAVE_DGL -DHAVE_JACK -DHAVE_OPENGL
    -DHAVE_PULSEAUDIO -DHAVE_RTAUDIO -DHAVE_SDL2 -DHAVE_X11
    -DHAVE_XCURSOR -DHAVE_XEXT -DHAVE_XRANDR -DHAVE_XSYNC
    -DPL_DPF_TEST_HOOKS=1
    "-DPL_ENABLE_FORMANT_NN=$FORMANT_NN_DEF"
    -DIMGUI_DISABLE_OBSOLETE_FUNCTIONS
    -DNDEBUG
  )

  CXXFLAGS=(-O2 -std=gnu++17 -fPIC)

  echo "[build] Compiling PitchLabDpfPlugin.cpp..."
  c++ "${CXXFLAGS[@]}" "${DEFS[@]}" "${INC[@]}" \
    -c "$ROOT/hosts/dpf/PitchLabDpfPlugin.cpp" -o "$BUILD/PitchLabDpfPlugin.o"

  echo "[build] Compiling DistrhoPlugin.cpp..."
  c++ "${CXXFLAGS[@]}" "${DEFS[@]}" "${INC[@]}" \
    -c "$ROOT/third_party/DPF/distrho/src/DistrhoPlugin.cpp" -o "$BUILD/DistrhoPlugin.o"

  echo "[build] Compiling DistrhoUI.cpp..."
  c++ "${CXXFLAGS[@]}" "${DEFS[@]}" "${INC[@]}" \
    -c "$ROOT/third_party/DPF/distrho/src/DistrhoUI.cpp" -o "$BUILD/DistrhoUI.o"

  echo "[build] Compiling capture.cpp..."
  c++ "${CXXFLAGS[@]}" "${DEFS[@]}" "${INC[@]}" \
    -c "$SCRIPT_DIR/capture.cpp" -o "$BUILD/capture.o"

  echo "[build] Linking capture..."
  c++ "${CXXFLAGS[@]}" \
    -Wl,--wrap=glXMakeCurrent \
    -Wl,--wrap=glXDestroyContext \
    -Wl,--wrap=glXSwapBuffers \
    "$BUILD/capture.o" \
    "$BUILD/PitchLabDpfPlugin.o" \
    "$BUILD/DistrhoPlugin.o" \
    "$BUILD/DistrhoUI.o" \
    "$DPF_BUILD/hosts/dpf/CMakeFiles/pl_dpf_glx_wrap.dir/DpfGlxKeepCurrent.c.o" \
    -o "$BIN" \
    "$DPF_BUILD/hosts/dpf/libPitchLab-ui.a" \
    "$DPF_BUILD/hosts/dpf/libdgl-opengl3.a" \
    "$DPF_BUILD/hosts/dpf/libpl_imgui.a" \
    "$DPF_BUILD/libpl_instance.a" \
    "$DPF_BUILD/libpl_dsp.a" \
    "$DPF_BUILD/libpl_midi.a" \
    "$DPF_BUILD/libpl_analysis.a" \
    "$DPF_BUILD/libpl_fft.a" \
    "$DPF_BUILD/libpl_params.a" \
    "$DPF_BUILD/libpl_harmony.a" \
    "$DPF_BUILD/libpl_chord_detect.a" \
    -ldbus-1 -lX11 -lXcursor -lXext -lXrandr -ldl -lGLX -lOpenGL -lm -lpthread
fi

echo "[capture] Running headless capture on Xvfb display >= :120..."
LIBGL_ALWAYS_SOFTWARE=1 xvfb-run -a -n 120 -s "-screen 0 1280x900x24" \
  "$BIN" "$RAW" "$ROOT"

png_full() {
  local src="$1" dst="$2"
  "${IM_CMD[@]}" "$src" -strip -define png:compression-level=9 "$dst"
}

png_crop() {
  local src="$1" geom="$2" dst="$3"
  "${IM_CMD[@]}" "$src" -crop "$geom" +repage -strip -define png:compression-level=9 "$dst"
}

echo "[encode] Converting and cropping PNGs into docs/images/..."

# Full-window screenshots (1140x800)
png_full "$RAW/overview.ppm" "$OUT/overview.png"
png_full "$RAW/harmony.ppm"  "$OUT/harmony.png"

# Upper-UI & Visualization Stage screenshots (clean dark framing margin)
png_crop "$RAW/deck_formant_beatbox.ppm" "1136x64+2+3"    "$OUT/section_header.png"
png_crop "$RAW/deck_formant_beatbox.ppm" "1136x92+2+61"   "$OUT/section_signal_chain.png"
png_crop "$RAW/overview.ppm"             "1136x244+2+147" "$OUT/viz_pitch_piano.png"
png_crop "$RAW/harmony.ppm"              "1136x244+2+147" "$OUT/viz_spectrum.png"
png_crop "$RAW/stage_waterfall.ppm"      "1136x244+2+147" "$OUT/viz_waterfall.png"
png_crop "$RAW/stage_xray.ppm"           "1136x244+2+147" "$OUT/viz_xray.png"

# Quick Bar (1136x94)
png_crop "$RAW/overview.ppm"             "1136x94+2+384"  "$OUT/section_quick_bar.png"

# Parameter Deck tabs (1136x328)
png_crop "$RAW/deck_engine_multires.ppm"       "1136x328+2+470" "$OUT/section_engine_multires.png"
png_crop "$RAW/deck_engine_vocoder.ppm"        "1136x328+2+470" "$OUT/section_engine_vocoder.png"
png_crop "$RAW/deck_engine_psync.ppm"          "1136x328+2+470" "$OUT/section_engine_psync.png"
png_crop "$RAW/deck_engine_time_domain.ppm"    "1136x328+2+470" "$OUT/section_engine_time_domain.png"
png_crop "$RAW/deck_formant_beatbox.ppm"       "1136x328+2+470" "$OUT/section_formant_beatbox.png"
png_crop "$RAW/harmony.ppm"                    "1136x328+2+470" "$OUT/section_harmony_scale.png"
png_crop "$RAW/deck_harmony_custom_choir.ppm"  "1136x328+2+470" "$OUT/section_harmony_custom_choir.png"
png_crop "$RAW/deck_harmony_midi_chord.ppm"    "1136x328+2+470" "$OUT/section_harmony_midi_chord.png"
png_crop "$RAW/deck_harmony_fixed_stack.ppm"   "1136x328+2+470" "$OUT/section_harmony_fixed_stack.png"
png_crop "$RAW/deck_humanize.ppm"              "1136x328+2+470" "$OUT/section_humanize.png"
png_crop "$RAW/overview.ppm"                   "1136x328+2+470" "$OUT/section_voices_mix.png"
png_crop "$RAW/deck_midi_expr.ppm"             "1136x328+2+470" "$OUT/section_midi_expr.png"
png_crop "$RAW/deck_detection.ppm"             "1136x328+2+470" "$OUT/section_detection.png"
png_crop "$RAW/deck_freeze_env.ppm"            "1136x328+2+470" "$OUT/section_freeze_env.png"

echo "[done] Wrote screenshots to $OUT"
