# pitchlab_ml — Datenvorbereitung für WP-75 (Neuronales Formant-Mapping)

Dieses Paket ist **rein vorbereitend**. Es liest die Merkmals-CSVs des
C-Extraktors, filtert unbrauchbare Frames, gruppiert sie je Aufnahme und legt
einen Paar-Index an, mit dem später das Formant-Mapping trainiert werden kann.
Kein Training, kein Modell, kein Export.

## Aufruf

```sh
cd ml
uv sync                       # einmalig; holt numpy, pandas, pyarrow, torch
uv run pitchlab-prepare       # alle Raten (44100, 48000, 96000)

# nur eine Rate, ausführlicher Fortschritt
uv run pitchlab-prepare --rate 48000 --verbose

# Schnelltest mit den ersten 200 Dateien, ohne etwas zu schreiben
uv run pitchlab-prepare --limit 200 --dry-run --verbose
```

Alle Optionen: `uv run pitchlab-prepare --help`.

## 1-Befehl-Training (Paket H)

```sh
cd ml

# Formant-MLP direkt aus einem WAV-Ordner (Extraktor -> prepare -> GPU-train -> Export)
uv run pitchlab-train-formant-dir --wav-dir /pfad/zu/vocals --name Nicolas
uv run pitchlab-train-formant-dir --wav-dir ... --name Nicolas \\
    --epochs 150 --batch-size 4096 --log-file ../tmp/formant.log

# Beatbox-Trenner aus zwei Ordnern (H = harmonisch, P = perkussiv)
uv run pitchlab-train-beatbox --voiced-dir /pfad/harm --unvoiced-dir /pfad/perc --name MeinBeatbox
uv run pitchlab-train-beatbox --voiced-dir ... --unvoiced-dir ... --name MeinBeatbox \\
    --log-file ../tmp/bb.log

# Nur exportieren (nach manuellem Kopieren in models/formant bzw. models/beatbox)
uv run pitchlab-export-weights
uv run pitchlab-export-beatbox
```

`--log-file` ist optional; ohne Pfad geht alles nach stdout. Mit Pfad werden
Zeilen sofort in Datei **und** stdout geschrieben (`tail -F` möglich).
`--no-export` überschreibt keine committeten Modelle (für Smoke-Tests).

Die Standardpfade liegen **im Repo-Baum**:

- Eingabe: `<repo>/build-dg/datasets` (mit `dataset_<rate>.csv`,
  `list_<rate>.txt`)
- Ausgabe: `<repo>/build-dg/pairs`

`build-dg/` ist unversioniert; es werden keine erzeugten Daten committet.

## Was entsteht (je Rate)

| Datei | Inhalt |
| --- | --- |
| `frames_<rate>.npz` | `k` (N×12, float32), `f0`, `t` (Sekunden), `conf`, `rms`, `path_id` |
| `pairs_<rate>.npz` | `src`, `tgt` (Frame-Indizes), `split` (0 = Training, 1 = Validierung) |
| `paths_<rate>.json` | `path_id` → `{pfad, sänger, technik, stil}` |
| `stats_<rate>.json` | alle Zähler, Verwurfsgründe, F0-Bereich, Koeffizienten-Mittel/Streuung, Laufzeit, Prüfsumme |

## Training

Das Trainingsskript liegt **im Paket** ([`ml/src/pitchlab_ml/train.py`](src/pitchlab_ml/train.py)),
nicht unter `tools/`: es braucht die Abhängigkeiten des uv-Workspaces (torch,
numpy). `tools/` enthält die C- und Bash-Werkzeuge ohne Python-Umgebung.

```sh
cd ml
uv run pitchlab-train --rate 48000
uv run pitchlab-train --rate 48000 --batch-size 32768 --epochs 120
uv run pitchlab-train --rate all --epochs 1500 --verbose
```

Alle Optionen: `uv run pitchlab-train --help`.

Je Rate entsteht ein eigenes Modell unter `<repo>/build-dg/models`:

| Datei | Inhalt |
| --- | --- |
| `formant_model_<rate>.json` | Schichten (`dense` mit `weights`/`bias`, `tanh`), `input_mean/std`, `center_mean/std`, Feature-Reihenfolge, Skip-Verbindung |
| `formant_model_<rate>.meta.json` | Epochen, bestes Validierungsmaß, Nullinie, dB-Hüllenfehler, Parameterzahl, Lernhistorie |

