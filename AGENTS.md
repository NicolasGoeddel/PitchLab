# AGENTS.md — PitchLab

## Projekt
DPF-basiertes Echtzeit-Pitch-Shift-Plugin (CLAP/LV2/VST3/Standalone) mit
Dear-ImGui-Oberfläche. Kern-DSP ist reines C11 ohne Host-Abhängigkeit.

## Auftragsklärung (verbindlich)
- Auf eine **Frage** wird nur geantwortet. Keine Umsetzung, kein Sub-Task, kein Tool-Aufruf, der Dateien ändert.
- Umsetzung (Code, Tests, Doku-Änderungen, Commits, Refactorings, Sub-Tasks an andere Modi)
  startet **ausschließlich** nach ausdrücklicher Freigabe des Nutzers.
- Vor jedem Start einer Implementierung ist zu **fragen**, ob sie begonnen werden soll —
  auch dann, wenn der nächste Schritt offensichtlich erscheint.
- Vorschlagen ist erlaubt und erwünscht (Empfehlung, Alternativen, Aufwand, Risiko).
  Ausführen ist es nicht.
- Bei mehrdeutigen Anfragen: erst rückfragen, dann handeln.
- Ein „Ja“/„mach das“/„weiter“ bezieht sich nur auf den **genannten** Umfang, nicht auf Folgepakete.

## Execution Rules
- **STRICTLY NO SUBAGENTS:** Do NOT use `invoke_subagent` or spawn any background subagents (`research`, `self`, etc.).
- Execute all file reads, code searches, planning, and edits directly in the main context thread.
- Only spawn a subagent if the user explicitly types the word "subagent" in their prompt.

### Umfang und Rückfrage (Lehre aus dem Kaltstart-Vorfall)
- **Umfang ist Umfang.** Ein Auftrag über zwei benannte Korrekturen liefert genau diese zwei.
  Keine zusätzlichen Mechanismen, keine „Verbesserungen nebenbei“, keine zweiten Baustellen —
  auch dann nicht, wenn sie technisch nötig erscheinen.
- **Was außerhalb des Umfangs nötig scheint, wird gefragt, nicht gemacht.** Ein Zwang, der
  nicht im Auftrag steht, ist eine Rückfrage wert, keine stille Erweiterung.
- **Konstanten mit Verhaltenswirkung sind Design-Änderungen.** Zeitkonstanten, Vorlaufzeiten,
  Blendenlängen, Schwellen: Wer sie ändert, ändert das hörbare Verhalten und muss das vorher
  zur Entscheidung stellen.
- **Erst messen, dann ändern.** Jede Verhaltensänderung braucht einen Beleg, der **vor** dem
  Eingriff erhoben wurde. Ein Eingriff ohne vorherigen Beleg ist ein Fehler, auch wenn er
  hinterher richtig wirkt.
- **Nebenwirkungen vor dem Bauen benennen.** Latenz, Rechenlast, Einschaltverhalten, Klang:
  was der Umbau kostet, gehört in den Vorschlag, nicht in den Bericht danach.
- **Ein Fix, der ein neues Problem schafft, ist kein Fix.** Ein Sonderweg gegen einen Klick,
  der eine hörbare Verzögerung erzeugt, ist ein Tauschgeschäft — vorher abwägen, nicht
  hinterher entdecken.
- Es geht um die Arbeitsweise, nicht um ein Verbot von Änderungen: Änderungen sind erwünscht,
  aber im vereinbarten Rahmen und mit vorheriger Rückfrage, wenn der Rahmen zu eng wird.

## Sub-Tasks und Berichtspflicht
- Ein Sub-Task (anderer Modus) hat seinen eigenen Kontext. Der Orchestrator sieht
  ausschließlich dessen Abschlussbericht, nicht den Dialog mit dem Nutzer.
