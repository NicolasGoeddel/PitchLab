# PitchLab — Signalpfade und Parameter-Wirkstellen

**Stand `v1.1.0` (inkl. `Scale`, `MIDI Chord`, `Fixed Stack`, Audio Freeze
`WP-114`, Voice Character `WP-110`/`113`, 16-Stimmen Custom Choir `WP-116`,
einheitliches `Pitch Snap`/`Pull` & 2-Wege-`MIDI Tracking` `WP-118`, Same-Note
Re-Attach `WP-119`, Sidechain-Aux-Bus `WP-120`, modulare Kern-Aufteilung
`WP-121`, Multi-Voice MIDI/MPE/CLAP-Out `WP-87a` und Carbon-Audit Pakete 1–3).
Dieses Dokument ist _nicht_ generiert und wird bei Routing-Änderungen manuell
gepflegt.**

**Zweck:** Dieses Dokument zeigt auf einen Blick, welches Signal wohin fließt
und **wo** die einzelnen Einstellungen wirken — getrennt nach Betriebsmodus.

Es gibt **genau einen Motor-Pfad** (die Poly-Engine mit 5 wählbaren Motoren und
bis zu 16 Stimmen) und **genau einen Mischer** (`PL_Mix` innerhalb der
Poly-Engine, `out = dry·(1−w) + wet·gate·w`). Der **Wet-Zweig** wird gegated,
der **Dry-Zweig** ist latenzkompensiert und wird **nie gemutet**.

Die **Orchestrierung** (Modus-Dispatch, Gate-Ziel, Dry/Wet-Verteilung, Latenz,
Reconfiguration) ist host-neutral in
[`src/core/pl_instance.c`](../src/core/pl_instance.c) (samt `pl_instance_*.c`)
gebündelt; der DPF-Adapter in
[`hosts/dpf/PitchLabDpfPlugin.cpp`](../hosts/dpf/PitchLabDpfPlugin.cpp)
übersetzt Host-Buffer, MIDI/MPE/CLAP-Events und den Parameterblock.

---

## Legende

| Symbol | Bedeutung |
|---|---|
| durchgezogener Pfeil | Audio- oder Steuersignalfluss |
| gestrichelter Pfeil | Parameter/Wert wirkt auf eine Stufe |
| `input_1` | Hauptsignal (Mono-Main-Bus, Kanal 0) — **einzige audio-seitig verarbeitete Quelle** |
| `input_2` | Referenzsignal (dedizierter Sidechain-Aux-Bus, LV2-Symbol `input_2`) — **ausschließlich Steuersignal** |
| `f0_1` / `f0_2` | erkannte Grundfrequenz von `input_1` / `input_2` (`25..4000 Hz`, Per-Hop-Batch) |
| `PL_Mix` | Dry/Wet-Mischung; **Wet-Gate** (10 ms Fade), Dry aus einem Mono-Ring um die gemeldete Latenz verzögert |
| Choir Tone | zwei RBJ-Shelves auf dem **Wet-Bus** (`Choir Bass` 150 Hz, `Choir Air` 3,5 kHz, je −12..+12 dB, Default 0 dB = exakter Bypass), vor der Dry/Wet-Mischung; Dry bleibt unberührt, 0 Samples Extra-Latenz |
| Gate | wirkt **nur auf den Wet-Zweig**: FREE/`Scale`/`MIDI Chord`/`Fixed Stack` offen, `Sidechain` = voiced, `MIDI_MONO`/`MIDI_POLY` = Note gehalten (aus dem Stimmen-Pool) |
| Limiter | stereo-gekoppelter Peak-Limiter **−0,3 dBFS** mit `5 ms` Peak-Hold am Ausgang (in `PL_Mix`) |

---

## 1. Gesamtübersicht — gemeinsame Teile

Diese Stufen sind in **allen** Modi vorhanden. Seit WP-46 Schritt 6 ist der
Audio-Zweig immer die Poly-Engine; die Modus-Diagramme zeigen nur noch, wie
Gate und Faktor je Modus gesetzt werden.

```mermaid
flowchart LR
    subgraph IN["Audio-Eingaenge"]
        I1["input_1<br/>Mono-Main"]
        I2["input_2<br/>Sidechain-Aux"]
    end

    subgraph ANA["Analyse — parallel, 0 Samples Audiolatenz"]
        D1["Hauptdetektor<br/>YIN / YIN Fast / MPM<br/>bis 4000 Hz, Per-Hop-Batch"]
        D2["Referenzdetektor<br/>YIN / YIN Fast / MPM<br/>bis 4000 Hz, Per-Hop-Batch"]
        RT["Referenz-Tracker<br/>Belegt-Erkennung, Hold<br/>Glide nur auf log2 f0_2"]
    end

    subgraph CTRL["Steuerung"]
        MI["MIDI-In<br/>Noten, Sustain, Sub-Block-Bend"]
        BEND["PL_Bend<br/>10 ms Glaettung"]
        POLY["Poly-Engine<br/>bis 16 Stimmen + Freeze-Vorstufe"]
    end

    subgraph AUD["Audio-Pfad (ein Motor, waehlbar: Vocoder, PSOLA, Pitch-Sync FFT, WSOLA oder Multi-Res FFT)"]
        MIX["PL_Mix der Poly-Engine<br/>Wet-Gate + Dry-Ring<br/>Dry ungegated, latenzkompensiert"]
        LIM["Stereo-Limiter -0.3 dBFS<br/>5 ms Peak-Hold"]
    end

    subgraph OUT["Ausgaenge"]
        O["Audio Out<br/>Stereo, aus input_1"]
        MO["MIDI / MPE / CLAP-Out<br/>Pitch Detect oder bis 16 Stimmen"]
    end

    subgraph P["Parameter"]
        PS["pitchSource"]
        PR["pitchReference"]
        PST["pitchSemitones"]
        FRN["fixedReferenceNote"]
        GL["glideMs"]
        BR["bendRange"]
        VM["voiceMix"]
        DW["dryWet"]
        SP["spread"]
        FS["fftSize / oversampling"]
        EM["engineMotor (WP-48b / Paket D / Paket F)<br/>0 Vocoder, 1 PSOLA, 2 Pitch-Sync FFT, 3 WSOLA, 4 Multi-Res FFT"]
        PW["psyncWindowMs<br/>Fensterobergrenze der Pitch-Sync-FFT"]
    end

    I1 --> D1
    I2 --> D2
    I1 --> POLY
    D1 --> POLY
    D2 --> RT
    RT --> POLY
    MI --> BEND
    BEND --> POLY
    MI --> POLY
    POLY --> MIX
    MIX --> LIM --> O
    D1 --> MO

    PS -.-> POLY
    PR -.-> POLY
    PST -.-> POLY
    FRN -.-> POLY
    GL -.-> POLY
    BR -.-> BEND
    VM -.-> POLY
    DW -.-> MIX
    SP -.-> POLY
    FS -.-> POLY
    EM -.-> POLY
    PW -.-> POLY
```

**Feste Regeln (gelten überall):**

- `input_2` ist **nie** hörbar. Ist nur `input_2` belegt und `input_1` still,
  ist der **Wet-Anteil still**; der Dry-Zweig führt dann ebenfalls nur das
  (stille) `input_1`-Signal.
- Der MIDI-/MPE-/CLAP-Ausgang richtet sich nach `midiOutMode` (`WP-87a`):
  - `Pitch Detect` (Default): monophon ausschließlich aus der Detection von
    `input_1` (eingehendes MIDI/Pitch-Wheel wird nicht durchgeschleift).
  - `Voices (MIDI)` (16 Stimmen auf Ch 1) und `Voices (MPE)` (15 Stimmen auf
    Ch 2–16 mit Master Ch 1, in CLAP-Hosts automatisch auf **16 Stimmen** über
    native `CLAP_NOTE_DIALECT_CLAP`-Note-Expressions erweitert): gibt alle
    aktiven Ziel-/Harmoniestimmen inkl. Per-Voice Pitch Bend / Tuning und
    Channel Pressure aus; `PL_MidiDelay` verzögert detektor-kompensiert um
    `max(0, L_audio − D_det)`.
