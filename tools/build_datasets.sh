#!/usr/bin/env bash
#
# PitchLab - baut die Trainings-Datensaetze je Samplerate.
#
# Multi-Modell-Architektur: das Plugin laedt je Host-Rate (44,1 / 48 / 96 kHz)
# ein eigenes, spezifisch trainiertes Netz. Es gibt KEINEN Resampler im Plugin.
# Deshalb erzeugt dieses Skript drei getrennte Datensaetze:
#   - dataset_44100.csv  (Quelle unveraendert, 44,1 kHz)
#   - dataset_48000.csv  (mit ffmpeg auf 48 kHz resampelt)
#   - dataset_96000.csv  (mit ffmpeg auf 96 kHz resampelt)
#
# Der Extractor (build-dsgen/pl_dataset_gen) liest die Rate aus der jeweiligen
# WAV und schreibt sie als eigene Spalte sr in jede Zeile.
#
# Quelle: entweder eine VocalSet-ZIP (wird entpackt) ODER ein bereits
# entpacktes Verzeichnis (wird direkt als Wurzel verwendet). In beiden Faellen
# werden rekursiv alle *.wav (ohne ._*-Ressourcenforks) gesucht.
#
# Aufruf:
#   tools/build_datasets.sh <pfad/zu/VocalSet.zip>
#   tools/build_datasets.sh <pfad/zu/entpacktem/VocalSet>
#   tools/build_datasets.sh --help
#
# Konfigurierbar per Umgebung:
#   PITCHLAB_DATASETS   Arbeitsverzeichnis (Default: <repo>/build-dg/datasets)
#   PL_DATASET_GEN      Pfad zum Extractor (Default: automatische Suche)
#   JOBS                Parallele Worker (Default: Kerne-1)
#
# Arbeitsregel: Erzeugte Dateien bleiben IM Repo-Baum. Der Default liegt deshalb
# unter build-dg/datasets (durch build*/ in .gitignore unversioniert) und nicht
# neben oder ausserhalb des Repos. PITCHLAB_DATASETS bleibt ueberschreibbar.
#
# Fehlt der Extractor, baut dieses Skript ihn einmalig ohne DPF/Host
# (CMake-Option PL_WITH_DPF=OFF) in build-dsgen/ und nutzt ihn danach.
#
# Erzeugte Dateien im Arbeitsverzeichnis:
#   VocalSet_48000/   VocalSet_96000/   (resampelte Baeume, gleiche Struktur)
#   list_44100.txt  list_48000.txt  list_96000.txt
#   dataset_44100.csv  dataset_48000.csv  dataset_96000.csv
#
# Idempotent: bereits entpackte / resampelte Dateien werden uebersprungen, der
# Extractor setzt ueber die <out>.done-Datei fort. Ein zweiter Lauf ist billig.

set -euo pipefail

usage() {
    cat <<'EOF'
PitchLab - Datensatz-Generator je Samplerate

AUFRUF:
  tools/build_datasets.sh <pfad/zu/VocalSet.zip>
  tools/build_datasets.sh <pfad/zu/entpacktem/VocalSet>
  tools/build_datasets.sh --help | -h

QUELLE:
  Eine .zip wird entpackt; ein Verzeichnis wird direkt als Wurzel genommen.
  In beiden Faellen werden rekursiv alle *.wav (ohne ._*-Forks) gesucht.

UMGEBUNGSVARIABLEN:
  PITCHLAB_DATASETS  Arbeitsverzeichnis (Default: <repo>/build-dg/datasets;
                     liegt im Repo-Baum und ist per build*/ unversioniert)
  PL_DATASET_GEN     Pfad zum Extractor pl_dataset_gen (Default: Auto-Suche in
                     build-dsgen/, build-core/, build/; fehlt er, wird er
                     einmalig ohne DPF/Host in build-dsgen/ gebaut)
  JOBS               Parallele Worker (Default: Kerne-1)

VORAUSSETZUNGEN:
  ffmpeg             immer (Resampling auf 48/96 kHz)
  unzip              nur beim ZIP-Aufruf
  pl_dataset_gen     gebauter Extractor (siehe Fehlermeldung beim Start)

ERZEUGT (im Arbeitsverzeichnis):
  VocalSet_48000/, VocalSet_96000/   resampelte Baeume (gleiche Struktur)
  list_44100.txt, list_48000.txt, list_96000.txt
  dataset_44100.csv, dataset_48000.csv, dataset_96000.csv

BEISPIEL:
  tools/build_datasets.sh tmp/VocalSet
  PITCHLAB_DATASETS="$PWD/build-dg/datasets" JOBS=8 \
      tools/build_datasets.sh tmp/VocalSet.zip
EOF
}