- Jeder Sub-Task muss im `result` ausdrücklich festhalten:
  - welche Entscheidungen und Freigaben der Nutzer **im laufenden Dialog** getroffen hat,
  - welche Referenzdateien geändert wurden, mit welcher Begründung und welchem Delta,
  - welche Zusagen gemacht wurden (z. B. „wird in WP-X nachgeholt“),
  - welche Punkte offen blieben.
- Der Orchestrator darf fehlende Angaben nicht als „nicht geschehen“ auslegen, sondern
  muss sie am Code bzw. am Arbeitsbaum prüfen und den Nutzer fragen, bevor er etwas
  zurückdreht.

## Kommunikation
- Antwort-Ebene zuerst: erst die Wirkung (was ändert sich beim Hören, Bedienen,
  Messen), dann der Mechanismus. Datei-, Funktions- und Feldnamen sind Beleg,
  nicht Erklärung.
- Der Nutzer liest den Code nicht. Symbolnamen, Struct-Felder, Zeilennummern und
  Aufzählungen von Funktionsinterna ersetzen keine Erklärung; sie dürfen einen
  Satz stützen, nicht dessen Stelle einnehmen.
- Fachbegriffe bei erster Verwendung in einem Halbsatz erklären oder durch eine
  Alltagsanalogie ersetzen. Anglizismen nur mit kurzer Erläuterung (Beispiele:
  seqlock, in-place, deterministic, Golden/Referenzdatei).
- Kontext und Denkmodell mitliefern: Der Nutzer hat solides technisches Grundwissen,
  braucht aber bei tieferen DSP-/Systemthemen kurz das große Bild drumherum (was
  passiert akustisch/physikalisch, welches Problem wird gelöst, warum ist der Wert
  relevant?), bevor Zahlen, Schwellen oder Spezialbegriffe fallen. Lieber eine
  anschauliche Analogie in zwei Sätzen als kommentarloses Fach-Stakkato.
- Länge: auf eine Frage zuerst höchstens fünf Sätze Kernantwort, danach
  höchstens fünf Stichpunkte; Details nur auf Nachfrage. Keine Antwort, die
  länger als die Frage ist, ohne Grund (Sicherheitsrisiko, Abweichung,
  Entscheidung).
- Jede inhaltliche Antwort endet mit einem Absatz „Was heißt das für dich?“ —
  ein bis drei Zeilen mit der praktischen Konsequenz.
- Empfehlungen statt Vollanalyse: Empfehlung, ein bis zwei Alternativen, Aufwand
  (S/M/L), Risiko. Keine vollständige Inventur, wenn nur eine Entscheidung
  gebraucht wird.
- Bei Rückfragen: in einfacher Sprache fragen, nicht mit Code-Dump.
- Die Regeln gelten auch für Sub-Tasks gegenüber dem Nutzer und für die
  Zusammenfassung, die der Orchestrator weiterreicht.

## Build
Voraussetzung: CMake >= 3.22, C/C++17-Compiler sowie die Submodule `DPF` und
`Dear ImGui` unter `third_party/DPF` und `third_party/imgui`. Beide werden mit
`git submodule update --init --recursive` geholt; abweichende Pfade sind über
`-DDPF_PATH=...` / `-DIMGUI_PATH=...` möglich.

- Release:        make
                  (DPF Release-Build nach `build-dpf/`; erzeugt die vier
                   Artefakte CLAP, LV2, VST3 und Standalone)
- Debug:          make debug
                  (eigenes Verzeichnis `build-dpf-debug`)
- Tests:          make test
                  (setzt `-DPL_BUILD_TESTS=ON`, Build-Verzeichnis `build-core`,
                   ruft `ctest -L core`; enthält die DPF-Tests, weil `PL_WITH_DPF`
                   Default `ON` ist)
                  NN=0 schaltet das neuronale Formant-Mapping ab
                  (`make NN=0`, `make test NN=0`); Default ist `NN=1`.
                  `engine_stability` ist NICHT enthalten (Label `slow`, Target hinter
                  `PL_ENABLE_ENGINE_STABILITY_TEST` Default `OFF`); der Langlauf läuft
                  ausschließlich einmal am Ende von `scripts/ci.sh` (Schritt 4).