- Bei hohen Sampleraten skaliert `pl_poly_engine_effective_fft_size()` die
  STFT-`fftSize` automatisch (`×1` ≤ 64 kHz, `×2` 64..128 kHz, `×4` > 128 kHz,
  bis `16384`; `Multi-Res` Auto-Short bis `4096` @ 192 kHz), und
  `PL_TransientBypass` skaliert seine Delay-Ringe dynamisch (`32k`/`64k`/`128k`
  @ 48/96/192 kHz) für 0-Sample-Ausrichtung.
- In strikten Ein-Stimmen-Modi (`Free`, `Sidechain`, `MIDI Mono` ohne Unison)
  wird der Voice-0-Dekorrelations-Allpass umgangen (`10 ms`-Blende bei
  Live-Unison-Wechsel), sodass Dry/Wet-Mischungen bis 20 kHz phasenkohärent
  bleiben.
- Der Analysepfad erhöht die Audiolatenz **nicht**; gemeldet wird beim
  Vocoder-Motor `pl_latency_samples(fft) = FRAME_SIZE + FFT`
  (`PL_LATENCY_FRAME = 128`). Im PSOLA-Motor ist die gemeldete Latenz
  `2 · round(sampleRate / 130)` (bei 48 kHz 738 Samples ≈ 15,4 ms) und folgt
  nach einem Motorwechsel erst, wenn der Swap aktiv ist.
- Im **Pitch-Sync-FFT-Motor** ist die gemeldete Latenz ebenfalls **konstant**
  und leitet sich nur aus `psyncWindowMs` ab (`Nfft + maxHop`, bei 40 ms und
  48 kHz 3009 Samples ≈ 62,7 ms) — unabhängig von der aktuellen Tonhöhe. Kürzere
  Analysefenster bei hohen Tönen werden über eine feste Ausgabeverzögerung
  ausgeglichen.
- Im **WSOLA-Motor** (Choice 3, Paket D) ist die gemeldete Latenz ebenfalls
  **konstant** (`128 + H_s + W_search` = `1400` Samples ≈ 29,2 ms bei 48 kHz;
  `pl_wsola_nominal_latency(sr) = 1272`). WSOLA arbeitet rein über
  Wellenform-Ähnlichkeit (20 ms Hann, ±16,5 ms Suche bis `B0 = 30,9 Hz`) und
  benötigt keinen Pitch-Detektor.
- Im **Multi-Res-FFT-Motor** (Choice 4, Paket F/F.1) laufen zwei phasen- und
  latenzausgerichtete Phase-Vocoder-Bänder auf demselben Mono-Eingang: Tiefband
  `N` (User-`fftSize` `1024..8192`) für Bass-/Grundtonschärfe und Hochband
  `N_short` (`multiResShortFft`: `Auto` = `1024` bis 50 kHz bzw. `2048` ab
  88,2/96 kHz, oder fest `512/1024/2048`, immer `< N`) für klare Transienten
  und präzise Oberton-Synthese, nach dem Pitch-Shifting über eine
  komplementäre Raised-Cosine-Ausgangsmaske um `multiResSplitHz` (`400..4000 Hz`,
  Default `1400 Hz`, live ohne Rebuild) gemischt und per
  `N - N_short`-Ringpuffer sample-genau ausgerichtet. Die gemeldete Latenz
  entspricht `pl_latency_samples(fftSize) = 128 + N` (identisch zum Phase Vocoder);
  `Phase-Lock` (`0/1/2`) und `glideMs` wirken synchron auf beide Bänder.
- Für **alle fünf Motoren** (Phase Vocoder, PSOLA, Pitch-Sync FFT, WSOLA und Multi-Res FFT) läuft nach
  Motor + LPC-Formantstufe ein gemeinsamer, latenzausgerichteter
  **Unvoiced-/Transienten-Bypass** (`pl_transient_bypass`): stimmlose
  Frikative (`s, f, sh, h`) und harte Plosiv-/Pick-/Slap-Transienten werden
  mit 4 ms Lookahead-Blende 1:1 durchgeleitet, während gestimmte Vokale/Noten
  vollständig gepitcht bleiben.
- Bei **`beatboxBypass` > 0** (`Nativ` oder ein NN-Modell, Paket G/H) teilt
  [`pl_beatbox_sep`](../src/dsp/pl_beatbox_sep.h) den Mono-Eingang **vor** den
  Stimmen und vor `pl_lpc_shared` in `harm` (harmonischer Anteil → LPC-Formanten +
  Pitch-Motor) und `perc` (perkussiver/Beatbox-Anteil → exakter
  `motorDelay`-Ringpuffer → Post-Mix `+0 dB` Unity-Summe); der alte
  `pl_transient_bypass` pausiert dabei und `poly_latency()` addiert
  `pl_beatbox_sep_nominal_latency(sr)` (`1024` Samples ≤ 50 kHz, `2048` > 50 kHz).
  `Nativ` nutzt den reinen C11-DSP-Fallback, Indizes ≥ 2 ein NN-Modell aus
  `models/beatbox/`; der Wechsel Nativ ↔ Modell ist live (nur Zeiger/Index, kein
  Rebuild). Nur `Aus ↔ An` ist strukturell (Poly-Swap-Rebuild). Bei
  **`beatboxBypass = Aus`** (Default): `0 ms` Extra-Latenz, `0 %` CPU, bit-identisch.
- **Umschaltbare Tonhoehen-Erkennung** (`pitchDetector` fuer Input 1,
  `refPitchDetector` fuer Input 2/Sidechain, WP-97):
  - `YIN` (Default, Index `0`): der bisherige vorwaerts verankerte
    YIN/CMNDF-Pfad, **100 % bit-identisch** inklusive des langen RMS-Fensters
    und der Fry-Goertzel-Fenster. Maximale Stabilitaet bei Konsonanten-Bursts
    und Staccato-Klang.
  - `YIN Fast` (Index `1`): rueckwaerts verankertes YIN (`wNew = w + tauMax`,
    neueste W Samples als Referenz, neueste `rmsLong`/Goertzel-Fenster);
    gleiche FFT-Kosten, aber ~16 ms weniger reale Bass-Latenz.
  - `MPM` (Index `2`): McLeod Pitch Method / Type-II NSDF mit genau einer
    Real-FFT pro Fenster und adaptiven 256/512/1024-Fenstern (niedrigste CPU,
    schnellster Riff-/Hochton-Lock).
  Alle drei teilen sich denselben Hochton-/Pfeifpfad, dieselben Profil-Guards
  und dieselbe Glaettung. Getrennte Parameter (`pitchDetector`,
  `detectionProfile`, `pitchMinHz`, `pitchMaxHz`, `levelGateDb` fuer Input 1;
  `refPitchDetector`, `refDetectionProfile`, `refPitchMinHz`,
  `refPitchMaxHz`, `refLevelGateDb` fuer Input 2) erlauben z. B. Gesang auf
  Input 1 (`YIN`, `Vocal`, `60..1200 Hz`) und E-Bass auf Input 2
  (`YIN Fast`/`MPM`, `Bass`, `25..600 Hz`) gleichzeitig.
- **Detector Sync** (`detectorSyncMode`): `Off` (Default) ist bit-identisch.
  `Manual` nutzt `detectorSyncMs` (0..80 ms), `Auto` leitet das Ziel aus
  Verfahren, `Detection Profile` und `Pitch Min` ab
  (`pl_pitch_detect_nominal_sync_ms`):
  `YIN` 35/52/54 ms, `YIN Fast` 28/44/40 ms, `MPM` 24/36/44 ms
  (hoch / Gesang / Bass-tief). Im `Sidechain`-Modus gilt
  `max(main, sidechain)`. In den Modi ohne Tonhoehenbezug
  (`Free`, `Fixed Stack`, `MIDI Mono/Poly` mit `Fixed Root`) ist die wirksame
  Verzoegerung immer `0`. Sonst wird nur das Mono-Sample, das in den internen Eingangs-FIFO
  der Poly-Engine geht, um `max(0, Ziel-Samples − Motor-Grundlatenz)`
  vorgezogen (Ringpuffer, vorallokiert in `prepare()`). Der Detektor liest
  weiter den **unverzoegerten** Eingang; `pl_mix`-Dry-Tap und
  `pl_instance_latency()` folgen automatisch der einzigen Latenzquelle
  `poly_latency()`. Motor-Grundlatenz ≥ Ziel (z. B. Phase Vocoder) ⇒ `0`
  Samples Extra-Latenz. Nur der Moduswechsel, ein geaendertes Auto-Ziel und
  ein Freigabe-Wechsel ausserhalb von `Off` sind Rebuilds (15 ms Crossfade);
  `Tracking Smoothing` und der unbenutzte Manual-Regler loesen keinen aus.
