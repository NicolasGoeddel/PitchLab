cmake_minimum_required(VERSION 3.22)

# Single source of truth for the project version (SemVer MAJOR.MINOR.PATCH;
# each component must fit uint8_t 0..255 for DPF's d_version()).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" _pl_version_raw)
string(STRIP "${_pl_version_raw}" _pl_version)
project(pitchlab VERSION ${_pl_version} LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Cross-platform build settings: libm is a separate library on Unix-like
# systems (MinGW also accepts -lm); warning flags are GCC/Clang only.
if(UNIX OR MINGW)
    set(PL_MATH_LIB m)
else()
    set(PL_MATH_LIB "")
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(PL_WARN_FLAGS "-Wall;-Wextra")
else()
    set(PL_WARN_FLAGS "")
endif()

if(MINGW)
    # Statically link the MinGW runtime (libgcc, libstdc++, libwinpthread)
    # into every executable and plugin module so the Windows bundles have no
    # external MSYS2 DLL dependencies. Windows system DLLs (kernel32,
    # ucrtbase, opengl32, ...) remain dynamically linked.
    add_link_options(-static -static-libgcc -static-libstdc++)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "" FORCE)
endif()

# Zentraler Plugin-/Produktname: eine Umbenennung ist damit eine Zeile.
set(PL_PLUGIN_NAME "PitchLab" CACHE STRING "Plugin- und Produktname")

# ---------------------------------------------------------------------------
# WP-10: Build-Optionen. Der C-Kern ist host-unabhaengig konfigurierbar und
# baubar; der DPF-Adapter ist separat waehlbar.
# ---------------------------------------------------------------------------

# PL_WITH_DPF: DISTRHO-Plugin-Framework-Adapter unter hosts/dpf.
# Default ON: ein gewoehnlicher Build erzeugt das PitchLab-Plugin
# (CLAP/LV2/VST3/Standalone) aus dem C11-Kern. Ein reiner Kern-Build ohne
# DPF/OpenGL uebergibt explizit -DPL_WITH_DPF=OFF. Formate entsprechen den
# dpf_add_plugin-Zielnamen.
option(PL_WITH_DPF "DPF-Adapter bauen (CLAP/LV2/VST3/Standalone)" ON)
set(PL_DPF_FORMATS "clap;lv2;vst3;jack" CACHE STRING
    "DPF-Plugin-Formate (dpf_add_plugin TARGETS)")
set(PL_DPF_UI "lab" CACHE STRING
    "DPF UI frontend directory suffix under hosts/dpf/ui_<name> (e.g. lab, minimal)")

# PL_ENABLE_FORMANT_NN (WP-75): schaltet das neuronale Formant-Mapping im
# LPC-Pfad ein. Die Gewichte liegen als generierter Header in
# src/dsp/pl_formant_weights.h (erzeugt von pitchlab-export-weights). Bei OFF
# (Default) wird pl_formant_nn.c gar nicht gebaut und der Koeffizientenpfad
# bleibt bit-identisch zum Bestand; A/B-Vergleich = zwei Builds.
option(PL_ENABLE_FORMANT_NN "Neuronales Formant-Mapping (WP-75) im LPC-Pfad aktivieren" OFF)
option(PL_ENABLE_COVERAGE "Enable gcov/gcovr code coverage instrumentation for core targets" OFF)
option(PL_ENABLE_RTSAN "Enable Clang RealtimeSanitizer (RTSan) on audio paths" OFF)

if(PL_ENABLE_RTSAN)
    set(_pl_rtsan_ok FALSE)
    if(CMAKE_C_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
       AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "20.0")
        set(_pl_rtsan_ok TRUE)
    elseif(CMAKE_C_COMPILER_ID STREQUAL "AppleClang" AND CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang"
           AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "17.0")
        set(_pl_rtsan_ok TRUE)
    endif()
    if(NOT _pl_rtsan_ok)
        message(FATAL_ERROR "PL_ENABLE_RTSAN=ON requires Clang >= 20 or AppleClang >= 17.")
    endif()
    add_compile_definitions(PL_ENABLE_RTSAN=1)
    add_compile_options(-fsanitize=realtime -fno-omit-frame-pointer)
    add_link_options(-fsanitize=realtime)
    set(PL_RT_CHECK OFF CACHE BOOL "Disabled automatically when PL_ENABLE_RTSAN=ON" FORCE)
    message(STATUS "Clang RealtimeSanitizer (RTSan) enabled; forcing PL_RT_CHECK=OFF.")
endif()

