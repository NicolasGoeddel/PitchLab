# PitchLab — Technischer Kontext für das UI-Redesign

Dieses Dokument fasst die komplette technische Architektur, den modularen Signalpfad, alle einstellbaren Parameter (inkl. Abhängigkeiten und Sichtbarkeitsregeln), die verfügbare Echtzeit-Telemetrie sowie zukünftige Erweiterungspunkte von **PitchLab** an einem Ort zusammen. Es dient als vollständige Arbeitsgrundlage für das Redesign einer intuitiven, modularen und „Lab“-würdigen Benutzeroberfläche.

---

## 1. Produktidentität & Grundprinzipien

- **Was PitchLab ist:** Ein modulares Echtzeit-Pitch-Shift-, Harmonizer- und Audio-Labor-Plugin (aktuell JUCE: LV2, VST3, Standalone; langfristig Migration auf DPF + natives CLAP geplant).
- **Mono-internes Audio-Modell:**
  - `input_1` (Kanal 0) ist die **einzige hörbare Audioquelle** (wird intern mono verarbeitet und erst beim Stereo-Panning / Spread auf L/R verteilt).
  - `input_2` (Kanal 1) ist **ausschließlich Steuersignal** (Referenz-Tonhöhe im Modus `Input 2`) und gelangt niemals in den Audioausgang.
- **Reiner C11-DSP-Kern:** Die gesamte Signalverarbeitung liegt host- und UI-frei in `src/core/`, `src/dsp/`, `src/analysis/`, `src/midi/`. Die UI kommuniziert ausschließlich über:
  1. den kanonischen Parameter-Deskriptor (`src/core/pl_params.{h,c}`, gebunden via APVTS),
  2. atomare UI-Snapshots (`PL_UiState` in `src/core/pl_instance.h`),
  3. Lock-free-Ringpuffer für Audio-/Formant-Visualisierung (`PluginProcessor::readAnalyzerSamples`, `readFormantDiag`).
- **Echtzeit-Regel:** Die UI läuft auf dem Message-Thread (30–60 Hz Timer), liest nur atomare Werte/Ringpuffer und blockiert niemals den Audio-Thread.

---

## 2. Modularer Signalpfad (End-to-End)

Die gesamte Verarbeitung besteht aus klar getrennten, austauschbaren Funktionsblöcken. Diese Modularität sollte sich direkt in der UI widerspiegeln (z. B. als interaktive Signalkette / Rack-Module).

```mermaid
flowchart LR
    subgraph IN["1. Eingaenge"]
        I1["input_1 (Audio Mono)"]
        I2["input_2 (Ref-Steuerung)"]
        MI["MIDI In (Noten, Vel, CC1, CC64, Pitch-Wheel, Aftertouch)"]
    end

    subgraph ANA["2. Parallele Analyse (0 Samples Audiolatenz)"]
        D1["Pitch Detector 1<br/>(YIN/CMNDF, 12 kHz)"]
        D2["Pitch Detector 2<br/>(nur fuer input_2)"]
        RT["Referenz-Tracker<br/>(f0_2 / f0_1)"]
        MO["MIDI Out<br/>(Audio -> MIDI + Bend)"]
    end

    subgraph SEP["3. Pre-Stage: Beatbox / Stem-Separation (optional)"]
        BB["pl_beatbox_sep<br/>Aus (0 ms) | Nativ (DSP) | NN-Modelle (+21,3 ms)<br/>teilt in harm + perc"]
    end

    subgraph CTRL["4. Pitch-Steuerung & Expressivitaet"]
        SRC["Betriebsmodus<br/>FREE | Input 2 | MIDI_MONO | MIDI_POLY"]
        EXPR["Pitch-Wheel, Velocity-Kurve,<br/>Mod-Wheel-LFO (CC1), Aftertouch"]
        POOL["Voice-Pool (1..16 Stimmen)<br/>Noten-Faktor, Glide, Panning"]
    end

    subgraph ENGINE["5. Klangmotor + Formant-Stufe (je aktive Stimme)"]
        LPC_A["LPC-Analyse (shared, 1x)<br/>+ Whitening A_src(z)"]
        MOT["Klangmotor (waehlbar):<br/>0 Phase Vocoder (Cepstrum)<br/>1 PSOLA<br/>2 Pitch-Sync FFT<br/>3 WSOLA<br/>4 Multi-Res FFT (2-Band)"]
        LPC_S["Formant-Synthese<br/>Nativ (1/A_src) | NN-Modelle (1/A_nn)<br/>+ Attack-Burst-Schutz"]
    end

    subgraph MIX["6. Mischung, Bypass & Ausgang"]
        VMIX["Voice-Mix & Stereo-Spread<br/>1/N | 1/sqrt(N) | AUTO_AGC"]
        BYP["Post-Mix Unity Bypass (+0 dB)<br/>perc (bei Beatbox An) ODER<br/>TransientBypass (bei Beatbox Aus, Nicht-PV)"]
        PLMIX["PL_Mix: Dry/Wet (Dry latenzkompensiert)<br/>Wet-Gate (10 ms) + Peak-Limiter (-0,3 dBFS)"]
        OUT["Stereo Audio Out"]
    end

    I1 --> D1 --> MO
    I1 --> BB
    I2 --> D2 --> RT --> SRC
    D1 --> SRC
    MI --> EXPR --> POOL
    SRC --> POOL

    BB -- "harm (oder raw bei Aus)" --> LPC_A --> MOT --> LPC_S --> VMIX
    BB -- "perc (+motorDelay)" --> BYP
    POOL --> MOT

    VMIX --> BYP --> PLMIX --> OUT
    I1 -- "Dry-Ring (+Gesamtlatenz)" --> PLMIX
```

