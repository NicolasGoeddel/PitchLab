# PitchLab — Release-Vorbereitung (P8)

**Datum:** 2026-11-04
**Aktuelle Version:** **0.12.0** (Release Candidate)
**Zielversion:** 1.0.0 — **erst nach vollständiger Abnahme** (siehe Checkliste)
**Referenz:** [`../docs/standalone_pitch_plugin_spec.md`](../../docs/standalone_pitch_plugin_spec.md) (Phase 7)

> **Wichtig:** Diese Version ist **bewusst 0.12.0, nicht 1.0.0**. Über 1.0.0
> entscheidet der Hörtest des Nutzers sowie das Bestehen der unten stehenden
> Abnahmekriterien. Die Versionsnummer wird an genau einer Stelle gepflegt
> (`project(... VERSION ...)` in [`CMakeLists.txt`](../CMakeLists.txt:8)); sie
> erscheint automatisch in `moduleinfo.json`, im LV2-`doap:revision`, in
> `JucePlugin_VersionString` und damit in der UI-Versionszeile.

## Änderungen 0.12.0

Minor-Bump (0.11.0 → 0.12.0): Einführung des neuen Quellmodus **`REFERENCE`**
(UI „Input 2"). Die Pitch-Shift-Algorithmik
([`sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c),
[`pitch_shifter_codec.c`](../src/dsp/pitch_shifter_codec.c)) bleibt
**unangetastet**; der A/B-Null-Test bleibt bit-identisch und die **Audiolatenz
ist unverändert** (Default 4224 Samples).

1. **Neuer Quellmodus `Input 2` (`REFERENCE`).** Die Tonhöhe von `input_2`
   (z. B. Bass) bestimmt den Faktor für `input_1` (z. B. Mikrofon/Gesang):
   `Faktor = f0(input_2) / f0(input_1)`. Es ist **keine MIDI-Note nötig**, und
   der Ausgang bleibt **hörbar** (kein Gate). Geht eine vorhandene Referenz
   verloren, **hält** das Plugin den letzten gültigen Faktor (kein Sprung auf
   1.0). Anliegende **MIDI-Noten werden in diesem Modus ignoriert**.
2. **State-Migration.** Alte States mit `Follow Reference` laden künftig als
   `pitchSource = REFERENCE` (in jedem vorherigen `pitchSource`). Die
   `ReferenceSchema`-Migration bildet die alten Optionsnamen weiterhin ab
   (`ABSOLUTE → Snap to Note`, `RELATIVE_INPUT → Follow Input`,
   `FIXED_A4 → Fixed A4`).
3. **Referenzdetektor 25–1200 Hz** (Bassbereich inkl. **E1 = 41 Hz**) mit
   **Zweipfad-Logik** (kurzes Fenster N'=512 für Reaktion/Tonhöhen > 100 Hz,
   langes Fenster N'=1024 für tiefe/unklare Frames). Die Plausibilitätsgrenze
   wurde von 55 auf **25 Hz** gesenkt. Die **Audiolatenz bleibt unverändert**
   (paralleler Analysepfad, 0 zusätzliche Samples).
4. **UI:** vier Quellmodi (`FREE` / `Input 2` / `MIDI_MONO` / `MIDI_POLY`);
   `pitchReference` wird bei `FREE`/`Input 2` **deaktiviert** (ausgegraut).
   Neue Diagnosezeilen **`In 1:`** und **`Ref:`** zeigen die detektierten
   Tonhöhen von `input_1` bzw. `input_2`.
5. **Pitch-Wheel:** Die Prüfung ergab **keinen reproduzierbaren Fehler**. Die
   Nachbildung der Kette Resolver → `PL_Bend` → Offset → Engine liefert
   `MIDI_MONO` **439,9 Hz** (Tests) bzw. `MIDI_POLY` **440,0 Hz** (P1). Die
   Beobachtung „keine Wirkung" erklärt sich durch `FREE` (Bend absichtlich
   wirkungslos) bzw. fehlende gehaltene Note (Gate schließt). Keine
   Codeänderung nötig — als **geprüft** dokumentiert.
6. **Breaking-ish:** Die `pitchSource`-Indizes haben sich **verschoben** —
   `FREE` = 0, **`REFERENCE` = 1**, `MIDI_MONO` = 2, `MIDI_POLY` = 3 (vorher
   `MIDI_MONO`/`MIDI_POLY` = 1/2). `pitchReference` hat nur noch **drei** Werte
   (`Snap to Note` 0, `Follow Input` 1, `Fixed A4` 2); die Option
   `Follow Reference` ist entfallen (siehe State-Migration). Bestehende
   Presets/Automationen, die `pitchSource`-Indizes fest verdrahtet haben,
   müssen angepasst werden.

## Änderungen 0.11.0

Minor-Bump (0.10.2 → 0.11.0): Die Änderungen erweitern Funktionsumfang und
Bedienung (neue Parameter in der UI, erweiterter Frequenzbereich,
Pitch-Wheel-Unterstützung), ohne die Pitch-Shift-Algorithmik
([`sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c)) zu verändern. Der
A/B-Null-Test bleibt bit-identisch.

1. **Carrier-Level wirkt jetzt in allen Modi.** Der `carrierLevel`-Regler
   skaliert in `FREE`, `MIDI_MONO` und `MIDI_POLY` den Carrier. Vorher wurde er
   ausschließlich im Poly-Pfad ([`pl_poly_engine_process()`](../src/dsp/pl_poly_engine.c))
   angewandt; im Mono-/FREE-Pfad hatte er keine Wirkung. 0 dB bleibt
   bit-identisch; −60 dB = stumm (−inf); +12 dB ≈ 3.981.
2. **`MIDI_MONO`: Note-On setzt den Ziel-Faktor sofort (Snap)** statt zu
   gleiten — gleiches Verhalten wie `MIDI_POLY`. Der Snap läuft über die neue
   Codec-API `pitch_shifter_resetPitchShiftFactor()`
   ([`pitch_shifter_codec.c`](../src/dsp/pitch_shifter_codec.c)); Note-Off,
   Legato-Wechsel und Offset-Änderungen laufen weiter über `glideMs`.
3. **Pitch-Wheel aus MIDI-In wird angewandt.** Bend-Events (14 Bit) wirken in
   `MIDI_MONO` und `MIDI_POLY`;
   `offsetSemis = (bend14 − 8192)/8192 · bendRange`, geglättet mit **10 ms**
   (unabhängig von `glideMs`). In `FREE` wirkungslos; `bendRange = 0` = kein
   Effekt. Note + Offset werden beim Note-On gemeinsam gesnappt
   ([`pl_bend.c`](../src/midi/pl_bend.c)).
4. **Alle 19 Parameter sind jetzt im Editor gebunden.** Vorher fehlten `a4`,
   `fixedReferenceNote`, `confidenceGate`, `pitchThreshold`, `velocityFloor`,
   `velocityCeiling`. `fixedReferenceNote` ist eine **Noten-ComboBox**
   (`C-1 (0)` … `G9 (127)`, Anzeige z. B. `C3 (48)`, Default `A4 (69)`).
   U1 (`ui_param_coverage`) prüft registrierte Parameter gegen Editor-Bindungen.
5. **Detektion bis 25 Hz (Vocal Fry) über Zweipfad-Auswertung**, ohne
   Verschlechterung der Reaktionszeit. Der kurze Pfad (N'=512, ~43 ms) liefert
   weiterhin Reaktion und f0 > 100 Hz; der lange Pfad (N'=1024, ~85 ms) wird
   nur für tiefe/unklare Frames zusätzlich ausgewertet. **Dokumentierte
   Einschränkung:** bei sehr stark amplitudenmoduliertem Material (Pegel bricht
   nahezu auf null) kann die Erkennung aussetzen.

## Änderungen 0.10.2

Diese Version fasst die drei **Verhaltenskorrekturen** der letzten Runde
zusammen (Attack-Snap, Stummschaltung, Fixed-Referenznote). Sie ändert die
Pitch-Shift-Algorithmik ([`sparta_pitch_shift.c`](../src/dsp/sparta_pitch_shift.c),
[`pitch_shifter_codec.c`](../src/dsp/pitch_shifter_codec.c)) **nicht**; der
A/B-Null-Test bleibt bit-identisch.

1. **Snap to Note hält bei ungültiger f0 den letzten gültigen Faktor.** Kein
   Rückfall auf A4, kein Clamp-Artefakt beim Attack (der frühere
   `f_note / A4`-Clamp auf 0.25 entfällt). Der Attack-Übergang erfolgt **ohne
   Glättung** (erster gültiger Faktor wird sofort per Engine-Snap gesetzt);
   ein Sprung > ~11 Halbtöne wird erst nach **3 bestätigenden Frames**
   übernommen (Oktav-/Ausreißerschutz); der Detektor hat einen
   **Fast-Attack** (Median-/Oktav-Kontinuität und 25-ms-Glättung werden beim
   ersten voiced-Frame nach unvoiced umgangen).
2. **Stummschaltung ohne gehaltene Note** in `MIDI_MONO`/`MIDI_POLY`: ohne
   klingende Note ist der Ausgang stumm (klickfreier 10-ms-Fade); das
   **Sustain-Pedal (CC64)** wird berücksichtigt. `FREE` bleibt immer hörbar;
   reine Amplituden-Multiplikation, **Latenz unverändert**.
3. **Neuer Parameter `fixedReferenceNote`** (MIDI 0–127, Default `69` = A4,
   Anzeige z. B. `A4 (69)`). Formel im `Fixed A4`-Modus:
   `factor = (440/a4) · 2^((note+bend − fixedReferenceNote)/12)`. Mit Default
   69 identisch zum bisherigen Verhalten; `a4` bleibt für abweichende
   Stimmungen.

## Änderungen 0.10.1

Diese Version enthält drei **Verhaltenskorrekturen** gegenüber 0.10.0. Sie
betreffen ausschließlich Voice-/Mixer-/Pan-Layer (`pl_voice_pool`,
`pl_poly_engine`, `PluginProcessor`); die Pitch-Shift-Algorithmik
(`sparta_pitch_shift.c`, `pitch_shifter_codec.c`) bleibt unangetastet.

1. **Start-Snap statt Glide beim Stimmenstart.** Eine frische Note auf einer
   frei gewordenen Stimme steht **sofort** auf ihrer Ziel-Tonhöhe (Engine-Snap
   via `sparta_pitchShift_resetFactor()`); nur die 85-ms-Amplitudenblende
   blendet ein. Glide wirkt weiterhin bei Legato-Wechsel, Voice-Stealing,
   Referenz-/Detektions-Nachführung und `pitchSemitones`-Offset-Änderungen.
2. **`glideMs` jetzt 0–300 ms** (vorher ≥ 20 ms). `0` = aus (durchgehend
   sofortiger Sprung).
3. **Panning nach Tonhöhe.** Im `MIDI_POLY`-Modus verteilt `Spread` die
   Stimmen nach Tonhöhe: tiefster Ton links, höchster Ton rechts, linear in
   Halbtönen. Die Pan-Positionen werden mit **~100 ms** geglättet, damit ein
   hinzukommender/wegfallender Ton die übrigen Stimmen nicht verschiebt.
4. **Mono-Intern-Garantie.** Die Poly-Engine verarbeitet audio-seitig
   ausschließlich `input_1`; `input_2` ist **reines Steuersignal** und kann
   **nie** im Ausgang erscheinen. Ist nur `input_2` belegt (und `input_1`
   still), ist der Ausgang **still**. Bei `spread = 0` sind linke und rechte
   Ausgabe **bit-identisch**. Ein echtes Stereosignal auf `input_1`/`input_2`
   wird **nicht** als Stereopaar verarbeitet.

## Breaking-ish changes gegenüber 0.9.0

Diese Version ist funktional deutlich umfangreicher als 0.9.0 und in Details
**nicht abwärtskompatibel**. Für Nutzer mit bestehenden Projekten/Presets ist
Folgendes relevant:

1. **`pitch` → `pitchSemitones` mit anderer Skalierung.** Der frühere
   Faktor-basierte Parameter (0.25 … 4.0) heißt jetzt `pitchSemitones` und wird
   in **Halbtönen** (−24 … +24) geführt. Alte Automationskurven müssen neu
   gesetzt werden.
2. **`pitchReference` mit neuen Optionsnamen (inkl. State-Migration).** Die
   Optionen heißen jetzt `Snap to Note`, `Follow Input`, `Follow Reference` und
   `Fixed A4` (früher `ABSOLUTE`, `RELATIVE_INPUT`, `FIXED_A4`). Beim Laden
   alter States werden sie über den `ReferenceSchema`-Marker automatisch
   abgebildet (siehe [`docs/PARAMETERS.md`](PARAMETERS.md)).
3. **Neue Optionen/Parameter:** `Follow Reference` (zweiter Analysepfad über
   `input_2`), `maxVoices`, `voiceMix`, `carrierLevel`. Bestehende Presets
   laden mit sinnvollen Defaults.
4. **Latenzmeldung korrigiert (PDC).** Die gemeldete Latenz folgt jetzt der
   tatsächlichen Gruppenlaufzeit `FRAME + FFT` (Default 4224 statt der früher
   zu niedrig gemeldeten 3200 Samples). **Host-Projekte werden dadurch neu
   kompensiert** — beim ersten Laden in einem alten Projekt kann sich die
   Ausrichtung zeitlich verschieben.
5. **Poly-Re-Init:** `FFT Size`/`Oversampling` wirken jetzt auch im Modus
   `MIDI_POLY` (vollständiger Re-Init + Crossfade). Die Poly-Latenz folgt damit
   ebenfalls `FRAME + FFT`.

---

## 1. Release-Artefakte (Build 0.12.0, Produktion)

Build:
```sh
cd pitchlab
make            # Release (VST3, LV2, Standalone) -> build/pitchlab_artefacts/Release/

# aequivalent ohne Makefile:
cmake -S pitchlab -B pitchlab/build -DCMAKE_BUILD_TYPE=Release -DPL_BUILD_TESTS=OFF
cmake --build pitchlab/build --parallel
```

| Format | Pfad (relativ zu `pitchlab/build/pitchlab_artefacts/Release/`) | Größe (Byte) | SHA-256 |
|---|---|---:|---|
| VST3 | `VST3/PitchLab.vst3/Contents/x86_64-linux/PitchLab.so` | siehe `dist/SHA256SUMS` | siehe `dist/SHA256SUMS` |
| LV2 | `LV2/PitchLab.lv2/libPitchLab.so` | siehe `dist/SHA256SUMS` | siehe `dist/SHA256SUMS` |
| Standalone | `Standalone/PitchLab` | siehe `dist/SHA256SUMS` | siehe `dist/SHA256SUMS` |

Die Dateiliste mit Summen liegt zusätzlich als
[`../dist/SHA256SUMS`](../dist/SHA256SUMS). **Nur die Summenliste** ist im Git;
die Binaries selbst werden nicht eingecheckt (siehe `.gitignore`).

Vollständigeres Bundle (VST3): `VST3/PitchLab.vst3/` inkl.
`Contents/Resources/moduleinfo.json`; LV2-Bundle: `LV2/PitchLab.lv2/` inkl.
`manifest.ttl`, `dsp.ttl`, `ui.ttl`.

---

## 2. Abnahmekriterien für 1.0.0 (Checkliste)

Alle Punkte müssen erfüllt sein. Jeder Punkt ist mit dem konkreten Nachweis
verknüpft.

- [ ] **Alle Tests grün** (`ctest`), inklusive der **T2-Entscheidung** (§3).
      Aktuell: 8/9 PASS, `engine_stability` FAIL **ausschließlich** wegen T2.
- [ ] **pluginval Level 10 bestanden** (VST3 **und** LV2). Befehl siehe §4.
      Status jetzt: **nicht ausgeführt** (`pluginval` im System nicht
      installiert — keine Installation vorgenommen, siehe §4).
- [ ] **Carla-Smoke-Test bestanden** (§5): VST3 und LV2 laden, Editor öffnet,
      Latenz 4224 gemeldet (FRAME+FFT), MIDI-Out-Port vorhanden und patchbar.
- [ ] **Hörtest des Nutzers bestanden** (Subjektiv): Harmonisierung klingt
      musikalisch, keine störenden Artefakte, kein Clipping, Dry/Wet sinnvoll.
- [ ] **Lizenz-/Attributionsprüfung abgeschlossen** (§6): `THIRD_PARTY.md` deckt
      jede vendorte Datei ab, alle Lizenzen korrekt, `LICENSE` = vollständiger
      AGPLv3-Text, im README referenziert.
- [ ] **Keine offenen, blockierenden Bugs** aus der QA (P7).
- [ ] Version auf `1.0.0` erhöht **und** das Artefakt neu gebaut
      (Hashes in `dist/SHA256SUMS` aktualisiert).

---

## 3. Umgang mit dem T2-Befund (Entscheidung: akzeptierte Einschränkung)

**Befund (unverändert seit P1, durch den FFT-Wechsel in P2 bit-identisch
bestätigt):**

| Messgröße (T2, Langzeit-Spektral, 64 × 16384 gemittelt) | Wert | Schwelle | Status |
|---|---:|---:|---|
| RMS-Diff (1 min vs. 60 min) | 0.0014 dB | < 0.25 dB | PASS |
| Band 400–600 Hz | 0.2545 dB | < 1.0 dB | PASS |
| Band **14–16 kHz** | **1.2554 dB** | < 1.0 dB | **FAIL** |

**Diagnose (aus `engine_stability_test`, unverändert):**
- Kurzzeit (1 min vs. 2 min): 14–16 kHz = 0.0247 dB.
- Reiner 15-kHz-Sinus (1 min vs. 60 min): Band-Diff = **0.0000 dB**.

**Entscheidung:** Der T2-Befund wird als **akzeptierte Einschränkung**
dokumentiert. Begründung:

1. Die Abweichung tritt **ausschließlich** in der Langzeit-Mittelung eines
   **verrauschten** 14–16-kHz-Bands auf (der Test misst die Differenz zweier
   über 60 Minuten gemittelter, stochastisch belegter HF-Bins).
2. Ein deterministischer 15-kHz-Sinus zeigt **0.0000 dB** Drift — der Effekt
   ist also **kein** spektrales Verzerrungs-/Klangfehler des Vocoders, sondern
   Messrauschen der verrauschten HF-Bins über die extrem lange Mittelung.
3. Alle **hörbaren** Bänder liegen deutlich innerhalb der Schwelle
   (400–600 Hz: 0.2545 dB; RMS 0.0014 dB).
4. Der Wert ist **bit-identisch** zum SAF-Referenz-Backend (A/B-Null-Test,
   Differenz exakt 0) — es gibt also keine Regression gegenüber dem
   Ausgangsstand.

**Konsequenz:** Die T2-Schwelle wird **nicht** stillschweigend verändert. Für
1.0.0 gilt T2 als **bekannte, dokumentierte Einschränkung**. Der Test bleibt
mit der Original-Schwelle (1.0 dB) im `ctest`-Lauf erhalten und meldet FAIL —
das ist erwartet und **kein** Release-Blocker, solange diese Entscheidung in
`RELEASE.md` und `STATUS.md` explizit steht (was hiermit geschieht).

> Sollte der Nutzer im Hörtest ein hörbares HF-Rauschen empfinden, wird der
> Befund zu einer **offenen Aufgabe für 1.0.0** umqualifiziert (dann Analyse
> der HF-Bin-Kohärenz vor dem Tag). Bis dahin gilt: akzeptierte Einschränkung.

---

## 4. pluginval (Host-Validierung, Level 10)

`pluginval` ist in dieser Umgebung **nicht installiert** (in P1–P6 und erneut in
P7 verifiziert: `command -v pluginval` → nicht gefunden). Es wurde **keine**
Installation vorgenommen. Der Nutzer kann den Test selbst ausführen:

**VST3:**
```sh
pluginval --strictness-level 10 --validate \
  pitchlab/build/pitchlab_artefacts/Release/VST3/PitchLab.vst3
```

**LV2:**
```sh
pluginval --strictness-level 10 --validate \
  pitchlab/build/pitchlab_artefacts/Release/LV2/PitchLab.lv2
```

**Headless/CI-Variante** (ohne GUI-Tests):
```sh
pluginval --strictness-level 10 --skip-gui-tests --validate <pfad>
```

Erwartung: `PASS`. Bekannte, dokumentierte Besonderheit: `pluginval` prüft
MIDI-Out bei Effekt-Plugins je nach Version unterschiedlich streng; ein
Fehlschlag nur im MIDI-Out-Teil ist gegen die Carla-Ergebnisse (§5)
abzuwägen und zu dokumentieren.

---

## 5. Carla-Smoke-Test (ausgeführt, headless)

`carla-single` (`/usr/bin/carla-single`) ist vorhanden. Ein Start **ohne**
laufende JACK-Session war möglich (PipeWire läuft, aber keine JACK-Session
gebunden; Carla lädt den Plugin-Host mit Default-Engine). Ergebnisse:

**VST3:**
```sh
cd pitchlab
carla-single vst3 build/pitchlab_artefacts/Release/VST3/PitchLab.vst3
```
Beobachtung:
```
[carla] v3ResizeView 460 560
[carla] view attached ok, size 460 560
[carla] ... will start from default state
```
→ Plugin **geladen**, Editor **erzeugt** (460×560), Default-State gesetzt,
sauberer Exit (0).

**LV2:**
```sh
cd pitchlab
LV2_PATH="$PWD/build/pitchlab_artefacts/Release/LV2" \
  carla-single lv2 "https://zoo.org/plugins/pitchlab"
```
Beobachtung:
```
[carla] Will use LV2 X11 UI for 'PitchLab'
[carla] ... will start from default state
[carla] latency changed to 4224 samples
```
→ Plugin **geladen**, **LV2-X11-UI** instanziiert, **Latenz 4224 Samples** an
den Host gemeldet, sauberer Exit (0).

**Manueller Ablauf für den vollständigen Audio-/MIDI-Test** (durch den Nutzer,
mit laufender JACK-/PipeWire-Session, z. B. via `carla` GUI oder `pw-jack`):

1. Carla (GUI) starten, eine JACK-/PipeWire-Session muss aktiv sein.
2. `PitchLab` als **VST3** oder **LV2** in das Rack laden (aus dem Build-Ordner).
3. Audio: eine Klangquelle (Mikrofon/Instrument/Player) → **Audio In** von
   PitchLab; **Audio Out** → Systemausgang/Lautsprecher.
4. MIDI-Out: im **Patchbay** den **MIDI-Out-Port** von PitchLab **manuell** mit
   dem **MIDI-In** eines Ziel-Synth-Instruments verbinden (kein Auto-Connect).
5. Erwartete Beobachtungen:
   - `FREE`: `Pitch`-Regler verschiebt die Tonhöhe; Ausgabe klingt stabil,
     Latenz wird als **4224 Samples / 88,0 ms** gemeldet (FFT 4096, Default).
   - `MIDI_MONO`: gespielte Note (z. B. über Keyboard/Sequencer → MIDI-In von
     PitchLab) bestimmt die Ziel-Tonhöhe; kein Klick bei Notenwechsel.
   - `MIDI_POLY`: gehaltene Akkorde harmonisieren dasselbe Eingangssignal;
     Voice-Liste zeigt aktive Stimmen; keine Clipping-Artefakte.
   - `MIDI Out` (Default an): der Ziel-Synth spielt die **erkannte
     Eingangstonhöhe** synchron zum Audio (durch den internen
     Latenzausgleich). `Bend Range` muss zur Bend-Range des Zielinstruments
     passen (Default 2 = ±1 Halbton).
6. `Bypass`/Entladen: keine Crashes, keine hängenden MIDI-Noten.

---

## 6. Lizenz-/Attributionsprüfung (P7, abgeschlossen)

- [x] Jede vendorte Datei ist in [`THIRD_PARTY.md`](../THIRD_PARTY.md) gelistet
      (KissFFT inkl. `COPYING.txt`, md_malloc inkl. `LICENSE`, DSP-Engine/Codec).
- [x] Alle Lizenzangaben geprüft. **Korrektur:** `md_malloc` ist **MIT**
      (nicht ISC wie früher dokumentiert); Lizenztext und Dateiköpfe bestätigen
      MIT. `THIRD_PARTY.md` wurde entsprechend korrigiert.
- [x] KissFFT: `COPYING.txt` **vorhanden**, SPDX `BSD-3-Clause`.
- [x] ISC-Header in `sparta_pitch_shift.c/.h` (2019) und
      `pitch_shifter_codec.c/.h` (2020) unverändert vorhanden.
- [x] WOL-Block (Bernsee 1999–2015) inkl. Zynaptiq-Link in
      `sparta_pitch_shift.c` unverändert vorhanden.
- [x] JUCE-AGPL-Hinweis vorhanden (`THIRD_PARTY.md` §4, README, `LICENSE`).
- [x] [`LICENSE`](../LICENSE) ist der **vollständige AGPLv3-Text** (235 Zeilen,
      Header „GNU AFFERO GENERAL PUBLIC LICENSE Version 3“).
- [x] AGPLv3-Referenz im README und in der UI-Versionszeile
      (`Ver <JucePlugin_VersionString>`) vorhanden.

**Offene Punkte:** keine inhaltlichen Lücken. Hinweis: Ein About-Dialog mit
Lizenz-Kurztext existiert nicht (nur README + Versionszeile); für 1.0.0
optional ergänzbar, aber nicht zwingend (README genügt der AGPL-Pflicht zur
Quell-/Lizenzangabe bei Weitergabe zusammen mit dem Source-Baum).

---

## 7. Umzug in ein eigenes Repo (vorbereitet, nicht ausgeführt)

Das Skript [`../scripts/split_to_own_repo.sh`](../scripts/split_to_own_repo.sh)
bereitet den `git subtree split` in ein eigenständiges Repo vor. Es wird in
dieser Task **nicht ausgeführt**. Einzelheiten und die manuellen Nacharbeiten
(JUCE als Git-Submodul, `JUCE_PATH`-Default, `.gitmodules`) stehen im README
im Abschnitt „Umzug in ein eigenes Repo“.

---

## 8. Was für 1.0.0 offen bleibt

1. **Hörtest des Nutzers** (subjektive Abnahme der Harmonisierung).
2. **pluginval Level 10** auf einem System mit installiertem `pluginval`
   (Befehl siehe §4) — in dieser Umgebung nicht möglich.
3. **T2 freigeben oder umqualifizieren** (§3): bleibt dokumentierte
   Einschränkung, sofern der Hörtest kein HF-Rauschen zeigt.
4. **Endgültiger Projektname** (Platzhalter `PitchLab`); eine Änderung an
   genau einer Stelle (`PL_PLUGIN_NAME` in `CMakeLists.txt`) plus die im
   README genannten abgeleiteten Stellen.
5. **Optional:** About-Dialog mit Lizenz-/Attributions-Kurztext.
6. **Optional:** Umzug in ein eigenes Repo (§7) und Tag `v1.0.0`.
