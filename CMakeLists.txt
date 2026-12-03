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

# ---------------------------------------------------------------------------
# WP-10: Build-Optionen. Der C-Kern ist host-unabhaengig konfigurierbar und
# baubar; JUCE und die Plugin-Formate sind unabhaengig waehlbar.
# ---------------------------------------------------------------------------

# PL_WITH_JUCE: schaltet add_subdirectory(JUCE), das Plugin-Target, den Editor
# und vst3_param_probe. Bei OFF sind pl_core und die C-Tests ohne JUCE-Quellen
# konfigurierbar und baubar.
option(PL_WITH_JUCE "JUCE-Adapter, Editor und Plugin-Targets bauen" ON)

# PL_WITH_DPF: DISTRHO-Plugin-Framework-Adapter unter hosts/dpf (Paket I).
# Default OFF, damit ein Build ohne DPF-Submodule (make / make test / CI)
# unveraendert bleibt. Formate entsprechen den dpf_add_plugin-Zielnamen.
option(PL_WITH_DPF "DPF-Adapter bauen (CLAP/LV2/VST3/Standalone)" OFF)
set(PL_DPF_FORMATS "clap;lv2;vst3;jack" CACHE STRING
    "DPF-Plugin-Formate (dpf_add_plugin TARGETS)")

# PL_BUILD_AB_NULL_TEST: gated die Referenz-Builds (SAF-Vendorkopie,
# SPARTA-Referenz-DSP pl_dsp_ref) fuer den A/B-Null-Test. Bei OFF laeuft die
# Testsuite ohne Referenzquellen; die betroffenen Tests skippen sichtbar.
option(PL_BUILD_AB_NULL_TEST "Referenz-Builds (SAF/SPARTA) fuer den A/B-Null-Test bauen" ON)

# PL_ENABLE_FORMANT_NN (WP-75): schaltet das neuronale Formant-Mapping im
# LPC-Pfad ein. Die Gewichte liegen als generierter Header in
# src/dsp/pl_formant_weights.h (erzeugt von pitchlab-export-weights). Bei OFF
# (Default) wird pl_formant_nn.c gar nicht gebaut und der Koeffizientenpfad
# bleibt bit-identisch zum Bestand; A/B-Vergleich = zwei Builds.
option(PL_ENABLE_FORMANT_NN "Neuronales Formant-Mapping (WP-75) im LPC-Pfad aktivieren" OFF)

# PL_FORMATS: speist FORMATS von juce_add_plugin. Leere Liste => kein
# Plugin-Target, der Kern baut weiterhin.
set(PL_FORMATS "VST3;LV2;Standalone" CACHE STRING
    "Plugin-Formate (juce_add_plugin FORMATS); leer = kein Plugin-Target")

# DPF + Dear ImGui als git-Submodule unter third_party. Abweichende Pfade
# sind ueber -DDPF_PATH=... / -DIMGUI_PATH=... moeglich (analog zu JUCE_PATH).
set(DPF_PATH   "${CMAKE_CURRENT_SOURCE_DIR}/third_party/DPF"   CACHE PATH "Pfad zu DPF")
set(IMGUI_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui" CACHE PATH "Pfad zu Dear ImGui")

if(PL_WITH_DPF)
    if(NOT EXISTS "${DPF_PATH}/CMakeLists.txt")
        message(FATAL_ERROR
            "PL_WITH_DPF=ON, aber DPF fehlt unter '${DPF_PATH}'. "
            "Bitte 'git submodule update --init --recursive' ausfuehren oder "
            "-DDPF_PATH=/pfad/zu/DPF setzen.")
    endif()
    if(NOT EXISTS "${IMGUI_PATH}/imgui.h")
        message(FATAL_ERROR
            "PL_WITH_DPF=ON, aber Dear ImGui fehlt unter '${IMGUI_PATH}'. "
            "Bitte 'git submodule update --init --recursive' ausfuehren oder "
            "-DIMGUI_PATH=/pfad/zu/imgui setzen.")
    endif()
    add_subdirectory("${DPF_PATH}" "${CMAKE_BINARY_DIR}/dpf" EXCLUDE_FROM_ALL)
endif()

# ---------------------------------------------------------------------------
# WP-45: Build-Informationen zur Konfigurationszeit erzeugen (Commit-Hash,
# Dirty-Markierung, Zeitstempel, Version). Reine Anzeige; der C-Kern bindet den
# Header NICHT ein (Schichtregeln: src/core, src/dsp, src/analysis, src/midi
# bleiben host-unabhaengig). Fehlt git oder ist es kein Repo, laeuft die
# Konfiguration mit Fallback "unknown"/0 weiter.
# ---------------------------------------------------------------------------
find_package(Git QUIET)
set(PL_BUILD_GIT_HASH "unknown")
set(PL_BUILD_GIT_DIRTY 0)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _pl_git_hash
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _pl_git_hash_rc
        ERROR_QUIET)
    if(_pl_git_hash_rc EQUAL 0 AND _pl_git_hash)
        set(PL_BUILD_GIT_HASH "${_pl_git_hash}")
    endif()

    execute_process(
        COMMAND "${GIT_EXECUTABLE}" status --porcelain
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _pl_git_status
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _pl_git_status_rc
        ERROR_QUIET)
    if(_pl_git_status_rc EQUAL 0 AND _pl_git_status)
        set(PL_BUILD_GIT_DIRTY 1)
    endif()