### Latenz-Übersicht (wichtige Live-Anzeige in der UI!)

Die gemeldete Latenz stammt aus einer einzigen Quelle (`pl_instance_latency()`). Ein Wechsel von strukturellen Parametern löst im Hintergrund einen klickfreien Crossfade-Swap (`pl_poly_swap`, 15 ms) aus:

| Baustein / Einstellung | Typische Latenz @ 48 kHz | Wann wirksam? |
|---|---:|---|
| **Phase Vocoder** (`FFT 1024 / 2048 / 4096 / 8192`) | `1152 / 2176 / 4224 / 8320 smp` (`24 / 45 / 88 / 173 ms`) | `engineMotor == 0` |
| **PSOLA** | `~866 smp` (`~18,0 ms`) | `engineMotor == 1` |
| **Pitch-Sync FFT** (`psyncWindowMs = 5..200 ms`, Default `40 ms`) | `~3137 smp` (`~65,4 ms` @ 40 ms) | `engineMotor == 2` |
| **WSOLA** | `1400 smp` (`29,2 ms`) | `engineMotor == 3` |
| **Multi-Res FFT** (`FFT 1024 / 2048 / 4096 / 8192`) | `1152 / 2176 / 4224 / 8320 smp` (identisch zu Vocoder) | `engineMotor == 4` |
| **+ Beatbox Bypass** (`Nativ` oder NN-Modell) | **`+1024 smp` (`+21,3 ms`)** (`+2048` bei `> 50 kHz`) | nur wenn `beatboxBypass > 0` (`Aus` = `0 ms`) |
| **Pitch-Detection / Formant-Stufe / Dry-Wet** | `0 smp` Zusatzlatenz | immer |

---

## 3. Vollständige Parameter-Referenz (35 Host-Parameter + 2 UI-Controls)

Quelle der Wahrheit: `src/core/pl_params.{h,c}` (`PL_PARAM_COUNT = 35`; Parameter-IDs und Choice-Indizes dürfen **nie** ohne Migration geändert werden!).

**Legende „Änderung“:**
- **Live (Auto):** Echtzeitfähig, automatisierbar, kein Engine-Neubau.
- **Live (Ctrl):** Echtzeitfähig, nicht als Host-Automation markiert, kein Engine-Neubau.
- **Swap:** Strukturell (ändert Puffer/Latenz), löst klickfreien Hintergrund-Rebuild (`pl_poly_swap`) aus.

