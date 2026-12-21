# PitchLab — Parametertabelle & MIDI-CC-Aufräumen

**Stand:** nach Task „Parameter-Tabelle aufräumen“ (Repo-eigener Stand nach 0.9.0)

## 1. Woher kamen die 2080 `MIDI CC <kanal>|<controller>`-Parameter?

Diese Parameter stammen **nicht** aus dem Projektcode, sondern aus der
MIDI-CC-Emulation des **JUCE-VST3-Wrappers**:

| Ort | Datei | Zeilen |
|---|---|---|
| Emission der Parameter | `SDKs/JUCE/modules/juce_audio_plugin_client/juce_audio_plugin_client_VST3.cpp` | **1777–1792** (`initialiseMidiControllerMappings()`) |
| Aktivierung (Default) | dieselbe Datei | **103–107** (`#ifndef JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS` → `#define … 1`, wenn `JucePlugin_WantsMidiInput`) |
| Aufruf im Init | dieselbe Datei | **1766–1771** |
| Parameter→MIDI-Rückweg | dieselbe Datei | **3643–3653** (vollständig über das Makro ausgeklammert) |
| MIDI-Controller-Zuweisung | dieselbe Datei | **1257–1268** (`getMidiControllerAssignment`) |

Die Schleife lauert über `numMIDIChannels = 16` Kanäle und
`Vst::kCountCtrlNumber = 130` Controller → **16 × 130 = 2080** zusätzliche
VST3-Parameter. (Die Task nennt „16 × 128 = 2048“; die tatsächlich vom
VST3-SDK gemeldete Controller-Anzahl ist 130.)

`AudioProcessor::getParameters()` (die JUCE-Prozessor-Ebene) enthält diese
Parameter **nie** — sie werden ausschließlich im VST3-`IEditController` des
Wrappers angelegt und sind damit **host-seitig** (z. B. in Carla) sichtbar.
Deshalb ist die belastbare Messgröße die Parameterliste einer geladenen
VST3-Instanz (siehe Probe unten).

## 2. Entfernung

In [`CMakeLists.txt`](../CMakeLists.txt) am Plugin-Target:

```cmake
target_compile_definitions(pitchlab PUBLIC
    …
    JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS=0
)
```

Damit werden `initialiseMidiControllerMappings()` sowie alle zugehörigen
Codepfade (`#if JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS`) vollständig
herauskompiliert. Es entstehen **keine** projektsetigen Callbacks/Listener,
die verwaist zurückbleiben — die entfernten Parameter hatten ausschließlich
Wrapper-interne Listener. Der MIDI-Pfad des Plugins (MIDI-In/Out,
`pl_midi_*`, Latenzausgleich) ist davon unberührt.

## 3. Nachweis vorher/nachher

Probe: [`tests/vst3_param_probe.cpp`](../tests/vst3_param_probe.cpp) lädt das
gebaute VST3-Artefakt über den JUCE-Host-Wrapper (`VST3PluginFormat`) und
zählt `getParameters()`.

```
BEFORE (build-p7-prod, CC-Emulation aktiv)
  Parameter total : 2096
  davon MIDI CC    : 2080

AFTER  (nach JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS=0)
  Parameter total : 16
  davon MIDI CC    : 0

NACH Carrier-Level-Ergaenzung (Mixer-Task)
  Parameter total : 17
  davon MIDI CC    : 0

NACH fixedReferenceNote (Attack-/Referenz-Task)
  Parameter total : 18   (17 + fixedReferenceNote; exkl. Bypass)
  davon MIDI CC    : 0
```

Die verbleibenden Parameter sind die **echten Plugin-Parameter** aus
`createParameterLayout()` (aktuell **46** Deskriptor-Parameter; der frühere
`carrierLevel` wurde mit WP-25 entfernt) plus der von JUCE/VST3 automatisch
ergänzte Bypass-Parameter.

## 4. Pitch-Parameter als Halbtöne (`pitchSemitones`)

Der frühere Faktor-Parameter `pitch` (0.25 … 4.0) heißt jetzt
**`pitchSemitones`**:

| Eigenschaft | Wert |
|---|---|
| Bereich | −24.0 … +24.0 Halbtöne |
| Schrittweite | 0.01 |
| Default | 0.0 (neutral) |
| Automatisierbar | ja (Engine-Glättung 80 ms) |
| String-Format | `+7.00 st` / `-12.00 st` (`juce::AudioParameterFloat`-Textformatierung) |

Intern wird daraus der Engine-Faktor `2^(semitones/12)` gebildet und auf
0.25 … 16.0 begrenzt (das entspricht −24 … +48 Halbtönen inkl. MIDI/Offset-Kette;
der Regler `pitchSemitones` selbst bleibt bei −24 … +24 Halbtönen):

- **FREE:** Faktor = `pl_semitones_to_factor(pitchSemitones)`.
- **MIDI_MONO:** Basis-Faktor aus der gespielten Note, danach globaler Offset
  `pl_factor_apply_semitones_offset(base, pitchSemitones)`.
- **MIDI_POLY:** alle klingenden Noten erhalten denselben Halbton-Offset
  (`pl_poly_engine_set_pitch_offset_semitones`).

Die Engine-API (`sparta_pitchShift_*`) bleibt unverändert faktor-basiert.

### Weitere String-Formate (Host-Anzeige)

| Parameter | Format |
|---|---|
| `glideMs` | `0.0 ms` / `80.0 ms` |
| `a4` | `440.0 Hz` |
| `bendRange` | `2 st` (MIDI Out Bend) |
| `pitchWheelRange` | `2 st` (Pitch-Wheel Range, `0` = Aus) |
| `velocityDepth` | `0 %` |
| `modDepthCents` | `50 ct` |

### Betroffene Dateien

| Datei | Änderung |
|---|---|
| `src/PluginProcessor.cpp` | Parameterdefinition/Umbennennung, String-Formate, Halbton-Umrechnung in FREE/MIDI_MONO, Poly-Offset |
| `src/dsp/pl_poly_engine.h/.c` | `pl_poly_engine_set_pitch_offset_semitones`, Notenfaktor mit Offset |
| `src/midi/pl_factor_resolver.h/.c` | `pl_semitones_to_factor`, `pl_factor_apply_semitones_offset` |
| `src/gui/PluginEditor.cpp` | Label „Pitch (semitones)“, Slider-Anzeige mit Vorzeichen/zwei Dezimalstellen |
| `tests/semitones_test.c` | J1–J4: 12→2.0, −12→0.5, 0→1.0, Clamp bei ±24, MIDI-Kombi |
| `scripts/patch_lv2_units.py` + `CMakeLists.txt` | LV2-`dsp.ttl`: `units:unit units:semitone12TET` |

### LV2-`dsp.ttl`

```
plug:pitchSemitones
	a lv2:Parameter ;
	rdfs:label "Pitch (semitones)" ;
	rdfs:range atom:Float ;
	units:unit units:semitone12TET ;
	lv2:default 0 ;
	lv2:minimum -24 ;
	lv2:maximum 24 .
```

## 4a. Glide: „Start sofort / Wechsel geglättet“

`glideMs` reicht jetzt von **0 … 300 ms** (`0` = Glide aus). Die Glättung
wirkt **nicht** beim Start einer Stimme, sondern nur bei Wechseln:

| Fall | Verhalten |
|---|---|
| **Start einer frischen Stimme** (frei gewordene Stimme im Poly-Pool) | Faktor wird **sofort** per Engine-Snap (`sparta_pitchShift_resetFactor`) gesetzt. Die 85-ms-Warmup-**Amplituden**blende bleibt (klickfrei), beeinflusst aber die Tonhöhe **nicht**. |
| **Legato-Wechsel** auf einer gehaltenen Stimme | Glide über `glideMs` |
| **Stimmen-Steal** (neue Note übernimmt klingende Stimme) | Glide über `glideMs` |
| **Referenz-/Detektions-Nachführung** | Glide über `glideMs` |
| **`pitchSemitones`-Offset** während gehaltener Töne | Glide über `glideMs` |
| `glideMs = 0` | durchgehend **keine** Glättung — sofortiger Sprung (auch Legato/Steal) |

**Umsetzung:** In [`pl_voice_pool_note_on()`](../src/dsp/pl_voice_pool.c)
wird nur im Zweig „freie Stimme“ `sparta_pitchShift_resetFactor()` aufgerufen;
die Zweige „gleiche Note“ (Faktor-Update), „Steal“ und der Offset-/Referenz-
Nachzug laufen unverändert über die Engine-Glättung.

## 5. Dry/Wet-Mixer (`PL_Mix`)

> **Historischer Hinweis (WP-25 / Paket M):** Der frühere Parameter `carrierLevel` und
> die Carrier-Stimme (Stimme 0) wurden vollständig entfernt. Es gibt keine
> Sonderstimme mehr; `maxVoices` ist die **Anzahl klingender Noten 1..16**
> (seit Paket M; zuvor 1..8).
> `pl_carrier_gain.*` sowie `pl_poly_engine_set_carrier_level_db()` existieren
> nicht mehr.

