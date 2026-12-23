# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-23 · **Branch:** `main` (reines DPF + C11, `make test` 106/106 grün in ~8 s dank parallelem `ctest`, `make test-dpf` 3/3 grün, `./scripts/ci.sh` komplett grün, `0` Warnungen, **Pre-1.0-Audit A–E + WP-116 + WP-117 + WP-118 + WP-119 abgeschlossen**) · **Version:** `1.0.0` (Single Source of Truth: [`VERSION`](VERSION))

Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und Merge eines Features nach `main` fliegt Erledigtes hier raus — die vollständige Historie steht in [`STATUS.md`](STATUS.md) und [`ROADMAP.md`](ROADMAP.md).

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, misst in `tmp/`, schreibt englische Pläne (`plans/PLAN_*.md`, lokal/gitignored), reviewt, pflegt Doku (`STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `build-dg/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Skripte/Messprogramme nur nach `tmp/`.
- **Aktueller Vertrag:** **103 Host-Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt`, `ui_param_coverage.py` 103/103 auf DPF-UI).

---

## 2. Offene Backlog-Kandidaten

**Nächster Schritt:** Auswahl aus den offenen Kandidaten unten im neuen Chat. Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6).

### A. Tracking, Live-Latenz & UI/UX-Politur (v1.0-nah)

- **Offline-Bounce-Erkennung & UI-Status-Overlay (Bitwig / schneller als Echtzeit) (`⬜`, Aufwand S–M):**
  - **Befund:** Der gesamte C11-DSP-Kern arbeitet zu 100 % sample-basiert (`0` Systemuhr-Aufrufe in `src/`) — gebounctes Audio klingt bereits bit-identisch zu Echtzeit (einzige mögliche Kante bei automatisierten Struktur-Reconfigs ist der 33-ms-`serviceThread` in `hosts/dpf/PitchLabDpfPlugin.cpp`).
  - **Ziel:** Da DPF `CLAP_EXT_RENDER` / `V3_OFFLINE` nicht durchreicht, Offline-Bounce formatunabhängig im Audio-Thread heuristisch erkennen (`Audio-Zeit / Wanduhr-Zeit > 2×` über mehrere Blöcke entprellt), währenddessen schwere 60-Hz-Analyzer pausieren und ein „Offline Bounce“-Status-Overlay anzeigen (Eingaben während des Bounces sperren).
- **Bitwig UI-Fenstergröße: Schwarzer Rand bis Klick auf Fensterleiste (`⬜`, Aufwand S–M):**
  - **Symptom:** Beim Ändern der Fenstergröße in Bitwig bleibt die UI zunächst in der alten Größe mit schwarzem Rand stehen und zieht erst nach Klick auf die Fensterleiste nach.
  - **Vorgehen (Measure first):** Zunächst in Bitwig gegen echte X11-Eltern-/Kindfenster-Geometrie (`onResize` / `ConfigureNotify` vs. `getWidth()/getHeight()`) messen, danach gezielten Größen-Abgleich + `repaint()` in `hosts/dpf/` umsetzen (ohne Eingriff in `third_party/DPF`).
- **Schnellere Pitch-Detection (`YIN-Back`) & `Live / Zero-Dry`-Latenz-Modus (`⬜`, Aufwand M–L):**
  - **Lag-adaptives / Multi-Scale `YIN-Back`:** Fensterlänge dynamisch am Periodenkandidaten ausrichten (~1,5–2 Perioden → ~4–5 ms Einrastzeit bei 440 Hz statt starr ~40 ms); Absicherung gegen Oktavfehler über schnellen Tiefton-Energie- bzw. lokalen DC-Symmetrie-Check unterhalb des Kandidaten.
  - **Separater `Live / Zero-Dry`-Modus:** Trockene Lead-Stimme mit echten `0 ms` durchreichen, Chor ohne künstliches Padding so schnell wie möglich hinterherlaufen lassen und `0 ms` PDC an den Host melden — strikt getrennt vom `DAW-Sync`-Modus mit ehrlicher PDC.
- **UI/UX-Feinschliff & Mini-Visualisierungen (`⬜`, Aufwand M):**
  - **Mini-Visualisierungen für alle Reglerbereiche (`M`):** Kompakte Live-Mini-Grafiken/Kurven in den Deck-Karten (analog zum Humanizer-Streifen / ADSR), damit sofort sichtbar wird, was der jeweilige Bereich akustisch tut.
  - **„Perform vs. Lab“-Ansicht (optional, `M`):** Schlanke Perform-Ansicht (~10–15 Hauptregler) neben der vollen 103-Parameter-Labor-Ansicht (ggf. nach externem Feedback).
- **Stimmen-, Pegel- & Live-Bleed-Robustheit + Fremdstimmen-Evaluierungskorpus (`⬜`, Aufwand M–L):**
  - **Gegen Overfitting auf eine Einzelstimme vor v1.0:** Fremdstimmen-Praxissatz (Freunde 2–3 kurze Testsätze + kleine gesungene Melodie als **trockene Roh-WAVs** aufnehmen lassen — besonders Frauen-/hohe Stimmen, andere Mikrofone und Räume) ergänzt um freie Datensätze (VocalSet/NUS-48E, Sopran > 850 Hz, Alt, Tenor, Bass, raue Männerstimme, verschiedene Preamp-Pegel, Sprache & Live-Bühnen-Bleed mit Becken/Snare) direkt gegen die Benchmark-Suite testen.
  - **Ziel im DSP:** Schrittweise Ablösung starrer absoluter Pegel- und Frequenzgrenzen (z. B. `850-Hz`-LowGuard, feste `hfRatio`/`zcr`/`rmsShort`-Schwellen in `pl_pitch_detect.c` und `pl_transient_bypass.c`) durch **invariante Merkmale** (Periodizität/Harmonicity, spektrale Flachheit, `Level-Gate`-gekoppelte bzw. relative Pegelschwellen); optional 1-Klick-„Learn“ für das `Level Gate`.

### B. Neue Kreativ-, Sidechain- & Routing-Features

- **CLAP-Sidechain (`Input 2`) sauber als Aux-Bus statt Stereo-Main abbilden (`⬜`, Aufwand S):**
  - **Entscheidung:** Der Haupteingang bleibt auch künftig dauerhaft **Mono** (`Input 1`), kein Stereo-Audio-Eingang geplant (vermeidet Phasenprobleme beim Pitch-Shifting).
  - **Lösung:** In `hosts/dpf/PitchLabDpfPlugin.cpp` (`initAudioPort()`) `input_1` als Mono-Main-Port (`kPortGroupMono`) und `input_2` mit `kAudioPortIsSidechain` kennzeichnen, sodass DPF in CLAP (sowie VST3/LV2) zwei getrennte Mono-Eingangsbusse (`Audio Input` + `Sidechain`) statt eines 2-Kanal-Stereo-Inputs meldet; anschließend `dpf_adapter`-Test und Routing in Bitwig prüfen.
- **Gitarren-Steuerung per Chroma (`Input 2`) (`⬜`, Aufwand M–L):**
  - **Clean-DI-Pfad:** Abgriff trocken *vor* Verzerrung/Amp-Sim (sonst stören Intermodulationsprodukte).
  - **Chromagramm + Bass-Check:** Downsampling (~6–8 kHz), CQT-/Goertzel-Filterbank auf 12 Halbton-Klassen falten (HPCP) + separater Tiefton-Check (~75–200 Hz) für Umkehrungen/Slash-Chords → speist direkt die bestehende 12-Bit-Maske + Bass-Note für `pl_harmony`.
  - **Powerchord-Auflösung über Tonart:** Optionale Kombination mit eingestellter Tonart, um bei reinen Powerchords automatisch die passende leitereigene Terz zu ergänzen.
  - **Confidence-Hold:** Neuen Akkord erst ab Mindest-Konfidenz über ~50–80 ms übernehmen, ansonsten letzten sicheren Akkord halten (stabil bei Riffs, Soli und Palm-Mutes).
- **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L):**
  - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt schaltbar machen: `Input 1` (z. B. E-Gitarre/Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern (`Formant Depth` regelt die Intensität; Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen beachten).
- **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):**
  - Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
- **`WP-87` — MPE-Unterstützung (MIDI-In & MIDI-Out inkl. aller Harmoniestimmen) (`⬜`, Aufwand M–L):**
  - Kanal-gebundener MPE-Eingang (eigener weiter Pitch-Bend, Pressure, CC74 pro Stimme) und optionaler MPE-Ausgang für alle generierten Harmoniestimmen auf eigenen Member-Kanälen.
- **Audio-Freeze Stufe 2 (optional, `⬜`, Aufwand M–XL):**
  - Erweiterungen auf Basis von `WP-114`: **Harmonic+Noise-Zerlegung / phasenverriegeltes Spektral-Freeze** (stehende Obertöne sauber einfrieren + dezente Rausch-/Atem-Wiederbelegung für ein lebendiges Chor-Pad statt steriler Sinus-Orgel), **Vokal-Morph** (`Slot A ↔ B` per Regler/Mod-Wheel), ggf. polyphoner **3-Teile-Silben-Sampler („Ba-aaah“: Attack + Sustain-Loop + Release pro Stimme)** sowie Kopplung Freeze + Sidechain Formant Transfer.
- **`WP-75` — Neural Formant Mapping: Neutraining auf Cepstrum-LPC & 44,1/96 kHz (`🚧`, Aufwand M–L):**
  - Bestehende 48-kHz-NN-Formantmodelle auf dem `Cepstrum LPC`-Feature-Pfad (`WP-103`/`WP-111`) neu trainieren und auf Samplerate-Unabhängigkeit (44,1 / 48 / 96 kHz) erweitern; einheitliche Cepstrum-LPC-Features (`k1..k64`) könnten WSOLA/PSOLA und Phase Vocoder (via `|1/A(ω)|`) aus einem gemeinsamen Modellformat bedienen.
- **Weitere geplante `ROADMAP`-Pakete:**
  - `WP-83` Multi-Out pro Stimme (`⬜`), `WP-84` Sidechain-Anchored MIDI Chords (`⬜`).

### C. Release-Vorbereitung (`v1.0.0`) & Langfrist-Ausblick (`v2.0`)

- **Pre-1.0.0-Cleanup (Restpunkte, `⬜`, Aufwand S–M):**
  - **Code-Coverage-Badge in `README.md` (`⬜`, Aufwand S):** Auf Basis des bereits laufenden `gcovr`-Jobs in `.github/workflows/ci.yml` ein Coverage-Badge im `shields.io`-Stil in `README.md` ergänzen (z. B. dynamisch per `gcovr --json-summary` → Shields-Endpoint-JSON auf `gh-pages` ohne Drittanbieter-Account, verlinkt auf CI / Coverage-Abschnitt).
  - `WP-80` (Namenskonventionen/`SAF_`-Reste/Include-Bereinigung), optionale Code-Lesbarkeit aus `WP-105` (`pl_lpc_synthesize`, `pl_instance_process`) und Härtung der Formant-Test-Metrik (`P2 −12 HT`, siehe `ROADMAP.md` § 6).
  - *(Cross-Platform-Portierung, ARM64 NEON, macOS AUv2 und GitHub-Actions-Release-Pipeline sind auf `feat/cross-platform-release` abgeschlossen.)*
  - **Code-Formatting Voll-Reformat & harter CI-Check (`⬜`, Aufwand M):** Nach `v1.0.0` einmaliges Voll-Reformat aller eigenen C/C++-Dateien (`src/`, `hosts/dpf/`, `tests/`) per `.clang-format`, Anlage einer `.git-blame-ignore-revs` für sauberes `git blame` auf GitHub und Umstellung des PR-Diff-Format-Checks auf harten Voll-Check.
- **Studio- / HQ- bzw. Offline-Modus (Ausblick v2.0, `⬜`, Aufwand XL):**
  - Umschaltbarer High-Latency-Modus (~150–200 ms PDC, optional automatisch beim DAW-Bounce/Offline-Rendering aktiv).
  - Mögliche Bausteine ohne enge Echtzeit-Fessel: echte 3-Wege-Trennung per HPSS (Harmonic / Noise / Transient), Sliding-Window-Viterbi / pYIN für `f0`, True Envelope / CheapTrick statt LPC sowie zentrierte Multi-Resolution-STFT (z. B. angelehnt an Konzepte aus Rubber Band R3 / Signalsmith Stretch).
- **Optionale Kern-Optimierungen (nach v1.0, `⬜`, Aufwand L):**
  - **Phase-Vocoder Shared-STFT-Analyse (`AUDIT.md` P2.2):** gemeinsame Vorwärts-STFT-/Formant-Analyse für alle 16 Vocoder-Stimmen analog zu `PL_LpcShared` (hohes Eingriffsrisiko wegen Hop-Staggering, Phase-Lock und Transienten-Bypass).
  - **Parameter- & Kern-Entflechtung (`AUDIT.md` P1.1):** Zusammenführung der 4-Schichten-Parameter-Spiegelung (`pl_instance` → `pl_poly_swap` → `pl_poly_engine` → `pl_voice_pool`) auf einen einzigen, flachen Block-Snapshot (`PL_EngineParams`) sowie Zerlegung der großen Verarbeitungsfunktionen (`pl_instance_process`, `harmonyScaleMode`/`harmonyChordMode`).

---

## 3. Bewusste Trade-offs, verworfene Spuren & offene Praxis-Checks

- **Noch im DAW-Praxistest zu prüfen:** `Input 2 (Sidechain)`-Detection-Sub-Tab (`WP-97`, bislang nur Unit-Tests `PD4`/`PD6`) sowie der verzögerte UI-Fenstergrößen-Restore (`a2a9dd6`).
- **Bewusste Konstanten / Trade-offs (nicht „blind“ umstellen):**
  - `pl_chord_detect.c`: Debounce (`28 ms` Settle / `45 ms` Max-Wait / `40 ms` Release-Hold) bewusst auf Spiel-Ruhe und Staccato-Brücken optimiert.
  - `pl_poly_engine.c`: `detF0`-Sofort-Snap-Schwelle `0,5 ct` mit unbedingtem `prevDetF0`-Update (feinere Schwellen lösten auf gehaltenen Tönen periodische Motor-Resets aus).
  - `pl_voice_pool.c`: Allpass-Dekorrelation (`0.22..0.88`) für bit-identische `MIDI Poly`-Referenzen unverändert.
  - `pl_pitch_detect.c`: `Bass`-Quick-Preset nutzt `-36 dBFS` `Level Gate` (Kompromiss zwischen Ausklang und Pickup-Brummen; bei sehr unruhigen Pickups `-30 dBFS`, bei langem Ausklang `-45..-54 dBFS`).
  - `pl_lpc.c` & `pl_transient_bypass.c` (`WP-108` / `WP-111` / Audit Paket C / Cepstrum-LPC-Flutter-Fix): `-46 dBFS` Pausen-Freeze (`0,005`), `512`-Sample-Snap-Verzögerung (`10,7 ms` @ 48 kHz), `14 ms / 80 ms` Attack-Glättung, paariges 75-%-Rechtsfenster (Classic LPC), fehlergesteuerte Cepstrum-LPC-Glättung (`30 → 1,5/1,0 ms`, `1,4..4,0 dB` nach P0.5-Korrektur, sockelfreies Hann-Lang- & Kurzfenster `1024 × srScale` mit Hysterese `2,0/1,2 dB` & `8` Updates Haltezeit inkl. Re-Anker bei `SHORT → LONG`, Detektor-`f0`/`voiced`-Übergabe + gehärteter Fallback `0,10/0,015/1000 Hz`, 1-Block-Synthese-Ausrichtung `-nSamples` strikt im Cepstrum-LPC-Pfad damit `Classic LPC`/`S5-Pres-Att` bit-identisch bleibt, `gamma 0,999`, `floor 3e-4`, Up-Pitch ohne Tieftonkappe, feste `PL_LPC_ORDER = 64`), Formant-NN-Fallback auf Cepstrum-LPC bei `> 54 kHz` (inkl. UI-Hinweis), optionaler `+6,7 ms` Lookahead (`320` Samples @ 48 kHz), `Cue-B hfRatio > 0,45` und `850-Hz`-LowGuard (`PL_TB_LF_GUARD_CUES = 0,65`, `PL_TB_LF_CANCEL_HLD = 0,80` — engere Werte `0,40/0,38` ließen `S5-Pres-Att` „Hi“ auf `0,966` kippen).
  - `pl_poly_engine.c` & `pl_instance.c` (Audit Paket C, Option O2): Oktavschutz (`2` Detektor-Frames = `10,7 ms`, bei Attack `0 ms`) und Pausen-Reset (`PL_POLY_UNVOICED_RESET_FRAMES = 2` = `10,7 ms`) zählen strikt je echtem Detektor-Frame (blockgrößen-unabhängig über 32..2048 Samples).
  - `pl_poly_engine.c` & `pl_wsola.c` (`WP-112` / Audit Paket D): Mehrstimmen-Transienten-Bypass-Pegelkopplung greift strikt ab `gsum > 1,01` (1-Stimmen-Pfad `tbScale = 1,0` bit-identisch); im Kaltstart gilt `1/sqrt(gsum)` nur bei Unison-Faktoren (hält den 4-Stimmen-Akkord-Impulstest `S3b` in `staccato_dynamics` sauber über `peakVal > 0,3`). WSOLA-Unison-Phasen-Resync skaliert `40 ms` Beruhigung (`15` Frames @ 48 kHz / `30` @ 96 kHz) und `10,7 ms` Crossfade (`512` Samples @ 48 kHz / `1024` @ 96 kHz) zeitkonstant; WSOLA-Glide nutzt `16`-Sample-Subblöcke (1× `log2`/Block + 1× `exp2`/16 Samples).
  - `pl_voice_char.c`, `pl_humanize.c` & `sparta_pitch_shift.c` (`WP-110` / `WP-113`): Aktiv auf allen fünf Motoren (`Preserve` & `Flat`); gemeinsamer `pl_voice_char_breath_gain`-Helfer, eigener `vcRng` in `pl_humanize.c` hält bestehende Humanizer-Tests bit-identisch. Auf den 4 LPC-Motoren läuft Brust-Grit über De-Emphasis → `tanh` → `2,5-kHz`-Delta-LPF → Re-Emphasis; im Phase Vocoder laufen 800-Hz-Tilt (Kosinus-LUT) und Pre-Formant-Luftband-Hauch (`2,0–6,5 kHz`, `kAir = 0,42`, umgeht den Tilt, wird in `Preserve` durch `fenv` geformt) im Spektrum vor der Energie-Normierung sowie Post-OLA-Grit (20-Hz-DC-Blocker + 2,5-kHz-Delta-LPF) & `f0/2`-Fry im Zeitbereich (`Multi-Res FFT` über Default-AUS strikt isoliert).
  - `sparta_pitch_shift.c` & `pl_poly_engine.c` (`WP-76`): `LowGuard`-Transienten-Bypass inkl. `WP-112`-Pegelkopplung greift jetzt für alle 5 Motoren (inkl. Phase Vocoder bei `motorDelay == fftSize`); frühe TD-Transientenverfolgung nutzt `256`-Sample-Subblöcke (`1,8×`-Flanken-Gate + `gPrevSynValid`-Warmup gegen 50-ms-Fade-in-/Vibrato-Fehltrigger), True-Time-Phase `gLastPhase[k]` + Linearphasen-Fallback (`< 1,5 %` Roh-Max) und lückenlose Magnituden-Interpolation im `Phase-Lock`-Transientenpfad (`Phase-Lock = Aus` bleibt bit-identisch).
  - `pl_freeze.c`, `pl_voice_pool.c` & `pl_instance.c` (`WP-114` / Audit Paket D): Vorschalt-Freeze nutzt 8-s-Double-Buffer-Zeigertausch mit Power-of-2-Maske (`0 ms` Latenz, `0` `memcpy`), einheitliche Hold-to-Sample-Schwelle `180 ms` (`< 180 ms` löscht bzw. ist live No-op), zeitkonstante 3-stufige Korrelationssuche (`coarse → medium → fine` + exaktes Schluss-`rho`) + energie-exaktes Crossfade (`1/sqrt(hO² + hI² + 2ρ·hO·hI)`), `Smooth Pad`-Körner (`25..90 ms` Hop + Pro-Korn-RMS + 2-Korn-Reconfig-Snapshot), atomare Konfiguration mit `25 ms`-`xfadePct`-Entprellung und `15 ms` Übergangs-Crossfade bei Live-Änderungen; `MIDI Chord`/`Scale`-ADSR re-triggert strikt pro Slot bei geänderter Zielnote; Vocoder & Multi-Res nutzen eine 16-Slot-Bit-Reverse-Tabelle (Stimmen `0..7` bit-identisch zu `/8`).
  - `pl_pitch_detect.c`, `pl_transient_bypass.c`, `pl_wsola.c` & `pl_lpc.c` (`WP-115`): Kaltstart-Ultrakurz-Rettung nutzt `rmsShort >= 0,08` & `coldGate >= 0,85` (schont `S2b-NoFadeInDip`), Kaltstart-Oktavprüfung `> 400 Hz` (`rmsShort >= 0,04`), Vollraten-Zischlaut-Gate `hfR > 0,88 / lfR < 0,38 / zcr > 0,30` (hält `UB1b` 5-kHz-Rauschen unberührt), `Cue A` `fullRms > 0,005 && > 0,04 × slowRms` (`Cue B` bewusst unverändert wegen `S5-Pres-Att`), adaptives WSOLA-Korn strikt ab `factor < 0,40` (Rampe `0,40 → 0,28`, hält `S3a-8v` und alle Pfade `>= -15 HT` bit-identisch) und fehlergesteuerte `lpc_spec_warp`-EMA (`25 → 3 ms` über `meanDiff 0,04..0,16`) nur unter `Cepstrum LPC` (hält `WP-99e`-Glides ruhig). Die absoluten Pegel-/Frequenzgrenzen sind mittelfristig über „Stimmen-, Pegel- & Live-Bleed-Robustheit“ (§ 2 A) durch invariante Merkmale abzulösen.
  - `pl_poly_engine.c`, `pl_harmony.c` & `hosts/dpf` (`WP-116`): Bei aktivem Freeze (`dryOverrideActive`) nutzen `Auto AGC` und die Mehrstimmen-Transienten-Bypass-Pegelkopplung `rawDry` statt `pl_mix_last_dry()`; Custom Choir unterstützt alle 16 Stimmen (`harmonySlot1..8` + am Ende angehängte `harmonySlot9..16` über `pl_params_harmony_slot_id()`, `PL_VL_MAX_REG = 16`, rollen-gruppiertes symmetrisches Panning mit unverändertem `SATB`/`Big Choir`, `Max Voices` wird nie gesperrt); `pitchSemitones` rastet im Quick-Bar-Knob und Core-Deck-Slider standardmäßig auf `1,0 st` und schaltet mit `Shift`/`Ctrl` stufenlos auf `0,01 st` (mit Drag-Akkumulator + Mid-Drag-Re-Anker).
  - `pl_harmony.c` (`WP-117`): Direkte Skalen-Voronoi-Zonen (`65 %` klassisch, `70 %` Choir-Anker), EMA-Steigungs-Sperre (`tau = 10 ms`, Klemme `±40 ct/ms`, Onset-Rutsch `> 1,5 ct/ms`, Richtungs-Veto `±0,7 ct/ms`, harte Onset-Kappe `55 ms`) und `≥ 25 ms` Intervall-Portamento für nicht-Choir-`Scale` bei `Pitch Snap < 100 %`; `MIDI Chord` und `Pitch Snap = 100 %` bleiben bit-identisch.
  - `pl_poly_engine.c`, `pl_instance.c`, `Makefile` & `scripts/ci.sh` (`WP-118` / `WP-118b`): `MIDI Tracking` ist 2-Wege (`Target Note = 0`, `Fixed Root = 1`, `Relative` entfernt); `Pitch Snap` & `Pitch Pull` (in *Voices & Mix*) wirken einheitlich über `Scale`, `MIDI Chord` und `MIDI Mono`/`Poly` (`Target Note`) mit `±0,65 st / 28 ms`-Hysterese & `±1,0 st`-Entprell-Klemme bei `< 100 %` (`100 %` bit-identisch); `uiSeq`-Seqlock in `pl_instance.c` veröffentlicht `uiF0` + `uiVoiceFactor[]` im selben Schnappschuss; `ctest` läuft standardmäßig parallel (`TEST_JOBS` / `CTEST_JOBS`, ~8 s statt 61 s).
  - `pl_voice_pool.c` (`WP-119`): Same-Note `NoteOff` → `NoteOn` Re-Attach nutzt ein sample-genaues `15 ms`-Fenster (`PL_SAME_NOTE_REATTACH_MS`, `releaseSamples`), setzt aktive Per-Voice-ADSR-Stufen (`Attack`/`Decay`/`Sustain`) und Unison-Klone ohne DSP-Reset/Humanizer-Retrigger fort, bereinigt frische `recent[]`-Geister derselben Note und bevorzugt beim Voice-Stealing in `pool_note_on_vel_ex()` strikt `PL_VOICE_RELEASING` vor `PL_VOICE_ACTIVE`.
- **Bereits vermessene und verworfene Ideen (nicht wiederholen):**
  - *Evidenz-Akkumulator (`> 1×` Beschleunigung) & Tonal-Gravitation im Scale-Harmonizer (`WP-117`-Vorabmessung):* Beschleunigung großer Sprünge (`weight = 2,0×`) verdoppelte/verdreifachte Kurz-Glitches (`< 80 ms`) auf realen Gesangs-WAVs; gedeckelte Dämpfung (`0,3..1,0×`) kostete `+6..12 ms` Lag; Tonal-Gravitation griff nur auf 2 von 45 realen Einsätzen.
  - *Audio-Freeze: Overdub-Looping, Sample-Export im Preset & Retro-Sekunden-Capture (`WP-114`):* bewusst ausgeschlossen (gehört in externe Looper/Sampler bzw. braucht wenn überhaupt Beat-Sync statt starrer Sekunden).
  - *`WP-74` Smart Auto-Engine Routing (PSOLA vs. Phase Vocoder):* obsolet seit WSOLA + Cepstrum LPC (`WP-103`/`WP-111`/`WP-112`) — die Motoren tragen heute jeweils eigenständig beide Richtungen ohne latenzkritischen Umschalter.
  - *Biquad-Allpass-Phasendispersion für WSOLA-Weichheit:* im Chor unhörbar (stattdessen `Cepstrum LPC` umgesetzt).
  - *`BACF` (Cycfi-Q 1-Bit) als Pitch-Detektor:* Oktavierung vs. Voiced-Einbruch auf 47–54 % (stattdessen `YIN Fast` & `MPM`).
  - *`I1` (Stimmlos-Lücken `> 32 ms` brücken) & `J` (1-Frame-Attack-Bestätigung):* brachen `BT2`-Legato bzw. bremsten Onsets ohne Gewinn.
  - *LPC-Synthese-Vorgriff (`t - delay + 512..1024`) & blinder Sofort-Snap am 1. Block (`WP-108` Phase 0):* Synthese-Vorgriff bricht Analyse-/Synthese-Paarigkeit (`S5-Pres-Att +4,6 dB`, `S3a +3,5 dB`); Sofort-Snap am 1. Block schnappt auf 94 % Pausenrauschen (stattdessen 75-%-Rechtsfenster + `10,7 ms`-Snap).
- **Optionale, zurückgestellte Code-Lesbarkeit (keine Dringlichkeit):** Zerlegung von `pl_lpc_synthesize`, Zusammenführung Scale/Chord-Harmony-Block und Zerlegung von `pl_instance_process` (aus `WP-105`).

---

## 4. Bekannte Dokumentations- & Test-Altlasten

- **`README.md` stellenweise veraltet:** Nennt teilweise noch einen älteren Stand (z. B. Detektion bis `1200 Hz`, P0–P8) und sollte bei Gelegenheit aktualisiert werden.
- **Optionaler Dataset-Extraktor (`-DPL_BUILD_DATASET_GEN=ON`):** `dataset_gen_extract` schlägt gegen die alte `tests/baseline/dataset_golden.csv` an (`k1 = 0,848215` vs. `0,83979`, vorbestehend vor WP-104; bei künftigem NN-Neutraining mitaktualisieren).
- **`engine_stability` (`scripts/ci.sh`, Label `slow`):** Die dokumentierte T2-Einschränkung (14–16 kHz, aktuell `1,2557 dB` vs. dokumentiert `1,2554 dB`, Schwelle unverändert) gilt als akzeptiert.
- **Pre-1.0-Audit (`AUDIT.md`, abgeschlossen/entfernt):** Vollständig abgeschlossen (Pakete A–E + Cepstrum-LPC-Flutter-Fix auf `main` gemergt; Historie in [`STATUS.md`](STATUS.md)). Bewusst zurückgestellte Folgepakete liegen oben in § 2 C (Phase-Vocoder Shared-STFT, `P1.1`-Parameter-Entflechtung).