### Modul A — Pitch-Steuerung & Betriebsmodus (5 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 9 | `pitchSource` | Pitch Source | Choice | `0: FREE`, `1: Input 2`, `2: MIDI_MONO`, `3: MIDI_POLY` | `0 (FREE)` | Live (Ctrl) | Bestimmt den Haupt-Steuermodus und das Wet-Gate |
| 10 | `pitchReference` | Pitch Reference | Choice | `0: Snap to Note`, `1: Follow Input`, `2: Fixed A4` | `0 (Snap)` | Live (Ctrl) | **Nur wirksam in `MIDI_MONO` / `MIDI_POLY`** |
| 4 | `fixedReferenceNote` | Fixed Reference Note | Int | `0..127` (MIDI-Note, z. B. `69 = A4`) | `69 (A4)` | Live (Ctrl) | **Nur wirksam bei `pitchReference == Fixed A4`** (in MIDI-Modi) |
| 0 | `pitchSemitones` | Pitch (semitones) | Float | `-24.00 .. +24.00 st` (Schritt `0.01`) | `0.00 st` | Live (Auto) | In `FREE`: absoluter Pitch; in allen anderen Modi: additiver Offset. Gesamt-Faktorbereich intern `0.125 .. 16.0` (`-3` bis `+4` Oktaven) |
| 11 | `glideMs` | Glide | Float | `0 .. 300 ms` (Schritt `1`) | `80 ms` | Live (Auto) | `0` = aus; wirkt einheitlich in allen 5 Motoren (Start neuer Stimmen snapt immer sofort) |

### Modul B — Klangmotor / Engine-Slot (6 Host-Parameter + 2 UI-Only Controls)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Gilt für Motor(en) |
|---:|---|---|---|---|---|---|---|
| 18 | `engineMotor` | Engine Motor | Choice | `0: Phase Vocoder`, `1: PSOLA`, `2: Pitch-Sync FFT`, `3: WSOLA`, `4: Multi-Res FFT` | `0 (PV)` | **Swap** | Haupt-Auswahl des Klangmotors |
| 1 | `fftSize` | FFT Size | Choice | `0: 1024`, `1: 2048`, `2: 4096`, `3: 8192` | `2 (4096)` | **Swap** | **Nur `Phase Vocoder` (0) & `Multi-Res FFT` (4)** |
| 2 | `oversampling` | Oversampling | Choice | `0: 4`, `1: 8` | `0 (4)` | **Swap** | **Nur `Phase Vocoder` (0) & `Multi-Res FFT` (4)** |
| 26 | `psyncWindowMs` | Pitch-Sync Window | Float | `5 .. 200 ms` (Schritt `1`) | `40 ms` | **Swap** | **Nur `Pitch-Sync FFT` (2)** (legt feste Latenz fest) |
| 31 | `multiResShortFft` | Multi-Res Short FFT | Choice | `0: Auto`, `1: 512`, `2: 1024`, `3: 2048` | `0 (Auto)` | **Swap** | **Nur `Multi-Res FFT` (4)**. `Auto` = `1024` (≤ 50 kHz) / `2048` (> 50 kHz), stets `< fftSize` |
| 32 | `multiResSplitHz` | Multi-Res Split | Float | `400 .. 4000 Hz` (Schritt `10`) | `1400 Hz` | Live (Auto) | **Nur `Multi-Res FFT` (4)**. Live sweepbar ohne Rebuild! |
| — | *(kein Host-Param)* | Phase-Lock | Choice | `0: Aus`, `1: Phase-Lock`, `2: Gebiet` | Live-UI: `1` | Live (Ctrl) | **Nur `Phase Vocoder` (0) & `Multi-Res FFT` (4)**. Absichtlich kein APVTS-Parameter (A/B-Null-Treue); setter `setPhaseLockMode()` |
| — | *(kein Host-Param)* | Auto (Button) | Button | Klick-Aktion | — | Aktion | **Nur `Multi-Res FFT` (4)**. Setzt `fftSize`, `multiResShortFft = Auto`, `multiResSplitHz = Empfehlung` passend zur Samplerate |

*(Hinweis: `PSOLA` und `WSOLA` haben derzeit keine eigenen Motor-Parameter — ihre Engine-Detailkarte kann stattdessen eine knappe Erklärung + Live-Status wie Periode/Latenz zeigen!)*

