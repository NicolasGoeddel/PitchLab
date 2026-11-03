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
```

Die verbleibenden Parameter sind die **echten Plugin-Parameter** aus
`createParameterLayout()` (nach dem Mixer-Task 16: 15 bisherige +
`carrierLevel`) plus der von JUCE/VST3 automatisch ergänzte Bypass-Parameter.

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
0.25 … 4.0 begrenzt (das entspricht exakt ±24 Halbtönen):

- **FREE:** Faktor = `pl_semitones_to_factor(pitchSemitones)`.
- **MIDI_MONO:** Basis-Faktor aus der gespielten Note, danach globaler Offset
  `pl_factor_apply_semitones_offset(base, pitchSemitones)`.
- **MIDI_POLY:** Carrier (Stimme 0) und alle Harmonien erhalten denselben
  Halbton-Offset (`pl_poly_engine_set_pitch_offset_semitones`).

Die Engine-API (`sparta_pitchShift_*`) bleibt unverändert faktor-basiert.

### Weitere String-Formate (Host-Anzeige)

| Parameter | Format |
|---|---|
| `glideMs` | `20.0 ms` |
| `a4` | `440.0 Hz` |
| `bendRange` | `2 st` |

### Betroffene Dateien

| Datei | Änderung |
|---|---|
| `src/PluginProcessor.cpp` | Parameterdefinition/Umbennennung, String-Formate, Halbton-Umrechnung in FREE/MIDI_MONO, Poly-Offset |
| `src/dsp/pl_poly_engine.h/.c` | `pl_poly_engine_set_pitch_offset_semitones`, Carrier-/Notenfaktor mit Offset |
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

## 5. Carrier-Level (`carrierLevel`) und Dry/Wet-Mixer

### Parameter `carrierLevel`

| Eigenschaft | Wert |
|---|---|
| ID | `carrierLevel` |
| Anzeigename | `Carrier Level` |
| Bereich | −60.0 … +12.0 dB |
| Schrittweite | 0.1 dB |
| Default | 0.0 dB |
| Automatisierbar | **ja** |
| String-Format | `-6.0 dB` (bei −60 dB: `-inf dB`) |
| LV2 | `units:unit units:decibel`, `lv2:default 0`, `lv2:minimum -60`, `lv2:maximum 12` |

**Wirkung:** skaliert **ausschließlich Stimme 0 (Carrier)** im Wet-Mix; die
Harmoniestimmen bleiben unberührt. Bei −60 dB gilt der Carrier als stumm
(−inf, linearer Faktor 0).

**Wechselwirkung mit der Voice-Mix-Normalisierung:** `carrierLevel` wirkt
**nach** der 1/N-Normierung als eigener Stimmpegel — nicht als Teil der
1/N-Normierung. Der Carrier zählt in der 1/N-Summe weiter als eine aktive
Stimme mit; dadurch macht das Absenken des Carriers die Harmonien **nicht**
lauter (X4: Harmonien ±0,5 dB). Eine Division durch null ist ausgeschlossen,
weil `gsum` auf ≥ 1 begrenzt ist (auch wenn der Carrier allein stumm ist).

**Umsetzung:** `pl_poly_engine_set_carrier_level_db()` setzt einen linearen
Faktor (`0 dB → 1.0`, `−60 dB → 0.0`), der in der Stimmen-Summe nur auf
`v == 0` angewandt wird.

### Dry-Pfad / Latenzkompensation

Der Dry-Zweig läuft über einen Ringpuffer im Poly-Engine. Er wird mit dem
**echten Eingangssample** beschrieben (nicht mit dem Ausgang — sonst
Feedback/Loop bei In-Place-Verarbeitung) und um die **tatsächliche
Wet-Gruppenlaufzeit** verzögert, damit Dry und Wet phasenrichtig stehen.

> **Hinweis Latenz-Audit:** Die *gemeldete* Latenz (`getProcessingDelay` bzw.
> `pl_poly_engine_get_latency`) ist **3200** (128 + 4096 − 4096/4). Die
> *tatsächliche* Gruppenlaufzeit von Codec- und Poly-Pfad beträgt jedoch
> **4224** (= 128 + 4096): Die Formel unterschlägt `stepSize` (= FFT/osamp).
> Der Dry-Ring ist daher auf die tatsächlichen **4224** dimensioniert (X1/X3);
> die gemeldeten 3200 bleiben als Regressions-/Meldewert unverändert
> (Latenz-Audit bleibt offen).
