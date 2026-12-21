# Headless-Tests fuer PitchLab (P1 + P2).
#
# Aktivierung ueber die Top-Level-Option:
#   cmake -S . -B build -DPL_BUILD_TESTS=ON
#   cmake --build build --parallel
#   ctest --test-dir build --output-on-failure
#
# WICHTIG (P2): Die Produktions-Targets linken KEIN SAF mehr. SAF wird hier
# ausschliesslich als *Referenz-Backend* fuer den A/B-Null-Test gebaut
# (altes saf_fft_* vs. neues pl_fft_*). Damit bleibt die Referenz
# reproduzierbar, ohne dass OpenBLAS/LAPACKE in die Plugin-Artefakte gelangen.
#
# WP-10: Die Kern-Module sind getrennt (pl_dsp / pl_analysis / pl_midi, gebuendelt
# in pl_core). Tests, die MIDI-Header nutzen, linken pl_midi (das oeffentlich
# gegen pl_analysis linkt und so Header + Quellen bereitstellt).
# Referenz-Builds (SAF, pl_dsp_ref) sind ueber PL_BUILD_AB_NULL_TEST gated.

# ---------------------------------------------------------------------------
# Sichtbares SKIP fuer Tests, deren Referenzquellen/Targets fehlen.
# Der Test wird in ctest registriert, endet mit Exitcode 0 und markiert sich
# ueber SKIP_REGULAR_EXPRESSION als "Skipped" (nicht stilles Fehlen, kein Fail).
# ---------------------------------------------------------------------------
function(pl_add_skipped_test name reason)
    add_test(NAME ${name}
        COMMAND "${CMAKE_COMMAND}" -E echo "SKIP: ${reason}")
    set_tests_properties(${name} PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:")
endfunction()

# ---------------------------------------------------------------------------
# SAF nur fuer das Test-Referenz-Target (NICHT im Produktions-Build).
# Liegt als git-Submodul unter third_party/Spatial_Audio_Framework; ein
# abweichender Pfad ist ueber -DPL_SAF_DIR=... moeglich.
# ---------------------------------------------------------------------------
set(PL_SAF_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/Spatial_Audio_Framework"
    CACHE PATH "Pfad zu Spatial_Audio_Framework (SAF, nur Test-Referenz)")

# Unveraenderte SPARTA-Originalquelle fuer den A/B-Null-Test. Als Vendorkopie
# im Projekt (third_party/sparta_pitch_shifter), damit der Test ohne externes
# SPARTA-Checkout konfigurierbar bleibt. Ein abweichender Pfad ist ueber
# -DPL_SPARTA_DSP_DIR=... moeglich.
set(PL_SPARTA_DSP_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sparta_pitch_shifter"
    CACHE PATH "Pfad zur SPARTA-Referenz-DSP (nur A/B-Null-Referenz)")

# Referenz-Builds nur, wenn gewuenscht UND die Quellen vorhanden sind.
set(PL_HAVE_AB_NULL_REF FALSE)
if(PL_BUILD_AB_NULL_TEST)
    if(EXISTS "${PL_SAF_DIR}/CMakeLists.txt"
       AND EXISTS "${PL_SPARTA_DSP_DIR}/sparta_pitch_shift.c")
        set(PL_HAVE_AB_NULL_REF TRUE)
    else()
        message(STATUS
            "A/B-Null-Referenzquellen fehlen (SAF oder SPARTA-Vendorkopie): "
            "ab_null/latency_matrix werden sichtbar uebersprungen.")
    endif()
else()
    message(STATUS
        "PL_BUILD_AB_NULL_TEST=OFF: Referenz-Builds (SAF/pl_dsp_ref) entfallen; "
        "ab_null/latency_matrix werden sichtbar uebersprungen.")
endif()

if(PL_HAVE_AB_NULL_REF)
    set(SAF_PERFORMANCE_LIB "SAF_USE_OPEN_BLAS_AND_LAPACKE" CACHE STRING "" FORCE)
    set(SAF_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SAF_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SAF_ENABLE_SOFA_READER_MODULE OFF CACHE BOOL "" FORCE)
    add_subdirectory("${PL_SAF_DIR}" "${CMAKE_BINARY_DIR}/Spatial_Audio_Framework")

    # Referenz-Engine: exakt die SPARTA-Quelle (nutzt das alte saf_fft_*),
    # aber mit umbenannten Symbolen, damit sie im selben Testbinary neben der
    # PitchLab-Kopie (pl_fft_*) koexistieren kann.
    add_library(pl_dsp_ref STATIC
        "${PL_SPARTA_DSP_DIR}/sparta_pitch_shift.c"
    )

    target_include_directories(pl_dsp_ref
    PRIVATE
        "${PL_SPARTA_DSP_DIR}"
    )

    target_link_libraries(pl_dsp_ref PRIVATE saf)

    target_compile_options(pl_dsp_ref PRIVATE -Wall -Wextra)

    target_compile_definitions(pl_dsp_ref
    PRIVATE
        sparta_pitchShift_create=ref_sparta_pitchShift_create
        sparta_pitchShift_destroy=ref_sparta_pitchShift_destroy
        sparta_pitchShift_apply=ref_sparta_pitchShift_apply
        sparta_pitchShift_setSmoothingTimeSec=ref_sparta_pitchShift_setSmoothingTimeSec
        sparta_pitchShift_setBinAxisInterpolation=ref_sparta_pitchShift_setBinAxisInterpolation
        sparta_pitchShift_setOutputTrimDb=ref_sparta_pitchShift_setOutputTrimDb
        sparta_pitchShift_resetFactor=ref_sparta_pitchShift_resetFactor
        sparta_pitchShift_getSmoothedFactor=ref_sparta_pitchShift_getSmoothedFactor
        sparta_pitchShift_debug_maxAbsSumPhase=ref_sparta_pitchShift_debug_maxAbsSumPhase
    )
endif()

# ---------------------------------------------------------------------------
# TEMPORAER DEAKTIVIERT: engine_stability (T1-T7, portiertes SPARTA-Harness
# gegen das neue pl_fft_*).
#
# Grund: Die Laufzeit dieses Langlaufs (Groessenordnung 2 Minuten im Release,
# mehrere Minuten unter ASan/UBSan) ist fuer den taeglichen Arbeitsfluss zu
# hoch. Die Quelldatei tests/engine_stability_test.c bleibt ABSICHTLICH
# vollstaendig erhalten und gepflegt; deaktiviert sind per Default nur das
# Build-Target und der ctest-Eintrag.
#
# Reaktivierung: am Ende der Roadmap bzw. mit WP-34 (RT-Haertung und
# Ueberlastverhalten, siehe ROADMAP.md). Aktivieren mit
#   -DPL_ENABLE_ENGINE_STABILITY_TEST=ON
# ---------------------------------------------------------------------------
option(PL_ENABLE_ENGINE_STABILITY_TEST
    "Build/registriere engine_stability (T1-T7); temporaer aus (Laufzeit)" OFF)

if(PL_ENABLE_ENGINE_STABILITY_TEST)
    add_executable(pl_engine_stability_test
        engine_stability_test.c
    )

    target_link_libraries(pl_engine_stability_test
    PRIVATE
        pl_dsp
        m
    )

    target_compile_options(pl_engine_stability_test PRIVATE -Wall -Wextra)

    add_test(NAME engine_stability COMMAND pl_engine_stability_test)
else()
    message(STATUS
        "engine_stability: temporaer deaktiviert (Laufzeit); "
        "Quelle tests/engine_stability_test.c bleibt erhalten")
endif()

# A/B-Null-Test: SPARTA-Original-Engine (saf_fft_*) vs. PitchLab-Engine
# (pl_fft_*). Das ist der harte FFT-Austausch-Gate (<= -140 dBFS).
if(PL_HAVE_AB_NULL_REF)
    add_executable(pl_ab_null_test
        ab_null_test.c
    )

    target_link_libraries(pl_ab_null_test
    PRIVATE
        pl_dsp
        pl_dsp_ref
        saf
        m
    )

    target_compile_options(pl_ab_null_test PRIVATE -Wall -Wextra)

    add_test(NAME ab_null COMMAND pl_ab_null_test)
else()
    pl_add_skipped_test(ab_null
        "Referenzquellen fehlen (PL_BUILD_AB_NULL_TEST=OFF oder SAF/SPARTA nicht vorhanden)")
endif()

# ---------------------------------------------------------------------------
# P3: Detection-Tests D1-D5 (gegen pl_analysis, ohne Host/SAF).
# ---------------------------------------------------------------------------
add_executable(pl_detection_test detection_test.c)

target_link_libraries(pl_detection_test PRIVATE pl_midi m)
target_compile_options(pl_detection_test PRIVATE -Wall -Wextra)
add_test(NAME detection COMMAND pl_detection_test)

# ---------------------------------------------------------------------------
# P4: MIDI-Out-Tests M1-M4 + Latenz-Ring (gegen pl_midi).
# ---------------------------------------------------------------------------
add_executable(pl_midi_test midi_test.c)

target_link_libraries(pl_midi_test PRIVATE pl_midi m)
target_compile_options(pl_midi_test PRIVATE -Wall -Wextra)
add_test(NAME midi_out COMMAND pl_midi_test)

# Note-Off-Garantie + Velocity (N1-N7).
add_executable(pl_midi_out_test2 midi_out_test2.c)

target_link_libraries(pl_midi_out_test2 PRIVATE pl_midi m)
target_compile_options(pl_midi_out_test2 PRIVATE -Wall -Wextra)
add_test(NAME midi_out2 COMMAND pl_midi_out_test2)

# ---------------------------------------------------------------------------
# P5: MIDI-In monophon (I1-I7) gegen pl_midi + Engine (pl_dsp) fuer
# Glide-/Smoothing-Nachweise.
# ---------------------------------------------------------------------------
add_executable(pl_midi_in_test midi_in_test.c)

target_link_libraries(pl_midi_in_test PRIVATE pl_midi pl_dsp m)
target_compile_options(pl_midi_in_test PRIVATE -Wall -Wextra)
add_test(NAME midi_in COMMAND pl_midi_in_test)

# ---------------------------------------------------------------------------
# Regressionsgate: Audiolatenz bleibt 3200 (Analyse-/MIDI-Pfad additiv).
# ---------------------------------------------------------------------------
add_executable(pl_latency_test latency_test.c)

target_link_libraries(pl_latency_test PRIVATE pl_dsp m)
target_compile_options(pl_latency_test PRIVATE -Wall -Wextra)
add_test(NAME latency COMMAND pl_latency_test)

# ---------------------------------------------------------------------------
# Latenz-Audit (L1): systematische Impulsantwort-Messung ueber die volle
# Matrix (FFT x Oversampling x Modus x Kanaele) und Abgleich gegen die
# gemeldete Latenz. Misst zusaetzlich die unveraenderte Original-Engine
# (pl_dsp_ref) hinter einem 128er-Frame-Wrapper -> benoetigt die Referenz-Builds.
# ---------------------------------------------------------------------------
if(PL_HAVE_AB_NULL_REF)
    add_executable(pl_latency_matrix_test latency_matrix_test.c)

    target_link_libraries(pl_latency_matrix_test PRIVATE pl_dsp pl_midi pl_dsp_ref saf m)
    target_compile_options(pl_latency_matrix_test PRIVATE -Wall -Wextra)
    # Golden-Datei der gemeldeten Latenz (versioniert, textbasiert). Der Test
    # liest sie im Normalfall; Regenerierung nur explizit mit
    #   PL_UPDATE_BASELINES=1 ./pl_latency_matrix_test
    target_compile_definitions(pl_latency_matrix_test PRIVATE
        PL_LATENCY_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/baseline/latency_matrix.txt")
    add_test(NAME latency_matrix COMMAND pl_latency_matrix_test)
else()
    pl_add_skipped_test(latency_matrix
        "Referenzquellen fehlen (PL_BUILD_AB_NULL_TEST=OFF oder SAF/SPARTA nicht vorhanden)")
endif()

# ---------------------------------------------------------------------------
# WP-01 Teil B: Deterministischer Offline-Render-Harness. Rendert vier
# Szenarien der heute vorhandenen Signalkette (Codec-Mono, Poly/MIDI,
# Gate) mit den festen Blockgroessen 1/64/512/1024 und einem festen
# Seed. Prueft (a) Determinismus durch zwei Laeufe im selben Prozess
# (Bit-Hash, harte Schwelle) und (b) den Golden-Vergleich von RMS/Peak/Mittel
# mit dokumentierter Toleranz plus exaktem Hash.
# Golden-Datei: tests/baseline/offline_render.txt. Regenerierung nur explizit
#   PL_UPDATE_BASELINES=1 ./pl_offline_render_test
# ---------------------------------------------------------------------------
add_executable(pl_offline_render_test offline_render_test.c)

target_link_libraries(pl_offline_render_test PRIVATE pl_dsp pl_midi m)
target_compile_options(pl_offline_render_test PRIVATE -Wall -Wextra)
target_compile_definitions(pl_offline_render_test PRIVATE
    PL_OFFLINE_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/baseline/offline_render.txt")
add_test(NAME offline_render COMMAND pl_offline_render_test)

# ---------------------------------------------------------------------------
# P6: Polyphonie/Harmonisierung (P1-P6) gegen pl_dsp (Engine + Voice-Pool).
# ---------------------------------------------------------------------------
add_executable(pl_poly_test poly_test.c)

target_link_libraries(pl_poly_test PRIVATE pl_dsp m)
target_compile_options(pl_poly_test PRIVATE -Wall -Wextra)
add_test(NAME poly COMMAND pl_poly_test)

# CPU-Benchmark (kein Pass/Fail; gibt Messwerte aus).
add_executable(pl_poly_bench poly_bench.c)

target_link_libraries(pl_poly_bench PRIVATE pl_dsp m)
target_compile_options(pl_poly_bench PRIVATE -Wall -Wextra)
add_test(NAME poly_bench COMMAND pl_poly_bench)

# ---------------------------------------------------------------------------
# Idle-Skip / Prime-on-Activate der Poly-Stimmen (P1-P6): reine IDLE-Stimmen
# werden uebersprungen, reaktivierte Stimmen budgetiert vorgeprimt.
# ---------------------------------------------------------------------------
add_executable(pl_poly_idle_test poly_idle_test.c)

target_link_libraries(pl_poly_idle_test PRIVATE pl_dsp m)
target_compile_options(pl_poly_idle_test PRIVATE -Wall -Wextra)
add_test(NAME poly_idle COMMAND pl_poly_idle_test)

# ---------------------------------------------------------------------------
# Attack nach Pause: veralteter Pitch-Faktor (Oktav-Schutz vs. echten Neuanfang).
# ---------------------------------------------------------------------------
add_executable(pl_poly_attack_test poly_attack_test.c)

target_link_libraries(pl_poly_attack_test PRIVATE pl_dsp m)
target_compile_options(pl_poly_attack_test PRIVATE -Wall -Wextra)
add_test(NAME poly_attack COMMAND pl_poly_attack_test)

# ---------------------------------------------------------------------------
# P7: QA-Lifecycle-/Leak-Treiber fuer die Sanitizer-Laeufe (ASan/UBSan/TSan)
# und den Speicherleck-Check (create/destroy, prepare/reset mehrfach,
# maxVoices-/Modus-Wechsel im Betrieb, MIDI-Delay-Remap).
# ---------------------------------------------------------------------------
add_executable(pl_lifecycle_test p7_lifecycle_test.c)

target_link_libraries(pl_lifecycle_test PRIVATE pl_dsp pl_midi m)
target_compile_options(pl_lifecycle_test PRIVATE -Wall -Wextra)
add_test(NAME lifecycle COMMAND pl_lifecycle_test)

# ---------------------------------------------------------------------------
# Mixer-/Routing-Tests X1-X3, X5-X7 (Dry latenzkompensiert, kein Loop,
# Spread auf beide Ausgaenge, pro-Stimme-Panning).
# ---------------------------------------------------------------------------
add_executable(pl_mixer_test mixer_test.c)

target_link_libraries(pl_mixer_test PRIVATE pl_dsp m)
target_compile_options(pl_mixer_test PRIVATE -Wall -Wextra)
add_test(NAME mixer COMMAND pl_mixer_test)

# ---------------------------------------------------------------------------
# Halbton-Umrechnung pitchSemitones -> Engine-Faktor (J1-J4).
# ---------------------------------------------------------------------------
add_executable(pl_semitones_test semitones_test.c)

target_link_libraries(pl_semitones_test PRIVATE pl_midi m)
target_compile_options(pl_semitones_test PRIVATE -Wall -Wextra)
add_test(NAME semitones COMMAND pl_semitones_test)

# ---------------------------------------------------------------------------
# Teil A: Poly-Re-Init an FFT-/Oversampling-Parameter (Q1-Q5) ueber den
# Swap-Layer (pl_poly_swap): Latenz je FFT-Groesse, klickfreier Austausch,
# Noten-Erhalt, mehrfaches Umschalten.
# ---------------------------------------------------------------------------
add_executable(pl_poly_reinit_test poly_reinit_test.c)

target_link_libraries(pl_poly_reinit_test PRIVATE pl_dsp m)
target_compile_options(pl_poly_reinit_test PRIVATE -Wall -Wextra)
add_test(NAME poly_reinit COMMAND pl_poly_reinit_test)

# ---------------------------------------------------------------------------
# WP-28: Mess-Harness fuer die Rekonfigurations-Last (Callback-Zeit Mittel/
# p99/Max fuer Block 64/128/256 im 4096<->1024-Zyklus mit 8 Noten). Weiche
# Report-Schwellen; harter Fail nur bei strukturellem Priming-Verstoss.
# ---------------------------------------------------------------------------
add_executable(pl_reconfigure_load_test reconfigure_load_test.c)

target_link_libraries(pl_reconfigure_load_test PRIVATE pl_dsp m)
target_compile_options(pl_reconfigure_load_test PRIVATE -Wall -Wextra)
add_test(NAME reconfigure_load COMMAND pl_reconfigure_load_test)

# ---------------------------------------------------------------------------
# Dual-Input / Reference-Semantik (R1-R8): zweiter Detektor, Referenz-Tracker,
# Faktor-/Hold-/Oktavschutz und Migration der alten pitchReference-Werte.
# ---------------------------------------------------------------------------
add_executable(pl_reference_test reference_test.c)

target_link_libraries(pl_reference_test PRIVATE pl_midi pl_dsp m)
target_compile_options(pl_reference_test PRIVATE -Wall -Wextra)
add_test(NAME reference COMMAND pl_reference_test)

# ---------------------------------------------------------------------------
# Quellmodus REFERENCE (Input 2) X1-X8: Faktor f0_2/f0_1, kein Stummschalten,
# Verlust-Hold, Bass-Bereich, MIDI ignoriert, State-Migration, UI-Zustand.
# ---------------------------------------------------------------------------
add_executable(pl_reference_mode_test reference_mode_test.c)

target_link_libraries(pl_reference_mode_test PRIVATE pl_midi pl_dsp m)
target_compile_options(pl_reference_mode_test PRIVATE -Wall -Wextra)
add_test(NAME reference_mode COMMAND pl_reference_mode_test)

# ---------------------------------------------------------------------------
# Problem 1 + Problem 3: Attack-Snap (A1-A5) und Fixed-Referenznote (C1-C2).
# ---------------------------------------------------------------------------
add_executable(pl_attack_test attack_test.c)

target_link_libraries(pl_attack_test PRIVATE pl_midi pl_dsp m)
target_compile_options(pl_attack_test PRIVATE -Wall -Wextra)
add_test(NAME attack COMMAND pl_attack_test)

# ---------------------------------------------------------------------------
# Problem 2: Stummschaltung ohne gehaltene MIDI-Note (B1-B5).
# ---------------------------------------------------------------------------
add_executable(pl_gate_test gate_test.c)

target_link_libraries(pl_gate_test PRIVATE pl_dsp pl_midi m)
target_compile_options(pl_gate_test PRIVATE -Wall -Wextra)
add_test(NAME gate COMMAND pl_gate_test)

# ---------------------------------------------------------------------------
# Regressionstests R2-R6: Mono-/Poly-Note-On-Snap, Pitch-Bend-Skalierung/
# -Glaettung/-Reset, Bend wirkungslos in FREE.
# ---------------------------------------------------------------------------
add_executable(pl_regression_test regression_test.c)

target_link_libraries(pl_regression_test PRIVATE pl_dsp pl_midi m)
target_compile_options(pl_regression_test PRIVATE -Wall -Wextra)
add_test(NAME regression COMMAND pl_regression_test)

# ---------------------------------------------------------------------------
# Problem 3 + U2: Fixed-Referenznote (C1-C2) und ComboBox-Auswahl (U2).
# ---------------------------------------------------------------------------
add_executable(pl_reference_note_test reference_note_test.c)

target_link_libraries(pl_reference_note_test PRIVATE pl_midi m)
target_compile_options(pl_reference_note_test PRIVATE -Wall -Wextra)
add_test(NAME reference_note COMMAND pl_reference_note_test)

# ---------------------------------------------------------------------------
# Pitch-Wheel-Reproduktion (Dokumentations-Punkt D): Resolver + PL_Bend ->
# Engine, Mono-Codec (M1) und Poly-Note (P1).
# ---------------------------------------------------------------------------
add_executable(pl_bend_repro_test bend_repro_test.c)

target_link_libraries(pl_bend_repro_test PRIVATE pl_dsp pl_midi m)
target_compile_options(pl_bend_repro_test PRIVATE -Wall -Wextra)
add_test(NAME bend_repro COMMAND pl_bend_repro_test)

# ---------------------------------------------------------------------------
# Tiefe-Toene-Detektion V1/V2/V5 (Zweipfad: kurzes + langes Fenster).
# ---------------------------------------------------------------------------
add_executable(pl_deep_pitch_test deep_pitch_test.c)

target_link_libraries(pl_deep_pitch_test PRIVATE pl_analysis m)
target_compile_options(pl_deep_pitch_test PRIVATE -Wall -Wextra)
add_test(NAME deep_pitch COMMAND pl_deep_pitch_test)

# CPU-Benchmark der Zweipfad-Detektion (kein Pass/Fail, gibt Messwerte aus).
add_executable(pl_detection_bench detection_bench.c)

target_link_libraries(pl_detection_bench PRIVATE pl_analysis m)
target_compile_options(pl_detection_bench PRIVATE -Wall -Wextra)
add_test(NAME detection_bench COMMAND pl_detection_bench)

# ---------------------------------------------------------------------------
# U1: UI-Parameterabgleich (registrierte Parameter vs. DPF-UI-Controls).
# Reiner Quelltext-Abgleich der DPF-UI-Dateien unter hosts/dpf, kein
# Build-Artefakt noetig.
# ---------------------------------------------------------------------------
if(PL_PYTHON3)
    add_test(NAME ui_param_coverage
        COMMAND "${PL_PYTHON3}"
                "${CMAKE_CURRENT_SOURCE_DIR}/ui_param_coverage.py")
endif()

# ---------------------------------------------------------------------------
# WP-10: Include-Grenzen der Core-Module mechanisch pruefen. Der Check
# verifiziert, dass src/dsp, src/analysis und src/midi keine Host-/DPF-
# /SDK-Includes enthalten und nur .c/.h sind (keine C++-Konstrukte).
# Laeuft unabhaengig von PL_WITH_DPF (reiner Kern-Build).
# ---------------------------------------------------------------------------
if(PL_PYTHON3)
    add_test(NAME core_include_hygiene
        COMMAND "${PL_PYTHON3}"
                "${CMAKE_CURRENT_SOURCE_DIR}/core_include_hygiene.py")
endif()

# ---------------------------------------------------------------------------
# WP-81a: Diatonisches Harmonie-Modul (Skalen, Voicings, Hysterese,
# Follow-Vibrato/Quantized, Randfaelle). Reines C11, ohne Host.
# Standardlabel "core" (siehe Label-Zuweisung unten).
# ---------------------------------------------------------------------------
add_executable(pl_harmony_test harmony_test.c)

# WP-92b: H21e laeuft end-to-end durch pl_instance (Scale/MIDI Chord).
target_link_libraries(pl_harmony_test PRIVATE pl_instance pl_harmony m)
target_compile_options(pl_harmony_test PRIVATE -Wall -Wextra)
add_test(NAME harmony_test COMMAND pl_harmony_test)

# ---------------------------------------------------------------------------
# WP-82: Voice-Humanizing (HM1-HM5). Reines C11, ohne Host.
# Standardlabel "core" (siehe Label-Zuweisung unten).
# ---------------------------------------------------------------------------
add_executable(pl_humanize_test humanize_test.c)

target_link_libraries(pl_humanize_test PRIVATE pl_dsp m)
target_compile_options(pl_humanize_test PRIVATE -Wall -Wextra)
add_test(NAME humanize_test COMMAND pl_humanize_test)

# ---------------------------------------------------------------------------
# WP-81b: Live-MIDI-Akkorderkennung + akkordbewusstes Voicing (C1-C4).
# Reines C11, ohne Host. Standardlabel "core" (siehe Label-Zuweisung unten).
# ---------------------------------------------------------------------------
add_executable(pl_chord_detect_test chord_detect_test.c)

target_link_libraries(pl_chord_detect_test PRIVATE pl_chord_detect pl_harmony m)
target_compile_options(pl_chord_detect_test PRIVATE -Wall -Wextra)
add_test(NAME chord_detect COMMAND pl_chord_detect_test)

# ---------------------------------------------------------------------------
# WP-20/WP-81a/81b: Parameter-Deskriptor (40 Parameter, IDs, Ranges, Defaults,
# Automatisierbarkeit, Choice-Reihenfolgen, fftSize/oversampling-Abbildung).
# Reines C, ohne Host. Standardlabel "core" (siehe Label-Zuweisung unten).
# ---------------------------------------------------------------------------
add_executable(pl_params_test params_test.c)

target_link_libraries(pl_params_test PRIVATE pl_params pl_dsp m)
target_compile_options(pl_params_test PRIVATE -Wall -Wextra)
add_test(NAME params_descriptor COMMAND pl_params_test)

# ---------------------------------------------------------------------------
# WP-21: Parameter-Vertrag. Die Golden-Datei wird aus dem Deskriptor erzeugt
# und byte-identisch verglichen (IDs, Typen, Bereiche, Defaults, Steps,
# Automatisierbarkeit, Ziel, Choice-Listen in Tabellenreihenfolge).
# Regenerierung nur explizit: PL_UPDATE_BASELINES=1 ./pl_params_contract_test
# ---------------------------------------------------------------------------
add_executable(pl_params_contract_test params_contract_test.c)

target_link_libraries(pl_params_contract_test PRIVATE pl_params m)
target_compile_options(pl_params_contract_test PRIVATE -Wall -Wextra)
target_compile_definitions(pl_params_contract_test PRIVATE
    PL_PARAMS_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/baseline/params_golden.txt")
add_test(NAME params_contract COMMAND pl_params_contract_test)

# ---------------------------------------------------------------------------
# WP-21: Doku-Drift-Check. Der Generator erzeugt den markierten Abschnitt in
# docs/PARAMETERS.md aus dem Deskriptor; bei Abweichung Fail mit Hinweis.
# ---------------------------------------------------------------------------
if(PL_PYTHON3)
    add_test(NAME parameters_doc_up_to_date
        COMMAND "${PL_PYTHON3}"
                "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/gen_parameters_doc.py"
                --check)
endif()

# ---------------------------------------------------------------------------
# WP-02: RT-Alloc-/Lock-Trap und Lastprofil.
#
# PL_RT_CHECK (Default ON, nur in diesem Test-Scope definiert) setzt fuer die
# beiden neuen Targets die GNU-ld-Wrap-Flags
#   -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free
# und definiert PL_RT_GUARD_USE_WRAP=1. PL_RT_CHECK=OFF baut dieselben Targets
# OHNE Trap (z. B. fuer ASan/TSan-Laeufe mit eigener Instrumentierung); dann
# meldet der Guard sich als inaktiv (pl_rt_guard_mechanism_available()==0) und
# der Selbsttest endet mit SKIP.
#
# Mechanismus/Plattform-Annahme (Linux/ELF, Linker mit --wrap) und Grenzen
# stehen im Dateikopf von tests/support/pl_rt_guard.h.
# ---------------------------------------------------------------------------
option(PL_RT_CHECK
   "RT-Guard: GNU ld --wrap fuer malloc/calloc/realloc/free (Linux/ELF)" ON)

set(PL_RT_GUARD_SRC "${CMAKE_CURRENT_SOURCE_DIR}/support/pl_rt_guard.c")

function(pl_add_rt_guard target)
   target_sources(${target} PRIVATE "${PL_RT_GUARD_SRC}")
   target_include_directories(${target}
       PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
   target_compile_options(${target} PRIVATE -Wall -Wextra)
   if(PL_RT_CHECK)
       target_compile_definitions(${target} PRIVATE PL_RT_GUARD_USE_WRAP=1)
       target_link_options(${target} PRIVATE
           "LINKER:--wrap=malloc"
           "LINKER:--wrap=calloc"
           "LINKER:--wrap=realloc"
           "LINKER:--wrap=free")
   else()
       message(STATUS
           "${target}: RT-Guard ohne Trap gebaut (PL_RT_CHECK=OFF)")
   endif()
endfunction()

# ---------------------------------------------------------------------------
# WP-46 Messpruefung: wiederverwendbare Pegelmessung im eingeschwungenen
# Zustand (tests/support/pl_level_probe.{h,c}). Reine Testhilfe: bestimmt das
# Auswertefenster aus gemeldeter Latenz, Poly-Einblendung (PL_WARMUP_MS),
# Faktor-Glide und Sicherheitsabstand, statt eine Fensterlaenge zu raten.
# Keine eigenen Targets/ctest-Eintraege; die Quelle wird den Targets
# zugeschlagen, die sie benutzen.
# ---------------------------------------------------------------------------
set(PL_LEVEL_PROBE_SRC "${CMAKE_CURRENT_SOURCE_DIR}/support/pl_level_probe.c")

function(pl_add_level_probe target)
    target_sources(${target} PRIVATE "${PL_LEVEL_PROBE_SRC}")
    target_include_directories(${target}
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
endfunction()

# Selbsttest der Trap: Allokation innerhalb erkannt, ausserhalb nicht,
# Zaehler/Reset, Lock-Hook, und der Guard selbst allokiert in der Region nicht.
add_executable(pl_rt_guard_test rt_guard_test.c)
target_link_libraries(pl_rt_guard_test PRIVATE m)
pl_add_rt_guard(pl_rt_guard_test)
add_test(NAME rt_guard COMMAND pl_rt_guard_test)

# WP-102: H27 prueft den Harmony-Pfad (pl_instance) mit dem RT-Guard.
pl_add_rt_guard(pl_harmony_test)

# WP-98: Per-Stimme-Formant-Humanizing (Vocoder-Cepstrum + SpecWarp512 +
# alle 5 Motoren + 16 Stimmen, inkl. RT-Allokations-Nachweis).
add_executable(pl_formant_humanize_test formant_humanize_test.c)
# WP-99e: FH5 laeuft durch die volle PL_Instance (MIDI Poly + Humanizer).
target_link_libraries(pl_formant_humanize_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_formant_humanize_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_formant_humanize_test)
add_test(NAME formant_humanize COMMAND pl_formant_humanize_test)

# ---------------------------------------------------------------------------
# WP-99: Multi-Voice Free ("Fixed Stack") & Unison-Chorus. FS1..FS4 decken
# 0-ms-Detektor-Sync, Slot-/Fill-Logik, symmetrisches Stereo-Panning und die
# Modusuebergaenge inklusive RT-Allokationsnachweis ab.
# ---------------------------------------------------------------------------
add_executable(pl_fixed_stack_test fixed_stack_test.c)
target_link_libraries(pl_fixed_stack_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_fixed_stack_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_fixed_stack_test)
add_test(NAME fixed_stack COMMAND pl_fixed_stack_test)

# ---------------------------------------------------------------------------
# WP-100: Unison-Doubling & Adaptive Voice-Fill (VU1..VU10): Off-Bit-Identitaet,
# feste 2x/3x/4x, Clone-First-Stealing, Fill-Debounce, Mono-Legato,
# Harmonizer-Expansion, Portamento-Paarung, Reconfigure-Swap, Humanize-Kopien
# und RT-/Stress-Nachweis.
# ---------------------------------------------------------------------------
add_executable(pl_voice_unison_test voice_unison_test.c)
target_link_libraries(pl_voice_unison_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_voice_unison_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_voice_unison_test)
add_test(NAME voice_unison COMMAND pl_voice_unison_test)

# ---------------------------------------------------------------------------
# WP-110: Voice Character (Residual-Timbre-Shaping fuer LPC-Motoren).
# VC1 exakter Bypass, VC2 Bass/Sopran-Richtung, VC3 Preserve+Flat ohne
# Zusatzlatenz, VC4 16-Stimmen-Skalierung/Determinismus, VC5 Stress/Toggle/
# Motorwechsel inkl. RT-Allokationsnachweis. Reines C11, Label "core".
# ---------------------------------------------------------------------------
add_executable(pl_voice_character_test voice_character_test.c)
target_link_libraries(pl_voice_character_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_voice_character_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_voice_character_test)
add_test(NAME voice_character COMMAND pl_voice_character_test)

# Lastprofil: Blockgroessenmatrix, Konfigurationswechsel, Noten-/Bend-Sturm,
# Ueberlast/NaN/Inf. Der simulierte Audio-Thread ist ein eigener pthread.
find_package(Threads REQUIRED)
add_executable(pl_load_profile_test load_profile_test.c)
target_link_libraries(pl_load_profile_test
   PRIVATE pl_dsp pl_midi m Threads::Threads)
pl_add_rt_guard(pl_load_profile_test)
add_test(NAME load_profile COMMAND pl_load_profile_test)

# WP-28: RT-Guard fuer poly_reinit (Parameter-Set WAEHREND der Verarbeitung).
# Die Guard-Quelle/Includes werden hier nachtraeglich ergaenzt, weil die
# Hilfsfunktion erst weiter unten definiert ist.
pl_add_rt_guard(pl_poly_reinit_test)

# WP-46 Schritt 2: RT-Guard fuer den Nachweis, dass Gate-Hinweis und wirksame
# Stimmenbegrenzung im Audio-Pfad weder allokieren noch locken. Aus demselben
# Grund wie oben erst hier (Funktion erst weiter oben definiert).
pl_add_rt_guard(pl_poly_test)

# ---------------------------------------------------------------------------
# WP-96: Detector Sync (Ziel-Latenz-Lookahead) und Wet Attack Swell.
# DS1..DS7 inkl. Latenzquelle, Dry/Wet-Ausrichtung, Duck/Rampe, Swap und
# RT-Guard/Determinismus. Reines C11, ctest-Label "core".
# ---------------------------------------------------------------------------
add_executable(pl_detector_sync_test detector_sync_test.c)
target_link_libraries(pl_detector_sync_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_detector_sync_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_detector_sync_test)
add_test(NAME detector_sync COMMAND pl_detector_sync_test)

# ---------------------------------------------------------------------------
# WP-97: Switchable Pitch Detectors (YIN / YIN Fast / MPM) und getrennte
# Input-1-/Input-2-Erkennung. Reines C11, ohne Host, deterministisch.
# Standardlabel "core" (siehe Label-Zuweisung unten).
# ---------------------------------------------------------------------------
add_executable(pl_pitch_detectors_test pitch_detectors_test.c)
target_link_libraries(pl_pitch_detectors_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_pitch_detectors_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_pitch_detectors_test)
add_test(NAME pitch_detectors COMMAND pl_pitch_detectors_test)

# ---------------------------------------------------------------------------
# WP-24 (S3): pl_mix-Modul (Dry/Wet, Dry-Ring, Wet-Gate, Limiter).
# Tests M1-M7 + RT-Guard-Durchlauf. Noch KEINE Verdrahtung im Adapter.
# ---------------------------------------------------------------------------
add_executable(pl_mix_test mix_test.c)
target_link_libraries(pl_mix_test PRIVATE pl_dsp m)
pl_add_rt_guard(pl_mix_test)
add_test(NAME mix COMMAND pl_mix_test)

# ---------------------------------------------------------------------------
# WP-92: polyphones Portamento (PP1-PP5) gegen die Poly-Engine/Voice-Pool.
# Prueft Off-Bit-Identitaet, 1-to-1-Akkordpaarung, Legato-Fenster vs. Always,
# FREE-Glide und RT-Guard/Determinismus. ctest-Label "core".
# ---------------------------------------------------------------------------
add_executable(pl_poly_portamento_test poly_portamento_test.c)
target_link_libraries(pl_poly_portamento_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_poly_portamento_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_poly_portamento_test)
add_test(NAME poly_portamento COMMAND pl_poly_portamento_test)

# ---------------------------------------------------------------------------
# WP-45 Schritt 1: Messtest fuer den Phasenkohaerenz-Fehler. KEIN DSP-Test,
# sondern macht den Ist-Stand reproduzierbar (Faktorwechsel daempft den
# Phasen-Vocoder). Direkt gegen die Engine (sparta_pitch_shift), nicht ueber
# pl_instance. ctest `phase_coherence` (Label core, automatisch).
# ---------------------------------------------------------------------------
add_executable(pl_phase_coherence_test phase_coherence_test.c)
target_link_libraries(pl_phase_coherence_test PRIVATE pl_dsp m)
target_compile_options(pl_phase_coherence_test PRIVATE -Wall -Wextra)
# WP-45 Teil 5: Allokationsnachweis fuer den Engine-Pfad aller vier Modi.
pl_add_rt_guard(pl_phase_coherence_test)
add_test(NAME phase_coherence COMMAND pl_phase_coherence_test)

# ---------------------------------------------------------------------------
# WP-60 Schritt 1: Messbasis fuer den Formant-Erhalt. KEIN DSP-Test: haelt den
# Ist-Zustand fest (Huellkurve wandert mit dem Faktor mit) und liefert die
# Kennzahl, die `preserve` spaeter gegen 0 fahren muss. Synthetischer Vokal aus
# Teiltonen mit zwei Glockenbergen (kein WAV, kein Rauschen), drei Faelle x
# sieben Faktoren. Direkt gegen die Engine (sparta_pitch_shift).
# ctest `formant` (Label core, automatisch). RT-Guard ueber den Renderpfad.
# ---------------------------------------------------------------------------
add_executable(pl_formant_test formant_test.c)
target_link_libraries(pl_formant_test PRIVATE pl_dsp m)
target_compile_options(pl_formant_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_formant_test)
add_test(NAME formant COMMAND pl_formant_test)

# ---------------------------------------------------------------------------
# WP-85: Hop-Stagger-Latenzinvarianz + Real-FFT-Cepstrum.
#   ST1 Zero-sample-Latenz fuer jeden Hop-Offset (0=Default bit-identisch)
#   ST2 Reset erhaelt den Offset
#   ST3 Multi-Res-Latenz fuer alle 8 bit-reversed Slots
#   ST4 pl_rfft-Cepstrum == pl_fft-Referenz (< 1e-5 relativ)
# Label core (Standard, siehe unten).
# ---------------------------------------------------------------------------
add_executable(pl_hop_stagger_test hop_stagger_test.c)
target_link_libraries(pl_hop_stagger_test PRIVATE pl_dsp m)
target_compile_options(pl_hop_stagger_test PRIVATE -Wall -Wextra)
add_test(NAME hop_stagger_test COMMAND pl_hop_stagger_test)

# ---------------------------------------------------------------------------
# WP-88a: Portables Pure-C11-SIMD-Mathe (atan2f / sincosf / logf / expf).
#   SM1 kartesisch->polar, SM2 polar->kartesisch (grosse Phasen),
#   SM3 log/exp-Neigung, SM4 ISA-Paritaet + Rueckstandslaengen, SM5 RT-Guard.
# Label core (Standard, siehe unten).
# ---------------------------------------------------------------------------
add_executable(pl_simd_math_test simd_math_test.c)
target_link_libraries(pl_simd_math_test PRIVATE pl_dsp m)
target_compile_options(pl_simd_math_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_simd_math_test)
add_test(NAME simd_math_test COMMAND pl_simd_math_test)

# ---------------------------------------------------------------------------
# WP-88b: Portable Pure-C11 SIMD-Real-FFT (Stockham Radix-4/2).
#   FS1 Vorwaerts vs. KissFFT (N = 64..16384, SSE2 + AVX2),
#   FS2 Rueckwaerts vs. KissFFT + 1/N-Roundtrip,
#   FS3 Null/DC/Nyquist, N=300-Fallback, unausgerichtete Puffer,
#   FS4 RT-Guard (0 Allokationen in forward/backward).
# Label core (Standard, siehe unten).
# ---------------------------------------------------------------------------
add_executable(pl_fft_simd_test fft_simd_test.c)
target_link_libraries(pl_fft_simd_test PRIVATE pl_dsp m)
target_compile_options(pl_fft_simd_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_fft_simd_test)
add_test(NAME fft_simd_test COMMAND pl_fft_simd_test)

# ---------------------------------------------------------------------------
# WP-42: Gemeinsamer Engine-Vertrag (PL_Engine) + Adapter fuer Codec/Poly/Swap.
#   E1 Faehigkeiten und Latenz je Adapter (gegen die Modul-Getter),
#   E2 Bit-Gleichheit Modul-Direktaufruf vs. Adapter (Codec/Poly/Swap),
#   E3 Attrappe laeuft ausschliesslich ueber den Vertrag (keine Sonderfaelle),
#   E4 pl_engine_latency() == pl_latency_samples(aktive FFT) (Codec/Poly),
#   E5 Adapter-Aufrufe ohne Allokation (RT-Guard). Label core (siehe unten).
# ---------------------------------------------------------------------------
add_executable(pl_engine_test engine_test.c)
target_link_libraries(pl_engine_test PRIVATE pl_engine pl_dsp pl_midi m)
target_compile_options(pl_engine_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_engine_test)
add_test(NAME engine COMMAND pl_engine_test)

# ---------------------------------------------------------------------------
# WP-43: Router-Schnittstelle. R1 Validierungs-Table (Code + Kante),
# R2 Altmodi -> Plan, R3 Verhaltensgleichheit (Hashes vor/nach dem Umbau),
# R4 Plan-Determinismus und Allokationsfreiheit (RT-Guard). Label core.
# ---------------------------------------------------------------------------
add_executable(pl_router_test router_test.c)
target_link_libraries(pl_router_test PRIVATE pl_instance m)
target_compile_options(pl_router_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_router_test)
add_test(NAME router COMMAND pl_router_test)

# ---------------------------------------------------------------------------
# WP-26 (S5a) / WP-30.3: Mono-Kette jetzt UEBER pl_instance (begin_block +
# process). Prueft Dry nie gemutet, Dry/Wet, Gate je Quellmodus, Klickfreiheit,
# In-Place, RT-Guard und Instanz-Reconfig (R5). pl_dsp nur fuer den Codec-
# Referenzlauf in T0/T2.
# ---------------------------------------------------------------------------
add_executable(pl_mono_chain_test mono_chain_test.c)
target_link_libraries(pl_mono_chain_test PRIVATE pl_instance pl_dsp m)
pl_add_rt_guard(pl_mono_chain_test)
add_test(NAME mono_chain COMMAND pl_mono_chain_test)

# ---------------------------------------------------------------------------
# WP-30.1: Host-neutrale Instanz (pl_instance). Lifecycle, Aliasing, Panik,
# RT-Guard, Blockgroessen-Determinismus und Bit-Gleichheit gegen die heutige
# direkte Modulkette. ctest `instance` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_instance_test instance_test.c)
target_link_libraries(pl_instance_test PRIVATE pl_instance m)
pl_add_rt_guard(pl_instance_test)
add_test(NAME instance COMMAND pl_instance_test)

# ---------------------------------------------------------------------------
# WP-40: Faktor-Quellen als steckbare Rollen. Jede Quelle isoliert gegen feste
# PL_AnalysisFrame-Werte, Test-Double `const`, valid==0-Vertrag, Hashes der
# deterministischen mono_seven-Szene (Stand vor dem Umbau aus
# baseline/instance_render.txt) und RT-Guard ueber process. ctest `factor_source`
# (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_factor_source_test factor_source_test.c)
target_link_libraries(pl_factor_source_test PRIVATE pl_instance pl_midi m)
target_compile_options(pl_factor_source_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_factor_source_test)
add_test(NAME factor_source COMMAND pl_factor_source_test)

# ---------------------------------------------------------------------------
# WP-41: Komponierbare Faktor-Kette (PL_FactorChain). K1 Summe, K2 absolute
# Basis (input2 + midi-Intervall, Snapshot 2^((N-P+offset)/12)), K3
# Clamp-Diagnose, K4 nur ein ABSOLUTE-Slot, K5 inaktive Slots, K6 valid==0,
# K7 Determinismus + RT-Guard. ctest `factor_chain` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_factor_chain_test factor_chain_test.c)
target_link_libraries(pl_factor_chain_test PRIVATE pl_midi m)
target_compile_options(pl_factor_chain_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_factor_chain_test)
add_test(NAME factor_chain COMMAND pl_factor_chain_test)

# ---------------------------------------------------------------------------
# WP-33: Reconfig-Anforderungen (request_*), service() als EINZIGE
# Ausfuehrungsstelle und Latenz-Hoheit aus der aktiven Konfiguration.
# R1 Sturm, R2 ein Umbau je Service, R3 kein Umbau im Audio-Thread (RT-Guard),
# R4 alte Konfiguration bleibt aktiv (Latenz), R5 Kanalwechsel 1->2->1,
# R6 Determinismus. ctest `request` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_request_test request_test.c)
target_link_libraries(pl_request_test PRIVATE pl_instance m)
target_compile_options(pl_request_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_request_test)
add_test(NAME request COMMAND pl_request_test)

# ---------------------------------------------------------------------------
# WP-30.3: Instanz-Offline-Render. Dieselben vier Szenarien wie offline_render,
# aber ueber pl_instance (begin_block + process). Feste Blockgroessen
# 1/64/512/1024, fester Seed, je Block RMS/Peak/Mittelwert/Hash; Determinismus
# (zwei Laeufe bit-identisch) + Golden-Vergleich.
# Golden-Datei: tests/baseline/instance_render.txt. Regenerierung nur explizit:
#   PL_UPDATE_BASELINES=1 ./pl_instance_render_test
# ---------------------------------------------------------------------------
add_executable(pl_instance_render_test instance_render_test.c)
target_link_libraries(pl_instance_render_test PRIVATE pl_instance m)
target_compile_options(pl_instance_render_test PRIVATE -Wall -Wextra)
target_compile_definitions(pl_instance_render_test PRIVATE
    PL_INSTANCE_BASELINE="${CMAKE_CURRENT_SOURCE_DIR}/baseline/instance_render.txt")
add_test(NAME instance_render COMMAND pl_instance_render_test)

# ---------------------------------------------------------------------------
# WP-31: Zustandsschema im Kern (pl_instance_state_save/load). Roundtrip im
# Audio bit-identisch, Parameter/Choice-Indizes wiederhergestellt, Version/
# Truncation/Corrupt/Magic-Fehler ohne Teil-Load, unbekannte Records
# uebersprungen, Determinismus. Label core (siehe unten).
# ---------------------------------------------------------------------------
add_executable(pl_state_test state_test.c)
target_link_libraries(pl_state_test PRIVATE pl_instance m)
target_compile_options(pl_state_test PRIVATE -Wall -Wextra)
add_test(NAME state COMMAND pl_state_test)

# ---------------------------------------------------------------------------
# WP-32c: Race-Nachweis. Treibt pl_instance mit einem echten Audio-Thread
# (begin_block/process) und einem echten Control-Thread (set_param/service)
# GLEICHZEITIG. Unter TSan meldet dieser Test die noch ungeschuetzten
# Schreibzugriffe der Module (WP-32a/32b sind noch offen). Er ist deshalb
# standardmaessig UEBERSPRUNGEN und laeuft nur mit PL_RACE_STRESS=1 (siehe
# Dateikopf tests/param_race_test.c). Nach 32a/32b wird der TSan-Schritt in
# scripts/ci.sh mit PL_RACE_STRESS=1 aktiviert - in DIESEM Schritt bewusst
# NICHT geaendert.
#
# Kein RT-Guard: PL_RT_CHECK=OFF-Kompatibilitaet ist damit automatisch
# gegeben (der TSan-Build nutzt PL_RT_CHECK=OFF). Das Target haengt weder an
# den Wrap-Helfern noch an Referenzquellen.
#
# Sichtbares SKIP ueber SKIP_REGULAR_EXPRESSION; Exitcode 0. Kein stilles
# Fehlen. Label core wird ueber die Sammelzuweisung unten gesetzt.
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)
add_executable(pl_param_race_test param_race_test.c)
target_link_libraries(pl_param_race_test PRIVATE pl_instance m Threads::Threads)
target_compile_options(pl_param_race_test PRIVATE -Wall -Wextra)

add_test(NAME param_race
    COMMAND /bin/sh -c
        "if [ \"$PL_RACE_STRESS\" != 1 ]; then echo \"SKIP: set PL_RACE_STRESS=1 (nur unter TSan sinnvoll)\"; exit 0; fi; exec \"$1\"" sh
        "$<TARGET_FILE:pl_param_race_test>")
set_tests_properties(param_race PROPERTIES SKIP_REGULAR_EXPRESSION "SKIP:")

# ---------------------------------------------------------------------------
# WP-34: Ueberlast/Erholung, Extremwerte (NaN/Inf/DC) und Pflicht-Blockmatrix
# (1, 33, 64, 127, 512, 1024) ueber pl_instance. RT-Guard fuer jeden Block.
# Label core (laufen im normalen Testlauf; schnell).
# ---------------------------------------------------------------------------
add_executable(pl_overload_test overload_test.c)
target_link_libraries(pl_overload_test
    PRIVATE pl_instance pl_dsp m)
pl_add_rt_guard(pl_overload_test)
add_test(NAME overload COMMAND pl_overload_test)

# ---------------------------------------------------------------------------
# Audit Paket C (C8): Multi-SR, variable Blockgroessen und Alignment-Matrix
# (MS1..MS5). Label core (laufen im normalen Testlauf; schnell).
# ---------------------------------------------------------------------------
add_executable(pl_multi_sr_block_test multi_sr_block_test.c)
target_link_libraries(pl_multi_sr_block_test
    PRIVATE pl_instance pl_dsp pl_analysis m)
target_compile_options(pl_multi_sr_block_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_multi_sr_block_test)
add_test(NAME multi_sr_block COMMAND pl_multi_sr_block_test)

# ---------------------------------------------------------------------------
# Performance/Leerlauf: deterministischer Nachweis der beiden
# verhaltensneutralen Massnahmen (ohne Zeitmessung, ueber Zaehler):
#   L1 Stille-Kurzschluss im Detektor (frames_skipped_silence == frames_total,
#      frames_expensive == 0),
#   L2 Signal oberhalb des Gates (kein Kurzschluss),
#   L3 Router-Plan: Detektor 2 / Reference-Tracking nur in REFERENCE,
#   L4 Verhaltensneutralitaet ueber pl_instance (endlich, keine Spruenge) plus
#      RT-Guard ueber process(). ctest `analysis_load` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_analysis_load_test analysis_load_test.c)
target_link_libraries(pl_analysis_load_test PRIVATE pl_instance m)
target_compile_options(pl_analysis_load_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_analysis_load_test)
add_test(NAME analysis_load COMMAND pl_analysis_load_test)

# ---------------------------------------------------------------------------
# WP-46 Schritt 1: Messbasis fuer die Modus-Vereinheitlichung. Haelt den
# Ist-Stand VOR dem Umbau fuer FREE/REFERENCE/MIDI_MONO/MIDI_POLY fest
# (Latenz 128 + aktive FFT, aktive Stimmen, Wet-Gate bei Stille/Signal/nach
# Note-Off, Dry bei Dry/Wet = 0 %). Regressionsschutz; wird nach dem Umbau
# bewusst angepasst. ctest `unified_mode` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_unified_mode_test unified_mode_test.c)
target_link_libraries(pl_unified_mode_test PRIVATE pl_instance m)
target_compile_options(pl_unified_mode_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_unified_mode_test)
pl_add_level_probe(pl_unified_mode_test)
add_test(NAME unified_mode COMMAND pl_unified_mode_test)

# ---------------------------------------------------------------------------
# WP-46 Schritt 3: FREE ueber den Poly-Motor. Feste Referenznote, exakter
# Faktor 2^(semis/12) unabhaengig von a4, unveraenderte Latenz, Panik-
# Sicherheit und RT-Freiheit. ctest `free_mode` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_free_mode_test free_mode_test.c)
target_link_libraries(pl_free_mode_test PRIVATE pl_instance m)
target_compile_options(pl_free_mode_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_free_mode_test)
pl_add_level_probe(pl_free_mode_test)
add_test(NAME free_mode COMMAND pl_free_mode_test)

# ---------------------------------------------------------------------------
# WP-46 Schritt 5: REFERENCE ueber den Poly-Motor. Nachweis der neutralen
# Bit-Identitaet von Faktor-Override und Gate-aus-voiced, Faktor-Exaktheit in
# Cent, Gate-Blende, Snap/Hold sowie RT-Freiheit des Instanzpfads.
# ctest `reference_poly` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_reference_poly_test reference_poly_test.c)
target_link_libraries(pl_reference_poly_test PRIVATE pl_instance m)
target_compile_options(pl_reference_poly_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_reference_poly_test)
add_test(NAME reference_poly COMMAND pl_reference_poly_test)

# ---------------------------------------------------------------------------
# WP-49: Ein-Stimmen-Spielverhalten fuer MIDI_MONO. Stimmen-Uebernahme statt
# neuer Stimme (kein 20-ms-Steal, kein 85-ms-Einschwingen), Notenstapel mit
# Last-Note-Priority (letzter Ton gewinnt, Note-Off faellt auf den darunter
# noch gehaltenen Ton zurueck), Anschlag bei glideMs = 0 unter 20 ms, Pegel-
# gewinn bei schnellen Linien, kein Klick, Panik danach spielbar, RT-frei.
# ctest `mono_play` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_mono_play_test mono_play_test.c)
target_link_libraries(pl_mono_play_test PRIVATE pl_instance m)
target_compile_options(pl_mono_play_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_mono_play_test)
pl_add_level_probe(pl_mono_play_test)
add_test(NAME mono_play COMMAND pl_mono_play_test)

# ---------------------------------------------------------------------------
# WP-47 (schlank): Bewertung PSOLA gegen den bestehenden Vocoder. Reine
# Testhilfe (tests/support/pl_psola_proto.*); KEIN Produktivpfad, keine
# Engine-Integration, kein Parameter. Latenz, Tonhoehe, Rechenlast, Klick,
# Formant-/Schwerpunktverschiebung, Sprache und Dreiklang.
# ctest `psola_eval` (Label core).
# ---------------------------------------------------------------------------
set(PL_PSOLA_PROTO_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/support/pl_psola_proto.c")
add_executable(pl_psola_eval_test psola_eval_test.c "${PL_PSOLA_PROTO_SRC}")
target_link_libraries(pl_psola_eval_test PRIVATE pl_dsp pl_analysis m)
target_compile_options(pl_psola_eval_test PRIVATE -Wall -Wextra)
target_include_directories(pl_psola_eval_test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
add_test(NAME psola_eval COMMAND pl_psola_eval_test)

# ---------------------------------------------------------------------------
# Reelle FFT-Schnittstelle (pl_rfft_* in src/dsp/pl_fft.{h,c}).
# Roundtrip, Abgleich gegen pl_fft_forward und RT-Guard. Label core.
# ---------------------------------------------------------------------------
add_executable(pl_rfft_test rfft_test.c)
target_link_libraries(pl_rfft_test PRIVATE pl_dsp m)
target_compile_options(pl_rfft_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_rfft_test)
add_test(NAME rfft COMMAND pl_rfft_test)

# ---------------------------------------------------------------------------
# Pitch-synchrone FFT-Engine (dritter Motor, src/dsp/pl_psync.{h,c}).
# Grundfunktion (Faktor -> erwartete Tonhoehe), Stetigkeit (kein NaN/Inf), die
# KONSTANTE Latenz ueber verschiedene Tonhoehen, die Fensterbegrenzung ueber
# den Parameter und sauberes Verhalten bei Stille. Label core.
# ---------------------------------------------------------------------------
add_executable(pl_psync_test psync_test.c)
target_link_libraries(pl_psync_test PRIVATE pl_dsp m)
target_compile_options(pl_psync_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psync_test)
add_test(NAME psync COMMAND pl_psync_test)

# ---------------------------------------------------------------------------
# PSYNC-Modulation/Subharmonische. Der Test psync (P9) prueft nur den
# Pegel-Sprung beim Formant-Umschalten. Dieser Test misst, was der Nutzer
# hoert: schnelle Huellkurven-Modulation (Schwebung), Subharmonische unter
# der Ausgangstonhoehe (f_out/2, f_out/3) und die Klangtreue bei Faktor 1,0.
# Matrix: 100/150/200/440 Hz x Faktor 1,0/1,5/2,0 x Formant aus/an, jeweils
# reiner Sinus und obertonreiches Signal. Schwellen aus der Physik eines
# Pitch-Shifters, nicht aus dem Ist-Stand (Dateikopf). Label core.
# ---------------------------------------------------------------------------
add_executable(pl_psync_mod_test psync_mod_test.c)
target_link_libraries(pl_psync_mod_test PRIVATE pl_dsp m)
target_compile_options(pl_psync_mod_test PRIVATE -Wall -Wextra)
add_test(NAME psync_mod COMMAND pl_psync_mod_test)

# ---------------------------------------------------------------------------
# WP-48a: Streaming-PSOLA-Voice mit Grain-Scheduler (Produktionskern
# src/dsp/pl_psola.{h,c}, noch ohne Instanz-Verdrahtung). Prueft Tonhoehe,
# Abwaerts-Faktor, Unvoiced-Durchreichen, Latenz/Burst, Determinismus und
# RT-Freiheit. ctest `psola_voice` (Label core).
# ---------------------------------------------------------------------------
add_executable(pl_psola_voice_test psola_voice_test.c)
target_link_libraries(pl_psola_voice_test PRIVATE pl_dsp m)
target_compile_options(pl_psola_voice_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_voice_test)
add_test(NAME psola_voice COMMAND pl_psola_voice_test)

# ---------------------------------------------------------------------------
# WP-48b (Teil 1): Motor-Schalter und Latenz/PDC ueber die Instanz. Default
# Vocoder; Umschalten auf PSOLA baut/primt/tauscht klickfrei und meldet danach
# die Latenz der aktiven Engine (738 = 15,4 ms). ctest `psola_motor`.
# ---------------------------------------------------------------------------
add_executable(pl_psola_motor_test psola_motor_test.c)
target_link_libraries(pl_psola_motor_test PRIVATE pl_instance m)
target_compile_options(pl_psola_motor_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_motor_test)
add_test(NAME psola_motor COMMAND pl_psola_motor_test)

# WP-48e: Sweep/Glissando ohne Rasseln (Amplitudenschwankung des Ausgangs).
add_executable(pl_psola_sweep_test psola_sweep_test.c)
target_link_libraries(pl_psola_sweep_test PRIVATE pl_dsp m)
target_compile_options(pl_psola_sweep_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_sweep_test)
add_test(NAME psola_sweep COMMAND pl_psola_sweep_test)

# WP-61: Formant-Erhalt im PSOLA-Motor (LPC-Kette, Ende-zu-Ende).
add_executable(pl_psola_formant_test psola_formant_test.c)
target_link_libraries(pl_psola_formant_test PRIVATE pl_instance m)
target_compile_options(pl_psola_formant_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_formant_test)
add_test(NAME psola_formant COMMAND pl_psola_formant_test)

# WP-48f: Vibrato-Tracking bei Faktor 2.0 (kein "flat"-Ton).
add_executable(pl_psola_vibrato_test psola_vibrato_test.c)
target_link_libraries(pl_psola_vibrato_test PRIVATE pl_instance m)
target_compile_options(pl_psola_vibrato_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_vibrato_test)
add_test(NAME psola_vibrato COMMAND pl_psola_vibrato_test)

# WP-62: Formant-Shift-Ratio im LPC-Pfad (Huelle bleibt oder wandert mit).
add_executable(pl_psola_shift_test psola_shift_test.c)
target_link_libraries(pl_psola_shift_test PRIVATE pl_instance m)
target_compile_options(pl_psola_shift_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_shift_test)
add_test(NAME psola_shift COMMAND pl_psola_shift_test)

# WP-65: Interpolations-Aliasing im Korn (Catmull-Rom statt linear).
add_executable(pl_psola_alias_test psola_alias_test.c)
target_link_libraries(pl_psola_alias_test PRIVATE pl_dsp m)
target_compile_options(pl_psola_alias_test PRIVATE -Wall -Wextra)
add_test(NAME psola_alias COMMAND pl_psola_alias_test)

# WP-66: Tracking-Hochpass vor dem Forward-Filter.
add_executable(pl_lpc_tracking_test lpc_tracking_test.c)
target_link_libraries(pl_lpc_tracking_test PRIVATE pl_dsp m)
target_compile_options(pl_lpc_tracking_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_lpc_tracking_test)
add_test(NAME lpc_tracking COMMAND pl_lpc_tracking_test)

# WP-67: LPC-Kette wieder invers (Whitening und Forward mit demselben Satz).
add_executable(pl_lpc_inverse_test lpc_inverse_test.c)
target_link_libraries(pl_lpc_inverse_test PRIVATE pl_dsp m)
target_compile_options(pl_lpc_inverse_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_lpc_inverse_test)
add_test(NAME lpc_inverse COMMAND pl_lpc_inverse_test)

# WP-68: Koeffizienten-Stabilitaet bei Atem-/Rauschanteil (Jitter).
add_executable(pl_lpc_jitter_test lpc_jitter_test.c)
target_link_libraries(pl_lpc_jitter_test PRIVATE pl_dsp m)
target_compile_options(pl_lpc_jitter_test PRIVATE -Wall -Wextra)
add_test(NAME lpc_jitter COMMAND pl_lpc_jitter_test)

# WP-70a: Praegestaerke der Formant-Stufe (formantMix).
add_executable(pl_psola_mix_test psola_mix_test.c)
target_link_libraries(pl_psola_mix_test PRIVATE pl_instance m)
target_compile_options(pl_psola_mix_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_psola_mix_test)
add_test(NAME psola_mix COMMAND pl_psola_mix_test)

# WP-48: Formant-Umschalter IGNORE -> PRESERVE mitten im Lauf. Prueft Klick
# (max|dx| <= 3x), Pegel-Loch (>= -5 dB) und Endpegel-Differenz (<= 6 dB).
# Braucht keine Referenzquellen -> Label "core" (siehe Zuweisung unten).
add_executable(pl_psola_formant_switch_test psola_formant_switch_test.c)
target_link_libraries(pl_psola_formant_switch_test PRIVATE pl_instance m)
target_compile_options(pl_psola_formant_switch_test PRIVATE -Wall -Wextra)
add_test(NAME psola_formant_switch COMMAND pl_psola_formant_switch_test)

# Paket B: 5-Saiter-E-Bass-Erkennung, PSOLA 25 Hz + Anti-Aliasing,
# einheitliches glideMs/Snap/Onset ueber alle 3 Motoren, REFERENCE-Modus & RT-Guard.
add_executable(pl_bass_tracking_test bass_tracking_test.c)
target_link_libraries(pl_bass_tracking_test PRIVATE pl_instance m)
target_compile_options(pl_bass_tracking_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_bass_tracking_test)
add_test(NAME bass_tracking COMMAND pl_bass_tracking_test)

# WP-86: Hochton-/Pfeif-Erkennung bis 4 kHz, rein synthetisch (keine
# datasets/). HP1 Toene/Glide @44,1/48/96 kHz, HP2 Default-1200-Grenze und
# Determinismus, HP3 Vokal-/Bass-Schutz, HP4 Rumpel-Immunitaet. RT-Guard
# umschliesst jeden process()-Aufruf. Label core (siehe unten).
add_executable(pl_high_pitch_test high_pitch_test.c)
target_link_libraries(pl_high_pitch_test PRIVATE pl_analysis m)
target_compile_options(pl_high_pitch_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_high_pitch_test)
add_test(NAME high_pitch COMMAND pl_high_pitch_test)

# WP-93: Oktav-Stabilitaet, rein synthetisch (keine datasets/). OS1 gehaltene
# E4/C4 mit Obertoenen bei Pitch Max 4000, OS2 Konsonanten-Burst mitten in der
# Phrase, OS3 H2-dominanter Vokal, OS4 kuenstlerischer Vocal Fry vs. echter
# Oktavschritt, OS6 Pitch-Min-Fry/50-Hz-Abgrenzung, OS7 Perioden-3/4-Fry,
# OS8 Fry-Attack/Post-Pause-Spike, OS5 RT-Guard. Label core (siehe unten).
add_executable(pl_pitch_octave_stability_test pitch_octave_stability_test.c)
target_link_libraries(pl_pitch_octave_stability_test PRIVATE pl_analysis m)
target_compile_options(pl_pitch_octave_stability_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_pitch_octave_stability_test)
add_test(NAME pitch_octave_stability COMMAND pl_pitch_octave_stability_test)

# Paket C: Formant-NN-Richtung, LPC-Kaltstart/Historie/Downshift,
# 128-Sample-Latenzkorrektur, MIDI Note-On-Hygiene, +4-Oktaven-Bereich & RT-Guard.
add_executable(pl_package_c_test package_c_test.c)
target_link_libraries(pl_package_c_test PRIVATE pl_instance m)
target_compile_options(pl_package_c_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_package_c_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_package_c_test)
add_test(NAME package_c COMMAND pl_package_c_test)

# Paket D: WSOLA-Einzeltest (W1..W6) & Integrationstest (D1..D5) mit RT-Guard.
add_executable(pl_wsola_test wsola_test.c)
target_link_libraries(pl_wsola_test PRIVATE pl_dsp m)
target_compile_options(pl_wsola_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_wsola_test)
add_test(NAME wsola COMMAND pl_wsola_test)

add_executable(pl_package_d_test package_d_test.c)
target_link_libraries(pl_package_d_test PRIVATE pl_instance m)
target_compile_options(pl_package_d_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_package_d_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_package_d_test)
add_test(NAME package_d COMMAND pl_package_d_test)

# Paket E: Tracked Peak-Phase-Locking (E1), kausaler Transienten-Reset (E2),
# Modus-Bereinigung (E3), frequenz-/sampleratenskalierter Cepstrum (E4) & CPU/RT (E5).
add_executable(pl_package_e_test package_e_test.c)
target_link_libraries(pl_package_e_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_package_e_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_package_e_test)
add_test(NAME package_e COMMAND pl_package_e_test)

# Paket S: Staccato-Attack & LPC-Dynamik (Pausen-Freeze -50 dBFS, Cue-B-Schutz,
# Post-Mix-Unity-Bypass across 1/4/8 Stimmen & AUTO_AGC-Attack-Hold, RT-Guard).
add_executable(pl_staccato_dynamics_test staccato_dynamics_test.c)
target_link_libraries(pl_staccato_dynamics_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_staccato_dynamics_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_staccato_dynamics_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_staccato_dynamics_test)
add_test(NAME staccato_dynamics COMMAND pl_staccato_dynamics_test)

# WP-108: Formant-Attack-Sweep & Glottal-Bypass-Click (AS1..AS5).
# 100 % synthetisch, deterministisch, RT-Guard geprueft; reines C11.
add_executable(pl_lpc_attack_sweep_test lpc_attack_sweep_test.c)
target_link_libraries(pl_lpc_attack_sweep_test
    PRIVATE pl_instance pl_dsp pl_fft m)
target_compile_options(pl_lpc_attack_sweep_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_lpc_attack_sweep_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_lpc_attack_sweep_test)
add_test(NAME lpc_attack_sweep COMMAND pl_lpc_attack_sweep_test)

# WP-101: Formant Depth & Shift (LPC-Kennlinie, Reset-Erhalt, Phase-Vocoder-
# Tiefe/Shift, Default-Bit-Identitaet, RT-Guard). Reines C11.
add_executable(pl_formant_depth_shift_test formant_depth_shift_test.c)
target_link_libraries(pl_formant_depth_shift_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_formant_depth_shift_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_formant_depth_shift_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_formant_depth_shift_test)
add_test(NAME formant_depth_shift COMMAND pl_formant_depth_shift_test)

# WP-101b: MIDI-Poly Note-On Anti-Click (MO1..MO5). Misst die Onset-Sprung-
# quote je Motor/Formantmodus (WSOLA, Phase Vocoder, PSOLA/PSYNC/Multi-Res),
# prueft die fehlende Vocoder-Reset-Kollision bei FastRetrig/Steal, die
# In-place-Legato-Nichtregression und den RT-Guard. Reines C11, Label "core".
add_executable(pl_midi_poly_onset_test midi_poly_onset_test.c)
target_link_libraries(pl_midi_poly_onset_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_midi_poly_onset_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_midi_poly_onset_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_midi_poly_onset_test)
add_test(NAME midi_poly_onset COMMAND pl_midi_poly_onset_test)

# Paket F: 2-Band Multi-Resolution FFT Engine (Einzeltest MR1..MR5 & Integration F1..F5).
add_executable(pl_multires_test multires_test.c)
target_link_libraries(pl_multires_test PRIVATE pl_dsp m)
target_compile_options(pl_multires_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_multires_test)
add_test(NAME multires COMMAND pl_multires_test)

add_executable(pl_package_f_test package_f_test.c)
target_link_libraries(pl_package_f_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_package_f_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_package_f_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_package_f_test)
add_test(NAME package_f COMMAND pl_package_f_test)

# ---------------------------------------------------------------------------
# Paket G: Beatbox-/Gesangs-Trennung (BB1..BB5, reines C11, Label "core").
# ---------------------------------------------------------------------------
add_executable(pl_beatbox_sep_test beatbox_sep_test.c)
target_link_libraries(pl_beatbox_sep_test PRIVATE pl_dsp m)
target_compile_options(pl_beatbox_sep_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_beatbox_sep_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_beatbox_sep_test)
add_test(NAME beatbox_sep COMMAND pl_beatbox_sep_test)

# ---------------------------------------------------------------------------
# Paket H: Multi-Modell-Registry (Formant/Beatbox), Laufzeit-Modellwechsel,
# Latenz-Gleichheit Nativ/NN und rebuild-freier Nativ<->NN-Wechsel.
# ---------------------------------------------------------------------------
add_executable(pl_package_h_test package_h_test.c)
target_link_libraries(pl_package_h_test PRIVATE pl_dsp m)
target_compile_options(pl_package_h_test PRIVATE -Wall -Wextra)
if(PL_ENABLE_FORMANT_NN)
    target_compile_definitions(pl_package_h_test PRIVATE PL_ENABLE_FORMANT_NN=1)
endif()
pl_add_rt_guard(pl_package_h_test)
add_test(NAME package_h COMMAND pl_package_h_test)

# ---------------------------------------------------------------------------
# WP-47: Transienten-Sonde (tests/support/pl_transient_probe.{h,c}) als
# wiederverwendbare Messhilfe fuer Motoren-Kandidaten (Multi-Resolution,
# pitch-synchrone FFT). Kein Produktivpfad, keine Engine-Anbindung. Misst
# Einsatzzeit, Vorlaeufer-Energie, Peak-Erhalt, Huellkurven-Korrelation und
# Spektralfluss und liefert deterministische Testsignale mit. ctest
# `transient_probe` (Label core, automatisch unten).
# ---------------------------------------------------------------------------
set(PL_TRANSIENT_PROBE_SRC
    "${CMAKE_CURRENT_SOURCE_DIR}/support/pl_transient_probe.c")
add_executable(pl_transient_probe_test transient_probe_test.c "${PL_TRANSIENT_PROBE_SRC}")
target_link_libraries(pl_transient_probe_test PRIVATE pl_dsp m)
target_compile_options(pl_transient_probe_test PRIVATE -Wall -Wextra)
target_include_directories(pl_transient_probe_test
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/support")
add_test(NAME transient_probe COMMAND pl_transient_probe_test)

# ---------------------------------------------------------------------------
# WP-75: Test der beiden additiven Kern-Funktionen (immer gebaut):
# pl_lpc_shared_debug_k() und pl_lpc_set_auto_amount_enabled().
# ---------------------------------------------------------------------------
add_executable(pl_lpc_shared_debug_test lpc_shared_debug_test.c)
target_link_libraries(pl_lpc_shared_debug_test PRIVATE pl_dsp m)
target_compile_options(pl_lpc_shared_debug_test PRIVATE -Wall -Wextra)
add_test(NAME lpc_shared_debug COMMAND pl_lpc_shared_debug_test)

# ---------------------------------------------------------------------------
# WP-75: Huellen-Qualitaet der LPC-Analyse gegen das Cepstrum (Ground Truth).
# Misst den Kern (pl_lpc_shared) und sucht parallel die beste Parameterwahl
# (Fenster, Frame-Groesse, Pre-Emphasis, Lag-Window) in einer Nachbildung.
# ---------------------------------------------------------------------------
add_executable(pl_lpc_env_test lpc_env_test.c)
target_link_libraries(pl_lpc_env_test PRIVATE pl_dsp m)
target_compile_options(pl_lpc_env_test PRIVATE -Wall -Wextra)
add_test(NAME lpc_env COMMAND pl_lpc_env_test)

# ---------------------------------------------------------------------------
# WP-103: Cepstrum LPC (smooth Phase-Vocoder log envelope -> min-phase LPC).
# Verifies bit-identity of Classic LPC, 0 ms latency, upper-mid spike
# suppression on up-shift, high-tone glide stability, click-free live switch,
# determinism, and 0 RT-Guard audio-thread violations.
# ---------------------------------------------------------------------------
add_executable(pl_lpc_cepstrum_test lpc_cepstrum_test.c)
target_link_libraries(pl_lpc_cepstrum_test PRIVATE pl_core m)
target_compile_options(pl_lpc_cepstrum_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_lpc_cepstrum_test)
add_test(NAME lpc_cepstrum COMMAND pl_lpc_cepstrum_test)

# ---------------------------------------------------------------------------
# WP-111: Speech-grade Cepstrum-LPC formant tracking, Low-Band Voicing Guard
# and optional +6.7 ms Formant Lookahead (SF1..SF5, synthetic, fast).
# ---------------------------------------------------------------------------
add_executable(pl_lpc_speech_formant_test lpc_speech_formant_test.c)
target_link_libraries(pl_lpc_speech_formant_test PRIVATE pl_core m)
target_compile_options(pl_lpc_speech_formant_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_lpc_speech_formant_test)
add_test(NAME lpc_speech_formant COMMAND pl_lpc_speech_formant_test)

# ---------------------------------------------------------------------------
# WP-112: Multi-Voice Transient-Bypass Level Coupling & WSOLA Unison Phase
# Resync (UB1..UB5). Reine synthetische Signale, Label core.
# ---------------------------------------------------------------------------
add_executable(pl_unison_bypass_phase_test unison_bypass_phase_test.c)
target_link_libraries(pl_unison_bypass_phase_test PRIVATE pl_instance pl_dsp m)
target_compile_options(pl_unison_bypass_phase_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_unison_bypass_phase_test)
add_test(NAME unison_bypass_phase COMMAND pl_unison_bypass_phase_test)

# ---------------------------------------------------------------------------
# WP-76: Phase-Vocoder Transient Sharpening (VT1..VT6). Reine synthetische
# Signale: Impuls-Delay, 3-ms-Burst Schaerfe/Echo, Nicht-Oktav Burst+Tone,
# Vibrato-Fehltrigger, LowGuard-Bypass im Vocoder, RT-Guard/Mehrkanal.
# ---------------------------------------------------------------------------
add_executable(pl_vocoder_transients_test vocoder_transients_test.c)
target_link_libraries(pl_vocoder_transients_test
    PRIVATE pl_instance pl_dsp pl_analysis m)
target_compile_options(pl_vocoder_transients_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_vocoder_transients_test)
add_test(NAME vocoder_transients COMMAND pl_vocoder_transients_test)

# ---------------------------------------------------------------------------
# Paket M: MIDI-Expressivitaet (Velocity Depth, organisches Mod-Wheel-Vibrato,
# Aftertouch Aus/Lautstaerke/Vibrato, unabhaengiges Pitch-Wheel in allen 4
# Modi) & 16-Stimmen-Polyphonie (inkl. RT-Guard).
# ---------------------------------------------------------------------------
add_executable(pl_midi_expressivity_test midi_expressivity_test.c)
target_link_libraries(pl_midi_expressivity_test PRIVATE pl_core m)
target_compile_options(pl_midi_expressivity_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_midi_expressivity_test)
add_test(NAME midi_expressivity COMMAND pl_midi_expressivity_test)

# ---------------------------------------------------------------------------
# Audit Paket D (D7): Mode-Switch-Stress, MIDI-Overflow-Prioritaet,
# WCET-/State-Regressionen (MSW1..MSW7). Label core.
# ---------------------------------------------------------------------------
add_executable(pl_mode_switch_stress_test mode_switch_stress_test.c)
target_link_libraries(pl_mode_switch_stress_test
    PRIVATE pl_instance pl_dsp m Threads::Threads)
target_compile_options(pl_mode_switch_stress_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_mode_switch_stress_test)
add_test(NAME mode_switch_stress COMMAND pl_mode_switch_stress_test)

# ---------------------------------------------------------------------------
# WP-114: Audio Freeze / Playable Vocal Synth & per-voice ADSR (F1..F9).
# ---------------------------------------------------------------------------
add_executable(pl_freeze_test freeze_test.c)
target_link_libraries(pl_freeze_test PRIVATE pl_core m)
target_compile_options(pl_freeze_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_freeze_test)
add_test(NAME freeze_test COMMAND pl_freeze_test)

# ---------------------------------------------------------------------------
# WP-115: Hard-Attack Voiced/Bypass Polish, Deep-Downpitch WSOLA &
# Adaptive Formant-Spread Smoothing (HA1..HA6). Self-contained synthetic
# signals, no datasets/ dependency, RT-Guard verified.
# ---------------------------------------------------------------------------
add_executable(pl_hard_attack_deep_pitch_test hard_attack_deep_pitch_test.c)
target_link_libraries(pl_hard_attack_deep_pitch_test PRIVATE pl_core m)
target_compile_options(pl_hard_attack_deep_pitch_test PRIVATE -Wall -Wextra)
pl_add_rt_guard(pl_hard_attack_deep_pitch_test)
add_test(NAME hard_attack_deep_pitch COMMAND pl_hard_attack_deep_pitch_test)

# ---------------------------------------------------------------------------
# WP-75: Neuronale Formant-Inferenz (Clamp, Determinsmus, Glaettung,
# Allokationsfreiheit). Haengt am selben Schalter wie das Modul; bei OFF
# erscheint ein sichtbarer SKIP.
# ---------------------------------------------------------------------------
if(PL_ENABLE_FORMANT_NN)
    add_executable(pl_formant_nn_test formant_nn_test.c)
    target_link_libraries(pl_formant_nn_test PRIVATE pl_dsp m)
    target_compile_options(pl_formant_nn_test PRIVATE -Wall -Wextra)
    pl_add_rt_guard(pl_formant_nn_test)
    add_test(NAME formant_nn COMMAND pl_formant_nn_test)
else()
    pl_add_skipped_test(formant_nn "PL_ENABLE_FORMANT_NN=OFF")
endif()

# ---------------------------------------------------------------------------
# WP-75: Dataset-Generator und WAV-Parser (nur wenn PL_BUILD_DATASET_GEN=ON).
# Der Parser bekommt einen eigenen Test (im Test erzeugte WAVs); das CLI wird
# mit --dry-run end-to-end geprueft. Bei OFF erscheinen beide als sichtbarer
# SKIP, damit die Label-Zuordnung unten keine Waisen hinterlaesst.
# ---------------------------------------------------------------------------
if(TARGET pl_dataset_gen AND TARGET pl_wav_reader)
    add_executable(pl_wav_test wav_test.c)
    target_link_libraries(pl_wav_test PRIVATE pl_wav_reader m)
    target_compile_options(pl_wav_test PRIVATE -Wall -Wextra)
    add_test(NAME wav_parser COMMAND pl_wav_test "${CMAKE_CURRENT_BINARY_DIR}")

    add_executable(pl_dataset_gen_test dataset_gen_test.c)
    target_link_libraries(pl_dataset_gen_test PRIVATE m)
    target_compile_options(pl_dataset_gen_test PRIVATE -Wall -Wextra)
    # Golden-Datei der Messwerte (Spalte datei wird beim Vergleich ausgenommen,
    # da buildpfadabhaengig). Regenerierung nur explizit:
    #   PL_UPDATE_BASELINES=1 ./pl_dataset_gen_test <tool> <dir> render
    target_compile_definitions(pl_dataset_gen_test PRIVATE
        PL_DATASET_GOLDEN="${CMAKE_CURRENT_SOURCE_DIR}/baseline/dataset_golden.csv")
    add_test(NAME dataset_gen_dry
        COMMAND pl_dataset_gen_test $<TARGET_FILE:pl_dataset_gen>
                "${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME dataset_gen_extract
        COMMAND pl_dataset_gen_test $<TARGET_FILE:pl_dataset_gen>
                "${CMAKE_CURRENT_BINARY_DIR}" extract)
    # Parallel-Determinismus: --jobs 1 vs --jobs 4 byte-identisch.
    add_test(NAME dataset_gen_parallel
        COMMAND pl_dataset_gen_test $<TARGET_FILE:pl_dataset_gen>
                "${CMAKE_CURRENT_BINARY_DIR}" parallel)
else()
    pl_add_skipped_test(wav_parser "PL_BUILD_DATASET_GEN=OFF (tools/ nicht gebaut)")
    pl_add_skipped_test(dataset_gen_dry "PL_BUILD_DATASET_GEN=OFF (tools/ nicht gebaut)")
    pl_add_skipped_test(dataset_gen_extract "PL_BUILD_DATASET_GEN=OFF (tools/ nicht gebaut)")
    pl_add_skipped_test(dataset_gen_parallel "PL_BUILD_DATASET_GEN=OFF (tools/ nicht gebaut)")
endif()

# ---------------------------------------------------------------------------
# Paket I: DPF-Adapter-Test (DPF1..DPF6). Nur wenn der DPF-Adapter gebaut wird.
#
# Das Testbinary kompiliert die Plugin-Klasse selbst (mit PL_DPF_TEST_HOOKS)
# plus DPF's statischen Plugin-Runtime (DistrhoPluginMain.cpp liefert die
# Plugin-Basisklasse und die d_nextSampleRate/d_nextBufferSize-Globals). Es
# wird KEIN DGL/GL/ImGui benoetigt.
# ---------------------------------------------------------------------------
if(PL_WITH_DPF)
    add_executable(pl_dpf_adapter_test
        dpf_adapter_test.cpp
        "${CMAKE_SOURCE_DIR}/hosts/dpf/PitchLabDpfPlugin.cpp"
        "${DPF_ROOT_DIR}/distrho/DistrhoPluginMain.cpp"
    )

    target_compile_definitions(pl_dpf_adapter_test PRIVATE
        DISTRHO_PLUGIN_TARGET_STATIC=1
        PL_DPF_TEST_HOOKS=1
    )
    if(PL_ENABLE_FORMANT_NN)
        target_compile_definitions(pl_dpf_adapter_test PRIVATE
            PL_ENABLE_FORMANT_NN=1)
    endif()

    target_include_directories(pl_dpf_adapter_test PRIVATE
        "${CMAKE_SOURCE_DIR}/hosts/dpf"
        "${DPF_ROOT_DIR}"
        "${DPF_ROOT_DIR}/distrho"
        "${DPF_ROOT_DIR}/distrho/src"
        "${PL_BUILDINFO_DIR}"
    )

    target_compile_options(pl_dpf_adapter_test PRIVATE -Wall -Wextra)
    target_link_libraries(pl_dpf_adapter_test PRIVATE
        pl_core m Threads::Threads ${CMAKE_DL_LIBS})

    pl_add_rt_guard(pl_dpf_adapter_test)
    add_test(NAME dpf_adapter COMMAND pl_dpf_adapter_test)

    # -----------------------------------------------------------------------
    # WP-94: headless preset storage/JSON tests. No DPF runtime, no GL.
    # -----------------------------------------------------------------------
    add_executable(pl_dpf_presets_test
        dpf_presets_test.cpp
        "${CMAKE_SOURCE_DIR}/hosts/dpf/DpfPresets.cpp"
    )

    target_include_directories(pl_dpf_presets_test PRIVATE
        "${CMAKE_SOURCE_DIR}/hosts/dpf"
    )

    target_compile_options(pl_dpf_presets_test PRIVATE -Wall -Wextra)
    target_link_libraries(pl_dpf_presets_test PRIVATE
        pl_core m Threads::Threads)

    add_test(NAME dpf_presets COMMAND pl_dpf_presets_test)

    # -----------------------------------------------------------------------
    # WP-89: Headless-Test des Spectrum & Formant-Analyzers. Nutzt einen
    # echten ImGui-Kontext, aber KEIN Fenster, KEIN GL, KEIN X11/Xvfb:
    # CreateContext -> NewFrame -> draw -> Render. Label "core" (siehe unten).
    # -----------------------------------------------------------------------
    find_package(OpenGL REQUIRED)
    add_executable(pl_dpf_viz_test
        dpf_viz_test.cpp
        "${CMAKE_SOURCE_DIR}/hosts/dpf/DpfVizStage.cpp"
        "${CMAKE_SOURCE_DIR}/hosts/dpf/DpfUiStyle.cpp"
    )

    target_compile_definitions(pl_dpf_viz_test PRIVATE
        PL_DPF_TEST_HOOKS=1
    )
    # imgui.cpp is compiled by pl_imgui with IMGUI_DISABLE_OBSOLETE_FUNCTIONS
    # (three legacy ImGuiIO clipboard pointer fields removed). The test TU
    # must see the same struct layout so IMGUI_CHECKVERSION() passes in Debug
    # /ASan builds. DpfUiStyle.cpp is intentionally left without it because it
    # still uses the ImGuiCol_NavHighlight alias and only touches early IO
    # fields that precede the legacy block.
    set_source_files_properties(dpf_viz_test.cpp
        PROPERTIES COMPILE_DEFINITIONS IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
    if(PL_ENABLE_FORMANT_NN)
        target_compile_definitions(pl_dpf_viz_test PRIVATE
            PL_ENABLE_FORMANT_NN=1)
    endif()

    target_include_directories(pl_dpf_viz_test PRIVATE
        "${CMAKE_SOURCE_DIR}/hosts/dpf"
    )

    target_compile_options(pl_dpf_viz_test PRIVATE -Wall -Wextra)
    target_link_libraries(pl_dpf_viz_test PRIVATE
        pl_imgui pl_core OpenGL::GL m Threads::Threads)

    add_test(NAME dpf_viz COMMAND pl_dpf_viz_test)
endif()

# ---------------------------------------------------------------------------
# WP-11: ctest-Gruppen (Labels).
#
#   core : alle Tests, die ohne Referenzquellen (SAF / pl_dsp_ref / SPARTA-
#          Vendorkopie) laufen. Standardlabel fuer JEDEN registrierten Test,
#          auch fuer die sichtbaren SKIP-Platzhalter (dann Exitcode 0).
#   ref  : zusaetzlich fuer die Tests, die die A/B-Null-Referenzquellen
#          brauchen: ab_null und latency_matrix. Sie tragen beide Labels, damit
#          ein Lauf mit Referenzquellen sie unter "core" mit prueft.
#
#   ctest -L core  laeuft immer (auch mit PL_WITH_DPF=OFF, ohne Referenzquellen).
#   ctest -L ref   sinnvoll nur, wenn die Referenzquellen vorhanden sind
#                  (PL_BUILD_AB_NULL_TEST=ON und SAF/SPARTA vorhanden).
#
# Die Zuordnung ist dynamisch (ueber die tatsaechlich registrierten Tests),
# damit PL_WITH_DPF, PL_PYTHON3 und PL_ENABLE_ENGINE_STABILITY_TEST keine
# Label-Waisen hinterlassen. engine_stability erhaelt bei Aktivierung "core".
# ---------------------------------------------------------------------------
get_property(PL_CTEST_TESTS DIRECTORY PROPERTY TESTS)
if(PL_CTEST_TESTS)
    foreach(_pl_test IN LISTS PL_CTEST_TESTS)
        if(_pl_test STREQUAL "engine_stability")
            # WP-34: NICHT "core"! Der Langlauf darf NIE in make test oder
            # ctest -L core laufen; er wird ausschliesslich vom Slow-Build in
            # scripts/ci.sh (letzter Schritt) per `ctest -R engine_stability`
            # gezielt angestossen.
            set_tests_properties(engine_stability PROPERTIES LABELS "slow")
        else()
            set_tests_properties(${_pl_test} PROPERTIES LABELS "core")
        endif()
    endforeach()
endif()
foreach(_pl_ref_test IN ITEMS ab_null latency_matrix)
    if(_pl_ref_test IN_LIST PL_CTEST_TESTS)
        set_tests_properties(${_pl_ref_test} PROPERTIES LABELS "core;ref")
    endif()
endforeach()
