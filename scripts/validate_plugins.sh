#!/bin/sh
# PitchLab - Local Linux plugin validation wrapper (CLAP + VST3).
#
# Runs clap-validator on PitchLab.clap and Tracktion/pluginval on PitchLab.vst3.
# No network access is performed unless --download-pluginval is explicitly passed.
# Never touches Xvfb displays :99..:106; always starts at :110 with --auto-servernum.

set -eu

PLUGINVAL_VERSION="v2.0.0-beta3"
PLUGINVAL_LINUX_SHA256="2e23d311c8c2664457b11be8f6cf4ed29cfdc08765c71c43934a1ed3360f118f"
PLUGINVAL_LINUX_URL="https://github.com/Tracktion/pluginval/releases/download/${PLUGINVAL_VERSION}/pluginval_Linux.zip"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

STRICT=0
FUZZ_DURATION="60s"
BUILD_DIR="build-dpf"
REPORT_DIR="tmp/validation"
SKIP_CLAP=0
SKIP_VST3=0
DOWNLOAD_PLUGINVAL=0

usage() {
    cat <<EOF
Usage: $0 [options]

Options:
  --strict               Run strict validation (CLAP fuzz, VST3 L10, VST3 L5 GUI)
  --fuzz-duration <dur>  CLAP fuzz duration in --strict mode (default: 60s)
  --build-dir <dir>      Plugin build directory (default: build-dpf)
  --report-dir <dir>     Directory for JUnit/JSON reports (default: tmp/validation)
  --skip-clap            Skip CLAP validation steps
  --skip-vst3            Skip VST3 validation steps
  --download-pluginval   Download pinned pluginval ${PLUGINVAL_VERSION} if missing
  -h, --help             Show this help message

Environment overrides:
  CLAP_VALIDATOR         Path to clap-validator binary
  PLUGINVAL              Path to pluginval binary
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --strict)
            STRICT=1
            shift
            ;;
        --fuzz-duration)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --fuzz-duration requires an argument" >&2
                exit 2
            fi
            FUZZ_DURATION="$2"
            shift 2
            ;;
        --build-dir)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --build-dir requires an argument" >&2
                exit 2
            fi
            BUILD_DIR="$2"
            shift 2
            ;;
        --report-dir)
            if [ "$#" -lt 2 ]; then
                echo "ERROR: --report-dir requires an argument" >&2
                exit 2
            fi
            REPORT_DIR="$2"
            shift 2
            ;;
        --skip-clap)
            SKIP_CLAP=1
            shift
            ;;
        --skip-vst3)
            SKIP_VST3=1
            shift
            ;;
        --download-pluginval)
            DOWNLOAD_PLUGINVAL=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "${BUILD_DIR}" in
    /*) ;;
    *) BUILD_DIR="${REPO_ROOT}/${BUILD_DIR}" ;;
esac
case "${REPORT_DIR}" in
    /*) ;;
    *) REPORT_DIR="${REPO_ROOT}/${REPORT_DIR}" ;;
esac

CLAP_BIN="${BUILD_DIR}/bin/PitchLab.clap"
VST3_BIN="${BUILD_DIR}/bin/PitchLab.vst3"

# Tool discovery
CLAP_VAL_BIN="${CLAP_VALIDATOR:-}"
if [ -z "${CLAP_VAL_BIN}" ] && command -v clap-validator >/dev/null 2>&1; then
    CLAP_VAL_BIN="$(command -v clap-validator)"
fi

PLUGINVAL_LOCAL_DIR="${REPO_ROOT}/tmp/tools/pluginval"
PLUGINVAL_LOCAL_ZIP="${REPO_ROOT}/tmp/tools/pluginval_Linux.zip"
PLUGINVAL_BIN="${PLUGINVAL:-}"
if [ -z "${PLUGINVAL_BIN}" ] && [ -x "${PLUGINVAL_LOCAL_DIR}/pluginval" ]; then
    PLUGINVAL_BIN="${PLUGINVAL_LOCAL_DIR}/pluginval"
fi
if [ -z "${PLUGINVAL_BIN}" ] && command -v pluginval >/dev/null 2>&1; then
    PLUGINVAL_BIN="$(command -v pluginval)"
fi

download_pluginval() {
    mkdir -p "${REPO_ROOT}/tmp/tools" "${PLUGINVAL_LOCAL_DIR}"
    echo ">> Downloading pluginval ${PLUGINVAL_VERSION}..."
    if command -v curl >/dev/null 2>&1; then
        curl -fL -o "${PLUGINVAL_LOCAL_ZIP}" "${PLUGINVAL_LINUX_URL}"
    elif command -v wget >/dev/null 2>&1; then
        wget -O "${PLUGINVAL_LOCAL_ZIP}" "${PLUGINVAL_LINUX_URL}"
    else
        echo "ERROR: neither curl nor wget is available to download pluginval" >&2
        exit 1
    fi

    echo "${PLUGINVAL_LINUX_SHA256}  ${PLUGINVAL_LOCAL_ZIP}" | sha256sum -c -
    unzip -o -q "${PLUGINVAL_LOCAL_ZIP}" -d "${PLUGINVAL_LOCAL_DIR}"
    chmod +x "${PLUGINVAL_LOCAL_DIR}/pluginval"
    PLUGINVAL_BIN="${PLUGINVAL_LOCAL_DIR}/pluginval"
}

if [ "${SKIP_CLAP}" -eq 0 ]; then
    if [ -z "${CLAP_VAL_BIN}" ] || [ ! -x "${CLAP_VAL_BIN}" ]; then
        echo "ERROR: clap-validator not found." >&2
        echo "Hint: install clap-validator or set CLAP_VALIDATOR=/path/to/clap-validator." >&2
        exit 1
    fi
    if [ ! -e "${CLAP_BIN}" ]; then
        echo "ERROR: CLAP artifact not found: ${CLAP_BIN}" >&2
        echo "Hint: run 'make' first." >&2
        exit 1
    fi
fi

if [ "${SKIP_VST3}" -eq 0 ]; then
    if [ -z "${PLUGINVAL_BIN}" ] || [ ! -x "${PLUGINVAL_BIN}" ]; then
        if [ "${DOWNLOAD_PLUGINVAL}" -eq 1 ]; then
            download_pluginval
        else
            echo "ERROR: pluginval not found." >&2
            echo "Hint: re-run with --download-pluginval, install pluginval to tmp/tools/pluginval/pluginval, or set PLUGINVAL=/path/to/pluginval." >&2
            exit 1
        fi
    fi
    if [ ! -e "${VST3_BIN}" ]; then
        echo "ERROR: VST3 artifact not found: ${VST3_BIN}" >&2
        echo "Hint: run 'make' first." >&2
        exit 1
    fi
fi

mkdir -p "${REPORT_DIR}"

SUMMARY_FILE="${REPORT_DIR}/summary.tsv"
: > "${SUMMARY_FILE}"
OVERALL_RC=0

run_step() {
    step_name="$1"
    shift
    echo ">> [${step_name}] $*"
    t0="$(date +%s)"
    rc=0
    "$@" || rc=$?
    t1="$(date +%s)"
    dt=$((t1 - t0))
    printf '%s\t%d\t%ds\n' "${step_name}" "${rc}" "${dt}" >> "${SUMMARY_FILE}"
    if [ "${rc}" -ne 0 ]; then
        echo "   FAILED (exit ${rc}, ${dt}s)"
        OVERALL_RC=1
    else
        echo "   PASSED (${dt}s)"
    fi
}

run_pluginval_headless() {
    if [ -z "${DISPLAY:-}" ] || [ "$1" = "xvfb" ]; then
        shift
        if ! command -v xvfb-run >/dev/null 2>&1; then
            echo "ERROR: xvfb-run is required for headless/GUI pluginval runs." >&2
            return 1
        fi
        xvfb-run --server-num=110 --auto-servernum --server-args="-screen 0 1280x960x24" "$@"
    else
        shift
        "$@"
    fi
}

if [ "${SKIP_CLAP}" -eq 0 ]; then
    run_step "clap-validate" \
        "${CLAP_VAL_BIN}" validate --only-failed "${CLAP_BIN}"
    if [ "${STRICT}" -eq 1 ]; then
        run_step "clap-fuzz-${FUZZ_DURATION}" \
            "${CLAP_VAL_BIN}" fuzz -j4 "-d${FUZZ_DURATION}" -l1 "${CLAP_BIN}"
    fi
fi

if [ "${SKIP_VST3}" -eq 0 ]; then
    if [ "${STRICT}" -eq 0 ]; then
        run_step "pluginval-vst3-l5" \
            run_pluginval_headless auto \
            "${PLUGINVAL_BIN}" validate \
            --strictness-level 5 \
            --skip-gui-tests \
            --timeout-ms 60000 \
            --junit-xml "${REPORT_DIR}/pluginval-vst3-l5.xml" \
            --json-results "${REPORT_DIR}/pluginval-vst3-l5.json" \
            "${VST3_BIN}"
    else
        run_step "pluginval-vst3-l10" \
            run_pluginval_headless auto \
            "${PLUGINVAL_BIN}" validate \
            --strictness-level 10 \
            --skip-gui-tests \
            --timeout-ms 120000 \
            --junit-xml "${REPORT_DIR}/pluginval-vst3-l10.xml" \
            --json-results "${REPORT_DIR}/pluginval-vst3-l10.json" \
            "${VST3_BIN}"
        run_step "pluginval-vst3-l5-gui" \
            run_pluginval_headless xvfb \
            "${PLUGINVAL_BIN}" validate \
            --strictness-level 5 \
            --timeout-ms 90000 \
            --junit-xml "${REPORT_DIR}/pluginval-vst3-l5-gui.xml" \
            --json-results "${REPORT_DIR}/pluginval-vst3-l5-gui.json" \
            "${VST3_BIN}"
    fi
fi

echo ""
echo "=== Plugin Validation Summary ==="
printf '%-26s %-6s %s\n' "STEP" "EXIT" "TIME"
while IFS='	' read -r name rc dt; do
    printf '%-26s %-6s %s\n' "${name}" "${rc}" "${dt}"
done < "${SUMMARY_FILE}"

exit "${OVERALL_RC}"
