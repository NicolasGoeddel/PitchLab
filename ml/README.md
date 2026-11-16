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
uv run pitchlab-train --rate all --epochs 1500 --verbose
```

Alle Optionen: `uv run pitchlab-train --help`.

Je Rate entsteht ein eigenes Modell unter `<repo>/build-dg/models`:

| Datei | Inhalt |
| --- | --- |
| `formant_model_<rate>.json` | Schichten (`dense` mit `weights`/`bias`, `tanh`), `input_mean/std`, `center_mean/std`, Feature-Reihenfolge, Skip-Verbindung |
| `formant_model_<rate>.meta.json` | Epochen, bestes Validierungsmaß, Nullinie, dB-Hüllenfehler, Parameterzahl, Lernhistorie |

Architektur: 13 Eingänge (12 normierte Quell-Koeffizienten + `log2(f0_ziel/f0_quelle)`),
drei versteckte Schichten à 32 Neuronen mit `tanh`, lineare Ausgabe von 12 Werten.
Das Netz sagt die **Differenz** voraus (`z_ziel = z_quelle + netz(x)`), „nichts ändern"
ist damit der natürliche Startpunkt. Die Schichtgewichte stehen als `[eingang][ausgang]`
im JSON (RTNeural-Konvention), damit ein späterer Tausch möglich bleibt.

Gemessen wird neben MSE ein Nullinien-Referenzwert (Netz = 0) und der mittlere
Betragsfehler der Spektralhüllkurve in dB, damit die Zahl hörbar einordenbar ist.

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
   keine Information. Gepaart wird frei: unteres gegen oberes F0-Fünftel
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
5. Unteres/oberes F0-Fünftel je Datei bilden, beide Listen unabhängig mischen,
   rangweise paaren, Mindest-Tonhöhenabstand prüfen (Default 0 = keine
   Bedingung), Paarzahl je Datei deckeln.
6. Sänger mischen, Validierungsanteil abtrennen.
7. Koeffizienten-Statistik ausschließlich aus dem Trainingsanteil derselben Rate.

Gleicher `--seed` und gleiche Eingabe ergeben bitgleich denselben Index; die
Prüfsumme steht als `index_sha256` im `stats_<rate>.json`.
