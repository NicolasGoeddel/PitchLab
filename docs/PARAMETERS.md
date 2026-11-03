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
```

Die 16 verbleibenden Parameter sind die **15 echten Plugin-Parameter** aus
`createParameterLayout()` plus der von JUCE/VST3 automatisch ergänzte
Bypass-Parameter.