- **Wet Attack Swell** (`wetAttackSwellMs` > 0, nur detektorgetriebene Modi:
  `Scale`, `MIDI Chord`, `MIDI Mono/Poly` ohne Fixed Root): eine 4-ms-Duck-
  Blende bei Stimmlosigkeit, Pluck oder Grain-Flush und eine Smoothstep-Rampe
  ueber die eingestellte Swell-Zeit wirken **nur auf den Wet-Bus**, nach
  Normierung/Beatbox-/Transient-Merge und **vor** `PL_Mix`. Dry bleibt
  unberuehrt, `0` Samples Extra-Latenz; `0 ms` = Aus, bit-identisch.
- Der Faktor wird hart auf **0.125 … 16.0** (−3 … +4 Oktaven) begrenzt. Wird geclampt, zeigt die
  Diagnose ein **Warndreieck**.

### Latenz (eine Quelle: `pl_latency_samples(fft)`)

| FFT | gemeldet = tatsächlich (Samples) |
|---:|---:|
| 1024 | 1152 |
| 2048 | 2176 |
| 4096 | 4224 |
| 8192 | 8320 |

Die Formel ist oversampling- und kanalunabhängig und gilt für **alle** Modi,
inklusive `MIDI_POLY` (die Poly-Engine folgt der User-`fftSize`). Der Dry-Zweig
in `PL_Mix` ist um genau diesen Wert verzögert (PDC), damit Dry und Wet
phasenrichtig stehen.

---

## 1a. Audio-Freeze-Vorstufe & Dry/Detector-Split (WP-114 / WP-114b)

`PL_Freeze` liegt **vor** Pitch-Engine, Detektor und Formant-/Humanizer-Kette.
Es arbeitet auf einem vorallokierten 8-s-Double-Buffer, friert per
O(1)-Zeigertausch ein und fügt **0 Samples Latenz** hinzu. Bei `Freeze = Off`
ist der Ausgang bit-identisch zum Eingang; bei aktivem Freeze erhalten Motor
und Detektor den Loop, während `PL_Mix` per Dry-Override weiterhin das Live-
Signal (`input_1`) in seinen PDC-Ring bekommt. Ein Motor-Rebuild oder
Poly-Swap findet weder beim Ein-/Ausfrieren noch bei ADSR-Änderungen statt.

Alle Trigger-Quellen (DAW-Parameter `freezeActive`, UI-Hold, CC64 bei
`sustainMode = Freeze`, `freezeMidiCc`) laufen mit ODER-Semantik in dieselbe
Hold-to-Sample-Zustandsmaschine: Halten ≥ 180 ms tastet auf, Loslassen
committet den Loop; ein kurzer Tipp < 180 ms löscht einen eingefrorenen Loop
oder ist live wirkungslos; bei 8.0 s committet der Buffer automatisch. Der
128-Bin-Wellenform-Snapshot wird während der Aufnahme mitgeschrieben und beim
Unfreeze genullt.

Die drei Loop-Modi (`Smooth Pad` / `Phase Loop` / `Ping-Pong`) nutzen eine
zentrierte Phasenkorrelation und ein exakt energiererhaltendes Crossfade;
`freezeXfadePct` skaliert das Fenster anteilig zur Loop-Länge. Bei
`freezePitchFollow = Live Input` liest der Hauptdetektor den Live-Mikrofon-
eingang, während die während der Aufnahme erfasste Quell-f0 als Bezug für die
Faktor-Kompensation dient (Scale, MIDI Chord, Free, Fixed Stack, MIDI Mono/Poly,
Sidechain). `Frozen` hält die eingefrorene Tonhöhe fest.

```mermaid
flowchart LR
    I1["input_1 (Live)"] --> SAN["Sanitize<br/>liveDryScratch"]
    SAN --> FR["PL_Freeze<br/>8-s-Ring, O(1)-Swap, 0 ms<br/>Hold >= 180 ms, 8-s-Commit"]
    FR -->|"Freeze = Off: bit-identisch"| ENG["Poly-Engine (Wet)"]
    FR -->|"Freeze = On: Loop"| ENG
    SAN -. "Dry-Override (nur bei Freeze aktiv)" .-> MIX["PL_Mix Dry-Ring<br/>weiterhin Live + PDC"]
    FR -->|"Pitch Follow = Frozen"| DET["Hauptdetektor"]
    SAN -->|"Pitch Follow = Live Input<br/>oder während Sampling"| DET
    DET -. "liveF0 / capturedF0<br/>Faktor-Kompensation" .-> ENG
    ENG --> MIX --> OUT["Audio Out"]
    MI["MIDI: CC64 / Freeze-CC / UI-Hold"] -.-> FR
    ADSR["Per-Voice-ADSR<br/>(MIDI Mono/Poly, MIDI Chord, Scale)"] -.-> ENG
```

---

## 2. Wo wirkt welcher Parameter?