### Modul C — Formant-Stufe (5 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 25 | `formantMode` | Formant Mode | Choice | `0: Aus`, `1: Bewahren`, `2: Entfernen` | `0 (Aus)` | Live (Ctrl) | In `Phase Vocoder`: Cepstrum; in allen anderen 4 Motoren (`PSOLA`, `Pitch-Sync`, `WSOLA`, `Multi-Res`): geteilte LPC-/NN-Kette |
| 34 | `formantModel` | Formant Model | Choice | `0: Nativ`, `1..N`: einkompilierte NN-Modelle aus `models/formant/*.json` (z. B. `Default`, `Nicolas`, …) | `0 (Nativ)` | Live (Ctrl) | **Nur aktiv bei `formantMode == Bewahren` und Nicht-Vocoder-Motoren** (reiner Zeigerwechsel, klickfrei, `0` Extra-CPU). Legacy-DAW-Migration: altes `formantMode == 3` → `Mode=1, Model=1` |
| 19 | `formantShiftRatio` | Formant Shift | Float | `0 .. 100 %` (Schritt `1`) | `100 %` | Live (Auto) | `100 %` = Formanten bleiben fix, `0 %` = wandern mit Tonhöhe. **Nur wirksam bei `formantMode == Bewahren` (LPC-Motoren)** |
| 20 | `formantMix` | Formant Amount | Float | `0 .. 100 %` (Schritt `1`) | `100 %` | Live (Auto) | Prägestärke der Formant-Stufe (`0 %` = neutral). **Nur wirksam bei `formantMode != Aus` (LPC-Motoren)** |
| 23 | `lpcOrder` | LPC Order | Int | `4 .. 64` (Schritt `1`) | `64` | Live (Ctrl) | Filterordnung der LPC-Analyse. **Nur wirksam bei LPC-Motoren (`formantMode != Aus`); bei NN-Modellen sind 64 Koeffizienten optimal** |

### Modul D — Beatbox / Percussive-Trennung (1 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 33 | `beatboxBypass` | Beatbox Bypass | Choice | `0: Aus`, `1: Nativ`, `2..M`: einkompilierte NN-Modelle aus `models/beatbox/*.json` (z. B. `Nicolas`) | `0 (Aus)` | **Swap** bei `0 ↔ ≥1`, **Live** bei `Nativ ↔ NN` | Trennt Kicks/Snares/HiHats vor LPC & Pitch-Shifter ab und mischt sie post-mix mit `+0 dB` zeitrichtig zu. Bei `Aus`: `0 ms` Extra-Latenz, `0 %` CPU; bei `≥1`: `+21,3 ms` Latenz, alter `TransientBypass` pausiert automatisch |

### Modul E — Stimmen, Mischung & Stereo-Ausgang (4 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 12 | `maxVoices` | Max Voices | Int | `1 .. 16` (Schritt `1`) | `4` | Live (Ctrl) | **Nur relevant in `MIDI_POLY`** (`FREE`/`Input 2`/`MIDI_MONO` nutzen immer 1 Stimme). Unbenutzte Stimmen kosten `0 %` CPU |
| 13 | `voiceMix` | Voice Mix | Choice | `0: SUM_1_OVER_N`, `1: SUM_1_OVER_SQRT_N`, `2: AUTO_AGC` | `0 (1/N)` | Live (Ctrl) | Lautstärke-Normierung bei mehreren Stimmen (`AUTO_AGC` vergleicht latenzausgerichtet gegen Dry bzw. `Dry − Perc`) |
| 15 | `spread` | Spread | Float | `0 .. 100 %` (Schritt `0.1`) | `35 %` | Live (Auto) | Tonhöhen-basiertes Stereo-Panning (tiefste Stimme links, höchste rechts, `100 ms` Glättung). **Nur hörbar bei ≥ 2 Stimmen & Stereo-Out** |
| 14 | `dryWet` | Dry/Wet | Float | `0 .. 100 %` (Schritt `0.1`) | `100 %` | Live (Auto) | `0 %` = nur latenzkompensiertes Dry, `100 %` = nur Wet (`20 ms` Glättung). Dry wird nie gemutet |

### Modul F — MIDI-In Expressivität (4 Parameter)

