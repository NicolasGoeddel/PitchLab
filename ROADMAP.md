# ROADMAP — PitchLab

- **Status:** geplant, keine Implementierung in diesem Dokument
- **Grundlage:** [Architektur-Review](docs/ARCHITECTURE_REVIEW.md), Findings F1–F15, Zielarchitektur §4, Migrationsreihenfolge §5
- **Verbindlich:** [AGENTS.md](AGENTS.md). Alle dort definierten Schicht-, Realtime-, Test- und Dokumentationsregeln gelten unverändert.

## 1. Zielbild

PitchLab wird ein modularer, host-neutraler C11-Kern, in dem Orchestrierung, Parameter, Routing, Zustand und Latenz an genau einer Stelle liegen. Host-Adapter für JUCE und DPF sind dünne Übersetzer; DSP-, Analyse-, MIDI- und Formant-Stufen werden über klar definierte C-Interfaces gesteckt und einzeln getestet. Live-Betrieb bleibt nicht verhandelbar: keine Allokation, Locks oder Logs im Audio-Thread, deterministische Latenzmeldung, CPU-Reserve und ein nach Überlast wiederherstellbarer Zustand. Drei Feature-Achsen werden strukturell vorbereitet: komponierbare Pitch-/Faktor-Quellen, Formant-Erhaltung pro Engine/Modus und weiches Überblenden zwischen Konfigurationen. Die Reihenfolge folgt dem Leitprinzip „erst schlechte Architekturentscheidungen beseitigen, dann Features“; M0–M4 sind Aufräumen, M5–M7 bauen darauf auf.

> **Mehr-Engine-Ausrichtung.** PitchLab beherbergt **dauerhaft mehrere Engines** nebeneinander — heute der Phase Vocoder (FFT) und PSOLA (Zeitbereich, Körner). Keine Engine wird zugunsten einer anderen aufgegeben; jede wird so gut wie möglich gemacht. Weitere Engines kommen mit WP-47 hinzu, ohne eine bestehende zu verdrängen. Jede Engine hat eigene Parameter neben den geteilten; die **UI wird später nach Engine gruppiert** (`⬜` geplant), damit der Nutzer erkennt, welcher Regler zu welcher Engine gehört und was beide teilen.
>
> **Grundsatzentscheidung (Nutzer, 2026-11-14): keine harten Grenzen im Code — Grenzen werden Regler.** Fünf Festlegungen:
> - **Keine harte Live-Grenze:** PitchLab muss nicht unter allen Umständen live-tauglich sein; höhere Latenz ist zulässig, wenn der Nutzer nicht live arbeitet.
> - **Keine harte Bass-Grenze:** Nicht jede Engine muss tiefste Töne sauber umsetzen können.
> - **Grenzen werden Parameter, nicht Code:** Wo eine Grenze nötig ist (z. B. eine Fensterlänge deckeln), wird sie als enginespezifischer Regler mit weitem Bereich und sinnvollem Default angeboten statt fest eincodiert.
> - **Enginespezifische Parameter sind ausdrücklich erwünscht:** Das konkretisiert die in WP-61 geklärte Unterscheidung „geteilte vs. enginespezifische Parameter".
> - **Spätere Benchmark-Sammlung:** Für alle Engines und verschiedene Parameter sollen Benchmarks entstehen, grafisch und tabellarisch in der Doku. Die Transienten-Sonde und die heutigen Zahlen sind der Grundstock.

## 2. Definition of Done / globale Gates

Diese Gates gelten für jedes Arbeitspaket und werden nicht pro Paket wiederholt:

- **Build:** `make` bzw. `cmake --build build --parallel` grün; ab WP-10 zusätzlich `pl_core` ohne JUCE konfigurierbar und baubar.
- **Tests:** `make test` grün; jede neue C-Datei erhält Testtarget und `ctest`-Eintrag.
- **A/B-Null:** bit-identisch, solange keine DSP-Änderung beabsichtigt ist; beabsichtigte Änderung wird im Test begründet und dokumentiert.
- **T2:** 14–16 kHz, 1.2554 dB bleibt akzeptierte Einschränkung; keine Schwellenanpassung.
- **Parametervertrag:** keine Änderung von Parameter-IDs oder Choice-Indizes ohne Migration und aktualisierte Golden-Datei; jeder neue Parameter zuerst im Deskriptor, dann UI und [PARAMETERS.md](docs/PARAMETERS.md).
- **Routing:** jede Routing-Änderung aktualisiert oder generiert [SIGNAL_PATHS.md](docs/SIGNAL_PATHS.md).
- **Sanitizer:** ASan/UBSan für neue C-Dateien; TSan für Änderungen am Audio-Thread oder an Parameter-Settern.
- **Latenz:** nur eine Quelle, `pl_instance_latency`; keine doppelte Pflege in UI, Doku oder Adaptern.
- **Live-Smoke:** definiertes Szenario mit Blockgrößen 1/64/512/1024, Modus-/Konfigurationswechsel, Noten- und Bend-Sturm; kein Xrun, kein NaN/Inf, Zustand nach Last wiederhergestellt.
- **Repo:** keine Commits von `build*/`, Binaries oder Editor-Temp-Dateien; kein Push/Release ohne Freigabe.
- **Roadmap-Status:** nach Abschluss eines Pakets wird es in der Status-Tabelle (§8) und in der Überschrift auf `✅️` gesetzt; begonnene Pakete auf `🚧`. Ein Paket gilt erst als fertig, wenn sein Gate erfüllt und der Status gesetzt ist.

## 3. Meilensteine und Abhängigkeiten

```mermaid
flowchart LR
    M0["M0 Guardrails"] --> M1["M1 Build entkoppeln"]
    M1 --> M2["M2 Parameter-Deskriptor"]
    M2 --> M25["M2.5 Signalpfad-Korrekturen"]
    M25 --> M3["M3 pl_instance und RT"]
    M3 --> M4["M4 Schnittstellen"]
    M4 --> M5["M5 Routing und UI"]
    M4 --> M6["M6 Formant"]
    M5 --> M7["M7 DPF und CLAP"]
    M6 --> M7
    M7 --> M8["M8 Cleanup"]
    M4 --> M9["M9 Tracking, Auto-Routing, neuronale Steuerung"]
    M6 --> M9
```

**Begründung der Reihenfolge:** M0 und M1 sichern das Bestehende, bevor Verhalten verschoben wird. M2 vor M3, weil `pl_instance` den Deskriptor-Snapshot als einzigen Parameterzugang braucht. M3 vor M4, weil Schnittstellen einen stabilen Eigentümer der Orchestrierung benötigen; sonst zementieren sie das alte if/else. M4 vor M5 und M6, weil Routing-Graph und Formant-Stage auf steckbaren Quellen, Engines und Stages aufsetzen. M7 kommt nach M4/M5, weil der zweite Host-Adapter den vollständigen Kern konsumiert; M8 zuletzt, weil der Rename nur nach bestandenem A/B-Null sinnvoll ist.

## 4. Arbeitspakete

### M0 — Guardrails und Regressionsnetz

#### WP-01 — Regressionsnetz und Baseline ✅️
`Bezug:` F11, F12; Review §5.1 · `Abhängig:` keine · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Den heutigen Klang, die Latenz und die Parameterfläche als reproduzierbare Referenz einfrieren.
- `ab_null` und `engine_stability` als Pflicht-Gate in `make test` dokumentieren; T2 unverändert lassen.
- `latency_matrix` um einen Baseline-Snapshot je FFT/Oversampling/Modus erweitern, ohne Schwellen zu ändern.
- [ui_param_coverage.py](tests/ui_param_coverage.py) um Bereich, Default, Automatisierbarkeit und Choice-Reihenfolge erweitern.
- Deterministischen Offline-Render-Harness mit festen Blöcken und festem Seed als Vergleichsbasis anlegen.
**Gate:** `make test` grün; Baseline als Textdatei versioniert; jede Abweichung erzeugt einen Fail.

#### WP-02 — RT-Alloc-Guard und Lastprofil ✅️
`Bezug:` AGENTS Realtime-Regeln, F5, F11 · `Abhängig:` WP-01 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Verstöße gegen die Audio-Thread-Regeln werden automatisch erkannt, nicht nur im Review.
- Allokations-/Lock-Trap um `md_malloc`/`malloc` für den Audio-Thread, Debug-Flag `PL_RT_CHECK`.
- Lastprofil: Blockgrößen 1/64/512/1024, Moduswechsel, Noten-/Bend-Sturm, 8 Stimmen; CPU und Deadline werden berichtet.
- Überlast-/NaN-Szenario: erzwungene Überlast, Stille, DC, Inf/NaN-Eingabe; Erholung ohne Re-Init.
- Ergebnis als ctest-Eintrag: weiche Schwellen als Report, harter Fail bei Trap, NaN oder Inf.
**Gate:** Trap-Build ohne Treffer im Audio-Thread; Szenarien laufen unter ASan/UBSan/TSan.

### M1 — Build- und Modul-Entkopplung

#### WP-10 — Build-Ziele und Optionen ✅️
`Bezug:` F9; Review §3a · `Abhängig:` WP-01 · `Risiko:` niedrig · `Live:` mittel
**Ziel:** Kern ohne Host konfigurier- und baubar machen; Formate unabhängig wählbar.
- Targets `pl_core`, `pl_dsp`, `pl_analysis`, `pl_midi`; `pl_analysis` verliert die MIDI-Quellen.
- Optionen `PL_WITH_JUCE`, `PL_WITH_DPF`, `PL_FORMATS`, `PL_BUILD_AB_NULL_TEST`; `add_subdirectory(JUCE)` hinter `PL_WITH_JUCE`.
- Include-Grenzen prüfen: Core-Targets sehen keine JUCE-/DPF-/Host-Header.
- `FORMATS` aus `PL_FORMATS` speisen; LV2-Patchskript an das Format-Target binden.
**Gate:** `cmake -S . -B build-core -DPL_WITH_JUCE=OFF` konfiguriert und baut; JUCE-Build und `ui_param_coverage` unverändert grün.

#### WP-11 — Testautarkie und CI ✅️
`Bezug:` F9; Review §1 Test-Abhängigkeiten · `Abhängig:` WP-10 · `Risiko:` niedrig · `Live:` niedrig
**Ziel:** Tests laufen ohne Nachbar-Repos; der A/B-Null-Test bleibt optional erhalten.
- SAF/SPARTA-Pfade nur unter `PL_BUILD_AB_NULL_TEST`; `pl_dsp_ref` wird optionales Target.
- Fehlende Referenzquellen: Test mit klarer Meldung überspringen, Build nicht abbrechen.
- `ctest` in zwei Gruppen: `core` immer, `ref` nur mit Referenzquellen.
- CI-Skript für `build-core` und `build-test`, inklusive Sanitizer-Jobs.
**Gate:** Testlauf ohne `../SDKs` grün für `core`; A/B-Null separat grün.

### M2 — Parameter-Deskriptor als einzige Wahrheit

#### WP-20 — `pl_params`-Deskriptor (Teil A + B) ✅️
`Bezug:` F2, F6 · `Abhängig:` WP-10 · `Risiko:` mittel · `Live:` hoch
**Ziel:** IDs, Bereiche, Defaults, Automatisierbarkeit, Choices und Doku liegen an genau einer Stelle.
- `PL_ParamDesc` gemäß Review §4 mit stabiler `id`, Label, Typ, min/max/def/step, `automatable`, Choices, Einheit, Doku, UI-Gruppe. ✅️
- Alle 19 Parameter überführen; `fftSize`/`oversampling`-Index→Enum als Deskriptor-Funktion statt `+2`-Arithmetik. ✅️
- Stabiles `PL_ParamId`-Enum (Reihenfolge = Tabellenreihenfolge, Vertrag für State/Host-Adapter), Designated-Initializer-Bindung + `_Static_assert`; `PL_ParamTarget` und `pl_params_target()`. ✅️ (Teil B)
- Ein **einziger Anwendungspfad** `applyParameter(id, value, LIVE|RESYNC)`; `parameterChanged`, `prepareToPlay` und `pushParametersToEngine` nutzen ihn; Listener-Registrierung per Deskriptor-Schleife; `-Wswitch` ohne `default:`. ✅️ (Teil B)
- Choice-Reihenfolge von `pitchSource`/`pitchReference` und Legacy-Migration an den Deskriptor binden. 🚧
- Einheitlicher Anwendungspfad im Adapter (`applyParameter` mit `LIVE`/`RESYNC`) und Zielzuordnung je Parameter (`PL_ParamTarget`); die Snapshot-API (`pl_param_get`/`pl_param_set`/`pl_param_snapshot`) ist nach WP-32 verschoben, weil sie ohne Block-Snapshot keinen Sinn ergibt.
**Gate:** Parameterzahl, IDs und Choice-Indizes identisch zur Baseline über [vst3_param_probe.cpp](tests/vst3_param_probe.cpp) und `ui_param_coverage` — erfüllt; Snapshot-API liegt in WP-32, die Bindungs-Generierung in WP-21.

#### WP-21 — Generierung und Parameter-Vertrag ✅️
`Bezug:` F2, F12 · `Abhängig:` WP-20 · `Risiko:` mittel · `Live:` mittel
**Ziel:** JUCE-Layout, UI-Strings und Doku entstehen aus dem Deskriptor; Abweichungen fallen im Test auf.
- Label-/Choice-API im Deskriptor: `pl_params_label`, `pl_params_choice_label`, `pl_params_choice_label_by_id`; der Editor bezieht die Choice-Strings aus dem Deskriptor (Anzeige zeichengleich). ✅️
- Generator für [PARAMETERS.md](docs/PARAMETERS.md) aus Bereich, Default, Automatisierbarkeit und Ziel (`scripts/gen_parameters_doc.py`, markierter Abschnitt `BEGIN/END GENERATED`). ✅️
- `vst3_param_probe` als ctest-Eintrag (`core`): erwartet 20 Host-Parameter (19 + Bypass) und 0 MIDI-CC-Parameter, SKIP bei fehlendem Artefakt. ✅️
- Golden-Datei `tests/baseline/params_golden.txt` mit IDs, Typen, Bereichen, Defaults, Steps, `automatable`, Ziel und Choice-Listen in Tabellenreihenfolge; `params_contract` und `parameters_doc_up_to_date` (ctest) erzwingen die Gleichheit. ✅️
**Gate:** generierte Doku und Golden-Datei identisch zum Deskriptor (beide Tests); `ui_param_coverage` prüft weiterhin 19/19 Parameter ohne Befund. — erfüllt.

### M2.5 — Signalpfad-Korrekturen ✅️

Reihenfolge: **S1 → S2 → S3 → S4 → S5 → S6** (S2 und S3 parallelisierbar).

**Getroffene Entscheidungen:** Das Original wird **nie gemutet** und kommt 1:1
mit Latenzausgleich durch. `dryWet` wirkt in **allen vier Modi**. `fftSize`/
`oversampling` müssen auch in `MIDI_POLY` wirken. Die Latenz kommt aus **einer
Quelle**. Das Entfernen von Parametern (`carrierLevel`) ist in der Alpha-Phase
erlaubt (keine Migration nötig).

#### WP-22 — In-Place-Fix (S1) ✅️
`Bezug:` F6, AGENTS Realtime-Regeln · `Abhängig:` WP-21 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Das Dry-Signal ist in beiden Kanälen korrekt, auch wenn der Host in-place übergibt.
- Engine sichert pro Sample die Rohwerte aller Kanäle lokal (`raw`-Snapshot), bevor der erste Output-Write erfolgt; FIFO, Detektion, Dry-Ring und Kanal-Auffüllung lesen nur noch den Snapshot.
- Host-Wrapper übergibt im Poly-Zweig getrennte Puffer (`segIn` aus der vorallokierten `monoScratch`-Kopie, `segOut` aus den Ausgangskanälen); Kanal 1 bleibt `NULL`.
- Test X7 (`mixer`): In-Place-Stereo-Dry mit `in[0]==out[0]`, `in[1]==NULL`, separatem `out[1]`.
**Gate:** Dry-Lag links = rechts = gemeldete Latenz (4224) — nicht 8448; In-Place-Test grün; `ab_null` bit-identisch. — erfüllt.

#### WP-23 — Latenz-Hoheit (S2) ✅️
`Bezug:` F4, F14, F12 · `Abhängig:` WP-22 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Es gibt genau eine Latenzquelle und eine Meldestelle.
- `pl_latency.{h,c}` mit `L(fft) = 128 + fft` als einzige Formel. ✅️
- Adapter, UI, Engine und Doku konsumieren nur diese eine gemeldete Latenz. ✅️ (Codec-, Poly-Engine- und Poly-Swap-Pfad sowie `syncLatencyToHost` als einzige `setLatencySamples`-Stelle)
- Poly und Mono melden bei gleicher FFT/Oversampling dieselbe Latenz. ✅️ (mit WP-26/S5b: die Poly-Engine läuft mit der User-`fftSize`/`oversampling`)
**Gate:** Gemeldete Latenz == gemessene Gruppenlaufzeit in allen vier Modi; `latency_matrix` grün; keine doppelte Latenzpflege. — **erfüllt** (latency_matrix: Poly == Mono je FFT, diff 0).

#### WP-24 — `pl_mix`-Modul (S3) ✅️
`Bezug:` F6, F15 · `Abhängig:` WP-22 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Dry/Wet-Mischung, Dry-Ring, Wet-Gate und Limiter als eigenes, testbares Modul.
- Dry-Ring, `dryWet` mit 20-ms-Glättung, Wet-Gate und Limiter in `pl_mix`.
- Tests M1–M7 für Ring, Glättung, Gate, Limiter, Latenzausrichtung und Randfälle.
- Noch **keine** Verdrahtung im Adapter.
**Gate:** M1–M7 grün; `ab_null` und alle Referenzdateien unverändert, solange nicht verdrahtet.

#### WP-25 — Entfall `carrierLevel` und Carrier-Voice (S4) ✅️
`Bezug:` F6, AGENTS Parametervertrag · `Abhängig:` WP-22 · `Risiko:` mittel · `Live:` mittel
**Ziel:** Die Sonderrolle von Stimme 0 (Carrier) und der Parameter `carrierLevel` entfallen.
- Voice-Pool ab Index 0; `maxVoices` = Noten 1..8.
- `pl_carrier_gain` löschen; `PL_PARAM_CARRIER_LEVEL` entfernen; `PL_PARAM_COUNT` = 18; `PL_TARGET_CARRIER` reserviert.
- Golden-Datei und UI-Bindung migrieren.
**Gate:** Keine `carrierLevel`-Referenzen mehr; Parameterzahl 18 über `vst3_param_probe`; `params_golden` aktualisiert und grün.

#### WP-26 — Verdrahtung `pl_mix` (S5) ✅️
`Bezug:` F6, F4 · `Abhängig:` WP-23, WP-24, WP-25 · `Risiko:` hoch · `Live:` hoch
**Ziel:** Die korrigierte Mischung wirkt in allen vier Modi.
- **S5a (erledigt):** `PL_Mix` im **Mono-Pfad** (FREE, REFERENCE, MIDI_MONO) verdrahtet. Dry-Quelle ist `input_1` vor dem Codec (`monoScratch`), Latenz aus `pl_latency_samples(currentFftSize())`; `dryWet` an `pl_mix_set_dry_wet()` (LIVE und RESYNC), Latenz bei FFT-Wechsel über `pl_mix_set_latency()` nur im Reconfigure-Pfad.
- **S5b (erledigt):** `PL_Mix` in der **Poly-Engine** (Dry-Ring, Wet-Gate, Limiter); Dry-Quelle ist der Rohwert-Snapshot aus S1, Latenz `pl_latency_samples(aktive FFT)`. Wet-Gate aus dem Notenzustand des Voice-Pools. Der alte gemeinsame Gate-/Ausgangsblock ist entfernt; `dryWet` wird zentral in `applyParameter` an `monoMix` und Poly-Engine verteilt.
- **User-`fftSize`/`oversampling`** werden an die Poly-Engine durchgereicht (statt der festen `PL_POLY_FFT_SIZE`/`PL_POLY_OSAMP`); damit meldet Poly bei gleicher FFT/Oversampling dieselbe Latenz wie Mono.
**Gate:** `dryWet` wirkt in allen vier Modi; Dry 1:1 mit Latenzausgleich (nie gemutet); Poly-Latenz folgt der User-FFT (== Mono bei gleicher FFT); beabsichtigte A/B-Null-Abweichungen dokumentiert. — **erfüllt** (`latency_matrix` Poly == Mono; `offline_render` Version 3; `ab_null` bit-identisch).

#### WP-27 — Doku- und CI-Abschluss (S6) ✅️
`Bezug:` AGENTS Dokumentationspflicht · `Abhängig:` WP-23 bis WP-26 · `Risiko:` niedrig · `Live:` niedrig
**Ziel:** Doku, Probe und CI spiegeln den korrigierten Signalpfad.
- `docs/PARAMETERS.md`, `docs/SIGNAL_PATHS.md`, `STATUS.md` aktualisieren. ✅️
- `vst3_param_probe` auf 19 Host-Parameter (18 + Bypass) anpassen. ✅️ (18 Deskriptor-Parameter + Bypass)
- `scripts/ci.sh`-Vollauf; Sanitizer wieder mit Referenzquellen (`-L core` und `-L ref`). ✅️
**Gate:** Doku-Generatoren und `ui_param_coverage` grün; `ci.sh` (Vollauf) grün; A/B-Null-Status dokumentiert. — **erfüllt**.

#### WP-28 — Reconfigure-Zustand: verlustfrei und selbstheilend ✅️
`Bezug:` F6, AGENTS Realtime-Regeln · `Abhängig:` WP-26 · `Risiko:` mittel · `Live:` hoch
**Ziel:** `fftSize`/`oversampling`-Änderungen werden deterministisch und ohne
Auseinanderlaufen von Wunsch, gebauter und gemeldeter Konfiguration übernommen.
- **Teil 1 (Deterministik, erledigt):** `pl_poly_swap` hält einen atomaren
  Wunsch-Zustand (`desiredFft`, `desiredOsamp`, monoton `desiredSeq`).
  `reconfigure()` schreibt nur den Wunsch; der Service (`collect_garbage`) baut
  in einer Schleife bis „Soll == Ist“ und markiert Erfolg über `builtSeq`.
  Latenz/aktive FFT werden erst nach erfolgreichem Build umgestellt; ein
  fehlgeschlagener Build bleibt als Wunsch für den nächsten Versuch bestehen
  (kein „gemeldet ≠ aktiv“). Mehrfachwünsche koalescieren, der letzte gewinnt.
  Getter `desired_fft`/`desired_osamp`/`pending`/`active_osamp` für die UI.
  Tests D1–D5 in `tests/poly_reinit_test.c`. ✅️
- **Teil 2 (erledigt):** Echtzeitlast des FFT-Wechsels beseitigt.
  Budgetiertes Priming (≤ maxBlock Samples pro Callback, Crossfade erst bei
  `primeRemaining == 0`), Latenz/`activeFft` erst bei Aktivierung,
  Build/`collect_garbage`/`syncLatencyToHost`/Dry-Tap nur im Message-Thread
  (Timer 15 ms), Mono-Codec nur außerhalb des Poly-Modus re-initialisiert.
  Tests R1–R5 + RT-Guard (Parameter-Set während Verarbeitung) in
  `poly_reinit`/`mono_chain`; Mess-Harness `reconfigure_load`. Der frühere
  Priming-Ausreißer (bis 12,9 ms) ist weg; bei 64er-Blöcken bleibt die
  Grundlast eines 128er-Hops mit 8 Stimmen/4096-FFT über Budget (Engine-Kosten,
  nicht Rekonfiguration) — dokumentiert. ✅️
**Gate (Paket):** Teil 1 grün (`make test`, `ctest -L core`, ASan/UBSan,
`ab_null` bit-identisch); Teil 2 strukturell nachgewiesen (R1–R5, RT-Guard) und
Mess-Harness ohne Priming-Ausreißer. — **erfüllt ⇒ ✅️**.

### M3 — `pl_instance` und RT-Härtung

#### WP-30 — `pl_instance` extrahieren  ✅️
`Bezug:` F1, F6, F7, F11 · `Abhängig:` WP-20, WP-21 · `Risiko:` hoch · `Live:` hoch
**Ziel:** `processBlock` wird ein dünner Adapter; die Orchestrierung wird host-neutral und testbar.
`Stand:` 30.1 (reine Verschiebung), 30.2 (`PL_ParamBlock` als alleiniger
Lesepfad im Audio-Thread), 30.3 (Service-/Latenz-Hoheit) und 30.4 (Adapter auf
482 Zeilen ausgedünnt, Doku-Abschluss) abgeschlossen.
`pl_instance_service()` ist die einzige Stelle für Codec-Re-Init (nur außerhalb
Poly), Poly-GC/Build (höchstens ein Build pro Aufruf), Dry-Tap-Update nach
echtem Codec-Swap, Latenzberechnung, MIDI-Delay-Abgleich und Panik.
`pl_instance_latency()` liefert jederzeit die Latenz der AKTIVEN Konfiguration
(Mono: aktive Codec-FFT, Poly: aktive Swap-FFT); der Adapter ruft im
`timerCallback` nur noch `service()` und meldet die Latenz. Der Kern rendert
headless end-to-end (neue Instanz-Golden `instance_render`).
- `create/destroy/prepare/process/service/latency` gemäß Review §4; `processBlock` ruft nur noch diese API.
- Moduslogik, MIDI-Split, Gate, Carrier, MIDI-Out-Delay und Bend 1:1 überführen, keine Verhaltensänderung.
- Parameterzugriff ausschließlich über den Deskriptor-Snapshot; APVTS nur noch im JUCE-Adapter.
- `PL_AnalysisFrame` statt `lastDetF0`/`lastDetVoiced`; Detektor-Konfiguration zentral aus `pl_params`.
- Host-neutraler CLI-Harness `tools/pl_cli` für Offline-Render und Event-Injection — **zurückgestellt** (siehe Backlog §6), um WP-30.3 nicht zu sprengen.
**Gate:** A/B-Null bit-identisch; R1/B1–B5, Gate- und Bend-Tests laufen zusätzlich gegen `pl_instance` mit Blockgrößen 1/64/512/1024; CLI-Ausgabe deterministisch.

#### WP-31 — Zustandsschema und Migration  ✅️
`Bezug:` F1; Review §3a · `Abhängig:` WP-30 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Der Zustand gehört dem Kern, nicht dem Host-Wrapper; alte Sessions bleiben ladbar.
- `pl_instance_state_save/load` mit eigener Version, Parametern, Routing und Engine-Konfiguration.
- JUCE-Adapter übersetzt XML nur noch in dieses Schema und zurück.
- Migrationstest: alter Zustand mit `pitchReference`-Schema 1/2 ergibt dieselbe Semantik.
- Fehlerfälle: unbekannte Version, abgeschnittene Daten, fremde Keys; sauberer Fallback ohne Crash.
**Gate:** State-Roundtrip im Audio bit-identisch; Migrationsmatrix grün; Lifecycle-Test unter Sanitizern ohne Befund.

#### WP-32 — Block-Snapshot und Atomik  ✅️
`Bezug:` F5, F6 · `Abhängig:` WP-30 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Automatisierte Parameter werden pro Block genau einmal gelesen; Engine-Setter sind datenrennfrei.
- `_Atomic`-Cache im Adapter; `process()` liest einmal pro Block in lokale Kopien.
- Die Snapshot-API entsteht hier: `pl_param_snapshot` als Block-Snapshot, `_Atomic`-Cache und Setter-Atomik ersetzen die in WP-20 nach hier verschobene `pl_param_get`/`pl_param_set`-Schnittstelle.
- `pl_poly_engine` und Codec: Setter atomar oder doppelgepufferte Konfiguration; Sample-Loop liest nur lokale Werte.
- Kein `getRawParameterValue` und kein String-Lookup im Audio-Thread, per Lint-/Compile-Check abgesichert.
- TSan-Lauf mit Parameter-Automation während laufender Verarbeitung.
**Teilschritt 32c (2026-11-09, ✅ Race-Nachweis):** `tests/param_race_test.c`
(Target `pl_param_race_test`, ctest `param_race`, Label `core`) treibt
`pl_instance` parallel aus Audio-Thread (`begin_block`/`process`) und
Control-Thread (`set_param`/`service`). Standardmäßig **SKIP** über
`SKIP_REGULAR_EXPRESSION`; scharf mit `PL_RACE_STRESS=1`. Der TSan-Lauf
(`build-tsan`, `PL_WITH_JUCE=OFF`, `PL_RT_CHECK=OFF`) meldet **44 data races**
— Schreibseite der Modul-Setter ungeschützt, `PL_FactorResolver` als
kritischste Stelle. Das ist der **Beweis** für 32a/32b, **keine** Reparatur;
`scripts/ci.sh` wird erst nach 32a/32b auf `PL_RACE_STRESS=1` aktiviert.
**Teilschritt 32a (2026-11-09, ✅ mechanische Atomik, verhaltensneutral):**
`_Atomic` + `memory_order_relaxed` an den **bestehenden** Lese-/Schreibstellen
für die Klasse-2-Felder in `pl_pitch_detect` (`a4`/`gate`/`threshold`),
`pl_midi_out` (`a4`/`bendRange`/`gate`/`velocityFloorDb`/`velocityCeilingDb`),
`pl_bend` (`bendRange`), `pl_voice_pool` (`maxVoices`, je Audio-Funktion eine
lokale Kopie), `pl_poly_engine` (`mixMode`/`dryWet`/`refMode`/
`pitchOffsetSemis`, zusätzlich `spread`), `pl_poly_swap` (Spiegel `dryWet`/
`enabled`/`maxVoices`/`mixMode`/`spread`/`refMode`/`a4`/`fixedReferenceNote`/
`glideMs`/`pitchOffsetSemis`/`detF0`/`detVoiced`) und `pl_midi_delay`
(`delayCurrent`). Kein Wirkzeitpunkt verschoben, keine API-Änderung.
TSan reduziert **44 → 28–29**; Rest = `PL_FactorResolver` + `sparta_pitch_shift:
smoothingTauSec` (beide 32b). Prüfschärfe: `mixMode` temporär plain ⇒ TSan
meldet es wieder.
**Teilschritt 32b (2026-11-09, ✅ Option B – blockgranularer Resolver):**
Die `PL_FactorResolver`-Konfiguration (`source`, `reference`, `a4`, `bendRange`,
`fixedReferenceNote`, `freeFactor`) wird nicht mehr von den Settern aufgelöst,
sondern im Audio-Thread genau einmal pro Block aus dem `PL_ParamBlock`
(`pl_factor_resolver_resolve_block`). Folge: Änderungen wirken bis zu einen
Block später (5,3 ms bei 256 Samples); Noten/Detektion bleiben sample-genau.
`sparta_pitch_shift:smoothingTauSec` wird blockgranular über einen atomaren
Wunsch (`smoothingTauPending`, am Blockanfang übernommen) angewandt; der
Swap-Zeiger `pl_poly_swap:active` ist ein atomarer Zeiger (Release-Store Audio,
Acquire-Load überall). Zusätzlich werden die nicht-atomaren Engine-Felder `a4`
und `fixedReferenceNote` blockgranular aus den Poly-Swap-Spiegeln am
Blockanfang gesetzt. TSan mit `PL_RACE_STRESS=1`: **28–29 → 0** data races;
der TSan-Schritt in `scripts/ci.sh` ist damit Teil des Gates.
**Gate:** TSan ohne Race-Befund (erfüllt: 0); A/B-Null bit-identisch (erfüllt);
Parameter-Sweep ohne unerwartete Sprünge außer definierten Snaps (erfüllt).