| Parameter | Wirkt in | Wirkstelle | Wirkung |
|---|---|---|---|
| `pitchSource` | alle | Pfadwahl | `FREE`, `REFERENCE` (Input 2), `MIDI_MONO`, `MIDI_POLY`, `Scale`, `MIDI Chord`, `Fixed Stack` |
| `pitchReference` | `MIDI_MONO`, `MIDI_POLY` | Poly-Noten-Faktor | 2-Wege-`MIDI Tracking` (`WP-118`): `Target Note` (0, inkl. `Pitch Snap`/`Pitch Pull`) oder `Fixed Root` (1); bei `FREE`/`Sidechain` deaktiviert |
| `pitchSemitones` | alle | Ziel-Faktor | globaler Halbton-Offset; in `FREE` direkter Regler, sonst zusätzlich |
| `detectorSyncMode` | alle Poly-Modi | Betriebsart des Eingangs-Lookaheads | `Off` (Default, bit-identisch) / `Auto` (Ziel aus Profil + Pitch Min, 0 ms in `Free`/`Fixed Stack`/`Fixed Root`) / `Manual` |
| `detectorSyncMs` | nur `Manual` | Eingangs-Lookahead vor `inFIFO` | 0..80 ms Ziel-Latenz (Default 54 ms, unbenutzt in `Off`/`Auto`); verzoegert nur das Motoreneingangssignal, Detektor und Dry bleiben unverzoegert |
| `wetAttackSwellMs` | `Scale`, `MIDI Chord`, `MIDI Mono/Poly` (nicht Fixed Root) | Wet-Bus vor `PL_Mix` | 0..60 ms weicher Swell nach Detektor-/Pluck-Uebergaengen, 0 Samples Extra-Latenz |
| `fixedReferenceNote` | nur `Fixed Root` | Poly-Noten-Faktor | Bezugsnote der festen Referenz, Default A4 |
| `a4` | Detection, `Target Note`/`Fixed Root` | Detektor / Bezug | Kammerton (`400..480 Hz`, wirkt auch auf MIDI-Zielnoten) |
| `confidenceGate`, `pitchThreshold` | Detection | Detektor | Voiced-Gate und CMNDF-Schwelle (steuert u. a. `voiced` für das Gate in `Input 2`) |
| `glideMs` | alle | Engine-/Harmony-Smoothing | Glättung bei Wechseln (Zeitkonstante, `0` = sofort); Start/Attack wird gesnappt. In `Scale`/`MIDI Chord` läuft der Glide in `pl_harmony` auf der Zielhöhe und folgt `portamentoMode` (0 ms keine Zusatz-Blende, kein 22-ms-Minimum). In `Fixed Stack` glättet der Nutzer-Glide den Master-Offset aller Stapelstimmen gemeinsam |
| `portamentoMode` | `MIDI_MONO`, `MIDI_POLY`, `Scale`, `MIDI Chord` | Voice-Pool / `pl_harmony` | `Off` (Default) snappt neue Noten; `Legato` gleitet aus gehaltenen/≤ 150 ms losgelassenen Noten; `Always` auch nach Pausen (Mono-Takeover eingeschlossen) |
| `bendRange` | `MIDI_MONO`, `MIDI_POLY` | `PL_Bend` | Halbton-Umfang des Pitch-Wheels |
| `maxVoices` | `MIDI_POLY`, `Scale`, `MIDI Chord`, `Fixed Stack` | Poly-Engine | **Anzahl klingender Noten 1..16**; in den Harmonizer-Modi die harte Obergrenze der Rollen-Slots, in `Fixed Stack` die Stapel-Obergrenze (Fill-Repeat) |
| `voiceUnison` | `MIDI_POLY`, `MIDI_MONO`, `Scale`, `MIDI Chord` | Voice-Pool / Harmonizer-Auflösung | `Off (1x)` (Default, bit-identisch), feste `2x/3x/4x` pro Note bzw. Basis-Harmoniestimme oder adaptives `Fill` bis `maxVoices`; 0 ms Extra-Latenz, Clone-First-Stealing. Ohne Wirkung in `Free`, `Sidechain` und `Fixed Stack` (dort gilt `stackFill`) |
| `voiceMix`, `spread` | `MIDI_POLY`, `Scale`, `MIDI Chord`, `Fixed Stack` | Poly-Engine | Pegelnormierung und Panning nach Tonhöhe; in `Fixed Stack` skaliert `spread` die symmetrischen Stapel-Positionen (0 % = mono) |
| `dryWet` | alle | `PL_Mix` | 0 = nur Dry, 100 = nur Wet; Dry wird **nie** gemutet |
| `choirBassDb`, `choirAirDb` | alle | `PL_Mix` (Wet-Bus) | Low-/High-Shelf auf dem Wet-Anteil; Default 0 dB = bit-identischer Bypass, keine Latenz |
| `midiOutEnabled`, `midiOutMode`, `mpeOutBendRange`, `velocityFloor`, `velocityCeiling` | MIDI-/MPE-/CLAP-Out | `pl_midi_out`, `pl_mpe_out`, `DpfClapNoteExprBridge` | `Pitch Detect` (mono) / `Voices (MIDI)` (16v Ch 1) / `Voices (MPE)` (15v MPE bzw. 16v native CLAP Note Expressions), MPE-Bend-Range (`12..48 st`) und Velocity-/Pressure-Kennlinie |
| `fftSize`, `oversampling` | alle (auch `MIDI_POLY`) | Engine-Re-Init | Latenz und Klangauflösung |
| `engineMotor` | alle | Poly-Motor | 0 = Phase Vocoder, 1 = PSOLA, 2 = Pitch-Sync FFT, 3 = WSOLA, 4 = Multi-Res FFT |
| `psyncWindowMs` | nur Motor 2 | Pitch-Sync-FFT-Engine | Obergrenze der Fensterlänge (5–200 ms); legt zugleich die konstante Latenz fest. Klein = knackig/bassschwach, groß = bassfest/länger |
| `multiResShortFft` | nur Motor 4 | Multi-Res-FFT (`pl_multires`) | Hochband-FFT: `Auto` (`1024` ≤ 50 kHz, `2048` > 50 kHz) oder `512/1024/2048` (immer `< fftSize`); Hintergrund-Rebuild |
| `multiResSplitHz` | nur Motor 4 | Multi-Res-FFT (`pl_multires`) | Übergangsfrequenz zwischen Tief- und Hochband (`400..4000 Hz`, Default `1400 Hz`), live im Audio-Thread ohne Rebuild |
| `formantMode` | Poly-Motoren | Formant-Stufe | `Aus` / `Bewahren` / `Entfernen`; im Vocoder Spektralhüllkurve, bei PSOLA, Pitch-Sync FFT, WSOLA **und** Multi-Res FFT die LPC-Kette (Whitening vor, Forward nach der Verschiebung) |
| `formantModel`, `formantLookahead` | Poly-Motoren | `pl_lpc`/`pl_formant_nn` | `Cepstrum LPC` (Default), `Classic LPC` oder einkompiliertes NN-Modell (mit automatischem Cepstrum-LPC-Fallback bei `> 54 kHz`); optionaler `+6,7 ms` Lookahead nur bei den 4 LPC-Motoren |
| `beatboxBypass` | alle (Poly-Motoren) | `pl_beatbox_sep` (Vor-Stufe + Post-Mix) | `Aus` (Default, 0 ms Extra-Latenz, bit-identisch) / `Nativ` (DSP) / NN-Modell (teilt Mono-Eingang in `harm -> Motor+LPC` und `perc -> +0 dB` Post-Mix, `+1024` Samples @ ≤ 50 kHz via Poly-Swap nur bei Aus ↔ An) |
| `formantMix` | PSOLA, PSYNC, WSOLA, Multi-Res FFT | Pol-Dämpfung (`pl_lpc`) | Prägestärke 0..1 als Dämpfung der Polradien (kein Dry/Wet-Mix); dämpft den Formant-Rauschbauch |
| `formantShiftRatio` | PSOLA, PSYNC, WSOLA, Multi-Res FFT | LPC-Synthese (`pl_lpc`) | 1.0 = Hülle bleibt stehen, 0.0 = wandert mit der Tonhöhe |
| `voiceCharacter` | Phase Vocoder, PSOLA, PSYNC, WSOLA, Multi-Res FFT (Formant Preserve & Flatten) | Humanize-Deck `VOCAL CHARACTER` (`pl_humanize` → geglättete Pro-Stimme-Koordinaten) → Phase Vocoder: `sparta_pitchShift` (Spektral-Glottis-Tilt + Pre-Formant-Luftband `2–6,5 kHz`) + `pl_voice_char_process_post_audio` (Post-OLA-Grit/Fry); LPC-Motoren: `pl_voice_char` (Residuum vor LPC-Synthese) | 0..100 %, Default 0 % = bit-identischer Bypass; Wirkung = `Humanize Amount × Voice Character`; pro Stimme deterministisch zufälliger Tilt/Hauch/Grit (auch in Unison & Fixed Stack hörbar) plus Register-Bias (Bass: festerer Tilt, Grit < 2,5 kHz, Fry; Sopran: weicherer Tilt, stimmhafter Hauch im 2–6,5-kHz-Luftband); 35-ms-Glättung, 0 ms Extra-Latenz; Formant = Off schaltet komplett ab |
| `harmonyKey`, `harmonyScale` | `Scale` | `pl_harmony` | Grundton und Skala (12 Skalen); das 12-Bit-Gitter rastet die erkannte Stimme und alle Rollen ein |
| `harmonyVoicing` | `Scale`, `MIDI Chord` | `pl_harmony` | 10 feste Voicings; jeder Slot hat eine feste Rolle (Bass, -3rd, +3rd, +5th, ...). Im Akkordmodus springt jeder Schritt zum nächsten echten Akkordton |
| `harmonyTrack` (`Pitch Snap` / `Pitch Pull`) | `Scale`, `MIDI Chord`, `MIDI_MONO`, `MIDI_POLY` (`Target Note`) | `pl_harmony` / `pl_poly_engine` | Einheitliches `Pitch Snap (0..100 %)` & `Pitch Pull (0..4 s)` (`WP-118`) inkl. `±0,65 st / 28 ms`-Hysterese bei `< 100 %` (`100 %` = voll auf Zielnote gerastet) |
| `harmonyChordHold` | `MIDI Chord` | `pl_chord_detect` | `On` hält den erkannten Akkord nach dem Loslassen bis zum nächsten Akkord; `Off` gibt die Harmonien beim Loslassen klickfrei frei |
| `freezeActive`, `freezeMode`, `freezePitchFollow`, `freezeXfadePct`, `freezeAutoLevel` | alle | `PL_Freeze` (Vor-Stufe) + `PL_Instance` Pitch-Follow | Hold-to-Sample (≥ 180 ms, 8-s-Auto-Commit), drei Loop-Modi (Smooth Pad / Phase Loop / Ping-Pong), energiererhaltendes Crossfade in % der Loop-Länge, Auto-Level −18 dBFS, 0 ms Extra-Latenz; `Off` = bit-identischer Bypass; Dry bleibt live; `Live Input` kompensiert die Motorfaktoren gegen die erfasste Quell-f0 |
| `sustainMode`, `freezeMidiCc` | alle | `PL_Instance` Trigger-Routing | CC64-Rolle `Hold Notes` / `Freeze` (gleiche Hold-to-Sample-Logik) und optionaler eigener Freeze-CC; im Freeze-Modus wird CC64 konsumiert und hält keine MIDI-Noten |
| `envAttackMs`, `envDecayMs`, `envSustainPct`, `envReleaseMs` | `MIDI_MONO`, `MIDI_POLY`, `MIDI Chord`, `Scale` | `PL_VoicePool` pro Stimme | ADSR für MIDI-Noten, `MIDI Chord` und `Scale`; Re-Attack pro Slot bei Zielnoten-Wechsel (15-ms-Dip vor neuem Attack, Pitch/Glide unberührt; unveränderte/gerollte Töne laufen ruhig durch); Default `0/0/100/20 ms` = bit-identisch; `Free`/`Sidechain`/`Fixed Stack` unberührt, Steal bleibt 20 ms; UI-Kurve strikt proportional in ms |

