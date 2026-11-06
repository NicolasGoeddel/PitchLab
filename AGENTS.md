# AGENTS.md — PitchLab

## Projekt
JUCE- und (geplant) DPF-basiertes Echtzeit-Pitch-Shift-Plugin.
Kern-DSP ist reines C11 ohne Host-Abhängigkeit.

## Build
Voraussetzung: CMake >= 3.22, C/C++17-Compiler, JUCE-Quellen. JUCE liegt als
git-Submodul unter `third_party/JUCE` (gepinnt auf 8.0.12) und wird mit
`git submodule update --init --recursive` geholt; ein abweichender Pfad ist
über `-DJUCE_PATH=...` möglich.

- Release:        make
- Debug:          make debug
- Tests:          make test
                  (setzt `-DPL_BUILD_TESTS=ON`, Build-Verzeichnis `build-test`, ruft `ctest`)
- Direkt:         cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
                  cmake --build build --parallel
- Tests direkt:   cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DPL_BUILD_TESTS=ON
                  cmake --build build-test --parallel
                  ctest --test-dir build-test --output-on-failure
- Sanitizer:      siehe README, Abschnitt „Sanitizer-Läufe“. Kurzform:
                  ASan/UBSan: `-DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"`
                              `-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"`
                  TSan:       `-DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1"`
                              `-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"`
                  (jeweils zusätzlich `-DPL_BUILD_TESTS=ON`, Debug-Build)
- [ZIELZUSTAND, noch nicht implementiert] Core ohne Host:
                  cmake -S . -B build-core -DPL_WITH_JUCE=OFF
                  (Die Option `PL_WITH_JUCE` existiert derzeit NICHT. Aktuell
                   steht `add_subdirectory(JUCE)` unbedingt vor den Core-Libraries.)

Hinweis: `make`/`make debug` benötigen die drei Plugin-Artefakte
(VST3/LV2/Standalone) und prüfen deren Vorhandensein.

## Schichtregeln
- src/dsp, src/analysis, src/midi (später core/*): NUR C11. Keine Includes aus
  JUCE, DPF, Host-SDKs. Keine C++-Features, keine Exceptions, kein RTTI.
- Öffentliche Symbole mit Präfix `pl_`; neue Dateien `pl_<modul>.{c,h}`.
- Host-spezifischer Code ausschließlich unter hosts/juce und hosts/dpf.
- Neue Parameter zuerst im Parameter-Deskriptor, dann UI und Doku daraus.

## Realtime-Regeln (Audio-Thread)
- Keine Allokation, kein free, kein Lock, kein Log, kein Datei-IO, kein
  String-Lookup (auch kein getRawParameterValue im Block!).
- Alle Puffer in prepare()/service() vorallokieren.
- Parameterzugriff im Audio-Thread nur über den Block-Snapshot.
- Rekonfiguration (FFT/Oversampling/Kanäle/Routing) nur als Request;
  Ausführung auf dem Message-Thread.
- Latenz nur an einer Stelle berechnen und melden.
- Denormals/NaN absichern; keine unendlichen Zustände.

## Tests (Pflicht)
- Jede neue C-Datei bekommt ein Testtarget in tests/CMakeLists.txt und einen
  ctest-Eintrag.
- Jeder neue Parameter: Eintrag im Deskriptor, UI-Bindung, docs/PARAMETERS.md.
- Jede Routing-Änderung: docs/SIGNAL_PATHS.md aktualisieren (oder generieren).
- A/B-Null-Test muss bit-identisch bleiben, solange keine DSP-Änderung
  beabsichtigt ist (dann Test anpassen und begründen).
- T2 (14–16 kHz, 1.2554 dB) ist eine akzeptierte Einschränkung: Schwelle
  NICHT anpassen.

## Dokumentationspflicht
- docs/STATUS.md: Meilenstein/Fortschritt.
- docs/PARAMETERS.md: Bereich, Default, Automatisierbarkeit, Wirkstelle.
- docs/SIGNAL_PATHS.md: Routing/Modus-Diagramm.
- ROADMAP.md: Status pflegen — `✅️` fertig, `🚧` in Arbeit, `⬜` geplant; ein
  Arbeitspaket ist erst abgeschlossen, wenn sein Gate erfüllt und der Status in
  der Status-Tabelle und in der Überschrift gesetzt ist.
- Keine Latenzangabe doppelt pflegen; Referenz ist die gemeldete Latenz.

## Verboten
- Kein `add_subdirectory` im SPARTA-Root; ../SDKs nicht verändern.
- Keine neuen JUCE-Abhängigkeiten in Core-Modulen.
- Kein Threshold-Tuning, um Tests grün zu machen.
- Keine Änderung der Parameter-IDs oder Choice-Indizes ohne Migration.
- Keine Commits von build*/, Binaries oder Editor-Temp-Dateien.
- Kein `git push`/Release ohne explizite Freigabe.
