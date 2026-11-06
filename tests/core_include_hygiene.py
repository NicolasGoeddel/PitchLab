#!/usr/bin/env python3
"""WP-10: Mechanischer Include-Grenzen-Check fuer die Core-Module.

Prueft die Quellen von src/dsp, src/analysis und src/midi auf:
  * ausschliesslich .c/.h-Dateien (kein C++ erzwungen),
  * keine Includes auf JUCE, JuceHeader.h, DPF (DistrhoPlugin*/DPF) oder
    Host-SDKs.

Bei jedem Befund wird Datei und Zeile genannt; der Exitcode ist 1. Ohne
Befund ist der Exitcode 0. Der Check ist bewusst billig (Heuristik) und wird
als ctest-Eintrag `core_include_hygiene` registriert. Er laeuft unabhaengig
von PL_WITH_JUCE.
"""

import os
import re
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CORE_DIRS = [
    os.path.join(REPO_ROOT, "src", "core"),
    os.path.join(REPO_ROOT, "src", "dsp"),
    os.path.join(REPO_ROOT, "src", "analysis"),
    os.path.join(REPO_ROOT, "src", "midi"),
]

ALLOWED_EXTENSIONS = {".c", ".h"}

# Host-/Adapter-Abhaengigkeiten, die im Core NICHTS zu suchen haben.
# Substring-Suche (case-insensitiv), damit auch Pfadpraefixe wie
# "juce_core/juce_core.h" oder "DistrhoPlugin.hpp" erkannt werden.
FORBIDDEN_INCLUDE = re.compile(r"juce|juceheader|distrho|dpf", re.IGNORECASE)

INCLUDE_LINE = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')

# Dateien, die nur als Platzhalter existieren, werden ignoriert.
IGNORED_NAMES = {".gitkeep"}


def check_file(path, findings):
    name = os.path.basename(path)
    ext = os.path.splitext(name)[1].lower()

    if ext not in ALLOWED_EXTENSIONS:
        findings.append(
            (path, 0,
             "Dateiendung '%s' ist kein C11 (.c/.h) — C++ im Core nicht erlaubt"
             % (ext or "<keine>"))
        )
        return

    with open(path, "r", encoding="utf-8", errors="replace") as fh:
        for lineno, line in enumerate(fh, start=1):
            stripped = line.strip()
            if not stripped.startswith("#"):
                continue
            m = INCLUDE_LINE.match(line)
            if not m:
                continue
            target = m.group(1)
            if FORBIDDEN_INCLUDE.search(target):
                findings.append(
                    (path, lineno,
                     "verbotener Host-/SDK-Include: %s" % (target,))
                )


def main():
    findings = []
    scanned = 0

    for core_dir in CORE_DIRS:
        if not os.path.isdir(core_dir):
            continue
        for dirpath, _dirnames, filenames in os.walk(core_dir):
            for fname in sorted(filenames):
                if fname in IGNORED_NAMES:
                    continue
                scanned += 1
                check_file(os.path.join(dirpath, fname), findings)

    if findings:
        print("core_include_hygiene: FAIL — %d Befund(e):" % len(findings))
        for path, lineno, msg in findings:
            rel = os.path.relpath(path, REPO_ROOT)
            if lineno > 0:
                print("  %s:%d: %s" % (rel, lineno, msg))
            else:
                print("  %s: %s" % (rel, msg))
        return 1

    print("core_include_hygiene: OK — %d Datei(en) geprueft, keine Verstoesse."
          % scanned)
    return 0


if __name__ == "__main__":
    sys.exit(main())
