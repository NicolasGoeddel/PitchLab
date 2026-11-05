# Architektur-Review — PitchLab

- **Datum:** 2026-11-05
- **Status:** Review, keine Implementierung
- **Hinweis:** Alle Code-Verweise gelten gegen den Stand dieses Commits. Zeilenangaben
  wurden stichprobenartig (F1–F6 sowie alle CMake-Verweise vollständig) gegen die
  Dateien geprüft; siehe Abschnitt „Prüfvermerk / Korrekturen“.

**Legende:** FAKT = aus Code/Doku belegt, EMPFEHLUNG = Vorschlag.

---

## 1. Kurzprofil Ist-Architektur

Schichten: Host-/UI-Adapter = `PluginProcessor`
([`src/PluginProcessor.h`](../src/PluginProcessor.h:27)), `PluginEditor`
([`src/gui/PluginEditor.h`](../src/gui/PluginEditor.h:19)), beide JUCE. Eine eigene
Orchestrierungsschicht existiert nicht — sie steckt vollständig in `processBlock()`
([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:676), 584 Zeilen). DSP-Kern
`pl_dsp` (Engine, Codec, Voice-Pool, Poly-Engine, Poly-Swap, Gate, Carrier-Gain,
KissFFT) ist JUCE-frei. Analyse + MIDI liegen zusammen in einer Library `pl_analysis`.
Drittparteien: KissFFT, md_malloc (vendored). Die C-Module sind über `extern "C"`
gekapselt ([`src/dsp/pl_poly_engine.h`](../src/dsp/pl_poly_engine.h:16),
[`src/analysis/pl_pitch_detect.h`](../src/analysis/pl_pitch_detect.h:28)) — stärkste
Errungenschaft.

Threading: Audio-Thread `processBlock`
([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:676)); Message-Thread
`prepareToPlay`/State-Allokation ([`501`](../src/PluginProcessor.cpp:501),
[`1404`](../src/PluginProcessor.cpp:1404)); Message-Timer 50 ms für
`pitch_shifter_initCodec`, `pl_poly_swap_collect_garbage`, Latenz-Sync
([`280`](../src/PluginProcessor.cpp:280),
[`1361`](../src/PluginProcessor.cpp:1361)); UI-Timer 33 ms, ausschließlich atomare
Reads ([`src/gui/PluginEditor.cpp`](../src/gui/PluginEditor.cpp:242)); Parameter-Listener
([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:321)). Positiv: Re-Init nicht im
Audio-Thread, atomarer Swap mit Crossfade
([`src/dsp/pl_poly_swap.h`](../src/dsp/pl_poly_swap.h:4)), UI-Kommunikation atomar
([`src/PluginProcessor.h`](../src/PluginProcessor.h:159)).