#### WP-33 — Reconfig-Queue, `service()` und Latenz-Hoheit  ✅️
`Bezug:` F4, F14, F12, F6 · `Abhängig:` WP-30, WP-32 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Jede Rekonfiguration ist ein Request; Latenz wird an einer Stelle berechnet und gemeldet.
- `pl_instance_request_reconfigure` und `pl_instance_service`; Ausführung nur im Message-Thread.
- FFT, Oversampling, Kanäle, Routing und `maxVoices` als Requests; Audio-Thread sieht nur das atomare Ziel.
- Eine Latenzfunktion `pl_instance_latency` aus der aktiven Konfiguration; Adapter, UI und Doku konsumieren sie.
- Während eines Requests bleibt die alte Konfiguration aktiv; kein Aussetzer, kein Klick.
**Umsetzung (2026-11-09, ✅):** Vier Anforderungs-Kategorien `ENGINE` (FFT +
Oversampling), `CHANNELS`, `MAX_VOICES`, `MODE` in
[`src/core/pl_instance.c`](src/core/pl_instance.c), je Kategorie **ein** Wunsch
mit eigener Sequenz (`wishSeq`/`appliedSeq`): „letzter Wunsch gewinnt“, kein
FIFO. Setter (`request_engine`/`request_channels`/`request_max_voices`/
`request_mode`, `set_param`) sind atomar und allokationsfrei; ausgeführt wird
ausschließlich in `apply_requests()` aus `pl_instance_service()` (bzw.
`prepare`/`resync` auf demselben Thread) — höchstens eine Anwendung je
Kategorie und Aufruf. Der Kanalwechsel ist aus dem Audio-Pfad entfernt:
`pl_instance_process` meldet nur noch `pl_instance_request_channels(nIn)`;
bis zur Aktivierung arbeitet die Engine mit der alten Kanalzahl. Neue Getter
`pl_instance_reconfigure_pending`, `active_channels/_max_voices/_mode`,
`pending_engine/_channels/_max_voices/_mode`, `request_stats`,
`codec_needs_init`. Latenz-Hoheit: `pl_instance_latency()` liest ausschließlich
die aktive Konfiguration (Mono: `pitch_shifter_getActiveFFTSize`, Poly:
`pl_poly_swap_get_latency`); der Latenz-Pfad wählt über den im Service
gelatchten `activeMode`, nicht mehr über den Wunsch. Neuer Test
[`tests/request_test.c`](tests/request_test.c) (ctest `request`, Label `core`,
R1–R6). `PluginProcessor` bleibt reiner Durchreicher (keine Änderung nötig).
**Gate:** Latenz-Report in allen Modi gleich der gemessenen Gruppenlaufzeit; Reconfig-Sturm ohne Xrun/NaN; `poly_reinit` und `latency_matrix` grün.
Erfüllt: `instance` I6b (4 Quellmodi, gemessen == gemeldet == 4224),
`latency_matrix` unverändert grün, R1 (200 Wechsel, pending 0, NaN/Inf 0),
R4 (4224 → 4224 → 1152), R5 (Klick 0,047 < 0,5; Dry-Onset 4224 == Latenz),
`poly_reinit` unverändert. Referenzdateien (`ab_null`, `offline_render`,
`instance_render`, `params_contract`, `latency_matrix`) **unverändert**.

#### WP-34 — RT-Härtung und Überlastverhalten  ✅️
`Bezug:` F11, AGENTS Realtime-Regeln · `Abhängig:` WP-32, WP-33 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Das Plugin bleibt unter Last definiert und erholt sich ohne Re-Init.
- Denormal- und NaN-Schutz an allen neuen Grenzen; keine unendlichen Zustände.
- Begrenzte Event-Puffer mit deterministischem Drop-Verhalten und Zähler als Vorbereitung für F13.
- Zustand nach Überlast: Noten, Gate, Bend und Faktor konsistent; Panik/All-Notes-Off stellt Stille her.
- Pflichtmatrix mit Blockgrößen 1, 64, 512, 1024 und ungeraden Größen.
**Gate:** `PL_RT_CHECK`-Build ohne Allokation, Lock oder Log im Audio-Thread; Lastprofil aus WP-02 ohne Fail; ASan/UBSan/TSan grün.
**Status:** ✅️ — Grenz-Sanitize (NaN/Inf/Denormals) in `pl_mix` (Eingang/Dry-Ring/Limiter), `pl_instance_process` (Eingang/Detektor/Faktor) und Poly-Engine-Eingang; deterministischer Event-Überlauf mit Priorität (Noten-/Panik vor Bend/CC) und Zählern (`pl_instance_dropped_events`/`pl_instance_state_get`, keine Hänger durch Panik bei Verlust). Neuer Test [`tests/overload_test.c`](tests/overload_test.c) (ctest `overload`, O1–O4, Blockmatrix 1/33/64/127/512/1024). `engine_stability` wieder **nur als letzter Schritt** von [`scripts/ci.sh`](scripts/ci.sh) aktiv (Label `slow`, nie in `make test`); T2 unverändert. Referenzdateien bit-identisch.

### M4 — Modularität und Schnittstellen

#### WP-40 — Analyse- und Faktor-Quellen  ✅️
`Bezug:` F3, F7; Story Input-2-Basis · `Abhängig:` WP-30, WP-32 · `Risiko:` hoch · `Live:` hoch
**Ziel:** Jede Pitch-/Faktor-Quelle ist eine steckbare Rolle mit einheitlichem Ergebnis.
- `PL_AnalysisFrame` als einziger Transport zwischen Analyse und Faktorlogik; veränderlicher Member-Zustand entfällt.
- `pl_factor_source` für `free`, `input2_ratio`, `midi_note`, `fixed_note`.
- Bestehende Quellen als Implementierungen dieses Interfaces; `pitchSource` bleibt vorerst Makro.
- Test-Double `pl_factor_source_const` für deterministische Tests.
**Gate:** Jede Quelle einzeln testbar; Referenzmodus liefert denselben Faktor wie vor dem Umbau; A/B-Null bit-identisch.
**Status:** ✅️ — Neues Modul [`src/midi/pl_factor_source.{h,c}`](src/midi/pl_factor_source.h) mit `PL_FactorValue`/`PL_FactorSourceOps` (reset, process_block) und den Quellen `free`, `input2`, `midi`, `fixed` plus Test-Double `const`. [`PL_AnalysisFrame`](src/midi/pl_factor_source.h:48) ist der einzige Transport (Detektion, Referenz-Tracking, aktive Note, blocklokale Konfiguration, blockIndex); `lastDetF0`/`lastDetVoiced` sind entfallen. Die Instanz wählt die aktive Quelle per `pitchSource` und liest den Faktor ausschließlich aus dem `process_block`-Ergebnis. Bit-Identität nachgewiesen: `ab_null`, alle Referenzdateien und die Hashes `74f0840537c692ce` (instance I13) / `fd73bf190c243ff3` (instanz==direkte Kette) unverändert; neue `mono_seven`-Szene `2e53a93f/57e29991`. Neuer Test [`tests/factor_source_test.c`](tests/factor_source_test.c) (ctest `factor_source`, S1–S8). Keine neuen Parameter, kein Routing (WP-41/43).

#### WP-41 — Komponierbare Faktor-Kette  ✅️
`Bezug:` F3; Story „Input 2 als Basiston für MIDI“ · `Abhängig:` WP-40 · `Risiko:` hoch · `Live:` hoch
**Ziel:** Faktor = Basis × Intervall × Offset, additiv in Halbtönen; Quellen sind kombinierbar statt exklusiv.
- `PL_FactorChain` mit Slots `base`, `interval`, `offset` in der Halbton-Domäne, Referenz A4-Parameter.
- `pl_factor_combine_eval`: Summe der Halbtöne, `2^(s/12)`, Clamp 0.25…4.0, Diagnose bei Clamp.
- Mindestkompositionen: `input2_base + midi_interval`, `fixed_base + midi_interval`, `free_offset`.
- `pitchSource`-Makros bilden dieselben Ketten ab, damit bestehende Zustände identisch klingen.

**UI-/Semantik-Idee (Vorbereitung, noch nicht beschlossen):**
- **Beiträge per Checkbox statt exklusiver Modus:** `Pitch (Semitones)`, `MIDI`, `Input 2`
  lassen sich einzeln aktivieren; jede aktive Quelle liefert ihren Halbton-Beitrag, Summe geht
  in die Engine. Zusätzlich: `Polyphon`-Checkbox (MIDI_MONO ↔ MIDI_POLY) und eine Modus-Auswahl
  (`Snap to Note`, `Follow Input`, `Relative`).
- **Pro Quelle genau ein Halbton-Parameter** (intern Semitones). Die Oberfläche zeigt ihn
  kontextabhängig als **Root Note** (relative Modi) oder **Transpose** (absolute Modi) — es ist
  derselbe Wert, nur andere Darstellung. Kein zweiter gekoppelter Parameter.
- **Bedeutung von `a4` bleibt global:** Stimmanker für Frequenz↔Note, unabhängig von den
  Root-Note-/Transpose-Werten je Quelle. Sprachlich in der UI klar trennen („Stimmung (A4)“).
- **Input 2 ist eine eigene Stimme, keine MIDI-Referenz.** Bei aktivem `Snap to Note` erzeugt
  Input 2 zusätzlich eine Stimme (drei gehaltene Tasten + Input 2 ⇒ vier Stimmen). Die Rolle
  „Input 2 als Grundton für MIDI-Intervalle“ gehört ausschließlich in den `Relative`-Modus.
- **Input 2 unvoiced ⇒ diese Stimme verstummt** (kein Halten des letzten Werts).
- **MIDI_MONO ist eine beschränkte Form von MIDI_POLY** — Input 2 darf auch dort eine zweite
  Stimme beisteuern; Stimmenzählung und Normalisierung (`SUM_1_OVER_N`, `AUTO_AGC`) ergeben sich
  aus der Modularisierung und werden nicht als Sonderfall behandelt.
- **Automatisierbarkeit:** Checkboxen und Modus sind Topologie, nicht Klangregler ⇒ nicht
  automatisierbar; Live-Bedienung über Szenen/Makros (vgl. WP-44/WP-52).
- **Abwärtskompatibilität ist hier kein Gate.** Das Plugin ist unveröffentlicht; Altmodi müssen
  nur dort klanglich unverändert bleiben, wo es ohne Umweg geht. Abweichungen werden dokumentiert
  statt erzwungen. `ab_null` als DSP-Referenztest bleibt davon unberührt.

**Gate:** Snapshot-Test: gespielte Note N über Input-2-Pitch P ergibt `2^((N−P+offset)/12)` halbtongenau, Toleranz nur durch Detektionsquantisierung; Altmodi klingen unverändert, wo es ohne Zusatzaufwand möglich ist; beabsichtigte Abweichungen werden im Commit begründet und in [`STATUS.md`](STATUS.md) vermerkt. `ab_null` bleibt unverändert.
**Status:** ✅️ — Neues Modul [`src/midi/pl_factor_chain.{h,c}`](src/midi/pl_factor_chain.h) mit `PL_FactorSlot`/`PL_FactorResult`, `PL_SlotKind` (`OFFSET`/`ABSOLUTE`), hoechstens einem `ABSOLUTE`-Slot, Halbton-Summation, einmaliger `2^(s/12)`-Umrechnung mit Clamp 0,25…4,0 und `clamped`-Diagnose. Die bestehenden `pitchSource`-Modi sind als Ein-Slot-Ketten abgebildet und bleiben bit-identisch (`ab_null` und alle Referenzdateien unverändert). Neuer Test [`tests/factor_chain_test.c`](tests/factor_chain_test.c) (ctest `factor_chain`, K1–K7). Keine neuen Parameter/UI/Routing (UI folgt WP-51/52, Routing WP-43); Input-2-Zusatzstimme und Mono-Pfad-Umbau bleiben Backlog.

```mermaid
flowchart LR
    A["input_2 Detektor"] --> B["Basis P in Halbtoenen"]
    C["MIDI Note N"] --> D["Intervall N minus P"]
    B --> E["Summe in Halbtoenen"]
    D --> E
    F["Offset pitchSemitones"] --> E
    E --> G["Faktor aus Summe"]
    G --> H["Engine"]
```

#### WP-42 — Engine- und Swap-Schnittstelle  ✅️
`Bezug:` F1, F8 · `Abhängig:` WP-30 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Mono-Codec, Poly-Engine und Swap-Layer sind austauschbare Engines hinter einem Interface.
- `pl_engine` mit Ops-Vtable für `prepare`, `process`, `set_factor`, `reset`, `set_envelope`.
- Adapter für Codec-Mono, Poly und `pl_poly_swap`; Verhalten unverändert.
- Latenz als Engine-Eigenschaft, nicht als Sonderwissen des Adapters.
- Engine-Auswahl über Deskriptor/Snapshot, nicht über `if (polyMode)` im Adapter.
**Gate:** Alle Engine-Pfade über dasselbe Interface; `poly_reinit`, `mixer` und `poly` grün; A/B-Null bit-identisch.
**Status:** ✅️ — [`src/dsp/pl_engine.{h,c}`](src/dsp/pl_engine.h) mit `PL_Engine`/`PL_EngineOps`/`PL_EngineCaps`/`PL_EngineBlock`; drei nicht-besitzende Adapter (Codec/Poly/Swap) leiten 1:1 weiter; Latenz als Engine-Eigenschaft. Der Kern [`src/core/pl_instance.c`](src/core/pl_instance.c) wählt die Engine als Daten (Zeiger) und ruft über `pl_engine_process`; Latenz über `pl_engine_latency`. Die sample-genaue `if (polyMode)`-Struktur bleibt bewusst Kern-Semantik. Neuer Test [`tests/engine_test.c`](tests/engine_test.c) (ctest `engine`, E1–E5). Verhalten bit-identisch (`ab_null` und alle Referenzdateien unverändert). Kein Mono-Pfad-Umbau, keine neuen Stimmen/UI/Routing/Formant/SIMD (Backlog).

#### WP-43 — Router-Schnittstelle  ✅️
`Bezug:` F3 · `Abhängig:` WP-30, WP-40, WP-42 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Der Signalfluss ist Daten in Form von Kanten, nicht Codeverzweigung.
- `PL_RouteMask` für Knoten und Kanten gemäß Review §3b.
- `pl_router_validate`, `pl_router_set`, `pl_router_execute`; Ausführung ruft die rollenbasierten Stages.
- Validierung: azyklisch, genau eine Faktorquelle pro Engine, Gate nur aus Notenquelle, `input2` nie audio-seitig.
- Fehler als Diagnoseobjekt mit Code und Kante, kein Log im Audio-Thread.
**Gate:** Validierungsfälle als Table-Test; ungültige Graphen werden abgelehnt; gültige Graphen erzeugen dieselben Pfade wie die vier Altmodi.
**Status:** ✅️ — [`src/core/pl_router.{h,c}`](src/core/pl_router.h) mit `PL_Node`/`PL_Edge`/`PL_RouteMask` (Kanten-Bits 0..12, Knoten-Bits 16..26, Gate-Flag Bit 63), `pl_router_validate`, `pl_router_plan`, `pl_router_legacy_mask`; Fehlerobjekt aus Code **und** Kante, kein Log. Validierung: azyklisch, genau eine Faktorquelle, Gate nur aus Noten, `input2` nur Steuersignal, Kante setzt beide Knoten voraus, Pfad zum Ausgang. Der Kern [`src/core/pl_instance.c`](src/core/pl_instance.c) leitet pro Block `pl_router_legacy_mask(pitchSource)` → `validate` → `plan` ab (Fallback FREE) und bezieht Engine-/Dry-/Gate-Entscheidungen aus dem Plan; Getter `pl_instance_route_mask/plan`. Neuer Test [`tests/router_test.c`](tests/router_test.c) (ctest `router`, R1–R4). Bit-identisch (Stand WP-43): R3-Hashes `74deebd5`/`be326b5f`/`551b8165`/`6e726bef` (FREE/Szene mit Dry-Anteil/REFERENCE/MIDI_MONO/MIDI_POLY), alle Referenzdateien unverändert. Seit WP-46 Schritt 3 ist der FREE-Hash `bdbd84a5`, seit Schritt 4 zusätzlich MIDI_MONO `352e150b`; REFERENCE `be326b5f` und MIDI_POLY `6e726bef` bleiben unverändert. Keine UI, kein Graph-Editor, keine Umverdrahtung der Stages (WP-50/52).

#### WP-46 — Vereinheitlichung: Mono über die Poly-Engine ✅
`Bezug:` F3, F8, AGENTS Realtime-Regeln · `Abhängig:` WP-42, WP-43 · `Risiko:` hoch · `Live:` hoch
Vorgezogen: WP-46 steht in der Lesereihenfolge absichtlich **vor** WP-44 und ist dessen Voraussetzung; die Nummerierung folgt hier nicht der Bearbeitungsreihenfolge.
**Ziel:** FREE, REFERENCE (Input 2) und MIDI_MONO laufen über die Poly-Engine mit `maxVoices = 1`; ein Pfad statt zweier.
- FREE hält die **feste Referenznote** („Fixed Ref. Note“) — also genau die Note, bei der der Verschiebungsfaktor 1,0 beträgt. Das ist **nicht zwangsläufig A4**; welche Note es ist, folgt aus der Referenznote- bzw. der `a4`-Einstellung. Zusammen mit dem Regler `pitchSemitones` („Pitch (semitones)“) ergibt sich daraus die Verschiebung, die FREE liefert; der Faktor ist damit deterministisch und unabhängig von der Tonhöhenerkennung (Entscheidung des Nutzers, kein Provisorium). Der `a4`-Regler darf FREE **nicht verstimmen**, sondern bestimmt ausschließlich die Zuordnung der gehaltenen Note zur Referenz.
- Der Mono-Codec verschwindet aus dem Produktivpfad, bleibt aber als Baustein für die Offline-Referenztests (`ab_null`, `offline_render`) erhalten.
- Die zwei getrennten Dry/Wet-Mischer werden zu **einem** gemeinsamen Mischer zusammengelegt, damit beim Moduswechsel auch der Dry-Anteil nahtlos bleibt (Entscheidung des Nutzers). Die technische Ausgestaltung ist Teil der Umsetzung.
- Ein Wechsel der Stimmenzahl oberhalb der neuen Grenze darf hart abschneiden; **keine** Ausblendung nötig (Entscheidung des Nutzers, Begründung: „maxVoices wird ohnehin auf Maximum gestellt und dort belassen“).
- Klangänderung in FREE ist erlaubt und erwartbar (Allpass-Dekorrelation, Panning, Per-Voice-Glättung, Warmup); Referenzdateien werden bewusst neu erzeugt. Vor dem Commit wird der Nutzer informiert, welche Referenzdateien sich ändern und wie groß das Delta ist (AGENTS-Regel).
**Gate:** `make test` grün; FREE- und MIDI_MONO-Klang gegen bisherige Aufnahmen geprüft und die Abweichung begründet; Latenz unverändert `128 + FFT` in allen Modi; Latenzmatrix bleibt gültig; eine Messung der Leerlauf- und Lastwerte mit genau einer Stimme liegt vor (bisher gibt es nur 4- und 8-Stimmen-Werte).
**Fortschritt:** Schritt 1 (Messbasis) abgeschlossen — neuer Test `unified_mode` hält Latenz, Stimmenzahl, Gate-Zustand und Dry-Anteil aller vier Modi fest; `poly_bench` misst zusätzlich genau eine Stimme (48 kHz stereo: 1 Stimme 1,73 %, 4 Stimmen 4,68 %, 8 Stimmen 10,71 %). Schritt 2 (Gate-Hinweis, wirksame Stimmenbegrenzung) abgeschlossen. **Schritt 3 abgeschlossen:** FREE läuft über den Poly-Motor, hält dauerhaft die feste Referenznote (Neusetzen nach Panik/All-Notes-Off/Event-Überlauf/Rekonfiguration) und liefert exakt `2^(pitchSemitones/12)`; der A4-Anteil wird über den Halbton-Aufschlag neutralisiert. Nur die FREE-Vergleichswerte wurden neu erzeugt (`instance_render`-FREE-Zeilen, Router-FREE-Prüfsumme, `unified_mode`-FREE-Ist-Werte, `factor_source`-S7); Poly-Szenarien und die übrigen Prüfsummen blieben bit-identisch. **Schritt 4 abgeschlossen:** MIDI_MONO ist jetzt „MIDI_POLY mit genau einer Stimme“ (Poly-Zweig, neutrales Gate, harte Obergrenze 1); Faktor für fünf Noten bit-gleich zum alten Mono-Weg (Fixed A4, ≤ 3,8e-8; Snap/Follow identisch). Wechsel MIDI_MONO ↔ MIDI_POLY ohne Neubau (Poly-Builds 1/1/1), ohne Latenzänderung (4224) und ohne Aussetzer. Gemessene Unterschiede: Notenwechsel +2048 Samples später hörbar (20-ms-Steal + 85-ms-Attack-Blende statt Codec-Snap), Bend rund 112 Samples früher (blockweise statt segmentgenau), Glide 63 % nach 106,7 ms statt Snap (10,7 ms). Pegel bei Faktor 1,0 jetzt 0,2505 statt 0,3542 (−3,01 dB, Equal-Power-Pan wie FREE/MIDI_POLY). Geändert wurden nur die MIDI_MONO-Werte (Router-Prüfsumme `352e150b`, `unified_mode`- und `free_mode`-Ist-Werte, T2/R3/R5 auf `REFERENCE` umgestellt); REFERENCE, MIDI_POLY, `instance_render`, `offline_render`, `latency_matrix`, `params_golden`, `ab_null` und T2-Schwelle unverändert. **Schritt 5 abgeschlossen:** REFERENCE läuft über den Poly-Motor; damit ist **kein Modus mehr auf dem Mono-Codec**. Zwei verhaltensneutrale Bausteine: Faktor-Override je Stimme (Wert + Gültigkeitsflag, Default ungültig) und Gate aus `voiced` (`PL_POLY_GATE_FROM_VOICED`, Default neutral); beide sind ohne Setter byte-gleich zu explizit neutral (Hash `36ed47d0`, 30 720 Samples). REFERENCE hält eine Dauer-Stimme, schreibt `frame.refFactor` direkt als Override (a4/Referenznote wirkungslos), hält den letzten Wert bei Verlust, snappt beim ersten gültigen Wert (−0,01 Cent) und öffnet/schließt das Gate in 10,00 ms. Faktor-Exaktheit: 0,5 (+0,00 ct), 0,75 (+0,00 ct), 2,0 (+0,06 ct), 0,25 (+0,00 ct). Pegel Faktor 1,0 jetzt 0,2505 statt 0,3542 (−3,01 dB, Equal-Power-Pan). Geändert: Router-REFERENCE-Prüfsumme `d7be51d1`, `unified_mode`-REFERENCE-Ist-Werte (Stimmen 1/1), `mono_chain`-T2 gegen direkte Poly-Engine, `request`-R3/R5 auf latenten Kanalwunsch, neuer Test `reference_poly`; `reference_mode` X1–X8 unverändert grün (X5 unverändert). **Schritt 6 abgeschlossen:** Der zweite Mischer (`monoMix`) und der Mono-Codec sind aus der Instanz entfernt; die Gate-Entscheidung fällt nur noch in `apply_requests()` (Kategorie MODE). Ist der Poly-Pool nicht bereit, wird der gesäuberte Dry-Eingang durchgereicht (kein Codec-Rückfall, kein NaN, kein Absturz). Alle vier Modi messen vor/nach identisch (FREE/REFERENCE 0,2500, MIDI_MONO/MIDI_POLY 0,1920 RMS; Latenz 4224; Gate unverändert); alle vier Baseline-Dateien unverändert, `ab_null` bit-identisch. **Schritt 7 abgeschlossen:** voller `./scripts/ci.sh` grün (Schritt 1 Core 32 s, Schritt 2 Test+Referenzen 166 s, Schritt 3a ASan/UBSan 122 s, Schritt 3b TSan 263 s, Schritt 4 `engine_stability` 121 s; Gesamtdauer 704 s). T2 (14–16 kHz, 1,2554 dB) unverändert als akzeptierte Einschränkung; alle übrigen T1/T3/T4/T5/T7 grün. `make test`: 54 registriert, 53 grün, `param_race` übersprungen. WP-46 ist damit ✅ abgeschlossen.

#### WP-44 — Transition-Schnittstelle ✅
`Bezug:` Story „weiches Überblenden“; F15 · `Abhängig:` WP-42, WP-46 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Zwei Konfigurationen oder Modi lassen sich ohne Klick überblenden, ohne die Latenz zu ändern.
- `pl_transition` mit `begin`, `mix`, `active`, `finish`; equal-power, deterministisch.
- Nur Blends zulassen, deren Engines dieselbe Latenz melden; sonst Reconfig-Request mit anschließendem Blend.
- Blend-Zeit als Deskriptor-Parameter, Default neutral, Doku in [PARAMETERS.md](docs/PARAMETERS.md).
- Kein Alloc/Lock im Blend; Puffer in `prepare`.
- **Geltungsbereich (voraussichtlich nur noch Modus-/Stimmenzahl-Wechsel, abschließend zu klären nach WP-46):** Die Bewertung von WP-44 erfolgt **nach** WP-46 und kann ganz entfallen, wenn die Vereinheitlichung den Motortausch beseitigt.
- **Nutzerentscheidung (im offenen Widerspruch zum Ziel oben):** FFT-Größe und Oversampling dürfen beim Umstellen knacksen; **kein** Smoothing, **keine** Überblendung für diese Wertänderungen — beide Parameter werden einmal passend eingestellt. Der Zieltext „ohne Klick überblenden“ bleibt bestehen, ist für FFT/Oversampling aber ausdrücklich eingeschränkt.
**Gate:** Klick-Test unter definierter, begründeter Schwelle; Latenz während des Blends konstant; Zustand nach Abbruch definiert.
**Fortschritt:** Nach WP-46 entfällt der Motortausch. Der vorhandene Wechsel (10-ms-Gate-Blende + Glide) wurde über **alle 12 geordneten Moduspaare** gemessen (`unified_mode` T): Klick-Ratio `max|Δ|/RMS < 0,5` (wie `mix_test`), schlechtester Wert **0,461** (FREE→MIDI_POLY, neuer Notenonset nach der Engine-Latenz), alle übrigen ≤ 0,051; Latenz 4224 vor/nach, Poly-Build-Zähler 1/1, Ausgang finit, RT-Guard 0. Kein neuer `pl_transition`-Blend nötig; ein zusätzlicher Deskriptor-Parameter entfällt. Die FFT-/Oversampling-Einschränkung des Nutzers (Knacksen erlaubt, kein Smoothing) bleibt unverändert.

