# PitchLab — Signalpfade und Parameter-Wirkstellen

**Zweck:** Dieses Dokument zeigt auf einen Blick, welches Signal wohin fließt
und **wo** die einzelnen Einstellungen wirken — getrennt nach Betriebsmodus.

**Stand:** Der Modus `REFERENCE` (UI „Input 2“) ist **implementiert**:
eigener Quellmodus, `Follow Reference` entfällt, Referenzdetektor 25–1200 Hz
mit Zweipfad, Start-Snap und Diagnosezeilen im Editor. Die Intervall-Offset-
Regler (`refOctaveOffset`/`refSemitoneOffset`) sind **nicht** implementiert
(Transposition erfolgt über `pitchSemitones`).

---

## Legende

| Symbol | Bedeutung |
|---|---|
| durchgezogener Pfeil | Audio- oder Steuersignalfluss |
| gestrichelter Pfeil | Parameter/Wert wirkt auf eine Stufe |
| `input_1` | Hauptsignal (Kanal 0) — **einzige audio-seitig verarbeitete Quelle** |
| `input_2` | Referenzsignal (Kanal 1) — **ausschließlich Steuersignal** |
| `f0_1` / `f0_2` | erkannte Grundfrequenz von `input_1` / `input_2` |
| Gate | Output-Stummschaltung (reine Amplituden-Multiplikation, keine Latenzänderung) |

---

## 1. Gesamtübersicht — gemeinsame Teile

Diese Stufen sind in **allen** Modi vorhanden. Die Modus-Diagramme unten zeigen
nur noch, welche Wege aktiv sind.

```mermaid
flowchart LR
    subgraph IN["Audio-Eingaenge"]
        I1["input_1<br/>Hauptsignal"]
        I2["input_2<br/>Referenzsignal"]
    end

    subgraph ANA["Analyse — parallel, 0 Samples Audiolatenz"]
        D1["Hauptdetektor<br/>YIN CMNDF, 12 kHz<br/>25 bis 1200 Hz, Zweipfad"]
        D2["Referenzdetektor<br/>YIN CMNDF, 12 kHz<br/>25 bis 1200 Hz, Zweipfad"]
        RT["Referenz-Tracker<br/>Belegt-Erkennung 100 ms<br/>Faktor f0_2 durch f0_1<br/>Hold und Glaettung"]
    end

    subgraph CTRL["Steuerung"]
        MI["MIDI-In<br/>Noten, Sustain, Bend"]
        BEND["PL_Bend<br/>10 ms Glaettung"]
        RES["FactorResolver<br/>Ziel-Faktor mono"]
        POLY["Poly-Engine<br/>bis 8 Stimmen<br/>Stimme 0 Carrier"]
    end

    subgraph AUD["Audio-Pfad"]
        ENG["Pitch-Engine<br/>FFT Phasen-Vocoder<br/>Faktor 0.25 bis 4.0"]
        GATE["Output-Gate<br/>Stummschaltung"]
        CAR["carrierLevel<br/>Ausgangsverstaerkung mono"]
    end

    subgraph OUT["Ausgaenge"]
        O["Audio Out<br/>Stereo, aus input_1"]
        MO["MIDI-Out<br/>erkannte input_1 Tonhoehe"]
    end

    subgraph P["Parameter"]
        PS["pitchSource"]
        PR["pitchReference"]
        PST["pitchSemitones"]
        OFS["refOctaveOffset<br/>refSemitoneOffset"]
        GL["glideMs"]
        BR["bendRange"]
        VM["voiceMix"]
        DW["dryWet"]
        SP["spread"]
    end

    I1 --> D1
    I2 --> D2
    I1 --> ENG
    D1 --> RES
    D1 --> POLY
    D2 --> RT
    RT --> RES
    MI --> BEND
    BEND --> RES
    MI --> POLY
    RES --> ENG
    POLY --> ENG
    ENG --> GATE --> CAR --> O
    D1 --> MO

    PS -.-> RES
    PR -.-> RES
    PST -.-> ENG
    OFS -.-> RT
    GL -.-> ENG
    BR -.-> BEND
    VM -.-> POLY
    DW -.-> POLY
    SP -.-> POLY
```