*(Hinweis: Native MIDI-CCs / Pitch-Wheel / Aftertouch laufen in LV2 und Standalone direkt; im VST3-Build ist `JUCE_VST3_EMULATE_MIDI_CC_WITH_PARAMETERS=0`, um 2080 künstliche VST3-Parameter zu vermeiden.)*

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 27 | `pitchWheelRange` | Pitch-Wheel Range | Int | `0 .. 24 st` (Schritt `1`) | `2 st` | Live (Ctrl) | Eingehendes Pitch-Wheel in **allen 4 Modi** (`0` = aus). Unabhängig von `bendRange` (MIDI-Out)! |
| 28 | `velocityDepth` | Velocity Depth | Float | `0 .. 100 %` (Schritt `1`) | `0 %` | Live (Auto) | Quadratische Velocity-Lautstärkekurve je Stimme (`0 %` = alle gleich laut). **Nur in `MIDI_MONO` / `MIDI_POLY`** |
| 29 | `modDepthCents` | Mod Depth | Float | `0 .. 200 ct` (Schritt `1`) | `50 ct` | Live (Auto) | Max. Vibrato-Tiefe für CC1 (Mod-Wheel) & Aftertouch-Vibrato; jede Stimme hat leicht eigene LFO-Frequenz (`5,0 + 0,08·v Hz`) & Phasenlage |
| 30 | `aftertouchMode` | Aftertouch | Choice | `0: Aus`, `1: Lautstaerke`, `2: Vibrato` | `0 (Aus)` | Live (Ctrl) | Unterstützt Channel Pressure & Poly Aftertouch |

### Modul G — Pitch-Detection / Analyse (6 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 3 | `a4` | A4 Reference | Float | `400.0 .. 480.0 Hz` (Schritt `0.1`) | `440.0 Hz` | Live (Ctrl) | Kammerton für Detektion, Notenraster & MIDI-Out |
| 21 | `pitchMinHz` | Pitch Min | Float | `20 .. 500 Hz` (Schritt `1`) | `25 Hz` | Live (Ctrl) | Untere Suchgrenze (25 Hz deckt 5-Saiter-E-Bass B0 ab; für Gesang spart ~60–80 Hz Fehltrigger) |
| 22 | `pitchMaxHz` | Pitch Max | Float | `500 .. 2000 Hz` (Schritt `1`) | `1200 Hz` | Live (Ctrl) | Obere Suchgrenze (inkl. physikalischer Oktavprüfung) |
| 5 | `confidenceGate` | Confidence Gate | Float | `0.00 .. 1.00` (Schritt `0.01`) | `0.70` | Live (Ctrl) | Mindest-Konfidenz (`1 - CMNDF`) für `voiced` |
| 6 | `pitchThreshold` | CMNDF Threshold | Float | `0.050 .. 0.500` (Schritt `0.001`) | `0.150` | Live (Ctrl) | YIN-CMNDF-Schwelle für Periodenwahl |
| 24 | `trackingResponsiveness` | Tracking | Float | `0.20 .. 4.00 x` (Schritt `0.05`) | `1.00 x` | Live (Auto) | Zeitkonstanten-Faktor der `f0`-Glättung (`< 1` flinker, `> 1` ruhiger) |

### Modul H — MIDI-Out / Audio-zu-MIDI (4 Parameter)

| # | Parameter-ID | UI-Label | Typ | Bereich / Auswahl | Default | Änderung | Wann aktiv / Besonderheiten |
|---:|---|---|---|---|---|---|---|
| 7 | `midiOutEnabled` | MIDI Out | Bool | `Aus / An` | `An (1)` | Live (Auto) | Sendet erkannte `input_1`-Tonhöhe als MIDI-Noten + Pitch-Bend (latenzausgerichtet) |
| 8 | `bendRange` | MIDI Out Bend | Int | `1 .. 24 st` (Schritt `1`) | `2 st` | Live (Ctrl) | Pitch-Bend-Skalierung des **MIDI-Ausgangs** (muss zum externen Synth passen). **Nur aktiv bei `midiOutEnabled == An`** |
| 16 | `velocityFloor` | Velocity Floor | Float | `-90.0 .. -12.0 dBFS` (Schritt `0.1`) | `-48.0 dBFS` | Live (Auto) | Unterer Pegel für MIDI-Out Velocity `1`. **Nur aktiv bei `midiOutEnabled == An`** |
| 17 | `velocityCeiling` | Velocity Ceiling | Float | `-30.0 .. 0.0 dBFS` (Schritt `0.1`) | `-6.0 dBFS` | Live (Auto) | Oberer Pegel für MIDI-Out Velocity `127`. **Nur aktiv bei `midiOutEnabled == An`** |

---

## 4. Verfügbare Live-Telemetrie & Visualisierungs-Daten

