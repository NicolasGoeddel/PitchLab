# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-28 · **Branch:** `main` (nach `v1.1.0` + `WP-87b` + Plugin-Validierung Phasen 1–5B; reines DPF + C11, `make test` 116/116 grün, `make test-dpf` 3/3 grün, `make test-rtsan` 116/116 grün, `make validate` CLAP+VST3 grün, 3-OS-CI/Release-Gates aktiv) · **Version:** `1.1.0` (Single Source of Truth: [`VERSION`](VERSION))

Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und Merge eines Features nach `main` fliegt Erledigtes hier raus — die vollständige Historie steht in [`STATUS.md`](STATUS.md), [`CHANGELOG.md`](CHANGELOG.md) und [`ROADMAP.md`](ROADMAP.md).

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, misst in `tmp/`, schreibt englische Pläne (`plans/PLAN_*.md`, lokal/gitignored), reviewt, pflegt Doku (`STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `build-dg/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Skripte/Messprogramme nur nach `tmp/`.
- **Aktueller Vertrag:** **106 Host-Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt`, `ui_param_coverage.py` 106/106 auf DPF-UI).

---

## 2. Offene Backlog-Kandidaten

**Nächster Schritt:** `WP-87` (In & Out inkl. Bitwig-Round-Trip) und die Cross-Platform-Plugin-Validierung (Phasen 1–5B inkl. `pluginval`, `clap-validator`, `auval -strict`, CI-Sanitizer, Clang RTSan & README-Badges) sind komplett abgeschlossen. Freie Auswahl aus den offenen Kandidaten unten (§ 2 A–C) bzw. in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6).

### A. Tracking, Live-Latenz & UI/UX-Politur

- **Schnellere Pitch-Detection (`YIN-Back`) & `Live / Zero-Dry`-Latenz-Modus (`⬜`, Aufwand M–L):**
  - **Lag-adaptives / Multi-Scale `YIN-Back`:** Fensterlänge dynamisch am Periodenkandidaten ausrichten (~1,5–2 Perioden → ~4–5 ms Einrastzeit bei 440 Hz statt starr ~40 ms); Absicherung gegen Oktavfehler über schnellen Tiefton-Energie- bzw. lokalen DC-Symmetrie-Check unterhalb des Kandidaten.
  - **Separater `Live / Zero-Dry`-Modus:** Trockene Lead-Stimme mit echten `0 ms` durchreichen, Chor ohne künstliches Padding so schnell wie möglich hinterherlaufen lassen und `0 ms` PDC an den Host melden — strikt getrennt vom `DAW-Sync`-Modus mit ehrlicher PDC.
- **UI/UX-Feinschliff & Mini-Visualisierungen (`⬜`, Aufwand M):**
  - **Mini-Visualisierungen für alle Reglerbereiche (`M`):** Kompakte Live-Mini-Grafiken/Kurven in den Deck-Karten (analog zum Humanizer-Streifen / ADSR), inkl. kleinem Live-dBFS-Pegelbalken mit `Velocity Floor`/`Ceiling`-Markierungen im MIDI-Out-Deck, damit die Dynamik-Grenzen beim Einspielen direkt ablesbar sind.
  - **„Perform vs. Lab“-Ansicht (optional, `M`):** Schlanke Perform-Ansicht (~10–15 Hauptregler) auf Basis der Multi-Frontend-Weiche (`-DPL_DPF_UI=<name>`) neben der vollen 106-Parameter-Labor-Ansicht (ggf. nach externem Feedback).
- **Stimmen-, Pegel- & Live-Bleed-Robustheit + Fremdstimmen-Evaluierungskorpus (`⬜`, Aufwand M–L):**
  - **Gegen Overfitting auf eine Einzelstimme:** Fremdstimmen-Praxissatz (trockene Roh-WAVs verschiedener Stimmen, besonders Frauen-/hohe Stimmen, andere Mikrofone und Räume) ergänzt um freie Datensätze (VocalSet/NUS-48E, Sopran > 850 Hz, Alt, Tenor, Bass, raue Männerstimme, verschiedene Preamp-Pegel, Sprache & Live-Bühnen-Bleed mit Becken/Snare) direkt gegen die Benchmark-Suite testen.
  - **Ziel im DSP:** Schrittweise Ablösung starrer absoluter Pegel- und Frequenzgrenzen (z. B. `850-Hz`-LowGuard, feste `hfRatio`/`zcr`/`rmsShort`-Schwellen in `pl_pitch_detect.c` und `pl_transient_bypass.c`) durch **invariante Merkmale** (Periodizität/Harmonicity, spektrale Flachheit, `Level-Gate`-gekoppelte bzw. relative Pegelschwellen); optional 1-Klick-„Learn“ für das `Level Gate`.

### B. Neue Kreativ-, Sidechain- & Routing-Features

- **Gitarren-Steuerung per Chroma (`Input 2`) (`⬜`, Aufwand M–L):**
  - **Clean-DI-Pfad:** Abgriff trocken *vor* Verzerrung/Amp-Sim (sonst stören Intermodulationsprodukte).
  - **Chromagramm + Bass-Check:** Downsampling (~6–8 kHz), CQT-/Goertzel-Filterbank auf 12 Halbton-Klassen falten (HPCP) + separater Tiefton-Check (~75–200 Hz) für Umkehrungen/Slash-Chords → speist direkt die bestehende 12-Bit-Maske + Bass-Note für `pl_harmony`.
  - **Powerchord-Auflösung & Confidence-Hold:** Optionale Kombination mit eingestellter Tonart (leitereigene Terz bei Powerchords) und ~50–80 ms Mindest-Konfidenz gegen Riffs, Soli und Palm-Mutes.
- **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L):**
  - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt schaltbar machen: `Input 1` (z. B. E-Gitarre/Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern (`Formant Depth` regelt die Intensität; Bandbreiten-/Pol-Schutz und Pegel-Normierung beachten).
- **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):**
  - Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
- **Audio-Freeze Stufe 2 (optional, `⬜`, Aufwand M–XL):**
  - Erweiterungen auf Basis von `WP-114`: **Harmonic+Noise-Zerlegung / phasenverriegeltes Spektral-Freeze**, **Vokal-Morph** (`Slot A ↔ B` per Regler/Mod-Wheel), ggf. polyphoner **3-Teile-Silben-Sampler („Ba-aaah“: Attack + Sustain-Loop + Release pro Stimme)** sowie Kopplung Freeze + Sidechain Formant Transfer.
- **`WP-75` — Neural Formant Mapping: Neutraining auf Cepstrum-LPC & 44,1/96 kHz (`🚧`, Aufwand M–L):**
  - Bestehende 48-kHz-NN-Formantmodelle auf dem `Cepstrum LPC`-Feature-Pfad (`WP-103`/`WP-111`) neu trainieren und auf Samplerate-Unabhängigkeit (44,1 / 48 / 96 kHz) erweitern; einheitliche Cepstrum-LPC-Features (`k1..k64`) könnten WSOLA/PSOLA und Phase Vocoder (via `|1/A(ω)|`) aus einem gemeinsamen Modellformat bedienen.
- **Weitere geplante `ROADMAP`-Pakete:**
  - `WP-83` Multi-Out pro Stimme (`⬜`), `WP-84` Sidechain-Anchored MIDI Chords (`⬜`).

### C. Code-Hygiene, CI-Politur & Langfrist-Ausblick (`v2.0`)

- **Post-1.x-Cleanup & CI-Politur (`⬜`, Aufwand S–M):**
  - **Code-Coverage-Badge in `README.md` (`⬜`, Aufwand S):** Auf Basis des bereits laufenden `gcovr`-Jobs in `.github/workflows/ci.yml` ein Coverage-Badge im `shields.io`-Stil ergänzen (z. B. `gcovr --json-summary` → Shields-Endpoint-JSON auf `gh-pages` ohne Drittanbieter-Account).
  - **`WP-80` & Formant-Test-Metrik (`⬜`, Aufwand S–M):** Namenskonventionen/`SAF_`-Reste/Include-Bereinigung und Härtung der Formant-Test-Metrik (`P2 −12 HT`, siehe [`ROADMAP.md`](ROADMAP.md) § 6).
  - **DPF-Upstream-Nachverfolgung (optional, `⬜`, Aufwand S):** Upstream-Issue / PR bei `DISTRHO/DPF` eröffnen, damit `DistrhoPluginCLAP.cpp` native `CLAP_NOTE_DIALECT_CLAP`-Events (In & Out) direkt unterstützt und `hosts/dpf/DpfClapNoteExprBridge.cpp` langfristig ablösen kann.
  - **Code-Formatting Voll-Reformat & harter CI-Check (`⬜`, Aufwand M):** Einmaliges Voll-Reformat aller eigenen C/C++-Dateien (`src/`, `hosts/dpf/`, `tests/`; `src/core/pl_params.c` bleibt in `.clang-format-ignore`) per `.clang-format`, Anlage einer `.git-blame-ignore-revs` für sauberes `git blame` und Umstellung des PR-Diff-Format-Checks auf harten Voll-Check mit gepinnter `clang-format`-Version (CachyOS `23.1.7` vs. GitHub Ubuntu `21.1.6` Drift beachten!).
- **Studio- / HQ- bzw. Offline-Modus (Ausblick v2.0, `⬜`, Aufwand XL):**
  - Umschaltbarer High-Latency-Modus (~150–200 ms PDC, optional automatisch beim DAW-Bounce/Offline-Rendering aktiv) mit echter 3-Wege-Trennung (HPSS), Sliding-Window-Viterbi/pYIN für `f0`, True Envelope / CheapTrick statt LPC sowie zentrierter Multi-Resolution-STFT.
- **Optionale Kern-Optimierungen (`⬜`, Aufwand L):**
  - **Phase-Vocoder Shared-STFT-Analyse:** Gemeinsame Vorwärts-STFT-/Formant-Analyse für alle 16 Vocoder-Stimmen analog zu `PL_LpcShared` (hohes Eingriffsrisiko wegen Hop-Staggering, Phase-Lock und Transienten-Bypass).

---

## 3. Offene Praxis-Checks, zentrale Invarianten & verworfene Spuren

### Offene DAW-Praxis-Checks
- `Input 2 (Sidechain)`-Detection-Sub-Tab (`WP-97`, bislang nur Unit-Tests `PD4`/`PD6`), verzögerter UI-Fenstergrößen-Restore (`a2a9dd6`) sowie gelegentlich große Host-Buffer (`1024/2048` MIDI-Out/Bend) und `96/192 kHz` Sessions in der DAW.

### Zentrale Konstanten & Invarianten (nicht „blind“ umstellen — Details in [`STATUS.md`](STATUS.md))
- **Detection & Transienten (`pl_pitch_detect.c`, `pl_transient_bypass.c`):** Per-Hop-Batch `pl_pitch_detect_process_hops()` (bis 16 Hops/Block); Oktavschutz (`2` Frames = `10,7 ms`, Attack `0 ms`) und Pausen-Reset (`2` Frames) zählen strikt je echtem Detektor-Frame; `Bass`-Preset nutzt `-36 dBFS` Gate; `850-Hz`-LowGuard (`0,65`/`0,80` — engere Werte kippen `S5-Pres-Att`); `Cue A` Rauschboden `0,005 / 0,04 × slowRms` (`Cue B hfRatio > 0,45` unverändert); Kaltstart-Rettung `rmsShort >= 0,08`, Zischlaut-Gate `hfR > 0,88 / lfR < 0,38 / zcr > 0,30`; dynamische Bypass-Ringe (`32k/64k/128k` für `48/96/192 kHz`).
- **Formanten & LPC (`pl_lpc*.c`):** `-46 dBFS` Pausen-Freeze, `512`-Sample-Snap-Verzögerung (`10,7 ms` @ 48 kHz), `14/80 ms` Attack-Glättung, 75-%-Rechtsfenster (Classic LPC), fehlergesteuerte Cepstrum-LPC-Glättung (`30 → 1,5/1,0 ms`), sockelfreies adaptives Fenster `1024/2048 × srScale` mit Re-Anker bei `SHORT → LONG`, 1-Block-Synthese-Ausrichtung strikt nur im Cepstrum-Pfad (`Classic LPC` bit-identisch), feste `PL_LPC_ORDER = 64`, NN-Fallback auf Cepstrum-LPC bei `> 54 kHz`, optionaler `+6,7 ms` Lookahead.
- **Motoren, Voice-Pool & Mix (`pl_poly_engine*.c`, `pl_voice_pool*.c`, `pl_psola.c`, `pl_wsola.c`, `pl_mix.c`, `pl_reference_track.c`):** `detF0`-Sofort-Snap `0,5 ct`; Voice-0-Allpass in strikten Mono-Modi (`voiceCeiling == 1`) per `10 ms`-Blende umgangen (Mehrstimmen-Pfade bit-identisch); Same-Note-Re-Attach `15 ms` + `RELEASING`-vor-`ACTIVE`-Steal; STFT-`fftSize` skaliert automatisch (`×1/×2/×4` bis `16384` @ 192 kHz); PSOLA richtet `passMix` über `passDelay = lastGrainDelay` aus (ohne Deadzone-Ratchet); WSOLA-Korn adaptiv strikt ab `factor < 0,40`, Unison-Resync zeitkonstant (`40 ms` / `10,7 ms`); Stereo-Limiter mit `5 ms` Peak-Hold; Sidechain glättet nur `log2(f0_ref)` (`PL_REF_F_MAX_HZ = 4000 Hz`).
- **Harmonizer, Freeze & MIDI/CLAP (`pl_harmony.c`, `pl_chord_detect.c`, `pl_freeze.c`, `pl_mpe_out.c`, `DpfClapNoteExprBridge.cpp`):** Chord-Debounce `28/45/40 ms`; Scale-Voronoi (`65 %`/`70 %`), $df_0/dt$-Steigungs-Sperre (`55 ms` Kappe) & einheitliches `Pitch Snap`/`Pull` (`±0,65 st / 28 ms`); Freeze-Hold-Schwelle `180 ms`, `rawDry`-Referenz für `Auto AGC`; MPE-Option-A-Legato (`150 ms` Hangover, `5 ms` Kadenz, `3/30 ms` Block-RMS-Hüllkurve), detektor-kompensiertes `PL_MidiDelay`, `PL_INSTANCE_MAX_IN_EVENTS = 512` (Bridge/Staging `1024`, Panik nur bei Non-Expression-Drops, Same-Sample-`OFF`-vor-`ON` + Reattach-`startOrder`), CLAP-In/Out-Brücke ohne `third_party/`-Edits (`16` Stimmen Ch `1..16`, `mpeInMode`, Wildcard-`note_id == -1`-Release), Shared-LPC-Vorlauf bei aktivem `Formant` (`PL_POLY_FORMANT_WARM_MS = 200 ms` für Live-Switch `Off → Preserve` erhalten).
- **Host/UI (`hosts/dpf/`):** `input_1` Mono-Main + `input_2` Sidechain-Aux (LV2-Symbol `"input_2"` erhalten); Offline-Bounce-Entprellung `2× 80 ms / ≥ 2,0×`; Linux-X11-Resize-Sync `16 ms` gedrosselt; Multi-Frontend-Weiche `-DPL_DPF_UI=lab|minimal`; CLAP-Bridge (`DpfClapNoteExprBridge.cpp`) kapselt alle 5 DPF-Host-Extensions (`params`, `thread-check`, `latency` nur in `activate()`, `gui`, `timer-support`), koalesziert `CLAP_EXT_STATE`-Short-Reads und fragt `supported_dialects()` erst nach `init()` ab; Audio-Einstiegspunkte (`pl_instance_begin_block`, `pl_instance_process`, `PitchLabDpfPlugin::processCore`) tragen `PL_RT_NONBLOCKING` für opt-in Clang RTSan (`make test-rtsan`).

### Bereits vermessene und verworfene Ideen (nicht wiederholen)
- *Evidenz-Akkumulator (`> 1×` Beschleunigung) & Tonal-Gravitation im Scale-Harmonizer (`WP-117`):* verdoppelte/verdreifachte Kurz-Glitches (`< 80 ms`) auf realen Gesangs-WAVs bzw. griff kaum.
- *Audio-Freeze: Overdub-Looping, Sample-Export im Preset & Retro-Sekunden-Capture (`WP-114`):* bewusst ausgeschlossen (gehört in externe Looper/Sampler bzw. braucht Beat-Sync).
- *`WP-74` Smart Auto-Engine Routing (PSOLA vs. Phase Vocoder):* obsolet seit WSOLA + Cepstrum LPC.
- *Biquad-Allpass-Phasendispersion für WSOLA-Weichheit:* im Chor unhörbar (stattdessen `Cepstrum LPC`).
- *`BACF` (Cycfi-Q 1-Bit) als Pitch-Detektor:* Oktavierung vs. Voiced-Einbruch auf 47–54 % (stattdessen `YIN Fast` & `MPM`).
- *`I1` (Stimmlos-Lücken `> 32 ms` brücken) & `J` (1-Frame-Attack-Bestätigung):* brachen `BT2`-Legato bzw. bremsten Onsets ohne Gewinn.
- *LPC-Synthese-Vorgriff (`t - delay + 512..1024`) & blinder Sofort-Snap am 1. Block (`WP-108`):* bricht Analyse-/Synthese-Paarigkeit bzw. schnappt auf Pausenrauschen.

---

## 4. Bekannte Test-Altlasten

- **Optionaler Dataset-Extraktor (`-DPL_BUILD_DATASET_GEN=ON`):** `dataset_gen_extract` schlägt gegen die alte `tests/baseline/dataset_golden.csv` an (`k1 = 0,848215` vs. `0,83979`, vorbestehend vor WP-104; bei künftigem NN-Neutraining mitaktualisieren).
- **`engine_stability` (`scripts/ci.sh`, Label `slow`):** Die dokumentierte T2-Einschränkung (14–16 kHz, aktuell `1,2557 dB` vs. dokumentiert `1,2554 dB`, Schwelle unverändert) gilt als akzeptiert.
- **Optionale Code-Lesbarkeit (keine Dringlichkeit):** Weitere Feingliederung von `pl_lpc_synthesize` bei künftigen Eingriffen (z. B. Sidechain Formant Transfer).
