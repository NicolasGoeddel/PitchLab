#!/usr/bin/env bash
#
# PitchLab - baut die Trainings-Datensaetze je Samplerate aus VocalSet.zip.
#
# Multi-Modell-Architektur: das Plugin laedt je Host-Rate (44,1 / 48 / 96 kHz)
# ein eigenes, spezifisch trainiertes Netz. Es gibt KEINEN Resampler im Plugin.
# Deshalb erzeugt dieses Skript drei getrennte Datensaetze:
#   - dataset_44100.csv  (Original-VocalSet, 44,1 kHz)
#   - dataset_48000.csv  (mit ffmpeg auf 48 kHz resampelt)
#   - dataset_96000.csv  (mit ffmpeg auf 96 kHz resampelt)
#
# Der Extractor (build-dsgen/pl_dataset_gen) liest die Rate aus der jeweiligen
# WAV und schreibt sie als eigene Spalte sr in jede Zeile.
#
# Aufruf:
#   tools/build_datasets.sh <pfad/zu/VocalSet.zip>
#
# Konfigurierbar per Umgebung:
#   PITCHLAB_DATASETS   Arbeitsverzeichnis (Default: <repo>/../pitchlab-datasets)
#   PL_DATASET_GEN      Pfad zum Extractor (Default: automatische Suche)
#   JOBS                Parallele Worker (Default: Kerne-1)
#
# Idempotent: bereits entpackte / resampelte Dateien werden uebersprungen, der
# Extractor setzt ueber die <out>.done-Datei fort. Ein zweiter Lauf ist billig.

set -euo pipefail

# ---- Repo-Wurzel und Arbeitsverzeichnis -----------------------------------
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${PITCHLAB_DATASETS:-$(cd "$REPO_ROOT/.." && pwd)/pitchlab-datasets}"

# ---- Argument pruefen ------------------------------------------------------
if [ "$#" -ne 1 ]; then
    echo "Aufruf: $0 <pfad/zu/VocalSet.zip>" >&2
    exit 1
fi
ZIP="$1"
if [ ! -f "$ZIP" ]; then
    echo "FEHLER: ZIP nicht gefunden: $ZIP" >&2
    exit 1
fi

# ---- Voraussetzungen pruefen ----------------------------------------------
if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "FEHLER: 'ffmpeg' fehlt. Bitte installieren (z. B. apt install ffmpeg)" >&2
    echo "        und danach dieses Skript erneut starten." >&2
    exit 1
fi
if ! command -v unzip >/dev/null 2>&1; then
    echo "FEHLER: 'unzip' fehlt. Bitte installieren (z. B. apt install unzip)" >&2
    exit 1
fi

# Extractor finden: explizit per Umgebung, sonst uebliche Build-Verzeichnisse.
if [ -n "${PL_DATASET_GEN:-}" ]; then
    TOOL="$PL_DATASET_GEN"
else
    TOOL=""
    for cand in "$REPO_ROOT/build-dsgen/pl_dataset_gen" \
                "$REPO_ROOT/build-core/pl_dataset_gen" \
                "$REPO_ROOT/build/pl_dataset_gen"; do
        if [ -x "$cand" ]; then TOOL="$cand"; break; fi
    done
fi
if [ -z "$TOOL" ] || [ ! -x "$TOOL" ]; then
    echo "FEHLER: Extractor 'pl_dataset_gen' nicht gefunden/ausfuehrbar." >&2
    echo "        Bauen mit:" >&2
    echo "          cmake -S \"$REPO_ROOT\" -B \"$REPO_ROOT/build-dsgen\" \\" >&2
    echo "                -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF \\" >&2
    echo "                -DPL_BUILD_DATASET_GEN=ON" >&2
    echo "          cmake --build \"$REPO_ROOT/build-dsgen\" --parallel" >&2
    echo "        oder PL_DATASET_GEN=/pfad/zu/pl_dataset_gen setzen." >&2
    exit 1
fi

# ---- Jobs: Default Kerne-1 -------------------------------------------------
if [ -z "${JOBS:-}" ]; then
    n="$(nproc 2>/dev/null || echo 2)"
    JOBS=$(( n > 2 ? n - 1 : 1 ))
fi

echo ">> Extractor:        $TOOL"
echo ">> ZIP:              $ZIP"
echo ">> Arbeitsverzeichnis: $WORK"
echo ">> Jobs:             $JOBS"

mkdir -p "$WORK"

# ---- 1) Entpacken (idempotent) --------------------------------------------
SRC_DIR="$WORK/VocalSet"
if [ ! -d "$SRC_DIR/FULL" ]; then
    echo ">> Entpacke nach $SRC_DIR"
    unzip -q "$ZIP" -d "$SRC_DIR"
else
    echo ">> Bereits entpackt: $SRC_DIR (uebersprungen)"
fi
if [ ! -d "$SRC_DIR/FULL" ]; then
    echo "FEHLER: '$SRC_DIR/FULL' fehlt nach dem Entpacken (unerwartetes ZIP-Layout)." >&2
    exit 1
fi

# ---- 2) Rekursive Liste der Original-WAVs (ohne macOS-Ressourcenforks) ----
wav_find() {
    # $1 = Wurzel; gibt sortierte *.wav-Pfade ohne ._*-Forks aus.
    find "$1" -type f -name '*.wav' -not -name '._*' | sort
}

# ---- 3) Resampeln (idempotent) --------------------------------------------
resample_tree() {
    local rate="$1" dest="$2"
    mkdir -p "$dest"
    local src rel out count=0 skip=0
    while IFS= read -r src; do
        rel="${src#"$SRC_DIR"/}"
        out="$dest/$rel"
        if [ -f "$out" ]; then
            skip=$((skip + 1))
            continue
        fi
        mkdir -p "$(dirname "$out")"
        ffmpeg -nostdin -loglevel error -y -i "$src" -ar "$rate" "$out"
        count=$((count + 1))
    done < <(wav_find "$SRC_DIR/FULL")
    echo ">> $dest: $count neu resampelt, $skip bereits vorhanden" >&2
}

DEST_48000="$WORK/VocalSet_48000"
DEST_96000="$WORK/VocalSet_96000"

echo ">> Resampel 44100 -> 48000"
resample_tree 48000 "$DEST_48000"
echo ">> Resampel 44100 -> 96000"
resample_tree 96000 "$DEST_96000"

# ---- 4) Listen je Rate -----------------------------------------------------
echo ">> Schreibe Dateilisten"
wav_find "$SRC_DIR/FULL" > "$WORK/list_44100.txt"
wav_find "$DEST_48000"  > "$WORK/list_48000.txt"
wav_find "$DEST_96000"  > "$WORK/list_96000.txt"

# ---- 5) Extractor je Rate (Fortsetzung via <out>.done, kein --overwrite) --
run_extract() {
    local rate="$1" list="$2" out="$3"
    echo ">> Extrahiere $rate Hz -> $out"
    "$TOOL" --list "$list" --out "$out" --jobs "$JOBS" --stats
}

run_extract 44100 "$WORK/list_44100.txt" "$WORK/dataset_44100.csv"
run_extract 48000 "$WORK/list_48000.txt" "$WORK/dataset_48000.csv"
run_extract 96000 "$WORK/list_96000.txt" "$WORK/dataset_96000.csv"

echo ">> Fertig. Datensaetze:"
echo "   $WORK/dataset_44100.csv"
echo "   $WORK/dataset_48000.csv"
echo "   $WORK/dataset_96000.csv"