Parameter: 19 Parameter in `createParameterLayout()`
([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:53)), gespiegelt an drei Stellen:
`parameterChanged()` ([`321`](../src/PluginProcessor.cpp:321)), `prepareToPlay()`
([`501`](../src/PluginProcessor.cpp:501)), `pushParametersToEngine()`
([`1261`](../src/PluginProcessor.cpp:1261)). Choice-Indizes sind impliziter Vertrag
zwischen Parameterdefinition ([`141`](../src/PluginProcessor.cpp:141)), Enum in
[`src/midi/pl_factor_resolver.h`](../src/midi/pl_factor_resolver.h:38), UI-Strings
([`src/gui/PluginEditor.cpp`](../src/gui/PluginEditor.cpp:130)) und Index-Offset (`+2`)
in [`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:434).

Audio/Poly: Ein gemeinsamer 128-Sample-Hop speist alle Stimmen; Plugin ist mono-intern
(`in[0]` auf alle Kanäle dupliziert)
([`src/dsp/pl_poly_engine.c`](../src/dsp/pl_poly_engine.c:635)). Alle 8 Stimmen werden in
`prepare` vollallokiert, unabhängig von `maxVoices`
([`src/dsp/pl_voice_pool.h`](../src/dsp/pl_voice_pool.h:5),
[`src/dsp/pl_voice_pool.c`](../src/dsp/pl_voice_pool.c:145)). Swap-Layer hält zwei
komplette Engine-Instanzen ([`src/dsp/pl_poly_swap.h`](../src/dsp/pl_poly_swap.h:4)).

Build/Test: `add_subdirectory(JUCE)` steht unbedingt vor den Core-Libraries
([`CMakeLists.txt`](../CMakeLists.txt:34)) — Core auch ohne JUCE nicht konfigurierbar.
Ein Plugin-Target mit festen Formaten `VST3 LV2 Standalone`
([`CMakeLists.txt`](../CMakeLists.txt:102), `FORMATS` in
[`114`](../CMakeLists.txt:114)). Tests hängen an Nachbar-Repos
(`../../SDKs/...`, `../../audio_plugins/...`)
([`tests/CMakeLists.txt`](../tests/CMakeLists.txt:16)) — nicht autark/CI-fähig, obwohl
[`README.md`](../README.md:443) den Repo-Split als Ziel nennt. Headless-C-Tests an
`ctest`; der einzige JUCE-nahe Test (`pl_vst3_param_probe`) ist nicht in `ctest`
([`tests/CMakeLists.txt`](../tests/CMakeLists.txt:295)).

---

## 2. Priorisierte Findings

- **F1 (P0): Orchestrierung liegt vollständig im JUCE-Wrapper.** Moduswahl,
  sample-genauer MIDI-Split, Gate-Logik, Carrier-Anwendung, MIDI-Out-Delay,
  Latenzmeldung als ein if/else-Geflecht in `processBlock`
  ([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:676), Verzweigung
  [`842`](../src/PluginProcessor.cpp:842)–[`1148`](../src/PluginProcessor.cpp:1148),
  Gate/Carrier [`1155`](../src/PluginProcessor.cpp:1155), Latenz
  [`1341`](../src/PluginProcessor.cpp:1341)-[`1359`](../src/PluginProcessor.cpp:1359)).
  1467 Zeilen, 19 Listener-Registrierungen doppelt (Ctor
  [`255`](../src/PluginProcessor.cpp:255), Dtor
  [`286`](../src/PluginProcessor.cpp:286)), 8 private Helfermethoden
  ([`src/PluginProcessor.h`](../src/PluginProcessor.h:89)-[`103`](../src/PluginProcessor.h:103),
  plus inline `isPolyMode()` in [`115`](../src/PluginProcessor.h:115)). EMPFEHLUNG:
  host-neutrale `pl_instance`-Schicht (C), `PluginProcessor` wird dünner Adapter.
- **F2 (P0): Parameter-Wahrheit dreifach dupliziert, IDs/Indizes implizite Verträge.**
  Drei Spiegelungspfade mit unterschiedlichem Code für dieselbe Semantik, z. B.
  `pitchSemitones` in [`373`](../src/PluginProcessor.cpp:373)-`374`,
  [`1266`](../src/PluginProcessor.cpp:1266)-`1267`,
  [`1309`](../src/PluginProcessor.cpp:1309)-`1310`. `fftSize`-Index→Enum-Mapping
  mehrfach unterschiedlich: [`434`](../src/PluginProcessor.cpp:434)-`436` (`idx+2`,
  `jlimit(2,5)`) vs. [`473`](../src/PluginProcessor.cpp:473)-`480` (`kOpts[]`) sowie
  in [`1269`](../src/PluginProcessor.cpp:1269)-`1275` (`getIndex()+2`). UI-Reihenfolge
  ist Semantik, nur per Kommentar abgesichert
  ([`src/gui/PluginEditor.cpp`](../src/gui/PluginEditor.cpp:128)-`131`). EMPFEHLUNG:
  Deskriptor-Tabelle `pl_params` als einzige Quelle; JUCE-Layout, UI-Strings und
  `docs/PARAMETERS.md` daraus generieren.
- **F3 (P0): „Routing" ist exklusiver Modus, kein Graph.** `pitchSource` ist ein
  einzelner Choice-Parameter ([`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:141)),
  der die Verarbeitung umschaltet; MIDI-Out hängt hart an `detector` (input_1)
  ([`810`](../src/PluginProcessor.cpp:810)-`834`). Neue Teilschaltungen als Sonderfälle
  ergänzt: Bend-Snap ([`939`](../src/PluginProcessor.cpp:939)-`948`),
  Gate-Sonderregel für REFERENCE ([`1157`](../src/PluginProcessor.cpp:1157)-`1159`),
  Carrier-Doppelanwendung per `if (!polyMode)` ausgeschlossen
  ([`1172`](../src/PluginProcessor.cpp:1172)). EMPFEHLUNG: explizites Routing-Modell mit
  Knoten/Kanten + Validierung; `pitchSource` bleibt Makro, das Kanten-Bits setzt
  (Migrationsmuster existiert:
  [`1418`](../src/PluginProcessor.cpp:1418)-`1452`).