- DPF-Tests:      make test-dpf
                  (`dpf_adapter`, `dpf_presets`, `dpf_viz` unter ASan/UBSan)
- Install:        make install / make uninstall
                  (CLAP/VST3/LV2/Standalone nach `$(DESTDIR)$(INSTALL_*)`)
- Direkt:         cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
                  cmake --build build --parallel
                  (`PL_WITH_DPF` ist Default `ON`; ergibt dasselbe Plugin-Ziel)
- Core ohne Host (WP-10): cmake -S . -B build-core -DPL_WITH_DPF=OFF -DPL_BUILD_TESTS=ON
                  cmake --build build-core --parallel
                  (Bei `OFF` entfallen `hosts/dpf`, OpenGL und Dear ImGui;
                   `pl_core` und die C-Tests bauen ohne Host-Abhängigkeit.)
- Tests direkt:   cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DPL_BUILD_TESTS=ON
                  cmake --build build-test --parallel
                  ctest --test-dir build-test --output-on-failure
- Sanitizer:      siehe README, Abschnitt „Sanitizer-Läufe“. Kurzform:
                  ASan/UBSan: `-DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1"`
                              `-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"`
                  TSan:       `-DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1"`
                              `-DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"`
                  (jeweils zusätzlich `-DPL_BUILD_TESTS=ON`, Debug-Build)
- Testgruppen (WP-11): ctest --test-dir build-test -L core   (alle Tests ohne
                  Referenzquellen; laeuft immer), -L ref       (ab_null und
                  latency_matrix; nur mit SAF/`pl_dsp_ref` sinnvoll).
- CI (WP-11/WP-34): ./scripts/ci.sh [--fast] [--no-sanitizers] [--jobs N]
                  (build-ci-core/-test/-asan/-tsan/-slow; Banner + Dauer je Schritt,
                   Exitcode 1 mit Schrittname bei Fehlschlag)
                  Schritt 1/3/4 bauen den reinen Kern (`-DPL_WITH_DPF=OFF`),
                  Schritt 2 den vollen DPF-Adapter (`-DPL_WITH_DPF=ON`).
                  Schritt 4 (build-ci-slow) baut NUR `pl_engine_stability_test`
                  (`-DPL_ENABLE_ENGINE_STABILITY_TEST=ON`, ohne DPF) und ruft
                  `ctest -R engine_stability`; `--fast` überspringt ihn.
                  Die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt
                  als akzeptiert; jede ANDERE Abweichung lässt den Schritt scheitern.

### Optionen (WP-10)
- `PL_WITH_DPF` (Default `ON`): schaltet den DPF-Adapter (`hosts/dpf`,
  CLAP/LV2/VST3/Standalone + Dear ImGui). Bei `OFF` bauen nur
  `pl_core`/`pl_dsp`/`pl_analysis`/`pl_midi` und die C-Tests — ohne
  DPF/OpenGL/ImGui.
- `PL_DPF_FORMATS` (Default `clap;lv2;vst3;jack`): speist `TARGETS` von
  `dpf_add_plugin`; `jack` ist der Standalone-Build.
- `DPF_PATH` / `IMGUI_PATH` (Default `third_party/DPF` / `third_party/imgui`):
  abweichende Submodul-Pfade.
- `PL_ENABLE_FORMANT_NN` (Default `OFF`): schaltet das neuronale
  Formant-Mapping im LPC-Pfad; `make`/`make test` setzen es über `NN` (Default `1`).
- `PL_BUILD_AB_NULL_TEST` (Default `ON`): gated die Referenz-Builds
  (SAF-Vendorkopie, `pl_dsp_ref`). Bei `OFF` bauen `ab_null` und
  `latency_matrix` nicht und skippen in `ctest` sichtbar (Exitcode 0).

Hinweis: `make`/`make debug` benötigen die vier Plugin-Artefakte
(CLAP/LV2/VST3/Standalone) unter `build-dpf/bin/` und prüfen deren
Vorhandensein.