case "${1:-}" in
    -h|--help)
        usage
        exit 0
        ;;
esac

# ---- Repo-Wurzel und Arbeitsverzeichnis -----------------------------------
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${PITCHLAB_DATASETS:-$REPO_ROOT/build-dg/datasets}"

# ---- Argument pruefen ------------------------------------------------------
if [ "$#" -ne 1 ]; then
    echo "FEHLER: genau ein Argument erwartet (ZIP oder Verzeichnis)." >&2
    echo "        Hilfe: $0 --help" >&2
    exit 1
fi
SOURCE="$1"
if [ ! -e "$SOURCE" ]; then
    echo "FEHLER: Quelle nicht gefunden: $SOURCE" >&2
    exit 1
fi

# ---- Voraussetzungen pruefen ----------------------------------------------
# ffmpeg immer (Resampling), unzip nur beim ZIP-Aufruf.
if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "FEHLER: 'ffmpeg' fehlt. Bitte installieren (z. B. apt install ffmpeg)" >&2
    echo "        und danach dieses Skript erneut starten." >&2
    exit 1
fi

# Extractor finden: explizit per Umgebung, sonst uebliche Build-Verzeichnisse.
# Eine gesetzte PL_DATASET_GEN wird respektiert (nicht ueberschrieben).
AUTO_BUILD=1
if [ -n "${PL_DATASET_GEN:-}" ]; then
    TOOL="$PL_DATASET_GEN"
    AUTO_BUILD=0
else
    TOOL=""
    for cand in "$REPO_ROOT/build-dsgen/pl_dataset_gen" \
                "$REPO_ROOT/build-core/pl_dataset_gen" \
                "$REPO_ROOT/build/pl_dataset_gen"; do
        if [ -x "$cand" ]; then TOOL="$cand"; break; fi
    done
fi

if [ -z "$TOOL" ] || [ ! -x "$TOOL" ]; then
    if [ "$AUTO_BUILD" -eq 0 ]; then
        # Explizit gesetzter Pfad: nicht stillschweigend ersetzen, sondern melden.
        echo "FEHLER: PL_DATASET_GEN ist gesetzt, zeigt aber auf keine" >&2
        echo "        ausfuehrbare Datei: $TOOL" >&2
        echo "        Variable korrigieren oder entfernen, dann baut das Skript selbst." >&2
        exit 1
    fi
    DSGEN_BUILD="$REPO_ROOT/build-dsgen"
    echo ">> Extractor fehlt -> baue pl_dataset_gen ohne DPF/Host in $DSGEN_BUILD"
    cmake -S "$REPO_ROOT" -B "$DSGEN_BUILD" \
          -DCMAKE_BUILD_TYPE=Release -DPL_WITH_DPF=OFF \
          -DPL_BUILD_DATASET_GEN=ON
    cmake --build "$DSGEN_BUILD" --parallel
    TOOL="$DSGEN_BUILD/pl_dataset_gen"
    if [ ! -x "$TOOL" ]; then
        echo "FEHLER: Extractor wurde gebaut, ist aber nicht ausfuehrbar: $TOOL" >&2
        echo "        Bauausgabe oben pruefen und das Skript erneut starten." >&2
        exit 1
    fi
fi

# ---- Jobs: Default Kerne-1 -------------------------------------------------
if [ -z "${JOBS:-}" ]; then
    n="$(nproc 2>/dev/null || echo 2)"
    JOBS=$(( n > 2 ? n - 1 : 1 ))
fi

echo ">> Extractor:          $TOOL"
echo ">> Arbeitsverzeichnis: $WORK"
echo ">> Jobs:               $JOBS"

mkdir -p "$WORK"

# ---- Quelle aufloesen: ZIP (entpacken) oder Verzeichnis (direkt) ----------
if [ -d "$SOURCE" ]; then
    # Verzeichnis: Wurzel IST das Verzeichnis selbst (nicht /FULL).
    SRC_DIR="$(cd "$SOURCE" && pwd)"
    echo ">> Quelle:             $SRC_DIR (Verzeichnis, direkt verwendet)"