---

## 3. Modus `FREE`

Nur der `pitchSemitones`-Regler bestimmt die Tonhöhe. Das Gate ist **immer
offen**; `dryWet` mischt Dry und Wet ohne Stummschaltung. Seit WP-46 Schritt 3
läuft FREE über den **Poly-Motor mit genau einer wirksamen Stimme**; die
Stimme hält dauerhaft die feste Referenznote, der A4-Anteil wird über den
Halbton-Aufschlag neutralisiert.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor"]
    I1 --> PE["Poly-Engine mono<br/>1 wirksame Stimme<br/>feste Referenznote"]
    PST["pitchSemitones<br/>2 hoch s durch 12"] --> PE
    PE --> M["PL_Mix<br/>Gate offen<br/>Dry latenzkompensiert"]
    DW["dryWet"] -.-> M
    M --> L["Limiter -0.3 dBFS"] --> O["Audio Out"]
    D --> MO["MIDI-Out"]
    PR["pitchReference<br/>wirkungslos"] -.-> PE
    MI["MIDI-In<br/>nur MIDI-Out-Quelle"] -.-> MO
```

---

## 4. Modus `MIDI_MONO`

Die gespielte Note bestimmt monophon den Ziel-Faktor. Das **Wet-Gate** ist nur
offen, solange eine Note gehalten wird (Sustain CC64 wird berücksichtigt); der
**Dry-Zweig bleibt ungegated**.

Seit WP-46 Schritt 4 ist MIDI_MONO **„MIDI_POLY mit genau einer Stimme“**:
dieselbe Poly-Engine, derselbe Stimmen-Pool, dieselbe Mischung — nur mit harter
Obergrenze 1. Ein Wechsel MIDI_MONO ↔ MIDI_POLY ist damit kein Motortausch mehr
(kein Neubau, kein Priming, keine Latenzänderung).

Seit **WP-49** spielt sich der Modus wie ein einstimmiges Instrument:
- **Übernahme statt Neuanschlag:** Ein neuer Ton stimmt die **laufende** Stimme
  um (Zielnote + Faktor). Es gibt weder die 20-ms-Verdrängungsblende noch ein
  erneutes 85-ms-Einschwingen; der Pegel bleibt stehen, die Tonhöhe folgt dem
  `glideMs`-Glide (bei 0 ms sofort). Nur der **erste Ton aus der Stille** startet
  regulär mit Einblendung — das ist der Schutz gegen Knackser.
- **Notenstapel (Last-Note-Priority):** Gehaltene Noten liegen in
  Anschlag-Reihenfolge auf einem Stapel fester Kapazität (128, vorallokiert).
  Der zuletzt gespielte noch gehaltene Ton klingt; ein Note-Off des klingenden
  Tons fällt auf den darunter noch gehaltenen Ton zurück (wieder per Übernahme).
  Ein Note-Off einer nicht oben liegenden Note entfernt sie nur aus dem Stapel.
  Ist der Stapel leer, schließt das Gate und die Stimme geht in den Ruhezustand.
  Panik/All-Notes-Off leert den Stapel und stoppt die Stimme; danach ist das
  Instrument sofort wieder spielbar.
- **Unverändert:** FREE und MIDI_POLY behalten ihr bisheriges Verhalten; kein
  neuer Parameter, kein Deskriptor-Eintrag.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor<br/>f0_1"]
    I1 --> PE["Poly-Engine mono<br/>1 wirksame Stimme<br/>harte Obergrenze"]
    D --> PE
    MI["MIDI-In<br/>Note, Sustain, AllNotesOff"] --> PE
    PB["Pitch-Wheel"] --> B["PL_Bend<br/>bendRange, Sub-Block <= 128"]
    B --> PE
    PR["pitchReference<br/>Target Note / Fixed Root"] -.-> PE
    PST["pitchSemitones"] -.-> PE
    FS["fftSize / oversampling"] -.-> PE
    PE --> M{"PL_Mix<br/>Gate = Note gehalten?"}
    DW["dryWet"] -.-> M
    M -- "Wet gated, Dry immer da" --> O["Audio Out<br/>Limiter -0.3 dBFS"]
    D --> MO["MIDI-Out<br/>nur input_1, ohne Bend"]
```

> **Hinweis:** Im Produktivpfad laufen **alle Modi** ausschließlich über die
> Poly-Engine (`PL_PolyEngine` / `PL_PolySwap`). Der frühere Mono-Codec wurde
> vollständig entfernt; `sparta_pitch_shift` dient als Phase-Vocoder-Motor
> innerhalb der Poly-Engine sowie für den Referenztest `ab_null`.

---

## 5. Modus `MIDI_POLY`

Alle gehaltenen Noten harmonisieren dasselbe Signal aus `input_1`. Es gibt
**keine Carrier-Stimme** mehr; nur gespielte Noten klingen (bis zu **16 Stimmen**
inkl. Unison-Doubling/`Fill`). Das Wet-Gate ist offen, solange mindestens eine
Note klingt/gehalten wird. Direkt wiederholte Noten derselben Tonhöhe
(`NoteOff → NoteOn` innerhalb von `15 ms`, `WP-119`) übernehmen denselben
Stimmen-Slot nahtlos ohne DSP-Reset, Priming oder Humanizer-Retrigger; beim
Voice-Stealing werden ausklingende Stimmen strikt vor gehaltenen verdrängt.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor<br/>f0_1"]
    I1 --> PE["Poly-Engine<br/>bis 16 Stimmen<br/>Noten 0..maxVoices-1"]
    D --> PE
    MI["MIDI-In<br/>Noten, Sustain"] --> PE
    PB["Pitch-Wheel"] --> B["PL_Bend<br/>Sub-Block <= 128"]
    B --> PE
    PR["pitchReference<br/>Target Note / Fixed Root"] -.-> PE
    PST["pitchSemitones"] -.-> PE
    VM["voiceMix"] -.-> PE
    SP["spread"] -.-> PE
    FS["fftSize / oversampling<br/>User-FFT"] -.-> PE
    PE --> M{"PL_Mix<br/>Gate = Stimme klingt?"}
    DW["dryWet"] -.-> M
    M -- "Wet gated, Dry immer da" --> O["Audio Out<br/>Limiter -0.3 dBFS"]
    D --> MO["MIDI-Out<br/>nur input_1, ohne Bend"]