# DPF + Dear ImGui als git-Submodule unter third_party. Abweichende Pfade
# sind ueber -DDPF_PATH=... / -DIMGUI_PATH=... moeglich.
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
#define PL_BUILD_VERSION       \"${PL_BUILD_VERSION}\"
#define PL_BUILD_VERSION_MAJOR ${PROJECT_VERSION_MAJOR}
#define PL_BUILD_VERSION_MINOR ${PROJECT_VERSION_MINOR}
#define PL_BUILD_VERSION_PATCH ${PROJECT_VERSION_PATCH}
#define PL_BUILD_GIT_HASH      \"${PL_BUILD_GIT_HASH}\"
#define PL_BUILD_GIT_DIRTY     ${PL_BUILD_GIT_DIRTY}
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

# Python3 wird fuer die Quelltext-Tests (ui_param_coverage,
# core_include_hygiene, parameters_doc_up_to_date) benoetigt. Unabhaengig vom
# Host-Adapter ermitteln, damit der reine Kern-Build (PL_WITH_DPF=OFF) laeuft.
find_program(PL_PYTHON3 NAMES python3 python)

# ---------------------------------------------------------------------------
# P2: SAF vollstaendig entkoppelt. Kein add_subdirectory SAF, kein
# SAF_PERFORMANCE_LIB, kein openblas/lapacke. Die FFT kommt aus der
# vendorten KissFFT-Kopie ueber den lokalen Adapter pl_fft.c.
# ---------------------------------------------------------------------------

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

target_link_libraries(pl_fft PUBLIC ${PL_MATH_LIB})