**Feste Regeln (gelten überall):**

- `input_2` ist **nie** hörbar. Ist nur `input_2` belegt und `input_1` still,
  ist der **Ausgang still**.
- Der MIDI-Out speist sich **ausschließlich aus der Detection von `input_1`**.
  Eingehendes MIDI wird konsumiert und **nicht** durchgeschleift; ein
  eingehendes Pitch-Wheel erreicht den MIDI-Out **nicht**.
- Der Analysepfad erhöht die Audiolatenz **nicht**; gemeldet wird
  `FRAME_SIZE + FFT` (Default 128 + 4096 = 4224 Samples).
- Der Faktor wird hart auf **0.25 … 4.0** begrenzt. Wird geclampt, zeigt die
  Diagnose ein **Warndreieck**.

---

## 2. Wo wirkt welcher Parameter?

| Parameter | Wirkt in | Wirkstelle | Wirkung |
|---|---|---|---|
| `pitchSource` | alle | Pfadwahl | `FREE`, `REFERENCE` (Input 2), `MIDI_MONO`, `MIDI_POLY` |
| `pitchReference` | `MIDI_MONO`, `MIDI_POLY` | Resolver / Stimmen-Faktor | Bezug der Noten-Faktorisierung: `Snap to Note`, `Follow Input`, `Fixed A4`; bei `FREE`/`REFERENCE` deaktiviert |
| `pitchSemitones` | alle | Ziel-Faktor | globaler Halbton-Offset; in `FREE` direkter Regler, sonst zusätzlich |
| `refOctaveOffset` | — | — | **nicht implementiert** (Transposition über `pitchSemitones`) |
| `refSemitoneOffset` | — | — | **nicht implementiert** (Transposition über `pitchSemitones`) |
| `fixedReferenceNote` | nur `Fixed A4` | Resolver / Stimmen-Faktor | Bezugsnote der festen Referenz, Default A4 |
| `a4` | Detection, `Fixed A4` | Detektor / Bezug | Kammerton |
| `confidenceGate`, `pitchThreshold` | Detection | Detektor | Voiced-Gate und CMNDF-Schwelle |
| `glideMs` | alle | Engine-Smoothing | Glättung bei Wechseln; Start/Attack wird gesnappt |
| `bendRange` | `MIDI_MONO`, `MIDI_POLY` | `PL_Bend` | Halbton-Umfang des Pitch-Wheels |
| `maxVoices`, `voiceMix` | `MIDI_POLY` | Poly-Engine | Stimmenzahl und Pegelnormierung |
| `dryWet` | `MIDI_POLY` | Poly-Engine | Wet/Dry-Mischung, Dry latenzkompensiert |
| `spread` | `MIDI_POLY` | Poly-Engine | Panning nach Tonhöhe |
| `carrierLevel` | `FREE`, `MIDI_MONO`, `REFERENCE` | Ausgang | Ausgangsverstärkung (Mono-Pfad) |
| `carrierLevel` | `MIDI_POLY` | Poly-Engine | skaliert **nur** Stimme 0 |
| `midiOutEnabled`, `velocityFloor`, `velocityCeiling` | MIDI-Out | `pl_midi_out` | Note/Bend-Ausgabe und Velocity-Kennlinie |
| `fftSize`, `oversampling` | alle | Engine-Re-Init | Latenz und Klangauflösung |

---

## 3. Modus `FREE`

