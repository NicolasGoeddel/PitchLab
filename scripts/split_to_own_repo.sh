#!/usr/bin/env bash
# =============================================================================
# split_to_own_repo.sh — PitchLab aus dem SPARTA-Monorepo herausloesen
# =============================================================================
#
# ZWECK
#   Erzeugt aus dem Unterordner `pitchlab/` (im SPARTA-Repo) einen eigenstaendigen
#   Branch `pitchlab-standalone` MIT HISTORIE (git subtree split) und pusht ihn
#   in ein neues, leeres Remote-Repo. Danach sind die Nacharbeiten im neuen
#   Repo zu erledigen (JUCE als Git-Submodul statt ../SDKs/JUCE usw.).
#
# WICHTIG
#   - Dieses Skript wird von der P7-QA **bewusst NICHT** ausgefuehrt. Es ist
#     eine dokumentierte Vorbereitung fuer den manuellen Umzug.
#   - Vor dem Ausfuehren: Arbeitsbaum sauber (`git status`), Platzhalter unten
#     anpassen.
#   - Der Branch wird lokal erzeugt und (erst) mit `git push` veroeffentlicht.
#   - Der endgueltige Projektname ist noch offen; siehe README-Abschnitt
#     "Umzug in ein eigenes Repo". Umbenennung spaeter an GENAU EINER Stelle:
#     `PL_PLUGIN_NAME` in `pitchlab/CMakeLists.txt`.
#
# AUFRUF
#   cd /home/nicolas/git/audio-plugins/SPARTA
#   bash pitchlab/scripts/split_to_own_repo.sh
#
# =============================================================================

set -euo pipefail

# --- Platzhalter anpassen ---------------------------------------------------
PREFIX="pitchlab"                                  # Quell-Unterordner im Monorepo
BRANCH="pitchlab-standalone"                       # neuer lokaler Branch
REMOTE_NAME="origin-pitchlab"                      # Name des neuen Remotes
REMOTE_URL="git@github.com:<USER>/pitchlab.git"    # <-- ZIEL-REPO EINTRAGEN
PUSH_REFSPEC="${BRANCH}:main"
# ----------------------------------------------------------------------------

if [ "$REMOTE_URL" = "git@github.com:<USER>/pitchlab.git" ]; then
    echo "FEHLER: Bitte REMOTE_URL in diesem Skript auf das Ziel-Repo setzen." >&2
    exit 1
fi

# 1) Sicherstellen, dass wir im Repo-Root mit sauberem Baum stehen.
git rev-parse --is-inside-work-tree >/dev/null
if [ -n "$(git status --porcelain)" ]; then
    echo "FEHLER: Arbeitsbaum nicht sauber. Bitte erst committen/stashen." >&2
    exit 1
fi

# 2) Historie des Unterordners in einen eigenstaendigen Branch extrahieren.
#    Das Ergebnis enthaelt nur die Dateien aus `pitchlab/`, aber mit voller
#    Commit-Historie, die diesen Ordner beruehrt haben.
echo "==> git subtree split --prefix=${PREFIX} -b ${BRANCH}"
git subtree split --prefix="${PREFIX}" -b "${BRANCH}"

# 3) Neues Remote anlegen (idempotent) und Branch pushen.
if git remote get-url "${REMOTE_NAME}" >/dev/null 2>&1; then
    echo "==> Remote '${REMOTE_NAME}' existiert bereits, URL wird aktualisiert."
    git remote set-url "${REMOTE_NAME}" "${REMOTE_URL}"
else
    echo "==> git remote add ${REMOTE_NAME} ${REMOTE_URL}"
    git remote add "${REMOTE_NAME}" "${REMOTE_URL}"
fi

echo "==> git push ${REMOTE_NAME} ${PUSH_REFSPEC}"
git push "${REMOTE_NAME}" "${PUSH_REFSPEC}"

# =============================================================================
# NACHARBEITEN IM NEUEN REPO (manuell, nach dem Push)
# =============================================================================
#
# 1) JUCE als Git-Submodul hinzufuegen (statt ../SDKs/JUCE aus dem Monorepo):
#      cd <neues-repo>
#      git submodule add https://github.com/juce-framework/JUCE third_party/JUCE
#      cd third_party/JUCE && git checkout 8.0.12 && cd ../..
#      git commit -m "JUCE 8.0.12 als Submodul"
#
# 2) .gitmodules pruefen/ergaenzen (wird von `git submodule add` erzeugt):
#      [submodule "third_party/JUCE"]
#          path = third_party/JUCE
#          url = https://github.com/juce-framework/JUCE
#
# 3) JUCE_PATH-Default in CMakeLists.txt anpassen:
#      # vorher (Monorepo):
#      set(JUCE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../SDKs/JUCE" CACHE PATH "Pfad zu JUCE")
#      # nachher (eigenes Repo):
#      set(JUCE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JUCE" CACHE PATH "Pfad zu JUCE")
#
# 4) Test-Build: SAF ist NUR fuer den A/B-Null-Test als Referenz noetig. In
#    einem eigenstaendigen Repo ohne ../SDKs/Spatial_Audio_Framework entweder
#    SAF ebenfalls als Submodul einbinden ODER den A/B-Null-Test im
#    eigenstaendigen Repo deaktivieren (das Produktions-Target braucht kein SAF).
#
# 5) Optional: Endgueltigen Projektnamen setzen — NUR `PL_PLUGIN_NAME` in
#    `CMakeLists.txt`. Daraus folgen automatisch Produktname, Bundle-ID-Basis,
#    Fenstertitel (JucePlugin_Name) und Artefaktnamen; `PLUGIN_CODE`, `LV2URI`
#    und BUNDLE_ID sind separat in CMakeLists.txt zu setzen (siehe README).
#
# 6) Frischer Build + `ctest` im neuen Repo, danach Tag `v1.0.0`.
# =============================================================================

echo "==> Fertig. Branch '${BRANCH}' wurde nach '${REMOTE_NAME}/${PUSH_REFSPEC}' gepusht."
echo "    Nacharbeiten siehe Kommentarblock am Ende dieses Skripts und README."
