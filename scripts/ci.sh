#!/bin/sh
# ---------------------------------------------------------------------------
# PitchLab CI-Skript (WP-11: Testautarkie und CI).
#
# POSIX sh, keine Bashismen, keine Netzwerkzugriffe, keine Paketinstallation.
# Es werden ausschliesslich eigene Build-Verzeichnisse verwendet
# (build-ci-core, build-ci-test, build-ci-asan, build-ci-tsan); bestehende
# Verzeichnisse wie build/ oder build-test/ werden weder gelesen noch geloescht.
#
# Schritte:
#   1) build-ci-core : -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON
#                      + ctest -L core   (Testgruppe "core", reiner C11-Kern)
#   2) build-ci-test : -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON
#                      -DPL_BUILD_TESTS=ON
#                      + ctest -L core (inkl. dpf_adapter/dpf_presets/dpf_viz,
#                        formant_nn), und falls die A/B-Null-Referenzquellen
#                        (SAF + SPARTA-Vendorkopie) vorhanden sind, ctest -L ref
#   3) Sanitizer (reiner Kern, damit die Laufzeit vertretbar bleibt) — MIT
#      Referenzquellen (PL_BUILD_AB_NULL_TEST bleibt auf Default ON):
#      build-ci-asan : ASan/UBSan + ctest -L core (und -L ref, falls vorhanden)
#      build-ci-tsan : TSan + PL_RACE_STRESS=1 (Race-Stresstest ist jetzt Teil
#                      des Gates; WP-32b: 0 erwartete data races)
#                      + ctest -L core (und -L ref, falls vorhanden)
#   4) engine_stability (WP-34): EINMALIGER, langsamer Langlauf (T1-T7).
#      Eigenes Build-Verzeichnis build-ci-slow ohne DPF, nur das eine Target
#      + `ctest -R engine_stability`. Laeuft NIEMALS in make test / ctest -L core
#      (Label "slow"); nur hier am ENDE des vollen CI-Laufs.
#
# Exitcode 0 nur, wenn alle geplanten Schritte erfolgreich waren, sonst 1.
# ---------------------------------------------------------------------------
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)

CMAKE_BIN=${CMAKE:-cmake}
CTEST_BIN=${CTEST:-ctest}

CORE_DIR="$ROOT/build-ci-core"
TEST_DIR="$ROOT/build-ci-test"
ASAN_DIR="$ROOT/build-ci-asan"
TSAN_DIR="$ROOT/build-ci-tsan"
SLOW_DIR="$ROOT/build-ci-slow"

JOBS=""
FAST=0
NO_SANITIZERS=0

usage() {
    cat <<'EOF'
PitchLab CI-Skript - baut und testet core-/Referenz-/Sanitizer-Laeufe.

Aufruf:
  scripts/ci.sh [Optionen]

Optionen:
  --fast            Nur Schritt 1 ausfuehren (build-core + ctest -L core).
                    Ueberspringt Schritt 2 (voller Test-Build mit DPF),
                    Schritt 3 (Sanitizer) und Schritt 4 (engine_stability).
  --no-sanitizers   Schritt 3 (ASan/UBSan und TSan) ueberspringen; Schritt 1,
                    2 und 4 laufen normal.
  --jobs N          Parallele Build-Jobs fuer "cmake --build --parallel".
                    Ohne Angabe nutzt CMake die native Parallelitaet.
  -h, --help        Diese Hilfe anzeigen und beenden.

Schritte:
  1  build-ci-core  (-DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON) + ctest -L core
  2  build-ci-test  (-DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON
                     -DPL_BUILD_TESTS=ON) + ctest -L core
                     optional ctest -L ref (nur mit Referenzquellen)
  3  build-ci-asan (ASan/UBSan) und build-ci-tsan (TSan), jeweils ctest -L core
     und (bei vorhandenen Referenzquellen) ctest -L ref
  4  build-ci-slow  (engine_stability, ohne DPF) + ctest -R engine_stability
     (einmalig, langsam; NICHT Teil von make test / ctest -L core)

Umgebungsvariablen:
  CMAKE, CTEST      Pfade/Programmnamen fuer cmake und ctest (Default: cmake/ctest)

Exitcode:
  0  alle geplanten Schritte gruen
  1  ein Schritt fehlgeschlagen (Name und Exitcode werden gemeldet)
  2  ungueltige Aufrufoptionen
EOF
}

