cmake_minimum_required(VERSION 3.22)

# Eigenstaendiges Projekt. Bewusst NICHT in den SPARTA-Baum eingebunden
# (kein add_subdirectory in ../CMakeLists.txt), damit der SPARTA-Build
# unveraendert bleibt.
# P8: Release-Version 0.12.0. 1.0.0 erst nach bestandenem Hoertest und
# vollstaendiger Release-Checkliste (siehe docs/RELEASE.md).
project(pitchlab VERSION 0.12.0 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
endif()

# Zentraler Plugin-/Produktname: eine Umbenennung ist damit eine Zeile.
set(PL_PLUGIN_NAME "PitchLab" CACHE STRING "Plugin- und Produktname")

# JUCE-Pfad. Default ist das eingebundene git-Submodul unter third_party/JUCE
# (gepinnt auf 8.0.12), damit das Projekt ohne externe SDK-Pfade konfigurierbar
# ist. Ein abweichender Pfad kann ueber -DJUCE_PATH=... gesetzt werden.
set(JUCE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JUCE" CACHE PATH "Pfad zu JUCE")

# ---------------------------------------------------------------------------
# P2: SAF vollstaendig entkoppelt. Kein add_subdirectory SAF, kein
# SAF_PERFORMANCE_LIB, kein openblas/lapacke. Die FFT kommt aus der
# vendorten KissFFT-Kopie ueber den lokalen Adapter pl_fft.c.
# ---------------------------------------------------------------------------
add_subdirectory("${JUCE_PATH}" "${CMAKE_BINARY_DIR}/JUCE")

# ---------------------------------------------------------------------------
# DSP-Kern als reine C-Bibliothek (ohne JUCE, ohne GUI).
# Die Engine-/Codec-Quellen sind Kopien aus SPARTA; gegenueber P1 wurden
# ausschliesslich Includes und FFT-Aufrufnamen auf pl_fft_* umgestellt.
# ---------------------------------------------------------------------------
add_library(pl_dsp STATIC
    src/dsp/sparta_pitch_shift.c
    src/dsp/pitch_shifter_codec.c
    src/dsp/pl_fft.c
    src/dsp/pl_voice_pool.c
    src/dsp/pl_poly_engine.c
    src/dsp/pl_poly_swap.c
    src/dsp/pl_output_gate.c
    src/dsp/pl_carrier_gain.c
    third_party/kissfft/kiss_fft.c
    third_party/kissfft/kiss_fftr.c
    third_party/md_malloc/md_malloc.c
)

target_include_directories(pl_dsp
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/md_malloc
)

set_source_files_properties(
    src/dsp/sparta_pitch_shift.c
    src/dsp/pitch_shifter_codec.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# P3/P4: Analyse- und MIDI-Module als eigenstaendige C-Bibliothek (ohne JUCE).
# Reiner Analyse-/Steuerpfad: greift NICHT in den Audio-Pfad ein.
# ---------------------------------------------------------------------------
add_library(pl_analysis STATIC
    src/analysis/pl_pitch_detect.c
    src/analysis/pl_reference_track.c
    src/midi/pl_midi_out.c
    src/midi/pl_midi_delay.c
    src/midi/pl_factor_resolver.c
    src/midi/pl_bend.c
)

target_include_directories(pl_analysis
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/analysis
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi
)

target_link_libraries(pl_analysis PUBLIC m)

set_source_files_properties(
    src/analysis/pl_pitch_detect.c
    src/analysis/pl_reference_track.c
    src/midi/pl_midi_out.c
    src/midi/pl_midi_delay.c
    src/midi/pl_factor_resolver.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# Plugin
# ---------------------------------------------------------------------------
juce_add_plugin(pitchlab
    VERSION                     ${PROJECT_VERSION}
    BUNDLE_ID                   org.zoo.pitchlab
    COMPANY_NAME                "Zoo"
    IS_SYNTH                    FALSE
    NEEDS_MIDI_INPUT            TRUE
    NEEDS_MIDI_OUTPUT           TRUE
    IS_MIDI_EFFECT              FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS FALSE
    COPY_PLUGIN_AFTER_BUILD     FALSE
    PLUGIN_MANUFACTURER_CODE    Plab
    PLUGIN_CODE                 PitL
    FORMATS                     VST3 LV2 Standalone
    PRODUCT_NAME                "${PL_PLUGIN_NAME}"
    PLUGIN_NAME                 "${PL_PLUGIN_NAME}"
    LV2URI                      "https://zoo.org/plugins/pitchlab"
    VST3_CATEGORIES             Fx
)

# ---------------------------------------------------------------------------
# LV2: Einheiten deklarieren. Der JUCE-LV2-Wrapper schreibt fuer Parameter-
# objekte keine units:unit; dieser Post-Build-Schritt ergaenzt idempotent
# `units:unit units:semitone12TET` fuer plug:pitchSemitones und
# `units:unit units:decibel` fuer plug:carrierLevel. Wertebereiche stammen
# direkt aus den Parametern.
# ---------------------------------------------------------------------------
find_program(PL_PYTHON3 NAMES python3 python)
if(PL_PYTHON3 AND TARGET pitchlab_LV2)
    add_custom_command(TARGET pitchlab_LV2 POST_BUILD
        COMMAND "${PL_PYTHON3}"
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/patch_lv2_units.py"
                "$<TARGET_FILE_DIR:pitchlab_LV2>/dsp.ttl"
        COMMENT "LV2 dsp.ttl: units:unit fuer pitchSemitones/carrierLevel deklarieren"
        VERBATIM)
endif()

juce_generate_juce_header(pitchlab)

target_sources(pitchlab
PRIVATE
    src/PluginProcessor.h
    src/PluginProcessor.cpp
    src/gui/PluginEditor.h
    src/gui/PluginEditor.cpp
)

target_include_directories(pitchlab
PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/gui
)

target_compile_definitions(pitchlab
PUBLIC
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
    JucePlugin_AAXDisableDefaultSettingsChunks=1
    # MIDI-Learn ist nicht gewuenscht: JUCE erzeugt im VST3-Wrapper sonst
    # 16*128 = 2048 zusaetzliche "MIDI CC <ch>|<cc>"-Parameter
    # (initialiseMidiControllerMappings()). Abschalten -> nur echte
    # Plugin-Parameter bleiben uebrig (siehe docs/PARAMETERS.md).
    JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS=0
)

target_link_libraries(pitchlab
PRIVATE
    pl_dsp
    pl_analysis
    juce::juce_audio_plugin_client
    juce::juce_audio_utils
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags
)

# ---------------------------------------------------------------------------
# Headless-Tests (Standard AUS). Enthaelt das portierte SPARTA-Harness und
# den A/B-Null-Test (SPARTA-Engine vs. kopierte Engine).
# ---------------------------------------------------------------------------
option(PL_BUILD_TESTS "Build headless pitchlab tests" OFF)

if(PL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