```

> **Hinweis:** In `MIDI_POLY` gibt es keinen per-Stimme-Audioreferenzpfad.
> `Follow Reference` wird dort nicht angeboten; die verbleibenden Referenzen
> beziehen sich auf `input_1`.

---

## 6. Modus `REFERENCE` — UI „Sidechain“

Ziel: Bass oder Melodie-Instrument auf `input_2` (dedizierter Sidechain-Aux-Bus
in CLAP/VST3/LV2/AU, `WP-120`), Mikrofon auf `input_1`. Die Stimme folgt der
Referenzlinie. Das **Wet-Gate** folgt dem `voiced`-Status der Referenz; der
**Dry-Zweig bleibt ungegated** und hörbar (sofern `dryWet < 100`). `Glide`
glättet gezielt nur `log2(f0_2)` (bei `0 ms` ohne Restglättung), während
`1/f0_1` unverzögert nachführt (Carbon Paket 2).

**Ziel-Faktor:**

```
Faktor = (f0_2 / f0_1) * 2^(pitchSemitones/12)
```

Eine Transposition der Referenz erfolgt ausschließlich über den globalen
`pitchSemitones`-Offset.

Beispiel: Stimme E3 (164,8 Hz), Bass E1 (41,2 Hz), Offset +2 Oktaven →
`(41,2 / 164,8) * 4 = 1.0` → Ausgang bleibt **E3**.

**Verhalten:**

- Kein MIDI nötig; anliegende MIDI-Noten werden **ignoriert**.
- Verarbeitet wird `input_1`; der Dry-Anteil bleibt immer hörbar.
- Nie eine gültige Referenz → Faktor `1.0` (bzw. nur `pitchSemitones`).
- Referenz vorhanden und geht verloren → **letzten gültigen Faktor halten**.
- Erster gültiger Referenzwert bzw. Moduswechsel → **Start-Snap** ohne
  Glättung, danach normale Glättung auf `f0_2`.
- `pitchReference` ist in diesem Modus **wirkungslos** und wird deaktiviert.

```mermaid
flowchart LR
    I2["input_2<br/>Sidechain-Aux"] --> D2["Referenzdetektor<br/>YIN / YIN Fast / MPM<br/>bis 4000 Hz"]
    D2 --> RT["Referenz-Tracker<br/>Belegt, Hold, Glide auf log2 f0_2"]
    I1["input_1<br/>Stimme"] --> D1["Hauptdetektor<br/>f0_1"]
    D1 --> RT
    I1 --> E["Poly-Engine mono<br/>1 gehaltene Stimme<br/>Faktor-Override"]
    RT --> F["Referenzfaktor<br/>f0_2 durch f0_1"]
    PST["pitchSemitones"] -.-> E
    F --> E
    MI["MIDI-In<br/>ignoriert"] -.-> F
    E --> M["PL_Mix der Poly-Engine<br/>Gate = voiced<br/>Dry immer da, latenzkompensiert"]
    DW["dryWet"] -.-> M
    M --> L["Limiter -0.3 dBFS"] --> O["Audio Out"]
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

> **Verhalten bei großen Host-Buffern:** `PL_MIDIIN_PITCH_BEND` wird im
> Sub-Block-Stepping (`<= 128` Samples) verarbeitet (Carbon Paket 3), sodass
> Pitch-Bend-Verläufe auch bei `512–2048` Samples glatt und blockgrößen-unabhängig
> bleiben. In `FREE` ist das Pitch-Wheel absichtlich wirkungslos.

---

## 7a. Formant-Stufe (Cepstrum / Classic LPC / Cepstrum LPC / NN)

Die Formant-Stufe sitzt im Frequenzbereich **zwischen Analyse und Band-Abbildung**
in `sparta_pitchShift_apply`:

```
Eingang -> Hann-Fenster -> FFT(N)
        -> Analyse je Bin: Betrag |X|, Phase, wahre Frequenz
        -> [WP-60] Huellkurve E[k] schaetzen (Cepstrum, nur wenn Modus != ignore)
        -> [WP-60] |X| / E[k]  (Spektrum begradigen; nur preserve/remove)
        -> Band-Abbildung (fraktional bzw. Gebiete) mit dem Faktor
        -> [WP-60] bei preserve: Synthese-Betrag * E[k] (Huellkurve an der
                   Frequenz des Synthese-Bins wieder anwenden)
        -> Phase akkumulieren -> IFFT -> OLA
```

- **Keine zusaetzliche Latenz:** Die Stufe arbeitet ausschliesslich auf dem
  Betragsspektrum des bereits vorhandenen Analysefensters; es kommt kein
  Zeitbereichs-Block und kein Puffer im Signalweg hinzu. Die zwei zusaetzlichen
  FFTs (Cepstrum hin und zurueck) laufen im selben Hop.
- **Drei Betriebsarten:** `ignore` (Default) betritt den Block gar nicht →
  bit-identisch zum Pfad ohne Stufe. `preserve` haelt die Huellkurve an ihrer
  absoluten Frequenz. `remove` entfernt sie ohne Wiederanwendung.
- **PSOLA-Motor:** Dort ist nur `preserve` umgesetzt (LPC-Kette); `remove`
  verhaelt sich wie `ignore` (Direktpfad), weil die Zeitbereichs-Synthese keine
  Huellkurven-Wiederanwendung kennt.
- **Pitch-Sync-FFT-Motor (WP-71):** Ebenfalls `preserve` als LPC-Kette nach dem
  PSOLA-Muster. Whitening **vor** der FFT (verschoben wird das Residuum),
  Forward-Filter **nach** dem Overlap-Add. Whitening und Forward teilen denselben
  Koeffizientensatz (sample-genau über `lpc_sync_coefs`); der Forward-Filter
  verwendet den Satz, der zur Ausgabezeit passt (`pl_lpc_set_delay` = gemeldete
  PSYNC-Latenz). Der Direktpfad `P(x)` läuft immer, der Formantpfad `P(e)` auf
  einer zweiten, identisch konfigurierten PSYNC-Instanz; beide Ausgänge werden mit
  derselben **20-ms-Blende** gemischt und mit **200-ms-Vorlauf** eingeblendet
  (`formantWarm`/`formantBlend`, wie PSOLA). Die gemeldete Latenz bleibt
  unverändert (`Nfft + maxHop`, Default 3009 Samples); die Kette ist kausal und
  fügt keine eigene Verzögerung hinzu.

  ```
  input_1 ─┬────────────────────────────> FFT/Vocoder  P(x)  ─┐
           │                                                   ├─ (b) 20 ms ─> Wet
           └─ LPC-Analyse (Whitening) ─> 2. FFT  P(e) ─> Forward ─ (1-b) ─┘
              input→Residuum              Verschiebung     Formanten
  ```

  `b = 1` ist der Direktpfad, `b = 0` der volle Formantpfad. `formantMix`
  dämpft die Polradien (Prägestärke), `formantShiftRatio` staucht die
  Impulsantwort; beide wirken in `pl_lpc`, nicht als Dry/Wet-Mix.
