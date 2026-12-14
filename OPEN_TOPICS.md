# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-14 · **Branch:** `main` (reines DPF + C11, `make test` 112/112 grün, `make test-dpf` 3/3 grün) · **Version:** `0.12.0`

Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und Merge eines Features nach `main` fliegt Erledigtes hier raus — die vollständige Historie steht in [`docs/STATUS.md`](docs/STATUS.md) und [`ROADMAP.md`](ROADMAP.md).

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, pflegt Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `build-dg/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Skripte/Messprogramme nur nach `tmp/`.
- **Aktueller Vertrag:** **84 Host-Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt`, `ui_param_coverage.py` 84/84 auf DPF-UI).

---

## 2. Offene Backlog-Kandidaten

**Nächster Schritt:** Auswahl aus den offenen Kandidaten unten im neuen Chat. Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6).

1. **`Voice Character` im Phase Vocoder (`⬜`, Aufwand M — nächster geplanter Schritt):**
   - Konsistente Unterstützung des Humanizer-`Voice Character` auch im Phase Vocoder (ergänzt `WP-110`): Glottis-Tilt direkt auf den begradigten FFT-Magnituden, Luftband-Hauch (`2,0–6,5 kHz`) sowie ggf. sanfter Post-/Spektral-Grit, plus UI-Hinweis und Spectrum-Analyzer-Kurve.
2. **`WP-75` — Neural Formant Mapping: Neutraining auf Cepstrum-LPC-Features & 44,1/96-kHz-Fähigkeit (`🚧`, Aufwand M–L):**
   - Bestehende 48-kHz-NN-Formantmodelle auf dem neuen `Cepstrum LPC`-Feature-Pfad (`WP-103`/`WP-111`) neu trainieren und auf Samplerate-Unabhängigkeit (44,1 / 48 / 96 kHz) erweitern; einheitliche Cepstrum-LPC-Features (`k1..k64`) könnten WSOLA/PSOLA und Phase Vocoder (via `|1/A(ω)|`) aus einem gemeinsamen Modellformat bedienen.
