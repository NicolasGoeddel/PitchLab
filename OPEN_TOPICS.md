# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-10 · **Branch:** `main` (nach Merge von `WP-96` / `WP-96b` / `WP-96c`) · **Version:** `0.12.0`

Dieses Dokument ist der Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und lokalem Merge eines Features nach `main` wird diese Datei aktualisiert: Erledigtes fliegt raus, offene Nebenbefunde, Trade-offs und Backlog-Punkte außerhalb des Features kommen hierher.

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, profiliert/misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, aktualisiert Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert jeweils auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Messprogramme nur nach `tmp/`.
- **Host-Parameter:** **64 Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt` aktuell; `offline_render`/`instance_render` unverändert bit-identisch).

---

## 2. Offene Nebenbefunde & bewusste Trade-offs aus abgeschlossenen Paketen

### WP-96 / WP-96b / WP-96c (`pl_poly_engine` / `pl_pitch_detect` / `hosts/dpf`, Detector Sync, Wet Attack Swell & Bass High-Note Subharmonic Guard)
- **Erledigt:** Mode-bewusster **Detector Sync** (`Off`/`Auto`/`Manual`, Default `Off`, `0 ms` in `Free`/`Fixed Root`), optionales **Wet Attack Swell** (`0..60 ms`, `0 ms` Extra-Latenz) und `m = 2, 3, 4`-Subharmonik-Guard bis `300 Hz` im `Bass`-Profil (`Bass High Notes.wav`: **11 → 0** Glitches, `Bass Deep Slap`: `0`, `Bass Small Riff 1`: `37,5 ms` Avg).
- **Hörbefund & Übergabe in den nächsten Chat:** Mit `Detector Sync = Auto` sind verbleibende kurze YIN-Ausreißer beim Bass-Spielen praktisch nicht mehr hörbar; in der rohen Pitch-Anzeige bleiben punktuell noch kleine YIN-Glitches. Genau das motiviert den beschlossenen nächsten Schwerpunkt (Backlog-Punkt 4: **Umschaltbare Pitch-Detektoren** — Offline-Vergleich `MPM/NSDF`, `BACF/Cycfi-Q` und rückwärts-verankertes YIN in `tmp/`, danach wählbare Detektoren analog zu den Pitch-Motoren).
- **Lokale Mess-Artefakte:** `tmp/wp96*`, `tmp/bass_high_*`, `tmp/test_high_bass_*`, `tmp/check_*`, `tmp/deepslap_*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-95 (`pl_pitch_detect` / `hosts/dpf`, Detection Profiles `Vocal`/`Bass`, Level Gate & Quick-Presets)
- **Dokumentierte Randnotiz (`Bass D2.wav` @ `-36 dBFS`):** Auf einem sehr leisen Onset unmittelbar über dem `-36 dBFS`-Gate treten 2 Frames (~10 ms) bei `27,4 Hz` auf (`0` Frames bei `-30 dBFS`). Das `Bass`-Quick-Preset bleibt bewusst bei `-36 dBFS` für sanfte Ausklänge; Nutzer mit unruhigen Pickups können `Level Gate` auf `-30 dBFS` ziehen.
- **Lokale Mess-Artefakte:** `tmp/wp95_*`, `tmp/bass_*`, `tmp/wp93*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-93 / WP-93b (`pl_pitch_detect`, Oktav-Stabilität & Vocal-Fry-Immunität)
- **Verworfene Tracks zur Erinnerung:**
  - `I1` (Stimmlos-Lücken `> 32 ms` bei hohem Pegel überbrücken) scheitert an `BT2`-Legato (`160 ms > 120 ms`).
  - `J` (1-Frame-Bestätigung bei marginalem Attack) bringt auf realen Datensätzen keinen belegten Gewinn und bremst Onsets.
  - `Pure Vocal Fry` wird im `Vocal`-Profil bewusst häufiger als Oberton-Tonhöhe statt `unvoiced` gemeldet (`unvoiced` 80,8 % → 39,3 %), weil der Shifter eine definierte Zieltonhöhe braucht.

### WP-94 (`hosts/dpf`, DPF Preset System)
- **Nur DPF-UI (bewusster Scope):** Das Preset-System (JSON unter `$XDG_DATA_HOME/PitchLab/presets`, 6 Werk-Presets, Header-Leiste, Preset-Modal, Host-State `activePreset`) ist ausschließlich für den DPF-Adapter umgesetzt; die veraltete JUCE-UI bleibt unberührt (siehe Backlog-Punkt „JUCE-Altlasten komplett ausbauen“).
- **Test-Hinweis (`Makefile`):** `make test-dpf` führt gezielt `dpf_adapter` aus; `dpf_presets` (`tests/dpf_presets_test.cpp`) und `dpf_viz` laufen zusätzlich per `ctest` in `build-dpf-test` (bzw. unter `ctest -L core` bei `PL_WITH_DPF=ON`).
- **Lokale UI-Artefakte:** `tmp/wp94_ui/` und `tmp/wp94_xdg/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

