# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-13 · **Branch:** `main` (reines DPF + C11, `make test` 107/107 grün, `make test-dpf` 3/3 grün) · **Version:** `0.12.0`

Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und Merge eines Features nach `main` fliegt Erledigtes hier raus — die vollständige Historie steht in [`docs/STATUS.md`](docs/STATUS.md) und [`ROADMAP.md`](ROADMAP.md).

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, pflegt Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `build-dg/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Skripte/Messprogramme nur nach `tmp/`.
- **Aktueller Vertrag:** **82 Host-Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt`, `ui_param_coverage.py` 82/82 auf DPF-UI).

---

## 2. Offene Backlog-Kandidaten

**Nächster vereinbarter Schritt:** Punkt 1 in einem neuen Chat. Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6).

1. **Formant-Attack-Sweep bei harten tiefen Einsätzen beheben (`⬜`, Aufwand S–M, nächster Schritt):**
   - *Symptom:* Im Chor (z. B. `Scale C Major`, `Custom Choir` bis Sopran/`+5th`, `Humanize Off`, `Glide 0 ms`, `Formant Preserve`, unabhängig vom Formant-Modell) entsteht bei druckvollen tiefen „Ahh“-Attacks (`A2`, leicht knarrend) ein künstlicher Filtersweep von oben nach unten; `Beatbox Bypass` mildert ihn spürbar.
   - *Drei belegte Ursachen in `src/dsp/pl_lpc.c`:* (a) Pausen-Mikrofonrauschen (`> 1e-10`) überschreibt `kCur` laufend Richtung flach/hell, (b) `snapNextEst` nach tiefer Stille wird in `lpc_smooth_reflection()` verworfen und mit `36–50 ms` Zeitkonstante (~100–150 ms Einschwingzeit) geglättet, (c) das `2048`-Sample-Hamming-Fenster (`42,7 ms`) hinkt mit seinem Schwerpunkt `~21,3 ms` hinterher — die erste hochgepitchte Glottis-Welle trifft auf ein noch „offenes“ Vor-Attack-Filter.
   - *Ansatz (erst messen, kein pauschaler Tiefpass wegen Konsonanten „S/T/F“):* LPC-Update-Noise-Gate/Freeze in Pausen, echter `snapNextEst` nach Stille + Prüfung Fenster-Zeitversatz (`~21 ms` aus bestehender Motor-Latenz `delay`, `0 ms` Zusatzlatenz).