elif [ -f "$SOURCE" ]; then
    case "$SOURCE" in
        *.zip|*.ZIP) ;;
        *)
            echo "FEHLER: Datei ist keine .zip: $SOURCE" >&2
            exit 1
            ;;
    esac
    if ! command -v unzip >/dev/null 2>&1; then
        echo "FEHLER: 'unzip' fehlt. Bitte installieren (z. B. apt install unzip)" >&2
        exit 1
    fi
    UNZIP_DIR="$WORK/VocalSet"
    if [ ! -d "$UNZIP_DIR" ]; then
        echo ">> Entpacke nach $UNZIP_DIR"
        mkdir -p "$UNZIP_DIR"
        unzip -q "$SOURCE" -d "$UNZIP_DIR"
    else
        echo ">> Bereits entpackt: $UNZIP_DIR (uebersprungen)"
    fi
    # VCTK/VocalSet-ZIPs legen ihre Aufnahmen unter FULL/ ab. Fehlt das,
    # wird das Entpackverzeichnis selbst als Wurzel genommen.
    if [ -d "$UNZIP_DIR/FULL" ]; then
        SRC_DIR="$UNZIP_DIR/FULL"
    else
        SRC_DIR="$UNZIP_DIR"
    fi
    echo ">> Quelle:             $SOURCE (ZIP) -> $SRC_DIR"
else
    echo "FEHLER: Quelle ist weder Datei noch Verzeichnis: $SOURCE" >&2
    exit 1
fi

# ---- 2) Rekursive Liste der WAVs (ohne macOS-Ressourcenforks) -------------
wav_find() {
    # $1 = Wurzel; gibt sortierte *.wav-Pfade ohne ._*-Forks aus.
    find "$1" -type f -name '*.wav' -not -name '._*' | sort
}

# Mindestens eine WAV unter der Wurzel (rekursiv) - sonst klare Fehlermeldung.
WAV_COUNT="$(wav_find "$SRC_DIR" | wc -l)"
if [ "$WAV_COUNT" -eq 0 ]; then
    echo "FEHLER: keine WAV-Dateien (*.wav, ohne ._*) unter: $SRC_DIR" >&2
    echo "        Struktur pruefen oder ein anderes Quellverzeichnis angeben." >&2
    exit 1
fi
echo ">> WAV-Dateien:        $WAV_COUNT (rekursiv unter $SRC_DIR)"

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
    done < <(wav_find "$SRC_DIR")
    echo ">> $dest: $count neu resampelt, $skip bereits vorhanden" >&2
}

DEST_48000="$WORK/VocalSet_48000"
DEST_96000="$WORK/VocalSet_96000"

echo ">> Resampel auf 48000 Hz"
resample_tree 48000 "$DEST_48000"
echo ">> Resampel auf 96000 Hz"
resample_tree 96000 "$DEST_96000"

# ---- 4) Listen je Rate -----------------------------------------------------
echo ">> Schreibe Dateilisten"
wav_find "$SRC_DIR"     > "$WORK/list_44100.txt"
wav_find "$DEST_48000"  > "$WORK/list_48000.txt"
wav_find "$DEST_96000"  > "$WORK/list_96000.txt"

# ---- 5) Extractor je Rate (Fortsetzung via <out>.done, kein --overwrite) --
# WP-75: Anzahl exportierter Reflexionskoeffizienten. Der C-Kern rechnet mit
# Ordnung 64; das neuronale Netz soll den vollen Vektor sehen (vorher 12).
COEFS="${COEFS:-64}"

run_extract() {
    local rate="$1" list="$2" out="$3"
    echo ">> Extrahiere $rate Hz -> $out (coefficients=$COEFS)"
    "$TOOL" --list "$list" --out "$out" --jobs "$JOBS" --stats \
            --coefficients "$COEFS"
}

run_extract 44100 "$WORK/list_44100.txt" "$WORK/dataset_44100.csv"
run_extract 48000 "$WORK/list_48000.txt" "$WORK/dataset_48000.csv"
run_extract 96000 "$WORK/list_96000.txt" "$WORK/dataset_96000.csv"

echo ">> Fertig. Datensaetze:"
echo "   $WORK/dataset_44100.csv"
echo "   $WORK/dataset_48000.csv"
echo "   $WORK/dataset_96000.csv"