## Temporäre Arbeitsdateien
- Messprogramme, Prototypen, Einmal-Skripte, Zwischenergebnisse und kompilierte
  Test-Binaries gehören nach `tmp/` im Projekt-Root.
- `/tmp` (System-Temp) wird dafür nicht mehr verwendet.
- `tmp/` ist per `.gitignore` ausgenommen (`tmp/*`, Ausnahme `tmp/.gitkeep`);
  nichts daraus wird committet.
- Der Inhalt von `tmp/` ist Wegwerf-Material und darf jederzeit gelöscht werden.

## Schichtregeln
- src/core, src/dsp, src/analysis, src/midi: NUR C11. Keine Includes aus
  DPF, Dear ImGui, Host-SDKs. Keine C++-Features, keine Exceptions, kein RTTI.
- Öffentliche Symbole mit Präfix `pl_`; neue Dateien `pl_<modul>.{c,h}`.
- Host-spezifischer Code ausschließlich unter hosts/dpf.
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
- `engine_stability` läuft nur am Ende von `scripts/ci.sh` (Label `slow`),
  nie im normalen `make test`/`ctest -L core`; Schwelle (T2) unverändert.
- Jeder neue Parameter: Eintrag im Deskriptor, UI-Bindung, docs/PARAMETERS.md.
- Jede Routing-Änderung: docs/SIGNAL_PATHS.md aktualisieren (oder generieren).
- A/B-Null-Test: Bit-Identität ist **Mittel zum Zweck, kein Ziel an sich**.
  Bei beabsichtigten DSP-Änderungen (inkl. SIMD, anderer FFT, anderer
  Datenlayouts) dürfen Referenzdateien neu erzeugt werden, sofern die Abweichung
  begründet wird (unhörbar oder bewusst besser) und **der Nutzer vor dem Commit
  ausdrücklich informiert wird**, welche Referenzdateien sich ändern.
- T2 (14–16 kHz, 1.2554 dB) ist eine akzeptierte Einschränkung: Schwelle
  NICHT anpassen.

## Dokumentationspflicht
- `OPEN_TOPICS.md` (Repo-Root): Zentrale Übergabe- und Themenliste für neue Chats.
  - Für jedes neue Feature / Arbeitspaket wird ein **neuer Chat** gestartet, der
    zu Beginn `OPEN_TOPICS.md` liest (zusammen mit `AGENTS.md`).
  - Nach Abschluss und Merge eines Features nach `main` wird `OPEN_TOPICS.md`
    verbindlich aktualisiert: erledigte Punkte entfernen/bereinigen und
    offene Themen, Nebenbefunde, bewusste Trade-offs sowie bekannte Altlasten
    (außerhalb des gerade abgeschlossenen Features) dort festhalten.
- docs/STATUS.md: Meilenstein/Fortschritt.
- docs/PARAMETERS.md: Bereich, Default, Automatisierbarkeit, Wirkstelle.
- docs/SIGNAL_PATHS.md: Routing/Modus-Diagramm.
- ROADMAP.md: Status pflegen — `✅️` fertig, `🚧` in Arbeit, `⬜` geplant; ein
  Arbeitspaket ist erst abgeschlossen, wenn sein Gate erfüllt und der Status in
  der Status-Tabelle und in der Überschrift gesetzt ist.
- Keine Latenzangabe doppelt pflegen; Referenz ist die gemeldete Latenz.

## Verboten
- Kein `add_subdirectory` im SPARTA-Root; ../SDKs nicht verändern.
- Keine Host-/DPF-/ImGui-Abhängigkeiten in Core-Modulen.
- Kein Threshold-Tuning, um Tests grün zu machen.
- Keine Änderung der Parameter-IDs oder Choice-Indizes ohne Migration.
- Keine Commits von build*/, Binaries oder Editor-Temp-Dateien.
- Kein `git push`/Release ohne explizite Freigabe.