Architektur: **65 Eingänge** (64 normierte Quell-Koeffizienten +
`log2(f0_ziel/f0_quelle)`), versteckte Schichten **64 → 128 → 64** mit `tanh`
(`--hidden-sizes 64,128,64`), lineare Ausgabe von **64** Werten (24.960
Parameter). Das Netz sagt die **Differenz** voraus
(`z_ziel = z_quelle + netz(x)`), „nichts ändern" ist damit der natürliche
Startpunkt. Die Schichtgewichte stehen als `[eingang][ausgang]` im JSON
(RTNeural-Konvention), damit ein späterer Tausch möglich bleibt.

Seit WP-75 rechnet das Netz auf dem vollen 64er-Vektor, weil der Kern ohne
Lag-Window scharfe Formanten über alle Ordnungen liefert. Zwei Hinweise zur
Laufzeit: Die Ziel-Hülle entsteht **im Batch auf der GPU** (vorher in numpy:
113 s CPU-Block), und die Levinson-Rekursion läuft schrittweise über die
Batch-Achse (vorher ein `(B, 64, 65, 65)`-Tensor mit 4,4 GB). Zusammen erlaubt
das große Batches; gemessen: Batch 32768 → 5,2 s je Epoche und im Lauf
90 % mittlere GPU-Auslastung (Spitze 100 %). Kleine Batches (1024) sind etwa
zwanzigmal langsamer.

Trainingsziel ist **ausschließlich der dB-Fehler der Spektralhüllkurve**
(Levinson-Durbin in torch, also differenzierbar). Referenz ist der Hüllenfehler
der Nullinie (Quelle unverändert); die Meta-Datei weist ihn samt Zerlegung in
Pegel (Offset) und Form aus.

### v3 — Kontinuums-Paarung und Hüllen-Loss

Der MSE auf den Koeffizienten und die `--k1-penalty` sind entfallen: der
Koeffizienten-Raum ist nicht der Klang, und eine Energie-Strafe zwingt bei
höheren Tönen den falschen Pegel (die Ziel-Hülle ist im Mittel 2,3 dB lauter als
die Quelle). Stattdessen:

- **Paarung über das ganze Kontinuum:** Quelle und Ziel sind zwei unabhängige
  Zufallspermutationen *aller* Frames einer Datei (keine Fünftel-Bänder). Damit
  kommen kleine, mittlere und große Sprünge gleichmäßig vor; die Zahl der Paare
  steigt auf etwa einen Paar je Frame.
- **Verlust = mittlerer Betragsfehler der dB-Hülle** auf 40 log-verteilten
  Frequenzen (100 Hz … 0,45·Abtastrate). Pegel und Form werden gemeinsam
  gelernt, keine Energiestrafe.
- **Kapazität:** 3×64 Neuronen (vorher 3×32), `--weight-decay 1e-4` bleibt.
- Identity-Paare (`--identity-fraction 0.2`) bleiben: sie lehren „bei
  Gleichstand bleibt die Hülle stehen".
- **Checkpoints:** das jeweils beste Modell wird bei jeder Verbesserung sofort
  als `formant_model_<rate>.json` geschrieben (Meta mit `"status":
  "checkpoint"`). Ein Abbruch kostet höchstens die Zeit seit dem letzten
  Bestwert; nach regulärem Ende steht `"status": "final"` mit allen Metriken.
- **Tempo:** bei dieser Paarzahl (Millionen) lohnt ein großer
  `--batch-size` (z. B. 4096). Mit 256 wartet die GPU an tausenden
  Mini-Schritten; 4096 bringt im 48-kHz-Lauf 5,4 s statt 78 s je Epoche.
  Der Default bleibt 256.

### C11-Inferenz im DSP-Kern (Build-Flag)

Das 48-kHz-Modell läuft ohne Fremdbibliothek im Kern:

```sh
cd ml
uv run pitchlab-export-weights      # schreibt src/dsp/pl_formant_weights.h

cd ..
cmake -S . -B build-nn -DPL_ENABLE_FORMANT_NN=ON
cmake --build build-nn --parallel
```

`PL_ENABLE_FORMANT_NN` ist **Default AUS**: Dann wird `pl_formant_nn.c` gar
nicht gebaut und der Koeffizientenpfad ist bit-identisch zum Bestand
(offline_render/instance_render-Golden bleiben unverändert). A/B-Vergleich =
zwei Builds.