### Bereits heute direkt im Kern / `PluginProcessor` vorhanden (sofort nutzbar!)
- **Atomarer `PL_UiState`-Snapshot** (`processorRef.uiSnapshot()`):
  - **Haupt-Analyse (`input_1`):** `f0` (Hz), `note` (MIDI `0..127` / `-1`), `cents` (`-50..+50`), `confidence` (`0..1`), `voiced` (`0/1`), `effectiveFactor` (aktuell wirksamer geglätteter Pitch-Faktor)
  - **Referenz-Analyse (`input_2`):** `refF0`, `refNote`, `refCents`, `refActive` (Signal liegt an), `refVoiced`, `refValid` (Faktor aktiv)
  - **Stimmen-Pool (`0..15`):** `activeVoices`, `voiceNote[16]`, `voiceState[16]` (`IDLE`, `PRIMING`, `ACTIVE`, `RELEASING`, `STEALING`), `playedNote`
  - **MIDI-Out:** `midiNote`, `bend14` (`0..16383`)
  - **System:** `latency` (exakte gemeldete Gesamtlatenz in Samples), `buildInfoText` (Version, Git-Hash, Zeitstempel, dirty)
- **Echtzeit-Analyzer-Daten (`PluginProcessor`):**
  - `readAnalyzerSamples(dstIn, dstOut, n)`: neueste Mono-Audio-Samples von Eingang & Ausgang (für FFT-Spektrum, Wasserfall-Spektrogramm, Pegelmeter, Oszilloskop).
  - `readFormantDiag(kSrc[64], kNn[64], &factor, &nnValid)`: alle 64 Quell- und NN-Ziel-Reflexionskoeffizienten (für Echtzeit-Formanthüllkurven-Overlay im Spektrum).

### Leicht nachrüstbare Kern-Telemetrie (für „Engine X-Ray“ / Lab-Diagnose)
Diese Größen existieren bereits im Audio-Thread und müssten bei Bedarf nur als 1–2 `_Atomic float`/`int`-Felder in `PL_UiState` gespiegelt werden:
- **Beatbox-Separation-Pegel:** `uiHarmRms` vs. `uiPercRms` (für Dual-Meter / Trennungs-Aktivität) + optional die 40 Band-Masken `mH[0..39]` für eine Live-Spektralmasken-Anzeige!
- **Dynamik-/Schutz-LEDs:** `uiTransientBypassActive` (`0..1`), `uiLpcBurstGain` (`0.02..1.0`, zeigt Eingriff des Attack-Schutzes), `uiAgcGain` (AUTO_AGC-Regelwert), `uiLimiterGr` (Peak-Limiter Gain-Reduction in dB).
- **MIDI-In Live-Monitor:** aktueller `modWheel` (`0..1`), `pitchBendIn` (`-1..+1`), `channelPressure` (`0..1`), `sustainDown` (`0/1`).
- **Spektral-/Bin-Diagnose (bereits rein aus `f0`, `sampleRate`, `fftSize`, `multiResShortFft` in der UI berechenbar!):**
  - Fenster-Hauptkeulenbreite `lobeHz = 4 · sr / N` (bzw. `4 · sr / N_short` im Multi-Res-Hochband).
  - Sobald `f0 < lobeHz` (Obertöne überlappen sich im selben FFT-Bin, z. B. `E3 = 165 Hz` in `N=512` mit `375 Hz` Keule!), kann die UI direkt eine kleine **„Oberton-/Bin-Überlappung“**-Markierung im Spektrum bzw. neben `FFT Size` / `Short FFT` einblenden!

---

## 5. Modulare Erweiterungspunkte (worauf das UI-Konzept vorbereitet sein sollte)

PitchLab wächst stetig weiter — das neue UI-Design sollte dafür **feste Steckplätze** vorsehen, statt bei jedem neuen Modul das Layout zu sprengen:

1. **Klangmotoren (`engineMotor`, aktuell 5):**
   - Zukünftig denkbar: verbesserter TD-PSOLA, Granular-Engine, weitere Phase-Vocoder-/Spectral-Varianten, Neural Vocoder.
   - **UI-Folge:** Motor-spezifische Parameter gehören in eine **kontextabhängige Engine-Detailkarte / Engine-Tab-Ansicht** (zeigt nur die Regler des gewählten Motors — z. B. für `Multi-Res FFT` die Regler `FFT Size`, `Oversampling`, `Phase-Lock`, `Short FFT`, `Split Hz`, `Auto`, für `Pitch-Sync FFT` nur `Window ms`, für `WSOLA`/`PSOLA` eine saubere Info-/Diagnosekarte).