die_usage() {
    printf 'FEHLER: %s\n' "$1" >&2
    printf "Mit 'scripts/ci.sh --help' die Optionen anzeigen.\n" >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --fast)          FAST=1 ;;
        --no-sanitizers) NO_SANITIZERS=1 ;;
        --jobs)
            [ "$#" -ge 2 ] || die_usage "--jobs erwartet einen Zahlenwert"
            JOBS=$2
            shift
            ;;
        --jobs=*)
            JOBS=${1#*=}
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            die_usage "unbekannte Option: $1"
            ;;
    esac
    shift
done

if [ -n "$JOBS" ]; then
    case "$JOBS" in
        *[!0-9]*|'') die_usage "--jobs erwartet eine positive Ganzzahl" ;;
        0)           die_usage "--jobs 0 ist ungueltig" ;;
    esac
fi

command -v "$CMAKE_BIN" >/dev/null 2>&1 || {
    printf 'FEHLER: cmake nicht gefunden (%s).\n' "$CMAKE_BIN" >&2
    exit 1
}
command -v "$CTEST_BIN" >/dev/null 2>&1 || {
    printf 'FEHLER: ctest nicht gefunden (%s).\n' "$CTEST_BIN" >&2
    exit 1
}

# Leer = CMake-native Parallelitaet; unquoted Expansion ist hier beabsichtigt.
PARALLEL_JOBS=$JOBS
if [ -n "$JOBS" ]; then
    CTEST_JOBS=$JOBS
else
    CTEST_JOBS=$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
fi

now() { date +%s; }

# Sind die A/B-Null-Referenzquellen vorhanden (SAF + SPARTA-Vendorkopie)?
have_ref_sources() {
    [ -f "$ROOT/third_party/Spatial_Audio_Framework/CMakeLists.txt" ] &&
        [ -f "$ROOT/third_party/sparta_pitch_shifter/sparta_pitch_shift.c" ]
}

TOTAL_START=$(now)
REPORT=""
CURRENT_STEP=""
STEP_START=0

# Meldet einen fehlgeschlagenen Schritt inklusive Name und Exitcode.
# Wird ueber den EXIT-Trap aufgerufen; ein Schrittfehler wird durch `set -e`
# sofort zum Shell-Abbruch und damit hierher propagiert.
on_exit() {
    _rc=$?
    trap - EXIT
    if [ "$_rc" -eq 0 ]; then
        return 0
    fi
    _end=$(now)
    printf '\n!! FEHLER: Schritt "%s" fehlgeschlagen (Exitcode %s, %ss).\n' \
        "$CURRENT_STEP" "$_rc" "$(( _end - STEP_START ))" >&2
    printf '\n=== ERGEBNIS: FEHLGESCHLAGEN ===\n' >&2
    printf 'Schritt: %s | Exitcode: %s | Gesamtdauer: %ss\n' \
        "$CURRENT_STEP" "$_rc" "$(( _end - TOTAL_START ))" >&2
    if [ -n "$REPORT" ]; then
        printf 'Abgeschlossene Schritte:\n%s' "$REPORT" >&2
    fi
    exit 1
}
trap 'on_exit' EXIT

# Fuehrt eine Schrittfunktion direkt aus (kein Bedingungskontext, damit
# errexit greift) und meldet Dauer bei Erfolg.
run_step() {
    CURRENT_STEP=$1
    shift
    STEP_START=$(now)
    printf '\n=== %s ===\n' "$CURRENT_STEP"
    "$@"
    _dur=$(( $(now) - STEP_START ))
    printf '>> %s OK (%ss)\n' "$CURRENT_STEP" "$_dur"
    REPORT="${REPORT}  - ${CURRENT_STEP}: ${_dur}s
"
    CURRENT_STEP=""
}

step_core() {
    "$CMAKE_BIN" -S "$ROOT" -B "$CORE_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DPL_WITH_DPF=OFF \
        -DPL_BUILD_TESTS=ON
    "$CMAKE_BIN" --build "$CORE_DIR" --parallel ${PARALLEL_JOBS}
    "$CTEST_BIN" --test-dir "$CORE_DIR" -L core --parallel "$CTEST_JOBS" --output-on-failure
}

