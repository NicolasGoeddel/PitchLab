# PitchLab

Eigenständiges JUCE-Audio-Plugin, das die im SPARTA-Projekt entwickelte
Pitch-Shift-Engine (FFT-Phasen-Vocoder, Bernsee/SMB-Vorlage) als schlankes
1–2-Kanal-Plugin bereitstellt. Es ist der Regressions- und Ausgangspunkt für
die spätere Standalone-Version.

## Schichtung

Der klangliche Kern ist host-neutral und in reinem C11 gehalten
(`src/dsp`, `src/analysis`, `src/midi`, `src/core/pl_params.c` und
`src/core/pl_instance.c`); er lässt sich ohne JUCE bauen und testen
(`-DPL_WITH_JUCE=OFF`). JUCE ist ausschließlich **Adapter**: `PluginProcessor`
übersetzt Host-Buffer, MIDI und Parameterblöcke an die `pl_instance`-API, und
der Editor rendert die UI. Die gesamte Orchestrierung (Modus-Dispatch,
Gate-Ziel, Dry/Wet-Verteilung, Latenz, Reconfiguration) liegt in
`src/core/pl_instance.c`.

**Version:** 0.12.0 (Release Candidate — über 1.0.0 entscheidet der Hörtest des
Nutzers; siehe [`docs/RELEASE.md`](docs/RELEASE.md))
**Stand:** P0–P8 + Verhaltenskorrekturen (Attack-Snap, Stummschaltung,
einstellbare Fixed-Referenznote), Dry/Wet in allen Modi (`PL_Mix`, Gate nur auf
Wet, Dry nie gemutet), Mono-Snap, Pitch-Wheel, vollständige
UI-Parametrisierung, Detektion bis 25 Hz, Quellmodus `Input 2` (`REFERENCE`)
mit Referenzdetektor 25–1200 Hz

## Funktionsumfang

- **Mono/Stereo** (Bus-Layout 1–2 Kanäle, keine 64-Kanal-Variante).
- **Vier Betriebsmodi** (`Pitch Source`):
  - **`FREE`** – nur der `Pitch`-Regler wirkt (klassischer Pitch-Shifter).
  - **`Input 2` (`REFERENCE`)** – die Tonhöhe von `input_2` (z. B. Bass)
    bestimmt den Faktor für `input_1` (z. B. Mikrofon):
    `Faktor = f0(input_2) / f0(input_1)`. **Keine MIDI-Note nötig**, der
    Ausgang bleibt hörbar (kein Gate). Anliegende MIDI-Noten werden ignoriert.
  - **`MIDI_MONO`** – die gespielte Note bestimmt monophon die Ziel-Tonhöhe
     (direkt/ohne Kaltstart-Rampe).
  - **`MIDI_POLY`** – alle gehaltenen Noten harmonisieren dasselbe
    Eingangssignal (Voice-Pool bis 8 Stimmen, Default 4).