- **F4 (P1): Rekonfiguration mit Allokation aus `parameterChanged` erreichbar.**
  `parameterChanged` ruft bei `fftSize`/`oversampling` direkt
  `requestPolyReconfigure()` → `pl_poly_swap_reconfigure()` (8 Engines)
  ([`433`](../src/PluginProcessor.cpp:433)-`446`,
  [`490`](../src/PluginProcessor.cpp:490)-`499`). Invariante „nur Message-Thread" nur im
  Kommentar ([`src/PluginProcessor.h`](../src/PluginProcessor.h:102)-`103`), nirgends
  erzwungen; JUCE ruft Listener auf dem setzenden Thread. EMPFEHLUNG: Command-Queue,
  Abarbeitung nur in `service()`; Audio-Thread sieht nur atomares Ziel.
- **F5 (P1): Datenrennen bei automatisierbaren Parametern (TSan-relevant).**
  `pl_poly_engine` speichert `dryWet`, `spread`, `carrierGain`, `glideMs`,
  `pitchOffsetSemis` als plain float/int
  ([`src/dsp/pl_poly_engine.c`](../src/dsp/pl_poly_engine.c:44)-`58`) und schreibt sie
  in Settern ohne Atomik ([`392`](../src/dsp/pl_poly_engine.c:392)-`499`); gelesen im
  Sample-Loop ([`663`](../src/dsp/pl_poly_engine.c:663),
  [`720`](../src/dsp/pl_poly_engine.c:720)). Diese Parameter sind automatisierbar
  (`dryWet`/`spread`/`carrierLevel` in
  [`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:182)-`207`, `glideMs` in
  `155`-`165`, `pitchSemitones` in `59`-`66`). EMPFEHLUNG: Block-Snapshot — Adapter
  schreibt in `_Atomic`-Cache, `process()` liest einmal pro Block in lokale Kopien.
- **F6 (P1): APVTS-Lookups im Audio-Callback.** `parameters.getRawParameterValue("...")`
  pro Block, u. a. [`812`](../src/PluginProcessor.cpp:812),
  [`1083`](../src/PluginProcessor.cpp:1083) (via `readPitchSemitones`, definiert in
  [`23`](../src/PluginProcessor.cpp:23)), [`1174`](../src/PluginProcessor.cpp:1174).
  EMPFEHLUNG: Raw-Pointer in `prepareToPlay` cachen bzw. auf `pl_params`-Snapshot
  umstellen. *(Korrektur: der ursprünglich zusätzlich genannte Verweis `462` liegt in
  `applyPitchSourceTarget()` und damit im Message-Thread, nicht im Audio-Callback;
  siehe Prüfvermerk.)*
- **F7 (P1): Analyse-Fan-out über veränderlichen Member-Zustand.**
  `lastDetF0`/`lastDetVoiced` als Klassenzustand, im Audio-Thread geschrieben, an
  Poly-Engine weitergereicht
  ([`src/PluginProcessor.h`](../src/PluginProcessor.h:113)-`114`,
  [`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:801)-`802`,
  `839`-`840`). Zwei vollständige Detektor-Instanzen laufen parallel, dreimal separat
  konfiguriert ([`243`](../src/PluginProcessor.cpp:243)-`245`,
  `324`-`340`, `583`-`590`). EMPFEHLUNG: Analyse-Ergebnis als explizite Struktur
  `PL_AnalysisFrame` an eine Routing-Schicht; Detektor-Konfiguration zentral aus
  `pl_params`.