set_source_files_properties(
    src/dsp/pl_fft.c
    src/dsp/pl_fft_simd.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# DSP-Kern als reine C-Bibliothek (ohne Host, ohne GUI).
# Die Engine-/Codec-Quellen sind Kopien aus SPARTA; gegenueber P1 wurden
# ausschliesslich Includes und FFT-Aufrufnamen auf pl_fft_* umgestellt.
# ---------------------------------------------------------------------------
add_library(pl_dsp STATIC
    src/dsp/pl_simd_math.c
    src/dsp/sparta_pitch_shift.c
    src/dsp/pl_latency.c
    src/dsp/pl_mix.c
    src/dsp/pl_formant.c
    src/dsp/pl_voice_pool.c
    src/dsp/pl_voice_pool_alloc.c
    src/dsp/pl_voice_pool_unison.c
    src/dsp/pl_voice_pool_tick.c
    src/dsp/pl_psola.c
    src/dsp/pl_psync.c
    src/dsp/pl_wsola.c
    src/dsp/pl_multires.c
    src/dsp/pl_transient_bypass.c
    src/dsp/pl_beatbox_sep.c
    src/dsp/pl_lpc.c
    src/dsp/pl_lpc_shared.c
    src/dsp/pl_lpc_synth.c
    src/dsp/pl_voice_char.c
    src/dsp/pl_engine_params.c
    src/dsp/pl_poly_engine.c
    src/dsp/pl_poly_engine_params.c
    src/dsp/pl_poly_engine_pitch.c
    src/dsp/pl_poly_engine_process.c
    src/dsp/pl_poly_swap.c
    src/dsp/pl_poly_swap_params.c
    src/dsp/pl_poly_swap_diag.c
    src/dsp/pl_freeze.c
    src/dsp/pl_humanize.c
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
    message(STATUS "WP-75: neuronales Formant-Mapping aktiv (PL_ENABLE_FORMANT_NN=ON)")
else()
    message(STATUS "WP-75: neuronales Formant-Mapping aus (PL_ENABLE_FORMANT_NN=OFF)")
endif()

# B6: -Wall -Wextra fuer ALLE eigenen DSP-Quellen (nicht third_party/md_malloc).
set_source_files_properties(
    src/dsp/pl_simd_math.c
    src/dsp/sparta_pitch_shift.c
    src/dsp/pl_latency.c
    src/dsp/pl_mix.c
    src/dsp/pl_formant.c
    src/dsp/pl_voice_pool.c
    src/dsp/pl_voice_pool_alloc.c
    src/dsp/pl_voice_pool_unison.c
    src/dsp/pl_voice_pool_tick.c
    src/dsp/pl_psola.c
    src/dsp/pl_psync.c
    src/dsp/pl_wsola.c
    src/dsp/pl_multires.c
    src/dsp/pl_transient_bypass.c
    src/dsp/pl_beatbox_sep.c
    src/dsp/pl_lpc.c
    src/dsp/pl_lpc_shared.c
    src/dsp/pl_lpc_synth.c
    src/dsp/pl_voice_char.c
    src/dsp/pl_engine_params.c
    src/dsp/pl_poly_engine.c
    src/dsp/pl_poly_engine_params.c
    src/dsp/pl_poly_engine_pitch.c
    src/dsp/pl_poly_engine_process.c
    src/dsp/pl_poly_swap.c
    src/dsp/pl_poly_swap_params.c
    src/dsp/pl_poly_swap_diag.c
    src/dsp/pl_freeze.c
    src/dsp/pl_humanize.c
    src/dsp/pl_formant_nn.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# P3: Analyse-Module als eigenstaendige C-Bibliothek (ohne Host).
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

target_link_libraries(pl_analysis PUBLIC pl_fft ${PL_MATH_LIB})

set_source_files_properties(
    src/analysis/pl_pitch_detect.c
    src/analysis/pl_reference_track.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# P4/P5: MIDI-Module als eigene C-Bibliothek (ohne Host).
# pl_midi_out.h inkludiert pl_pitch_detect.h, daher oeffentlich gegen
# pl_analysis linken (Header aus src/analysis werden von pl_midi gebraucht).
# ---------------------------------------------------------------------------
add_library(pl_midi STATIC
    src/midi/pl_midi_out.c
    src/midi/pl_midi_delay.c
    src/midi/pl_mpe_out.c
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
    src/midi/pl_mpe_out.c
    src/midi/pl_bend.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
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

target_link_libraries(pl_harmony PUBLIC ${PL_MATH_LIB})

set_source_files_properties(
    src/core/pl_harmony.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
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
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# WP-20: Parameter-Deskriptor als eigenstaendige C-Bibliothek (ohne Host).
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
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# WP-30.1: Host-neutrale Instanz (die Orchestrierung selbst).
# Reines C11; bindet Parameter, DSP, Analyse und MIDI zusammen. Die
# Host-Adapter (hosts/dpf) werden zu reinen Uebersetzern.
# ---------------------------------------------------------------------------
add_library(pl_instance STATIC
    src/core/pl_instance.c
    src/core/pl_instance_params.c
    src/core/pl_instance_process.c
    src/core/pl_instance_state.c
    src/core/pl_router.c
)

target_link_libraries(pl_instance PUBLIC pl_dsp pl_analysis pl_midi pl_params
                                      pl_harmony pl_chord_detect)

set_source_files_properties(
    src/core/pl_instance.c
    src/core/pl_instance_params.c
    src/core/pl_instance_process.c
    src/core/pl_instance_state.c
    src/core/pl_router.c
    PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}"
)

# ---------------------------------------------------------------------------
# pl_core: Aggregat-Target (INTERFACE) ueber die Kern-Bibliotheken.
# pl_routing entsteht erst mit WP-43.
# ---------------------------------------------------------------------------
add_library(pl_core INTERFACE)
target_link_libraries(pl_core INTERFACE pl_dsp pl_analysis pl_midi pl_params
                                       pl_harmony pl_chord_detect pl_instance)

if(PL_ENABLE_COVERAGE)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        foreach(_pl_cov_tgt IN ITEMS pl_fft pl_dsp pl_analysis pl_midi
                                     pl_harmony pl_chord_detect pl_params pl_instance)
            target_compile_options(${_pl_cov_tgt} PRIVATE --coverage -g)
            target_link_options(${_pl_cov_tgt} INTERFACE --coverage)
        endforeach()
        message(STATUS "PitchLab code coverage enabled (PL_ENABLE_COVERAGE=ON)")
    else()
        message(WARNING "PL_ENABLE_COVERAGE=ON is only supported on GCC/Clang")
    endif()
endif()

# ---------------------------------------------------------------------------
# Paket I: DPF-Adapter (CLAP/LV2/VST3/Standalone) + Dear-ImGui-Shell.
# Nur bei PL_WITH_DPF=ON; der C-Kern baut in jedem Fall.
# ---------------------------------------------------------------------------
if(PL_WITH_DPF)
    add_subdirectory(hosts/dpf)
endif()

# ---------------------------------------------------------------------------
# WP-75: Offline-Dataset-Generator (Feature-Extraktion / Target-Definition).
# Default AUS, damit `make` und `make test` unveraendert bleiben. Baut ohne
# Host-Adapter (PL_WITH_DPF=OFF) und ohne neue Abhaengigkeiten.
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
    target_link_libraries(pl_wav_reader PUBLIC ${PL_MATH_LIB})

    set_source_files_properties(tools/pl_wav.c
        PROPERTIES COMPILE_OPTIONS "${PL_WARN_FLAGS}")

    add_executable(pl_dataset_gen
        tools/pl_dataset_gen.c
    )
    target_link_libraries(pl_dataset_gen
    PRIVATE
        pl_wav_reader
        pl_core
        Threads::Threads
    )
    target_compile_options(pl_dataset_gen PRIVATE ${PL_WARN_FLAGS})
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