- **Pitch Detection** (YIN/CMNDF am Eingang, 12 kHz, **25–1200 Hz**) parallel
  zum Audio-Pfad → **0 Samples** zusätzliche Audiolatenz. **Zweipfad:** ein
  kurzes Fenster (N'=512, ~43 ms) liefert Reaktion und Tonhöhen > 100 Hz; ein
  langes Fenster (N'=1024, ~85 ms, bis 25 Hz) wird nur für tiefe/unklare
  Frames zusätzlich ausgewertet. Dadurch verbessert sich die Erkennung tiefer
  Töne, **ohne** die Reaktionszeit normaler Tonhöhen zu verschlechtern.
  **Vocal Fry** (25–80 Hz, oft irregulär/knarrend) ist grundsätzlich
  schwieriger: bei starker, sehr tiefer Amplitudenmodulation (bis nahe null)
  kann die Erkennung aussetzen; bei 60 % AM-Tiefe und 25 Hz Modulation werden
  im Test durchgehend voiced-Frames erreicht (Details: `docs/PARAMETERS.md`).
- **MIDI-Out** mit Nearest-Note + 14-Bit-Pitch-Bend, Hysterese,
  Latenzausgleich.
- **Harmonisierung** mit deterministischer Dekorrelation, Gain-Management
  (1/N, 1/√N, Auto-AGC), Peak-Limiter (−0,3 dBFS) und Dry/Wet.

## Parameter

| Anzeigename | ID | Bereich | Default | Automatisierbar |
|---|---|---|---|---|
| Pitch | `pitchSemitones` | −24.0 … +24.0 Halbtöne | 0.0 | ja (engine-seitig geglättet 80 ms) |
| Dry/Wet | `dryWet` | 0 … 100 % | 100 % | ja |
| Spread | `spread` | 0 … 100 % | 35 % | ja |
| Glide | `glideMs` | 0 … 300 ms (0 = aus) | 80 | ja |
| FFT Size | `fftSize` | 1024 / 2048 / 4096 / 8192 | 4096 | nein (Re-Init) |
| Oversampling | `oversampling` | 4 / 8 | 4 | nein (Re-Init) |
| A4 Reference | `a4` | 400 … 480 Hz | 440 | nein |
| Fixed Reference Note | `fixedReferenceNote` | 0 … 127 (Note + Name, z. B. `A4 (69)`) | 69 (A4) | nein |
| Confidence Gate | `confidenceGate` | 0 … 1 | 0.7 | nein |
| CMNDF Threshold | `pitchThreshold` | 0.05 … 0.5 | 0.15 | nein |
| MIDI Out | `midiOutEnabled` | an/aus | **an** | ja |
| Bend Range | `bendRange` | 1 … 24 Halbtöne | 2 | nein |
| Velocity Floor | `velocityFloor` | −90.0 … −12.0 dBFS | **−48.0 dBFS** | ja |
| Velocity Ceiling | `velocityCeiling` | −30.0 … 0.0 dBFS | **−6.0 dBFS** | ja |
| Pitch Source | `pitchSource` | FREE / Input 2 (REFERENCE) / MIDI_MONO / MIDI_POLY | FREE | nein |
| Pitch Reference | `pitchReference` | Snap to Note / Follow Input / Fixed A4 (nur in MIDI_MONO/MIDI_POLY; bei FREE/Input 2 ausgegraut) | Snap to Note | nein |
| Max Voices | `maxVoices` | Anzahl klingender Noten 1 … 8 | **4** | nein |
| Voice Mix | `voiceMix` | SUM_1_OVER_N / SUM_1_OVER_SQRT_N / AUTO_AGC | SUM_1_OVER_N | nein |

## Bedienhinweise

- **`FREE`:** `Pitch (semitones)` in Halbtönen (−24 … +24; 0 = neutral,
  +12 = eine Oktave höher, −12 = eine Oktave tiefer). Der Host zeigt den Wert
  als `+7.00 st` / `-12.00 st`. Intern wird der Faktor `2^(semitones/12)`
  gebildet und auf 0.25 … 4.0 begrenzt (entspricht exakt ±24 Halbtönen).
  Bei extremen Werten nehmen Phasor-Artefakte hörbar zu.
  In den MIDI-Modi (`MIDI_MONO`/`MIDI_POLY`) wirkt derselbe Regler als
  globaler Transpose-Offset zusätzlich zur gespielten Note.
- **`Input 2` (REFERENCE):** Der konkrete Anwendungsfall — **Bass auf
  `input_2`, Mikrofon/Gesang auf `input_1`**. Das Plugin verarbeitet
  ausschließlich `input_1`; die erkannte Tonhöhe von `input_2` liefert den
  Ziel-Faktor `f0(input_2) / f0(input_1)` (inkl. Vibrato/Glissando). Es wird
  **keine MIDI-Note** benötigt. Ohne gültige Referenz ist der Faktor `1.0`
  (Ausgang = `input_1` unverändert bzw. nur `pitchSemitones`); geht eine
  vorhandene Referenz verloren, hält das Plugin den letzten gültigen Faktor
  (kein Sprung). Der Ausgang bleibt immer hörbar. `Pitch Reference` ist in
  diesem Modus wirkungslos (ausgegraut), MIDI-Noten werden ignoriert.
- **`MIDI_MONO`:** Keyboard/Sequencer → MIDI-In von PitchLab. Die gespielte
  Note bestimmt die Ziel-Tonhöhe. `Pitch Reference` legt die Bezugsgröße fest
  (drei Optionen, nur in den MIDI-Modi wirksam; Details und Zahlenbeispiele im
  Abschnitt [Dual-Input & Reference-Semantik](#dual-input--reference-semantik)):
  - `Snap to Note` (früher `ABSOLUTE`): Hard-Tune auf die Note,
    Faktor = `f_note / f0(input_1)`. **Ohne gültige/plausible Detection wird
    der letzte gültige Faktor gehalten** (kein Rückfall auf A4, kein
    Clamp-Faktor); beim Attack (unvoiced → voiced) wird der erste gültige
    Faktor sofort gesetzt (Snap), nicht hochgeglitten.
  - `Follow Input` (früher `RELATIVE_INPUT`): Intervall relativ zum
    **Notenraster** von `input_1`, Faktor =
    `2^((note+bend - round(noteOf(f0)))/12)` → Eingangs-Intonation bleibt.
  - `Fixed A4` (früher `FIXED_A4`): Faktor =
    `(440/a4) * 2^((note+bend-fixedReferenceNote)/12)` gegen eine feste
    Referenznote. `fixedReferenceNote` ist einstellbar (Default 69 = A4);
    mit dem Default ist das Verhalten identisch zum bisherigen `Fixed A4`.
    `a4` bleibt für abweichende Stimmungen (z. B. 432 Hz).
- **`MIDI_POLY`:** Akkorde harmonisieren dasselbe Eingangssignal. `Max Voices`
 ist die **Anzahl klingender Noten 1..8** (keine Carrier-Stimme). `Voice Mix`
  bestimmt die Pegelnormierung; `AUTO_AGC` hält den Pegel konstant,
  `SUM_1_OVER_N` ist kohärent pegelneutral. `Spread` verteilt die Stimmen
  **nach Tonhöhe** (nicht nach Stimmen-ID): `0 %` = alle mittig (L/R
  bit-identisch), `100 %` = tiefster Ton ganz links, höchster ganz rechts,
  linear in **Halbtönen**; die Pan-Positionen werden mit ~100 ms geglättet,
  damit ein hinzukommender/wegfallender Ton die anderen Stimmen nicht
  verschiebt. Bei Mono-Ausgang hat `Spread` keine Wirkung. Bei `spread > 0`
  führen **beide** Ausgänge Signal, auch wenn nur `input_1` belegt ist.
- **`Glide`:** `0 … 300 ms`, `0` = aus. **Start = sofort:** eine frische Note
  auf einer frei gewordenen Stimme steht sofort auf ihrer Tonhöhe (Engine-Snap);
  nur die 85-ms-Amplitudenblende blendet ein. **Wechsel = Glide:** Legato-
  Wechsel, Voice-Stealing, Referenz-/Detektions-Nachführung und Änderungen des
  `pitchSemitones`-Offsets während gehaltener Töne werden über `glideMs`
  geglättet. Bei `glideMs = 0` gilt durchgehend sofortiger Sprung. Im
  `MIDI_MONO`-Pfad setzt ein **Note-On** den Ziel-Faktor ebenfalls sofort
  (Snap) — kein Glide von der detektierten zur gespielten Tonhöhe.
- **`Dry/Wet`:** `0 %` = nur Dry (Original), `100 %` = nur Wet
  (pitch-verschoben); der Wert wirkt in **allen vier Modi**. Die Mischung läuft
  über `PL_Mix`; das Gate liegt **nur auf dem Wet-Zweig** (FREE offen,
  `Input 2` = voiced, `MIDI_MONO`/`MIDI_POLY` = Note gehalten inkl. Sustain).
  Der Dry-Anteil wird **nie gemutet** und läuft latenzkompensiert
  (phasenrichtig zum Wet); der Ausgang endet in einem Limiter bei −0,3 dBFS.
- **`Pitch-Bend` (MIDI-In):** Bend-Events (14 Bit) wirken in `MIDI_MONO` und
  `MIDI_POLY` auf die Tonhöhe; Skalierung über `bendRange`
  (`offsetHalbtöne = (bend14 − 8192)/8192 · bendRange`). Der Offset wird mit
  **10 ms** geglättet (unabhängig von `glideMs`), addiert sich zu Note und
  `pitchSemitones`; beim Note-On werden Note + Offset gemeinsam gesnappt. In
  `FREE` ohne Wirkung. `bendRange = 0` = kein Effekt. Note-Off/All-Notes-Off
  setzt den Bend auf die Mitte zurück.
- **Stummschaltung (`MIDI_MONO` / `MIDI_POLY`):** Ohne gehaltene Note ist der
  **Wet-Anteil stumm** (Gate-Fade ~10 ms, klickfrei); der Dry-Anteil bleibt
  hörbar. Das **Sustain-Pedal
  (CC64)** wird berücksichtigt: bei gehaltenem Pedal bleibt der Ton, auch wenn
  die Tasten losgelassen werden. `FREE` bleibt unverändert immer hörbar. Die
  Stummschaltung ist eine reine Amplituden-Multiplikation und ändert die
  **Latenz nicht**.
- **`MIDI Out`:** gibt die **erkannte Eingangstonhöhe** als Note + Bend aus
  (nicht die gespielte Note). Eingehendes MIDI wird konsumiert und **nicht**
  durchgeschleift (keine MIDI-Rückkopplungsschleife).
- **`Velocity Floor` / `Velocity Ceiling`:** Die Anschlagstärke (Velocity 1…127)
  folgt dem Pegel des Analysesignals: RMS über ~50 ms → dBFS → **dB-linear**
  zwischen Floor und Ceiling. Unter dem Floor wird kein Note-On ausgegeben,
  über dem Ceiling gilt 127 (Default −48 dBFS → 1, −6 dBFS → 127). Eine
  3-dB-Hysterese verhindert Notenauslösung durch leises Rauschen. Die Velocity
  wird nur beim Note-On gesetzt und nicht nachgeführt.
- **Note-Off-Garantie / Panik:** Jedes Note-On erhält genau ein Note-Off
  (Legato-Wechsel oder 150-ms-Hangover). Bei `prepareToPlay`,
  `releaseResources`, Transport-Stop, FFT-/Oversampling-Wechsel, Modus-Wechsel,
  Preset-Laden und Bypass sendet das Plugin ein **All-Notes-Off +
  All-Sound-Off + Pitch-Bend-Reset (8192)**, damit keine Töne hängen bleiben.
- **`Bend Range`** muss zur Bend-Range des Empfangs-Instruments passen
  (Default 2 = ±1 Halbton).
- **`FFT Size` / `Oversampling`** lösen einen Re-Init aus (nur im
  Message-Thread, klickfrei per Crossfade) und sind daher **nicht**
  automatisierbar. Beide wirken in **allen Modi**, auch in `MIDI_POLY` (die
  Poly-Engine folgt der User-FFT); die gemeldete Latenz ist danach in allen
  Modi gleich.

## Dual-Input & Reference-Semantik

Das Plugin ist **mono-intern**, hat aber zwei Audio-Eingänge:

- `input_1` = **Hauptsignal** (wird harmonisiert / pitch-korrigiert) — das
  **einzige** audio-seitig verarbeitete Signal.
- `input_2` = **optionales Referenzsignal**, **ausschließlich Steuersignal**.
  Es kann **nie** im Ausgang erscheinen; ist nur `input_2` belegt (und
  `input_1` still), ist der **Ausgang still** (kein Durchreichen). Ist
  `input_2` nicht belegt, verhält sich alles wie bisher (Eigenanalyse von
  `input_1`).

> **Wichtiger Hinweis — Mono-Intern (bewusste Verhaltensänderung):**
> Die Poly-Engine ist **mono-intern**. Nur `input_1` wird verarbeitet,
> `input_2` ist **ausschließlich Steuersignal**. Ein echtes Stereosignal auf
> `input_1`/`input_2` wird **nicht** als Stereopaar verarbeitet; bei
> `spread = 0` sind beide Ausgänge **bit-identisch**. Diese Einschränkung ist
> eine **bewusste Verhaltensänderung gegenüber früheren Versionen** (vor P8.4
> wurden beide Eingänge audio-seitig auf die Kanäle verteilt) und entspricht
> der Spezifikation „mono intern“.

Beide Eingänge werden als **monophon** angenommen. Die Tonhöhenquelle wird
**explizit über `Pitch Source` gewählt** (kein implizites Vorrangschema mehr):

| `Pitch Source` | Tonhöhenquelle | Ohne Quelle |
|---|---|---|
| `FREE` | nur `pitchSemitones` | — (immer) |
| `Input 2` (`REFERENCE`) | `f0(input_2)/f0(input_1)` | Faktor 1.0 (+ `pitchSemitones`); Ausgang hörbar |
| `MIDI_MONO` | gespielte MIDI-Note | stumm (Gate), Neutralwert 1.0 |
| `MIDI_POLY` | alle gehaltenen MIDI-Noten | stumm (Gate) |

In `REFERENCE` haben **Audio-Referenz Vorrang**; anliegende MIDI-Noten werden
ignoriert (dokumentiert). `Pitch Reference` ist nur in `MIDI_MONO`/`MIDI_POLY`
wirksam und in `FREE`/`Input 2` ausgegraut.

Die Belegt-Erkennung nutzt ein gleitendes RMS-Fenster von **100 ms** mit
Hysterese (−70 dBFS ein, −73 dBFS aus) und flackert nicht. Der
Referenz-Faktor ist `f0(input_2) / f0(input_1)`; er wird geglättet
(1-Pol, τ 10 ms auf `log2`), bei Verlust **gehalten** (kein Sprung auf 1.0)
und auf 0.25–4.0 begrenzt. Der erste gültige Referenzwert nach einem
Moduswechsel wird **gesnappt** (ohne Glättung), danach normal geglättet.
Der Referenzdetektor deckt denselben Bereich wie der Hauptdetektor ab
(**25–1200 Hz, Zweipfad**) und erhöht die **Audiolatenz nicht**.

### Zahlenbeispiele je Modus (Eingang 220 Hz, Note A4)

| Modus | Eingang `input_1` | Bezug | Faktor | Ergebnis |
|---|---|---|---|---|
| `Input 2` | 330 Hz, `input_2` = 220 Hz | `f0(input_2)/f0(input_1)` | 220 / 330 = 0.667 | **220 Hz** (folgt Referenz inkl. Vibrato/Glissando) |
| `Snap to Note` | 220 Hz, MIDI A4 | Note A4 (69) | 440 / 220 = 2.0 | **440 Hz** (exakt, Intonation verworfen) |
| `Follow Input` | 220 Hz + 30 cents, MIDI A4 | nächstes Raster = A3 | 2^((69−57)/12) = 2.0 | **440 Hz + 30 cents** (Intonation bleibt) |
| `Fixed A4` | 432 Hz, MIDI A4, `A4` = 432 Hz | feste A4-Referenz | 440 / 432 = 1.0185 | **440 Hz** (kalibriert) |

**Warum war der Unterschied vorher unsichtbar?** Bei einem sauber gestimmten
Eingangssignal (exakt auf dem Notenraster) liefern alle Varianten dieselbe
Note. Der Unterschied liegt ausschließlich in der **Feinstimmung** (Cents)
und in der **Bezugsquelle** — die Tabelle macht beides explizit.

**Migration alter States:** Beim Laden alter Presets wird der
`ReferenceSchema`-Marker ausgewertet. Alte Referenz-Optionen werden
abgebildet (`ABSOLUTE → Snap to Note`, `RELATIVE_INPUT → Follow Input`,
`FIXED_A4 → Fixed A4`), und ein gespeichertes **`Follow Reference` wird zu
`pitchSource = Input 2`** (in jedem vorherigen `pitchSource`). Alle anderen
Kombinationen behalten ihre Bedeutung; `pitchSource`-Indizes werden
umnummeriert (alt `MIDI_MONO`/`MIDI_POLY` → neu 2/3). Siehe
[`docs/PARAMETERS.md`](docs/PARAMETERS.md).

> **Hinweis `MIDI_POLY`:** Dort gibt es keinen per-Stimme-Audioreferenzpfad.
> Die Audio-Referenz ist ausschließlich über den eigenen Modus `Input 2`
> (Mono-Codec-Pfad) verfügbar.

## Latenz

Die gemeldete Latenz entspricht der **tatsächlichen Gruppenlaufzeit**:

```
latency = FRAME_SIZE + FFT          (osamp-unabhängig)
Default (128, 4096, osamp=4): 128 + 4096 = 4224 Samples  (88 ms @ 48 kHz)
```

| FFT | Oversampling | Latenz (Samples) | @ 48 kHz |
|---:|---:|---:|---:|
| 1024 | 4 / 8 | 1152 | 24,0 ms |
| 2048 | 4 / 8 | 2176 | 45,3 ms |
| 4096 | 4 / 8 | 4224 | 88,0 ms |
| 8192 | 4 / 8 | 8320 | 173,3 ms |

Die tatsächliche Laufzeit wurde per Impulsantwort verifiziert
(`tests/latency_matrix_test.c`, L1: gemeldet == tatsächlich für alle
Kombinationen). Die Engine-Laufzeit ist die volle Fensterlänge `FFT`; der
128-Sample-Frame-Adapter kommt hinzu. **Die Latenz ist unabhängig vom
Oversampling.**

> **Hinweis:** Seit P8.3 wirkt der `FFT Size`-Parameter **auch im Modus
> `MIDI_POLY`**: die Poly-Engine wird bei Änderung von `fftSize`/`oversampling`
> im Message-Thread vollständig neu aufgebaut (alle 8 Stimmen), im Audio-Thread
> atomar getauscht und ~15 ms überblendet (klickfrei, gehaltene Noten bleiben
> erhalten). Die gemeldete Latenz folgt danach `FRAME + FFT` — z. B.
> `MIDI_POLY` + FFT 1024 → **1152 Samples** statt 4224.

Die Latenz ist unabhängig von der Stimmenzahl (alle Stimmen erhalten denselben
128-Sample-Frame → sample-genau synchron, identische Latenz). Sie wird bei
FFT-/Oversampling-Wechsel im Message-Thread neu berechnet und per
`setLatencySamples` + `updateHostDisplay` an den Host gemeldet. Der MIDI-Ausgang
und der Dry-Pfad des Mixers werden intern um exakt diese Latenz verzögert
(PDC/Latenzausgleich), damit nachfolgende Instrumente synchron klingen und
Dry/Wet phasenrichtig bleibt.

## Bekannte Einschränkungen

1. **T2-Befund (14–16 kHz Rauschband) — akzeptierte Einschränkung.** Der
   Langzeit-Spektraltest meldet im Band 14–16 kHz **1.2554 dB** (Schwelle
   1.0 dB). Ein deterministischer 15-kHz-Sinus zeigt **0.0000 dB**; der Effekt
   ist Messrauschen der verrauschten HF-Bins über die 60-min-Mittelung, keine
   hörbare Verzerrung. Die Schwelle wurde **nicht** angepasst. Details und
   Begründung: [`docs/RELEASE.md`](docs/RELEASE.md) §3.
2. **4224 Samples Latenz (88 ms @ 48 kHz) im Default (FFT 4096)** —
   prinzipbedingt durch die FFT-Phasen-Vocoder-Struktur (eine Fensterlänge +
   Frame-Adapter). Kleine FFT (z. B. 1024) senkt sie auf 1152 Samples. Seit
   P8.3 wirkt `FFT Size` **auch im `MIDI_POLY`-Modus** (Re-Init + Crossfade).
3. **Default 4 Stimmen** — CPU-sicher. Bis 8 Stimmen möglich; bei 96 kHz und
   8 Stereo-Stimmen steigt die Last deutlich (Messwerte in `docs/STATUS.md`).
4. **MIDI-Out ist bei Effekt-Plugins host-abhängig.** Carla/Reaper/Bitwig
   routen zuverlässig; Ardour teils eingeschränkt. Der MIDI-Out-Port muss im
   Patchbay **manuell** verbunden werden.
5. **Kein CLAP, kein VST2** in v1 (Carla lädt VST3/LV2).

## Formate

**JUCE-Build (Standard):** `VST3`, `LV2` und `Standalone`.
`COPY_PLUGIN_AFTER_BUILD` ist bewusst `FALSE`, damit Builds nicht ungefragt nach
`~/.vst3` installieren; Carla und Tests laden direkt aus dem Build-Ordner.

**DPF-Adapter (`make dpf`, Paket I):** `CLAP`, `LV2`, `VST3` und
`Standalone` (JACK/native) aus demselben C11-Kern, **ohne JUCE**. Artefakte
liegen unter `build-dpf/bin/` (`PitchLab.clap`, `PitchLab.lv2`,
`PitchLab.vst3`, `PitchLab`). CLAP gibt es nur in diesem Build.

## Build

Voraussetzung: CMake >= 3.22, ein C/C++17-Compiler sowie die JUCE-Quellen.
JUCE liegt als git-Submodul unter `third_party/JUCE` (gepinnt auf 8.0.12),
abrufbar mit `git submodule update --init --recursive`; ein abweichender Pfad
ist über `-DJUCE_PATH=...` möglich. **Kein SAF, kein
OpenBLAS und kein LAPACKE** — die FFT stammt aus der vendorten KissFFT-Kopie
(`third_party/kissfft/`) über `src/dsp/pl_fft.c`.

### Komfort: Makefile

Ein [`Makefile`](Makefile) bündelt die üblichen Schritte (Wrapper um CMake,
kein Ersatz dafür):

```sh
cd pitchlab
make                 # Release-Build (VST3, LV2, Standalone) -> build/
make debug           # Debug-Build -> build-debug/
make test            # Build mit PL_BUILD_TESTS=ON + ctest
make dpf             # DPF-Adapter (CLAP/LV2/VST3/Standalone) ohne JUCE -> build-dpf/
make test-dpf        # DPF-Adapter-Tests + C-Tests in build-dpf-test/
make install         # nach $(DESTDIR)$PREFIX/{.vst3,.lv2,.local/bin}
make install-dpf     # DPF-Artefakte nach $(DESTDIR)$PREFIX/{.clap,.vst3,.lv2,.local/bin}
make uninstall        # entfernt genau diese Artefakte
make clean           # baut build/, build-debug/, build-test/, build-dpf*/ ab
make help            # Übersicht
```

`make install` berücksichtigt `HOME`/`PREFIX` sowie `DESTDIR` (z. B.
`make install DESTDIR=$(mktemp -d)`), `JUCE_PATH`, `BUILD_TYPE` und
`INSTALL_VST3`/`INSTALL_LV2`/`INSTALL_BIN` sind oben im Makefile
konfigurierbar. **Der JUCE-Build erzeugt kein CLAP** (JUCE 8.0.12 kann es
nicht); CLAP kommt ausschließlich aus `make dpf`.

### DPF-Adapter (Paket I)

DPF und Dear ImGui liegen als gepinnte git-Submodule unter
`third_party/DPF` und `third_party/imgui`:

```sh
git submodule update --init --recursive   # inkl. DPF->pugl
make dpf
make install-dpf        # optional; ersetzt ggf. vorhandene JUCE-VST3/LV2
```

Abweichende Pfade: `-DDPF_PATH=...` und `-DIMGUI_PATH=...` (analog
`-DJUCE_PATH=...`). Der DPF-Build ist vollständig JUCE-frei
(`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON`). `make test-dpf` baut und startet
`dpf_adapter` (DPF1–DPF4) plus die Core-Tests.

Äquivalent ohne Makefile:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel

# Tests (SAF nur als Referenz-Backend für den A/B-Null-Test)
cmake -S . -B build-test -DCMAKE_BUILD_TYPE=Release -DPL_BUILD_TESTS=ON
cmake --build build-test --parallel
ctest --test-dir build-test --output-on-failure
```

Die Artefakte liegen unter `build/pitchlab_artefacts/Release/`
(`VST3/`, `LV2/`, `Standalone/`).

Zur Konfigurationszeit schreibt CMake automatisch eine Build-Info
(`build*/generated/pl_buildinfo.h`, nicht eingecheckt) mit Version,
Commit-Kurz-Hash, Zeitstempel (UTC) und Dirty-Markierung. Sie erscheint als
dezente Fusszeile im Editor (`v0.12.0 · <hash> · <ISO-Zeit> · dirty`) und beim
Konfigurieren als Zeile `-- PitchLab build info: …`. Fallback ohne git:
Hash `unknown`, dirty `0`.

Seit P2 ist das Produktions-Target vollständig von SAF entkoppelt
(`pl_compat.h` + `pl_fft.c` + vendored KissFFT/`md_malloc`). SAF wird nur noch
im Testtarget als **Referenz-Backend** für den A/B-Null-Test gebaut und
gelangt nicht in die Plugin-Artefakte.

### Build-Optionen (WP-10)

| Option | Default | Wirkung |
|---|---|---|
| `PL_WITH_JUCE` | `ON` | Schaltet `add_subdirectory(JUCE)` und alle JUCE-Targets (Plugin, Editor, `vst3_param_probe`). Bei `OFF` bauen nur der C-Kern (`pl_core`/`pl_dsp`/`pl_analysis`/`pl_midi`) und die C-Tests — ohne JUCE-Quellen. |
| `PL_FORMATS` | `VST3;LV2;Standalone` | Speist `FORMATS` von `juce_add_plugin`. Leere Liste ⇒ kein Plugin-Target, der Kern baut weiter. Der LV2-Patchschritt läuft nur, wenn `LV2` enthalten ist. |
| `PL_BUILD_AB_NULL_TEST` | `ON` | Gated die Referenz-Builds (SAF-Vendorkopie, `pl_dsp_ref`). Bei `OFF` bauen `ab_null`/`latency_matrix` nicht und skippen in `ctest` sichtbar (Exitcode 0). |
| `PL_WITH_DPF` | `OFF` | Baut den DPF-Adapter unter `hosts/dpf` (CLAP/LV2/VST3/Standalone) und die Dear-ImGui-Shell, ohne JUCE. Benötigt die Submodule `third_party/DPF` und `third_party/imgui`. |
| `PL_DPF_FORMATS` | `clap;lv2;vst3;jack` | `dpf_add_plugin(TARGETS ...)`. `jack` ist der Standalone-Build. |
| `DPF_PATH` / `IMGUI_PATH` | `third_party/DPF`, `third_party/imgui` | Abweichende Submodul-Pfade. |

```sh
# Kern ohne Host (keine JUCE-Quellen nötig)
cmake -S . -B build-core -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON
cmake --build build-core --parallel
ctest --test-dir build-core --output-on-failure

# nur VST3, ohne LV2-Patchschritt
cmake -S . -B build-vst3 -DPL_FORMATS=VST3

# ohne Referenzquellen (ab_null/latency_matrix skippen sichtbar)
cmake -S . -B build-core -DPL_WITH_JUCE=OFF -DPL_BUILD_TESTS=ON -DPL_BUILD_AB_NULL_TEST=OFF
```

Der Include-Grenzen-Check `core_include_hygiene` (ctest) prüft mechanisch, dass
`src/dsp`, `src/analysis` und `src/midi` frei von JUCE-/DPF-/Host-SDK-Includes
sind und nur aus `.c`/`.h` bestehen. Er läuft auch mit `PL_WITH_JUCE=OFF`.

## Tests

Enthalten (alle an `ctest` angebunden):

- `pl_engine_stability_test` – portiertes SPARTA-Harness (T1–T7) gegen
  `pl_fft_*`. T2 bleibt bekannt bei 1.2554 dB (akzeptierte Einschränkung,
  Schwelle unverändert). **Nicht in `make test`/`ctest -L core`** (Laufzeit,
  Label `slow`); der Langlauf läuft ausschließlich **einmal am Ende** von
  `scripts/ci.sh` (Schritt 4) und wird dort gezielt per
  `ctest -R engine_stability` gestartet. Target hinter
  `-DPL_ENABLE_ENGINE_STABILITY_TEST=ON` (Default `OFF`).
- `pl_overload_test` – WP-34: Erholung nach Notensturm (Ausgabe exakt still),
  deterministischer Event-Überlauf mit Verlustzähler, Extremwerte
  (NaN/Inf/1e30/DC) mit Erholung ohne Re-Init und Pflicht-Blockmatrix
  1/33/64/127/512/1024 (deterministischer Hash, kein RT-Verstoß).
- `pl_ab_null_test` – A/B-Null-Test (SPARTA-Original mit `saf_fft_*` vs.
  PitchLab mit `pl_fft_*`); Kriterium bit-identisch. Nur hier wird SAF gebaut.
- `pl_detection_test` – D1–D5.
- `pl_deep_pitch_test` – V1/V2/V5: tiefe Töne (30/40/55/80 Hz ±10 cents),
  Konvergenz 110→40 Hz ≤ 150 ms, Vocal-Fry-Näherung (45 Hz + 25 Hz AM ≥ 70 %
  voiced, keine Oktavsprünge).
- `pl_detection_bench` – CPU-Benchmark der Zweipfad-Detektion (kein Pass/Fail).
- `ui_param_coverage` – U1: Quelltext-Abgleich registrierte Parameter gegen
  Editor-Controls (keine Lücke zulässig).
- `pl_midi_test` – M1–M4 + Latenz-Ring-Selbsttest.
- `pl_midi_out_test2` – N1–N7: Note-Off-Bilanz, Delay-Überlast,
  Latenzänderung, Panik (All-Notes-Off + Bend 8192), Velocity-Kurve/-Stabilität,
  Note-On mit Velocity 0 als Note-Off.
- `pl_midi_in_test` – I1–I7.
- `pl_latency_test` – Regressionsgate 4224 Samples (FRAME+FFT).
- `pl_latency_matrix_test` – L1–L3: Latenzmatrix (gemeldet==tatsächlich),
  PDC-Dry/Wet-Konsistenz, Re-Init.
- `pl_poly_test` – P1–P6 (Polyphonie).
- `pl_poly_bench` – CPU-Benchmark (kein Pass/Fail).
- `pl_lifecycle_test` – P7-QA: create/destroy, prepare/reset mehrfach,
  `maxVoices`-/Modus-Wechsel, MIDI-Delay-Remap (Basis für ASan/TSan).
- `pl_mixer_test` – X1–X6: Dry latenzkompensiert (kein Loop, Pegel),
  Dry/Wet-Mischung, Spread auf beide Ausgänge, pro-Stimme-Panning.
- `pl_reference_test` – R1–R8: Dual-Input-Referenz (Belegt-Erkennung,
  Faktor `f0_ref/f0_main`, Hold/Oktavschutz), Vibrato-Transparenz,
  MIDI-Priorität, Semantik `Snap to Note` vs. `Follow Input` und
  State-Migration der alten `pitchReference`-Werte.

### CI / Testgruppen

Die ctest-Einträge tragen Labels (auch mit `PL_WITH_JUCE=OFF`):

| Label | Inhalt | Aufruf |
|---|---|---|
| `core` | alle Tests, die ohne Referenzquellen laufen (41 registriert, inkl. der sichtbaren SKIP-Platzhalter) | `ctest --test-dir build-test -L core --output-on-failure` |
| `ref` | zusätzlich die Tests, die SAF/`pl_dsp_ref` brauchen: `ab_null`, `latency_matrix` (tragen beide Labels) | `ctest --test-dir build-test -L ref --output-on-failure` |
| `slow` | nur `engine_stability`; läuft ausschließlich im Slow-Build von `scripts/ci.sh` (Schritt 4), NIE in `make test`/`ctest -L core` | `ctest --test-dir build-ci-slow -R engine_stability` |

`ctest -L core` läuft immer; `ctest -L ref` ist nur mit Referenzquellen
(`PL_BUILD_AB_NULL_TEST=ON` und vorhandene SAF-/SPARTA-Vendorkopie) sinnvoll,
sonst melden sich beide Tests sichtbar als „Skipped“.

Das CI-Skript [`scripts/ci.sh`](scripts/ci.sh) (POSIX `sh`, keine
Netzwerkzugriffe, eigene Verzeichnisse `build-ci-*`) bündelt die Läufe:

```sh
scripts/ci.sh                 # Schritt 1-4 (core, voll, ASan/UBSan, TSan, engine_stability)
scripts/ci.sh --fast          # nur Schritt 1: build-core + ctest -L core
scripts/ci.sh --no-sanitizers # Schritt 1-2 und 4, ohne ASan/TSan
scripts/ci.sh --jobs 8        # parallele Build-Jobs
scripts/ci.sh --help          # Optionen im Detail
```

Schritt 1 baut `build-ci-core` (`PL_WITH_JUCE=OFF`), Schritt 2 `build-ci-test`
(`PL_WITH_JUCE=ON`, zusätzlich `ctest -L ref` falls Referenzquellen vorhanden),
Schritt 3 die core-only Sanitizer-Builds `build-ci-asan`/`build-ci-tsan`.
**Schritt 4** (`build-ci-slow`, `-DPL_ENABLE_ENGINE_STABILITY_TEST=ON`, ohne
JUCE) baut **nur** `pl_engine_stability_test` und ruft `ctest -R engine_stability`
— der einmalige, langsame Langlauf (T1–T7). Er läuft ausschließlich hier am
Ende, nie in `make test`/`ctest -L core` (Label `slow`). Die dokumentierte
T2-Einschränkung (14–16 kHz, 1,2554 dB) wird als akzeptiert gewertet; jede
andere Abweichung lässt den Schritt scheitern. Jeder Schritt wird mit Banner und
Dauer gemeldet; bei Exitcode ≠ 0 nennt das Skript den Schritt und endet mit
Exitcode 1.

### Sanitizer-Läufe

Die eigenen C-DSP- und Test-Targets lassen sich mit ASan/UBSan bzw. TSan bauen:

```sh
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DPL_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan --target pl_lifecycle_test pl_poly_test pl_midi_test \
  pl_midi_in_test pl_detection_test pl_latency_test --parallel

cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DPL_BUILD_TESTS=ON \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"
cmake --build build-tsan --target pl_lifecycle_test pl_poly_test \
  pl_midi_test pl_midi_in_test --parallel
```

Ergebnisse der P7-Läufe: siehe [`docs/STATUS.md`](docs/STATUS.md).

WP-02 (RT-Alloc-Guard/Lastprofil): `-DPL_RT_CHECK=OFF` baut `rt_guard` und
`load_profile` **ohne** Allokations-Trap (für Sanitizer-Läufe mit eigener
Instrumentierung); Default ist `ON` (GNU ld `--wrap` auf Linux/ELF).
`load_profile` berichtet Blockzeiten (Mittel/p99/Max, Deadline-
Überschreitungen) für Blockgrößen 1/64/512/1024, Konfigurationswechsel,
Noten-/Bend-Sturm und Überlast/NaN – Zeitwerte sind reiner Report.

## Host-Kompatibilität

### pluginval

`pluginval` ist in der Entwicklungs-Umgebung **nicht installiert** (keine
Installation vorgenommen). Der Nutzer kann Level 10 selbst ausführen:

```sh
pluginval --strictness-level 10 --validate \
  pitchlab/build/pitchlab_artefacts/Release/VST3/PitchLab.vst3

pluginval --strictness-level 10 --validate \
  pitchlab/build/pitchlab_artefacts/Release/LV2/PitchLab.lv2
```

Headless/CI: zusätzlich `--skip-gui-tests`. Details:
[`docs/RELEASE.md`](docs/RELEASE.md) §4.

### Carla-Routing (VST3 und LV2)

Der Smoke-Test in P7 bestätigt: beide Formate **laden** in `carla-single`
(headless, ohne laufende JACK-Session). VST3: Editor 460×560. LV2: X11-UI
instanziiert, **Latenz 4224 Samples** gemeldet.

```sh
# VST3
carla-single vst3 path/to/PitchLab.vst3
# LV2 (URI)
LV2_PATH="$PWD/path/to/Release/LV2" carla-single lv2 "https://zoo.org/plugins/pitchlab"
```

Für den vollständigen Audio-/MIDI-Test mit laufender JACK-/PipeWire-Session
(z. B. Carla-GUI):

1. `PitchLab` als VST3/LV2 ins Rack laden.
2. **Audio:** Quelle → `Audio In`; `Audio Out` → Systemausgang.
3. **MIDI-Out:** im **Patchbay** den **MIDI-Out-Port** von PitchLab **manuell**
   mit dem **MIDI-In** des Ziel-Synth-Instruments verbinden (kein Auto-Connect).
4. **Erwartung:** `FREE` verschiebt die Tonhöhe; `MIDI_MONO`/`MIDI_POLY`
   reagieren auf gespielte Noten; der Ziel-Synth spielt die erkannte
   Eingangstonhöhe synchron zum Audio (Latenzausgleich). `Bend Range` an das
   Zielinstrument anpassen.
5. Der LV2-Manifest deklariert Audio-I/O, MIDI-In/Out-Atomports und
   `lv2:latency` (Tabelle in [`docs/STATUS.md`](docs/STATUS.md)).

## Umzug in ein eigenes Repo

Das Plugin ist als autarker Ordner angelegt (eigene `CMakeLists.txt`, eigenes
`LICENSE`, **kein** `add_subdirectory` im SPARTA-Root). Der Umzug ist
**vorbereitet, aber nicht ausgeführt**:

- Skript: [`scripts/split_to_own_repo.sh`](scripts/split_to_own_repo.sh)
  (ausführbar, mit erklärendem Header). Es führt `git subtree split --prefix=pitchlab
  -b pitchlab-standalone` aus, legt das Remote an, pusht und beschreibt die
  Nacharbeiten. **Nicht selbst ausführen** im Rahmen der QA.
- Bereits erledigt (vor dem Split):
  - **JUCE als Git-Submodul** unter `third_party/JUCE`, gepinnt auf `8.0.12`;
    `JUCE_PATH`-Default in [`CMakeLists.txt`](CMakeLists.txt:25) zeigt dorthin.
  - **SAF als Git-Submodul** unter `third_party/Spatial_Audio_Framework` (nur
    Test-Referenz für den A/B-Null-Test).
  - **SPARTA-Referenz-DSP** als byte-gleiche Vendorkopie unter
    `third_party/sparta_pitch_shifter/`.
- Verbleibende manuelle Schritte (Kurzfassung):
  1. `git subtree split --prefix=pitchlab -b pitchlab-standalone`
  2. Neues Remote anlegen und `git push <remote> pitchlab-standalone:main`
  3. `.gitmodules` prüfen/ergänzen; Submodule per
     `git submodule update --init --recursive` holen.

### Endgültiger Projektname

Der Endname ist **noch offen** (Platzhalter `PitchLab`). Er wird **an genau
einer Stelle** geändert: `PL_PLUGIN_NAME` in
[`CMakeLists.txt`](CMakeLists.txt:20). Der Name berührt folgende Stellen:

| Stelle | Ort | Anmerkung |
|---|---|---|
| Produktname | `PRODUCT_NAME` / `PLUGIN_NAME` (aus `PL_PLUGIN_NAME`) | Artefaktnamen, Fenstertitel (`JucePlugin_Name`) |
| Bundle-ID | `BUNDLE_ID org.zoo.pitchlab` | separat in [`CMakeLists.txt`](CMakeLists.txt:96) |
| Plugin-Code (4 Zeichen) | `PLUGIN_CODE PitL` | separat, [`CMakeLists.txt`](CMakeLists.txt:105) |
| Hersteller-Code | `PLUGIN_MANUFACTURER_CODE Plab` | separat, [`CMakeLists.txt`](CMakeLists.txt:104) |
| LV2-URI | `LV2URI` | separat, [`CMakeLists.txt`](CMakeLists.txt:109) |
| Fenstertitel | `JucePlugin_Name` | folgt automatisch aus dem Produktnamen |
| README | diese Datei | Titel, Beispiele |
| CMake-Projektname | `project(pitchlab ...)` | optional |

> Hinweis: Für einen sauberen Carla-Cache nach Umbenennung `PLUGIN_CODE` und
> `LV2URI` ändern (eindeutige IDs), damit Carla das Plugin neu scannt.

## Lizenz

**AGPLv3** (vollständiger Text in [`LICENSE`](LICENSE)). Begründung: JUCE
8.0.12 ist ausschließlich unter AGPLv3 oder kommerziell lizenziert (siehe
`../SDKs/JUCE/LICENSE.md`). Die übrigen Komponenten (SPARTA GPLv3 (Repo),
DSP-Engine/Codec ISC, SAF ISC, KissFFT BSD-3, Bernsee-Vorlage WOL, md_malloc
MIT) sind mit AGPLv3 kompatibel. Details und Datei-Inventur:
[`THIRD_PARTY.md`](THIRD_PARTY.md).

Da JUCE unter AGPLv3 steht, muss bei Weitergabe von Binaries der vollständige
Corresponding Source verfügbar gemacht werden. Die Version wird in der
UI-Versionszeile (`Ver <JucePlugin_VersionString>`) angezeigt.