- **F8 (P1): Speicher-/CPU-Footprint der Poly-Architektur.** Allokationen pro Stimme
  bei FFT 4096/Stereo in
  [`src/dsp/sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c:128)-`143`
  (`gFFTworksp_*`, `gOutputAccum` mit 2·N, `gSynFreqW`/`gSumPhase` als double).
  Überschlag (keine Messung): ca. 0,5 MB pro Stimme, ca. 4 MB pro Engine, ca. 8 MB für
  den Swap-Layer im Peak, plus Dry-Ring
  ([`src/dsp/pl_poly_engine.c`](../src/dsp/pl_poly_engine.c:327)-`332`) und Mono-Codec.
  Bei `maxVoices = 1` wird trotzdem alles allokiert. EMPFEHLUNG: Lazy-Allokation ab
  `maxVoices` + konfigurierbares `PL_MAX_VOICES`; Speicherbudget je Stimme vor
  Formant-Feature festlegen.
- **F9 (P2): Build-Targets verhindern CLAP und unabhängiges Testen.** Siehe 1.
  Zusätzlich enthält `pl_analysis` die MIDI-Module
  ([`CMakeLists.txt`](../CMakeLists.txt:72)-`79`) — Name irreführend. EMPFEHLUNG:
  Targets `pl_core` (host-neutral), `pl_dsp`, `pl_analysis`, `pl_midi`; Optionen
  `PL_WITH_JUCE`, `PL_WITH_DPF`, `PL_FORMATS`, `PL_BUILD_AB_NULL_TEST`.
- **F10 (P2): SAF-Dialekt und Namensinkonsistenz im Kern.**
  [`src/dsp/pl_compat.h`](../src/dsp/pl_compat.h:54)-`67` definiert
  `SAF_MIN/SAF_CLAMP/SAF_PI`, `MAX_NUM_CHANNELS`;
  [`129`](../src/dsp/pl_compat.h:129)-`135` zieht `md_malloc.h` + `pl_fft.h` als
  Umbrella. Öffentliche Symbole ohne `pl_`-Präfix: `pitch_shifter_*`
  ([`src/dsp/pitch_shifter_codec.h`](../src/dsp/pitch_shifter_codec.h:107)),
  `sparta_pitchShift_*`
  ([`src/dsp/sparta_pitch_shift.h`](../src/dsp/sparta_pitch_shift.h:56)). EMPFEHLUNG:
  `pl_types.h` von FFT/Allokator trennen; Rename-Pass nach dem A/B-Null-Test, rein
  mechanisch.
- **F11 (P2): Riskante Stellen nicht testbar.** Getestet werden nur C-Module; die Logik
  mit den dokumentierten Fehlern (Carrier nur im Poly-Pfad, Bend im Monopfad, Gate)
  liegt in `processBlock` ohne host-neutralen Test; Regressionstests R1/B1–B5 prüfen
  nur C-Bausteine ([`tests/CMakeLists.txt`](../tests/CMakeLists.txt:240)-`248`).
  EMPFEHLUNG: nach F1 dieselben Szenarien gegen `pl_instance` fahren, Blockgrößen
  1/64/512/1024, Event-Offsets.
- **F12 (P2): Dokumentationsdrift, teils widersprüchlich.**
  [`docs/PARAMETERS.md`](PARAMETERS.md:202)-`208` behauptet gemeldete Latenz 3200 und
  offenen Audit; Code liefert `FRAME_SIZE + fftSize`
  ([`src/dsp/pitch_shifter_codec.c`](../src/dsp/pitch_shifter_codec.c:953)-`983`),
  [`README.md`](../README.md:234) und [`docs/STATUS.md`](STATUS.md:150) dokumentieren
  korrekt 4224. [`docs/STATUS.md`](STATUS.md:394) nennt weiterhin 3200
  (128 FIFO + 4096 − 1024) im P6-Abschnitt.
  [`docs/SIGNAL_PATHS.md`](SIGNAL_PATHS.md:67), `:93`, `:122`-`123` führen
  `refOctaveOffset`/`refSemitoneOffset`, die in `createParameterLayout()` nicht
  existieren (in der Tabelle als „nicht implementiert" markiert). EMPFEHLUNG:
  `PARAMETERS.md`/`SIGNAL_PATHS.md` generieren; Latenz nur an einer Stelle.
- **F13 (P3): Stille Truncation bei Event-Puffern.** Feste Arrays mit `break` ohne
  Diagnose: MIDI-Out 8 Events ([`822`](../src/PluginProcessor.cpp:822)-`830`), MIDI-In
  64 ([`851`](../src/PluginProcessor.cpp:851)-`891`), Poly 64
  ([`902`](../src/PluginProcessor.cpp:902)-`933`). EMPFEHLUNG: Zähler +
  `uiDroppedEvents` oder Chunk-Verarbeitung.
- **F14 (P3): Kanalwechsel aus dem Audio-Thread angestoßen.**
  `pitch_shifter_setNumChannels()` in `processBlock`
  ([`713`](../src/PluginProcessor.cpp:713)-`717`), Re-Init im Timer
  ([`1366`](../src/PluginProcessor.cpp:1366)). EMPFEHLUNG: als Request→service
  modellieren (Queue aus F4).
- **F15 (P3): Nicht automatisierbare Schalter blockieren Routing-Automation.**
  `pitchSource`, `pitchReference`, `fftSize`, `oversampling`, `maxVoices`, `voiceMix`
  sind `withAutomatable(false)`
  ([`73`](../src/PluginProcessor.cpp:73), `80`, `146`, `153`, `173`, `180`). Für
  Feature (b) Produktentscheidung: Routing-Bits nicht automatisierbar belassen (ändern
  Topologie/Latenz), Bedienbarkeit über Szenen/Makros mit geglättetem Crossfade.

---

## 3. Feature-Readiness

### a) Distrho Plugin Framework / CLAP — nicht bereit, aber gut vorbereitet

C-Module bereits host-neutral; es fehlt alles darüber. Blocker → nötiger Umbau:

- Orchestrierung im JUCE-Objekt (`processBlock`) → `pl_instance` (F1).
- Parameter-API `AudioProcessorValueTreeState` → `pl_params`-Deskriptor (F2).
- State als JUCE-XML + `JucePlugin_*` (`getStateInformation` bei
  [`1393`](../src/PluginProcessor.cpp:1393), `createPluginFilter` bei
  [`1463`](../src/PluginProcessor.cpp:1463)) → `pl_instance_state_save/load` mit eigenem
  Schema.
- Build koppelt JUCE an alles ([`CMakeLists.txt`](../CMakeLists.txt:34),
  [`102`](../CMakeLists.txt:102)) → `PL_WITH_JUCE`/`PL_WITH_DPF`, getrennte
  Format-Targets (F9).
- UI ist JUCE-Component + Attachments
  ([`src/gui/PluginEditor.cpp`](../src/gui/PluginEditor.cpp:213)-`231`) → deklaratives
  UI-Modell mit zwei Renderern.
- Test-Abhängigkeit auf SAF/SPARTA
  ([`tests/CMakeLists.txt`](../tests/CMakeLists.txt:16)-`25`) → Option
  `PL_BUILD_AB_NULL_TEST`.

EMPFEHLUNG: DPF-Adapter `hosts/dpf/Plugin.cpp` nur `init/render`, delegiert an
`pl_instance`; UI zunächst generisch. Wichtig: DPF bringt CLAP mit — die Aussage
„JUCE 8.0.12 kann kein CLAP" ([`Makefile`](../Makefile:13), [`README.md`](../README.md:320))
ist obsolet und muss korrigiert werden (als Notiz vermerkt; README/Makefile in diesem
Task bewusst nicht geändert).

### b) UI mit Signalpfad-Darstellung und manuellem Routing — nicht bereit, Modellschicht fehlt vollständig

Blocker: kein Routing-Graph (`pitchSource`,
[`src/PluginProcessor.cpp`](../src/PluginProcessor.cpp:141), Verzweigung
[`842`](../src/PluginProcessor.cpp:842)-`1148`); Kanten hart verdrahtet (MIDI-Out immer
aus input_1, [`810`](../src/PluginProcessor.cpp:810)-`834`); Sonderfälle statt Modell
([`939`](../src/PluginProcessor.cpp:939)-`948`, `1157`-`1159`, `1172`);
`SIGNAL_PATHS.md` beschreibt nicht existierende Parameter
([`docs/SIGNAL_PATHS.md`](SIGNAL_PATHS.md:122)-`123`); keine Validierung/Persistenz der
Topologie (`setStateInformation` bei
[`1404`](../src/PluginProcessor.cpp:1404) kennt nur Parameter).

EMPFEHLUNG Modell: Knoten `input1`, `input2`, `detector1`, `detector2`, `refTrack`,
`midiIn`, `resolver`, `polyEngine`, `engine`, `gate`, `carrier`, `midiOut`; Kanten als
Bitmaske. Regeln: azyklisch, genau eine Faktorquelle pro Engine, Gate nur aus
Notenquelle, `input2` niemals audio-seitig. Persistenz: `routingSchema` + Bitmaske im
ValueTree; `pitchSource` wird Makro über kanonische Kantenmenge (Muster:
[`1418`](../src/PluginProcessor.cpp:1418)-`1452`); `SIGNAL_PATHS.md` aus dem Graphen
generieren.

### c) Formant-Erhaltung (Cepstrum/LPC) — gut machbar

Der Phasen-Vocoder hat pro Frame bereits Magnitude/Phase (`gAnaMagn`, `gAnaFreq`) und
mappt Bins über die Faktor-Achse
([`src/dsp/sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c:264)-`350`); ein
Spektral-Envelope-Verfahren setzt im gleichen Frame an → keine zusätzliche Latenz. Ein
nachgelagerter Zeitbereichsfilter würde Latenz und Phasenprobleme addieren — davon
abzuraten. Wegen mono-internem Input
([`src/dsp/pl_poly_engine.c`](../src/dsp/pl_poly_engine.c:635)-`646`) kann die
Eingangs-Hüllkurve einmal pro Hop berechnet und von allen Stimmen genutzt werden.