Nur der `pitchSemitones`-Regler bestimmt die Tonhöhe. Detection/MIDI sind
Steuer-Nebenpfade (MIDI-Out), das Gate ist **immer offen**.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor"]
    I1 --> E["Pitch-Engine"]
    PST["pitchSemitones<br/>2 hoch s durch 12"] --> E
    E --> G["Gate immer offen"] --> O["Audio Out"]
    D --> MO["MIDI-Out"]
    PR["pitchReference<br/>wirkungslos"] -.-> E
    MI["MIDI-In<br/>nur MIDI-Out-Quelle"] -.-> MO
```

---

## 4. Modus `MIDI_MONO`

Die gespielte Note bestimmt monophon den Ziel-Faktor. Ohne gehaltene Note ist
der Ausgang **stumm** (Sustain CC64 wird berücksichtigt).

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor<br/>f0_1"]
    I1 --> E["Pitch-Engine"]
    D --> R["FactorResolver<br/>Snap, Follow Input, Fixed A4"]
    MI["MIDI-In<br/>Note, Sustain, AllNotesOff"] --> R
    PB["Pitch-Wheel"] --> B["PL_Bend<br/>bendRange"]
    B --> R
    PR["pitchReference"] -.-> R
    PST["pitchSemitones"] --> E
    R --> E
    E --> G{"Note klingt?"}
    G -- ja --> O["Audio Out"]
    G -- nein --> S["stumm<br/>10 ms Fade"]
    D --> MO["MIDI-Out<br/>nur input_1, ohne Bend"]
```

---

## 5. Modus `MIDI_POLY`

Alle gehaltenen Noten harmonisieren dasselbe Signal aus `input_1`. Stimme 0 ist
der Carrier. Ohne klingende Stimme ist der Ausgang **stumm**.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor<br/>f0_1"]
    I1 --> PE["Poly-Engine<br/>bis 8 Stimmen<br/>Stimme 0 Carrier"]
    D --> PE
    MI["MIDI-In<br/>Noten, Sustain"] --> PE
    PB["Pitch-Wheel"] --> B["PL_Bend"]
    B --> PE
    PR["pitchReference<br/>Snap, Follow Input, Fixed A4"] -.-> PE
    PST["pitchSemitones"] -.-> PE
    VM["voiceMix"] -.-> PE
    DW["dryWet"] -.-> PE
    SP["spread"] -.-> PE
    CL["carrierLevel<br/>nur Stimme 0"] -.-> PE
    PE --> G{"Stimme klingt?"}
    G -- ja --> O["Audio Out"]
    G -- nein --> S["stumm<br/>10 ms Fade"]
    D --> MO["MIDI-Out<br/>nur input_1, ohne Bend"]