---

## 3. Offene Backlog-Kandidaten (nächste mögliche Pakete)

Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6):

1. **Audio-Freeze / Spielbarer Vocal-Synth (`⬜`, Aufwand L):** Vokal/Ton einfrieren und unabhängig vom Live-Input per MIDI (inkl. Polyphonie) spielen (Zeitdomäne: Ringpuffer/Ping-Pong; Frequenzdomäne: Frame-Pool + HF-Phasenrandomisierung). *Vorab klären:* Trigger-Workflow (UI-Toggle, Sustain-Pedal/CC64) und Dry-Signal-Verhalten.
2. **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):** Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
3. **Piano-Roll Vertikal-Zoom / diskrete Oktav-Stufen (`⬜`, Aufwand S):** Zoom-Steuerung im `Pitch & Piano`-Tab (`DpfVizStage`), damit Gesang und Pfeifen bis C8 auf einen Blick sichtbar sind.
4. **Umschaltbare Pitch-Detektoren (YIN / MPM-NSDF / BACF) (`⬜`, Aufwand M–L, fester Beschluss — nächster Chat!):**
   - Analog zu den wählbaren Pitch-Motoren (WSOLA, PSOLA, Phase Vocoder, …) soll PitchLab künftig mehrere auswählbare **Pitch-Detektoren** anbieten (eigener Detektor-Slot / Umschalter im Detection-Deck), damit je nach Instrument (E-Bass, E-Gitarre, Gesang, Pfeifen) der physikalisch beste Detektor gewählt werden kann.
   - **Geplanter Einstieg im nächsten Chat (erst isolierte Offline-Evaluierung in `tmp/` gegen alle 12 Bass-WAVs inkl. `Bass High Notes.wav`, `Bass Small Riff 1.wav`, `Bass Deep Slap.wav`, plus Vocal/Whistle-Regression):**
     1. **MPM (McLeod Pitch Method / NSDF):** Energie-normierte Autokorrelation (`2·r(τ)/(E0+Eτ)`) auf der bestehenden SIMD-Real-FFT mit relativem Key-Maximum-Peak-Picking (erste starke Periode statt fester CMNDF-Schwelle — löst Attack-Pegelrampen konstruktiv).
     2. **BACF (Bitstream Autocorrelation — Cycfi-Q-Ansatz):** Peak-gefilterter 1-Bit-Bitstream + `XOR`/`POPCNT`-Autokorrelation (sehr niedrige CPU-Last und potenziell deutlich geringere Latenz bei Zupfinstrumenten; besonders auf schwachen Grundton bei `B0`/`E1` und `Deep Slap` prüfen).
     3. **YIN-Fenster-Optimierung:** Vergleich mit rückwärts am neuesten Sample verankertem YIN (`w[tauMax..]` als Basis) und früherer Nutzung des vorhandenen Ultrakurz-Fensters ab ~120 Hz.
   - **Bewertungskriterien vor Kern-Integration:** Anschlag-Glitches, mittlere Detektionslatenz (ms) auf tiefen und hohen Lagen, Stabilität im leisen Ausklang (`Bass Deep Slap`), Verhalten bei schwachem Grundton (`B0`/`E1`) sowie CPU-Aufwand.
5. **Multi-Voice Free („Fixed Stack“) & Unison-Chorus (`⬜`, Aufwand M, noch nicht in `ROADMAP.md`):**
   - Neuer Pitch-Mode ohne Pitch-Detection-Abhängigkeit (0 ms Sync-Delay, ideal auch für E-Bass): bis zu `Max Voices` (1–8) Stimmen mit jeweils frei wählbarem ganzzahligem Halbton-Offset (`-24..+24 st`, auch mehrfach derselbe Offset möglich, z. B. `+7 / +12 / +24` als Octaver/Power-Stack).
   - **Synergie Unison-Chorus:** Alle Stimmen auf `0 st` (`Unison`) + bestehender **Humanizer** (Timing, Pitch-Drift, Dynamics) + **Stereo Spread** + **Formant-Humanizing pro Stimme** (±2–5 % Formant-Spreizung) ergeben direkt einen organischen Multi-Voice-Chorus/Doubler.
   - *UI-Vorschlag:* Im `Harmony`-Tab statt Tonart/Skala eine kompakte 8-Slot-Offset-Leiste (analog `HARMONY_SLOT_1..8`) plus 4 Kurz-Presets (`Unison/Chorus`, `Octaver`, `Power Stack`, `Organ`).