Empfehlung: Einfügepunkt in `sparta_pitchShift_apply` zwischen Analyse und Synthese; LPC
Ordnung 16–24 (Levinson-Durbin) oder Cepstrum mit Lifter 20–40 (billiger, LPC präziser
bei tiefen Formanten); Puffer ca. 2049 Floats + Lifter/AR-Koeffizienten je Stimme ⇒ ca.
8–16 KB/Stimme (Rechnung, keine Messung); nur pro Hop, keine Allokation,
Denormal-Schutz, deterministisch (T7 bit-identisch); neues Modul `pl_formant` in
`src/dsp` (nicht `src/analysis`, vgl. [`CMakeLists.txt`](../CMakeLists.txt:72)); Parameter
`formantMode` (off/LPC/Cepstrum) + `formantStrength`, Default off; Tests: Null-Test
bit-identisch, Formant-Peak-Erhalt (±7 Halbtöne, synthetischer Vokal), Determinismus,
CPU-Bench mit 8 Stimmen, Sanitizer im Lifecycle-Test.

---

## 4. Zielarchitektur

Schichten: `pl_core` (C11, host-neutral: `pl_instance`, `pl_params`, `pl_routing`,
`pl_state`) ← Adapter `hosts/juce` (VST3/LV2/Standalone) und `hosts/dpf`
(CLAP/LV2/VST3); darunter die DSP-Module `pl_dsp`, `pl_analysis`, `pl_midi`; dazu
`ui/model` als von beiden UIs konsumierte Beschreibung.