Seit WP-26 läuft in **allen vier Modi** dieselbe Mischstufe `PL_Mix`
(`out = dry·(1−w) + wet·gate·w`).

- **`dryWet`:** `0 %` = nur Dry (Original), `100 %` = nur Wet
  (pitch-verschoben), Zwischenwerte mischen linear; geglättet mit τ = 20 ms.
  Der Wert wirkt in `FREE`, `REFERENCE`, `MIDI_MONO` und `MIDI_POLY`.
- **Dry wird nie gemutet:** Der Dry-Zweig ist vom Gate unabhängig und kommt
  1:1 (latenzausgeglichen) auf beiden Kanälen durch. Auch ohne gehaltene Note
  bleibt bei `dryWet < 100` das trockene Original hörbar.
- **Gate nur auf Wet:** `FREE` = offen, `REFERENCE` = `voiced`,
  `MIDI_MONO`/`MIDI_POLY` = Note gehalten (inkl. Sustain). Das Gate ist ein
  10-ms-Fade und ändert die Latenz nicht.
- **Limiter:** Peak-Limiter −0,3 dBFS am Ausgang (in `PL_Mix`).

### Dry-Pfad / Latenzkompensation

Der Dry-Zweig läuft über einen Ringpuffer in `PL_Mix` (für alle Modi). Er wird
mit dem **echten Eingangssample** beschrieben (nicht mit dem Ausgang — sonst
Feedback/Loop bei In-Place-Verarbeitung) und um die **tatsächliche
Wet-Gruppenlaufzeit** verzögert, damit Dry und Wet phasenrichtig stehen.

> **Hinweis Latenz (Stand WP-01):** Die *gemeldete* Latenz
> (`pitch_shifter_getProcessingDelay` bzw. `pl_poly_engine_get_latency`) ist
> die *tatsächliche* Gruppenlaufzeit **FRAME + FFT** (osamp-unabhängig):
> 1024 → 1152, 2048 → 2176, 4096 → 4224, 8192 → 8320. Die frühere Formel
> „FRAME + FFT − FFT/osamp“ (Default 3200) unterschlug `stepSize` und ist
> ersetzt. Der Dry-Ring ist auf dieselbe Laufzeit dimensioniert (X1/X3).
> Golden-Referenz:
> [`tests/baseline/latency_matrix.txt`](../tests/baseline/latency_matrix.txt).

---

## 5a. Spread/Panning und Dual-Input

### Panning nach Tonhöhe (`spread`)

Die Pan-Position richtet sich nach der **Tonhöhe** der Stimme (nicht nach der
Stimmen-ID). Maßgeblich ist der Halbton-Abstand
`s = 12 · log2(factor)`; da alle Stimmen dasselbe Eingangssignal shiften, ist
`s` ein direktes, musikalisches (gleichmäßiges) Tonhöhenmaß.

- **`spread = 0 %`:** alle Stimmen mittig (`0.7071 / 0.7071`), L und R
  **bit-identisch**.
- **`spread = 100 %`:** tiefster klingender Ton ganz **links**, höchster ganz
  **rechts**, dazwischen **linear in Halbtönen**:
  `pos = 2·(s − s_min)/(s_max − s_min) − 1`, dann `pos·spread`,
  Equal-Power: `L = cos((pos+1)·π/4)`, `R = sin((pos+1)·π/4)`.
- **Zwischenwerte** skalieren die Auslenkung proportional.
- **Nur eine klingende Stimme:** mittig (keine Spreizung).
- **Alle Stimmen sind gleichberechtigte Noten:** es gibt keinen
  Carrier-Sonderfall mehr (Carrier mit WP-25 entfernt).
- **Glättung** der Pan-Gains mit **τ ≈ 100 ms**: Beim Hinzukommen/Wegfallen
  eines Tons springen die übrigen Stimmen nicht (der Akkord „wandert“ nicht).
- **Mono-Ausgang (1 Kanal):** `spread` ohne Wirkung.
- **Berechnung** pro Block in
  [`refresh_pans()`](../src/dsp/pl_poly_engine.c); die Glättung läuft
  sampleweise in [`pl_voice_pool_tick()`](../src/dsp/pl_voice_pool.c).

### `input_2` ist ausschließlich Steuersignal

Das Plugin ist **mono-intern**. Audio-seitig wird **nur `input_1` (Kanal 0)**
verarbeitet und auf beide Ausgänge dupliziert. `input_2` (Kanal 1) dient
ausschließlich der Referenz-Tonhöhenanalyse und kann **nie** im Ausgang
erscheinen:

- Poly-Pfad: [`pl_poly_engine_process()`](../src/dsp/pl_poly_engine.c) lädt
  `inFIFO[ch] = in[0]` für alle internen Kanäle.
- Codec-Pfad (FREE/MIDI_MONO): [`PluginProcessor.cpp`](../src/PluginProcessor.cpp)
  speist nur `data[0]` als Eingang in alle Codec-Kanäle.
- Der Hauptdetektor verarbeitet ebenfalls **nur `input_1`**.

**Nur `input_2` belegt:** Da `input_1` still ist, ist der **Ausgang still**
(kein Durchreichen, kein Rauschen).

---

## 5b. Pitch-Bend (Pitch-Wheel) aus MIDI-In, Velocity Depth, Mod-Wheel & Aftertouch (Paket M)