2. **Formant-Algorithmen & dynamische Modell-Listen (`models/formant/*.json`):**
   - Neue NN-Modelle entstehen per CLI und erweitern `formantModel` automatisch beim Kompilieren (aktuell `Nativ`, `Default`, `Nicolas`, …; perspektivisch auch weitere klassische Verfahren wie World/CheapTrick oder Cepstrum-Option für Multi-Res).
   - **UI-Folge:** Modell-Dropdown mit genug Breite für sprechende Namen + künftiger Platz für Formant-Visualisierung (Quell- vs. Ziel-Hüllkurve).
3. **Pitch-Detection-Algorithmen (aktuell 1: YIN/CMNDF):**
   - Zukünftig denkbar: Auswahl des Detektors (z. B. `YIN/CMNDF`, `pYIN`, `Vocal-Fry-Spezial`, leichtes Neural-F0 wie SwiftF0/CREPE-tiny), eigene Detektor-Parameter je Algorithmus.
   - **UI-Folge:** Detektion als eigener sauberer Block/Tab mit Platz für ein künftiges `Detector Algorithm`-Dropdown.
4. **Pre-Processing / Stem-Separation (`models/beatbox/*.json`):**
   - Aktuell `Beatbox Bypass` (`Aus / Nativ / <NN-Modelle>`). Zukünftig denkbar: Sensitivitäts-/Mix-Regler (`Perc Level` / `Threshold`), Noise-Gate oder De-Esser als weitere Pre-Stufe.
5. **Harmonizer- & MIDI-Intelligenz (Backlog-Potenzial):**
   - Zukünftig denkbar: Skalen-/Tonart-Quantisierung (*Auto-Tune Scale Lock* für `Snap to Note`), diatonische Harmonien ohne MIDI-Keyboard (Terz/Quinte automatisch zur Tonart), Chord-Memory.
6. **Framework-Perspektive (JUCE → DPF + CLAP, WP-70):**
   - Das Layout- und Komponenten-Konzept (Farben, Modulstruktur, Zeichenlogik, klare Bindung an `PL_ParamDesc`) sollte möglichst sauber modular sein, damit es heute in JUCE (C++) stark aussieht und bei einem späteren Wechsel auf DPF / NanoVG / Dear ImGui oder WebView konzeptionell 1:1 weiterlebt.

---

## 6. Konkrete UI-/UX- & Lab-Visualisierungs-Ideen (Brainstorming-Start)

### A. Layout-Grundidee: „Signal-Chain Header + Visualisierungs-Bühne + Modul-Tabs“
1. **Oben — Interaktive Signalkette (Modular-Strip):**
   - Zeigt den aktiven Signalfluss von links nach rechts als anklickbare Kacheln mit Live-Status-LED und Quick-Toggle:
     `[Input & Detect: E3 165 Hz]` → `[Beatbox: Nicolas ●]` → `[Pitch: MIDI_POLY · 4/16]` → `[Engine: Multi-Res]` → `[Formant: Nicolas ●]` → `[Mix: 100% Wet · 109 ms]`
   - **Sofortiger Nutzen:** Man sieht auf einen Blick, *was* aktiv ist, *wo* gerade Latenz entsteht (Tooltip mit Aufschlüsselung `88 ms Engine + 21 ms Beatbox`) und schaltet Module mit einem Klick stumm/scharf oder springt direkt in deren Detail-Tab.