#### WP-45 — Phase Locking gegen Drift des Phasenakkumulators 🚧
`Bezug:` Review §3c; Drift-Befund: Phasenakkumulation `gSumPhase` ([`src/dsp/sparta_pitch_shift.c`](src/dsp/sparta_pitch_shift.c:398)) und Bin-Mapping über den Faktor ([`src/dsp/sparta_pitch_shift.c`](src/dsp/sparta_pitch_shift.c:350)-`368`); Messprogramme `/tmp/eng_drift.c`, `/tmp/eng_iso.c`, `/tmp/eng_reset.c` · `Abhängig:` WP-42 (Engine- und Swap-Schnittstelle) · `Risiko:` mittel–hoch (DSP-Numerik) · `Live:` hoch (Klangbild, Phasenkohärenz)
**Ziel:** Die Phasenkohärenz bleibt über mehrere Pitch-Änderungen erhalten; Nachbar-Bins um Spektralpeaks werden gemeinsam phasen-gekoppelt, statt pro Bin unabhängig zu akkumulieren.
Nummerierung: WP-40 ist bereits an die Analyse- und Faktor-Quellen vergeben; WP-45 ist das nächste freie Paket in M4, ohne dass bestehende Pakete umnummeriert werden.
Bearbeitungsreihenfolge: WP-45 wird **vor** den Schritten 2 bis 6 von WP-46 umgesetzt, obwohl WP-46 in der Lesereihenfolge davor steht.
- **Drift reproduzierbar machen:** Messung aus `/tmp/eng_drift.c` und `/tmp/eng_reset.c` als Test formulieren, die den kumulativen Phasen-/Kohärenzfehler über N Faktorwechsel quantifiziert (heute: `rms` fällt von 0.210 auf 0.125 nach 20 s Umschalten 1.0↔1.06 alle 100 ms, `hp/rms` steigt 0.463 → 0.645; Rückkehr auf Faktor 1.0 erholt nur auf ~0.164, `eng_drift`).
- **Ursache im Code benennen:** In der Synthese akkumuliert jeder Bin seine Phase unabhängig (`gSumPhase[ch][k] += tmp`, [`src/dsp/sparta_pitch_shift.c`](src/dsp/sparta_pitch_shift.c:398)); beim Faktorwechsel verteilt `p = k·fk` die Bins neu ([`src/dsp/sparta_pitch_shift.c`](src/dsp/sparta_pitch_shift.c:350)-`368`), ohne Kopplung an Nachbarbins. Die Phasenbeziehung benachbarter Bins zerfällt; ein reiner Phasen-Reset stellt den Ausgang wieder her (`eng_reset`: 0.125 → 0.211), was die Diagnose bestätigt. Isoliert man Einzeleffekte, driften weder konstantes Mapping (Faktor 1.06) noch Spektralwechsel/Chirp bei Faktor 1.0 (`eng_iso`, A/B/C über 120 s stabil) — die Ursache sind wiederholte Faktorwechsel, nicht die statische Abbildung. Der Akkumulator selbst wächst wegen `double` + Wrap nach [-π, π) nicht unbeschränkt; „Drift“ meint hier den Verlust der Inter-Bin-Phasenkohärenz, nicht den Betrag von `gSumPhase`.
- **Phase-Locking-Verfahren einführen:** Peak-Identifikation im Magnitudenspektrum (`gAnaMagn`), Nachbarbins an die Phase des Peaks binden (Identity Phase Locking); Parameter Peak-Suchfenster (z. B. ±2 Bins) und Lock-Breite (bis zur Mitte zum nächsten Peak) festlegen und im Code dokumentieren.
- **Verhalten bei Faktorwechsel definieren:** Phasenbezug beim Faktorwechsel neu verankern, ohne Sprung im Ausgang (kein Klick); Verankerung OLA-/Fenster-konform.
- **CPU-/Speicherwirkung abschätzen** (Peak-Suche pro Hop, vorallokierte Peak-Listen, kein Alloc im Audio-Thread) und im Bench prüfen.
- **Doku:** [`docs/SIGNAL_PATHS.md`](docs/SIGNAL_PATHS.md) bzw. [`STATUS.md`](STATUS.md) um den neuen Synthese-Schritt (Peak-Locking zwischen Analyse und OLA) ergänzen.
**Gate:** Drift-Test: nach 20 Faktorwechseln und Rückkehr auf 1.0 bleibt die RMS-Abweichung gegenüber dem frischen Zustand unter 5 % (heute ~22 %: 0.210 → 0.164 in `eng_drift`), ohne dass ein Phasen-Reset nötig ist. Klick-Test beim Faktorwechsel (Methode wie [`tests/mix_test.c`](tests/mix_test.c)) unter definierter, begründeter Schwelle. **Beabsichtigte DSP-Änderung:** `ab_null` sowie die Referenzdateien (`offline_render`, `instance_render`) ändern sich bewusst — neu erzeugen und im Commit begründen; T2 (14–16 kHz, 1.2554 dB) **nicht** anfassen. Referenzänderungen werden nach der gelockerten Referenzdatei-Politik in [`AGENTS.md`](AGENTS.md) (§ Tests) behandelt: die Abweichung wird als unhörbar oder bewusst besser begründet, und der Nutzer wird vor dem Commit informiert, welche Referenzdateien sich ändern. Sanitizer (ASan/UBSan, ggf. TSan) und Determinismus wie üblich.
**Status:** 🚧 — Ursachenanalyse, Identity Phase Locking (Default **Aus**) und
die experimentellen Stufen **Voll**, **Schmal**, **Träge**, **Gebiet** und
**Gradient** sind umgesetzt und vermessen (siehe
[`STATUS.md`](STATUS.md), WP-45 Schritte 2/3). Die Entscheidung über
den Produktivmodus steht nach dem Hörtest aus.
**Gradient (Modus 5):** Phase wird von der Spitze über lokale
Nachbardifferenzen fortgeschrieben und bricht an schwachen oder mehrdeutigen
Kanten ab. Messung: kein Gewinn beim Wobble (AM-Spannweite 6,9–10,3 dB gegen
4,4–4,6 dB bei Voll/Schmal), leichter Gewinn beim Störanteil im
Halbtonraster (−1,9 % Sägezahn), Modulationstiefe dort aber höher. Modi 0–4
bleiben bit-identisch (Nachweis gegen `HEAD`), Modus 5 ist deterministisch.
**Zwischenstand und offene Punkte (Stand der Untersuchung):**
- Hörurteil des Nutzers: *Aus* ist der schlechteste Modus; *Schmal* klingt am
  besten, aber nicht gut; bei FFT 8192 klingt *Schmal* „richtig gut", kostet
  aber 173 ms Latenz. Live-Anforderung: FFT 1024 mit Oversampling 8 (24 ms).
- Gemessene Grenze: Bei FFT 1024 liegen die Bänder 47 Hz auseinander, ein
  Halbton bei C3 aber nur bei 8 Hz. Die Auflösung ist der begrenzende Faktor,
  nicht die Abbildung (der Modus *Gebiet* hält den Pegel, verliert aber bei
  +1/+2 und fizzelt ab +9).
- Offen: Der Testlauf auf dem Branch hat acht fehlschlagende Einträge
  (`offline_render`, `instance_render`, `poly`, `mixer`, `reference_mode`,
  `router`, `factor_source`, `phase_coherence`), weil sie noch die Erwartungen
  von vor dem Einschalten tragen. Dieser Stand muss vor dem Weiterbau
  abgesichert werden (Standardmodus festlegen, Erwartungen und
  Referenzdateien mit dokumentiertem Delta nachziehen).

#### WP-47 — Alternative Motoren: Bewertung 🚧
`Bezug:` Nutzerideen aus der WP-45-Untersuchung · `Abhängig:` WP-42 · `Risiko:` hoch · `Live:` hoch
**Ziel:** Die Motoralternativen vergleichend bewerten, **bevor** eine gebaut
wird. Ergebnis ist eine Entscheidungsvorlage, keine Umsetzung.
- Randbedingungen, gemessen in WP-45: Latenz `128 + FFT` (1024 → 24 ms,
  2048 → 45 ms, 4096 → 88 ms, 8192 → 173 ms); bei 1024 beträgt der Bandabstand
  47 Hz gegenüber 8 Hz pro Halbton bei C3 — die Frequenzauflösung ist die
  Grenze, nicht die Abbildung.
- Kandidaten (jeweils Aufwand/Risiko):
  1. **Asynchrone Multi-Resolution** (Nutzeridee): mehrere FFTs mit
     unterschiedlicher Länge laufen unabhängig; der Hochtonbereich mit kurzem
     Fenster liefert sofort, der Bass mit langem Fenster zieht nach; die Bänder
     werden hart getrennt summiert, damit keine Auslöschung entsteht, wenn sie
     nicht exakt übereinanderpassen. Senkt die **wahrgenommene** Latenz, nicht
     die Gesamtlatenz. M / mittel.
  2. **Körnermotor (PSOLA)**: 8–15 ms bei C3, keine Vocoder-Phase; Formanten
     wandern ohne Korrektur, Akkorde und Rauschen werden rau. Werden Körner
     gleicher Länge in neuen Abständen gesetzt, bleibt die Hüllkurve stehen;
     wird auf die neue Periode resampled, kommt der Formant-Erhalt über die
     Formant-Stufe aus WP-60 (nicht gratis). M–L / mittel.
     Dieser Kandidat wird als eigenes Paket **WP-48** konkretisiert (Zielbild,
     Gate und die bewusste Grenze bei polyphonem Material stehen dort).
  3. **Pitch-synchronous FFT**: Fenster an die Periodenlänge koppeln,
     Auffüllen auf die nächste Zweierpotenz statt Resampling; braucht sichere
     Tonhöhe. M–L / mittel.
  4. **Phase-Gradient**: schwache Bänder behalten die Phasenbeziehung des
     **Eingangssignals** statt der Spitze. M–L / mittel.
  5. **Fast CQT**: gleichmäßige Auflösung über die Oktaven, teure
     Rücktransformation. L / hoch.
  6. **Additives Modell**: kein Fenstern, aber Transienten und „Grit"
     verschwinden. L / hoch.