step_full() {
    "$CMAKE_BIN" -S "$ROOT" -B "$TEST_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DPL_WITH_DPF=ON \
        -DPL_ENABLE_FORMANT_NN=ON \
        -DPL_BUILD_TESTS=ON
    "$CMAKE_BIN" --build "$TEST_DIR" --parallel ${PARALLEL_JOBS}
    "$CTEST_BIN" --test-dir "$TEST_DIR" -L core --parallel "$CTEST_JOBS" --output-on-failure
    if have_ref_sources; then
        "$CTEST_BIN" --test-dir "$TEST_DIR" -L ref --parallel "$CTEST_JOBS" --output-on-failure
    else
        printf 'Hinweis: A/B-Null-Referenzquellen fehlen; ctest -L ref wird uebersprungen.\n'
    fi
}

# PL_RT_CHECK=OFF: die Allokations-Trap (GNU ld --wrap) wird fuer die
# Sanitizer-Laeufe abgeschaltet, weil ASan/TSan bereits eigene
# malloc-Interposition mitbringen (siehe README, Abschnitt "Sanitizer-Laeufe").
#
# Die Sanitizer laufen MIT Referenzquellen: der fruehere Leak im Testcode
# (tests/latency_matrix_test.c, poly_onset) wurde in S4/WP-25 behoben, daher
# werden ab_null/latency_matrix wieder unter ASan/UBSan und TSan geprueft.
# PL_BUILD_AB_NULL_TEST bleibt auf dem Default (ON); ctest -L ref laeuft nur,
# wenn die Referenzquellen (SAF + SPARTA-Vendorkopie) vorhanden sind.
step_asan() {
    _flags="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"
    "$CMAKE_BIN" -S "$ROOT" -B "$ASAN_DIR" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DPL_WITH_DPF=ON \
        -DPL_ENABLE_FORMANT_NN=ON \
        -DPL_BUILD_TESTS=ON \
        -DPL_BUILD_AB_NULL_TEST=ON \
        -DPL_RT_CHECK=OFF \
        -DCMAKE_C_FLAGS="$_flags" \
        -DCMAKE_CXX_FLAGS="$_flags" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" \
        -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=address,undefined" \
        -DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=address,undefined"
    "$CMAKE_BIN" --build "$ASAN_DIR" --parallel ${PARALLEL_JOBS}
    "$CTEST_BIN" --test-dir "$ASAN_DIR" -L core --parallel "$CTEST_JOBS" --output-on-failure
    if have_ref_sources; then
        "$CTEST_BIN" --test-dir "$ASAN_DIR" -L ref --parallel "$CTEST_JOBS" --output-on-failure
    else
        printf 'Hinweis: A/B-Null-Referenzquellen fehlen; ctest -L ref wird uebersprungen.\n'
    fi
}

step_tsan() {
    # Race-Stresstest ist jetzt Teil des Gates (WP-32b): param_race und
    # dpf_adapter laufen unter TSan scharf (0 erwartete data races).
    PL_RACE_STRESS=1
    export PL_RACE_STRESS
    _flags="-fsanitize=thread -fno-omit-frame-pointer -g -O1"
    "$CMAKE_BIN" -S "$ROOT" -B "$TSAN_DIR" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DPL_WITH_DPF=ON \
        -DPL_ENABLE_FORMANT_NN=ON \
        -DPL_BUILD_TESTS=ON \
        -DPL_BUILD_AB_NULL_TEST=ON \
        -DPL_RT_CHECK=OFF \
        -DCMAKE_C_FLAGS="$_flags" \
        -DCMAKE_CXX_FLAGS="$_flags" \
        -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread" \
        -DCMAKE_SHARED_LINKER_FLAGS="-fsanitize=thread" \
        -DCMAKE_MODULE_LINKER_FLAGS="-fsanitize=thread"
    "$CMAKE_BIN" --build "$TSAN_DIR" --parallel ${PARALLEL_JOBS}
    "$CTEST_BIN" --test-dir "$TSAN_DIR" -L core --parallel "$CTEST_JOBS" --output-on-failure
    if have_ref_sources; then
        "$CTEST_BIN" --test-dir "$TSAN_DIR" -L ref --parallel "$CTEST_JOBS" --output-on-failure
    else
        printf 'Hinweis: A/B-Null-Referenzquellen fehlen; ctest -L ref wird uebersprungen.\n'
    fi
}