2. **Mitte — Konfigurierbare Visualisierungs-Bühne (2 Modi oder Split-View):**
   - **Tab 1 — Pitch-Timeline + vertikale Klaviatur (Nutzerwunsch!):**
     - Links eine schlanke vertikale Klaviatur (mit farbig leuchtenden gedrückten MIDI-Noten & aktiven Stimmen `voiceNote[0..15]`).
     - Rechts daneben ein laufender Zeitverlauf (`~5–8 s` History):
       - Erkannte `input_1`-Tonhöhe als fließende Linie (Helligkeit/Farbe = `confidence`, gestrichelt bei `unvoiced`),
       - `input_2`-Referenzspur (im Modus `Input 2`),
       - Zieltonhöhen / effektive gepitchte Stimmen als farbige Spuren,
       - Optional kleine Marker für erkannte Beatbox-Hits / Transienten auf der Zeitachse!
   - **Tab 2 — Spektrum + Formant-Hüllkurven + Split-Overlay:**
     - Weiterentwicklung des bestehenden `SpectrumAnalyzer`: Input- vs. Output-Spektrum, Quell-LPC- vs. NN-Formant-Hüllkurve, und bei `Multi-Res FFT` eine **direkt ziehbare vertikale `Split Hz`-Linie** inklusive markiertem Tief-/Hochband und optionaler **Bin-Kollisions-Warnung** (wenn `f0` unter die Fensterkeulen-Breite fällt)!
   - **Tab 3 — Wasserfall-Spektrogramm (Nutzerwunsch!):**
     - Laufendes Zeit-Frequenz-Spektrogramm (Input / Output / optional Beatbox-Percussive-Anteil farbcodiert), um Kicks, HiHats, Vibrato und Formant-Bänder live zu sehen.
   - **Tab 4 — „Engine X-Ray“ (Live-Diagnose):**
     - Übersicht der 16 Stimmen-Slots (Note, State, Pan-Position, Velocity/Aftertouch-Pegel), Beatbox Harm-vs-Perc-Meter, LPC-Attack-Guard/AGC/Limiter-Meter, MIDI-In-Monitor (Mod-Wheel, Pitch-Wheel, Sustain, Aftertouch).
3. **Unten — Aufgeräumte Modul-Tabs / Kacheln (statt langer Parameter-Wand):**
   - **Quick-Bar (immer sichtbar):** `Pitch Source`, `Pitch (semitones)`, `Engine Motor`, `Formant Mode/Model`, `Beatbox Bypass`, `Dry/Wet` — alles fürs Live-Spielen ohne Tab-Wechsel!
   - **Modul-Tabs darunter:**
     - **`Engine`** (zeigt sauber **nur** die Parameter des gewählten Motors + Engine-Kurzinfo/Latenz)
     - **`Formant & Beatbox`** (`Formant Mode`, `Model`, `Shift`, `Amount`, `LPC Order` + `Beatbox Bypass`)
     - **`Voices & Mix`** (`Max Voices`, `Voice Mix`, `Spread`, `Dry/Wet`, `Glide`)
     - **`MIDI & Expression`** (links `MIDI In`: `Pitch-Wheel Range`, `Velocity Depth`, `Mod Depth`, `Aftertouch`; rechts `MIDI Out`: `Toggle`, `MIDI Out Bend`, `Velocity Floor/Ceiling`)
     - **`Detection`** (`A4`, `Pitch Min/Max`, `Confidence Gate`, `CMNDF Threshold`, `Tracking`, `Fixed Reference Note`)

### B. Wichtige technische Leitplanken für den UI-Redesign-Chat
- **Test-Vertrag `ui_param_coverage` beachten:** Alle 35 registrierten Deskriptor-Parameter aus `pl_params.c` **müssen** weiterhin an echte JUCE-Controls/Attachments gebunden sein (auch wenn sie in Tabs liegen — versteckte Tab-Komponenten bleiben im Editor-Tree und bestehen `ui_param_coverage`!).
- **Keine Parameter-IDs oder Choice-Indizes ändern** (sonst brechen `params_contract`, `params_golden.txt` und gespeicherte DAW-Projekte).
- **Inaktive Parameter visuell ausgrauen (`setEnabled(false)` / reduzierte Opazität)** statt verwirrend aktiv zu lassen (z. B. `Formant Model` & `Shift` wenn `Formant Mode == Aus`; `Max Voices` & `Spread` wenn `Pitch Source != MIDI_POLY`; `Fixed Reference Note` wenn `Pitch Reference != Fixed A4`; `MIDI Out`-Slider wenn `MIDI Out == Aus`).
- **Skalierbares Fenster (`setResizable(true, true)` mit sauberem `Constrainer`)** + konsistentes modernes Dark-Lab-Farbschema (klare Farbcodierung je Signalart, z. B. Cyan = Input/Harmonic, Bernstein/Orange = Beatbox/Percussive, Lila/Magenta = NN-Formant, Grün = MIDI/Zielnoten).