3. **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L, noch nicht in `ROADMAP.md`):**
   - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt schaltbar machen: `Input 1` (z. B. E-Gitarre/Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern (`Formant Depth` regelt die Intensität; Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen beachten).
4. **Audio-Freeze / Spielbarer Vocal-Synth (`⬜`, Aufwand L):** Vokal/Ton einfrieren und unabhängig vom Live-Input per MIDI (inkl. Polyphonie) spielen. *Vorab klären:* Trigger-Workflow (UI-Toggle, Sustain-Pedal/CC64) und Dry-Signal-Verhalten.
5. **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):** Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
6. **UI-Vereinfachung / „Perform vs. Lab“-Ansicht (`⬜`, Aufwand M):** Schlanke Perform-Ansicht (~10–15 Hauptregler) neben der vollen 84-Parameter-Labor-Ansicht (ggf. nach externem Feedback).
7. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`), `WP-84` Sidechain-Anchored MIDI Chords (`⬜`), `WP-87` MPE-Unterstützung (`⬜`)
8. **Pre-1.0.0-Cleanup & Release-Vorbereitung (`⬜`, Aufwand M):**
   - Gebündeltes Aufräumpaket vor Version `1.0.0`: `WP-80` (Namenskonventionen/`SAF_`-Reste/Include-Bereinigung), optionale Code-Lesbarkeit aus `WP-105` (`pl_lpc_synthesize`, `pl_instance_process`), `README.md`-Aktualisierung, Cross-Platform-Portierung (DPF-OpenGL ohne Linux-`<GL/gl.h>`, Windows/macOS-Builds, GitHub-Actions-Release-Pipeline) und Härtung der Formant-Test-Metrik (`P2 −12 HT`, siehe `ROADMAP.md` § 6).

---

## 3. Bewusste Trade-offs, verworfene Spuren & offene Praxis-Checks

- **Noch im DAW-Praxistest zu prüfen:** `Input 2 (Sidechain)`-Detection-Sub-Tab (`WP-97`, bislang nur Unit-Tests `PD4`/`PD6`) sowie der verzögerte UI-Fenstergrößen-Restore (`a2a9dd6`).
- **Bewusste Konstanten / Trade-offs (nicht „blind“ umstellen):**
  - `pl_chord_detect.c`: Debounce (`28 ms` Settle / `45 ms` Max-Wait / `40 ms` Release-Hold) bewusst auf Spiel-Ruhe und Staccato-Brücken optimiert.
  - `pl_poly_engine.c`: `detF0`-Sofort-Snap-Schwelle `0,5 ct` mit unbedingtem `prevDetF0`-Update (feinere Schwellen lösten auf gehaltenen Tönen periodische Motor-Resets aus).
  - `pl_voice_pool.c`: Allpass-Dekorrelation (`0.22..0.88`) für bit-identische `MIDI Poly`-Referenzen unverändert.
  - `pl_pitch_detect.c`: `Bass`-Quick-Preset nutzt `-36 dBFS` `Level Gate` (Kompromiss zwischen Ausklang und Pickup-Brummen; bei sehr unruhigen Pickups `-30 dBFS`, bei langem Ausklang `-45..-54 dBFS`).
  - `pl_lpc.c` & `pl_transient_bypass.c` (`WP-108` / `WP-111`): `-46 dBFS` Pausen-Freeze (`0,005`), `512`-Sample-Snap-Verzögerung (`10,7 ms` @ 48 kHz), `14 ms / 80 ms` Attack-Glättung, paariges 75-%-Rechtsfenster (Classic LPC), fehlergesteuerte Cepstrum-LPC-Glättung (`30 → 1,5/1,0 ms`, `1,8..5,0 dB`, adaptives `1024`-Kurzfenster, `gamma 0,999`, `floor 3e-4`, Up-Pitch ohne Tieftonkappe), optionaler `+6,7 ms` Lookahead (`320` Samples @ 48 kHz), `Cue-B hfRatio > 0,45` und `850-Hz`-LowGuard (`PL_TB_LF_GUARD_CUES = 0,65`, `PL_TB_LF_CANCEL_HLD = 0,80` — engere Werte `0,40/0,38` ließen `S5-Pres-Att` „Hi“ auf `0,966` kippen).
  - `pl_poly_engine.c` & `pl_wsola.c` (`WP-112`): Mehrstimmen-Transienten-Bypass-Pegelkopplung greift strikt ab `gsum > 1,01` (1-Stimmen-Pfad `tbScale = 1,0` bit-identisch); im Kaltstart gilt `1/sqrt(gsum)` nur bei Unison-Faktoren (hält den 4-Stimmen-Akkord-Impulstest `S3b` in `staccato_dynamics` sauber über `peakVal > 0,3`). WSOLA-Unison-Phasen-Resync wartet `15` Frames (`40 ms`) auf identische Faktoren (`< 1e-5`) und blendet vor `Voice Character`/LPC über `512` Samples (`10,7 ms`) klickfrei ein.
  - `pl_voice_char.c` & `pl_humanize.c` (`WP-110`): Brust-Grit läuft über De-Emphasis → `tanh` → `2,5-kHz`-Delta-LPF → Re-Emphasis (verhindert Pre-Emphasis-Knistern); Atem liegt im Luftband `2,0–6,5 kHz`; eigener `vcRng` in `pl_humanize.c` hält `v->rng` aller bestehenden Humanizer-Tests bit-identisch. Bewusst nur auf den 4 LPC-Motoren (`Preserve` & `Flat`), nicht im `Phase Vocoder` (kein Zeitbereichs-Residuum; Nachzug als nächster Schritt geplant).
  - `sparta_pitch_shift.c` & `pl_poly_engine.c` (`WP-76`): `LowGuard`-Transienten-Bypass inkl. `WP-112`-Pegelkopplung greift jetzt für alle 5 Motoren (inkl. Phase Vocoder bei `motorDelay == fftSize`); frühe TD-Transientenverfolgung nutzt `256`-Sample-Subblöcke (`1,8×`-Flanken-Gate + `gPrevSynValid`-Warmup gegen 50-ms-Fade-in-/Vibrato-Fehltrigger), True-Time-Phase `gLastPhase[k]` + Linearphasen-Fallback (`< 1,5 %` Roh-Max) und lückenlose Magnituden-Interpolation im `Phase-Lock`-Transientenpfad (`Phase-Lock = Aus` bleibt bit-identisch).
- **Bereits vermessene und verworfene Ideen (nicht wiederholen):**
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
- **`engine_stability` (`scripts/ci.sh`, Label `slow`):** Die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Unter ASan/UBSan (`-O1`) schlagen vorbestehende Debug/`-O1`-Golden-Hash-Tests an; TSan (`PL_RACE_STRESS=1`) zeigt vorbestehende Befunde im Umfeld von `param_race`.
