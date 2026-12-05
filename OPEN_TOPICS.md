# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-05 · **Branch:** `main` (nach Merge von `WP-94`) · **Version:** `0.12.0`

Dieses Dokument ist der Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und lokalem Merge eines Features nach `main` wird diese Datei aktualisiert: Erledigtes fliegt raus, offene Nebenbefunde, Trade-offs und Backlog-Punkte außerhalb des Features kommen hierher.

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, profiliert/misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, aktualisiert Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert jeweils auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Messprogramme nur nach `tmp/`.
- **Host-Parameter:** Unverändert **59 Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt` aktuell; `offline_render`/`instance_render` unverändert).

---

## 2. Offene Nebenbefunde & bewusste Trade-offs aus abgeschlossenen Paketen

### WP-93 / WP-93b (`pl_pitch_detect`, Oktav-Stabilität & Vocal-Fry-Immunität)
- **Optionaler Umschalter / Profil „Vocal-Fry-Schutz vs. Neutral/E-Bass“:** WP-93/93b löst Subharmonik-Abbrüche unter `Pitch Min` (z. B. `110 Hz + Fry` bei `Pitch Min = 61 Hz`) sowie `-1/-2/-3`-Oktav-Fry-Sprünge (`25…120 Hz`) ohne neuen Host-Parameter. Bewusste Nebenwirkung:
  - Reiner, isolierter `Pure Vocal Fry` wird häufiger als Oberton-Tonhöhe statt `unvoiced` gemeldet (`unvoiced` 80,8 % → 39,3 %), weil der Shifter eine definierte Zieltonhöhe braucht.
  - `E-Bass A2→A1` steigt von 76 ms auf 119 ms (weiter `< 150 ms`, `BT1..BT9` grün).
  - Falls künftig gewünscht, ließe sich ein umschaltbares Profil („Gesang mit Fry-Schutz“ vs. „Bass/Neutral“) als kleiner Parameter nachrüsten.
- **Verworfene Tracks zur Erinnerung:**
  - `I1` (Stimmlos-Lücken `> 32 ms` bei hohem Pegel überbrücken) scheitert an `BT2`-Legato (`160 ms > 120 ms`).
  - `J` (1-Frame-Bestätigung bei marginalem Attack) bringt auf realen Datensätzen keinen belegten Gewinn und bremst Onsets.
- **Lokale Mess-Artefakte:** `tmp/wp93_ablate*`, `tmp/wp93b/`, `tmp/pitch_probe_*`, `tmp/fry_vs_bass_probe*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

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
5. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`)
   - `WP-84` Sidechain-Anchored MIDI Chords (`⬜`)
   - `WP-87` MPE-Unterstützung (`⬜`)
   - `WP-74` Smart Auto-Engine Routing (`⬜`, erfordert Grundsatzentscheidung zum Latenzausgleich zwischen Motoren)
   - `WP-75` Neural Formant Mapping (`🚧`, 48-kHz-Durchstich hinter Build-Flag `PL_ENABLE_FORMANT_NN`)
   - `WP-76` Neural Transient Trigger (`⬜`)
   - `WP-80` Cleanup und Namenskonventionen (`⬜`)
6. **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (`⬜`):** DPF-OpenGL-Einbindung ohne Linux-`<GL/gl.h>`, Windows/macOS-Kompatibilität und automatisierte Builds.
7. **Formant-Test-Metrik (`P2 −12 HT`) härten (`⬜`):** Siehe `ROADMAP.md` § 6 (Median-/Stabilitätskriterium statt Einzelwert).
8. **JUCE-Altlasten komplett ausbauen (`⬜`, Aufwand M–L):** JUCE wird für PitchLab nicht mehr gepflegt; `third_party/JUCE`, `src/PluginProcessor.*`, `src/gui/*`, `tests/vst3_param_probe*`, CMake-/Makefile-/CI-JUCE-Pfade sauber entfernen und `README.md`/`STATUS.md`/`ROADMAP.md` auf reinen DPF-+Core-Stand umstellen.

---

## 4. Bekannte Dokumentations- & Test-Altlasten (identisch auf `main`)

- **`README.md` veraltet:** Enthält noch einen älteren Stand vor WP-86..WP-93 und DPF-Überarbeitung (nennt z. B. Detektion bis `1200 Hz` und P0–P8 als aktuellen Stand) und sollte bei Gelegenheit aktualisiert werden.
- **Vorbestehende Kern-Testfehler (`ctest --test-dir build-core -L core`):** Vier Tests schlagen unverändert schon vor WP-93 fehl (`psync_mod`, `psola_shift`, `psola_mix`, `package_e` — letzterer wegen `E4-trk FFT=2048 +7st: |F1err|=187.0 ct` vs. Schwelle `180 ct`). Schwellen **nicht** stillschweigend aufweichen.
- **`scripts/ci.sh` / `engine_stability`:** `engine_stability` läuft nur am Ende von `scripts/ci.sh` (`PL_ENABLE_ENGINE_STABILITY_TEST=ON`, Label `slow`); die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Laut [`docs/STATUS.md`](docs/STATUS.md) schlagen unter ASan/UBSan (`-O1`) vorbestehende Golden-Hash-Tests unter Debug/`-O1` plus die vier Altlasten an; TSan (`PL_RACE_STRESS=1`) zeigt im WP-93-Pfad keine neuen Befunde, jedoch vorbestehende Befunde außerhalb davon (insb. im Umfeld von `param_race`).
