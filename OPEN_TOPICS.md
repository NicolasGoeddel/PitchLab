# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-07 · **Branch:** `main` (nach Merge von `WP-95`) · **Version:** `0.12.0`

Dieses Dokument ist der Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und lokalem Merge eines Features nach `main` wird diese Datei aktualisiert: Erledigtes fliegt raus, offene Nebenbefunde, Trade-offs und Backlog-Punkte außerhalb des Features kommen hierher.

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, profiliert/misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, aktualisiert Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert jeweils auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Messprogramme nur nach `tmp/`.
- **Host-Parameter:** **61 Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt` aktuell; `offline_render`/`instance_render` unverändert bit-identisch).

---

## 2. Offene Nebenbefunde & bewusste Trade-offs aus abgeschlossenen Paketen

### WP-95 (`pl_pitch_detect` / `hosts/dpf`, Detection Profiles `Vocal`/`Bass`, Level Gate & Quick-Presets)
- **Erledigt aus WP-93/93b:** Der dort vorgemerkte Profil-Umschalter (`Vocal` vs. `Bass`) ist umgesetzt (`E-Bass A2->A1` im `Bass`-Profil wieder ~76 ms; `Vocal`-Profil behält vollen Vocal-Fry-Schutz inkl. korrigierter Goertzel-Fensterausrichtung).
- **Dokumentierte Randnotiz (`Bass D2.wav` @ `-36 dBFS`):** Auf einem sehr leisen Onset unmittelbar über dem `-36 dBFS`-Gate treten 2 Frames (~10 ms) bei `27,4 Hz` auf (`0` Frames bei `-30 dBFS`). Das `Bass`-Quick-Preset bleibt bewusst bei `-36 dBFS` für sanfte Ausklänge; Nutzer mit unruhigen Pickups können `Level Gate` auf `-30 dBFS` ziehen.
- **Nächstes Paket in Planung (`WP-96`):** Zeit-Synchronisation zwischen schnellen Motoren (WSOLA ~29 ms, PSOLA) und der Pitch Detection (~38–55 ms auf Bass) in detektorabhängigen Modi (`Target Note`, `Relative`, `Scale`, `MIDI Chord`) über zuschaltbaren **Detector Sync (Lookahead)** plus optionalen **Wet-Attack-Swell** (0 ms Extra-Latenz).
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
4. **Formant-Humanizing pro Stimme (`⬜`, Aufwand S–M, noch nicht in `ROADMAP.md`):** Leichte pro-Stimme-Spreizung der Formantverschiebung (±2–5 %) im Chor-Betrieb.
5. **Formant Depth & Shift — Kennlinie, Phase-Vocoder-Anbindung & Spectrum-Analyzer (`⬜`, Aufwand S–M, noch nicht in `ROADMAP.md`):**
   - *LPC-Kennlinie (`src/dsp/pl_lpc.c`):* `formantMix` wirkt derzeit linear auf den Polradius (`a[k] * mix^k`), wodurch sich fast die gesamte hörbare Wirkung in `95–100 %` drängt. Empfehlung: nichtlineare Kennlinie (z. B. hyperbolisch `g(t) = t / (t + α*(1 - t))` mit `α ≈ 0,015..0,02`), die den `95–100 %`-Bereich sauber auf `30–100 %` spreizt (`0 %` neutral und `100 %` Default bleiben exakt unverändert).
   - *Phase Vocoder (`src/dsp/sparta_pitch_shift.c`, `src/dsp/pl_voice_pool.c`):* `formantMix` (und `formantShift`) wirken dort bisher gar nicht; Empfehlung: `formantMix` in der Cepstrum-Hüllkurve direkt im Log-Spektrum (`logEnv * mix`, linear in dB) anbinden (und `formantShift` mitprüfen).
   - *Spectrum-Analyzer (`Spectrum & Formant`):* Die durch *Formant Depth* und *Formant Shift* veränderten Formant-Kurven auch live im Spectrum-Analyzer sichtbar machen (aktuell zeigt die Kurve keine Auswirkung dieser beiden Regler).
6. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`)
   - `WP-84` Sidechain-Anchored MIDI Chords (`⬜`)
   - `WP-87` MPE-Unterstützung (`⬜`)
   - `WP-74` Smart Auto-Engine Routing (`⬜`, erfordert Grundsatzentscheidung zum Latenzausgleich zwischen Motoren)
   - `WP-75` Neural Formant Mapping (`🚧`, 48-kHz-Durchstich hinter Build-Flag `PL_ENABLE_FORMANT_NN`)
   - `WP-76` Neural Transient Trigger (`⬜`)
   - `WP-80` Cleanup und Namenskonventionen (`⬜`)
7. **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (`⬜`):** DPF-OpenGL-Einbindung ohne Linux-`<GL/gl.h>`, Windows/macOS-Kompatibilität und automatisierte Builds.
8. **Formant-Test-Metrik (`P2 −12 HT`) härten (`⬜`):** Siehe `ROADMAP.md` § 6 (Median-/Stabilitätskriterium statt Einzelwert).
9. **JUCE-Altlasten komplett ausbauen (`⬜`, Aufwand M–L):** JUCE wird für PitchLab nicht mehr gepflegt; `third_party/JUCE`, `src/PluginProcessor.*`, `src/gui/*`, `tests/vst3_param_probe*`, CMake-/Makefile-/CI-JUCE-Pfade sauber entfernen und `README.md`/`STATUS.md`/`ROADMAP.md` auf reinen DPF-+Core-Stand umstellen.

---

## 4. Bekannte Dokumentations- & Test-Altlasten (identisch auf `main`)

- **`README.md` veraltet:** Enthält noch einen älteren Stand vor WP-86..WP-93 und DPF-Überarbeitung (nennt z. B. Detektion bis `1200 Hz` und P0–P8 als aktuellen Stand) und sollte bei Gelegenheit aktualisiert werden.
- **Vorbestehende Kern-Testfehler (`ctest --test-dir build-core -L core`):** Vier Tests schlagen unverändert schon vor WP-93 fehl (`psync_mod`, `psola_shift`, `psola_mix`, `package_e` — letzterer wegen `E4-trk FFT=2048 +7st: |F1err|=187.0 ct` vs. Schwelle `180 ct`). Schwellen **nicht** stillschweigend aufweichen.
- **`scripts/ci.sh` / `engine_stability`:** `engine_stability` läuft nur am Ende von `scripts/ci.sh` (`PL_ENABLE_ENGINE_STABILITY_TEST=ON`, Label `slow`); die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Laut [`docs/STATUS.md`](docs/STATUS.md) schlagen unter ASan/UBSan (`-O1`) vorbestehende Golden-Hash-Tests unter Debug/`-O1` plus die vier Altlasten an; TSan (`PL_RACE_STRESS=1`) zeigt im WP-93-Pfad keine neuen Befunde, jedoch vorbestehende Befunde außerhalb davon (insb. im Umfeld von `param_race`).