Verzeichnisvorschlag: `core/include/pl/` (öffentliche C-API), `core/src/`
(`instance.c`, `params.c`, `routing.c`, `state.c`), `core/dsp/`, `core/analysis/`,
`core/midi/`, `hosts/juce/`, `hosts/dpf/`, `ui/model/`, `tests/`, `tools/` (CLI-Harness
für CI ohne Host), `third_party/`.

C-API-Skizze:

```c
/* pl_params.h */
typedef enum { PL_PARAM_FLOAT, PL_PARAM_INT, PL_PARAM_BOOL, PL_PARAM_CHOICE } PL_ParamType;

typedef struct {
    const char*  id;          /* stabile ID, niemals umbenennen ohne Migration */
    const char*  label;
    PL_ParamType type;
    double       min, max, def, step;
    int          automatable;
    const char* const* choices;
    int          nChoices;
    const char*  unit;
    const char*  doc;
} PL_ParamDesc;

/* Liefert alle Deskriptoren; *count wird gesetzt. */
const PL_ParamDesc* pl_params_all(int* count);

/* pl_instance.h */
typedef struct PL_Instance PL_Instance;

PL_Instance* pl_instance_create(void);
void         pl_instance_destroy(PL_Instance*);

void pl_instance_prepare(PL_Instance*, double sampleRate, int maxBlock, int nIn, int nOut);

/* thread-safe (Message-Thread/UI) */
void pl_instance_set_param(PL_Instance*, const char* id, double value);

/* Snapshot fuer den Audio-Thread (aus dem Adapter pro Block aufgerufen) */
void pl_instance_set_param_block(PL_Instance*, const PL_ParamDesc* const* ids, const double* values, int n);

void pl_instance_process(PL_Instance*,
                         const float* const* in, float* const* out,
                         int nIn, int nOut, int nSamples,
                         const PL_MidiInEvent* inEv, int nInEv,
                         PL_MidiEvent* outEv, int maxOutEv, int* nOutEv);

int  pl_instance_latency(const PL_Instance*);
void pl_instance_service(PL_Instance*);            /* Message-Thread: Reconfig, GC */

int  pl_instance_state_save(const PL_Instance*, void** data, int* size);
int  pl_instance_state_load(PL_Instance*, const void* data, int size);
```