- **Mehrere Engines nebeneinander („Lab"-Gedanke, Entscheidung des Nutzers):**
  Die Engine-Schnittstelle aus WP-42 lässt mehrere Motoren zu. Sie werden nicht
  gegeneinander ausgetauscht, sondern stehen zur Wahl; die Auswahl wird ein
  späterer Parameter in der Nähe von WP-52, kein Umbau der bestehenden Engine.
**Gate:** Bewertungstabelle je Kandidat mit gemessener Latenz, Rechenlast,
Verhalten bei Sprache, Gesang und Akkord sowie Formant-Erhalt; dazu eine
Empfehlung mit Begründung. **Keine Umsetzung ohne eigenen Beschluss.**
**Fortschritt (Teil 1, schlankes WP-47, Nutzerentscheidung):** Bewertet wurde
**nur** PSOLA gegen den Ist-Vocoder; die übrigen fünf Kandidaten bleiben
bewusst unbewertet. **Das Gate ist damit nicht erfüllt** (Bewertungstabelle
über alle Kandidaten fehlt); der Status bleibt 🚧, bis die übrigen Kandidaten
nachgezogen sind. Messbasis ist der neue ctest `psola_eval`
(Label core) mit dem Testprototyp `tests/support/pl_psola_proto.{h,c}` —
**kein Produktivpfad, keine Engine-Integration, kein Parameter**. 48 kHz,
2-s-Szenen, Vocoder FFT 1024/Osamp 4:

| Kandidat | Latenz | Tonhöhe (Sinus 220 → 261,6 Hz) | Rechenlast | Klick Sinus | Formant (Zentroid Ausgang/Trocken) |
|---|---:|---:|---:|---:|---:|
| Vocoder (Ist) | 24,0 ms | −0,29 ct | 127× Echtzeit | 0,050 | 1,489 |
| PSOLA (2 Perioden, Resampling) | 9,1 ms (Sinus) / 15,4 ms (C3 130 Hz) / 36,3 ms (Dreiklang) | −0,29 ct | 673× Echtzeit | 0,053 | 1,490 |

- **Sprache** (voiced + Zischlaute): PSOLA finit, Klick 1,424 (Vocoder 2,456) —
  rau, aber kein Absturz/NaN. **Akkord**: finit, Klick 0,097; die Latenz steigt
  durch die mehrdeutige Periodenschätzung auf 36,3 ms — die dokumentierte
  Grenze. **Formant**: Bei beiden Motoren wandert der Schwerpunkt mit dem
  Faktor (≈1,49); PSOLA-Resampling liefert keinen Formant-Erhalt, WP-60 bleibt
  nötig (Korn-Strategie „gleiche Länge" wäre die Alternative).
- **Empfehlung:** PSOLA ist für monophone, tieftonige Harmonizer-Signale
  vielversprechend (Latenz, Tonhöhe, Rechenlast). Vor einem Serieneinsatz
  braucht es eine bessere Unvoiced-/Kornbehandlung (Sprache) und für den
  Vokalklang die Formantstufe. **WP-48 als wählbarer Motor umsetzen**, mit der
  ausdrücklichen Grenze Akkord/polyphones Material und WP-60 für den
  Formant-Erhalt. Die übrigen WP-47-Kandidaten (Multi-Resolution,
  pitch-synchrone FFT, Phase-Gradient, Fast CQT, additiv) bleiben unbewertet;
  das ist die bewusste Reduktion dieses Durchlaufs.
- **Offen für den Abschluss von WP-47 (Termin ausdrücklich später):** die fünf
  übrigen Kandidaten mit derselben Messbasis (`psola_eval`-Format: Latenz,
  Rechenlast, Klick, Formant, Sprache/Akkord) bewerten und die Empfehlung
  daraus erneuern. Erst danach wird der Status auf ✅ gesetzt.
- **Entscheidungen (2026-11-14, Nutzer):**
  - **Pitch-synchrone FFT wird als dritte Engine gehört, nicht aussortiert.**
    Der Nutzer will das Verfahren unabhängig von Messwerten in der UI
    ausprobieren. Ein negatives Messergebnis (nicht besser oder gar schlechter
    als der Ist-Vocoder) ist ein Ergebnis, aber kein Abbruchgrund: die Änderung
    wird nicht verworfen, sondern als dritte Engine umschaltbar gemacht. Der
    Einbau in die UI ist ein **eigenes Arbeitspaket** (Parameter, State/Preset,
    Doku, Tests) und **nicht Teil der Bewertung**.
  - **Multi-Resolution bleibt im Rennen, solange der Klang überzeugt.** Die
    Last wird am realistischen Betriebsfall gemessen: **drei bis vier Stimmen**.
    **Acht Stimmen** bleiben als Spitzenwert-Messung dokumentiert, sind aber
    kein Ausscheidungskriterium. **Klangurteil und Lasturteil werden getrennt
    geführt:** ein klanglich überzeugender, live zu teurer Kandidat bleibt als
    Studio-/Offline-Option bestehen statt auszufallen. Die frühere harte Grenze
    „mehr als ein Kern bei acht Stimmen“ ist damit **überholt**; sie bleibt als
    **Hinweis auf die Live-Grenze** erhalten, nicht als Ausschluss.
  - **Nächster Schritt: Transienten-Messung als wiederverwendbare Sonde** —
    klein, für beide Kandidaten und jede künftige Engine nutzbar und ohne
    Eingriff in den Produktivpfad. Sie liefert die Vergleichsbasis für die noch
    offene Bewertung der übrigen Kandidaten.
  - **Nächster Schritt: pitch-synchrone FFT als dritte Engine.** Sie wird mit
    einem enginespezifischen Regler für die Fensterlänge gebaut — und damit für
    die gemeldete Latenz. Der Regler ersetzt den harten Deckel: niedrig
    eingestellt kurz und knackig mit wenig Latenz, hoch eingestellt bassfest mit
    mehr Latenz.
- **Offener Punkt (2026-11-15): Formantkette verfälscht die Wellenform bei
  Faktor 1,0 — ✅️ erledigt (2026-11-15).** Der ctest `psync_mod` fand auf
  obertonreichem Signal mit Formantmodus „bewahren“ vier Verletzungen der
  Schwelle −20 dB (vor dem Umbau gemessen: 100 Hz −7,7 dB, 150 Hz −11,0 dB,
  200 Hz −13,1 dB, 440 Hz −17,9 dB). Betroffen war die Formantkette, nicht der
  FFT-Motor: die Wellenform kam verfälscht heraus, obwohl der Pitch gar nicht
  verändert wurde. **Behoben:** Der **feste 75-Hz-Hochpass**, der die tiefen
  Harmonischen verdrehte, wurde entfernt; den Schutz unterhalb der
  Ausgangsgrundfrequenz übernimmt der Tracking-Hochpass (0,85 × f_out). Neue
  Klangtreue −28,8 / −28,6 / −28,4 / −27,9 dB, alle unter der Schwelle. Die
  Liste `g_known` im Test ist leer, die Schwellen sind unverändert.
- **Offener Punkt (2026-11-15, ⬜ geplant): keine UI-Rückmeldung bei zu kurzem
  psync-Fenster.** Ein Fenster kürzer als etwa eine Periode des erkannten
  Grundtons erzeugt Energie zwischen den Harmonischen (Faustformel:
  Fenster_ms ≳ 1200 / Grundfrequenz; ≥ 18 ms bei 66 Hz, ≥ 15 ms bei 82 Hz,
  ≥ 12 ms bei 100 Hz; Details in [`STATUS.md`](STATUS.md)). Der
  Nutzer hört die Rauigkeit, sieht aber nicht, dass die Fenstereinstellung die
  Ursache ist. Die UI soll warnen bzw. den Mindestwert vorschlagen. Angehängt an
  diesen psync-Block statt als eigenes Arbeitspaket, weil es dieselbe Engine und
  dieselbe Fensterlänge betrifft — kein neues Paket nötig.

#### WP-48 — PSOLA-Motor als wählbarer Motor ✅️
`Bezug:` Harmonizer-Story (Jacob-Collier-Harmonizer, Antares-Technik, MIT/Ben Bloomberg — als Anwendungsbezug, nicht als technischer Beweis); F8; Kandidat 2 aus WP-47 · `Abhängig:` WP-42 (Engine-Schnittstelle, fertig), WP-46 (Motorauswahl entkoppelt), WP-47 (Bewertung der Kandidaten) · `Risiko:` hoch (neuer Motor, Periodenmarken, stimmlose Abschnitte) · `Live:` hoch
**Ziel:** Ein zeitbereichsbasierter Pitch-Shift-Motor hinter der bestehenden
Engine-Schnittstelle ([`src/dsp/pl_engine.h`](src/dsp/pl_engine.h:1)); PSOLA
steht für „Pitch Synchronous Overlap and Add“ — Körner werden im Tonhöhenraster
geschnitten und überlappend wieder zusammengesetzt, ohne Spektralanalyse. Er ist
**wählbar, nicht Ersatz**. Hauptanwendungsfall ist der Harmonizer-Betrieb: eine
gesungene Note, mehrere per MIDI gespielte Zieltonhöhen gleichzeitig, sehr
geringe Latenz.
- **Periodenmarken** aus der vorhandenen Grundfrequenz-Erkennung
  ([`src/analysis/pl_pitch_detect.h`](src/analysis/pl_pitch_detect.h:1),
  YIN/CMNDF, 25–1200 Hz, Zweipfad); Kornlänge eine bis zwei Perioden (bei C3 rund
  8–15 ms), Hann-Korn, rund 50 % Überlappung, deterministisch ohne Zufall.
- **Kein FFT im Signalweg:** die Latenz ist Grain-Länge plus Blockrahmen und
  damit deutlich unter dem Vocoder, der heute über
  [`src/dsp/pl_latency.h`](src/dsp/pl_latency.h:1) `128 + FFT` meldet (1024 →
  24 ms, 2048 → 45 ms, 8192 → 173 ms).
- **Der Formanterhalt hängt von der Korn-Strategie ab und ist nicht
  bauartbedingt:**
  - Werden Körner **gleicher Länge** in neuen Abständen gesetzt, bleibt die
    Spektralhülle stehen — die Formanten bleiben, dafür ändert sich die Dauer
    bzw. es braucht eine Zeitdehnung.
  - Werden die Körner auf die neue Periode **skaliert** (Resampling),
    verschieben sich die Formanten mit, wie beim Phase Vocoder.
  - Für den **Harmonizer-Betrieb** (Latenz **und** korrekte Vokalfarbe) ist der
    Resampling-Weg nötig; dort wird der Formant-Erhalt **nicht** gratis
    geliefert, sondern braucht die Formant-Stufe aus WP-60
    ([`src/dsp/pl_formant.h`](src/dsp/pl_formant.h:1),
    `ignore`/`preserve`/`remove`) oder ein eigenes Verfahren im Korn.
- **Harmonizer-Betrieb:** der Poly-Pfad berechnet je Stimme bereits einen
  Faktor; PSOLA setzt ihn in Kornversatz und Resampling um. Damit entsteht
  „mehrere Zieltonhöhen aus einer Note“ ohne zweite Enginestruktur.
- **Implementierung als weiterer Adapter** hinter `PL_EngineOps` mit
  `supports_notes = 1`; die Kennzeichen `needs_priming` und `has_internal_mix`
  werden für diesen Motor festgelegt und dokumentiert. Kein Eingriff in die
  `pl_instance`-Struktur ([`src/core/pl_instance.c`](src/core/pl_instance.c:1)),
  keine zweite Verdrahtung neben Codec, Poly und Swap.
- **Ehrliche Grenze, ausdrücklich dokumentieren:** PSOLA ist für **monophonen**
  Input gedacht. Bei Akkorden und bei polyphonem Material bricht die
  Periodenmarkierung; dort bleibt der Vocoder die richtige Wahl. Ebenso braucht
  es eine Behandlung **stimmloser Abschnitte** (Zischlaute, Konsonanten): ohne
  Periodenmarken muss auf ein Rausch- oder Überblendverhalten ausgewichen werden,
  sonst entstehen Aussetzer.
- **Umschaltung als Parameter** erst nach WP-46 (Motorauswahl entkoppelt) und
  nach der Bewertung in WP-47; in diesem Paket zunächst als experimenteller
  Schalter wie bei Phase-Lock und Formant.
**Gate:**
- Latenz bei C3 gemessen und belegt, Ziel ≤ 20 ms (Vocoder mit FFT 1024 liegt
  bei 24 ms, mit 2048 bei 45 ms).
- Tonhöhengenauigkeit ≤ 5 Cent im gehaltenen Ton.
- Formanterhalt bei +7 Halbtönen besser als der Vocoder, gemessen mit den
  Kennzahlen aus [`tests/formant_test.c`](tests/formant_test.c:1)
  (Formantfehler in Cent). Das ist eine **Anforderung an die gewählte
  Korn-Strategie**, nicht eine Eigenschaft der Bauart: Bei Resampling ist der
  Erhalt erst über die Formant-Stufe (WP-60) oder ein Korn-eigenes Verfahren
  erreicht.
- Sprache mit Zischlauten und Konsonanten ohne Aussetzer und ohne Klicker
  (Klick-Metrik wie [`tests/mix_test.c`](tests/mix_test.c:1)).
- Determinismus bit-identisch über zwei Läufe; RT-Guard 0 Allokationen/Locks;
  kein `malloc` im Audio-Pfad.
- Klangvergleich PSOLA gegen Vocoder dokumentiert, mit der Angabe, für welches
  Material welcher Motor geeignet ist.
- Ein Akkord-Fall ist als **erwartete Grenze** dokumentiert und getestet
  (Verhalten definiert, kein Absturz, kein NaN).
**Fortschritt (WP-48a abgeschlossen):** Der Streaming-Kern
[`src/dsp/pl_psola.{h,c}`](src/dsp/pl_psola.h) steht: Korn zwei Perioden, Hann,
Resampling auf die Zielperiode, Grain-Scheduler mit Repeat/Skip-Korrektur, damit
Eingabe und Ausgabe im Gleichschritt bleiben (kein „in die Zukunft lesen“).
Neuer ctest `psola_voice` (Label core): Sinus 220 → 261,6 Hz **−0,29 ct**;
220 → 110 Hz **0,00 ct**; Unvoiced 220 bleibt 220 (**0,00 ct**); C3 130 →
154,6 Hz **+0,12 ct**; Nominal-Latenz **15,4 ms** (738 Samples); Klick
0,049/0,020; Determinismus byte-gleich; RT-Guard 0.
**WP-48b Teil 1 abgeschlossen:** Der Motor ist als experimenteller Schalter im
Poly-Pfad verdrahtet (`pl_instance_set_motor` → `pl_poly_swap_set_motor` →
Swap-Reconfigure). Der Wechsel baut die neue Engine, primt sie mit ihrer
eigenen Latenz und tauscht klickfrei; die gemeldete Latenz folgt der AKTIVEN
Engine. Neuer ctest `psola_motor`: Default Vocoder **4224** Samples; PSOLA aktiv
**738 = 15,4 ms** (≤ 20 ms), Ausgang RMS **0,2500**, Klick **0,041**; zurueck
auf Vocoder wieder **4224**; RT-Guard 0; Poly-Builds **1→2→3** (ein Build je
Wechsel). **WP-48b Teil 2 abgeschlossen:** Transienten-Bypass (30 ms) mit fester
Nominal-Latenz statt Kornwiederholung; Unvoiced-/Zischlaut-Pfad getestet.
`psola_voice` S7: Peak@D **0,4999**, Peak@2D **0,0000** (kein Duplikat);
S4-Burst **16,5 ms**; S8 voiced **0,3535**, unvoiced **0,1478** ohne Aussetzer;
S9 Akkord finit (RMS **0,1788**, Klick **1,635** — erwartete Grenze).
**WP-48b Teil 3 abgeschlossen (hörbar im Host):** Der Motor ist jetzt ein echter
Parameter `engineMotor` (Choice 0 = `Phase Vocoder`, 1 = `PSOLA`, nicht
automatisierbar, Default Vocoder) mit Auswahlfeld im Editor unter „Voices“.
Der Parameterweg ist Ende-zu-Ende getestet: `psola_motor` **M6a/M6b** schalten
über `pl_instance_set_param` um und zurück (Latenz **738** ↔ **4224**);
**M7** belegt, dass ein gesetzter Startwert schon im ersten Build landet
(genau **1** Build, Latenz **738**). Golden `params_golden.txt` um genau eine
Zeile ergänzt; `params_descriptor` erwartet **19** Parameter; `state_host`
berechnet die Blob-Groesse jetzt aus `PL_PARAM_COUNT`; `vst3_param_probe`
erwartet **20** (19 Parameter + Wrapper-Bypass).
**WP-48c abgeschlossen (Hörbarkeit, nach Nutzertest im Host):** Drei Befunde
behoben, deren Wurzel derselbe war — der Motor benutzte den Korn-Zweig, obwohl
es nichts zu verschieben gab. (1) Bei Faktor 1 wird das latenzrichtige
Rohsignal ausgegeben (`psola_voice` S10: max|out − in[−738]| = **4,7e-19**),
damit ist das Knacken bei Knarrstimme weg. (2) Der Transienten-Bypass
ent-pitcht nicht mehr; er setzt nur noch 40 ms die Repeat/Skip-Korrektur aus —
der Tonanfang ist sofort gepitcht (S12: **261,6 Hz** statt 220 Hz) und der
Anschlag bleibt einmalig (S7: Peak@D 0,4864, Peak@2D 0,0000). (3) 2-ms-
Überblendung Korn/Rohsignal und 8-%-Totband in der Periodenglättung; S11
(Pegelsprung) Klick **0,054**, Akkord-Klick von **1,635 auf 0,108**.
Grenze: perkussive Anschläge können durch die Kornlage bis ~1,25×
Nominal-Latenz später erscheinen (Burst 24,8 ms bei gemeldeten 15,38 ms).
**WP-48d abgeschlossen (Scheduler auf fester Zeitbasis, nach zweitem
Nutzertest):** Die Analyseposition wird jetzt aus der Soll-Latenz abgeleitet und
auf das Periodenraster gelegt, statt per Repeat/Skip nachgejagt zu werden. Damit
sind Verstummen (S13: kleinster RMS 0,2237 statt 0,0000), falsche Latenz
(S14: 656 statt 77 Samples bei gemeldet 738) und die Sprung-Knackser weg; der
Transienten-Bypass entfällt. Neu: 5-ms-Einblender nach Reset (Startklick) und
Faktor folgt auch bei unvoiced dem Ziel (kein Original mehr, S3/S12).
**Nachtrag tiefe Töne:** Die verbleibenden Knackser (Nutzerbefund: „nur bei
Faktor ≠ 1, schlimmer je tiefer“) waren leere Ausgabe-Slots, weil das Korn bei
70 Hz über den Schreibzeiger reichte. Jetzt wird die Analyseposition um ganze
Perioden zurückgelegt statt gewartet: 70 Hz/f=1,5 Klick **1,445 → 0,019**
(neuer Test S15). Grenze: bei tiefen Tönen wächst die reale Latenz dann um bis
zu eine Periode. Offen: Formant-Erhalt im PSOLA-Pfad (WP-61).
**WP-48e abgeschlossen (Rasseln bei Glissando):** Bei stufenlosen Sweeps rasselte
der Ausgang. Ursache war die Positionsführung: Die Analyseposition wurde pro Korn
aus einem anker-gebundenen Raster neu berechnet, und der Anker wurde bei jeder
Periodenänderung zurückgesetzt. Jetzt wird sie inkrementell geführt (pro Korn eine
Periode, dann in ganzen Perioden zur Sollposition). Messung (400→100 Hz, 2 s,
Faktor 1,5): Huellvarianz **5,85 → 2,01 %** (mit Tracker **9,40 → 2,07 %**),
konstanter Ton 0,00 %, ±2 % Zittern 0,16 %. Neuer ctest `psola_sweep` (W1–W5).
Verworfen (gemessen): Totband ganz entfernen (verzerrte den Klang) und Raster
ohne Neuverankerung (33 % Schwankung).
**WP-63 (Up-Pitch):** Bei Faktor 2.0 brach der Pegel ein und ein tiefes Grollen
mischte sich ein. Ursache: (1) die Harmonischen liegen 300 Hz auseinander und
verfehlen die 100–150 Hz breiten LPC-Gipfel; (2) die De-Emphasis (+26 dB bei DC)
verstärkt die bei Up-Pitch entstehenden f0/2-Anteile. Umgesetzt: **adaptive
Bandwidth Expansion** (`a_i·γ^i`, γ = 1 − 0,02·(f−1), bei f=2 also 0,98, mit
Gleichgewinn-Ausgleich) und ein **Hochpass 75 Hz** hinter der De-Emphasis.
Messung (`psola_formant`): Pegel preserve/ignore **1,01** bei +7 HT und **0,80**
bei f=2 (Gate 0,70), Anteil < 80 Hz **0,0000**. Das metallische Flattern bei f=2
bleibt PSOLA-Grenze.
**WP-48f (Vibrato) und Formant-Maß abgeschlossen:** Das 8-%-Totband der
Periodenglättung fror die Periode auf dem Wert aus dem Einschwingen ein —
gemessen **−50,33 ct** Offset bei Faktor 2,0. Ersetzt durch **0 % Totband,
60 ms Glättung, Median-5**: Offset **−0,09 ct**, Vibrato-Hub 51 ct, Ausgang
299,984 Hz (neuer ctest `psola_vibrato`). Dabei zeigte sich, dass der bisherige
Formant-Test (Spektralschwerpunkt) untauglich war: Er meldete einen
funktionierenden Formant-Erhalt als kaputt. Visuelle Auswertung über vier
Grundfrequenzen (80/110/150/220 Hz, `build-spec/index.html`) belegt den Berg;
`psola_formant` prüft jetzt das **Band-Ratio** (Formantband 800–1400 Hz gegen
Höhenband 1700–2600 Hz): Trocken +24,9 dB, ohne Stufe −7,6 dB, mit LPC
**+5,4 dB**. Ein FIR-Forward-Filter wurde gebaut und wieder verworfen (kein
Gewinn, doppelte Laufzeit). `make test` **60 registriert, 100 % grün**.
**WP-48-Doku-Nachzug (Commit `128e9ee`):** Umschaltblende im PSOLA-Formantpfad
(20-ms-Überblendung zwischen Direktpfad und LPC-Ausgang in beiden Richtungen,
200 ms Vorlauf) und Koeffizientenschätzung erst bei gefülltem
2048-Sample-Analysefenster. Gemessen: Klick 7,8× → 1,54×, Pegel-Burst
+17,6 dB → +3,0 dB, Loch −11,0 dB → −2,4 dB; `make test` 66/66.
**Permanenter Regressionstest:** `psola_formant_switch` (ctest, Label `core`)
sichert den Formant-Umschalter dauerhaft ab — Klick ≤ 3×, Pegel-Loch ≥ −5 dB,
Endpegel-Differenz ≤ 6 dB; Ist-Werte **1,55× / −2,25 dB / −1,09 dB**,
Laufzeit 0,50 s.
**Nebenbefund:** Hauptschutz gegen Klick und Pegel-Burst ist der **200-ms-
Vorlauf** (interner Vorlauf, keine gemeldete Latenz), nicht die 20-ms-Blende
(Beleg: Blende 0,001 bei intaktem Vorlauf bleibt grün, 2,13× / −2,30 dB; erst
der auf 5 ms verkürzte Vorlauf wird rot, Loch −6,95 dB).
**Noch offen (nicht erledigt):** Akkord-/Sprach-Klangvergleich im
Produktionsmotor; Koeffizienten-Überblendung (WP-63 Rest);
Einschwingen nach dem Umschalten 400 ms statt angestrebt ≤ 300 ms
(Ursache: Pegelregler mit 100-ms-Zeitkonstante). Status **✅️** (Restpunkte
oben als offen geführt).

#### WP-49 — Ein-Stimmen-Spielverhalten: Übernahme und Notenstapel ✅️
`Bezug:` Nutzerbefund „bei MIDI_MONO springt der Ton langsamer an als bei MIDI_POLY, schnelle Linien klingen leiser“; F3, F8 · `Abhängig:` WP-46 (MIDI_MONO läuft über den Poly-Motor mit wirksamer Grenze 1) · `Risiko:` mittel (Spielgefühl, Notenverwaltung) · `Live:` hoch (Ansprache, Pegel, Legato)
**Ziel:** Ein-Stimmen-Modi spielen sich wie ein einstimmiges Instrument. Ein neuer Ton übernimmt die **laufende** Stimme (Zielnote und Faktor werden auf ihr umgesetzt), statt eine neue Stimme zu starten: keine 20-ms-Verdrängungsblende, kein erneutes 85-ms-Einschwingen. Gehaltene Noten liegen auf einem Notenstapel (Last-Note-Priority).
- **Übernahme statt Neuanschlag:** [`pl_voice_pool_takeover_note`](src/dsp/pl_voice_pool.h:1) setzt Note und Ziel-Faktor auf die klingende Stimme; der Gain bleibt stehen, der Übergang läuft über die vorhandene Glide-Glättung (`glideMs`), bei `glideMs = 0` steht der Faktor sofort. Der erste Ton aus der Stille startet weiterhin regulär mit Einblendung (Knackschutz).
- **Notenstapel:** feste Kapazität 128 Noten, vorallokiert im Instanzzustand, nur Audio-Thread, kein Alloc/Lock. Der zuletzt angeschlagene noch gehaltene Ton klingt; ein Note-Off des klingenden Tons fällt auf den darunter noch gehaltenen Ton zurück (ebenfalls per Übernahme), ein Note-Off einer nicht oben liegenden Note entfernt sie nur aus dem Stapel. Stapel leer → Gate zu, Stimme in den Ruhezustand (bestehendes Verhalten). Panik/All-Notes-Off leert den Stapel und stoppt die Stimme; danach ist das Instrument sofort wieder spielbar.
- **Gate bleibt offen,** solange irgendeine Note gehalten wird (Ableitung aus dem Stimmenzustand, unverändert).
- **Grenzen:** FREE bleibt unverändert („FREE klingt super“), MIDI_POLY behält sein bisheriges Verhalten. Keine neue Parameter-ID, kein Deskriptor-Eintrag.
**Gate:**
- Anschlag: Zeit bis 63 % der Zieltonhöhe bei einem Notenwechsel **unter 20 ms** bei `glideMs = 0`; `glideMs = 20/80` wachsen monoton mit dem Glide. — **erfüllt** (`mono_play` A1/A2: **1,3 / 34,7 / 98,7 ms**; vorher 34,7 / 56,0 / 120,0 ms).
- Notenstapel-Fälle grün: `60 → 67 → 67 los (zurück zu 60) → 60 los (still)`, Note-Off einer nicht oben liegenden Note ohne Klangänderung, drei Noten gestapelt und von oben nach unten abgebaut, Panik mitten im Stapel mit anschließender Spielbarkeit. — **erfüllt** (`mono_play` S1–S4 grün).
- Kein Klick beim Übernehmen (Klick-Metrik wie [`tests/mix_test.c`](tests/mix_test.c:1), < 0,5), auch beim Übernehmen während des Einschwingens (erster Ton 40 ms alt). — **erfüllt** (Übernahme **0,158**, Grenzfall 40 ms **0,105**; Schwelle 0,5).
- Pegelgewinn bei schnellen Linien belegt (8 Noten in 1 s, Messung im eingeschwungenen Zustand über [`tests/support/pl_level_probe.h`](tests/support/pl_level_probe.h:1)). — **erfüllt** (**+3,2 dB**, RMS 0,0479 → 0,0694; kleinster Block-RMS 0,0003 → 0,0345).
- FREE und MIDI_POLY unverändert; RT-Guard 0 Allokationen/Locks; `make test` vollständig grün. — **erfüllt** (FREE/MIDI_POLY bit-identisch, RT-Guard 0, `make test` 67/67).
**Status:** ✅️ — abgeschlossen (2026-11-13). Umgesetzt in [`tests/mono_play_test.c`](tests/mono_play_test.c:1) (ctest `mono_play`). Gemessen (Block 64, FFT 4096, 100 % Wet, FIXED_A4): Anschlag bis 63 % `glideMs 0/20/80` = **1,3 / 34,7 / 98,7 ms** (vorher 34,7 / 56,0 / 120,0 ms). Pegel einer 8-Noten-Linie (Rausch-Sonde) **0,0479 → 0,0694 RMS = +3,2 dB**, kleinster Block-RMS **0,0003 → 0,0345** (die Einblendungs-Lücken sind weg). Klick beim Übernehmen 0,158 (< 0,5), Grenzfall 40 ms 0,105. Die hörbare Tonhöhen-Schwelle (440 Hz dominiert 220 Hz) sinkt von 93,2 ms auf 50,5 ms; sie ist durch die Frame-Rate des Vocoders (1024 Samples = 21,3 ms) begrenzt. Keine Allokationen im Audio-Pfad (RT-Guard 0); FREE und MIDI_POLY unverändert; keine Referenzdatei neu erzeugt; `make test` 67/67 grün.

#### Schnittstellen-Zielbild M4

```c
/* pl_factor_source.h — Quelle liefert einen Halbton-Beitrag */
typedef struct { int valid; float semitones; } PL_FactorValue;
void (*reset)(void* ctx);
int  (*process_block)(void* ctx, const PL_AnalysisFrame* frame, PL_FactorValue* out);

/* pl_factor_combine.h — Basis, Intervall, Offset addieren */
void  pl_factor_combine_set(PL_FactorChain* c, int slot, float semitones);
float pl_factor_combine_eval(const PL_FactorChain* c);

/* pl_engine.h — Mono, Poly und Swap hinter einem Interface */
void (*prepare)(void* ctx, double sr, int maxBlock, int nCh);
void (*process)(void* ctx, const float* const* in, float* const* out, int nCh, int n);
void (*set_factor)(void* ctx, int voice, float factor);

/* pl_envelope_stage.h — Formant-Stage pro Engine */
int  pl_envelope_stage_available(int mode);   /* off, cepstrum, lpc */
void pl_envelope_stage_process(void* ctx, const float* mag, float* env, int bins);

/* pl_router.h — Kanten validieren und ausfuehren */
int  pl_router_validate(PL_RouteMask edges, PL_RouteError* err);
void pl_router_execute(PL_Router* r, PL_RouteMask edges, PL_RouteContext* ctx);

/* pl_transition.h — Crossfade zwischen zwei Zustaenden */
void  pl_transition_begin(PL_Transition* t, float ms);
float pl_transition_mix(PL_Transition* t, float oldSample, float newSample);
```

- `pl_factor_source`: trennt Analyse, MIDI und Festwerte voneinander; macht Quellen austauschbar und einzeln testbar.
- `pl_factor_combine`: ersetzt die exklusive Moduswahl durch komponierbare Halbton-Slots; macht „Input 2 als Basis plus MIDI-Intervall“ zur Datenkonfiguration.
- `pl_engine`: entkoppelt Mono, Poly und Swap vom Adapter; Austauschbarkeit und Testbarkeit ohne Host.
- `pl_envelope_stage`: kapselt Formant-Verfahren pro Engine; erlaubt `off`/`cepstrum`/`lpc` ohne Eingriff in die Engine.
- `pl_router`: macht den Signalfluss validierbar und UI-fähig; Live-Sicherheit durch Prüfung vor Ausführung.
- `pl_transition`: isoliert das Blenden; Klickfreiheit und konstante Latenz werden separat prüfbar.

### M5 — Routing-Graph und Signalpfad-UI

#### WP-50 — Routing-Graph und Validierung
`Bezug:` F3; Review §3b · `Abhängig:` WP-43 · `Risiko:` hoch · `Live:` hoch
**Ziel:** Der Graph ist die Wahrheit für den Signalfluss; Sonderfälle verschwinden.
- Knoten und Kanten gemäß Review §3b; Bitmaske als einzige Kantendarstellung.
- `pitchSource` als Makro über kanonische Kantenmengen; Start-Snap, Gate und Carrier als Kanteneigenschaften statt `if`.
- MIDI-Out-Kante aus der `input_1`-Detektion modellieren; die harte Verdrahtung entfällt.
- Persistenz `routingSchema` plus Bitmaske im Zustand; Validierung beim Laden.
**Gate:** Alle Altmodi erzeugen dieselben Graphen wie die Baseline; ungültige Graphen werden abgelehnt; A/B-Null in allen vier Makros bit-identisch.

#### WP-51 — Migration, Doku-Generator, Diagnose
`Bezug:` F3, F12 · `Abhängig:` WP-50 · `Risiko:` mittel · `Live:` mittel
**Ziel:** Alte Zustände und die Doku folgen dem Graphen automatisch.
- Migration `pitchSource`/`pitchReference` in den Graphen; Legacy-Zustände bleiben identisch hörbar.
- [SIGNAL_PATHS.md](docs/SIGNAL_PATHS.md) aus dem Graphen generieren; nicht implementierte Parameter entfernen oder implementieren.
- Diagnose im Kern: aktive Kanten, Clamp, gehaltene Referenz, letzter Reconfig-Request.
- `ui_param_coverage` um Routing-Parameter erweitern.
**Gate:** Drift-Check zwischen generierter Doku und Code grün; Migrationsmatrix grün; Doku nennt keine nicht existierenden Parameter.

#### WP-52 — Signalpfad-UI und manuelles Routing
`Bezug:` Feature b; F15 · `Abhängig:` WP-50, WP-51 · `Risiko:` hoch · `Live:` mittel
**Ziel:** Nutzer sehen und ändern den Signalfluss; die UI ist eine Ansicht des Graphen, keine zweite Wahrheit.
- Host-neutrales UI-Modell für Knoten, Kanten, aktive Pfade und Diagnosewerte.
- JUCE-Editor rendert das Modell; Routing-Änderungen sind Requests an `pl_instance`.
- Nicht automatisierbare Routing-Schalter klar kennzeichnen; Szenen/Makros als Bedienweg vorbereiten.
- Keine Topologieänderung ohne validierten Graphen; Fehlermeldung im UI, kein Audio-Eingriff.
- Vorlage ist das Checkbox-/Modus-Modell aus WP-41: dort die Root-Note-/Transpose-Darstellung
  und die modusabhängig wirkungslosen Optionen (ausgegraut) in dieser Ansicht umsetzen.
**Gate:** UI-Änderung erzeugt genau einen validierten Request; `ui_param_coverage` grün; Live-Smoke ohne Klick beim Umschalten.

### M6 — Formant als steckbare Stage

#### WP-60 — `pl_formant` als Envelope-Stage ✅️
`Bezug:` Review §3c; Story Formant · `Abhängig:` WP-42 · `Risiko:` mittel–hoch · `Live:` hoch
Bearbeitungsreihenfolge: WP-60 wird **vor** WP-44 umgesetzt (Entscheidung des Nutzers) — die Formant-Erhaltung wirkt unmittelbar auf den Klangeindruck, das Überblenden nicht.
**Ziel:** Formant-Erhaltung sitzt im Analyse-/Synthese-Frame, ohne zusätzliche Latenz.
- Modul `pl_formant` in `src/dsp`, nicht in `src/analysis`; Cepstrum mit Lifter zuerst, LPC als Option.
- Einfügepunkt zwischen Analyse und Synthese in `sparta_pitchShift_apply`; keine Zeitbereichsnachfilterung.
- Eingangs-Hüllkurve einmal pro Hop, da mono-intern; von allen Stimmen nutzbar, Puffer vorallokiert.
- `pl_envelope_stage`-Implementierung für die Schätzverfahren (`off`, `cepstrum`, `lpc`); Denormal-Schutz, deterministisch.
- **Drei Betriebsarten, unabhängig vom Schätzverfahren (Entscheidung des Nutzers):**
  1. `ignore` — Hüllkurve wird mitverschoben. Das ist das heutige Verhalten und der Default.
  2. `preserve` — Quell-Hüllkurve einmal pro Hop schätzen, vor der Verschiebung
     herausrechnen (Spektrum begradigen), verschieben, ursprüngliche Hüllkurve
     wieder anwenden. Die Formantlagen bleiben dadurch erhalten.
  3. `remove` — Hüllkurve herausrechnen und **nicht** wieder anwenden; es bleibt
     das Grundsignal ohne Formantcharakter.
  Die drei Betriebsarten müssen mit beiden Schätzverfahren (Cepstrum und LPC)
  funktionieren; die Wahl des Schätzverfahrens ist eine zweite, getrennte
  Einstellung.
**Gate:** `ignore` bit-identisch zum A/B-Null; Determinismus bit-identisch; Formant-Peak-Erhalt bei ±7 Halbtönen im synthetischen Vokal für `preserve`; `remove` entfernt die Formantberge nachweisbar (Messung); Sanitizer im Lifecycle-Test.

**Ergebnis:** Der Formantfehler (Mittel über beide Formantberge und alle Fälle, in
Cent) sinkt mit der Hüllkurven-Korrektur auf −12 = 55, −7 = 79, −3 = 40, +3 = 42,
+7 = 102, +12 = 94 (Ziel war < 100 bzw. < 150 Cent); ohne Formant-Stufe lag derselbe
Messpunkt bei 1198 / 834 / 299 / 289 / 580 / 1200 Cent. `ignore` bleibt bit-identisch
und kostet keine zusätzliche Rechenzeit, `preserve`/`remove` kosten rund 0,5
Prozentpunkte Echtzeit. **Offener Punkt, ausdrücklich benannt:** Die Teilton-Schärfe
sinkt bei −12 Halbtönen um bis zu 11,4 dB (eigene Nebenbedingung war 2 dB); Ursache:
bei −12 liegen die Ausgangs-Teiltöne nur 4,7 Bins auseinander, die Hann-Hauptkeule ist
4 Bins breit, und die formanttreue Hüllkurve moduliert die Teiltonamplituden stark. Das
Roadmap-Gate von WP-60 ist davon nicht betroffen (es fordert keine Schärfegrenze) — der
Punkt ist als Backlog-Eintrag festgehalten. Der echte Parameter `formantMode` kommt erst
mit WP-61; bis dahin ist der Schalter experimentell und nicht in Presets gespeichert.

#### WP-61 — Formant pro Engine/Modus ✅️
`Bezug:` Story „Formant per Modus schaltbar“ · `Abhängig:` WP-60, WP-20 · `Risiko:` mittel · `Live:` mittel
**Zweitstufe abgeschlossen (2026-11-12, Nutzerauftrag „Zeitbereich statt FFT“):**
Formant-Erhalt für den **PSOLA-Motor** über LPC. Neues Modul
[`src/dsp/pl_lpc.{h,c}`](src/dsp/pl_lpc.h:1): LPC-Analyse (Ordnung 64, Fenster
2048, Pre-Emphasis) → Residuum (inverse FIR) → **PSOLA-Kern unverändert auf dem
Residuum** → Forward-Filter (IIR) prägt den Klangkörper wieder auf, De-Emphasis
hinten. Koeffizienten werden um die PSOLA-Latenz verzögert gelesen; eine
100-ms-Pegelnachführung hält die Kette pegelneutral (ohne sie: −6 dB).
Messung `psola_formant` (+7 HT): Trocken **1096 Hz**, ohne Formant-Stufe
**1410 Hz**, mit LPC **1074 Hz**; Pegelverhältnis **1,00**; RT-Guard 0.
Grenzen: Ordnung 64 löst bis ~4 kHz; `remove` im PSOLA-Pfad ist dort nicht
möglich und wird wie `ignore` behandelt.
**Drittstufe (2026-11-13):** `formantMode` ist jetzt ein echter
Deskriptor-Parameter (Choice `aus`=0 / `bewahren`=1 / `entfernen`=2, Default
`aus`), per ComboBox-Attachment gebunden und Teil von Preset/State; der
experimentelle Direktzugriff ist entfallen. `formantStrength` ist damit
abgedeckt (gemeint ist die Prägestärke = `formantMix`), es wird **kein**
zweiter Parameter eingeführt. Siehe `docs/PARAMETERS.md` 8e.
**Ziel (geklärt 2026-11-13):** Jede Engine entscheidet über Formant-Erhaltung;
Default ist aus. Die frühere Formulierung „Konfiguration pro Engine-Instanz
(Mono, Poly, Blend getrennt)" entfällt: Seit dem Poly-Umbau gibt es diese drei
Instanzen nicht mehr, alles läuft über einen Motor. Die ursprüngliche Absicht
(Phase Vocoder und PSOLA unabhängig konfigurierbar) wird als **Unterscheidung
zwischen geteilten und enginespezifischen Parametern** weitergeführt und
**bei der späteren UI-Gruppierung nach Engine** umgesetzt — siehe die Notiz
„Mehr-Engine-Ausrichtung" in §1. Das System ist modular genug, um die
Gruppierung dann nachzuziehen; es entsteht keine zweite parallele Formulierung.
- `formantMode` ist Deskriptor-Parameter, in der UI gebunden und Teil von
  Preset/State; [PARAMETERS.md](docs/PARAMETERS.md) wird aus dem Deskriptor
  generiert. ✅️
- 8-Stimmen-Bench des echten Instanz-Pfads als **Report** (keine Schwelle):
  Matrix 1/8 Stimmen × Block 128/256 × `formantMode` aus/bewahren; Werte,
  Vergleich und Offline-Einschränkung in [STATUS.md](STATUS.md). ✅️
- Speicher-/CPU-Budget je Stimme als dokumentierte **Schätzung** (Heap-Zuwachs
  aus `create`+`prepare`, nicht hart gemessen): rund 1,2 MiB je Stimme, acht
  Stimmen sind immer vorallokiert. ✅️
**Gate:** Default `off` hält A/B-Null bit-identisch; `ui_param_coverage` grün. —
**erfüllt.** Das frühere Gate „zwei Engines unabhängig schaltbar" ist mit der
heutigen Ein-Motor-Struktur nicht erfüllbar und entfällt; enginespezifische
Parameter folgen mit der UI-Gruppierung nach Engine (WP-52).

#### WP-62 — DSP-Parameter für den PSOLA-Motor ✅
`Bezug:` Nutzerauftrag 2026-11-12 („unterschiedliche Signale: E-Bass, Gesang,
Pfeifen“) · `Abhängig:` WP-48e, WP-61 · `Risiko:` mittel · `Live:` mittel
**Ziel:** Was heute als Konstante im DSP steckt, wird einstellbar — mit
Deskriptor-Eintrag, UI-Bindung, State und Doku.
**Stand 2026-11-13 (abgeschlossen):** Alle vorgesehenen Parameter sind fertig.
`formantShiftRatio` (Impulsantwort-Stauchung `h'(n) = h(alpha*n)`,
`alpha = factor^(1-ratio)`) und `formantMix` (Prägestärke, WP-70a) hatten
Deskriptor-Eintrag, UI-Regler, `PARAMETERS.md` und ctest. Am 2026-11-13 folgten
die vier Restparameter `pitchMinHz`, `pitchMaxHz`, `lpcOrder` und
`trackingResponsiveness` mit Deskriptor-Eintrag, UI-Bindung und generierter
Doku. Gate erfüllt: Defaults halten den `ignore`-Pfad bit-identisch,
`params_golden.txt` um genau vier Zeilen erweitert, VST3-Probe 26
Host-Parameter, `params_test`/`params_contract` 25, `ui_param_coverage` und
`parameters_doc_up_to_date` grün, `make test` 67/67. Keine offenen Unterpunkte.

| Parameter | Bereich | Default | Wirkstelle | Bemerkung |
|---|---|---|---|---|
| `pitchMinHz` | 20 … 500 Hz | 25 | `pl_pitch_detect` (Gültigkeitsgrenze in `pl_analyse_frame`) | tiefe Signale; unter der Grenze gilt unvoiced |
| `pitchMaxHz` | 500 … 2000 Hz | 1200 | `pl_pitch_detect` (Gültigkeitsgrenze in `pl_analyse_frame`) | Pfeifen/Flöte; über der Grenze gilt unvoiced |
| `formantShiftRatio` | 0 … 100 % | 100 | LPC-Kette | 0 % = „Chipmunk“ (Hülle wandert mit), 100 % = Hülle bleibt; Zwischenwerte durch Mischen von Original- und mitgewanderter Hülle |
| `formantMix` | 0 … 100 % | 100 | LPC-Kette (`pl_lpc_set_formant_mix`) | Prägestärke der Formant-Stufe; 100 % = voll, 0 % = neutral |
| `lpcOrder` | 4 … 64 | 64 | `pl_lpc` (Schleifengrenzen) | Bässe/Instrumente brauchen weniger, Stimme mehr; keine Allokation, Default 64 hält bisheriges Verhalten |
| `trackingResponsiveness` | 0,2 … 4,0 × | 1,0 | Detektor-Glättung der F0-Nachführung | > 1 träger, < 1 flinker; Default 1,0 = bisheriges Verhalten |

**Gate:** Jeder Parameter im Deskriptor, in der UI gebunden, in
[docs/PARAMETERS.md](docs/PARAMETERS.md) generiert; Defaults halten alle
bestehenden Tests bit-identisch (`ignore`-Pfad); `ui_param_coverage` grün;
keine Änderung bestehender Parameter-IDs.

### M7 — DPF/CLAP-Adapter

#### WP-70 — DPF-Adapter ✅️
`Bezug:` Review §3a; F1, F2 · `Abhängig:` WP-30, WP-31, WP-33, WP-50 · `Risiko:` mittel · `Live:` mittel
**Ziel:** Ein zweiter Host-Adapter beweist die Host-Neutralität des Kerns.
- `hosts/dpf/Plugin.cpp` mit `init`/`render`, Delegation ausschließlich an `pl_instance`.
- Parameter-API an `pl_params`; Zustand an `pl_instance_state_save/load`.
- Latenz und MIDI-Out aus `pl_instance`; keine eigene Logik im Adapter.
- Format-Targets aus `PL_FORMATS`, CLAP über DPF aktivieren.
**Gate:** DPF-Build grün; CLAP/LV2/VST3 laden und verarbeiten; Parameter- und State-Roundtrip äquivalent zum JUCE-Adapter; gleicher Kern im CLI-Harness.

#### WP-71 — DPF-UI und Format-Notizen ✅️
`Bezug:` Review §3a; offene Entscheidung 3 · `Abhängig:` WP-70 · `Risiko:` mittel · `Live:` niedrig
**Ziel:** Der zweite Host ist benutzbar, ohne die UI doppelt zu bauen.
- Entscheidung dokumentieren: generische DPF-UI zuerst oder Port des JUCE-Editors (umgesetzt als modulares Dark-Lab-UI in Dear ImGui + OpenGL3, Paket I Schritt 1 + 2).
- UI-Modell aus WP-52 wiederverwenden; DPF-Renderer mit Echtzeit-Plots (Pitch & Piano, Spektrum & Formant, Wasserfall, Engine X-Ray), 60-Hz-Frame-Cap, einheitlichem Padding und Linux/GLX-Context-Retention (`DpfGlxKeepCurrent.c`, kein VirtualGL-EGL-Kernel-CPU-Sturm).
- CLAP-Aussage in README/Makefile korrigieren: DPF bringt CLAP mit; „JUCE 8 kann kein CLAP“ ist obsolet.
- Release- und Format-Doku aktualisieren.
**Gate:** DPF-UI zeigt alle Deskriptor-Parameter; Doku-Widerspruch beseitigt; `ui_param_coverage` deckt auch DPF-Bindungen ab.

### M8 — Cleanup und Namenskonventionen

#### WP-80 — Typen, Präfixe, Modul-Split, Doku-Drift (Post-1.x-Cleanup) ⬜
`Bezug:` F10, F12, F9 · `Abhängig:` WP-70 · `Risiko:` niedrig · `Live:` mittel
**Ziel:** Der Kern ist konsistent benannt und frei von historischem Ballast.
- `pl_types.h` von FFT und Allokator trennen; SAF-Dialekt durch `pl_*` ersetzen.
- Mechanischer Rename `pitch_shifter_*` und `sparta_pitchShift_*` auf `pl_*` nach bestandenem A/B-Null.
- `pl_analysis` und `pl_midi` endgültig trennen; Include-Pfade bereinigen.
- Doku-Drift: 3200-Reste entfernen; Latenz nur aus `pl_instance_latency`.
**Gate:** `make test` grün; A/B-Null vor und nach dem Rename bit-identisch; keine `SAF_`-Symbole in Core-Headern.

### M9 — Tracking, Auto-Routing und neuronale Steuerung (⬜ geplant)

Vier Pakete sind aufgenommen, davon ist eines (WP-73) bereits gemessen und geschlossen —
die übrigen drei warten auf Planung; jedes offene wird vor der Umsetzung einzeln
aufgerufen. Gate, Aufwand und Messkriterien werden mit der jeweiligen Planung der drei
offenen Pakete festgelegt; die Abschnitte beschreiben Ziel und Mechanismus, nicht den Bau.
Nummerierung: WP-72 ist durch `WP-72b` in [STATUS.md](STATUS.md) belegt; die vier
Pakete folgen deshalb als WP-73 bis WP-76.

#### WP-73 — Robusteres Pitch-Tracking (Median-Filter) ✅️
`Bezug:` F3; Detektionsbefund „Geister-Peak" · `Abhängig:` keine (baut auf der bestehenden Detektion auf) · `Risiko:` niedrig · `Live:` hoch
**Ergebnis:** Vor der Umsetzung gemessen, als nicht nötig erkannt und geschlossen —
kein Produktivcode geändert.
- **Am Detektor-Ausgang nicht reproduzierbar:** Bei einem Geister-Peak-Signal (55 Hz)
  erzeugt die Rohdetektion 41 echte Oktav-Ausreißer (Sprung exakt 1200 Cent). Die
  bestehende Oktav-Kontinuitätsstufe fängt jedoch alle ab — der größte Ein-Block-Sprung
  am Detektor-Ausgang bleibt bei **0 Cent**.
- **Der beobachtete Effekt war ein Anzeige-Artefakt:** Die springende „Detected:"-Zeile
  in der UI zeigt einen Wert, der schneller springt als der, mit dem die Engine arbeitet;
  im Ausgang war davon nichts zu hören.
- **Warum kein Filter eingebaut wurde:** Ein Median-Filter hätte gegen den beschriebenen
  Fehler nichts getan, aber 5,3 ms (N=3) bzw. 10,7 ms (N=5) Verzögerung der
  Tonhöheninformation gekostet, dazu messbare Vibrato-Dämpfung (72,6 → 71,2 %) und mehr
  Stufigkeit im Glissando (Plateaus 2 → 7).
- **Offener Punkt (⬜):** Falls die springende „Detected:"-Anzeige doch störend wirkt,
  wäre ein Median-Filter **nur auf dem UI-Wert** möglich — ohne Eingriff in den Klangpfad
  und damit ohne Latenzfolge.

#### WP-74 — Smart Auto-Engine Routing (PSOLA vs. Phase Vocoder) ❌ verworfen
`Bezug:` F3, F8 · `Abhängig:` WP-42 (Engine-Schnittstelle), WP-48 (PSOLA-Motor) · `Status:` **verworfen (2026-12-14)** — obsolet seit WSOLA + Cepstrum LPC (`WP-103`/`WP-111`/`WP-112`), da die Motoren heute jeweils eigenständig in beide Richtungen sauber arbeiten und kein latenzkritischer Automatik-Umschalter mehr benötigt wird.
**Ziel:** Beim Pitchen nach unten bleibt der Transienten-Punch erhalten und es
rauscht nicht; beim Pitchen nach oben füllt der Vocoder die spektralen Lücken weich
auf, statt zu zischeln — in beide Richtungen also der jeweils passende Sound.
- **Hintergrund:** Die Tests zeigen ein klares physikalisches Gesetz: PSOLA
  (+ LPC) ist überlegen beim Pitchen nach unten (Transienten-Punch bleibt erhalten,
  kein Rauschen, da die Obertöne zusammenrücken). Der Phase Vocoder
  (+ Formanterhaltung) gewinnt beim Pitchen nach oben (die Phasen-Unschärfe füllt die
  spektralen Lücken weich auf, kein zischelndes Windrauschen).
- **Mechanismus:** Ein dynamischer Automatik-Modus routet das Audiosignal je nach
  Pitch-Faktor intelligent. Pitch < 1,0 erzwingt die PSOLA-Engine, Pitch 1,0 wechselt
  fließend auf die Phase-Vocoder-Engine. So entsteht in beide Richtungen der optimale
  Sound.
- **Klärungsbedarf vor der Planung:** Die Motoren haben unterschiedliche gemeldete
  Latenzen (siehe Referenz; zur Illustration PSOLA ≈ 738 Samples ≈ 15 ms, Phase
  Vocoder ≈ 4224 ≈ 88 ms, Pitch-Sync 3009 ≈ 63 ms bei Default). Ein „fließender"
  Wechsel zwischen ihnen ist nur mit Latenzausgleich oder einer gemeinsamen Latenz
  möglich — das ist eine Grundsatzentscheidung, keine Detailfrage.

#### WP-75 — Neural Formant Mapping (Hybride KI/DSP-Steuerung) 🚧
`Bezug:` F3, F8; Story „Snap-to-Pitch" von Akkorden · `Abhängig:` WP-61 (Formant pro Engine), WP-62 (DSP-Parameter) · `Risiko:` hoch · `Live:` mittel
**Ziel:** Schnelle Tonsprünge beim „Snap-to-Pitch" von Akkorden klingen natürlicher,
weil die Formant-Korrektur nicht mehr starr arbeitet, sondern der biologischen
Kehlkopf-Wanderung folgt.
- **Datenbasis:** Trainingsmerkmale aus **VocalSet**
  (<https://zenodo.org/records/1193957>). Erzeugt mit `tools/build_datasets.sh`,
  abgelegt in `build-dg/datasets/` (im Repo, unversioniert).
- **Stand (2026-11-16):** Der 48-kHz-Durchstich läuft. Trainingsziel ist die
  dB-Spektralhüllkurve (Levinson in torch); Export als generierter
  C-Header (`src/dsp/pl_formant_weights.h`, 9.996 Parameter), Inferenz in reinem
  C11 (`src/dsp/pl_formant_nn.c`, 13→3×64 tanh→12), allokationsfrei, Clamp ±0,999,
  20 ms Glättung, Build-Flag `PL_ENABLE_FORMANT_NN` (Default AUS). Damit ist der
  Klärungsbedarf unten beantwortet: **kein RTNeural** (C++, nicht im Repo, bei
  dieser Größe ohne Nutzen), keine neue Abhängigkeit. Die Nullinie auf dem
  Validierungssatz ist um 20,2 % unterboten (2,104 dB gegen 2,636 dB).
  Offen: Hörprobe, 44,1/96 kHz (Modelle fehlen), Entscheidung, ob das Netz den
  PRESERVE-Modus ergänzt oder ersetzt (mit Flag ON fällt die Band-Ratio von
  `formant_test` F3 auf 2,5 dB gegen 4,1 dB bei OFF).
- **Hintergrund:** Beim Snap-to-Pitch klingen schnelle Tonsprünge unnatürlich, weil
  die Formant-Korrektur starr arbeitet (die biologische Kehlkopf-Wanderung wird nicht
  simuliert). Komplette KI-Voice-Conversion (DDSP/RAVE) erzeugt aber zu viel Latenz.
- **Mechanismus:** Nutzung eines winzigen neuronalen Netzes (MLP via `RTNeural` oder
  `tract`) als „intelligenten Regler" für die bestehende DSP-Architektur. Das Netz
  erhält F0 und RMS als Input und steuert in Echtzeit die optimalen Parameter
  (LPC-Pol-Dämpfung / Shift-Ratio) für den jeweiligen Ziel-Pitch.
- **Klärungsbedarf vor der Planung:** Ein neuronales Netz im Kern bricht die
  Schichtregel („src/core, src/dsp, src/analysis, src/midi: NUR C11. Keine Includes
  aus JUCE, DPF, Host-SDKs"). Zu klären: Modellformat und Inferenz in C11 (Export als
  Konstanten-Tabelle), Modellgröße und Rechenlast pro Block, Lizenz von
  `RTNeural`/`tract`, sowie wie das Netz trainiert und geprüft wird. Keine neue
  Abhängigkeit ohne diese Klärung.
- **Offener Punkt (Samplerate):** Das Plugin (VST3/LV2) muss bei 44,1 / 48 / 88,2 /
  96 kHz gleich gut funktionieren. Ein fest auf 48 kHz trainiertes Modell könnte
  bei 44,1 kHz danebenliegen, weil die LPC-Reflexionskoeffizienten relativ zur
  Nyquist-Frequenz sind. Zwei Kandidaten (noch NICHT entschieden): (a) die k-Werte
  normalisieren, z. B. die Frequenzachse auf Nyquist beziehen; (b) die Samplerate
  als zusätzliches Input-Feature geben. Nur vermerkt, damit die Frage nicht
  verloren geht — keine Entscheidung, kein neues Arbeitspaket.

#### WP-76 — Phase-Vocoder-Transienten-Schärfung (DSP Phase-Reset / Transienten-Bypass) ✅️
`Bezug:` F3, F8; Phase-Locking WP-45 · `Abhängig:` WP-45 (Phase Locking) · `Risiko:` gering–mittel · `Live:` hoch
**Ziel:** Schnelle Transienten (harte Plosive `p, t, k`, Bass-Attacks) kommen auch im Phase Vocoder knackig und sauber durch, statt zeitlich verschmiert zu werden.
- **Umgesetzt (`feat/wp76-vocoder-transient-sharpening`, `603f1d9`, 2026-12-14) ✅️:** Option A (`LowGuard`-Transienten-Bypass + `WP-112`-Mehrstimmen-Pegelkopplung + Auto-AGC-Hold für `PL_VOICE_MOTOR_VOCODER`, exakte `fftSize`-Ausrichtung) + Option B (kausale Früherkennung im unverfensterten `gInFIFO` über 256-Sample-Subblöcke mit `1,8×`-Flanken-Gate und Warmup-Schutz, Multi-Hop-Positionsverfolgung, True-Time-Phasenreset `gLastPhase[k]` + Linearphasen-Fallback `-2π·k·transPos/N` auf leisen Bins, lückenlose lineare Magnituden-Interpolation im `Phase-Lock`-Transientenpfad). **0 neue Parameter**, **0 ms Zusatzlatenz**, `Phase-Lock = Aus` (`ab_null`) und alle Baselines unter `tests/baseline/` unverändert; `vocoder_transients` (`VT1–VT6`), `multires` (`MR3` HF-Messkorrektur `1,5 kHz`), `make test` (`112/112` `NN=1`/`NN=0`), `make test-dpf` (`3/3`) und Live-Hörtest grün.

### M10 — Harmonizer, Humanizing & Multi-Out (Ideen-Backlog)

#### WP-81 — Diatonischer Harmonizer & MIDI-Akkorderkennung ✅️
`Bezug:` F3, Poly-Engine · `Abhängig:` WP-48, WP-41 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Automatische, musikalisch passende Harmoniestimmen rund um die gesungene Melodie — sowohl frei in einer gewählten Tonart (ohne MIDI) als auch gesteuert durch live erkannte MIDI-Akkorde.
- **Skalen-/Tonart-Modus (ohne MIDI):** Grundton + Tonleiter (z. B. Dur, Moll, Modi) einstellbar; PitchLab berechnet rund um die erkannte Eingangstonhöhe (`f0`) automatisch diatonische Zieltonhöhen für aktive Stimmen.
- **Voicing-Presets (Liste noch offen/erweiterbar):** z. B. nur Terz (drüber/drunter), nur Quinte, Dreiklang, enge/weite Lage, Cluster, Oktav-Bass (eine Oktave tiefer) usw.
- **Feste Stimmen-Rollen-Indizes:** Je nach Harmonie-Dichte werden musikalische Rollen konsistent festen Stimmen-Indizes zugeordnet (z. B. Bass immer Stimme 0, Terz immer Stimme 2 usw.) — ermöglicht stabiles Voice-Leading, Panorama-Verteilung und später konsistente Multi-Out-Zuordnung (`WP-83`).
- **MIDI-Akkorderkennung:** Per MIDI eingespielte Akkorde werden über ein kurzes Sammelfenster (~15–30 ms gegen leicht versetzte Tastenanschläge) live erkannt (z. B. `Cm`, `E7b5`, Umkehrungen) und dienen als dynamisches Harmonie-Gerüst für die Stimmenberechnung statt starrer 1:1-Notenbindung.
- **Klärungsbedarf vor der Planung:** Zusammenspiel mit bestehendem `MIDI Poly`-Direktspiel (als zusätzlicher Modus in `Pitch Mode`), Stimmführungsregeln (Voice-Leading bei Akkordwechseln), UI-Anzeige des erkannten Akkords.
- **Stand (WP-81a):** Skalen-Modus `Scale` (12 Skalen, 10 Voicings, feste Rollen-Slots, 30-Cent-Hysterese, `Follow Vibrato`/`Quantized`) inklusive Harmony-Deck-Tab, Quick-Bar-Dropdown und Piano-Roll-Skalenhighlight umgesetzt.
- **Stand (WP-81b):** Live-MIDI-Akkorderkennung (`pl_chord_detect`, 20-ms-Sammelfenster, 24 Qualitäten inkl. `Cm`, `E7b5`, `m7b5`, `dim7`, `sus`, `add9`, `9`, Slash-Akkorde), `Pitch Mode = MIDI Chord` (Index 5), `Chord Hold` (gesamt 40 Parameter), akkordbewusstes Voicing mit Bass-Slot, Live-Akkordanzeige in Deck, Karte 3 und Piano-Roll sowie DPF1–DPF9 (inkl. klickfreiem `E7b5 → Am`).
- **Stand (WP-81c–e):** Chor-Register (`Bass G1–D3` bis `Soprano C4–F6`), Ensemble-Presets inkl. `Big Choir (8v)` und 8-Slot-`Custom Choir`, mittig verankertes Bass-Panning + symmetrisches Oberstimmen-Panning, `Avoid Lead`, stufenloses `Pitch Snap (0..100 %)`, Hochpass-`Pitch Pull (0..4 s)`, automatisierbares `Choir Motion (0..100 %)`, Zero-Spike-Legato-Glide auf Zielnoten, konsonante Stufendreiklänge im `Scale`-Modus sowie internes Faktorfenster `-3..+4` Oktaven (51 Host-Parameter, `H1–H18` & `DPF1–DPF10b` grün).
- **Nachpflege (WP-81f ✅️):** `Chord Hold` bleibt über DAW-Latenzwechsel (`deactivate`/`activate`/`prepare`) erhalten (Live-Tasten und All-Notes-Off/Moduswechsel löschen weiterhin); die `NN-k64`-Formantkurve zeichnet alle 64 Koeffizienten und ist bei `Classic LPC` abgeschaltet. `C5`/`DPF11` grün, `tests/baseline/` unverändert.
- **Politur (WP-81g ✅️):** Host-Metadaten auf `Nicolas Göddel` / `AGPL-3.0-or-later` / `https://goeddel.net/plugins/pitchlab` (DPF + JUCE, `PitchLab.ttl` ohne `Zoo`); Fenstergröße, Stage-Tab, Deck-Tab und Deck-Collapse liegen als fünf zusätzliche hostlesbare DPF-States (`uiWidth`..`uiDeckCollapsed`, geklemmt) und werden beim Öffnen wiederhergestellt; `Src-k64`/`NN-k64` blenden in Stille und bei unvoicedem Material weich aus statt als eingefrorene Vokalform zu schweben. `DPF12` grün. *(Späterer Feinschliff ⬜: `Src-k64`/`NN-k64` zusätzlich auch dann ausblenden, wenn zwar ein stimmhaftes Signal anliegt, im Pool aber 0 aktive Stimmen laufen, z. B. `MIDI Poly`/`MIDI Chord` ohne Akkord.)*

#### WP-82 — Voice-Humanizing (Mikro-Timing, Mikro-Detune & Stimmen-Charakter) ✅️
`Bezug:` Poly-Engine, Mix · `Abhängig:` WP-48 · `Risiko:` niedrig · `Live:` mittel
**Ziel:** Mehrstimmige Harmonien klingen organischer und chorischer statt phasenstarr, durch feine zeitliche, tonhöhen- und artikulationsseitige Abweichungen je Stimme — kalibriert an realen Gesangsaufnahmen (`datasets/`).
- **Mikro-Timing-Versatz pro Stimme:** Vorallokierte Mono-Delay-Line je Stimme (`0–30 ms`, 0 ms Zusatzlatenz auf Dry/Main), deterministisch über die Stimmen verteilt mit leichtem Onset-Jitter und klickfreiem Dual-Tap-Crossfade bei Notenwechsel.
- **Organisches Mikro-Detune & 1/f-Drift:** Statischer Onset-Intonationsversatz + langsamer, stimmunabhängiger 1/f-artiger Stimm-Drift (`0–30 ct`, kalibriert an gemessenen ~4–14 ct RMS in `E4 Grace` / `Bah Staccato` / `Vowel A/E/O`).
- **Onset-Scoop & Voice Dynamics:** Natürliches Anschleifen von unten (`-15..-55 ct`, 45–95 ms Einschwingzeit mit winzigem Überschwinger) auf Noten-/Akkord-Onsets plus dezente Pegelvariation pro Stimme (`±1,5 dB`).
- **UI:** Eigener 7. Deck-Tab `Humanize` mit Master-Regler (`Default 0 %` → bit-identischer Bypass), vier Detail-Reglern, Quick-Presets (`Off / Tight Studio / Warm Choir / Gospel Loose`) und Live-Anzeige (`Δms` / `Δct`) pro Stimme.
- **Stand (WP-82 ✅️):** Reines C11-Modul `src/dsp/pl_humanize.c` (8 Stimmen, 35-ms-Delay-Lines, deterministischer PRNG, 25-ms-Dual-Tap-Crossfade, statisches Onset-Detune + zweistufiger 1/f-Drift, 2nd-Order-Scoop mit Überschwinger, ±1,5-dB-Stimm-Dynamik); fünf neue Parameter `humanizeAmount/TimingMs/DetuneCents/Scoop/Dynamics` ausschließlich am Ende (`51 → 56`, Default `0 %` = bit-identischer Bypass, Audio-Goldens unverändert); Verdrahtung in `PL_PolyEngine`/`PL_PolySwap`/`PL_Instance` inklusive `voiceHumCents[8]`/`voiceHumDelayMs[8]`-Telemetrie; DPF-Deck-Tab `Humanize` (7 Tabs, `uiDeckTab` 0..6) mit Presets und Live-Streifen; JUCE-Editor bindet alle fünf Parameter (`ui_param_coverage` 56/56). `HM1–HM5`, `DPF13` und der Pflicht-`ctest`-Block grün.

#### WP-83 — Multi-Out pro Stimme (Separate Voice Outputs) ⬜
`Bezug:` DPF/Host-Adapter, Poly-Engine · `Abhängig:` WP-70 · `Risiko:` mittel · `Live:` mittel · *(Priorität: später)*
**Ziel:** Jede aktive Harmoniestimme lässt sich als eigener Audio-Ausgang in der DAW abgreifen, um Stimmen individuell zu mischen, zu pannen oder mit Effekten zu versehen.
- **Routing:** Main-Stereo-Summe bleibt erhalten; zusätzlich bis zu `N` Einzelausgänge (Mono oder Stereo je Stimme) für die Stimmen `1..N`, optional mit „Remove from Main“-Option pro Stimme oder global.
- **Format- & Host-Unterschiede vor der Planung klären:**
  - **CLAP:** Main-Bus plus optionale/konfigurierbare Aux-Voice-Busse (`audio-ports` / `audio-ports-config`).
  - **VST3:** Main-Output-Bus plus einzeln aktivierbare Aux-Busse (`kAux`).
  - **LV2:** Statische Port-Liste in `.ttl` → entweder feste Anzahl optionaler Ports (`lv2:connectionOptional`) oder separate Multi-Out-Plugin-Variante (Prüfung gegen Carla/WebRig).
  - **DPF-Unterstützung:** Prüfen, wie DPF Aux-/Multi-Bus-Ausgänge für CLAP, VST3 und LV2 abbildet und wie sich unverbundene Ausgänge ohne CPU-Mehrkosten verhalten.

#### WP-84 — Sidechain-Anchored MIDI Chords (Input 2 + Offset + MIDI relativ zu Root Note) ⬜
`Bezug:` F3, Factor-Resolver, Poly-Engine · `Abhängig:` WP-41, WP-46 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Gleichzeitige Nutzung von `Input 2` (Sidechain-Instrument, z. B. Bass) und `MIDI Poly` (Akkord-Voicings relativ zur `Root Note`) für Gesang auf `Input 1`.
- **Praxisbeispiel:** Bass auf `Input 2` spielt `E1` + Sidechain-Offset `+24 st` ⇒ Anker `E3`; per MIDI kommt ein `C3`-Dur-Akkord (`C3/E3/G3`) bei `Root Note = C3` (Intervalle `0, +4, +7 st`) ⇒ Zielnoten für die Stimme auf `Input 1` sind `E3, G#3, B3` (`target = input2_midi + sidechain_offset + (midi_note - root_note) + pitch_offset`).
- **Integration in den Parametervertrag:** Passt sauber als 4. Option in `MIDI Tracking` (`pitchReference`: `Sidechain Root`) plus separatem `Sidechain Offset`-Parameter (Halbtöne), wobei Detektor 2 (`det2`) zusätzlich in diesem MIDI-Modus aktiviert wird (`pl_router`).
- **Klärungsbedarf vor der Planung:** Verhalten bei stummem `Input 2` (letzten Anker halten vs. Fallback auf `Root Note`), Zusammenspiel von globalem `Pitch Offset` und `Sidechain Offset`.

#### WP-85 — Multi-Res FFT & Phase Vocoder: 4–8-Stimmen-Dropouts, Hop-Burst & Real-FFT ✅️
`Bezug:` Multi-Res FFT, Phase Vocoder, Poly-Engine, Echtzeit-Last · `Abhängig:` Paket F · `Risiko:` mittel · `Live:` hoch
**Ziel:** Sowohl `Multi-Res FFT` (4096 / OS 4x) als auch `Phase Vocoder` (FFT 2048/4096, `Formant Preserve`, 8 Stimmen) laufen bei kleinem PipeWire-Quantum (128 Samples = 2,67 ms) ohne Dropouts.
- **Step-0-Messung (2026-12-03, Release `-O3`, 48 kHz, Quantum 128 = `2667 µs` Budget):**
  - `Multi-Res 8v FFT=4096 OS=4x Formant=Off`: Mittel `17,2 %` (`460 µs`), **Peak `114,0 %` (`3040 µs`, Xrun!)** — Faktor **6,6×** Spitze/Mittel.
  - `Multi-Res 8v FFT=4096 OS=4x Formant=Pres`: Mittel `24,3 %` (`649 µs`), **Peak `108,7 %` (`2898 µs`, 3 Xruns!)**.
  - `Vocoder 8v FFT=2048 OS=4x Formant=Pres`: Mittel `13,8 %` (`367 µs`), p50 `1,6 %` (`44 µs`), **Peak `66,0 %` (`1759 µs`)** — Faktor **4,8×**.
  - `Vocoder 8v FFT=4096 OS=4x Formant=Pres`: Mittel `13,5 %` (`359 µs`), p50 `1,6 %` (`44 µs`), **Peak `107,0 %` (`2853 µs`, 11 Xruns!)** — Faktor **7,9×**.
- **Umsetzungsplan (`docs/PLAN_PACKAGE_WP85_HOP_STAGGER_AND_RFFT.md`):**
  1. **Bit-reversed Hop-Staggering** (`slotOrder = {0,4,2,6,1,5,3,7}`) in `sparta_pitch_shift` + `pl_multires` + `pl_voice_pool` (exakt 0 Samples Latenzänderung, Stimme 0 bleibt `offset=0` → `ab_null` bit-identisch, Peak-Blocklast ÷ 4..7).
  2. **Real-FFT (`pl_rfft`) im Formant-Cepstrum (`pl_formant.c`)** statt komplexer FFT auf reellem Log-Spektrum (halbiert Cepstrum-FFT-Kosten bei `Formant = Preserve/Flatten`).
  3. **Peak-Hold-Attack in der Header-DSP-Anzeige** (`PitchLabDpfPlugin.cpp`), damit Einzelblock-Spitzen nicht länger hinter einem trägen 50-ms-Mittelwert verschwinden.
- **Ergebnis (2026-12-03, Release `-O3`, 48 kHz, Quantum 128, `tmp/bench_wp85_blocks`, 512 Blöcke):**
  - `Multi-Res 8v FFT=4096 OS=4x Formant=Off`: Peak `105,2 %` → **`24,5–28,6 %`** (`0/512` über 100 %, vorher `2/512`).
  - `Multi-Res 8v FFT=4096 OS=4x Formant=Pres`: Peak `108,2 %` → **`32,3–34,9 %`** (`0/512`, vorher `8/512`).
  - `Vocoder 8v FFT=2048 OS=4x Formant=Pres`: Peak `80,7 %` → **p95 `~25 %`, MAX `26–35 %`** (`0/512`, p99 `~26 %`; MAX-Streuung ist Host-Jitter, kein DSP-Peak).
  - `Vocoder 8v FFT=4096 OS=4x Formant=Pres`: Peak `117,1 %` (`56/512`) → **MAX `28,6–34,0 %`, `0/512`**.
  - **WP-85b (2026-12-03, `docs/PLAN_PACKAGE_WP85B_RFFT_AND_STAGGER_FIX.md`) — `/16 → /8`-Fix und reelle FFT im Vocoder:**
    - **Stagger:** `pl_voice_pool.c` teilt den Hop-Offset jetzt durch 8 statt 16 (dasselbe 8er-Raster wie `pl_multires.c`). Damit belegen die 8 Stimmen den ganzen Hop `[0 .. 7/8]`, Voice 1 (Bit-Reversal-Slot 4) landet von selbst auf `step/2` — der Sonderfall `v == 1 && step >= 1024` ist entfernt, `unified_mode` TRANS bleibt grün. Latenz unverändert `fftFrameSize`.
    - **Reelle FFT:** `sparta_pitch_shift.c` rechnet mit `pl_rfft` (halber `float`-Zeitpuffer, `N/2+1` komplexes Spektrum, exakt `2x` auf DC/Nyquist vor der Rücktransformation, `0,5x` im OLA). Die lineare Identität zur alten einseitigen komplexen IFFT wurde separat mit `3,7e-9` nachgewiesen.
    - **A/B-Null:** zweiteiliges Gate `rms(A-B) ≤ 5e-5` und `max|A-B| ≤ 5e-4` (1e-9-Kontrollprobe: der Phasen-/Bin-Algorithmus ist ULP-empfindlich, die Restdifferenz stammt nicht aus der FFT-Skalierung). `tests/baseline/params_golden.txt` unverändert; `offline_render`/`instance_render` neu erzeugt (Mono ≤ 0,002 dB RMS, `poly_midi` −0,44 dB RMS / +0,72 dB Peak durch die geänderte Stimmenphase).
    - **Messung 8v / 48 kHz / Quantum 128 (`tmp/bench_wp85_exact`, Mittel / p95 / MAX in µs, vorher → nachher):**
      Vocoder 2048 OS=8x NN+BB `23,5 %` (26,0 %), p95 `576` (1251), MAX `1044` (1532);
      Multi-Res 2048 OS=8x NN+BB `46,1 %` (48,6 %), p95 `1214` (1286), MAX `1780` (1810);
      Multi-Res 4096 OS=4x `30,4 %` (31,1 %), p95 `798` (825), MAX `1083` (1113).
      Alle 12 Szenarien `0/256` Blöcke über 100 %.
  - `ab_null` bit-identisch; `tests/baseline/params_golden.txt` unverändert; `offline_render`/`instance_render` nur in `poly_midi`/`mix_drywet` neu erzeugt (Mono bit-identisch, Szenario-RMS-Delta `≤ 0,05 dB`, Peak-Delta `≤ 0,15 dB`).

#### WP-86 — High-Pitch- & Pfeif-Erkennung bis 4 kHz ✅️
`Bezug:` `pl_pitch_detect`, `PL_PARAM_PITCH_MAX_HZ` · `Abhängig:` WP-62 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Saubere, oktavstabile Tonhöhenerkennung auch beim Pfeifen und für sehr hohe Instrumente (bis ~3,6–4,0 kHz), ohne die bestehenden Gesangs-/Bass-Pfade (≤ 1200 Hz) zu verändern.
- **Gemeldeter Befund (2026-12-02):** Trotz `Pitch Max = 2000 Hz` bricht die Erkennung beim Pfeifen ab ~1320 Hz abrupt eine Oktave (teils zwei Oktaven) nach unten weg (`~660 Hz` / `~330 Hz`). Ursache: `PL_F_MAX_HZ = 1200 Hz` ist in `pl_pitch_detect.c` fest verdrahtet (`tauMin = 10` Samples @ 12 kHz, harter Verwurf oberhalb `1320 Hz`), `Pitch Max` endet bei `2000 Hz`, und bei 12 kHz interner Rate bleiben oberhalb 2 kHz zu wenige Samples pro Periode.
- **Referenz-Aufnahmen vorhanden:** `datasets/Nicolas Whistle.wav` (~516–3609 Hz), `datasets/Nicolas Whistle Glide.wav` (~375–3188 Hz), `datasets/Nicolas Whistle Fast Riff.wav` (~328–2438 Hz).
- **Geplanter Ansatz (erst messen, dann ändern):** `Pitch Max` auf `500..4000 Hz` erweitern (Default bleibt `1200 Hz`, alle Alt-Tests bit-identisch), harte 1200-Hz-Kappung in `pl_pitch_detect.c` auflösen und für hohe `Pitch Max` (> 1200 Hz) einen kurzen Hochton-Suchpfad mit höherer interner Abtastrate (24 oder 48 kHz) gegen die drei Pfeif-WAVs verifizieren.
- **Umgesetzt (`feat/package-wp86-high-pitch-whistle`, 2026-12-03) ✅️:** `Pitch Max` `500..4000 Hz` (Default `1200`, Default-Pfad bit-identisch); hochabgetasteter Pfeif-Pfad (~44,1–48 kHz, 120-Hz-HP, YIN + Neben-Energie-Invariante) nur bei `> 1200 Hz`; DPF-`Pitch & Piano` bis `C8`; Test `high_pitch` (HP1–HP6, 276 Checks). Live-Nachbesserung bei `pitchMaxHz=2638`: C6→C5-Fix (`subRatio<0,06 && cH>=0,88`) und G2→C6-Schutz (strengere Pfeif-Reinheit, Leise-Tail-Schutz, 2-Frame-`highPending`). Real-WAV (`pitchMaxHz=4000`, GT auf 120-Hz-HP, `>1200`): `Whistle` `95,8 %` roh / `f0Fast 95,3 %`, `Glide` `93,4 %` / `93,8 %`, `Fast Riff` `63,0 %` / `77,3 %`; Oktavfehler `>1200` `2,2 / 3,5 / 8,6 %`; alle 7 Vokal-/Bass-WAVs `0` Fehlsprünge. `Fast Riff` erreicht die Prototyp-Quote (`95,4 %` auf dem ungeglätteten Kandidaten) auf der bewusst geglätteten Noten-`f0` nicht; Details in `STATUS.md`.

#### WP-87 — MPE- & CLAP-Note-Expression-Unterstützung (In & Out inkl. aller Harmoniestimmen) ✅️
`Bezug:` `pl_midi`, Poly-Engine, Harmonizer, DPF-CLAP-Brücke · `Abhängig:` WP-46, WP-81 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Vollständige MIDI Polyphonic Expression (MPE) und native CLAP Note Expressions sowohl am Eingang als auch am Ausgang, um fließende Pitch-Bewegungen ohne enge Standard-Pitch-Bend-Grenzen zu steuern, alle 16 generierten Harmoniestimmen direkt an externe Synthesizer/DAWs auszugeben und aufgenommene MIDI-/MPE-/CLAP-Spuren im Round-Trip wieder in PitchLab einzuspeisen.
- **Teil A (`WP-87a ✅️`, 2026-12-26, `9a119da..98e7abc`):** Multi-Voice MIDI-Out (`Pitch Detect` bit-identisch / `Voices (MIDI)` 16 Stimmen Ch 1 / `Voices (MPE)` Lower Zone Ch 2–16 mit 15/16-UI-Warnung), einheitliches Option-A-Legato über alle Modi (Retrigger nur bei Stille-Release, `onset` oder Bend-Rail), kontinuierliche Per-Voice-Channel-Pressure (`3 ms / 30 ms` Block-RMS), detektor-kompensiertes `PL_MidiDelay` (`max(0, L_audio − D_det)`) + `0 ms` MPE-Start sowie native `CLAP_NOTE_DIALECT_CLAP`-Ausgangsbrücke (`hosts/dpf/DpfClapNoteExprBridge.cpp`, **0 Edits an `third_party/`**) für alle **16 Stimmen** ohne Clipping. `103 → 105` Host-Parameter (`midiOutMode`, `mpeOutBendRange`), `mpe_out` (`MO1–MO10c`), `DPF22`/`DPF23`, `115/115` Core-Tests grün; Live-Aufnahme in Bitwig bestätigt.
- **Teil B (`WP-87b ✅️`, 2026-12-28, `e0bca28`, `344cf44`):** Kanal-gebundener MPE-Eingang (`mpeInMode`: `Auto` / `MPE ±48 st` / `Off`, RPN/MCM-Handshake, Per-Voice-Pitch-Bend & Pressure) und nativer `CLAP_NOTE_DIALECT_CLAP`-Eingang (`note_id`-Stimmenzuordnung inkl. Wildcard-`note_id == -1`-Release, `TUNING`/`PRESSURE`/`BRIGHTNESS`), Max-Voices-Overflow-Warnung (`+N!` in Signal-Chain & Deck), vergrößerte Eingangs-Event-Puffer (`512` Core / `1024` Bridge/Staging, keine Panik bei reinen Expression-Drops), Same-Sample-`NOTE_OFF`-vor-`NOTE_ON`-Schutz + `startOrder`-Refresh bei Reattach sowie sofortige Formanterhaltung ab Kaltstart auf frischen Slots (bei unverändertem 200-ms-Live-Switch). `105 → 106` Host-Parameter (`mpeInMode`), `mpe_in` (`MI1–MI15`), `DPF24a–f`, `116/116` Core-Tests grün; vollständiger 5-Schritte-Bitwig-Round-Trip im Live-Test bestätigt.

#### WP-88 — SIMD-Performance: Mathe, Real-FFT, LPC/NN/WSOLA ✅️
`Bezug:` Performance §6, `pl_fft`, `sparta_pitch_shift`, `pl_formant` · `Abhängig:` WP-85 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Deutlich mehr CPU-Reserve für 8-Stimmen-Chöre (`Vocoder 4096 / 8x` und `Multi-Res 8v / 8x` + Formant-/Beatbox-NN) durch eigenen, portablen C11-SIMD-Code (SSE2 + Laufzeit-AVX2/FMA-Dispatch, kein `-march=native`, kein `-ffast-math`, eigene AGPL-Lizenz).
- **Step-0-Profil (`N=4096`, pro Hop):** Ohne Cepstrum entfallen ~52 % auf `pl_rfft` und ~41 % auf `atan2f`/`cosf`/`sinf`; mit Cepstrum-Formant entfallen ~44 % auf `pl_formant_estimate` (`logf`/`expf` + 2× `pl_rfft`), ~29 % auf Vocoder-`pl_rfft` und ~23 % auf `atan2f`/`cosf`/`sinf`.
- **Teil A (`WP-88a`, `docs/PLAN_PACKAGE_WP88A_SIMD_MATH.md`) ✅️:** Eigenes C11-SIMD-Mathemodul (`pl_simd_math.{h,c}`) für `cart_to_polar` (`sqrtf`+`atan2f`), `polar_to_cart` (`cosf`+`sinf`) sowie `logf`/`expf` im Cepstrum. Laufzeit-Dispatch AVX2+FMA → SSE2 → Skalar, ohne `-march=native`/`-ffast-math`. Verdrahtet in Analyse/Synthese des Vocoders (vorallokierte Arbeitspuffer, 0 Allokationen im Audio-Pfad) und in `pl_formant_estimate`. Gemessen (N=2048, µs/Hop): Analyse 13,65 → 4,67, Synthese 7,76 → 1,61, Cepstrum 36,94 (Step-0) → 28,8, Summe ohne Formant 47,8 → 32,2 / mit Formant 76,7 → 60,9. 8-Stimmen-Bench (2048/8x): Vocoder 514 → 342–351 µs (Form=Off), 656 → 473–480 µs (Pres/Cls), 689 → 485–491 µs (Pres/NN), 694 → 530–532 µs (NN/BB); 4096/8x 750 → 614–630 µs.
- **Teil B (`WP-88b`, `docs/PLAN_PACKAGE_WP88B_SIMD_RFFT.md`) ✅️:** Eigene C11-SIMD-Stockham-Radix-4/2-Real-FFT (`pl_fft_simd.{h,c}`) hinter `pl_rfft_*` für alle Zweierpotenzen `64..16384` (Split-Complex/SoA, Twiddles und 32-Byte-Puffer nur in `create()`), Laufzeit-Dispatch AVX2+FMA → SSE2 → Skalar, KissFFT-Fallback für Nicht-Zweierpotenzen/Nicht-x86, ohne `-march=native`/`-ffast-math`. Neuer Test `fft_simd_test` (FS1–FS4). Gemessen (`tmp/prof_vocoder_stages`, µs/Hop, 3 Läufe): N=1024 vorwärts `6,00–6,33 → 1,31–1,32`, rückwärts `5,99–6,26 → 1,34–1,38`; N=2048 `10,83–11,09 → 2,53–2,59` / `10,79–11,76 → 2,62–2,72`; N=4096 `27,82–28,25 → 5,32–5,68` / `27,89–28,05 → 5,42–5,86` (ca. 4,1–5,3×). 8-Stimmen-Bench `bench_wp85_exact` (mean): Vocoder 2048/8x Form=Off 415 → 342–351 → 250–259 µs, Pres/Cls 567 → 473–480 → 313–347, Pres/NN 558 → 485–491 → 318–325, Pres/NN+BB 578 → 530–532 → 342–346; Vocoder 4096/8x 638 → 614–630 → 341–350; Multi-Res 2048/8x Pres/NN 1184 → 1080–1108 → 819–839; Multi-Res 4096/4x 808 → 781–783 → 604–622. Goldens `offline_render`/`instance_render` neu (Gesamt-RMS/Peak ≤ 2e-6 dB, Worst-Block 0,066/0,033 dB bei ca. -84/-80 dBFS), `router`/`factor_source`-Prüfsummen mit WP-88b-Kommentar.
- **Teil C (`WP-88c`, `docs/PLAN_WP88C_SIMD_LPC_NN_WSOLA.md`) ✅️:** Vier weitere C11-SIMD-Primitive in `pl_simd_math.{h,c}` — `pl_simd_dense_f32` (Formant-NN, vektorisierter tanh), `pl_simd_dot_f64`, `pl_simd_autocorr_f64` (LPC, vollständig `double`) und `pl_simd_dot_f32` (WSOLA) — verdrahtet in `pl_formant_nn.c`, `pl_lpc.c` (gespiegelte Doppelringe, maskierungsfreie Dots) und `pl_wsola.c` (linearisierte Stage 1, Glide-Fast-Path). Laufzeit-Dispatch AVX2+FMA → SSE2 → Skalar, ohne `-march=native`/`-ffast-math`. Gemessen (`tmp/prof_wp88c`, Release, 8 Stimmen, Quantum 128 = 2667 µs, zwei Läufe, zweiter Lauf): `pl_lpc_shared_process` `92,5 → 13,3 µs` (7,0×), `pl_lpc_analyze` `40,8 → 12,8 µs` (3,2×), `pl_lpc_synthesize` Classic `51,1 → 18,1 µs` (2,8×), NN `191,0 → 41,9 µs` (4,6×), `pl_formant_nn_predict` `118,3 → 9,4 µs` (12,6×), WSOLA stehend `123,3 → 33,6 µs` (3,7×), gleitend `127,0 → 55,2 µs` (2,3×). 8-Stimmen: Multi-Res 4096/4x Pres/NN `641 → 356 µs`, Pres/NN+BB `641 → 383 µs`; 4096/8x Pres/NN `865 → 637 µs`, NN+BB `918 → 647 µs`; WSOLA Pres/NN `516 → 151 µs`, NN+BB `509 → 154 µs`; PSOLA Pres/NN `429 → 178 µs`. Tests SM6–SM9 über alle drei ISAs, 17/17 Kern-Tests, 6/6 ASan/UBSan, DPF-Release + `dpf_adapter`/`dpf_viz`, ASan-`dpf_adapter` **PASS**; `git diff -- tests/baseline/` leer.

#### WP-90 — Phase-Vocoder-Formant beim Tiefpitchen (Rauschboden & Teilton-Schärfe) ✅️
`Bezug:` §6 Rauschboden-Boost & Harmonischen-Maske, `sparta_pitch_shift`, `pl_formant` · `Abhängig:` WP-60, WP-85b · `Risiko:` mittel · `Live:` hoch
**Ziel:** Beim Nach-unten-Pitchen im Phase Vocoder mit `Formant = Preserve` klingen tiefere Stimmen sauber, klar und voll statt kratzig, hohl oder rauschig — ohne die extreme +80/+123-dB-Rauschboden-Verstärkung und ohne numerische Bistabilität (0,19-Ausgangssprung auf `1e-9`-Eingangsstörung).
- **Ausgangsbefund (WP-85b & §6):** Die Formant-Maske hob Rausch-Bins und Lücken zwischen den Teiltönen um bis zu `10000×` (+80 dB) bzw. `~1,5e6×` (+123 dB inkl. `ref`) an; das verstärkte Rauschen verschmierte die Teilton-Schärfe und stahl der Energieregelung (`anaEnergy`) den Pegel für die echten Harmonischen.
- **Umgesetzt (2026-12-03, `feat/package-wp90-vocoder-formant-cleanup`):** (A) vorallokiertes Synthese-Regal `gFormantSynEnv` füllt beim Tieftransponieren den Bereich unter dem tiefsten echten Teilton bis höchstens −14 dB unter die Formantspitze (mit 80-Hz-Rolloff); (B) pegeltreuer, dimensionsloser Gewinn `g = ref/e` mit `MAX_BOOST = 500` (+54 dB), `QUIET_BOOST = 4` (+12 dB) und weicher Rauschboden-Blende bei −80 dB — kein `ref`-mitmultiplizierter Riesen-Boost mehr; (C) weiche harmonische Maske (`HARM_KNEE = 0,25`, −12 dB) blendet die Anhebung in den Teilton-Lücken aus und bei Faktor 1,0 exakt auf 1,0. `Formant = Ignore` bleibt bit-identisch (`P1`, `ab_null`).
- **Messung (echter Gesang, `Formant = Preserve`, −5/−7/−12 HT):** `Nicolas E4 Grace` `<250 Hz` **−29,7 → −11,9 dB** (−12 HT), Flatness **−21,41 → −25,78 dB**; `Nicolas Vowel A` Flatness **−9,93 → −11,84 dB**, `<250 Hz` −12,1 → −11,6 dB; `Nicolas Chest Voice` `<250 Hz` −14,9 → −14,1 dB, Flatness −3,61 → −3,85 dB. `1e-9`-Störung: max `7,0e-5` (vorher bis `1,2e-4`). Synthetisch: `P2 −12 HT 28,9 ct` (125-ct-Ausnahme entfällt), `P4 M5 20,99 dB`, `P5 1,54e-5`, `P6 −8,04 dB`.

#### WP-90b — Pitch-adaptiver Cepstrum-Lifter & O(N)-Max-Filter für hohe Stimmen ✅️
`Bezug:` `pl_formant`, `sparta_pitch_shift`, `pl_poly_engine`, `DpfVizStage` (`docs/PLAN_WP90B_ADAPTIVE_CEPSTRUM.md`) · `Abhängig:` WP-89, WP-90 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Bei höheren Stimmen (ab ca. D3 / ~140 Hz, z. B. C4, E4, G4, Kopfstimme) passt sich das Cepstrum-Glättungsfenster automatisch an den erkannten Grundton `f0` an (`lifter = min(5,33 ms, 0,75/f0)`, `peakWin = max(±70,3 Hz, ±0,55·f0)`), damit zwischen den weiter auseinanderliegenden Obertönen keine 30–44 dB tiefen Löcher in der Formant-Hüllkurve entstehen.
- **Automatik mit stillem Fallback (kein neuer Parameter):** Bei `f0 = 0` (stimmlos, Akkorde/Polyphonie, ohne Detektor) und tiefen Stimmen (`≤ ~127 Hz`) bleibt die feste Geometrie **100 % bit-identisch** aktiv; UI (`DpfVizStage`) bekommt denselben Grundton wie die DSP-Engine.
- **O(N)-Max-Filter:** Vorallokierter Monotonic-Deque ersetzt die naive `O(N·W)`-Schleife bit-identisch, sodass breitere Fenster bei hohen Stimmen ohne CPU-Aufschlag laufen.
- **Vorab-Messung (`tmp/proto_wp90b`):** Tal-Einbruch zwischen Obertönen sinkt auf echtem Gesang von `13,3–43,7 dB` auf `1,4–4,2 dB` (synthetisch C4–A5 von `30,9–99,1 dB` auf `0,00 dB`).
- **Gate:** `P7` (Glättung C4–A5 `< 3 dB`, Fallback-Bit-Identität, Deque-Bit-Identität, G4-End-to-End unter RT-Guard), `dpf_viz` V3/V3b, ASan/UBSan grün, `tests/baseline/` unverändert.
- **Umgesetzt (2026-12-03, `feat/package-wp90b-adaptive-cepstrum`):** `pl_formant_set_f0()`/`pl_formant_get_f0()` mit adaptiver Geometrie und O(1)-Schnellpfad, vorallokierter O(N)-Deque-Max-Filter, `sparta_pitchShift_setDetectedF0()` plus Reset, Verdrahtung im Poly-Vocoder-Pfad und in `DpfVizStage`. Reale Stimmen (Scratch, N=4096): Tal-Einbruch `Chest 7,11→0,00`, `E4 32,65→3,62`, `Vowel A 36,02→2,49`, `G4 48,47→1,82`, `Head 45,54→6,67 dB`; `f0 = 0`/`Ignore` bit-identisch; `tests/baseline/` leer.

#### WP-91 — Scale-Glide-Schlenker-Fix & Pitch-Min/Max-UI-Markierungen ✅️
`Bezug:` `pl_harmony`, `DpfVizStage` · `Abhängig:` WP-81e, WP-86, WP-89 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Zwei kompakte Praxis-Verbesserungen ohne neue Host-Parameter:
- **Teil A — Harmonizer-Glide ohne Schlenker (`pl_harmony.{h,c}`):** Bei `Pitch Snap < 100 %` im `Scale`-Modus gleitet die gerastete Bezugsnote (`smoothLockedMidi`) mit derselben Zeitkonstante wie `smoothTargetMidi`, statt hart zu springen. Dadurch verschwindet das kurze Durchsacken („Schlenker“) an jeder Tonstufen-Grenze — sowohl bei langsamen Glides als auch über Tonsprünge hinweg. `Snap = 100 %` und `MIDI Chord` (mit ±1-HT-Schutz) bleiben stabil.
- **Teil B — Pitch-Min/Max-Markierungen (`DpfVizStage.cpp`):** Im `Pitch & Piano`-Tab (horizontal) und `Spectrum & Formant`-Tab (vertikal) werden die aktiven Erkennungsgrenzen `PL_PARAM_PITCH_MIN_HZ` und `PL_PARAM_PITCH_MAX_HZ` als dezente Linien plus leicht abgedunkelte Bereiche außerhalb des Erkennungsfensters eingezeichnet (0 % Audio-CPU).
- **Gate:** Neue Tests in `harmony` (monotoner Scale-Glide ohne Rückwärts-Schlenker bei `Snap 0 %` & `50 %`, Sprung-Test, `Snap 100 %` / `Chord` unverändert) und `dpf_viz` (Grenzpositionen aus `PL_PARAM_PITCH_MIN_HZ`/`MAX_HZ`), ASan/UBSan grün, `tests/baseline/` unverändert.
- **Umgesetzt (2026-12-03, `feat/package-wp91-harmony-glide-and-pitch-bounds-ui`):** `smoothLockedMidi` mit identischem 22-ms-Einpol-Filter wie `smoothTargetMidi`; Scale ohne `dev`-Klemme, MIDI Chord mit ±1-HT-Klemme, `Snap ≥ 99,5 %` bit-identisch. Direktwechsel gleiches Intervall **0,27–0,93 → 0,000 HT**; Glissando D3→E4 Snap 0/Glide 0 **0,98 → 0,538 HT** Gesamt bzw. **0,98 → 0,094 HT** pro Block, Snap 0/Glide 80 **0,97 → 0,105 / 0,014 HT**, Snap 50/Glide 0 **0,49 → 0,268 / 0,047 HT**, Snap 50/Glide 80 **0,48 → 0,017 / 0,004 HT**. `DpfVizStage` zeichnet `Pitch Min/Max` in beiden Tabs (0 % Audio-CPU, keine Maus-Items); headless `dpf_viz` V4 prüft Klemmen, Monotonie und Parameterfolge.

#### WP-92 — Wet-Bus Choir Tone (Shelf-EQ) & Glide-Fix / Polyphones Portamento ✅️
`Bezug:` `pl_mix`, `pl_voice_pool`, `pl_poly_engine`, `pl_params`, `PitchLabDpfUI` (`docs/PLAN_WP92_CHOIR_TONE_AND_POLY_PORTAMENTO.md`) · `Abhängig:` WP-24, WP-49, WP-71 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Zwei praxisnahe Chor-/Spielbarkeits-Verbesserungen in einem Paket (3 neue Parameter am Tabellenende):
- **Teil A — Choir Tone (Wet-Bus Shelf-EQ):** Zwei RBJ-Shelving-Biquads (`Choir Bass` Low-Shelf @ 150 Hz, `Choir Air` High-Shelf @ 3,5 kHz, je `−12..+12 dB`, Default `0,0 dB`) im `pl_mix` ausschließlich auf dem Wet-Bus (0 Samples Zusatzlatenz, Dry unberührt, exakter Bypass bei `0,0 dB`).
- **Teil B — Glide-Fix & Polyphones Portamento:** Behebt das sofortige Faktor-Snapping neuer Stimmen in `pl_voice_pool_note_on_vel()` (`MIDI_POLY`) und ergänzt Nearest-Note-Portamento (`Portamento`: `Off` [Default] / `Legato` [≤ 150 ms] / `Always`) für fließende Akkord-Slides (z. B. C-Dur → F-Dur: C bleibt, E→F, G→A) über alle Motoren.
- **Gate:** `mix` M8–M11, `poly_portamento` PP1–PP5, `params_contract` + `parameters_doc_up_to_date`, `dpf_adapter`/`dpf_viz`, ASan/UBSan grün; Audio-Goldens (`offline_render`/`instance_render`/`ab_null`) bit-identisch.
- **Umgesetzt (2026-12-04, `feat/package-wp92-choir-tone-and-poly-portamento`):** RBJ-Low-/High-Shelf im `pl_mix` (TDF-II, `double`-Zustand, 15-ms-dB-Glättung, exakter Bypass unter `1e-4 dB`), vollständig durch `pl_params`/`pl_instance`/`pl_poly_swap`/`pl_poly_engine` verdrahtet; Nearest-Note-Portamento im Voice-Pool (150-ms-Legato-Fenster, 40-ms-Akkordcluster, priming-sicherer `startFactor`, Mono-Takeover- und FREE-Audit) sowie WSOLA-Fresh-Snap-Fix, damit der Glide auch dort hörbar startet. `mix` M8/M9/M10/M11 (60 Hz `+5,84 dB`, 10 kHz `-5,95 dB`, 0 dB memcmp-gleich, 0 Samples Extra-Latenz, 0 RT-Verstöße), `poly_portamento` PP1–PP5 (Vocoder **und** WSOLA, Off bit-identisch, Always/Mono-Takeover), `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (59/59), `ab_null`, `offline_render`, `instance_render`, `dpf_adapter`, `dpf_viz` und `make` (JUCE) grün; Audio-Goldens unverändert. Vorbestehend und auf `main` reproduziert: `psync_mod`, `psola_shift`, `psola_mix`, `package_e` (unverändert offen).
- **Follow-up (2026-12-04):** Eine gemeinsame Basis-Glide (`glideCurMidi`/`glideCurFactor` in `PL_Voice`) läuft jetzt VOR Humanize/Vibrato: gebrochene MIDI-Lage pro 128-Sample-Frame, priming-sicher, `attackSnap` kann sie nicht mehr töten; der effektive Faktor wird pro Frame direkt an alle vier Motoren gesnappt (Humanize/Vibrato werden nicht mehr gedämpft, Glide nicht mehr gesnappt). `PL_RecentNote` speichert die tatsächliche Zwischenlage (nahtlos bei Loslassen mitten im Glide), `Always` läuft ohne Altersablauf auch nach 2,5-s-Pausen und Vocal-Onset; PSOLA erhält `factorFreshSnap` und einen aktualisierten Glide-Koeffizienten. `glideMs` reicht jetzt `0..3000 ms` (DPF-Regler kubisch, JUCE automatisch aus dem Deskriptor), die Piano-Roll zeigt den live gleitenden Faktor (`appliedFactor` nach dem Block). Neue Gates: `poly_portamento` PP6 (Humanize 100 %, kein Ein-Block-Snap), PP7 (2,5-s-Pause + `detVoiced`-Onset, Vocoder/WSOLA/PSOLA, Poly und Mono) und PP8 (Telemetrie bei ~0,7×glideMs mitten zwischen Start und Ziel).
- **Follow-up WP-92b (2026-12-04):** Das 22-ms-Minimum in `pl_harmony` ist entfernt: `Glide = 0 ms` snappt in `Scale` und `MIDI Chord` sofort (erster committeter Block, `|err| < 0,001 st`), und `Portamento` (`Off/Legato/Always`) gilt jetzt auch dort. `PL_HarmonyConfig.portamentoMode` wird aus `PL_PARAM_PORTAMENTO_MODE` gespeist; `PL_HarmonyState.snapAfterPause` setzt eine stimmlose Pause `> 150 ms` und snappt im `Legato`-Modus erst nach dem Commit der neuen Phrase-Ziele (`Always` gleitet weiter, `Off` immer Snap). Neue Gate `H21a–H21e` in `harmony_test` (Zero-Glide, Off ignoriert Glide 500, Legato kontinuierlich vs. 267-ms-Pause, Always nach 500-ms-Pause, End-to-End über `pl_instance` inkl. `uiVoiceFactor` für Scale und MIDI Chord); `harmony_test` linkt dafür `pl_instance`.

#### WP-93 — Pitch-Erkennung: Oktav-Stabilität & künstlerische Vocal-Fry-Immunität ✅️
`Bezug:` `pl_pitch_detect` (`docs/PLAN_WP93_PITCH_OCTAVE_STABILITY.md`) · `Abhängig:` WP-62, WP-86 · `Risiko:` mittel · `Live:` hoch
**Ziel:** Sporadische Oktav-/Duodezim-Sprünge auf Konsonanten, gehaltenen Vokalen (auch bei `Pitch Max > 1200 Hz`), leisen Ausklang-Tails und bei künstlerischem Vocal Fry (Periodenverdopplung auf einem gesungenen Ton) beseitigen — ohne neue Host-Parameter und ohne Änderung der Test-Schwellen.
- **Umsetzung (nach Ablation in `tmp/`, 2026-12-05, `feat/package-wp93-pitch-octave-stability`):**
  - **12-kHz-Analysetiefpass auf `PL_F_MAX_HZ` gekappt:** Der 12-kHz-Pfad erkennt nie oberhalb 1200 Hz; das Weiteröffnen auf 5 kHz ließ nur 2,6–5-kHz-Obertöne durch und verstärkte Halbsample-Rasterfehler. Bei `maxHz <= 1200` bit-identisch.
  - **Hochton-Übernahme nur bei echter Alias-Lage:** Ein bereits sicher getroffener 12-kHz-Vokal (Konfidenz 0,95…0,998) wird nicht mehr von einem höheren Hochton-Kandidaten verdrängt; echte Aliase (< 2,5 % Energie unter `0,72·f0H`) und der Pfeif-Ausklang bleiben erlaubt.
  - **Sauberes `2·tau0`-Tal ab 60 Hz:** H2-dominante Vokale (F1 auf 2·f0) springen auf `f0` statt auf `2·f0`; ab 60 Hz, damit E-Bass B0/E1/A1 (30,9/41,2/55 Hz) unangetastet bleibt.
  - **Kurze unvoiced-Lücken (1…6 Frames) sind kein Phrasenende:** Zustand, Median-Historie und Oktavschutz bleiben lebendig, kein Onset.
  - **Harmonische Vielfache statt nur einer Oktave:** Zwei-, Drei-, Vierfach-Sprünge werden 4 (Oktave) bzw. 5 Frames (Duodezim/Doppeloktave) gehalten; Legato-Plick bleibt ausgenommen.
  - **Vocal-Fry-Schutz:** Ein Sprung ~eine Oktave abwärts wird nur akzeptiert, wenn der tiefere Kandidat echten Grundton trägt (`H1/H2 >= 0,42`); Periodenverdopplung (`H1/H2 ~ 0,30`) bleibt auf der gesungenen Tonhöhe.
- **Verworfene Ablations-Tracks (dokumentiert):** `tau0/2`-Erweiterung über 100 Hz (viele neue Sprünge: LOW `jump0` 52 → 79), `win`/`winLong`-Neuverhandlung (mehr Aussetzer), `winUltra`-Verschärfung (nur Einzelfall-Gewinn, `Bah Staccato Legato` `out` 6 → 14), 5-Frame-Bestätigung für reine Oktaven (`package_d` D11b 220→440: 82,7 ms > 80 ms).
- **Gate (Release):** `ctest -L core` nur mit den vorbestehenden Altlasten (`psync_mod`, `psola_shift`, `psola_mix`, `package_e`); `bass_tracking` (BT3, BT9), `package_d` (D11b 77,3 ms), `detection`, `deep_pitch`, `high_pitch`, `offline_render`, `instance_render` grün; neuer `pitch_octave_stability` OS1–OS8 (13/13) grün; ASan/TSan ohne neue Fehler (gleiche Menge wie auf `main`).
- **Nachtrag WP-93b (`07fda7e`, 2026-12-05):** Subharmonik-Rettung unter `Pitch Min` (Track G: `110 Hz + Fry` bei `min = 61 Hz` bleibt stimmhaft auf `110 Hz`, echte `50-Hz`-Signale bleiben `unvoiced`), Erweiterung des Fry-Guards auf `25…120 Hz` und `−1/−2/−3` Oktaven mit `winLong`-Goertzel (Track H) sowie zustandslose Fry-Rettung `< 105 Hz` bei `H1/H2 < 0,35 && oddR < 0,72` (Track I2); Tracks I1/J nach Ablation verworfen. Tests erweitert auf OS6–OS8 (`pitch_octave_stability` 13/13 grün). Offene Randpunkte (`Pure Vocal Fry` häufiger oberton-stimmhaft, optionales Vocal-Fry-vs.-E-Bass-Profil) in `OPEN_TOPICS.md` überführt.

#### WP-94 — DPF Preset System (JSON Storage, Header Bar, Modal & Factory Presets) ✅️
`Bezug:` `hosts/dpf/DpfPresets`, `PitchLabDpfPlugin`, `PitchLabDpfUI`, `tests/dpf_presets_test.cpp` (`docs/PLAN_WP94_DPF_PRESETS.md`) · `Abhängig:` WP-89, WP-93b · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Presets im DPF-Adapter ohne JUCE: eine Kopfzeilen-Leiste mit `<`/`>`/`Save`/`+` und Änderungspunkt, ein zweispaltiges Preset-Fenster mit Info-Box und Aktionen sowie sechs einkompilierte Werk-Presets, die als JSON im XDG-Datenverzeichnis liegen.

- **Umgesetzt (2026-12-05, `feat/wp94-dpf-presets`):**
  - `DpfPresets.{hpp,cpp}`: lesbares JSON für alle 59 Deskriptor-Parameter plus `phaseLockMode`, `modifiedUtc`, `latencySamples`, `latencyMs` und `sampleRate`; `<charconv>`-Zahlen (locale-unabhängig), atomare `.tmp`-Schreibvorgänge, XDG-Pfad mit `HOME`-Fallback, case-insensitive Sortierung und `(N)`-Duplikate.
  - `PitchLabDpfPlugin`: achter hostlesbarer State `activePreset` (Index 7) mit eigenem Mutex, der nie im Audio-/Service-Pfad genommen wird.
  - `PitchLabDpfUI`: Preset-Leiste links von `SR`/`LATENCY`, Dirty-Vergleich über alle 59 Werte plus `phaseLockMode`, modales Erstellen/Umbenennen mit Live-Kollisionsprüfung, `Duplicate`/`Delete`/`OK`, 760-px-Layout ohne Überdeckung (Build-Tag/Untertitel ausgeblendet, `SWAP 15 ms` bei Platzmangel ausgelassen).
  - Sechs Werk-Presets: `Init`, `Simple Mono Pitcher`, `Sidechain E-Bass +24st`, `MIDI Poly Synth`, `MIDI Chord Big Choir`, `Scale SATB & Beatbox`; bestehende Dateien werden nicht überschrieben, fehlende beim Start neu angelegt.
- **Gate:** `make dpf`, `make test-dpf` (`dpf_adapter` DPF1–DPF13 inkl. State-Count 8), `dpf_presets` P1–P6 und `dpf_viz` **3/3** unter ASan/UBSan, Core-Regression ohne JUCE (`params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `offline_render`, `instance_render`) **5/5**; Screenshots `tmp/wp94_ui/01…05` visuell geprüft; `src/`, `third_party/`, `datasets/` und `tests/baseline/*` unverändert.

#### WP-95 — Detection Profiles (`Vocal`/`Bass`), Level Gate & Detection Quick-Presets ✅️
`Bezug:` `pl_pitch_detect`, `pl_params`, `pl_instance`, `PitchLabDpfUI` (`docs/PLAN_WP95_BASS_DETECTION_PROFILES.md`) · `Abhängig:` WP-93b, WP-94 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Bass-Oktavsprünge (Anschlag-Suboktaven, falscher Attack-Sprung durch Zeitversatz und Abdämpf-Flageoletts) ohne Latenzverlust beseitigen, ohne den Vocal-Fry-/Whistle-Pfad zu beeinträchtigen.

- **Umgesetzt (2026-12-07, `feat/package-wp95-bass-detection-profiles`):**
  - Quelltreue Goertzel-Fensterausrichtung (`fromShortOnly = (!longOK && shortOK)`) in `src/analysis/pl_pitch_detect.c` für alle Profile.
  - Zwei neue Host-Parameter am Ende des Deskriptors (gesamt **61**): `detectionProfile` (`Vocal` Default / `Bass`) und `levelGateDb` (`-66..-20 dBFS`, Default `-66 dBFS` exakt bit-identisch zu `0.0005f`), beide lockfrei atomar.
  - `Bass`-Profil: deaktiviert Vocal-Fry-Rettungen (`E-Bass A2->A1` wieder ~76 ms), ergänzt Sub-Oktav-Pluck-Guard und bidirektionalen Abdämpf-Guard (`rmsShort < 0.55 * rmsSlow`).
  - DPF-UI: 4 reine UI-Kurz-Presets (`Vocal`, `Bass`, `Whistle`, `Full`) nach Humanizer-Muster plus Profil- und Gate-Regler im `Detection`-Tab.
- **Gate:** `BP1..BP7` (20/20), `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (61/61), `dpf_adapter`/`dpf_presets`/`dpf_viz` (3/3), ASan/UBSan/TSan ohne neue Befunde; Audio-Goldens (`offline_render.txt`, `instance_render.txt`) bit-identisch; `Bass Small Riff 1` 0 Fehlsprünge bei `38,1 ms` mittlerer Latenz; Vocal-Fry-Suite ohne Regression (`VFOO3` `15 -> 9`).

#### WP-96 — Detector Sync (`Off`/`Auto`/`Manual`), Wet Attack Swell & Bass High-Note Subharmonic Guard (`WP-96` / `96b` / `96c`) ✅️
`Bezug:` `pl_poly_engine`, `pl_pitch_detect`, `pl_instance`, `pl_params`, `PitchLabDpfUI` (`docs/PLAN_WP96*.md`) · `Abhängig:` WP-95 · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Anschlag-Pitch-Ausreißer in detektorabhängigen Harmonizer-Modi durch mode-bewussten Vorlauf (`Detector Sync`) und optionales `Wet Attack Swell` beseitigen sowie Subharmonik-Anschlag-Glitches bei höheren Basstönen (H2–Gis3) abfangen.

- **Umgesetzt (2026-12-10, `feat/package-wp96-detector-sync-and-attack-swell`):**
  - Drei neue Host-Parameter am Ende des Deskriptors (gesamt **64**): `detectorSyncMs` (`0..80 ms`, Default `54 ms`), `wetAttackSwellMs` (`0..60 ms`, Default `0 ms`) und `detectorSyncMode` (`Off`/`Auto`/`Manual`, Default `Off`).
  - `Detector Sync = Auto` berechnet den Vorlauf aus `Detection Profile` und `Pitch Min`, liefert in nicht detektorgetriebenen Modi (`Free`, `Fixed Root`) automatisch `0 ms` und meldet die Latenz weiterhin ausschließlich über `poly_latency()`.
  - `WP-96c`: Reverse-Subharmonik-Guard im `Bass`-Profil auf `m = 4, 3, 2` bis `300 Hz` erweitert (`!foundBelowThr`-geschützt für `m = 3, 4` und `cmH < 0,48`); `Vocal`-Profil 100 % unverändert.
- **Gate:** `DS1..DS10`, `BP1..BP9` (`pitch_octave_stability` 22/22), `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (64/64), `dpf_adapter`/`dpf_presets`/`dpf_viz` (3/3), ASan/UBSan/TSan ohne neue Befunde; Audio-Goldens bit-identisch; `Bass High Notes.wav` **11 → 0** Glitches, `Bass Deep Slap` `same=0`, `Bass Small Riff 1` avg `37,5 ms` (`-36 dBFS`).

#### WP-97 — Umschaltbare Pitch-Detektoren (`YIN` / `YIN Fast` / `MPM`) & getrennte Input-1-/Input-2-Erkennung ✅️
`Bezug:` `pl_pitch_detect`, `pl_params`, `pl_instance`, `PitchLabDpfUI`, `DpfPresets` (`docs/PLAN_WP97_SWITCHABLE_PITCH_DETECTORS.md`) · `Abhängig:` WP-95, WP-96b, WP-88b · `Risiko:` niedrig · `Live:` hoch
**Ziel:** Umschaltbare Tonhöhenerkennung analog zu den Pitch-Motoren sowie vollständig getrennte Erkennungseinstellungen für Input 1 (Main) und Input 2 (Sidechain).

- **Umgesetzt (2026-12-11, `feat/package-wp97-switchable-pitch-detectors`, Option A):**
  - Drei lockfrei umschaltbare Verfahren auf den vorallokierten Puffern (`0` extra Heap-Allokationen): **`YIN`** (Default, 100 % bit-identischer Bestand), **`YIN Fast`** (rückwärts verankert, ~16,5 ms schnellerer Bass-Lock, `0` rohe `Bass High Notes`-Glitches) und **`MPM`** (Type-II-NSDF, 1 SIMD-Real-FFT, adaptives `256/512/1024`-Fenster, ~30–36 % geringere Kern-CPU, schnellster Riff-/Whistle-Lock). `BACF` nach Phase-0-Messung verworfen (`E1`-Oktavierung vs. Voiced-Einbruch auf 47–54 %).
  - Sechs neue Parameter am Deskriptor-Ende (gesamt **70**): `pitchDetector`, `refPitchDetector`, `refDetectionProfile`, `refPitchMinHz`, `refPitchMaxHz`, `refLevelGateDb`; `Detector Sync = Auto` kennt alle drei Verfahren (`YIN` `35/54/52`, `YIN Fast` `28/40/44`, `MPM` `24/44/36 ms`) und nutzt im Sidechain-Modus `max(Main, Sidechain)`.
  - DPF-UI: Sub-Tabs `Input 1 (Main)` | `Input 2 (Sidechain)` im `Detection`-Deck mit eigenen Quick-Presets, `Copy from Input 1` und dynamischem Label (`YIN Threshold` / `MPM Sensitivity`); Factory-Preset `Sidechain E-Bass +24st` auf `YIN Fast` + `Bass`.
- **Gate:** `pitch_detectors` (`PD1..PD6`), `detector_sync` (`DS1..DS10`), `pitch_octave_stability`, `staccato_dynamics`, `psola_formant_switch`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage` (70/70), `dpf_adapter`/`dpf_presets`/`dpf_viz` (3/3), ASan/UBSan/TSan ohne neue Befunde; `offline_render.txt` & `instance_render.txt` 100 % bit-identisch; Real-Audio `YIN Fast` `Riff 1` **22,6 ms** / `High Notes` **0**, `MPM` `Riff 1` **19,4 ms** (`0` badFirst).

## 5. Feature-Fahrplan

| Nutzerstory | Pakete | Akzeptanzkriterium |
|---|---|---|
| Input 2 als Basiston für MIDI | WP-40, WP-41, WP-51, WP-52 | Gespielte Note N über Input-2-Pitch P ergibt `2^((N−P+offset)/12)` halbtongenau, snapshot-getestet; Clamp wird diagnostiziert; alle Altmodi bleiben bit-identisch. |
| Formant pro Modus an/aus | WP-42, WP-60, WP-61 | Geteilte vs. enginespezifische Parameter getrennt, UI-Gruppierung nach Engine (WP-52, siehe §1 „Mehr-Engine-Ausrichtung"); Default `off`; A/B-Null bei `off` bit-identisch; Formant-Peak-Erhalt im Vokaltest; 8-Stimmen-Bench als Report. |
| Weiches Überblenden | WP-44, WP-50, WP-52 | Neuer Parameter plus Crossfade-Zeit; kein Klick; Latenz während des Blends konstant; Zustand nach Abbruch wiederherstellbar; Blend während Reconfig definiert. |
| Harmonizer-Betrieb | WP-48 | Mehrere Zieltonhöhen gleichzeitig aus einer gesungenen Note, Latenz ≤ 20 ms bei C3, Formanterhalt besser als Vocoder; bei polyphonem Material bleibt der Vocoder die dokumentierte Wahl. |
| Robusteres Pitch-Tracking (Median-Filter) — WP-73 ✅️ | WP-73 | Vor der Umsetzung gemessen und als nicht nötig erkannt: Geister-Oktaven fängt die bestehende Oktav-Kontinuitätsstufe ab, kein Produktivcode geändert. Offen bleibt nur eine optionale Median-Glättung des reinen UI-Werts (⬜, ohne Klang- und Latenzfolge). |
| Smart Auto-Engine Routing (PSOLA vs. Phase Vocoder) — WP-74 ⬜ | WP-74 | Beim Pitchen nach unten bleibt der Transienten-Punch erhalten und es rauscht nicht; beim Pitchen nach oben füllt der Vocoder die spektralen Lücken weich auf. Abhängig von WP-42 und WP-48; der nötige Latenzausgleich zwischen den Motoren ist vorher als Grundsatzentscheidung zu klären (siehe §7). |
| Neural Formant Mapping (Hybride KI/DSP-Steuerung) — WP-75 ⬜ | WP-75 | Schnelle Tonsprünge beim Snap-to-Pitch von Akkorden klingen natürlicher, weil die Formant-Korrektur nicht starr arbeitet, sondern der biologischen Kehlkopf-Wanderung folgt. Abhängig von WP-61 und WP-62. |
| Phase-Vocoder-Transienten-Schärfung (`LowGuard`-Bypass + True-Time Phase-Reset) — WP-76 ✅️ | WP-76 | Harte Plosive, Zischlaute und Bass-Slaps bleiben im Phase Vocoder knackig ohne `-49 dB`-Doppel-Echo (`0 ms` Zusatzlatenz, `0` neue Parameter, `Phase-Lock = Aus` bit-identisch). |
| Diatonischer Harmonizer & MIDI-Akkorderkennung — WP-81 ✅️ | WP-81 | Automatische Harmoniestimmen nach Tonart/Voicing (ohne MIDI) oder anhand live erkannter MIDI-Akkorde (z. B. `Cm`, `E7b5`) rund um die gesungene Melodie. |
| Voice-Humanizing (Mikro-Timing) — WP-82 ⬜ | WP-82 | Pro Stimme einstellbarer oder zufällig verteilter Mikro-Timing-Versatz (und optional Mikro-Detune) für natürlichere, chorische Harmonien ohne Phasenstarrheit. |
| Multi-Out pro Stimme — WP-83 ⬜ | WP-83 | Einzelausgänge pro Stimme (Main + Aux/Voice-Outs je nach Plugin-Format CLAP/VST3/LV2) zum getrennten Mischen und Effektieren einzelner Harmoniestimmen in der DAW (Priorität: später). |
| Sidechain-Anchored MIDI Chords — WP-84 ⬜ | WP-84 | `Input 2` (z. B. Bass) + Sidechain-Offset dient als dynamischer Anker für `MIDI Poly`-Akkorde relativ zur `Root Note` (`target = input2 + sidechainOffset + (midiNote - rootNote) + pitchOffset`). |
| Multi-Res FFT & Phase Vocoder: 4–8-Stimmen-Dropouts / Hop-Burst / Real-FFT — WP-85 ✅️ | WP-85 | Bei Quantum 128 keine Dropouts in `Multi-Res FFT` (4 Stimmen, 4096/4x) und `Phase Vocoder` (8 Stimmen, 2048, Formant Preserve): Hop-Staggering über das volle `[0 .. 7/8]`-Raster, reelle FFT im Vocoder (`pl_rfft`) und A/B-Null mit RMS-/Peak-Gate; offener Backlog: Rauschboden-Boost der Formant-Preserve-Maske (siehe §6). |
| High-Pitch- & Pfeif-Erkennung bis 4 kHz — WP-86 ✅️ | WP-86 | Oktavstabile Tonhöhenerkennung bis 4000 Hz (`Pitch Max` bis 4 kHz, verifiziert gegen die 3 Pfeif-WAVs), Default `1200 Hz` hält Gesangs-/Bass-Tests bit-identisch. |
| MPE- & CLAP-Note-Expression-Unterstützung (In & Out aller Stimmen) — WP-87 ✅️ | WP-87 | `WP-87a ✅️`: Multi-Voice MIDI-Out, MPE-Out (15v + Warnung) & native CLAP-Note-Expression-Ausgabe (16v ohne Clipping). `WP-87b ✅️`: MPE-/CLAP-Note-Expression-Eingang pro Stimme (`mpeInMode`), Max-Voices-Overflow-Warnung, überlaufsicherer Expression-Input & vollständiger Bitwig-Round-Trip. |
| SIMD-Performance (Mathe + Real-FFT + LPC/NN/WSOLA) — WP-88 ✅️ | WP-88, WP-88a, WP-88b, WP-88c | Portable C11-SIMD-Kerne (SSE2 + Laufzeit-AVX2/FMA, kein `-march=native`) für `atan2f`/`sincosf`/`logf`/`expf` (`WP-88a`), Stockham-Radix-4/2-`pl_rfft` (`WP-88b`) sowie LPC-Autokorrelation/Dots, Formant-NN-Dense+tanh und WSOLA-Korrelation (`WP-88c`) — deutliche CPU-Senkung für 8-Stimmen-Chöre bei Quantum 128; FFT 4,1–5,3×, LPC/NN/WSOLA 2,3–12,6× schneller, alle Goldens unverändert. |
| DPF Spectrum & Formant UI-Polish — WP-89 ✅️ | WP-89 | Split-Linie (Multi-Res) löst beim Loslassen und klebt nicht am Cursor (`vizBeginEdit`/`vizEndEdit` 1:1, höchstens ein `vizSetParam` pro Frame, sauberer Abschluss bei Motor-/Tabwechsel); `Src-k64`/`NN-k64` blenden bei `activeVoices == 0` weich aus, auch wenn das Mikrofon weitersingt; im Phase Vocoder zeichnet der Analyzer die Cepstrum-Hülle per UI-Thread-`pl_formant_estimate()` auf der vorhandenen 2048er-FFT (0 % Audio-CPU, keine NN-Kurve). Neuer headless Test `dpf_viz` (V1–V3), 0 DSP-/Latenz-/Golden-Änderungen. |
| Phase-Vocoder-Formant beim Tiefpitchen — WP-90 ✅️ | WP-90 | Sauberer, voller Klang beim Nach-unten-Pitchen im Phase Vocoder (`Formant = Preserve`) ohne +80/+123-dB-Rauschboden-Verstärkung (Gewinn jetzt pegeltreu, `MAX_BOOST 500`), höhere Teilton-Schärfe auf realem Gesang (`M5 20,99 dB`) und stabile, nicht-bistabile Formant-Erhaltung (`1e-9` → `1,54e-5`). Tiefton-Regal gegen hohlen Bass, weiche harmonische Maske; `Ignore` bit-identisch. |
| Pitch-adaptives Cepstrum für hohe Stimmen — WP-90b ✅️ | WP-90b | Automatische Anpassung von Cepstrum-Lifter und Max-Filter an `f0` ab ~140 Hz (kein neuer Parameter, bit-identischer Fallback bei `f0 = 0` / tiefen Stimmen), O(N)-Deque-Max-Filter und synchrone UI-Anzeige in `DpfVizStage`; schließt die 30–44-dB-Oberton-Täler bei C4/G4/Kopfstimme auf `< 4,0 dB` (real gemessen 0,0–6,7 dB je Frame). |
| Harmonizer-Glide-Fix & Pitch-Min/Max-UI-Markierungen — WP-91 ✅️ | WP-91 | Schlenkerfreier Scale-Glide bei `Pitch Snap < 100 %` durch synchron geglättete Bezugsnote (`smoothLockedMidi`) sowie dezente `Pitch Min/Max`-Grenzlinien und Sperrbereichs-Abdunklung in Piano Roll & Spektrum (`DpfVizStage`). |
| Wet-Bus Choir Tone & Polyphones Portamento — WP-92 ✅️ | WP-92 | Zwei Wet-Bus-Shelf-Biquads (`Choir Bass` @ 150 Hz, `Choir Air` @ 3,5 kHz, 0 Latenz, Bypass bei 0 dB) sowie Glide-Fix und Nearest-Note-Portamento (`Off / Legato / Always`) für fließende Akkord-Slides in `MIDI_POLY`/`MIDI_MONO`. |

## 6. Backlog/Später

**UI & Distribution (geplant, noch kein Arbeitspaket):**

- **Piano-Roll Vertikal-Zoom / diskrete Oktav-Stufen (⬜, 2026-12-03):** Im `Pitch & Piano`-Tab (`DpfVizStage`) neben dem vertikalen Scrollen eine Zoom-Steuerung (z. B. diskrete Stufen wie `2 / 4 / 7 Okt.` oder stufenloser Zoom) ergänzen, damit Gesang und Pfeifen bis C8 auf einen Blick sichtbar sind.
- **Separater Beatbox-Ausgang (Aux-Bus, ⬜, 2026-12-03):** Eigener Stereo-Ausgang, auf dem ausschließlich das vom Beatbox-Bypass abgetrennte Beatbox-Signal anliegt, um Percussions in der DAW getrennt vom Gesang/Chor zu mischen und zu effektieren (passt als kompakte Vorstufe oder Teil von WP-83 Multi-Out).
- **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (⬜, 2026-12-03):** DPF-OpenGL-Einbindung (ImGui-GL3-Loader statt Linux-`<GL/gl.h>`) und Windows/macOS-Compiler-Kompatibilität (MinGW/Clang bzw. Apple Silicon Fallback/NEON) sowie automatische GitHub-Actions-Builds (`ubuntu-latest`, `windows-latest`, `macos-14/15`) für fertige CLAP/VST3/LV2/AU/Standalone-Pakete.

**Harmonizer- & Klang-Erweiterungen (geplant, Details vor Umsetzung klären, 2026-12-04):**

- **Audio-Freeze / Spielbarer Vocal-Synth (✅️ umgesetzt in WP-114, 2026-12-15):** Vorgeschalteter 8-s-Double-Buffer-Freeze (`PL_Freeze`, `0 ms` Zusatzlatenz, bit-identischer Bypass) mit Hold-to-Sample (`≥ 180 ms`, kurzer Tipp löscht), drei energie-exakten Loop-Modi (`Smooth Pad`, `Phase Loop`, `Ping-Pong`), `%`-Crossfade, Auto-Level, getrenntem Live-Dry, `Pitch Follow` (`Frozen`/`Live Input`), Per-Voice-ADSR (`MIDI Mono/Poly/Chord` & `Scale`), `Freeze & Env`-Deck mit 128-Bin-Waveform und eigener `FRZ`-Linie im Piano Roll. *Geparkte Stufe-2-Ideen:* Polyphoner 3-Teile-Silben-Sampler („Ba-aaah“) und Dual-Slot-Vokal-Morph (`A ↔ B`); *bewusst verworfen:* Overdub und Preset-Sample-Export.
- **Glide-Fix & Polyphones Portamento (`MIDI_POLY`, ✅️ umgesetzt in WP-92, 2026-12-04):** Bestehenden `glideMs`-Pfad prüfen/reparieren (aktuell ohne hörbare Wirkung, inkl. Verhalten beim Start neuer Stimmen) und echtes polyphones Portamento für fließende Akkord-Slides nachrüsten — per Nearest-Note-Matching (Zeitfenster ~100–200 ms für gehaltene/gerade losgelassene Noten) oder Nearest-Pitch-Voice-Slot-Zuweisung mit gemerkter letzter Slot-Frequenz (z. B. C-Dur → F-Dur: C bleibt, E→F, G→A), optionaler Modus `Legato` vs. `Always`. *Offen vor Planung:* Zusammenspiel mit Minimum-Motion-Voice-Leading im Chord-Harmonizer sowie Verhalten in `FREE`/`Input 2`/`MIDI_MONO`. **Erledigt in WP-92:** `startFactor`/`pendingStartFactor`, 150-ms-Legato-Fenster, 40-ms-Akkordcluster und `Always` inkl. Mono-Takeover; FREE-Audit getestet.
- **Wet-Bus Tone-Shaping („Choir Tone“ / Shelf-EQ, ✅️ umgesetzt in WP-92, 2026-12-04):** Zwei leichtgewichtige Biquad-Filter (0 Samples Zusatzlatenz) auf dem Wet-Bus vor dem Dry/Wet-Mix zur klanglichen Einbettung hinter die Lead-Stimme: Low-Shelf (~120–180 Hz) für mehr Fundament/Bruststimme bei tiefen Phase-Vocoder-Stimmen und High-Shelf (~3–4 kHz) für sanfte Präsenz-Absenkung bei WSOLA/PSOLA; schlanke UI im Mix-Tab (z. B. `Choir Bass` / `Choir Air`). *Offen vor Planung:* Feste vs. einstellbare Eckfrequenzen; perspektivische Idee: Hybrid-Register (tiefe Stimmen Zeitdomäne, obere Stimmen Phase Vocoder mit kleinerer FFT für ähnliche Latenz). **Erledigt in WP-92:** feste Eckfrequenzen 150 Hz / 3,5 kHz, je `−12..+12 dB`, Default 0 dB (Bypass).

**DSP-Robustheit (befundgestützt, noch kein Arbeitspaket):**

- **Rauschboden-Boost der Formant-Preserve-Maske (✅️ umgesetzt in WP-90, gefunden 2026-12-03 in WP-85b):**
  In [`src/dsp/sparta_pitch_shift.c`](src/dsp/sparta_pitch_shift.c) hebt die
  Preserve-/Remove-Maske Bins mit `SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST`
  (`10000`, +80 dB) an, wenn die lokale Hülle unter dem
  `boostCap`-Umschaltpunkt liegt. Bins, die nur FFT-Rundungsrauschen enthalten
  (gemessen: `1,6·10⁻⁷` des Framemaximums), werden dadurch bis auf ~25 % des
  Spektralmaximums angehoben (Messgewinn `1,52·10⁶ ≈ MAX_BOOST × ref`) und
  tragen bedeutungslose Phasen ins OLA. Folge: eine `1e-9`-Störung am Eingang
  verändert den Ausgang bei −12 HT um `max 0,19` (≈ 6 dB unter dem Signal) —
  **in beiden Engines** (komplex `0,194`, reell `0,197`), also vorbestehend und
  FFT-unabhängig. Sichtbar wird das als bistabiler Messwert in
  `tests/formant_test.c` (P2 −12 HT: 54,8 ct vs. 110,5 ct; dort dokumentiert und
  mit 125-ct-Ausnahme versehen). Ein Gate unter `1e-5·Framemax` beseitigt die
  Sprünge (→ `1,1e-4`), verschiebt aber P2 −12 HT auf 490 ct — der Boost ist
  derzeit tragend für das gemessene Preserve-Verhalten. Nötig ist ein
  pegeltreuer Rauschboden im Zähler der Maske (nicht nur im Nenner), vorher
  Step-0-Messung der betroffenen Szenarien.
  **Erledigt in WP-90:** Gewinn `g = ref/e` (dimensionslos), `MAX_BOOST = 500`
  (+54 dB), `QUIET_BOOST = 4` (+12 dB), weiche Rauschboden-Blende bei −80 dB.
  P2 −12 HT steht wieder auf `100 ct` (28,9 ct gemessen), `1e-9`-Störung
  `1,54e-5`, `ab_null`/`offline_render`/`instance_render` unverändert.
- **Formant-Test-Metrik härten (⬜):** P2 misst bei −12 HT eine Größe, die unter
  ULP-Störung zwischen zwei Becken springt; sinnvoll wäre ein Median über
  mehrere unabhängige Läufe oder ein Stabilitätskriterium statt eines
  Einzelwerts.
- **Cepstrum-Formanthülle im `Spectrum & Formant`-Analyzer (✅️, umgesetzt in WP-89):**
  Wenn `Phase Vocoder` + `Formant` aktiv ist, bleiben `Src-k64`/`NN-k64` leer
  (kein LPC-Pfad). Auf dem UI-Thread lässt sich `pl_formant_estimate()` mit
  0 % Audio-CPU direkt auf der ohnehin berechneten 2048er-Eingangs-FFT
  mitrechnen (~29 µs/Frame dank `WP-88a`) und als Cepstrum-Hüllkurve im
  Analyzer einzeichnen. Umgesetzt in WP-89: Die Hülle läuft im Vocoder über
  den bestehenden `envSrcSm_`-Glättungs-/Fade-Pfad, das Legenden-Pill heißt
  dort `Cepstrum`; die NN-Kurve bleibt im Vocoder aus.

**Performance (Reihenfolge: erst messen, dann optimieren):**

**Stand 2026-11-10 — Leerlauf-CPU der Analyse:** Die Analyse ist abgeschlossen
und hat zwei verhaltensneutrale Maßnahmen belegt. **Maßnahme 1 ✅️ (Stille-
Kurzschluss im Detektor:** Energie-Vorprüfung von Kurz- und Langfenster gegen
das bestehende `rmsGate` *vor* der Differenzfunktion**) und Maßnahme 2 ✅️
(Router-Plan im Analyseblock durchgesetzt:** Detektor 2 und Reference-Tracking
laufen nur noch bei `det2_used`/`reft_used`, also in REFERENCE**) sind umgesetzt
und mit dem deterministischen Test `analysis_load` (Label `core`) abgesichert;
Details in `STATUS.md`. Nachmessung (Block 256, Stille, % eines Kerns):
FREE 15,8 % → 1,5 %, MIDI_POLY/FFT 4096 25,2 % → 11,2 %. **Offen bleibt
Maßnahme 3** (Poly-Stimmen ≈ 10,5 pp inkl. Swap-Layer-Fix) — nicht Teil dieses
Schritts.

**Stand 2026-11-10 (Folgeschritt) — Stille Poly-Stimmen überspringen
(Prime-on-Activate), Punkt 2 der Liste:** umgesetzt. Reine IDLE-Stimmen ohne
Note werden im Audio-Pfad vollständig übersprungen (kein Tick, kein Gain, keine
Pan-Aktualisierung, kein FFT-Frame). Eine *reaktivierte* Stimme (seit dem
letzten Reset schon einmal gelaufen) wird über `FRAME + FFT` budgetiert
vorgeprimt: Ausgang stumm, bis die Latenz durchlaufen ist (ein Frame pro Hop,
nie am Stück), danach kurzer 10-ms-Anticlick-Fade. Eine *frische* Stimme (nie
gelaufen, Engine im Null-Zustand) startet wie bisher über ihre natürliche
Latenz (kein Priming, kein Sprung). Zusätzlich behoben: der Attack-Bug
(gemerkte Detection-Tonhöhe verfällt nach ≥ 4 unvoiced-Frames; kein alter
Pitch-Faktor mehr beim ersten Ton nach einer Pause). Abgesichert durch die neuen
Tests `poly_idle` (P1–P6) und `poly_attack` (A1–A2). Nachmessung im Host
(Block 256, Stereo, 48 kHz): Idle ≈ 2,6 % eines Kerns; mit Signal ≈ 10 %, mit
8 klingenden Noten ≈ 30 %. Referenzdateien `instance_render`/`offline_render`
bewusst neu erzeugt (nur Poly-Zeilen `poly_midi`/`mix_drywet`; Mono-Szenarien
bit-identisch, Abweichung ~1e-5 RMS, unhörbar — Begründung in
[`STATUS.md`](STATUS.md)).

1. **DSP-Profil zuerst:** Ziel ist zu klären, wo die Rechenzeit hingeht — FFT-Butterflies, Bin-Mapping/Phasenakkumulation, Stimmen-Summe, Mischer. Gemessen wird mit den vorhandenen Pfaden (Mono-Codec vs. Poly-Engine, 1 Stimme vs. 8, FFT 1024…8192, Oversampling 4/8); Blockzeiten und Speicher werden je Konfiguration berichtet. Begründung: Das ist die Grundlage für alle folgenden Punkte — ohne diese Zahlen wird nicht optimiert. Wann/Wo: vor Punkt 2–4.
2. **Stille Stimmen überspringen (Prime-on-Activate):** Ziel ist zu prüfen und zu messen, ob eine Engine ohne klingende Stimme die FFT trotzdem rechnet; wenn ja, Verarbeitung überspringen und beim Wiedereinsetzen sauber primen (kein Klick, kein Phasensprung), „still" sauber definieren (Release-Tail beachten). Begründung: spart CPU im Leerlauf ohne Klangänderung. Wann/Wo: nach Punkt 1; Bezug WP-42 (Engine-Schnittstelle), Priming-Mechanik aus WP-28 wiederverwenden.
3. **Mono-Pfad entfernen (Vereinheitlichung) — ✅️ übernommen in WP-46:** Ziel ist, FREE, Input 2 und MIDI_MONO über die Poly-Engine mit `maxVoices = 1` zu führen und den Codec aus dem Produktivpfad zu nehmen (als Baustein für die Offline-Referenztests bleibt er); damit wird die Input-2-Stimme zum Normalfall. Begründung: ein Pfad statt zweier. Hinweis: der Klang kann sich in FREE ändern (Glide/Spread/Per-Voice-Glättung) — Referenzdateien dann bewusst neu erzeugen. Wann/Wo: nach Punkt 1, setzt WP-42/WP-43 voraus. (Als eigenes Arbeitspaket WP-46 vorgezogen, aus der Aufzählung überführt.)
4. **SIMD-Kandidaten:** Drei Stufen mit jeweils Profil-Nachweis vorher/nachher — KissFFT mit SIMD-Variante bauen (kleinster Eingriff), Layout auf Struct-of-Arrays für die heißen Schleifen prüfen (mittlerer Eingriff), alternative SIMD-freundliche FFT als Baustein-Austausch (größter Hebel). Begründung: größter Rechenhebel, aber nur nach gemessenem Bedarf. Leitplanken: **kein `-march=native`** (nicht verteilbar) und **kein `-ffast-math`** ohne bewusste Entscheidung (verändert Rundung und damit Referenzwerte). Wann/Wo: nach Punkt 1.
5. **Lazy-Allokation (bestehender F8-Punkt):** Verweis hierher ergänzen, damit Speicher- und CPU-Optimierung nicht getrennt gedacht werden (siehe Bullet „F8 Lazy-Voice-Allokation" unten). Wann/Wo: zusammen mit Punkt 1–4 planen.

- **`tools/pl_cli`:** host-neutraler Offline-/Event-Harness für `pl_instance` — WAV-/Roh-Float-I/O plus Event-Injection; im Zuge von WP-30.3 bewusst ausgelassen, um den Schritt nicht zu sprengen.
- **F13 Event-Truncation:** Zähler und Diagnose für verworfene MIDI-/Poly-Events, optional Chunk-Verarbeitung; WP-34 bereitet das Drop-Verhalten vor.
- **F14 Kanalwechsel:** Mit WP-33 als Request modelliert; offen bleibt die Host-Matrix für Mono/Stereo-Wechsel als Release-Test.
- **F15 Routing-Automation:** Produktentscheidung, ob Routing-Bits automatisierbar werden oder nur über Szenen/Makros bedient werden.
- **F12 Doku-Drift:** Generatoren aus WP-21/WP-51/WP-80 beseitigen die Hauptursache; Resttexte manuell abgleichen.
- **F8 Lazy-Voice-Allokation:** Allokation ab `maxVoices` und konfigurierbares `PL_MAX_VOICES`; Speicherbudget je Stimme vor dem Formant-Feature festlegen.
- **`engine_stability` (WP-34 reaktiviert):** Läuft ausschließlich einmal am Ende von `scripts/ci.sh` (Schritt 4, `build-ci-slow`, Label `slow`), nie in `make test`/`ctest -L core`. Die Quelle `tests/engine_stability_test.c` bleibt unverändert gepflegt und wird nur per `-DPL_ENABLE_ENGINE_STABILITY_TEST=ON` in `ctest` eingebunden; T2 (14–16 kHz, 1,2554 dB) gilt als akzeptiert (Schwelle nicht angepasst).
- **Repo-Split/CLAP-Notiz:** Split-Skript an die neuen Targets anpassen; die obsolete CLAP-Notiz ist mit WP-71 zu korrigieren.
- **Harmonischen-Maske für die Formant-Stufe (✅️ umgesetzt in WP-90):** Bei starkem Tieftransponieren (ab rund −7 Halbtönen) füllte die formanttreue Hüllkurve die Lücken zwischen den Teiltönen, die Teilton-Schärfe sank messbar (bis −11,4 dB bei −12). Umgesetzt: weiche Maske `wHarm = prom²/(prom² + 0,25²)` (Knie −12 dB) blendet die Anhebung in den Lücken aus, bei Faktor 1,0 exakt auf 1,0; gemessene Teilton-Schärfe bei −12 HT jetzt `M5 = 20,99 dB` (Grenze ≥ 18 dB).

## 7. Offene Entscheidungen

*(Stand v1.1.0: Die ursprünglichen Architektur-Fragen zu Formant-Verfahren [Cepstrum + LPC/NN], DPF-UI [modulares Dark-Lab-UI in Dear ImGui + Multi-Frontend-Weiche `WP-121`, JUCE in `WP-107` entfernt], Blend-Mechanik [einheitliche Poly-Engine `WP-46` + `WP-44`] und Auto-Routing [`WP-74` verworfen] sind abgeschlossen. Offen bleiben:)*

1. **Routing-Automation & Szenen-Makros:** Topologie-/Routing-Parameter nicht automatisierbar lassen und stattdessen Szenen/Makros mit Crossfade anbieten, oder ausgewählte Routing-Parameter automatisierbar machen?
2. **Lazy-Voice-Allokation (F8):** Aktuell werden pro Stimme nur der aktive Motor und ggf. LPC allokiert (Audit Paket E); offene Frage bleibt, ob zusätzlich erst ab `maxVoices` allokiert werden soll (gegen kurzen Aussetzer beim Erhöhen).
3. **Umfang der Input-2-Basiston-Logik (`WP-84`):** Verhalten bei stummem `Input 2` (letzten Anker halten vs. Fallback auf `Root Note`) und Zusammenspiel von globalem `Pitch Offset` und `Sidechain Offset`.

## 8. Status

Status: `✅️` = fertig (Paket vollständig umgesetzt und Gate erfüllt), `🚧` = in Arbeit, `⬜` = geplant.

| ID | Titel | Status | Bezug |
|---|---|---|---|
| WP-01 | Regressionsnetz und Baseline | ✅️ | F11, F12 |
| WP-02 | RT-Alloc-Guard und Lastprofil | ✅️ | AGENTS, F5, F11 |
| WP-10 | Build-Ziele und Optionen | ✅️ | F9 |
| WP-11 | Testautarkie und CI | ✅️ | F9 |
| WP-20 | `pl_params`-Deskriptor | ✅️ | F2, F6 |
| WP-21 | Generierung und Parameter-Vertrag | ✅️ | F2, F12 |
| WP-22 | In-Place-Fix | ✅️ | F6 |
| WP-23 | Latenz-Hoheit | ✅️ | F4, F14, F12 |
| WP-24 | `pl_mix`-Modul | ✅️ | F6, F15 |
| WP-25 | Entfall `carrierLevel` und Carrier-Voice | ✅️ | F6 |
| WP-26 | Verdrahtung `pl_mix` | ✅️ | F6, F4 |
| WP-27 | Doku- und CI-Abschluss | ✅️ | AGENTS |
| WP-28 | Reconfigure-Zustand (Deterministik + RT-Last) | ✅️ | F6, AGENTS |
| WP-30 | `pl_instance` extrahieren | ✅️ | F1, F6, F7, F11 |
| WP-31 | Zustandsschema und Migration | ✅️ | F1 |
| WP-32 | Block-Snapshot und Atomik | ✅️ | F5, F6 |
| WP-33 | Reconfig-Queue und Latenz-Hoheit | ✅️ | F4, F14, F12 |
| WP-34 | RT-Härtung und Überlastverhalten | ✅️ | F11 |
| WP-40 | Analyse- und Faktor-Quellen | ✅️ | F3, F7 |
| WP-41 | Komponierbare Faktor-Kette | ✅️ | F3 |
| WP-42 | Engine- und Swap-Schnittstelle | ✅️ | F1, F8 |
| WP-43 | Router-Schnittstelle | ✅️ | F3 |
| WP-44 | Transition-Schnittstelle | ✅ | F15 |
| WP-45 | Phase Locking gegen Phasenakkumulator-Drift | 🚧 | Review §3c / Drift-Befund |
| WP-46 | Vereinheitlichung: Mono über die Poly-Engine | ✅ | F3, F8 |
| WP-47 | Alternative Motoren (Bewertung) | 🚧 | F8 |
| WP-48 | PSOLA-Motor als wählbarer Motor | ✅️ | F8 / Harmonizer |
| WP-49 | Ein-Stimmen-Spielverhalten: Übernahme und Notenstapel | ✅️ | F3, F8 |
| WP-50 | Routing-Graph und Validierung | ⬜ | F3 |
| WP-51 | Migration, Doku-Generator, Diagnose | ⬜ | F3, F12 |
| WP-52 | Signalpfad-UI und manuelles Routing | ⬜ | F3, F15 |
| WP-60 | `pl_formant` als Envelope-Stage | ✅️ | Review §3c |
| WP-61 | Formant pro Engine/Modus | ✅️ | Review §3c |
| WP-62 | DSP-Parameter für den PSOLA-Motor | ✅ | F8 / Harmonizer |
| WP-63 | Up-Pitch: Pegel, Grollen, Bandbreite | ✅ | F8 / Harmonizer |
| WP-65 | Catmull-Rom im Korn gegen Aliasing | ✅ | F8 / Harmonizer |
| WP-66 | Tracking-Hochpass vor dem Forward-Filter | ✅ | F8 / Harmonizer |
| WP-67 | LPC-Kette wieder invers (kein Zipper) | ✅ | F8 / Harmonizer |
| WP-68 | Koeffizienten-Jitter geglättet | ✅ | F8 / Harmonizer |
| WP-69 | Expander auf dem Residuum | ✅ (gemessen, verworfen) | F8 / Harmonizer |
| WP-70a | `formantMix` (Prägestärke der Formant-Stufe) | ✅ | F8 / Harmonizer |
| WP-70b | Auto-Absenkung des Formant-Mix mit dem Faktor | ❌ mit WP-75 entfernt | — |
| WP-70 | DPF-Adapter | ✅ | F1, F2, F9 |
| WP-71 | DPF-UI und Format-Notizen | ✅ | Review §3a |
| WP-73 | Robusteres Pitch-Tracking (Median-Filter) | ✅️ (gemessen, kein Handlungsbedarf) | F3 |
| WP-74 | Smart Auto-Engine Routing (PSOLA vs. Phase Vocoder) | ❌ verworfen (obsolet seit WSOLA + Cepstrum LPC) | F3, F8 |
| WP-75 | Neural Formant Mapping (Hybride KI/DSP-Steuerung; Neutraining auf Cepstrum LPC & 44,1/96 kHz offen) | 🚧 (48-kHz-Durchstich aktiv) | F3, F8 |
| WP-76 | Phase-Vocoder-Transienten-Schärfung (`LowGuard`-Bypass + True-Time Multi-Hop Phase-Reset) | ✅️ | F3, F8 |
| WP-80 | Cleanup und Namenskonventionen (Post-1.x-Paket) | ⬜ | F10, F12, F9 |
| WP-81 | Diatonischer Harmonizer & MIDI-Akkorderkennung (WP-81a–g ✅) | ✅️ | F3, Poly |
| WP-82 | Voice-Humanizing (Mikro-Timing, Drift, Onset-Scoop) | ✅️ | Poly, Mix |
| WP-83 | Multi-Out pro Stimme | ⬜ | DPF, Poly |
| WP-84 | Sidechain-Anchored MIDI Chords (Input 2 + MIDI) | ⬜ | F3, Poly |
| WP-85 | Multi-Res FFT & Phase Vocoder: Hop-Burst & Real-FFT | ✅️ | Vocoder, Multi-Res, RT |
| WP-86 | High-Pitch- & Pfeif-Erkennung bis 4 kHz | ✅️ | `pl_pitch_detect`, WP-62 |
| WP-87 | MPE- & CLAP-Note-Expression-Unterstützung (`87a` Multi-Voice MIDI/MPE/CLAP-Out ✅️, `87b` MPE-/CLAP-In & Round-Trip ✅️) | ✅️ | `pl_mpe_out`, `pl_midi_delay`, `DpfClapNoteExpr*`, Poly, WP-81 |
| WP-88 | SIMD-Performance (Vektor-Mathe `88a` ✅, SIMD-Real-FFT `88b` ✅, LPC/NN/WSOLA `88c` ✅) | ✅ | `pl_fft`, Vocoder, Multi-Res, LPC, Formant-NN, WSOLA |
| WP-89 | DPF Spectrum & Formant UI-Polish (Split-Drag, activeVoices-Fade, Cepstrum im Vocoder) | ✅️ | DPF-UI, Analyzer |
| WP-90 | Phase-Vocoder-Formant beim Tiefpitchen (Rauschboden & Teilton-Schärfe) | ✅️ | `sparta_pitch_shift`, `pl_formant`, §6 |
| WP-90b | Pitch-adaptiver Cepstrum-Lifter & O(N)-Max-Filter für hohe Stimmen | ✅️ | `pl_formant`, `sparta_pitch_shift`, `pl_poly_engine`, `DpfVizStage` |
| WP-91 | Scale-Glide-Schlenker-Fix & Pitch-Min/Max-UI-Markierungen | ✅️ | `pl_harmony`, `DpfVizStage` |
| WP-92 | Wet-Bus Choir Tone (Shelf-EQ) & Glide-Fix / Polyphones Portamento | ✅️ | `pl_mix`, `pl_voice_pool`, `pl_params`, DPF-UI |
| WP-93 | Pitch-Erkennung: Oktav-Stabilität & künstlerische Vocal-Fry-Immunität (inkl. WP-93b ✅️) | ✅️ | `pl_pitch_detect`, WP-62, WP-86 |
| WP-94 | DPF Preset System (JSON, Header-Bar, Modal, 6 Factory-Presets) | ✅️ | `hosts/dpf/DpfPresets`, `PitchLabDpfPlugin`, `PitchLabDpfUI` |
| WP-95 | Detection Profiles (`Vocal`/`Bass`), Level Gate & Detection Quick-Presets | ✅️ | `pl_pitch_detect`, `pl_params`, `pl_instance`, `PitchLabDpfUI` |
| WP-96 | Detector Sync (`Off`/`Auto`/`Manual`), Wet Attack Swell & Bass High-Note Guard (`96a–c`) | ✅️ | `pl_poly_engine`, `pl_pitch_detect`, `pl_params`, `pl_instance`, `PitchLabDpfUI` |
| WP-97 | Umschaltbare Pitch-Detektoren (`YIN` / `YIN Fast` / `MPM`) & Sidechain-Detection-Tabs | ✅️ | `pl_pitch_detect`, `pl_params`, `pl_instance`, `PitchLabDpfUI`, `DpfPresets` |
| WP-98 | Formant-Humanizing pro Stimme (`SpecWarp512` + Cepstrum) & 16-Stimmen-Humanizer | ✅️ | `pl_humanize`, `pl_lpc`, `sparta_pitch_shift`, `pl_poly_engine`, `PitchLabDpfUI` |
| WP-99 | Multi-Voice Free („Fixed Stack“) & Unison-Chorus, Expressives Humanizing, 7-Karten-Signalkette & Hochton-LPC-Stabilität (`99a–e`) | ✅️ | `pl_instance`, `pl_router`, `pl_params`, `pl_poly_engine`, `pl_humanize`, `pl_lpc`, `sparta_pitch_shift`, `PitchLabDpfUI`, `DpfPresets` |
| WP-100 | Unison-Doubling & Voice-Fill (`MIDI Poly`/`Mono`/`Scale`/`Chord`), Glide/Target-Note-Trennung, stufenloser Portamento-Slider & Recent-Cluster-Fix (`100a–d`) | ✅️ | `pl_voice_pool`, `pl_poly_engine`, `pl_poly_swap`, `pl_harmony`, `pl_instance`, `pl_params`, `PitchLabDpfUI`, `DpfVizStage`, `DpfPresets` |
| WP-101 | Formant Depth & Shift — nichtlineare LPC-Kennlinie (`α = 0,025`) & Reset-Fix, Phase-Vocoder-Anbindung, Live-Spectrum-Analyzer mit Formant-Korridor & MIDI-Poly-Onset-Anti-Click (`101a–b`) | ✅️ | `pl_lpc`, `sparta_pitch_shift`, `pl_voice_pool`, `pl_poly_engine`, `DpfVizStage`, `PitchLabDpfUI` |
| WP-102 | Stabiler Chor-Harmonizer — MIDI-Debouncing & Overlap-Filter, Vibrato-/Schiefgesang-fester Lead-Anker & Bitmask-DP Voice-Leading | ✅️ | `pl_chord_detect`, `pl_harmony`, `pl_instance` |
| WP-103 | Cepstrum LPC als Formant-Modell (weichere WSOLA-/PSOLA-Höhen bei vollem Bass, 0 ms Latenz) | ✅️ | `pl_lpc`, `pl_voice_pool`, `pl_params`, `PitchLabDpfUI`, `DpfVizStage` |
| WP-104 | Alle 5 Altlast-Core-Tests ursächlich behoben (105/105 grün, 0 Schwellen aufgeweicht) | ✅️ | `pl_lpc`, `psync_mod`, `psola_mix`, `psola_shift`, `package_d`, `package_e` |
| WP-105 | Klang- & bit-identische DSP-Entschlackung (`pl_poly_engine`, `pl_lpc`, `pl_instance`, −704 Zeilen) | ✅️ | `pl_poly_engine`, `pl_lpc`, `pl_instance` |
| WP-106 | Strukturelle DPF-UI-Aufteilung (9 `.cpp` + Internal-Header, 0 Warnungen) & DPF-first `Makefile` (`NN ?= 1`) | ✅️ | `hosts/dpf`, `Makefile` |
| WP-107 | Vollständiger JUCE-Ausbau (Submodul, Alt-Adapter/-UI/-Tests entfernt, `PL_WITH_DPF` Default `ON`, `ui_param_coverage` auf DPF `82/82`, Hilfe & State `0..6` komplettiert) | ✅️ | `CMakeLists.txt`, `Makefile`, `scripts/ci.sh`, `tests/ui_param_coverage.py`, `hosts/dpf`, `pl_instance` |
| WP-108 | Formant-Attack-Sweep & Glottis-Bypass-Knacks behoben (`−46 dBFS` Pausen-Freeze, `10,7 ms` qualifizierter Snap + `14 ms` Attack, 75-%-Rechtsfenster, `Cue-B hfRatio > 0,45`; `0 ms` Latenz, `0` Parameter) | ✅️ | `pl_lpc`, `pl_transient_bypass`, `lpc_attack_sweep_test` |
| WP-109 | Piano-Roll Vertikal-Zoom (diskrete Oktav-Stufen `1..4`/Full + Auto-Fit mit Min/Max-Grenzen & asymmetrischer Dämpfung, Dark-Lab-Kapsel, `Ctrl+Mausrad`, durchgängige Klaviatur-Abbildung & `uiPitchZoom`-State) | ✅️ | `DpfVizStage`, `PitchLabDpfUI`, `PitchLabDpfPlugin`, `dpf_viz_test` |
| WP-110 | `Voice Character` — Residual-Timbre-Shaping im Humanizer (Glottis-Tilt, bandbegrenzter Brust-Grit, dezentes Bass-Fry & Luftband-Hauch `2,0–6,5 kHz` + Pro-Stimme-Zufall über eigenen `vcRng`; `Preserve` & `Flat` auf allen 4 LPC-Motoren, Analyzer-Tilt-Fächer, `0 ms` Latenz, `83` Parameter) | ✅️ | `pl_voice_char`, `pl_humanize`, `pl_poly_engine`, `pl_poly_swap`, `pl_params`, `PitchLabDpfUIDeckHumanize`, `DpfVizStage`, `voice_character_test` |
| WP-111 | Speech-Grade Cepstrum-LPC Formant-Tracking, 850-Hz-Voicing-Guard & optionaler `+6,7 ms` Formant-Lookahead (fehlergesteuerte `30→1,0/1,5 ms` Glättung + adaptives `1024/2048`-Fenster, Up-Pitch ohne Tieftonkappe, faktor-exaktes WSOLA-Delay, `LowGuard` gegen ungepitchte Wortanfänge; `0 ms` Default, `84` Parameter) | ✅️ | `pl_lpc`, `pl_wsola`, `pl_transient_bypass`, `pl_poly_engine`, `pl_poly_swap`, `pl_voice_pool`, `pl_params`, `PitchLabDpfUIDeckCore`, `lpc_speech_formant_test` |
| WP-112 | Mehrstimmen-Pegelkopplung des Transienten-Bypass (`1/N`-Zischlaut-Fix) & klickfreier WSOLA-Unison-Phasen-Resync nach `Pitch Drift → 0 ct` (`10,7 ms` Überblendung vor `Voice Character`/LPC, UI-Hinweise; `0 ms` Latenz, `0` neue Parameter) | ✅️ | `pl_poly_engine`, `pl_wsola`, `PitchLabDpfUIDeckHumanize`, `PitchLabDpfUIHelp`, `unison_bypass_phase_test` |
| WP-113 | `Voice Character` im Phase Vocoder — Hybrid-Pfad (800-Hz-Spektral-Tilt per Kosinus-LUT + Pre-Formant-Luftband-Hauch `2,0–6,5 kHz` mit `kAir = 0,42` + Post-OLA-Grit/Fry mit 20-Hz-DC-Blocker & 2,5-kHz-Delta-LPF; Analyzer-Fächer & UI für alle 5 Motoren, `0 ms` Latenz, `0` neue Parameter) | ✅️ | `sparta_pitch_shift`, `pl_voice_char`, `pl_poly_engine`, `PitchLabDpfUIControls`, `PitchLabDpfUIDeckHumanize`, `DpfVizStage`, `voice_character_test`, `dpf_viz_test` |
| WP-114 | Audio Freeze / Spielbarer Vocal-Synth & Per-Voice-ADSR (`PL_Freeze` 8-s-Double-Buffer, Hold-to-Sample ≥ 180 ms über DAW-Param/UI/CC64/Freeze-CC, `Smooth Pad`/`Phase Loop`/`Ping-Pong` mit energie-exaktem `%`-Crossfade, Auto-Level, Live-Dry, `Pitch Follow` Frozen/Live In, Per-Voice-ADSR inkl. Pro-Slot-Retrigger in `MIDI Chord`/`Scale`, `Freeze & Env`-Deck mit 128-Bin-Waveform & `FRZ`-Piano-Roll-Linie; `0 ms` Latenz, `95` Parameter) | ✅️ | `pl_freeze`, `pl_voice_pool`, `pl_poly_engine`, `pl_poly_swap`, `pl_instance`, `pl_params`, `PitchLabDpfUIDeckFreeze`, `PitchLabDpfUIChrome`, `DpfVizStage`, `freeze_test`, `dpf_viz_test` |
| WP-115 | Harte Attacks, Zischlaut-Abfall, tiefes WSOLA-Downpitch & adaptiver Formant Spread (16-ms-Kaltstart-Rettung & Oktav-Gegenprüfung, Vollraten-Zischlaut-Cutoff, `Cue-A`-Rauschboden, adaptives WSOLA-Korn `< 0,40` mit `tsmWsum`-OLA, fehlergesteuerte `lpc_spec_warp`-EMA `25 → 3 ms` unter `Cepstrum LPC`; `0 ms` Latenz, `0` neue Parameter) | ✅️ | `pl_pitch_detect`, `pl_transient_bypass`, `pl_wsola`, `pl_lpc`, `hard_attack_deep_pitch_test` |
| WP-116 | Quick-Win-Paket: Audio-Freeze + `Auto AGC` Pegel-Isolation (`rawDry`-Referenz), 16-Stimmen `Custom Choir` (`harmonySlot9..16`, `95 → 103` Parameter, 2×4-`[-]`/`[+]`-Raster für alle 8 Kategorien, rollen-gruppiertes symmetrisches Panning) & `Pitch`/`Offset`-Halbtonrasterung (`1,0 st` / `Shift`/`Ctrl` `0,01 st`) | ✅️ | `pl_poly_engine`, `pl_harmony`, `pl_params`, `pl_instance`, `DpfUiStyle`, `PitchLabDpfUI*`, `freeze_test`, `harmony_test` |
| WP-117 | Direkteres `Scale`-Tracking & Attack-Overshoot-Fix (direkte Skalen-Voronoi-Zonen mit `65 %`/`70 %`-Schmitt-Hysterese für Classic + Choir, $df_0/dt$-Steigungs-Sperre mit `55 ms`-Kappe & kontinuierliches relatives Intervall-Tracking mit `≥ 25 ms`-Intervall-Portamento bei `Pitch Snap < 100 %`; `0 ms` Latenz, `0` neue Parameter) | ✅️ | `pl_harmony`, `harmony_test` |
| WP-118 | Einheitliches `Pitch Snap` & `Pitch Pull` über alle Modi (`MIDI Tracking` auf 2-Wege `Target Note`/`Fixed Root` reduziert, einheitliche `±0,65 st / 28 ms`-Hysterese + `Pitch Pull` in `MIDI Mono`/`Poly`, Umzug nach *Voices & Mix*), `uiSeq`-Telemetrie-Seqlock gegen Piano-Roll-Vibrato-Zacken (`WP-118b`) & paralleles `ctest` (`61 → 8 s`; `0 ms` Latenz, `103` Parameter unverändert) | ✅️ | `pl_poly_engine`, `pl_poly_swap`, `pl_instance`, `pl_params`, `PitchLabDpfUI*`, `Makefile`, `scripts/ci.sh`, `midi_expressivity_test` |
| WP-119 | Nahtloses Same-Note `NoteOff` → `NoteOn` Re-Attach in `MIDI Poly` (Einzelstimme & Unison `2x..Fill`, `15 ms` sample-genaues Fenster, nahtlose Per-Voice-ADSR-Fortsetzung ohne DSP-Reset/Priming/Humanizer-Retrigger + `RELEASING`-vor-`ACTIVE`-Steal-Priorität; `0 ms` Latenz, `103` Parameter & Baselines unverändert) | ✅️ | `pl_voice_pool`, `poly_test`, `voice_unison_test` |
| WP-120 | DAW- & Bitwig-Integrationspaket: Mono-Main + Sidechain-Aux-Bus (`Input 2` CLAP/VST3/LV2), formatunabhängige Offline-Bounce-Erkennung mit 60-Hz-Analyzer-Pause & Dark-Lab-Overlay (`memcmp`-bit-identisch) sowie Live-X11-Child-to-Parent-Resize-Sync gegen den Bitwig-Randbug (nach Phase-0-Messung; `0 ms` Latenz, `0` Core-/Parameter-Änderungen) | ✅️ | `PitchLabDpfPlugin`, `DpfOfflineDetector`, `DpfTelemetryBridge`, `DpfVizStage`, `PitchLabDpfUI*`, `DpfX11ResizeHelper`, `dpf_adapter_test`, `dpf_viz_test` |
| WP-121 | Gezielte Kern-Modularisierung (`pl_instance`, `pl_poly_engine`, `pl_poly_swap`, `pl_voice_pool`, `pl_lpc`), flacher `PL_EngineParams`-Vertrag (`AUDIT.md` P1.1), Zerlegung von `instance_process_chunk()` & Multi-Frontend-Build-Weiche (`-DPL_DPF_UI=lab\|minimal`, `hosts/dpf/{viz,ui_lab,ui_minimal}`; bit-identisch, `0 ms` Latenz, `0` Parameter-Änderungen, 111/111 Tests) | ✅️ | `pl_engine_params`, `pl_poly_swap*`, `pl_poly_engine*`, `pl_lpc*`, `pl_voice_pool*`, `pl_instance*`, `hosts/dpf/*`, `CMakeLists.txt`, `Makefile` |