Pitch-Bend-Events vom MIDI-Eingang (14 Bit, 0…16383, Mitte 8192) wirken auf
den Ziel-Faktor in **allen vier Modi (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`)**.

**Formel (Skalierung über `pitchWheelRange`, 0…24 Halbtöne, unabhängig von `bendRange`):**

```
offsetHalbtöne = (bend14 − 8192) / 8192 · pitchWheelRange
```

`bendRange` (1…24 st, UI „MIDI Out Bend“) steuert ausschließlich den ausgehenden
MIDI-Out-Pitch-Bend; `pitchWheelRange` (0…24 st, Default 2 st) steuert ausschließlich
den eingehenden Pitch-Wheel-Effekt (`0` = komplett aus). Der Offset **addiert** sich
zum Noten-/Referenz-Offset und zum globalen `pitchSemitones`-Offset.

**Glättung:** Der Bend-Offset läuft durch einen eigenen 1-Pol-Tiefpass mit
**τ = 10 ms** ([`pl_bend.c`](../src/midi/pl_bend.c), Bereich 5–15 ms), **nicht**
über die 80-ms-`glideMs`-Zeit. Dadurch bleibt Vibrato (schnelle Bend-Folgen)
transparent und der Verlauf ist stufenlos.

**Sonderfälle:**

| Fall | Verhalten |
|---|---|
| `pitchWheelRange = 0` | kein Effekt, Offset immer 0 (keine Division). |
| Note-Off / All-Notes-Off | Bend-Ziel zurück auf die Mitte (8192) → Offset läuft weich auf 0. |
| Kanal | Bend folgt dem Notenkanal (monophon zusammengeführt, Poly: alle Stimmen). |

### Expressivitäts-Steuerung (Paket M)

- **`velocityDepth` (0…100 %, Default 0 %):** Stufenlose Velocity-zu-Lautstärke-Kurve je Stimme (`velGain = (1 - d) + d · (vel/127)²`). Bei `0 %` neutral (`1.0`).
- **`modDepthCents` (0…200 ct, Default 50 ct):** Maximale Vibrato-Tiefe durch Mod-Wheel (`CC1`) und Aftertouch (`Vibrato`). Pro Stimme läuft ein deterministischer LFO (`5.0 + 0.08·v` Hz, Goldener-Schnitt-Startphase) über alle vier Motoren (`Phase Vocoder`, `PSOLA`, `Pitch-Sync FFT`, `WSOLA`).
- **`aftertouchMode` (`Aus` / `Lautstaerke` / `Vibrato`, Default `Aus`):** Verarbeitet Channel Pressure und Polyphonic Key Pressure. Im Modus `Lautstaerke` schwillt der Pegel geglättet von `velGain` auf `√2` (+3 dB); im Modus `Vibrato` steuert `max(ModWheel, Aftertouch)` die Vibrato-Tiefe.

### Mono-Note-On-Snap (Bugfix)

Im `MIDI_MONO`-Pfad setzt ein **Note-On** den Ziel-Faktor jetzt **sofort**
(Engine-Snap über `pitch_shifter_resetPitchShiftFactor`) — wie im
`MIDI_POLY`-Pfad. Vorher glitt der Ton von der detektierten zur gespielten
Tonhöhe (hörbar bei langem gesungenem Ton). Note-Off, Legato-Release und
Offset-Änderungen laufen weiterhin über `glideMs`.

---

## 6. Velocity-Kennlinie (`velocityFloor` / `velocityCeiling`)

Der MIDI-Out bezieht die Anschlagstärke jetzt aus dem Pegel des Analysesignals
statt aus einem festen Default (früher konstant 100).

| Parameter | ID | Bereich | Default | Automatisierbar | Format |
|---|---|---|---|---|---|
| Velocity Floor | `velocityFloor` | −90.0 … −12.0 dBFS | **−48.0 dBFS** | ja | `-48.0 dBFS` |
| Velocity Ceiling | `velocityCeiling` | −30.0 … 0.0 dBFS | **−6.0 dBFS** | ja | `-6.0 dBFS` |

**Kennlinie** (`pl_midi_out_velocity_from_rms`):

1. RMS über ~50 ms des (monophonen) Analysesignals → `dBFS = 20·log10(rms)`.
2. `dBFS < floor` → **kein Note-On** (Velocity 0).
3. `dBFS ≥ ceiling` → **Velocity 127**.
4. dazwischen **dB-linear**: `vel = 1 + round((dBFS − floor)/(ceiling − floor) · 126)`.

Beispiele bei Default (−48 / −6 dBFS):

| Eingang | −60 dBFS | −48 dBFS | −24 dBFS | −6 dBFS | 0 dBFS |
|---|---|---|---|---|---|
| Velocity | kein Note-On | 1 | 73 | 127 | 127 |

**Warum RMS statt Peak?** RMS mittelt Transienten über ~50 ms und ist damit
stabil gegen einzelne Ausreißer; Peak würde bei jedem Anschlag kurzfristig
ausschlagen und die Velocity flackern lassen.

**Warum dB-linear (nicht linear)?** Das Hörempfinden ist näherungsweise
logarithmisch. Eine dB-lineare Abbildung nutzt die 1…127-Stufen im gesamten
Dynamikbereich gleichmäßig aus; eine lineare Amplitudenabbildung würde leise
Signale in die unteren Stufen stauchen.

**Hysterese:** Ein 3-dB-Schmitt-Trigger um den Floor (öffnet am Floor, schließt
3 dB darunter) verhindert, dass leises Rauschen Noten auslöst bzw. flackert.

**Wichtig:** Die Velocity wird **ausschließlich beim Note-On** gesetzt und
danach **nicht** nachgeführt (sonst Tremolo-Artefakt). `ceiling ≤ floor` wird
intern sortiert (`ceiling = floor + 0.1 dB`), sodass die Abbildung stets
wohldefiniert bleibt.

### Note-Off-Garantie & Panik

- Interne Invariante: **Jedes emittierte Note-On erhält genau ein Note-Off**
  (beim Legato-Wechsel sofort, sonst spätestens nach dem 150-ms-Hangover).
- Der Latenz-Ring verwirft bei Überlauf nur das älteste **Note-On** (Note
  startet nie → kein hängender Ton); **Note-Offs gehen nicht verloren**.
- `reset()` des Rings bewahrt gepufferte Note-Offs (stellt sie sofort zu).
- **Panik** (All-Notes-Off + All-Sound-Off + Pitch-Bend 8192) wird bei
  `prepareToPlay`, `releaseResources`, Transport-Stop, FFT-/Oversampling-Wechsel
  (Latenzänderung), Modus-Wechsel (`pitchSource`), Preset-/State-Laden und
  Bypass ausgelöst. Sie läuft im Audio-Thread **ohne Allokation** und speist die
  Events direkt ein (nicht über den Delay-Ring).
- MIDI-Konvention: **Note-On mit Velocity 0 gilt als Note-Off**.

---

## 7. `pitchReference` — neue Semantik & Migration (Dual-Input)

`pitchReference` hat **drei** selbsterklärende Optionen. Die **Choice-Indizes**
sind zugleich die internen Enum-Werte:

| Index | Name | Formel | Ergebnis |
|---:|---|---|---|
| 0 | `Snap to Note` | `f_note / f0(input_1)`; ohne gültige f0: **Hold** (letzter gültiger Faktor) | Hard-Tune, Intonation verworfen |
| 1 | `Follow Input` | `2^((note+bend − round(noteOf(f0)))/12)` | Intervall relativ zum Notenraster; Intonation bleibt |
| 2 | `Fixed A4` | `(440/a4) · 2^((note+bend−fixedReferenceNote)/12)` | absolut gegen feste Referenznote (Default A4) |

`pitchReference` ist **nur in `MIDI_MONO`/`MIDI_POLY` wirksam** und wird in
`FREE` und `REFERENCE` (Input 2) in der UI ausgegraut. Die Audio-Referenz ist
kein `pitchReference`-Wert mehr, sondern ein eigener **`pitchSource`-Modus**
`REFERENCE` (UI „Input 2“):

| `pitchSource` | Ziel-Faktor | Ohne Quelle |
|---|---|---|
| `FREE` (0) | `2^(pitchSemitones/12)` | — |
| `REFERENCE` (1) | `f0(input_2)/f0(input_1)` (+ `pitchSemitones`-Offset) | 1.0; Ausgang hörbar |
| `MIDI_MONO` (2) | siehe `pitchReference`-Tabelle | stumm (Gate) |
| `MIDI_POLY` (3) | Note → Faktor je Stimme | stumm (Gate) |

In `REFERENCE` werden anliegende MIDI-Noten **ignoriert**; der erste gültige
Referenzwert nach einem Moduswechsel wird **gesnappt**, danach greift die
Glättung (τ 10 ms auf `log2` im Tracker, danach die Engine-Glide).

### Attack-Verhalten (unvoiced → voiced)

- **Kein Faktor aus ungültiger/unplausibler f0:** Fehlt `voiced`, liegt die
  Konfidenz unter dem Gate oder die Frequenz außerhalb 25–1200 Hz, wird der
  **letzte gültige Faktor gehalten** (kein A4-Rückfall, kein Clamp-Faktor).
  Damit entsteht nie ein Faktor, der nur aus einem Clamping (0,25) resultiert.
- **Sofortiger Snap beim Attack:** Der erste gültige Faktor nach einer
  unvoiced-Phase wird **sofort** gesetzt (Engine-`resetFactor`), nicht über
  `glideMs` hochgeglitten. Danach greift die Glättung normal.
- **Oktav-/Ausreißerschutz:** Ein Sprung von mehr als ~11 Halbtönen (≈ Oktave)
  gegenüber dem zuletzt gültigen Wert wird erst nach **3 bestätigenden Frames**
  übernommen. Ein einzelner fehlerhafter Frame (Attack/Oktavfehler) ändert den
  Faktor nicht.
- **Fast-Attack im Detektor:** Beim ersten voiced-Frame nach einer
  unvoiced-Phase werden Median-5-Fenster und Oktav-Kontinuitätsprüfung
  zurückgesetzt; der Wert wird ohne 25-ms-Glättung übernommen.
- **Glättungskaskade (Gesamt):** Detektor (Median-5 + 1-Pol 25 ms, am Attack
  umgangen) → FactorResolver (keine Glättung, nur Plausibilität) →
  Engine-1-Pol (`glideMs`, Default 80 ms, am Attack per Snap umgangen). Der
  Resolver glättet **nicht** zusätzlich; es gibt keine doppelte Glättung.

### `fixedReferenceNote` vs. `pitchSemitones`

| Parameter | Wirkung |
|---|---|
| `pitchSemitones` | **globaler Offset** auf alle klingenden Noten, immer aktiv; in `FREE` der direkte Regler, in den MIDI-Modi zusätzlich zur Note. |
| `fixedReferenceNote` | **nur im Modus `Fixed A4`**; definiert den Bezugspunkt der Formel `(440/a4)·2^((note+bend−fixedReferenceNote)/12)`. Default 69 = A4 → identisch zum bisherigen Verhalten. Nicht automatisierbar, Anzeige z. B. `A4 (69)` / `C3 (48)`. |

**Priorität:** Die Tonhöhenquelle wird **explizit über `pitchSource`
gewählt**. In `REFERENCE` hat die Audio-Referenz Vorrang, MIDI wird ignoriert.
In `MIDI_MONO`/`MIDI_POLY` bestimmen ausschließlich MIDI-Noten (mit
`pitchReference`) den Faktor. Ohne je gültige Referenz in `REFERENCE` gilt
Faktor 1.0; bei Verlust wird der letzte gültige Faktor gehalten. Im
`MIDI_POLY`-Modus gibt es keinen per-Stimme-Audioreferenzpfad.

**Belegt-Erkennung `input_2`:** gleitendes RMS-Fenster 100 ms, Hysterese
−70 dBFS (ein) / −73 dBFS (aus), allokationsfrei. **Faktor:** 1-Pol-Glättung
auf `log2` mit τ = 10 ms, Plausibilität **25–1200 Hz** (identisch zum
Hauptdetektor, Zweipfad), Clamp 0.25–16.0 (−2 bis +4 Oktaven; ab Paket C). Bei Verlust wird der letzte gültige
Faktor **gehalten**; Verhältnisse nahe 1/2, 2/1, 3/2 bleiben unangetastet,
nur Ausreißer (< 1/4 oder > 16) gelten als Detektionsfehler.

### Migration alter States

`setStateInformation()` wertet den Marker `ReferenceSchema` aus und ruft die
reine C-Funktion `pl_migrate_legacy_state()` auf. Zuordnung:

| Alt (Schema < 3) | Neu |
|---|---|
| `pitchSource` 0 `FREE` | `FREE` (0) |
| `pitchSource` 1 `MIDI_MONO` | `MIDI_MONO` (2) |
| `pitchSource` 2 `MIDI_POLY` | `MIDI_POLY` (3) |
| `pitchReference` `ABSOLUTE` (0) | `Snap to Note` (0) |
| `pitchReference` `RELATIVE_INPUT` (1) | `Follow Input` (1) |
| `pitchReference` `Follow Reference` (2, Schema 2) | **`pitchSource = REFERENCE` (1)**, `pitchReference` = 0 |
| `pitchReference` `FIXED_A4` (2 alt / 3 Schema 2) | `Fixed A4` (2) |

Ein `Follow Reference` in beliebigem alten `pitchSource` wird damit zu
`pitchSource = Input 2`; alle anderen Kombinationen behalten ihre inhaltliche
Bedeutung. Abgesichert über X7
([`tests/reference_mode_test.c`](../tests/reference_mode_test.c)) und R8
([`tests/reference_test.c`](../tests/reference_test.c)).

### Betroffene Dateien

| Datei | Änderung |
|---|---|
| `src/analysis/pl_reference_track.h/.c` | Belegt-Erkennung + Referenzfaktor, Plausibilität 25–1200 Hz |
| `src/midi/pl_factor_resolver.h/.c` | Quellmodus `REFERENCE`, reduzierte `pitchReference`-Liste, Migration |
| `src/PluginProcessor.h/.cpp` | vierter Quellmodus, Start-Snap, Reflex-Diagnose, State-Schema 3 |
| `src/gui/PluginEditor.cpp` | vier Quellmodi, drei Referenzen, Ausgrauen + Diagnosezeilen |
| `src/dsp/pl_poly_engine.h/.c` | Referenz-Indizes an neue 3er-Liste angepasst |
| `tests/reference_test.c` | R1–R8 auf den neuen Modus umgestellt |
| `tests/reference_mode_test.c` | X1–X8 (neu) |

---

## 8. Tiefe-Töne-Detektion (Zweipfad) — Frequenzbereich & Grenzen

### Suchbereich

Der Hauptdetektor (`pl_pitch_detect.c`) wertet **25–1200 Hz** aus. Der Bereich
wird über **zwei parallele Analysepfade** auf demselben dezimierten
(12 kHz) Signal abgedeckt:

| Pfad | Fenster N' | Dauer @12 kHz | Suchbereich | Ausgewertet |
|---|---|---|---|---|
| kurz | 512 | ~42,7 ms | 55–1200 Hz | immer (Reaktion, f0 > 100 Hz) |
| lang | 1024 | ~85,3 ms | 25–1200 Hz | nur wenn kurz unvoiced ist oder f0 < 100 Hz liefert |

- **Kein global größeres Fenster:** Der kurze Pfad bleibt für normale Tonhöhen
  und die Attack-Reaktion maßgeblich. Ein einzelnes langes Fenster hätte die
  Reaktionszeit verdoppelt (D3, Attack A1–A4).
- **Auswahl-/Konsistenzlogik:** Bei kurzer, plausibler f0 ≥ 100 Hz gewinnt
  immer der kurze Pfad (kurze Latenz). Andernfalls wird das lange Ergebnis
  verwendet, sofern es das Konfidenz-Gate und die 25–1200-Hz-Plausibilität
  erfüllt. Oktav-/Ausreißer werden von der bestehenden Mehrfach-Frame-
  Konsistenz (Median-5 + Oktav-Kontinuität, 3-Frame-Bestätigung) abgefangen.
- **Audiolatenz:** unverändert (reiner Analyse-Parallelpfad, 0 zusätzliche
  Samples; A/B-Null-Test bit-identisch).
- **Analysepuffer** werden ausschließlich in `pl_pitch_detect_prepare()`
  vorallokiert (keine Allokation/kein Locking/kein Logging im Audio-Callback).

### Vocal Fry — ehrliche Einordnung

Vocal Fry liegt typisch bei **25–80 Hz** und ist häufig **irregulär/knarrend**
(unregelmäßige Perioden, starke, teils bis auf null gehende
Amplitudenmodulation). Die Erkennung ist dort grundsätzlich schwieriger als
bei stabilen Tönen:

- **Bereich:** zuverlässig bis ~25 Hz hinunter (bei ausreichender Periodizität).
- **Einschränkung:** Bei sehr tiefer, sehr tiefer Amplitudenmodulation
  (nahe 100 %, d. h. Pegel bricht jeden Zyklus fast auf null ein) bricht die
  Periodizität im Analysefenster so weit ein, dass Frames als unvoiced gelten.
- **Gemessene Näherung (V5):** 45-Hz-Träger mit 25-Hz-AM und **60 % Tiefe**
  (Hüllkurve 0.4…1.0) → **100 %** voiced-Frames, keine Oktavsprünge.
- Der Referenzdetektor (`input_2`) nutzt **denselben** `PL_PitchDetector` wie
  der Hauptdetektor, also ebenfalls 25–1200 Hz mit Zweipfad-Logik. Die frühere
  Plausibilitätsgrenze von 55 Hz in `pl_reference_track.h` ist auf **25 Hz**
  abgesenkt (Bass E1 = 41,2 Hz wird damit erkannt). Die Audiolatenz bleibt
  unverändert; die zusätzliche CPU-Last entspricht einem zweiten Detektor
  (~17 ms/Audio-Sekunde für f0 > 100 Hz, bis ~78 ms bei tiefen/unklaren Frames,
  siehe `detection_bench`).

### Gemessene CPU-Last des zweiten Pfads

Methode: Offline-Render-Zeit pro Audio-Sekunde (`tests/detection_bench.c`,
20 s Audio je Messung, Release-Build):

| Signal | ms / Audio-Sekunde | Realtime-Anteil |
|---|---:|---:|
| 440 Hz (nur kurzer Pfad) | ~16,8 ms | ~1,7 % |
| 30 Hz (kurz + lang) | ~76,6 ms | ~7,7 % |
| Rauschen (beide Pfade) | ~78,1 ms | ~7,8 % |

Die Zusatzlast des langen Pfads beträgt damit **~60 ms pro Audio-Sekunde**
(ca. +3,6 Prozentpunkte CPU), und zwar **nur** wenn tiefe/unklare Frames
auftreten (tiefe Töne oder unvoiced Material). Für normale Tonhöhen > 100 Hz
entsteht **keine** Zusatzlast.

### U1 — Parameter → UI-Control (Vollständigkeit)

Alle 31 registrierten Parameter sind im Editor gebunden (Abschnitte „Pitch",
„Voices", „MIDI", „Detection"); `tests/ui_param_coverage.py` prüft dies.

| Parameter | UI-Control |
|---|---|
| `pitchSemitones` | Slider |
| `fftSize` | ComboBox |
| `oversampling` | ComboBox |
| `a4` | Slider *(vorher fehlend)* |
| `fixedReferenceNote` | ComboBox mit Notennamen 0…127 *(vorher fehlend)* |
| `confidenceGate` | Slider *(vorher fehlend)* |
| `pitchThreshold` | Slider *(vorher fehlend)* |
| `midiOutEnabled` | ToggleButton |
| `bendRange` | ComboBox |
| `pitchSource` | ComboBox |
| `pitchReference` | ComboBox |
| `glideMs` | Slider |
| `maxVoices` | ComboBox |
| `voiceMix` | ComboBox |
| `dryWet` | Slider |
| `spread` | Slider |
| `velocityFloor` | Slider *(vorher fehlend)* |
| `velocityCeiling` | Slider *(vorher fehlend)* |
| `engineMotor` | ComboBox (WP-48b) |

`fixedReferenceNote` erscheint als Notenname mit Nummer (z. B. `C3 (48)`),
Default `A4 (69)`; der ComboBox-Index entspricht direkt der MIDI-Note (0…127).

---

## 8a. `engineMotor` — Klangmotor der Poly-Engine (WP-48b)

Bis WP-46 gab es genau einen Weg, Tonhöhe zu verschieben: den Phasen-Vocoder.
`engineMotor` stellt einen zweiten Motor daneben und macht ihn wählbar.

| Wahl | Index | Was du hörst | Gemeldete Latenz (48 kHz, FFT 4096) |
|---|---|---|---|
| `Phase Vocoder` | 0 (Default) | bisheriger Klang, weich, formantstabil | 4224 Samples ≈ 88 ms |
| `PSOLA` | 1 | körnige Synthese auf der Pitch-Periode, kürzere Verzögerung, empfindlicher bei großen Intervallen und Akkorden | 2 Perioden + 1 Frame = 866 Samples ≈ 18,0 ms |

Wirkmechanismus: Der Parameter ist ein **Wunsch**. Der Control-Thread baut die
neue Engine, füllt ihre Historie (Priming), blendet über einen kurzen Crossfade
um und meldet erst dann die neue Latenz an den Host. Im Audiopfad passiert
dabei keine Allokation, kein Lock und kein String-Lookup.

Formant-Erhalt (WP-61): Die Betriebsart der Formant-Stufe ist der echte
Deskriptor-Parameter `formantMode` (aus / bewahren / entfernen) und damit in
Presets und im Plugin-State gespeichert (Details in Abschnitt 8e). Bei
`bewahren` läuft das Signal zusätzlich im PSOLA-Motor durch eine LPC-Kette: Das
Audio wird in Anregung (Residuum) und Klangkörper (Koeffizienten) zerlegt,
PSOLA arbeitet nur auf dem Residuum, danach prägt ein Forward-Filter den
Klangkörper wieder auf. Messung bei +7 Halbtönen: Formantschwerpunkt bleibt bei
1074 Hz (ohne Stufe 1410 Hz, trocken 1096 Hz).

Grenzen (Stand WP-48b):

- Nicht automatisierbar (`automatable = 0`), weil jeder Wechsel einen
  Engine-Build mit Priming auslöst.
- Formant-Erhalt bei großen Aufwärtsintervallen ist noch offen (WP-60 hängt
  bisher nur am Vocoder-Pfad).
- Akkorde und Sprache sind im PSOLA-Motor hörbar, aber noch nicht
  „release-reif“ abgestimmt; die Messungen stehen in `docs/STATUS.md`.

## 8b. `formantShiftRatio` — Formant-Mitwanderung / Formant Shift (WP-62 / WP-101)

| Feld | Wert |
|---|---|
| Bereich | 0 … 100 % |
| Default | 100 % (Hülle bleibt stehen) |
| Schritt | 1 % |
| Automatisierbar | ja |
| Wirkstelle | `pl_lpc` (alle 4 LPC-Motoren) **und** `sparta_pitch_shift` (Phase Vocoder, WP-101), gespiegelt über `pl_poly_swap` |
| Vorbedingung | Formant-Stufe `Preserve` (alle 5 Motoren; im Modus `Flatten` ausgegraut) |

**Was der Hörer merkt:** Bei 100 % behält die Stimme ihre Anatomie — ein
tief gepitchter Bass bleibt ein Bass, eine hoch gepitchte Stimme klingt nicht
nach Micky Maus. Bei 0 % wandert die Spektralhülle (die Resonanzen, die den
Klangcharakter ausmachen) mit der Tonhöhe mit: der klassische Chipmunk-Effekt.
Zwischenwerte sind ein stufenloser Kompromiss.

**Mechanismus:** Die Filterkette, die den Klangkörper wieder aufprägt, wird als
kurze Impulsantwort (512 Abtastwerte, „Echo“ des Filters) nachgebildet und
schneller abgespielt:

```
alpha = Pitchfaktor ^ (1 - Ratio/100)
h'(n) = h(alpha * n)
```

Eine Stauchung um `alpha` verschiebt jeden Resonanzpol von `F` nach `alpha·F`.
Bei 100 % ist `alpha = 1`; dann läuft weiter der billigere rekursive Filter
(IIR). Erst unter 100 % wird der FIR-Zweig eingeschaltet (512 Multiplikationen
pro Sample und Kanal, nur dann). Im **Phase Vocoder** (WP-101) komponiert
derselbe Faktor `Pitchfaktor^(1 − Ratio/100)` multiplikativ mit `Formant Spread`
direkt in die bestehende Cepstrum-Hüllkurven-Streckung (`gFormantWarpedEnv`,
`0 ms` Zusatzlatenz, bit-identischer Bypass bei `100 %`).

**Grenzen:** Umschalten während eines klingenden Tons kann kurz klicken, weil
die Eingangshistorie des FIR-Zweigs mit Nullen beginnt. Die Hochpass-Grenze
(75 Hz) wandert mit der Stauchung mit. Messwerte und Testkriterien stehen in
`docs/STATUS.md` (WP-62) und in `tests/psola_shift_test.c`.

## 8c. `formantMix` — Prägestärke / Formant Depth (WP-70a / WP-101)

| Feld | Wert |
|---|---|
| Bereich | 0 … 100 % |
| Default | 100 % (voller Formant-Erhalt) |
| Schritt | 1 % |
| Automatisierbar | ja |
| Wirkstelle | `pl_lpc` (Polradien, alle 4 LPC-Motoren) **und** `sparta_pitch_shift` (Cepstrum-Hülle, Phase Vocoder, WP-101), gespiegelt über `pl_poly_swap` |
| Vorbedingung | Formant-Stufe `Preserve` oder `Flatten` (alle 5 Motoren) |

**Was der Hörer merkt:** Der Formant-Erhalt kann bei starkem Up-Pitch in den
Lücken zwischen den Obertönen einen breiten Rauschbauch aufreißen (Atem- und
Restaural treffen die Resonanzen voll, die Harmonischen nur teilweise). Dieser
Regler stellt ein, wie stark die Stufe überhaupt prägt: 100 % = volle
Stimmfärbung (bzw. volle Glättung im Modus `Flatten`), 0 % = Stufe neutral, das
Signal geht unverändert durch.

**Mechanismus (WP-101):**
- **LPC-Motoren (`PSOLA`, `PSYNC`, `WSOLA`, `Multi-Res`):** Kein Dry/Wet-Mix,
  sondern eine **Pol-Dämpfung über die hyperbolische Kennlinie** `pl_lpc_mix_curve(t)`:
  ```
  g(t)    = t / (t + 0.025 * (1 - t))    (t = formantMix / 100)
  a_k_neu = a_k * (gamma * g(t))^k
  ```
  Durch `g(t)` (Phase-0-kalibriert an echten/synthetischen Vokalen, Ø-Abweichung
  zur Idealgeraden 3,6–4,4 % statt 43 % linear) verteilt sich die hörbare Wirkung
  gleichmäßig über den gesamten Regelweg `0..100 %` (`50 %` ≈ halber dB-Kontrast),
  während `0 %` exakt `0,0` (neutral) und `100 %` exakt `1,0` (bit-identisch)
  bleiben. Die 20-ms-Glättung läuft im Regler-Raum `t`; `formantMix` bleibt seit
  WP-101 über `pl_lpc_reset()` erhalten.
- **Phase Vocoder:** Skaliert die Cepstrum-Hüllkurve in Analyse und Synthese
  direkt linear in dB (`ref * (env / ref)^t`). Bei `100 %` läuft der unveränderte
  Bypass, bei `0 %` der neutrale Fast-Path (`0 ms` Zusatzlatenz).

**Messung** (`psola_mix`, 120-Hz-Stimme mit 2 % Atemanteil, +12 HT):

| mix | Rauschanteil (Muell/RMS²) | Formantmaß (Band-Ratio, +7 HT) |
|---|---|---|
| 100 % | −23,3 dB | +27,4 dB |
| 70 % | **−28,2 dB** | — |
| 0 % | — | +15,9 dB (ohne Stufe: +15,7 dB) |

Bei 70 % sinkt der Rauschanteil um 4,9 dB, an einem echten Glottissignal um
10,4 dB. Bei 0 % ist das Ergebnis mit dem Pfad ohne Formant-Stufe identisch
(0,3 dB Abstand), der Pegel bleibt über den ganzen Regelbereich konstant
(Verhältnis 1,008).

**Keine faktorabhängige Absenkung mehr (WP-75):** Der eingestellte Wert wirkt
starr, Default 100 %. Die frühere Automatik (WP-70b: 1,00 bis ≤ 1,5; 0,75 bei
2,0; 0,50 ab 4,0) ist **ersatzlos entfernt**. Grund: Sie stand im Exponenten
der Prädiktorkoeffizienten (`a_k *= (gamma·mix)^k`). Bei Faktor 2,0 blieb damit
bei k = 10 nur 0,75¹⁰ = 0,046 statt 0,75 — das Whitening wurde praktisch zur
Identität und die Formanten wanderten mit der Tonhöhe.

Messung (Pitch-Sync FFT, +12 HT, getrennter Formantkern): mit Automatik lag der
Formant bei 700 Hz **21 dB unter** dem mitgewanderten Peak; ohne Automatik
**12 dB darüber**, der mitgewanderte Anteil bei 2400 Hz 23 dB tiefer. Bei
Faktor 1,5 war die Absenkung wirkungslos (Multiplikator bereits 1,0), beide
Varianten sind dort bit-gleich.

**Empfehlung:** 60–80 % bleiben der brauchbare Bereich für eine weichere
Prägung; bei 100 % wirkt die Formantstufe voll. Der Rauschbauch bei +12 HT
wird im Test `psola_mix` (M8) weiter gemeldet, aber nicht mehr bewertet.

## 8d. Suchbereich, LPC-Ordnung und Tracking (WP-62-Rest)

### `pitchMinHz` / `pitchMaxHz` — Suchbereich der Tonhöhenerkennung

| Feld | Wert |
|---|---|
| Bereich | 20 … 500 Hz bzw. 500 … 4000 Hz |
| Default | 25 Hz bzw. 1200 Hz (bisheriges Verhalten) |
| Schritt | 1 Hz |
| Automatisierbar | nein |
| Wirkstelle | `pl_pitch_detect` (Gültigkeitsprüfung des Kandidaten je Frame) |

**Was der Hörer merkt:** Liegt ein Ton unter `pitchMinHz` oder über `pitchMaxHz`,
gilt er als „unvoiced“; der Detektor hält den letzten gültigen Wert. So lassen
sich Zupf-/Atemgeräusche oder Obertöne aus der Tonhöhenfolge heraushalten.

**Mechanismus:** Die physischen Pfadgrenzen (55–1200 Hz kurz, 25–1200 Hz lang)
bleiben; die beiden Regler sind eine zusätzliche Hülle über dem Ergebnis. Die
Grenzen sichern sich gegenseitig ab: `min` wird auf höchstens `max − 1 Hz`
angehoben, `max` auf mindestens `min + 1 Hz`. Ein Kandidat außerhalb des
Bereichs wird **nicht** auf die Grenze geklemmt, sondern als unvoiced gewertet.
Liegt `pitchMaxHz` über 1200 Hz, läuft zusätzlich ein hochabgetasteter
Pfeif-/Hochton-Pfad (~44.1–48 kHz, 120-Hz-Hochpass, Neben-Energie-Prüfung);
bei `pitchMaxHz ≤ 1200 Hz` bleibt der bisherige Pfad bit-identisch.

### `lpcOrder` — Ordnung des LPC-Analysefilters

| Feld | Wert |
|---|---|
| Bereich | 4 … 64 |
| Default | 64 (bisheriges Verhalten) |
| Schritt | 1 |
| Automatisierbar | nein |
| Wirkstelle | `pl_lpc` (Schleifengrenzen von Autokorrelation/Levinson/Filter) |

**Was der Hörer merkt:** Eine höhere Ordnung löst die Formanten feiner auf
(mehr, schmalere Resonanzen), eine niedrigere glättet stärker und kostet
weniger Rechenzeit.

**Realtime:** Die Puffer sind auf die Maximalordnung 64 dimensioniert. Eine
Änderung der Ordnung ändert deshalb **nur Schleifengrenzen** über bereits
vorallokierte Arrays; es wird nie neu allokiert. Der Wert wird wie `formantMix`
atomar gespiegelt und auf dem Message-Thread angewendet (kein Umbau).

### `trackingResponsiveness` — Zeitverhalten der F0-Nachführung

| Feld | Wert |
|---|---|
| Bereich | 0.2 … 4.0 (Multiplikator) |
| Default | 1.0 (bisheriges Verhalten) |
| Schritt | 0.05 |
| Automatisierbar | ja |
| Wirkstelle | `pl_pitch_detect` (Glättungszeit des Noten-/Sprungpfads) |

**Was der Hörer merkt:** Größer als 1 macht die Tonhöhenfolge träger (ruhiger,
aber langsamer auf Änderungen), kleiner macht sie flinker und nervöser.

**Mechanismus:** Der Faktor multipliziert die Zeitkonstanten des 25-ms-Noten-
pfads und des 8-ms-Sprungpfads im Detektor.

## 8e. `formantMode` — Betriebsart der Formant-Stufe (WP-61)

| Feld | Wert |
|---|---|
| Bereich | Auswahl: `Aus` (0), `Bewahren` (1), `Entfernen` (2) |
| Default | `Aus` (0) |
| Schritt | 1 (Choice) |
| Automatisierbar | nein |
| Wirkstelle | `pl_instance_set_formant_mode` → Poly-Swap → Poly-Engine/Voice-Pool → Engine je Stimme (Control-Thread) |

**Was der Hörer merkt:** `Aus` ist der bisherige Klang ohne Formant-Stufe (und
bit-identisch zum Pfad davor). `Bewahren` hält die Formantlagen beim Verschieben
an ihrer Frequenz — die Stimme behält ihre „Anatomie“. `Entfernen` rechnet die
Spektralhülle heraus, ohne sie wieder anzuwenden (Whitening + Motor, kein
Forward-Filter; der Pegel wird über das im Vorlauf gemessene Verhältnis
angehoben). Die frühere vierte Wahl „bewahren (NN)“ ist entfallen; ob klassisch
oder mit neuronalem Mapping gearbeitet wird, entscheidet jetzt der eigene
Parameter `formantModel` (Abschnitt 8g).

**Choice-Indizes (fest):** `Aus`=0, `Bewahren`=1, `Entfernen`=2. Der alte
gespeicherte Wert `3` wird beim Laden eines DAW-Projekts automatisch zu
`Bewahren` (1) plus `formantModel = 1` migriert.

**Motoren:** `Bewahren` läuft in PSOLA, Pitch-Sync FFT und im Phasen-Vocoder
(dort über die Cepstrum-Hülle). `Entfernen` ist in PSOLA und Pitch-Sync FFT
über den Whitening-Pfad ohne Forward-Filter umgesetzt (Test `psola_formant`,
Fall F8); im Vocoder über die bestehende Cepstrum-Stufe. Bei PSOLA/Pitch-Sync
ist `Entfernen` klanglich ein anderes Signal als `Aus` (Hülle weggenommen statt
stehen gelassen).

**Umschalten:** Der Wechsel läuft wie bisher über einen atomaren Wunsch, der im
`service()`-Pfad angewendet wird; die 20-ms-Blende zwischen Direkt- und LPC-Pfad
bleibt erhalten (`tests/psola_formant_switch_test.c`).

> **Hinweis `formantStrength`:** In `ROADMAP.md` (WP-61) und
> `docs/ARCHITECTURE_REVIEW.md` wird zusätzlich ein `formantStrength` genannt.
> Es gibt dafür **keine eigene Definition**; gemeint ist die Prägestärke der
> Formant-Stufe, und die deckt `formantMix` (Abschnitt 8c) bereits ab. Deshalb
> wurde **kein zweiter Parameter** eingeführt.

## 8f. `beatboxBypass` — Echtzeit-Beatbox-/Gesangs-Trennung (Paket G)

| Feld | Wert |
|---|---|
| Bereich | Auswahl: `Aus` (0), `Nativ` (1), `2..M` = Beatbox-Modelle |
| Default | `Aus` (0) |
| Schritt | 1 (Choice) |
| Automatisierbar | nein (strukturell nur beim Wechsel Aus ↔ An) |
| Wirkstelle | `pl_beatbox_sep` vor `pl_lpc_shared` und allen Stimmen + Post-Mix `+0 dB` Unity |

**Was der Hörer merkt:** Bei `Aus` (Default) entstehen **0 ms Extra-Latenz** und
**0 % CPU-Zusatzlast** (100 % bit-identisch). Bei `Nativ` werden Beatbox-Kicks,
Snares und HiHats vor den Pitch-Motoren und der LPC-Analyse mit dem reinen
C11-DSP-Fallback abgetrennt (`harm` → Pitch-Motor + LPC-Formanten, `perc` →
exakter `motorDelay`-Ringpuffer → Post-Mix `+0 dB` Unity-Summe); die gemeldete
Latenz erhöht sich um `pl_beatbox_sep_nominal_latency(sr)` (`1024` Samples
≤ 50 kHz bzw. `2048` > 50 kHz). Ab Index 2 folgen die einkompilierten
NN-Modelle aus `models/beatbox/` (aktuell `Nicolas`); `Nativ` ↔ Modell ist ein
Live-Wechsel ohne Rebuild und ohne Latenzsprung. Nur `Aus` ↔ An baut über
Poly-Swap neu.

## 8g. `formantModel` — Formant-Modellwahl (Paket H / WP-103)

| Feld | Wert |
|---|---|
| Bereich | Auswahl: `Classic LPC` (0), `1..N` = einkompilierte NN-Modelle, `N+1` = `Cepstrum LPC` |
| Default | `Classic LPC` (0) |
| Schritt | 1 (Choice) |
| Automatisierbar | nein |
| Wirkstelle | `pl_voice_pool_set_formant_model` → `pl_lpc` je Stimme + gemeinsame Analyse + Analyzer-Kurve |

**Was der Hörer merkt:** `Classic LPC` nutzt die klassische Zeitbereichs-LPC-Kette.
`1..N` schaltet auf ein neuronales Formant-Modell (aus `models/formant/`).
`Cepstrum LPC` (letzter Eintrag) schätzt einmal geteilt für alle Stimmen dieselbe
glatte, tonhöhenangepasste Log-Cepstrum-Hüllkurve wie der Phase Vocoder (`pl_formant`),
rechnet sie per IRFFT und Levinson-Durbin in ein stabiles Minimalphasen-LPC-Filter um
und vermeidet damit sowohl Nadelpole als auch die grobe `gamma^k`-Hochtonaufweitung –
für weichere Höhen und straffen Bass bei 0 ms Zusatzlatenz in WSOLA/PSOLA. Der Wechsel
läuft live ohne Rebuild.

---

## 9. Parameter-Referenz (maschinenlesbar, Code-Wahrheit)

Diese Tabelle ist die verbindliche, maschinenlesbare Beschreibung der in
`createParameterLayout()` registrierten Parameter. Bis WP-20 (zentraler
`pl_params`-Deskriptor) ist **der Code die Wahrheit**; diese Tabelle wird
daraus abgeleitet und darf ihm nicht widersprechen.
`tests/ui_param_coverage.py` prüft Bereich, Schrittweite, Default,
Automatisierbarkeit und Choice-Reihenfolge gegen Code **und** Editor und meldet
jede Abweichung mit Datei, Parameter-ID, Feld und erwartetem/gefundenem Wert.

Spalten: `Bereich` als `min … max`, `Schritt` als Zahl, `-` = nicht zutreffend.
`Default` ist bei `choice` der Name des Eintrags, bei `bool` `true`/`false`.
`Automatisierbar` bezieht sich auf `withAutomatable(false)` im Code.
`Choices` listet die Reihenfolge der Choice-Strings (identisch zu den
UI-Strings aus `PluginEditor.cpp`). Der Bypass-Parameter wird von JUCE/VST3
automatisch ergänzt und ist kein Parameter aus `createParameterLayout()`.

<!-- BEGIN GENERATED -->
<!-- Erzeugt von scripts/gen_parameters_doc.py (Formatversion 1) - NICHT von Hand bearbeiten. -->
<!-- Reihenfolge und IDs sind Vertrag; Aenderung nur mit Migration. -->
<!-- Default: bei choice der Name, bei bool true/false, sonst Zahl. -->

| ID | Typ | Bereich | Schritt | Default | Automatisierbar | Choices | Ziel |
|---|---|---|---|---|---|---|---|
| `pitchSemitones` | float | -24.0 … 24.0 | 0.01 | 0.0 | ja | - | ENGINE |
| `fftSize` | choice | - | - | 4096 | nein | 1024, 2048, 4096, 8192 | CODEC |
| `oversampling` | choice | - | - | 4x | nein | 4x, 8x | CODEC |
| `a4` | float | 400.0 … 480.0 | 0.1 | 440.0 | nein | - | DETECTOR |
| `fixedReferenceNote` | int | 0 … 127 | 1 | 69 | nein | - | FACTOR_RESOLVER |
| `confidenceGate` | float | 0.0 … 1.0 | 0.01 | 0.7 | nein | - | DETECTOR |
| `pitchThreshold` | float | 0.05 … 0.5 | 0.001 | 0.15 | nein | - | DETECTOR |
| `midiOutEnabled` | bool | - | - | true | ja | - | MIDI_OUT |
| `bendRange` | int | 1 … 24 | 1 | 2 | nein | - | FACTOR_RESOLVER |
| `pitchSource` | choice | - | - | Free | nein | Free, Sidechain, MIDI Mono, MIDI Poly, Scale, MIDI Chord, Fixed Stack | FACTOR_RESOLVER |
| `pitchReference` | choice | - | - | Target Note | nein | Target Note, Relative, Fixed Root | FACTOR_RESOLVER |
| `glideMs` | float | 0.0 … 3000.0 | 1.0 | 80.0 | ja | - | ENGINE |
| `maxVoices` | int | 1 … 16 | 1 | 4 | nein | - | POLY_ENGINE |
| `voiceMix` | choice | - | - | 1/N | nein | 1/N, 1/sqrt(N), Auto AGC | POLY_ENGINE |
| `dryWet` | float | 0.0 … 100.0 | 0.1 | 100.0 | ja | - | POLY_ENGINE |
| `spread` | float | 0.0 … 100.0 | 0.1 | 35.0 | ja | - | POLY_ENGINE |
| `velocityFloor` | float | -90.0 … -12.0 | 0.1 | -48.0 | ja | - | MIDI_OUT |
| `velocityCeiling` | float | -30.0 … 0.0 | 0.1 | -6.0 | ja | - | MIDI_OUT |
| `engineMotor` | choice | - | - | Phase Vocoder | nein | Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA, Multi-Res FFT | POLY_ENGINE |
| `formantShiftRatio` | float | 0.0 … 100.0 | 1.0 | 100.0 | ja | - | POLY_ENGINE |
| `formantMix` | float | 0.0 … 100.0 | 1.0 | 100.0 | ja | - | POLY_ENGINE |
| `pitchMinHz` | float | 20.0 … 500.0 | 1.0 | 25.0 | nein | - | DETECTOR |
| `pitchMaxHz` | float | 500.0 … 4000.0 | 1.0 | 1200.0 | nein | - | DETECTOR |
| `lpcOrder` | int | 4 … 64 | 1 | 64 | nein | - | POLY_ENGINE |
| `trackingResponsiveness` | float | 0.2 … 4.0 | 0.05 | 1.0 | ja | - | DETECTOR |
| `formantMode` | choice | - | - | Off | nein | Off, Preserve, Flatten | POLY_ENGINE |
| `psyncWindowMs` | float | 5.0 … 200.0 | 1.0 | 40.0 | nein | - | POLY_ENGINE |
| `pitchWheelRange` | int | 0 … 24 | 1 | 2 | nein | - | FACTOR_RESOLVER |
| `velocityDepth` | float | 0.0 … 100.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `modDepthCents` | float | 0.0 … 200.0 | 1.0 | 50.0 | ja | - | POLY_ENGINE |
| `aftertouchMode` | choice | - | - | Off | nein | Off, Gain, Vibrato | POLY_ENGINE |
| `multiResShortFft` | choice | - | - | Auto | nein | Auto, 512, 1024, 2048 | POLY_ENGINE |
| `multiResSplitHz` | float | 400.0 … 4000.0 | 10.0 | 1400.0 | ja | - | POLY_ENGINE |
| `beatboxBypass` | choice | - | - | Off | nein | Off, DSP | POLY_ENGINE |
| `formantModel` | choice | - | - | Classic LPC | nein | Classic LPC, Cepstrum LPC | POLY_ENGINE |
| `harmonyKey` | choice | - | - | C | ja | C, C#, D, Eb, E, F, F#, G, Ab, A, Bb, B | POLY_ENGINE |
| `harmonyScale` | choice | - | - | Major | ja | Major, Natural Minor, Harmonic Minor, Melodic Minor, Dorian, Phrygian, Lydian, Mixolydian, Locrian, Major Pentatonic, Minor Pentatonic, Blues | POLY_ENGINE |
| `harmonyVoicing` | choice | - | - | Triad Close | ja | 3rd Above, 3rd Below, 5th / Power, Octave Bass, 3rd + 5th Above, Triad Close, Triad + Bass, Triad Open, 4-Part 7th, Cluster, SATB Choir, 3 Tenors, 3 Altos, Gospel SATB, Bass + Close, Custom Choir, Big Choir (8v) | POLY_ENGINE |
| `harmonyTrack` | float | 0.0 … 100.0 | 1.0 | 100.0 | ja | - | POLY_ENGINE |
| `harmonyChordHold` | bool | - | - | true | ja | - | POLY_ENGINE |
| `harmonyPullSec` | float | 0.0 … 4.0 | 0.05 | 0.0 | ja | - | POLY_ENGINE |
| `harmonyAvoidLead` | bool | - | - | false | ja | - | POLY_ENGINE |
| `harmonySlot1` | choice | - | - | Bass | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot2` | choice | - | - | Tenor | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot3` | choice | - | - | Alto | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot4` | choice | - | - | Soprano | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot5` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot6` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot7` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot8` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonyMotion` | float | 0.0 … 100.0 | 1.0 | 50.0 | ja | - | POLY_ENGINE |
| `humanizeAmount` | float | 0.0 … 100.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `humanizeTimingMs` | float | 0.0 … 30.0 | 0.5 | 12.0 | ja | - | POLY_ENGINE |
| `humanizeDetuneCents` | float | 0.0 … 30.0 | 0.5 | 10.0 | ja | - | POLY_ENGINE |
| `humanizeScoop` | float | 0.0 … 100.0 | 1.0 | 35.0 | ja | - | POLY_ENGINE |
| `humanizeDynamics` | float | 0.0 … 100.0 | 1.0 | 30.0 | ja | - | POLY_ENGINE |
| `humanizeFormantSpread` | float | 0.0 … 50.0 | 0.5 | 0.0 | ja | - | POLY_ENGINE |
| `stackSlot1` | int | -25 … 24 | 1 | 0 | ja | - | POLY_ENGINE |
| `stackSlot2` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot3` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot4` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot5` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot6` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot7` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackSlot8` | int | -25 … 24 | 1 | -25 | ja | - | POLY_ENGINE |
| `stackFill` | bool | - | - | true | ja | - | POLY_ENGINE |
| `humanizeRetriggerMs` | float | 0.0 … 200.0 | 5.0 | 0.0 | ja | - | POLY_ENGINE |
| `choirBassDb` | float | -12.0 … 12.0 | 0.1 | 0.0 | ja | - | POLY_ENGINE |
| `choirAirDb` | float | -12.0 … 12.0 | 0.1 | 0.0 | ja | - | POLY_ENGINE |
| `portamentoMode` | int | -1 … 501 | 1 | -1 | nein | - | POLY_ENGINE |
| `detectionProfile` | choice | - | - | Vocal | nein | Vocal, Bass | DETECTOR |
| `levelGateDb` | float | -66.0 … -20.0 | 0.5 | -66.0 | ja | - | DETECTOR |
| `detectorSyncMs` | float | 0.0 … 80.0 | 1.0 | 54.0 | nein | - | POLY_ENGINE |
| `wetAttackSwellMs` | float | 0.0 … 60.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `detectorSyncMode` | choice | - | - | Off | nein | Off, Auto, Manual | POLY_ENGINE |
| `pitchDetector` | choice | - | - | YIN | nein | YIN, YIN Fast, MPM | DETECTOR |
| `refPitchDetector` | choice | - | - | YIN | nein | YIN, YIN Fast, MPM | DETECTOR |
| `refDetectionProfile` | choice | - | - | Vocal | nein | Vocal, Bass | DETECTOR |
| `refPitchMinHz` | float | 20.0 … 500.0 | 1.0 | 25.0 | nein | - | DETECTOR |
| `refPitchMaxHz` | float | 500.0 … 4000.0 | 1.0 | 1200.0 | nein | - | DETECTOR |
| `refLevelGateDb` | float | -66.0 … -20.0 | 0.5 | -66.0 | ja | - | DETECTOR |
| `voiceUnison` | choice | - | - | Off (1x) | ja | Off (1x), 2x, 3x, 4x, Fill | POLY_ENGINE |
| `voiceCharacter` | float | 0.0 … 100.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `formantLookahead` | bool | - | - | false | nein | - | POLY_ENGINE |
| `freezeActive` | bool | - | - | false | ja | - | POLY_ENGINE |
| `freezeMode` | choice | - | - | Smooth Pad | nein | Smooth Pad, Phase Loop, Ping-Pong | POLY_ENGINE |
| `freezePitchFollow` | choice | - | - | Frozen | nein | Frozen, Live Input | FACTOR_RESOLVER |
| `freezeXfadePct` | float | 2.0 … 50.0 | 1.0 | 30.0 | ja | - | POLY_ENGINE |
| `freezeAutoLevel` | bool | - | - | true | ja | - | POLY_ENGINE |
| `sustainMode` | choice | - | - | Hold Notes | nein | Hold Notes, Freeze | FACTOR_RESOLVER |
| `freezeMidiCc` | int | 0 … 119 | 1 | 0 | nein | - | FACTOR_RESOLVER |
| `envAttackMs` | float | 0.0 … 2000.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `envDecayMs` | float | 0.0 … 2000.0 | 1.0 | 0.0 | ja | - | POLY_ENGINE |
| `envSustainPct` | float | 0.0 … 100.0 | 1.0 | 100.0 | ja | - | POLY_ENGINE |
| `envReleaseMs` | float | 20.0 … 4000.0 | 1.0 | 20.0 | ja | - | POLY_ENGINE |
| `harmonySlot9` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot10` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot11` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot12` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot13` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot14` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot15` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
| `harmonySlot16` | choice | - | - | Off | ja | Off, Bass, Baritone, Tenor, Alto, Soprano, Follow -3rd, Follow +3rd, Follow +5th | POLY_ENGINE |
<!-- END GENERATED -->

`voiceCharacter` lebt im **Humanize**-Deck (Karte `VOCAL CHARACTER`) und ist an
`Humanize Amount` gekoppelt (`effChar = Humanize Amount × Voice Character`).
Der Humanizer liefert je Stimme deterministisch zufällige, 35 ms geglättete
Tilt-/Hauch-/Grit-Koordinaten (sichtbar auch in `Unison` und `Fixed Stack`),
darüber liegt der Register-Bias (festere, grittige Bässe; weichere, luftige
Soprane). Aktiv in `Formant = Preserve` und `Flat` auf allen fünf Motoren
(Phase Vocoder, WSOLA, PSOLA, Pitch-Sync FFT und Multi-Res FFT); `0 %` (oder
`Humanize Amount = 0 %` oder `Formant = Off`) ist ein bit-identischer Bypass,
0 ms Extra-Latenz.

`formantLookahead` (Karte `FORMANT STAGE`) zentriert die LPC-Formantanalyse
auf das zu verschiebende Audio. `Off` (Default) bleibt bei **0 ms**
Zusatzlatenz und 100 % bit-identischen Referenzen. `On` ergänzt auf WSOLA,
PSOLA, Pitch-Sync FFT und Multi-Res FFT **+6,7 ms** (320 Samples @ 48 kHz,
samplerate-skaliert) für präzise Formanten bei schnellen Sprachübergängen;
im Phase Vocoder bleibt der Schalter wirkungslos (0 ms). Der Wechsel ist
nicht automatisierbar und läuft klickfrei über den Poly-Swap.

## 10. Audio Freeze & Voice ADSR (WP-114 / WP-114b)

`freezeActive` schaltet eine **Vor-Stufe vor Pitch-Engine und Detektor**:
Der Live-Eingang wird in einem vorallokierten 8-s-Double-Buffer gesammelt und
per O(1)-Zeigertausch als Loop eingefroren. Der Loop speist Motor und Detektor,
während der **Dry-Zweig weiterhin den Live-Mikrofoneingang** nutzt
(Dry-Override nur bei aktivem Freeze; `Dry/Wet = 0 %` bleibt reines Live-Signal).
Es gibt **0 ms Zusatzlatenz** und keinen Motor-Rebuild. Im Default (`Off`)
bleibt der Signalweg 100 % bit-identisch.

- **Hold-to-Sample (`freezeActive`, UI-Hold, CC64, `freezeMidiCc`):** Alle
  Trigger-Quellen laufen über dieselbe Zustandsmaschine. Halten ≥ 180 ms
  tastet auf und friert beim Loslassen ein (maximal 8 s, danach automatischer
  Commit); ein kurzer Tipp < 180 ms löscht einen eingefrorenen Loop oder ist
  im Live-Zustand wirkungslos. Der `×`-Knopf der UI löscht sofort.
- `freezeMode`:
  - `Smooth Pad` (Default): wandernde, phasenkorrelierte überlappende
    Hann-Körner mit RMS-Pegelung je Korn.
  - `Phase Loop`: vorwärts laufender Loop mit zentrierter Phasenkorrelation
    und exakt energiererhaltendem Crossfade.
  - `Ping-Pong`: vorwärts/rückwärts mit zentrierter Korrelation an beiden
    Wendepunkten und exakt energiererhaltendem Crossfade.
- `freezeXfadePct` (2..50 %, Default 30 %) skaliert das Überblendfenster
  anteilig zur Loop-Länge; die UI zeigt zusätzlich die wirksame Länge in ms.
  `Smooth Pad` bildet den Prozentwert auf 25..90 ms Korn-Hop ab.
- `freezePitchFollow` (`Frozen` / `Live Input`): Bei `Live Input` wird der
  Live-Mikrofoneingang an den Detektor gegeben und der eingefrorene Vokal
  relativ zur während der Aufnahme erfassten Quell-f0 auf die live gesungene
  Melodie kompensiert (Scale, MIDI Chord, Free, Fixed Stack, MIDI Mono/Poly
  und Sidechain). `Frozen` hält die eingefrorene Tonhöhe fest.
- `freezeAutoLevel` normalisiert den Loop auf −18 dBFS mit −1-dBFS-Peakdeckel;
  unter −54 dBFS wird nicht angehoben. Die 128-Bin-Wellenformvorschau wächst
  während der Aufnahme mit und wird beim Unfreeze sauber genullt.
- `sustainMode` bestimmt die Rolle von CC64: `Hold Notes` (klassisch) oder
  `Freeze` (Hold-to-Sample; CC64 wird konsumiert und hält keine MIDI-Noten).
  `freezeMidiCc` (1..119) ist ein optionaler eigener Freeze-CC mit identischer
  Hold-to-Sample-Logik; CC1, CC64 und CC120/123 behalten ihre Rollen.
- `envAttackMs`, `envDecayMs`, `envSustainPct`, `envReleaseMs` bilden eine
  Per-Voice-ADSR für **MIDI-Noten** (`MIDI Mono` / `MIDI Poly`) sowie für
  **`MIDI Chord`- und `Scale`-Stimmen**. In `MIDI Chord` und `Scale` löst
  jeder bereits aktive Slot, dessen Zielnote sich ändert (Akkordwechsel,
  Live Input / Choir Motion), einen eigenen Re-Attack aus; unveränderte bzw.
  gerollt angeschlagene Töne laufen ruhig durch. Ein bereits klingender Slot
  fährt dafür 15 ms weich auf `0` und startet dann den neuen Attack
  (Pitch/Glide bleiben unberührt); bei `Attack ≤ 0,5 ms` blendet eine
  5-ms-Anticlick-Rampe direkt auf `1`. Default `0 / 0 / 100 / 20 ms` ist
  bit-identisch zum alten Anticlick-Verhalten. Gehaltene Stimmen aus `Free`,
  `Sidechain` und `Fixed Stack` bleiben unberührt, Voice-Stealing nutzt
  weiterhin die schnellen 20 ms. Die ADSR-Kurve im Deck ist strikt
  proportional in Millisekunden (Attack = 0 ms springt am linken Rand
  senkrecht auf 100 %).