---

## 5. Migrationsreihenfolge

Gate für jeden Schritt: `make test` grün + A/B-Null-Test bit-identisch
([`tests/CMakeLists.txt`](../tests/CMakeLists.txt:71)-`87`).

1. **Guardrails:** A/B-Null + Determinismus als Pflicht-Gate dokumentieren;
   `ui_param_coverage` um Range/Default/automatable erweitern. (Risiko niedrig)
2. **Build entkoppeln:** Targets `pl_core`/`pl_dsp`/`pl_analysis`/`pl_midi`, Optionen
   `PL_WITH_JUCE`, `PL_BUILD_AB_NULL_TEST`; `add_subdirectory(JUCE)` hinter die Option.
   (niedrig)
3. **`pl_params`-Deskriptor** einführen; JUCE-Layout, UI-Strings, `PARAMETERS.md` daraus
   generieren. (mittel — IDs/Reihenfolge dürfen sich nicht ändern, Nachweis über
   `vst3_param_probe`)
4. **`pl_instance` extrahieren** (1:1 aus `processBlock`, inkl. State-Migration).
   (hoch)
5. **RT-Härtung:** Param-Snapshot pro Block, atomare/doppelgepufferte Setter,
   `reconfigure`-Queue, Latenz-Hoheit in `pl_instance`; TSan-Lauf. (mittel)
