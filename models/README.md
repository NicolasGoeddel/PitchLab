# Modelle (Formant & Beatbox)

Dieses Verzeichnis ist die versionierte Quelle aller einkompilierten Netze.

## Neues Modell hinzufuegen

1. Trainiertes `.json` nach `models/formant/` bzw. `models/beatbox/` legen.
   Der Anzeigename kommt aus dem Dateinamen: `_` wird zu einem Leerzeichen
   (`Nicolas_Voice.json` -> `Nicolas Voice`). `Default` steht in der Dropdown-
   Liste zuerst, danach alphabetisch.
2. Exportieren:

   ```sh
   cd ml
   uv run pitchlab-export-weights     # models/formant/*.json -> src/dsp/pl_formant_weights.h
   uv run pitchlab-export-beatbox     # models/beatbox/*.json -> src/dsp/pl_beatbox_weights.h
   ```

3. Neu bauen (Gewichte nur mit NN):

   ```sh
   make buildnn
   ```

Danach erscheint das Modell automatisch in den Dropdowns `Formant Model`
bzw. `Beatbox Bypass`. Ein Modellwechsel zur Laufzeit tauscht nur einen
`const`-Zeiger (klickfrei, 0 Extra-CPU/RAM). Gespeicherte DAW-Projekte bleiben
zwischen `NN=0`- und `NN=1`-Builds portabel; ein nicht einkompiliertes Modell
faellt im `NN=0`-Build still auf `Nativ` zurueck.

## Dateien

- `models/formant/Default.json` - Basis-Formant-MLP (48 kHz, 65->64->128->64->64).
- `models/beatbox/Nicolas.json` - Beatbox-/Gesangs-GRU (48 kHz, FFT 1024).