6. **Formant-Humanizing pro Stimme (`⬜`, Aufwand S–M, noch nicht in `ROADMAP.md`):** Leichte pro-Stimme-Spreizung der Formantverschiebung (±2–5 %) im Chor- und Unison-Chorus-Betrieb (ideal kombinierbar mit Punkt 5).
7. **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L, noch nicht in `ROADMAP.md`):**
   - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt an-/abschaltbar machen.
   - *Prinzip (Source-Filter):* Hauptsignal (`Input 1`, z. B. verzerrte E-Gitarre oder Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern → Talkbox-/Vocoder-Effekt; `Formant Depth` regelt die Intensität.
   - *Wichtige Leitplanken:* Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen bei komprimierten Gitarren; profitiert direkt von Punkt 8 (*Formant Depth & Shift* Kennlinie + Vocoder-Anbindung).
8. **Formant Depth & Shift — Kennlinie, Phase-Vocoder-Anbindung & Spectrum-Analyzer (`⬜`, Aufwand S–M, noch nicht in `ROADMAP.md`):**
   - *LPC-Kennlinie (`src/dsp/pl_lpc.c`):* `formantMix` wirkt derzeit linear auf den Polradius (`a[k] * mix^k`), wodurch sich fast die gesamte hörbare Wirkung in `95–100 %` drängt. Empfehlung: nichtlineare Kennlinie (z. B. hyperbolisch `g(t) = t / (t + α*(1 - t))` mit `α ≈ 0,015..0,02`), die den `95–100 %`-Bereich sauber auf `30–100 %` spreizt (`0 %` neutral und `100 %` Default bleiben exakt unverändert).
   - *Phase Vocoder (`src/dsp/sparta_pitch_shift.c`, `src/dsp/pl_voice_pool.c`):* `formantMix` (und `formantShift`) wirken dort bisher gar nicht; Empfehlung: `formantMix` in der Cepstrum-Hüllkurve direkt im Log-Spektrum (`logEnv * mix`, linear in dB) anbinden (und `formantShift` mitprüfen).
   - *Spectrum-Analyzer (`Spectrum & Formant`):* Die durch *Formant Depth* und *Formant Shift* veränderten Formant-Kurven auch live im Spectrum-Analyzer sichtbar machen (aktuell zeigt die Kurve keine Auswirkung dieser beiden Regler).
9. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`)
   - `WP-84` Sidechain-Anchored MIDI Chords (`⬜`)
   - `WP-87` MPE-Unterstützung (`⬜`)
   - `WP-74` Smart Auto-Engine Routing (`⬜`, erfordert Grundsatzentscheidung zum Latenzausgleich zwischen Motoren)
   - `WP-75` Neural Formant Mapping (`🚧`, 48-kHz-Durchstich hinter Build-Flag `PL_ENABLE_FORMANT_NN`)
   - `WP-76` Neural Transient Trigger (`⬜`)
   - `WP-80` Cleanup und Namenskonventionen (`⬜`)
10. **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (`⬜`):** DPF-OpenGL-Einbindung ohne Linux-`<GL/gl.h>`, Windows/macOS-Kompatibilität und automatisierte Builds.
11. **Formant-Test-Metrik (`P2 −12 HT`) härten (`⬜`):** Siehe `ROADMAP.md` § 6 (Median-/Stabilitätskriterium statt Einzelwert).
12. **JUCE-Altlasten komplett ausbauen (`⬜`, Aufwand M–L):** JUCE wird für PitchLab nicht mehr gepflegt; `third_party/JUCE`, `src/PluginProcessor.*`, `src/gui/*`, `tests/vst3_param_probe*`, CMake-/Makefile-/CI-JUCE-Pfade sauber entfernen und `README.md`/`STATUS.md`/`ROADMAP.md` auf reinen DPF-+Core-Stand umstellen.

---

## 4. Bekannte Dokumentations- & Test-Altlasten (identisch auf `main`)

- **`README.md` veraltet:** Enthält noch einen älteren Stand vor WP-86..WP-93 und DPF-Überarbeitung (nennt z. B. Detektion bis `1200 Hz` und P0–P8 als aktuellen Stand) und sollte bei Gelegenheit aktualisiert werden.
- **Vorbestehende Kern-Testfehler (`ctest --test-dir build-core -L core`):** Vier Tests schlagen unverändert schon vor WP-93 fehl (`psync_mod`, `psola_shift`, `psola_mix`, `package_e` — letzterer wegen `E4-trk FFT=2048 +7st: |F1err|=187.0 ct` vs. Schwelle `180 ct`). Schwellen **nicht** stillschweigend aufweichen.
- **`scripts/ci.sh` / `engine_stability`:** `engine_stability` läuft nur am Ende von `scripts/ci.sh` (`PL_ENABLE_ENGINE_STABILITY_TEST=ON`, Label `slow`); die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Laut [`docs/STATUS.md`](docs/STATUS.md) schlagen unter ASan/UBSan (`-O1`) vorbestehende Golden-Hash-Tests unter Debug/`-O1` plus die vier Altlasten an; TSan (`PL_RACE_STRESS=1`) zeigt im WP-93-Pfad keine neuen Befunde, jedoch vorbestehende Befunde außerhalb davon (insb. im Umfeld von `param_race`).