- **Gemeinsame Analyse (einmal statt je Stimme):** Alle Stimmen analysieren
  dasselbe Eingangssignal und haben motorabhängig dieselbe Latenz. Die teure
  Koeffizientenschätzung (Autokorrelation, Levinson, Glättung) läuft deshalb
  **einmal pro Frame und Kanal** in einer gemeinsamen `PL_LpcShared`, sobald
  mindestens eine Stimme sie braucht (`formantMode == PRESERVE` inkl. Vorlauf
  und Blende; bei „aus" keine Analyse). Der gemeinsame Verlauf hält die
  **ungedämpften** Sätze mit Zeitstempel in einem Ring; jede Stimme greift mit
  ihrer eigenen Verzögerung ab (Zeitindex gegen `shared->tAbs`). Die
  faktorabhängige Nachbearbeitung — Bandwidth Expansion (`gamma`), Prägestärke
  (`formantMix`), Tracking-Hochpass und die Impulsantwort-Stauchung
  (`formantShiftRatio`) — bleibt **privat je Stimme**; eine gestauchte Antwort
  wird nie geteilt. Whitening und Forward-Filter je Stimme bleiben sample-genau
  gekoppelt (`lpc_sync_coefs_shared`) wie zuvor (`lpc_sync_coefs`).
- **Durchreichung:** Instanz → Poly-Swap → Poly-Engine → Voice-Pool → Engine je
  Stimme, gleiches Muster wie der Phase-Lock-Schalter. Der Wunsch ist atomar;
  angewendet wird er im `service()`-Pfad (ein Ort, kein Lock im Audio-Pfad).
- **Oberfläche:** echte Deskriptor-Parameter `formantMode`
  (`Off / Preserve / Flatten`, Default `Preserve`) und `formantModel`
  (`Cepstrum LPC` Default / `Classic LPC` / einkompilierte NN-Modelle), über
  den DPF-Adapter an UI, Presets und Plugin-State gebunden. Die
  20-ms-Umschaltblende bleibt erhalten; ein Modellwechsel tauscht nur den
  const-Gewichtszeiger (bei `> 54 kHz` greift im NN-Pfad automatisch der
  Cepstrum-LPC-Fallback).

## 8. Modus `Scale` (diatonischer Harmonizer, WP-81a / WP-117 / WP-118)

`Scale` ist audio-getrieben wie `FREE`: `input_1` läuft durch dieselbe
Poly-Engine und denselben `PL_Mix`; das Wet-Gate ist offen. Es gibt **keine
Notenquelle** — die Rollen folgen der **erkannten** Eingangstonhöhe.

- **Rastung (`WP-117`):** Direkte Skalen-Voronoi-Zonen mit gap-proportionaler
  Schmitt-Trigger-Hysterese (`65 %` klassisch, `70 %` Choir-Anker) sowie
  $df_0/dt$-Steigungs-Sperre (`55 ms` Kappe) gegen Attack-Overshoots.
- **Feste Rollen-Slots:** Das Voicing legt je Slot Zielnote und Rolle fest
  (`Bass`, `-3rd`, `+3rd`, `+5th`, ..., bis zu **16 Stimmen** inkl. 16-Slot-`Custom Choir`).
- **`Pitch Snap` & `Pitch Pull` (`WP-118`):** Stufenlose Mischung von `0 %`
  (folgt Vibrato/Phrasierung relativ zur gerasteten Stufe mit `≥ 25 ms`
  Intervall-Portamento) bis `100 %` (voll auf Zielnoten gerastet).
- **Konsonant/Pause:** Bleibt der Eingang kurz unvoiced, wird die letzte
  Rastung gehalten; die Harmonien springen nicht.
- **Anzeige:** `harmonyMask` (12-Bit), `harmonyRoot` und `harmonyRole[]` werden
  als entspannte Atomics veröffentlicht; der Piano-Roll färbt Skalentöne dezent
  ein, das Deck zeigt Key/Scale/Voicing und die aktiven Rollen.

```mermaid
flowchart LR
    I1["input_1"] --> D["Hauptdetektor<br/>f0_1"]
    D --> H["pl_harmony<br/>30-ct Hysterese<br/>Skalen-Gitter + Slots"]
    KC["Key / Scale"] -.-> H
    VO["Voicing"] -.-> H
    TR["Follow Vibrato / Quantized"] -.-> H
    H --> PE["Poly-Engine<br/>feste Rollen-Slots<br/>Faktor-Override je Stimme"]
    I1 --> PE
    PE --> M["PL_Mix<br/>Gate offen<br/>Dry latenzkompensiert"]
    DW["dryWet"] -.-> M
    M --> L["Limiter -0.3 dBFS"] --> O["Audio Out"]
    D --> MO["MIDI-Out"]
```

---

## 8a. Modus `MIDI Chord` (WP-81b, Akkord-Harmonizer)

`MIDI Chord` ist audio-getrieben wie `Scale`, nutzt aber das **gespielte
MIDI** als Gitter. `input_1` läuft durch dieselbe Poly-Engine und denselben
`PL_Mix`; das Wet-Gate bleibt offen, auch wenn gerade kein Akkord anliegt
(Dry-Pfad unverändert).

- **Erkennung:** `pl_chord_detect` sammelt Note-On/Off und CC64 in einem
  **20-ms-Fenster** (bei ≥ 3 Tönen genügen 10 ms seit dem letzten Anschlag),
  erkennt 24 Qualitäten inkl. `Cm`, `E7b5`, `m7b5`, `dim7`, `sus`, `add9`, `9`
  und Slash-Akkorde (`C/E`). Der tiefste gespielte Ton wird zum Bass.
- **Chord Hold:** `On` (Default) hält den letzten Akkord nach dem Loslassen
  (auch ohne Sustain), bis der nächste Akkord beginnt. `Off` gibt die Rollen
  beim Loslassen klickfrei frei (mit aktivem ADSR über `Env Release`, sonst
  über die vorhandene 22-ms-Blende).
- **ADSR:** `MIDI Chord` und `Scale` nutzen die Per-Voice-ADSR (`Env Attack/
  Decay/Sustain/Release`). Jeder Slot mit geänderter Zielnote (Akkordwechsel,
  Live Input / Choir Motion) löst einen eigenen 15-ms-Dip mit anschließendem
  Attack aus, ohne Pitch/Glide zurückzusetzen; unveränderte bzw. gerollt
  angeschlagene Töne laufen ruhig durch. `Fixed Stack` bleibt unberührt.
- **Voicing:** Ein Schritt bedeutet **nächster Akkordton** über/unter der
  Melodie, nicht ein Skalenschritt. Ein Bass-Slot legt den Akkord-Bass
  (`bassPc`, sonst `rootPc`) 5..17 Halbtöne unter die gesungene Note; Slash-
  Akkorde setzen damit den geforderten Bass. Bei nur einer gehaltenen MIDI-Note
  greifen Oktav-/Power-Intervalle als Rückfall.
- **Anzeige:** `chordRootPc`, `chordBassPc`, `chordQuality`, `chordHeld` sowie
  die bestehende `harmonyMask`/`harmonyRoot` werden als entspannte Atomics
  veröffentlicht; Deck, Signal-Chain-Karte 3 und Piano-Roll zeigen den
  Live-Akkord samt Tönen, Grundton und Slash-Bass.

```mermaid
flowchart LR
    I1["input_1<br/>Gesang"] --> D["Hauptdetektor<br/>f0_1"]
    MI["MIDI-In<br/>Noten, Sustain CC64"] --> CD["pl_chord_detect<br/>20-ms-Fenster<br/>24 Qualitäten"]
    CD --> H["pl_harmony<br/>Akkordton-Schritte<br/>Bass 5..17 st unter Melodie"]
    D --> H
    VO["Voicing"] -.-> H
    TR["Snap to Note / Follow Vibrato"] -.-> H
    CH["Chord Hold"] -.-> CD
    H --> PE["Poly-Engine<br/>feste Rollen-Slots<br/>Faktor-Override je Stimme"]
    I1 --> PE
    PE --> M["PL_Mix<br/>Gate offen<br/>Dry latenzkompensiert"]
    DW["dryWet"] -.-> M
    M --> L["Limiter -0.3 dBFS"] --> O["Audio Out"]
    D --> MO["MIDI-Out"]
```

---

## 8b. Modus `Fixed Stack` (WP-99, freier Stimmenstapel)

`Fixed Stack` ist ein **audio-getriebener, freier Stimmenstapel** mit festen
Halbton-Offsets und **ohne jede Tonhöhenerkennung**. `input_1` läuft durch
dieselbe Poly-Engine und denselben `PL_Mix`; das Wet-Gate ist offen. Damit ist
der Modus unabhängig vom Quellmaterial (Gesang, E-Bass, Gitarre, Synth) und
kostet in `Detector Sync = Auto` **0 ms** zusätzliche Latenz.

- **Acht Slots (`stackSlot1..8`):** Ganzzahl-Offsets `-25..+24`; `-25 = Off`,
  `-24..+24` = Halbton-Offset relativ zum Eingang. Doppelte Offsets sind
  erlaubt (z. B. mehrfach `0 st` für Unison oder `-12 / 0 / +12`).
- **`stackFill` (`Fill to Max Voices`):** `On` wiederholt die aktiven Slots
  zyklisch bis `maxVoices` (1..16). `Off` lässt genau
  `min(aktive Slots, maxVoices)` Stimmen klingen. Default `On` mit
  `stackSlot1 = 0` ergibt sofort einen `maxVoices`-großen Unison-Chorus.
- **Transponierung:** `pitchSemitones` und Pitch-Bend verschieben **alle**
  Stapelstimmen gemeinsam; `glideMs` glättet diesen Master-Offset (bei aktivem
  Bend wird gesnappt). Mod-Wheel und Aftertouch wirken wie in `FREE`.
- **Panning:** Die Stimmen werden stabil nach `(Offset, Slot-Index)` sortiert
  und linear symmetrisch über `-1..+1` verteilt (`N = 1` exakt Mitte, für
  `N ≥ 2` Mittelwert exakt 0). Unison-Stimmen fächern so gleichmäßig auf;
  unterschiedliche Intervalle laufen von tief (links) nach hoch (rechts).
  `spread` skaliert die Positionen (`0 %` = mono).
- **Wet-Ausgang:** Sind alle acht Slots `Off`, verstummt der Wet-Zweig sauber;
  der Dry-Zweig bleibt unverändert. Der DPF-Editor zeigt im `Harmony`-Deck die
  Fixed-Stack-Ansicht mit fünf Schnell-Presets, Fill-Schalter und Lautstärke-
  unabhängiger Live-Stimmenanzeige.

```mermaid
flowchart LR
    I1["input_1"] --> PE["Poly-Engine<br/>Stimmen aus stackSlot1..8<br/>Faktor-Override je Stimme"]
    SL["stackSlot1..8<br/>-25 = Off, -24..+24 st"] -.-> ST["resolve_fixed_stack<br/>Fill / min(Slots, maxVoices)"]
    FL["stackFill"] -.-> ST
    MV["maxVoices"] -.-> ST
    ST --> PE
    PS["pitchSemitones + Pitch-Bend"] -.-> PE
    GL["glideMs"] -.-> PE
    SP["spread"] -.-> PE
    PE --> M["PL_Mix<br/>Gate offen<br/>Dry latenzkompensiert"]
    DW["dryWet"] -.-> M
    M --> L["Limiter -0.3 dBFS"] --> O["Audio Out"]
```

---

## 8c. Voice Unison & adaptives Voice-Fill (WP-100)

`voiceUnison` vervielfacht die klingenden Stimmen, ohne Latenz oder einen
Engine-Neuaufbau zu kosten. Die Basis bleibt immer erhalten:

- **`Off (1x)`** (Default) ist der Bestandspfad und bit-identisch; jeder Aufruf
  läuft durch die frühere Ein-Stimmen-Logik.
- **`2x/3x/4x`** gibt jeder gedrückten MIDI-Note (`MIDI Poly`) bzw. jeder
  Mono-Linie (`MIDI Mono`) `K` Stimmen. In `Scale`/`MIDI Chord` werden die
  aufgelösten Basis-Harmoniestimmen in den Slots `0..nBase-1` verdoppelt; die
  Kopien liegen dahinter, damit ein Live-Wechsel keine Basisrolle verschiebt.
- **`Fill`** verteilt in `MIDI Poly` die freien Slots nach einer 40-ms-
  Entprellung gleichmäßig auf die gehaltenen Tasten. In `MIDI Mono` startet
  eine Note sofort mit `maxVoices` Stimmen.
- **Clone-First-Stealing:** Eine neue Taste verdrängt zuerst eine Kopie oder
  eine ausklingende Stimme, nie eine gehaltene Basisnote. Ein kurzer
  Akkordwechsel während des Loslassens reißt dadurch keinen Akkordton ab.
- **`MIDI Mono` Legato:** Der Wechsel übernimmt alle aktiven Unison-Stimmen
  in-place und lässt sie gemeinsam gleiten (`glideMs` + `portamentoMode`).
  Wird `voiceUnison` live abgesenkt, blenden die überzähligen Kopien über
  20 ms aus; die Ein-Stimmen-Grenze kehrt erst danach zurück.
- **Panning:** eine einzelne Tonhöhe fächert linear `-1..+1` auf (Mittelwert
  exakt 0); bei Akkorden bleibt jede Notengruppe um ihre Tonhöhen-Position
  zentriert. `spread` skaliert wie bisher.

```mermaid
flowchart LR
    N["MIDI-Note-On"] --> UP["pl_voice_pool_note_on_unison"]
    UP --> P["Primärstimme<br/>isClone = 0"]
    UP --> K["K-1 Kopien<br/>isClone = 1, unisonRank"]
    K --> RC["pl_voice_pool_reconcile_unison<br/>40-ms-Debounce, Fill/Top-up"]
    P --> RC
    RC --> H["Harmonize / Formant Spread / Pan"]
    H --> PE["Poly-Engine<br/>maxVoices"]
```

---

## 8d. Formant Lookahead & Low-Band Voicing Guard (WP-111)

Zwei Verbesserungen der Sprach-Formanttreue liegen vollständig im bestehenden
Wet-Pfad und ändern bei `formantLookahead = Off` weder Latenz noch Referenzen:

- **Low-Band Voicing Guard** (`pl_transient_bypass`): Ein 1-Pol-Tiefpass bei
  850 Hz misst den niederfrequenten Energieanteil je 128-Sample-Block. Starke
  LF-Energie sperrt Cue A/Cue B (kein Rohsignal-Leck bei stimmhaftem
  Wortanfang) und beendet eine laufende Cue-B-Haltezeit sofort beim
  Vokaleinsatz. Extrem zischende Hochton-Bursts (Hi-Hat) bleiben ausgenommen.
  Reine 0-ms-Erkennung, keine zusätzliche Latenz, kein neuer Puffer außer zwei
  skalaren Filterzuständen.
- **Optionaler +6,7-ms-Lookahead** (`formantLookahead`): Bei `On` läuft die
  gemeinsame Cepstrum-LPC-Analyse weiter auf dem unverzögerten Eingang,
  während die vier LPC-Motoren (WSOLA, PSOLA, Pitch-Sync FFT, Multi-Res FFT)
  ein um `pl_lpc_lookahead_samples()` (320 @ 48 kHz) verzögertes Signal
  erhalten. Dadurch sieht die Analyse das zukünftige Fenster um das
  auszugebende Sample (zentrierte 68-%-Fensterspitze) und reagiert schneller
  auf Formantübergänge. Der Delay-Ring wird nur bei `On` allokiert; die
  Latenz meldet ausschließlich `poly_base_latency()` (+320 Samples), der
  Phase Vocoder ignoriert den Schalter (0 Samples). Zusätzlich folgt der
  LPC-Koeffizienten-Zeitbezug bei WSOLA-Up-Pitch dem faktorabhängigen
  effektiven Gruppenverzug (`pl_wsola_effective_delay`), während die
  gemeldete Host-Latenz unverändert die Nominal-Latenz bleibt.

```mermaid
flowchart LR
    IN["Eingang (voiceIn)"] --> TB["Transient Bypass<br/>+ 850-Hz-LF-Guard"]
    IN --> LPC["Gemeinsame LPC-Analyse<br/>(unverzögert)"]
    TB --> VOICE["Stimmen-/Motorenpfad"]
    LPC -. Koeffizienten .-> VOICE
    IN --> DLY["Lookahead-Ring<br/>nur bei formantLookahead = On"]
    DLY --> VOICE
```

---

## 8e. Multi-Voice MIDI-, MPE- & CLAP-Note-Expression-Ausgang (WP-87a)

Der Ausgangspfad (`pl_midi_out`, `pl_mpe_out`, `pl_midi_delay` und im CLAP-Build
zusätzlich `hosts/dpf/DpfClapNoteExprBridge.cpp`) erlaubt sowohl klassisches
Audio-to-MIDI als auch die polyphone Ansteuerung externer Synths mit allen
aktiven Harmoniestimmen:

- **`Pitch Detect` (Default):** Monophone Ausgabe der erkannten
  `input_1`-Tonhöhe inkl. 14-Bit Pitch Bend (bit-identisch zum Bestand).
- **`Voices (MIDI)`:** Polyphone Ausgabe aller bis zu **16 Stimmen** als
  quantisierte MIDI-Noten auf Kanal 1 (`15 ms` Initial-Confirm).
- **`Voices (MPE)` & native CLAP Note Expressions:** Einheitliches
  Option-A-Legato über alle Modi (`0 ms` Initial-Confirm, Retrigger nur bei
  `150 ms` Stille-Hangover, echtem `onset` oder Bend-Range-Schiene),
  kontinuierliche Per-Voice Channel Pressure (`3 ms` Attack / `30 ms` Release
  Block-RMS) und detektor-kompensiertes `PL_MidiDelay`
  (`max(0, L_audio − D_det)`). Über VST3/LV2/AU/Standalone laufen bis zu
  **15 Stimmen** als MPE Lower Zone (Ch 2–16, Ch 1 Master); in CLAP-Hosts mit
  nativer Expression-Unterstützung (z. B. Bitwig) schaltet die Brücke
  automatisch auf **alle 16 Stimmen** ohne Clipping um (`CLAP_EVENT_NOTE_ON` /
  `TUNING` / `PRESSURE` / `BRIGHTNESS` / `NOTE_OFF`).

```mermaid
flowchart LR
    DET["Detektor (Per-Hop)<br/>+ Block-RMS 3/30 ms"] --> SEL{"midiOutMode"}
    ENG["Poly-Engine<br/>aktive Stimmen 1..16"] --> SEL
    SEL -->|"Pitch Detect"| MO["pl_midi_out (Mono)"]
    SEL -->|"Voices (MIDI / MPE)"| MPE["pl_mpe_out<br/>Option-A-Legato + Pressure"]
    MO --> DLY["PL_MidiDelay<br/>max(0, L_audio - D_det)"]
    MPE --> DLY
    DLY -->|"VST3 / LV2 / AU / Standalone"| MOUT["MIDI / MPE Out<br/>16v Ch1 / 15v MPE"]
    DLY -->|"CLAP Bridge (zero DPF edits)"| COUT["CLAP Note Expressions<br/>16v Tuning / Pressure / Brightness"]
```

---

## 9. Diagnose in der UI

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