endif()

string(TIMESTAMP PL_BUILD_TIMESTAMP "%Y-%m-%dT%H:%M:%SZ" UTC)
set(PL_BUILD_VERSION "${PROJECT_VERSION}")

set(PL_BUILDINFO_DIR "${CMAKE_BINARY_DIR}/generated")
set(PL_BUILDINFO_HEADER "${PL_BUILDINFO_DIR}/pl_buildinfo.h")
file(MAKE_DIRECTORY "${PL_BUILDINFO_DIR}")

# WICHTIG: Der Header darf KEINEN Zeitstempel enthalten und wird nur dann neu
# geschrieben, wenn sich der Inhalt wirklich aendert. Sonst gilt fuer den
# Compiler bei jeder Konfiguration "Datei geaendert" und ein blosses
# `make` + `make install` baut den halben Baum neu.
# Den Bauzeitpunkt liefert stattdessen __DATE__/__TIME__ im Editor
# (Compile-Zeit der Datei), damit "nichts geaendert" auch "nichts neu gebaut"
# bedeutet.
set(_pl_buildinfo_content
"/* Automatisch von CMake zur Konfigurationszeit erzeugt. NICHT einchecken. */
#ifndef PITCHLAB_PL_BUILDINFO_H_INCLUDED
#define PITCHLAB_PL_BUILDINFO_H_INCLUDED
#define PL_BUILD_VERSION   \"${PL_BUILD_VERSION}\"
#define PL_BUILD_GIT_HASH  \"${PL_BUILD_GIT_HASH}\"
#define PL_BUILD_GIT_DIRTY ${PL_BUILD_GIT_DIRTY}
#endif /* PITCHLAB_PL_BUILDINFO_H_INCLUDED */
")

if(EXISTS "${PL_BUILDINFO_HEADER}")
    file(READ "${PL_BUILDINFO_HEADER}" _pl_buildinfo_previous)
else()
    set(_pl_buildinfo_previous "")
endif()
if(NOT _pl_buildinfo_previous STREQUAL _pl_buildinfo_content)
    file(WRITE "${PL_BUILDINFO_HEADER}" "${_pl_buildinfo_content}")
endif()

set(_pl_dirty_suffix "")
if(PL_BUILD_GIT_DIRTY)
    set(_pl_dirty_suffix " (dirty)")
endif()
message(STATUS "PitchLab build info: v${PL_BUILD_VERSION} ${PL_BUILD_GIT_HASH}${_pl_dirty_suffix} ${PL_BUILD_TIMESTAMP}")

# JUCE-Pfad. Default ist das eingebundene git-Submodul unter third_party/JUCE
# (gepinnt auf 8.0.12), damit das Projekt ohne externe SDK-Pfade konfigurierbar
# ist. Ein abweichender Pfad kann ueber -DJUCE_PATH=... gesetzt werden.
set(JUCE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JUCE" CACHE PATH "Pfad zu JUCE")

# Python3 wird fuer den LV2-Post-Build-Schritt und fuer die Quelltext-Tests
# (ui_param_coverage, core_include_hygiene) benoetigt. Unabhaengig von JUCE
# ermitteln, damit die Kern-Tests auch mit PL_WITH_JUCE=OFF laufen.
find_program(PL_PYTHON3 NAMES python3 python)

# ---------------------------------------------------------------------------
# P2: SAF vollstaendig entkoppelt. Kein add_subdirectory SAF, kein
# SAF_PERFORMANCE_LIB, kein openblas/lapacke. Die FFT kommt aus der
# vendorten KissFFT-Kopie ueber den lokalen Adapter pl_fft.c.
# ---------------------------------------------------------------------------
if(PL_WITH_JUCE)
    add_subdirectory("${JUCE_PATH}" "${CMAKE_BINARY_DIR}/JUCE")
endif()

# ---------------------------------------------------------------------------
# Reelle/komplexe FFT als gemeinsame reine C11-Bibliothek (pl_dsp + pl_analysis).
# ---------------------------------------------------------------------------
add_library(pl_fft STATIC
    src/dsp/pl_fft.c
    src/dsp/pl_fft_simd.c
    third_party/kissfft/kiss_fft.c
    third_party/kissfft/kiss_fftr.c
)

target_include_directories(pl_fft
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/md_malloc
)

target_link_libraries(pl_fft PUBLIC m)

# ---------------------------------------------------------------------------
# DSP-Kern als reine C-Bibliothek (ohne JUCE, ohne GUI).
# Die Engine-/Codec-Quellen sind Kopien aus SPARTA; gegenueber P1 wurden
# ausschliesslich Includes und FFT-Aufrufnamen auf pl_fft_* umgestellt.
# ---------------------------------------------------------------------------
add_library(pl_dsp STATIC
    src/dsp/pl_simd_math.c
    src/dsp/sparta_pitch_shift.c
    src/dsp/pitch_shifter_codec.c
    src/dsp/pl_latency.c
    src/dsp/pl_mix.c
    src/dsp/pl_formant.c
    src/dsp/pl_voice_pool.c
    src/dsp/pl_psola.c
    src/dsp/pl_psync.c
    src/dsp/pl_wsola.c
    src/dsp/pl_multires.c
    src/dsp/pl_transient_bypass.c
    src/dsp/pl_beatbox_sep.c
    src/dsp/pl_lpc.c
    src/dsp/pl_poly_engine.c
    src/dsp/pl_poly_swap.c
    src/dsp/pl_humanize.c
    src/dsp/pl_output_gate.c
    third_party/md_malloc/md_malloc.c
)

target_include_directories(pl_dsp
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/kissfft
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/md_malloc
)

target_link_libraries(pl_dsp PUBLIC pl_fft)

if(PL_ENABLE_FORMANT_NN)
    # WP-75: Inferenzmodul (reines C11, Gewichte als generierter Header).
    # Die Definition gilt fuer alle Quellen von pl_dsp, damit pl_lpc.c den
    # zusaetzlichen Koeffizientenschritt einbindet.
    target_sources(pl_dsp PRIVATE src/dsp/pl_formant_nn.c)
    target_compile_definitions(pl_dsp PRIVATE PL_ENABLE_FORMANT_NN=1)
    set_source_files_properties(
        src/dsp/pl_formant_nn.c
        PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
    )
    message(STATUS "WP-75: neuronales Formant-Mapping aktiv (PL_ENABLE_FORMANT_NN=ON)")
else()
    message(STATUS "WP-75: neuronales Formant-Mapping aus (PL_ENABLE_FORMANT_NN=OFF)")
endif()

set_source_files_properties(
    src/dsp/pl_simd_math.c
    src/dsp/sparta_pitch_shift.c
    src/dsp/pitch_shifter_codec.c
    src/dsp/pl_formant.c
    src/dsp/pl_multires.c
    src/dsp/pl_beatbox_sep.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# P3: Analyse-Module als eigenstaendige C-Bibliothek (ohne JUCE).
# Reiner Analysepfad: greift NICHT in den Audio-Pfad ein.
# Hinweis: pl_analysis enthaelt seit WP-10 KEINE MIDI-Quellen mehr.
# ---------------------------------------------------------------------------
add_library(pl_analysis STATIC
    src/analysis/pl_pitch_detect.c
    src/analysis/pl_reference_track.c
)

target_include_directories(pl_analysis
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/analysis
)

target_link_libraries(pl_analysis PUBLIC pl_fft m)

set_source_files_properties(
    src/analysis/pl_pitch_detect.c
    src/analysis/pl_reference_track.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# P4/P5: MIDI-Module als eigene C-Bibliothek (ohne JUCE).
# pl_midi_out.h inkludiert pl_pitch_detect.h, daher oeffentlich gegen
# pl_analysis linken (Header aus src/analysis werden von pl_midi gebraucht).
# ---------------------------------------------------------------------------
add_library(pl_midi STATIC
    src/midi/pl_midi_out.c
    src/midi/pl_midi_delay.c
    src/midi/pl_factor_resolver.c
    src/midi/pl_factor_source.c
    src/midi/pl_factor_chain.c
    src/midi/pl_bend.c
)

target_include_directories(pl_midi
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/midi
)

target_link_libraries(pl_midi PUBLIC pl_analysis)

set_source_files_properties(
    src/midi/pl_midi_out.c
    src/midi/pl_midi_delay.c
    src/midi/pl_factor_resolver.c
    src/midi/pl_factor_source.c
    src/midi/pl_factor_chain.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# WP-42: Gemeinsamer Engine-Vertrag (PL_Engine) ueber Codec/Poly/Swap.
# Reines C11. Die Adapter sind nicht-besitzende Views; sie leiten 1:1 an die
# Module weiter. pl_engine linkt pl_dsp (Codec/Poly/Swap) und pl_midi (Event-
# Typ PL_MidiInEvent), damit die Adapter die Events anwenden koennen.
# ---------------------------------------------------------------------------
add_library(pl_engine STATIC
    src/dsp/pl_engine.c
)

target_link_libraries(pl_engine PUBLIC pl_dsp pl_midi)

target_include_directories(pl_engine
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
)

set_source_files_properties(
    src/dsp/pl_engine.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# WP-81a: Diatonisches Harmonie-Modul als eigenstaendige C11-Bibliothek.
# Reines C11, generisches 12-Bit-Pitch-Class-Gitter (WP-81b-faehig).
# ---------------------------------------------------------------------------
add_library(pl_harmony STATIC
    src/core/pl_harmony.c
)

target_include_directories(pl_harmony
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
    ${CMAKE_CURRENT_SOURCE_DIR}/src/dsp
)

target_link_libraries(pl_harmony PUBLIC m)

set_source_files_properties(
    src/core/pl_harmony.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# WP-81b: Live-MIDI-Akkorderkennung als eigenstaendige C11-Bibliothek.
# Reines C11, keine Host-Abhaengigkeit, kein Audio-Thread-Alloc.
# ---------------------------------------------------------------------------
add_library(pl_chord_detect STATIC
    src/core/pl_chord_detect.c
)

target_include_directories(pl_chord_detect
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)

set_source_files_properties(
    src/core/pl_chord_detect.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# WP-20: Parameter-Deskriptor als eigenstaendige C-Bibliothek (ohne JUCE).
# Reines C11, statische Tabelle als einzige Parameter-Wahrheit.
# ---------------------------------------------------------------------------
add_library(pl_params STATIC
    src/core/pl_params.c
)

target_include_directories(pl_params
PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)

set_source_files_properties(
    src/core/pl_params.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# WP-30.1: Host-neutrale Instanz (Orchestrierung aus PluginProcessor.cpp).
# Reines C11; bindet Parameter, DSP, Analyse und MIDI zusammen. Der JUCE-
# Adapter wird zum Uebersetzer.
# ---------------------------------------------------------------------------
add_library(pl_instance STATIC
    src/core/pl_instance.c
    src/core/pl_router.c
)

target_link_libraries(pl_instance PUBLIC pl_dsp pl_analysis pl_midi pl_params
                                      pl_harmony pl_chord_detect pl_engine)

set_source_files_properties(
    src/core/pl_instance.c
    src/core/pl_router.c
    PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

# ---------------------------------------------------------------------------
# pl_core: Aggregat-Target (INTERFACE) ueber die Kern-Bibliotheken.
# pl_routing entsteht erst mit WP-43.
# ---------------------------------------------------------------------------
add_library(pl_core INTERFACE)
target_link_libraries(pl_core INTERFACE pl_dsp pl_analysis pl_midi pl_params
                                       pl_harmony pl_chord_detect pl_instance
                                       pl_engine)

# ---------------------------------------------------------------------------
# Paket I: DPF-Adapter (CLAP/LV2/VST3/Standalone) + Dear-ImGui-Shell.
# Nur bei PL_WITH_DPF=ON; der C-Kern und die JUCE-Targets bleiben unberuehrt.
# ---------------------------------------------------------------------------
if(PL_WITH_DPF)
    add_subdirectory(hosts/dpf)
endif()

# ---------------------------------------------------------------------------
# WP-75: Offline-Dataset-Generator (Feature-Extraktion / Target-Definition).
# Default AUS, damit `make` und `make test` unveraendert bleiben. Baut ohne
# JUCE (PL_WITH_JUCE=OFF) und ohne neue Abhaengigkeiten.
# ---------------------------------------------------------------------------
option(PL_BUILD_DATASET_GEN "Offline-Dataset-Generator (tools/) bauen" OFF)

if(PL_BUILD_DATASET_GEN)
    find_package(Threads REQUIRED)

    add_library(pl_wav_reader STATIC
        tools/pl_wav.c
    )
    target_include_directories(pl_wav_reader
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/tools
    )
    target_link_libraries(pl_wav_reader PUBLIC m)

    set_source_files_properties(tools/pl_wav.c
        PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

    add_executable(pl_dataset_gen
        tools/pl_dataset_gen.c
    )
    target_link_libraries(pl_dataset_gen
    PRIVATE
        pl_wav_reader
        pl_core
        Threads::Threads
    )
    target_compile_options(pl_dataset_gen PRIVATE -Wall -Wextra)
endif()

# ---------------------------------------------------------------------------
# Plugin (nur mit JUCE und mindestens einem Format)
# ---------------------------------------------------------------------------
if(PL_WITH_JUCE AND PL_FORMATS)
    juce_add_plugin(pitchlab
        VERSION                     ${PROJECT_VERSION}
        BUNDLE_ID                   net.goeddel.pitchlab
        COMPANY_NAME                "Nicolas Göddel"
        IS_SYNTH                    FALSE
        NEEDS_MIDI_INPUT            TRUE
        NEEDS_MIDI_OUTPUT           TRUE
        IS_MIDI_EFFECT              FALSE
        EDITOR_WANTS_KEYBOARD_FOCUS FALSE
        COPY_PLUGIN_AFTER_BUILD     FALSE
        PLUGIN_MANUFACTURER_CODE    Plab
        PLUGIN_CODE                 PitL
        FORMATS                     ${PL_FORMATS}
        PRODUCT_NAME                "${PL_PLUGIN_NAME}"
        PLUGIN_NAME                 "${PL_PLUGIN_NAME}"
        LV2URI                      "https://goeddel.net/plugins/pitchlab"
        VST3_CATEGORIES             Fx
    )

    # -----------------------------------------------------------------------
    # LV2: Einheiten deklarieren. Der JUCE-LV2-Wrapper schreibt fuer Parameter-
    # objekte keine units:unit; dieser Post-Build-Schritt ergaenzt idempotent
    # `units:unit units:semitone12TET` fuer plug:pitchSemitones. (carrierLevel
    # wurde mit WP-25 entfernt; der Patch ist fuer nicht vorhandene Parameter
    # ein No-op.) Wertebereiche stammen direkt aus den Parametern. Der Schritt
    # laeuft nur, wenn LV2 tatsaechlich in PL_FORMATS enthalten ist (und das
    # Target existiert).
    # -----------------------------------------------------------------------
    if(PL_PYTHON3 AND "LV2" IN_LIST PL_FORMATS AND TARGET pitchlab_LV2)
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
        src/gui/SpectrumAnalyzer.h
        src/gui/SpectrumAnalyzer.cpp
    )

    # WP-20 Teil B: applyParameter() schaltet bewusst ohne `default:` ueber
    # PL_ParamId. -Wswitch nur fuer diese TU (nicht die JUCE-Module), damit ein
    # nicht behandelter Parameter als Warnung sichtbar wird.
    set_source_files_properties(src/PluginProcessor.cpp
        PROPERTIES COMPILE_OPTIONS "-Wswitch")

    target_include_directories(pitchlab
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gui
        ${PL_BUILDINFO_DIR}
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
        pl_core
        juce::juce_audio_plugin_client
        juce::juce_audio_utils
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
    )
elseif(PL_WITH_JUCE AND NOT PL_FORMATS)
    message(STATUS
        "PL_FORMATS ist leer: kein Plugin-Target; der C-Kern (pl_core) baut weiterhin.")
endif()

# ---------------------------------------------------------------------------
# Headless-Tests (Standard AUS). Enthaelt das portierte SPARTA-Harness und
# den A/B-Null-Test (SPARTA-Engine vs. kopierte Engine).
# ---------------------------------------------------------------------------
option(PL_BUILD_TESTS "Build headless pitchlab tests" OFF)

if(PL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