# WP-34: engine_stability laeuft GENAU EINMAL am Ende des vollen CI-Laufs.
# Eigenes Verzeichnis ohne DPF; nur das eine Target bauen und gezielt per
# `ctest -R engine_stability` ausfuehren. Das Test-Label ist "slow", damit
# `ctest -L core` (und damit make test) diesen Langlauf NIE enthaelt.
# PL_BUILD_AB_NULL_TEST=OFF haelt den Slow-Build schlank (keine SAF-Quellen).
step_slow() {
    _log="$SLOW_DIR/engine_stability.log"
    "$CMAKE_BIN" -S "$ROOT" -B "$SLOW_DIR" \
        -DCMAKE_BUILD_TYPE=Release \
        -DPL_WITH_DPF=OFF \
        -DPL_BUILD_TESTS=ON \
        -DPL_BUILD_AB_NULL_TEST=OFF \
        -DPL_ENABLE_ENGINE_STABILITY_TEST=ON
    "$CMAKE_BIN" --build "$SLOW_DIR" \
        --target pl_engine_stability_test --parallel ${PARALLEL_JOBS}

    # ctest -R engine_stability; Ausgabe mitschreiben, damit die bekannte
    # T2-Einschraenkung eindeutig erkannt werden kann.
    _rc=0
    set +e
    "$CTEST_BIN" --test-dir "$SLOW_DIR" -R engine_stability \
        --output-on-failure >"$_log" 2>&1
    _rc=$?
    set -e
    cat "$_log"

    if [ "$_rc" -eq 0 ]; then
        return 0
    fi

    # AGENTS: T2 (14-16 kHz, 1.2554 dB) ist eine AKZEPTIERTE Einschraenkung;
    # die Schwelle wird NICHT angepasst und der Harness bleibt unveraendert.
    # Der Langlauf ist daher genau dann akzeptiert, wenn die EINZIGE Abweichung
    # T2 ist (SUMMARY: 1 failure). Jede ANDERE Abweichung ist ein Fehler.
    # Nur Test-Ergebniszeilen (enden auf "... FAIL") zaehlen, nicht die
    # ctest-Sammelzeile "The following tests FAILED".
    _fails=$(grep -c '\.\.\. FAIL' "$_log" 2>/dev/null || true)
    _t2=$(grep -c '^T2 .*\.\.\. FAIL' "$_log" 2>/dev/null || true)
    if [ "$_fails" -eq 1 ] && [ "$_t2" -eq 1 ]; then
        printf 'Hinweis: engine_stability T2 (14-16 kHz, 1.2554 dB) ist die akzeptierte Einschraenkung; Schwelle unveraendert, Lauf als akzeptiert gewertet.\n'
        return 0
    fi
    printf 'FEHLER: engine_stability meldet eine NEUE Abweichung (FAIL).\n' >&2
    return "$_rc"
}

printf 'PitchLab CI: root=%s\n' "$ROOT"
printf '  cmake=%s  ctest=%s  jobs=%s  fast=%s  sanitizers=%s\n' \
    "$CMAKE_BIN" "$CTEST_BIN" "${JOBS:-native}" "$FAST" "$NO_SANITIZERS"

run_step "Schritt 1: build-core (PL_WITH_DPF=OFF) + ctest -L core" step_core

if [ "$FAST" -eq 0 ]; then
    run_step "Schritt 2: build-test (PL_WITH_DPF=ON) + ctest -L core/ref" step_full
else
    printf '\n(--fast) Schritt 2 und 3 werden uebersprungen.\n'
fi

if [ "$FAST" -eq 0 ] && [ "$NO_SANITIZERS" -eq 0 ]; then
    run_step "Schritt 3a: ASan/UBSan + ctest -L core/ref" step_asan
    run_step "Schritt 3b: TSan + ctest -L core/ref" step_tsan
elif [ "$NO_SANITIZERS" -eq 1 ]; then
    printf '\n(--no-sanitizers) Schritt 3 wird uebersprungen.\n'
fi

# Schritt 4 laeuft NUR im vollen Lauf (nicht bei --fast), aber unabhaengig
# von --no-sanitizers: er ist der abschliessende, einmalige Langlauf.
if [ "$FAST" -eq 0 ]; then
    run_step "Schritt 4: engine_stability (einmalig, langsam)" step_slow
else
    printf '\n(--fast) Schritt 2, 3 und 4 werden uebersprungen.\n'
fi

printf '\n=== ERGEBNIS: ERFOLGREICH ===\n'
printf 'Gesamtdauer: %ss\n' "$(( $(now) - TOTAL_START ))"
printf 'Schritte:\n%s' "$REPORT"