2. **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L, noch nicht in `ROADMAP.md`):**
   - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt schaltbar machen: `Input 1` (z. B. E-Gitarre/Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern (`Formant Depth` regelt die Intensität; Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen beachten).
3. **Audio-Freeze / Spielbarer Vocal-Synth (`⬜`, Aufwand L):** Vokal/Ton einfrieren und unabhängig vom Live-Input per MIDI (inkl. Polyphonie) spielen. *Vorab klären:* Trigger-Workflow (UI-Toggle, Sustain-Pedal/CC64) und Dry-Signal-Verhalten.
4. **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):** Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
5. **Piano-Roll Vertikal-Zoom / diskrete Oktav-Stufen (`⬜`, Aufwand S):** Zoom-Steuerung im `Pitch & Piano`-Tab (`DpfVizStage`), damit Gesang und Pfeifen bis C8 gut lesbar sind.
6. **UI-Vereinfachung / „Perform vs. Lab“-Ansicht (`⬜`, Aufwand M):** Schlanke Perform-Ansicht (~10–15 Hauptregler) neben der vollen 82-Parameter-Labor-Ansicht (ggf. nach externem Feedback).
7. **NN-Neutraining auf Cepstrum-LPC-Features (`⬜`, Perspektive zu `WP-75`):** Einheitliche Cepstrum-LPC-Features (`k1..k64`) könnten WSOLA/PSOLA (`Cepstrum LPC`) und Phase Vocoder (via `|1/A(ω)|`) aus einem gemeinsamen Modellformat bedienen.
8. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`), `WP-84` Sidechain-Anchored MIDI Chords (`⬜`), `WP-87` MPE-Unterstützung (`⬜`)
   - `WP-74` Smart Auto-Engine Routing (`⬜`, Grundsatzentscheidung zum Latenzausgleich nötig)
   - `WP-75` Neural Formant Mapping (`🚧`), `WP-76` Neural Transient Trigger (`⬜`), `WP-80` Cleanup & Namenskonventionen (`⬜`)
9. **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (`⬜`):** DPF-OpenGL ohne Linux-`<GL/gl.h>`, Windows/macOS-Builds und automatisierte Releases.
10. **Formant-Test-Metrik (`P2 −12 HT`) härten (`⬜`):** Median-/Stabilitätskriterium statt Einzelwert (siehe `ROADMAP.md` § 6).

---

## 3. Bewusste Trade-offs, verworfene Spuren & offene Praxis-Checks

- **Noch im DAW-Praxistest zu prüfen:** `Input 2 (Sidechain)`-Detection-Sub-Tab (`WP-97`, bislang nur Unit-Tests `PD4`/`PD6`) sowie der verzögerte UI-Fenstergrößen-Restore (`a2a9dd6`).
- **Bewusste Konstanten / Trade-offs (nicht „blind“ umstellen):**
  - `pl_chord_detect.c`: Debounce (`28 ms` Settle / `45 ms` Max-Wait / `40 ms` Release-Hold) bewusst auf Spiel-Ruhe und Staccato-Brücken optimiert.
  - `pl_poly_engine.c`: `detF0`-Sofort-Snap-Schwelle `0,5 ct` mit unbedingtem `prevDetF0`-Update (feinere Schwellen lösten auf gehaltenen Tönen periodische Motor-Resets aus).
  - `pl_voice_pool.c`: Allpass-Dekorrelation (`0.22..0.88`) für bit-identische `MIDI Poly`-Referenzen unverändert.
  - `pl_pitch_detect.c`: `Bass`-Quick-Preset nutzt `-36 dBFS` `Level Gate` (Kompromiss zwischen Ausklang und Pickup-Brummen; bei sehr unruhigen Pickups `-30 dBFS`, bei langem Ausklang `-45..-54 dBFS`).
- **Bereits vermessene und verworfene Ideen (nicht wiederholen):**
  - *Biquad-Allpass-Phasendispersion für WSOLA-Weichheit:* im Chor unhörbar (stattdessen `Cepstrum LPC` umgesetzt).
  - *`BACF` (Cycfi-Q 1-Bit) als Pitch-Detektor:* Oktavierung vs. Voiced-Einbruch auf 47–54 % (stattdessen `YIN Fast` & `MPM`).
  - *`I1` (Stimmlos-Lücken `> 32 ms` brücken) & `J` (1-Frame-Attack-Bestätigung):* brachen `BT2`-Legato bzw. bremsten Onsets ohne Gewinn.
- **Optionale, zurückgestellte Code-Lesbarkeit (keine Dringlichkeit):** Zerlegung von `pl_lpc_synthesize`, Zusammenführung Scale/Chord-Harmony-Block und Zerlegung von `pl_instance_process` (aus `WP-105`).

---

## 4. Bekannte Dokumentations- & Test-Altlasten

- **`README.md` stellenweise veraltet:** Nennt teilweise noch einen älteren Stand (z. B. Detektion bis `1200 Hz`, P0–P8) und sollte bei Gelegenheit aktualisiert werden.
- **Optionaler Dataset-Extraktor (`-DPL_BUILD_DATASET_GEN=ON`):** `dataset_gen_extract` schlägt gegen die alte `tests/baseline/dataset_golden.csv` an (`k1 = 0,848215` vs. `0,83979`, vorbestehend vor WP-104; bei künftigem NN-Neutraining mitaktualisieren).
- **`engine_stability` (`scripts/ci.sh`, Label `slow`):** Die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Unter ASan/UBSan (`-O1`) schlagen vorbestehende Debug/`-O1`-Golden-Hash-Tests an; TSan (`PL_RACE_STRESS=1`) zeigt vorbestehende Befunde im Umfeld von `param_race`.