```

> **Hinweis:** In `MIDI_POLY` gibt es keinen per-Stimme-Audioreferenzpfad.
> `Follow Reference` wird dort nicht mehr angeboten; die verbleibenden
> Referenzen beziehen sich auf `input_1`.

---

## 6. Modus `REFERENCE` — implementiert (UI „Input 2“)

Ziel: Bass auf `input_2`, Mikrofon auf `input_1`. Die Stimme folgt der
Basslinie; optional um Oktaven/Halbtöne transponiert, damit sie nicht in den
Bassbereich heruntergepitched wird.

**Ziel-Faktor:**

```
Faktor = (f0_2 / f0_1) * 2^(pitchSemitones/12)
```

> `refOctaveOffset`/`refSemitoneOffset` sind **nicht** implementiert. Für eine
> Transposition der Referenz dient der globale `pitchSemitones`-Offset (der
> das Ergebnis bei Bedarf aus dem Bassbereich hebt).

Beispiel: Stimme E3 (164,8 Hz), Bass E1 (41,2 Hz), Offset +2 Oktaven →
`(41,2 / 164,8) * 4 = 1.0` → Ausgang bleibt **E3**.

**Verhalten:**

- Kein MIDI nötig; anliegende MIDI-Noten werden **ignoriert**.
- Ausgang bleibt **hörbar** (kein Stummschalten), verarbeitet wird `input_1`.
- Nie eine gültige Referenz → Faktor `1.0` (bzw. nur `pitchSemitones`).
- Referenz vorhanden und geht verloren → **letzten gültigen Faktor halten**.
- Erster gültiger Referenzwert bzw. Moduswechsel → **Start-Snap** ohne
  Glättung, danach normale Glättung.
- `pitchReference` ist in diesem Modus **wirkungslos** und wird deaktiviert.

```mermaid
flowchart LR
    I2["input_2<br/>Bass-Referenz"] --> D2["Referenzdetektor<br/>25 bis 1200 Hz<br/>Zweipfad"]
    D2 --> RT["Referenz-Tracker<br/>Belegt, Hold, Glaettung, Start-Snap"]
    I1["input_1<br/>Stimme"] --> D1["Hauptdetektor<br/>f0_1"]
    D1 --> RT
    I1 --> E["Pitch-Engine"]
    RT --> F["Referenzfaktor<br/>f0_2 durch f0_1"]
    PST["pitchSemitones"] -.-> E
    F --> E
    MI["MIDI-In<br/>ignoriert"] -.-> F
    E --> G["Gate immer offen"] --> O["Audio Out"]
    D1 --> MO["MIDI-Out<br/>nur input_1"]
    RT --> DIAG["Diagnose<br/>Ref Hz, Note, active"]
```

---

## 7. Pitch-Wheel: gewünschtes Verhalten

| Aspekt | Verhalten |
|---|---|
| Weg zum MIDI-Out | **nie** — eingehendes Pitch-Wheel wird nicht durchgereicht |
| `MIDI_MONO` / `MIDI_POLY` | verschiebt die **gespielten Noten** um `bendRange` Halbtöne bei Vollausschlag |
| Glättung | eigener 1-Pol mit **10 ms** (unabhängig von `glideMs`) |
| erkannte Tonhöhe / MIDI-Out | bleibt unbeeinflusst (nur `input_1`-Detection) |
| `FREE` | wirkungslos |

> **Prüfung (implementiert, kein Bug):** Der frühere offene Punkt ist
> **widerlegt**. Die vollständige Kette `FactorResolver → PL_Bend →
> Halbton-Offset → Engine` wurde in
> [`tests/bend_repro_test.c`](../tests/bend_repro_test.c) nachgebaut:
> `MIDI_MONO` (Note 69, Bend 12 st) verschiebt 220 Hz → **439,9 Hz**
> (−0,2 cents), `MIDI_POLY` (Offset +12 st, Carrier) 220 Hz → **440,0 Hz**
> (−0,1 cents). Zusätzlich bestätigen `regression` R4/R5 die Skalierung,
> Glättung und Klickfreiheit. Das beobachtete „keine Wirkung“ erklärt sich
> durch `FREE` (dort ist Bend absichtlich wirkungslos) bzw. fehlende
> gehaltene Note (Gate schließt in den MIDI-Modi).

---

## 8. Diagnose in der UI (implementiert)

Zwei feste, tabellarische Zeilen mit Monospace-Schrift, damit der Text nicht
wandert. Die erste Zeile zeigt `input_1` (Hauptsignal), die zweite `input_2`
(Referenz) inklusive Belegt-Status und `active`:

```
In 1: E3  164.8 Hz  voiced
Ref: 41.2 Hz (E1) — active
```

- `In 1:` − erkannte Frequenz/Notenname und voiced-Status (bzw. `-- unvoiced`).
- `Ref:` − `-- (no input)` ohne Belegt-Signal; mit Belegt-Signal Frequenz,
  Notenname und `active` (gültiger Referenzfaktor) bzw. `hold`
  (Belegt, aber aktuell kein gültiger Faktor → letzter Faktor wird gehalten).
- `pitchReference` wird bei `FREE` und `REFERENCE` ausgegraut/deaktiviert.