Zur Laufzeit (`src/dsp/pl_formant_nn.c`, reines C11, allokationsfrei):

- Eingang 13 Merkmale: `k1..k12` der Ordnung-64-Analyse, normiert mit
  `center_mean/std` aus dem Modell, plus `log2(factor)`.
- 13 → 3×64 tanh → 12, lineare Ausgabe; Ziel = Quelle + Ausgabe (Skip).
- Nur `k1..k12` werden ersetzt, `k13..k64` und Ordnung 64 bleiben.
- Ausgabe wird auf ±0,999 geklemmt (Stabilität) und mit 20 ms geglättet;
  beide Garantien zusammen halten den IIR-Filter stabil.
- Inferenz einmal je Koeffizienten-Update (alle 128 Samples) bzw. je Block im
  geteilten Analysepfad; `l->factor` ist der Faktor der jeweiligen Stimme.
- Test: `formant_nn` (Clamp, Determinismus, Glättung, Allokationsfreiheit);
  bei `PL_ENABLE_FORMANT_NN=OFF` erscheint er als sichtbarer SKIP.

### v2 — Identity-Paare, Energie-Term, Regularisierung

Der erste Lauf (v1) senkte den normierten MSE, machte die Hüllkurve aber
schlechter als „nichts tun"; das Modell lernte nie, bei Pitch-Gleichstand die
Quelle stehen zu lassen, weil der Trainingssatz keine kleinen Intervalle
enthielt. Seit v2 gilt:

- **Keine Tonhöhen-Filter mehr:** `--min-span-semitones` und
  `--min-interval-semitones` stehen auf `0` (jede Distanz kommt in den Pool).
- **Identity-Paare:** `--identity-fraction 0.2` hängt künstliche Paare an
  (Quell-Frame gegen sich selbst, Pitchfaktor 0, Delta 0). Sie lehren „bei
  Gleichstand nichts ändern" und werden nur im Training verwendet.
- **Energie-Term:** `--k1-penalty 10.0` (vorher 0,1) hält den ersten
  Koeffizienten (Gesamtenergie) bei der Quelle.
- **Regularisierung:** `--weight-decay 1e-4` und `--lr 3e-4` (vorher 1e-3)
  gegen das Auswendiglernen der Trainingssänger.

## Drei festgelegte Grundsätze

1. **Abtastraten werden nie gemischt.** Die Koeffizienten unterscheiden sich
   zwischen 44,1/48/96 kHz deutlich stärker als die natürliche Bewegung von
   Frame zu Frame. Jede Rate bekommt eigene Dateien und eigene Normalisierung.
2. **Split nach Sänger, nicht nach Datei.** Sonst landen Aufnahmen desselben
   Sängers in Training und Validierung und die Validierung wird zu optimistisch.
3. **Kein Zeitfenster-Zwang bei der Paarung.** Innerhalb einer Aufnahme ist der
   Vokal konstant; der zeitliche Abstand zwischen Quell- und Ziel-Frame trägt
   keine Information. Gepaart wird frei über das ganze Tonhöhen-Kontinuum
   derselben Datei.

## Verarbeitung in Kurzform

1. Dateiliste einlesen; Dateien im Zweig `excerpts` (kein konstanter Vokal)
   komplett ausschließen; Dubletten gleichen Dateinamens bis auf den
   alphabetisch ersten Pfad verwerfen (mit Meldung).
2. Frames filtern: `status != ok`, `f0` außerhalb 60…1100 Hz, unvollständige
   Koeffizienten.
3. Zeitachse ist `pos / sr` in Sekunden — der Frame-Zähler ist wegen
   unterschiedlicher Analysesprünge kein brauchbarer Zeitanker.
4. Dateien mit zu kleiner Tonhöhenspanne ausschließen (Default 0 = keine
   Bedingung; der Schwellenwert bleibt als Option verfügbar).
5. Quelle und Ziel je Datei unabhängig über alle Frames permutieren und
   rangweise paaren (voller Tonhöhenbereich); Mindest-Tonhöhenabstand prüfen
   (Default 0 = keine Bedingung), Paarzahl je Datei deckeln.
6. Sänger mischen, Validierungsanteil abtrennen.
7. Koeffizienten-Statistik ausschließlich aus dem Trainingsanteil derselben Rate.

Gleicher `--seed` und gleiche Eingabe ergeben bitgleich denselben Index; die
Prüfsumme steht als `index_sha256` im `stats_<rate>.json`.