6. **`pl_routing`** + Migration `pitchSource`→Kantenmenge; `SIGNAL_PATHS.md` generieren;
   UI-Schalter im JUCE-Editor — vor dem zweiten Adapter. (mittel–hoch)
7. **Formant-Stage** (`pl_formant`, Default off). (mittel, Numerik)
8. **DPF-Adapter** (CLAP/LV2/VST3) gegen `pl_instance`, zunächst ohne eigene UI; setzt
   2–5 voraus. (mittel)
9. **Cleanup:** SAF-Dialekt in `pl_types.h`, `pl_`-Präfix-Rename, `pl_analysis`/`pl_midi`
   trennen, 3200-Reste entfernen. (niedrig)

Logik: erst host-neutral machen (2–5), dann die Features, die Parameter-/Routing-
Oberfläche ändern (6, 7), zuletzt der zweite Host-Adapter (8).

---

## 6. Offene Entscheidungen

1. Routing-Automation: Schalter nicht automatisierbar lassen (Empfehlung) oder
   Szenen-Makros mit Crossfade?
2. Formant-Verfahren: Cepstrum zuerst (Empfehlung), LPC als Option.
3. DPF-UI: generische DPF-UI zuerst oder direkt Port des JUCE-Editors?
4. Voice-Allokation: Lazy-Allokation ab `maxVoices` (spart ca. 4 MB) — akzeptabel, wenn
   ein `maxVoices`-Wechsel kurz aussetzt?

---

## Prüfvermerk / Korrekturen

Geprüft gegen den Stand dieses Commits: alle CMake-Verweise sowie die Findings F1–F6
vollständig, F7–F15 stichprobenartig.

**Korrigierte Zeilen-/Faktenverweise:**

- **F1:** „15 private Helfer" → tatsächlich **8 private Methoden**
  ([`src/PluginProcessor.h`](../src/PluginProcessor.h:89)-`103`) plus inline
  `isPolyMode()` ([`115`](../src/PluginProcessor.h:115)). Kernaussage unverändert.
- **F2:** Das `fftSize`-Index→Enum-Mapping existiert **dreifach**, nicht zweifach:
  zusätzlich in [`1269`](../src/PluginProcessor.cpp:1269)-`1275`.
- **F5:** Automatisierbarkeits-Beleg ergänzt: `glideMs` in `155`-`165`,
  `pitchSemitones` in `59`-`66` (die zitierten `182`-`207` deckten nur
  `dryWet`/`spread`/`carrierLevel` ab).
- **F6:** Verweis `462` entfernt aus der Audio-Thread-Liste — er liegt in
  `applyPitchSourceTarget()` (Message-Thread). Die übrigen Verweise (`812`, `1083`,
  `1174`) sind im Audio-Callback bestätigt.
- **CMake-Verweise:** `add_subdirectory(JUCE)` = Zeile 34; `FORMATS` = Zeile 114;
  `pl_analysis` (inkl. MIDI) = 72–79; Test-Abhängigkeiten = 16–25; `pl_vst3_param_probe`
  = 295–317; `ab_null` = 71–87; Regressionstests = 240–248 — **alle bestätigt.**
- **Doku-Verweise:** `PARAMETERS.md` 202–208, `STATUS.md` 150–156 und 394,
  `SIGNAL_PATHS.md` 67/93/122–123 — **alle bestätigt.**

**Als „nicht bestätigt" markierte Findings:** keine. Alle Findings F1–F15 sind in der
Sache bestätigt; die oben genannten Punkte sind Präzisierungen, keine Widerlegungen.
