# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-13 · **Branch:** `main` (nach Merge von `WP-107`, reines DPF + C11, Core+DPF 107/107 grün) · **Version:** `0.12.0`

Dieses Dokument ist der Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und lokalem Merge eines Features nach `main` wird diese Datei aktualisiert: Erledigtes fliegt raus, offene Nebenbefunde, Trade-offs und Backlog-Punkte außerhalb des Features kommen hierher.

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, profiliert/misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, aktualisiert Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert jeweils auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Messprogramme nur nach `tmp/`.
- **Host-Parameter:** **82 Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt` aktuell; `formantModel` enthält am Ende den Choice `Cepstrum LPC` an Index `PL_FNN_MODEL_COUNT + 1`; `portamentoMode` Index 58 als stufenloser Int-Slider `-1..501` mit JSON-Preset-Migration `schemaVersion 1 → 2`; `ab_null`/`latency_matrix`/`router` R3 unverändert bit-identisch; `offline_render.txt`/`instance_render.txt` in `WP-101b` gezielt für Mid-Signal-`poly_midi`/`mix_drywet` aktualisiert, Mono-Zeilen bit-identisch).

---

## 2. Offene Nebenbefunde & bewusste Trade-offs aus abgeschlossenen Paketen

### WP-107 (Vollständiger JUCE-Ausbau, DPF-Parameter-Coverage `82/82` & Aufräum-Abschluss)
- **Erledigt:** JUCE 8.0.12 restlos entfernt (`third_party/JUCE`-Submodul, `src/PluginProcessor.*`, `src/gui/*`, `tests/vst3_param_probe.cpp`, `tests/state_host_test.cpp`, `tests/data/*`, `scripts/patch_lv2_units.py`, `scripts/split_to_own_repo.sh`; netto ~−4.000 Zeilen Altlast). `CMakeLists.txt` hat `PL_WITH_DPF` als Default `ON` (`-DPL_WITH_DPF=OFF` für reinen C11-Kern); `Makefile`, `scripts/ci.sh`, `tools/build_datasets.sh` und `ml/src/pitchlab_ml/train_formant_dir.py` auf `PL_WITH_DPF` umgestellt; `tests/ui_param_coverage.py` prüft jetzt live alle `82/82` Parameter in der DPF-UI (`hosts/dpf/PitchLabDpfUI*.cpp`); `THIRD_PARTY.md` (+ DPF/ImGui), `AGENTS.md`, `README.md` und `docs/SIGNAL_PATHS.md` aktualisiert (`LICENSE` unberührt). Zusätzlich ergänzt: fehlender Hilfetext für `Attack Retrigger` in `PitchLabDpfUIHelp.cpp` (`82/82`) und binäres `pl_instance_state_save/load` für alle 7 Pitch-Modi (`0..PL_SRC_FIXED_STACK`, Test `S2d` in `tests/state_test.c`). Außerdem 41 alte `build-*`-Ordner (~4,8 GiB) aufgeräumt (`build-dg/` 21 GiB sicher erhalten). Verifiziert: `make` (`NN=1` & `NN=0`) 0 Projekt-Warnungen, `make test` **107/107 PASS**, `make test-dpf` **3/3 PASS** (ASan/UBSan), `./scripts/ci.sh --fast` PASS.

### WP-106 (`hosts/dpf` / `Makefile`, Strukturelle DPF-UI-Aufteilung & DPF-first `Makefile`)
- **Erledigt:** `hosts/dpf/PitchLabDpfUI.cpp` (5.498 Zeilen) rein strukturell in 9 fokussierte `.cpp`-Dateien plus `PitchLabDpfUIInternal.hpp` zerlegt (`hosts/dpf/CMakeLists.txt` `FILES_UI` erweitert, 0 Verhaltens-/Layout-/DSP-Änderungen); 3 vorbestehende `-Wunused`-Warnungen in `DpfVizStage.cpp` beseitigt (**0 Warnungen** in eigenen Projektquellen); `Makefile` auf DPF-first + `NN ?= 1` umgestellt (`make` / `make install` / `make uninstall` / `make test`, `NN=0` als Opt-out, JUCE-Make-Ziele entfernt, `dpf`/`install-dpf` als Aliase, `build-dg/` geschützt). Verifiziert mit `make` (`NN=1` & `NN=0`), `make install`/`uninstall` (Stage), `make test` (**108/108 PASS**), `make test-dpf` (**3/3 PASS** ASan/UBSan) und Xvfb-Smoke-Screenshots (`1140×800`, `760×640`).
- **Lokale Artefakte:** `tmp/wp106_ui/`, `tmp/wp106_nonn/`, `tmp/wp106_stage/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-105 (`pl_poly_engine` / `pl_lpc` / `pl_instance`, Klang- & bit-identische DSP-Entschlackung)
- **Erledigt:** Netto **−704 Zeilen Produktivcode** ohne jede Klang- oder Baseline-Änderung (`105/105` Core-Tests PASS, `tests/baseline/*` leerer Diff, `ui_param_coverage.py` 82/82 PASS, DPF `3/3` PASS, ASan/UBSan `8/8` + TSan `7/7` sauber): 4× kopierter LPC-Vorlauf-/Blend-Code in `pl_poly_engine.c` über `PL_PolyMotorOps` vereinheitlicht + Hauptschleife in Helfer gegliedert; in `pl_lpc.{h,c}` 10 Schutzschichten zentral dokumentiert, tote Felder/APIs (`aPrev`, `levelHold`, `pl_lpc_set_level_hold`, `pl_lpc_match_level`, `PL_LPC_TRACK_OFF_LOG2`) entfernt und gemeinsame Helfer extrahiert; in `pl_instance.c` tote Pre-WP-46-Faktorkette aus dem Audio-Thread entfernt sowie MIDI-Expr-, Key-Clear- und UI-Atomic-Reset-Duplikate gebündelt.
- **Bewusst zurückgestellt (optional später):** Reine Lesbarkeits-Zerlegung von `pl_lpc_synthesize`, Zusammenführung Scale/Chord-Harmony-Block und Zerlegung von `pl_instance_process` (ohne Dringlichkeit).

### WP-104 (`pl_lpc` / 5 Altlast-Core-Tests, 105/105 grün ohne Schwellen-Aufweichung)
- **Erledigt:** Alle 5 vorbestehenden Core-Testfehler ursächlich behoben (`ctest --test-dir build-core -L core` erstmals **105/105 PASS**; ASan/UBSan + `formant_nn`/`dpf_adapter`/`dpf_presets`/`dpf_viz` PASS; **0 neue Parameter**, **0 ms Zusatzlatenz**, sämtliche Audio-Baselines **100 % bit-identisch**):
  - `src/dsp/pl_lpc.c`: Kaltstart-Residual-Gate (`kValid == 0` → `0.0f` statt un-gewhiteter Rohdaten, beseitigt `+35..+46 dB` PSYNC-Kaltstart-IIR-Knall → `psync_mod 200 Hz sin` `3,53 → 0,06 dB`), zeitgleiche `15-ms`-Peak-Hold-Referenz `rmsInBurst` für `burstGain` (verhindert falschen Limiter-Duck auf tiefen Stimmen `70–130 Hz` → `psync_mod 100 Hz rich` `-33,4 → -42,8 dB`, `Chest Voice +7 HT` `4,27 dB` ruhiger, `Glide up` `peak 0,3580` unverändert), Vibrato-Totband `0,01 → 0,05` Okt. (`±60 ct`) in `lpc_update_gamma()` (`D9-WSOLA` `2,74/2,80 → 2,17/2,21 dB`, `crest2` halbiert; `≥ 2,3 HT` & `Cepstrum LPC` unverändert).
  - Tests: `psola_mix_test.c` & `psola_shift_test.c` tasten nun echte Ausgangsharmonische `k·f0Out` statt des fehlerhaften `20-Hz`-Rasters ab (`M2 0,0 dB`, `S3 -4,87 dB`); `package_e_test.c` (`E4-trk`) nutzt Median über `130,81/140/150 Hz` (`med|F1err| = 79,0 ct` bei `FFT=2048`).
- **Lokale Artefakte:** `tmp/wp104_phase0/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-103 (`pl_lpc` / `pl_voice_pool` / `pl_params` / `hosts/dpf`, Cepstrum LPC für weichere WSOLA-/PSOLA-Höhen)
- **Erledigt:** Neuer `Formant Model`-Eintrag **`Cepstrum LPC`** am Ende von `formantModel` (`PL_FNN_MODEL_COUNT + 1`, 0 neue Host-Parameter, 0 ms Zusatzlatenz, Live-Wechsel ohne Rebuild, `LPC Order` frei, Analyzer-Legende `Ceps-k64`). Eine einmal pro Block geteilte Log-Cepstrum-Hüllkurve (`pl_formant` → `|E_pre|²` → IRFFT → Levinson-Durbin mit mildem Pol-Schutz `0,998` statt destruktiver Global-BWE) beseitigt das `+9,8 dB`-Orgel-Stechen bei `2,8–4,2 kHz` (`CL1–CL6`, `dpf_adapter`/`dpf_presets`/`dpf_viz`/`formant_nn` inkl. ASan/UBSan PASS; Nutzer-DAW-Hörtest bestätigt deutlich weicheren Klang bei vollem Bass). `Classic LPC` (Default), NN-Modelle und alle Audio-Baselines bleiben 100 % bit-identisch; nur eine Zeile in `tests/baseline/params_golden.txt` erweitert.
- **Verworfene Spur zur Erinnerung:** Reine Biquad-Allpass-Phasendispersion (`feat/package-wp103-voice-softness`, ungemergter Alt-Branch) senkte zwar den Crest-Faktor, war aber im Live-Chor mit Humanizer praktisch unhörbar und wurde verworfen.
- **Spätere Perspektive (vertieft bei Bedarf):** Ein künftiges Neutraining der Formant-NN-Modelle auf Cepstrum-LPC-Features (`k1..k64`) könnte gleichzeitig sowohl WSOLA/PSOLA (Cepstrum LPC) als auch den Phase Vocoder (via `|1/A(ω)|`-Zielhülle) mit einem einzigen gemeinsamen Modellformat bedienen.
- **Lokale Artefakte:** `tmp/wsola_soft_eval/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-102 (`pl_chord_detect` / `pl_harmony` / `pl_instance`, Stabiler Chor-Harmonizer: MIDI-Debouncing + Overlap-Filter, Vibrato-fester Lead-Anker & Bitmask-DP Voice-Leading)
- **Erledigt:** Zeitstempel-basierter MIDI-Chord-Debouncer (`SETTLING 28 ms`, `MAX_WAIT 45 ms`, `RELEASE_HOLD 40 ms` Staccato-Brücke bei `Chord Hold = Off`, `OVERLAP_FRESH 65 ms`, `OVERLAP_CONFIRM 150 ms` inkl. `Fmaj7`-Nachzug und stillem `explicitBass`-Flag für Slash/Tiefbass ≥ 12 HT); Vibrato-/Schiefgesang-fester Lead-Anker (`100 ms` Vibrato-Filter + `±0,70 HT` Totband + `40/65 ms` Sprung-Schnellpfad + `6 s` `lead_ema`, **0 Sprünge** bis `+45 ct ±65 ct` / `±80 ct` in `MIDI Chord` & `Scale`); ereignisgesteuerter Bitmask-DP Voice-Leading-Solver auf PitchLabs Stimmfächern (`G1..D3`..`C4..F6`) mit weichem Unisono, stufenlosem `Choir Motion` (`0/50/100 %`), Bass-Gegenbewegung, Doppel-Bass-Oktavspreizung (8/12 Tonarten `12 HT`, 4/12 Unisono) und `Chord Hold = Off`-Wiedereinstieg auf unverändertem Gesangston (`C1–C11`, `H1–H28` inkl. 0 RT-Guard-Verstöße, `dpf_adapter`/`dpf_presets`/`dpf_viz` 3/3 PASS; Nutzer-Praxistest bestätigt). **0 neue Parameter** (82), **0 ms Zusatzlatenz**, alle Baselines unverändert.
- **Bewusster Trade-off (`pl_chord_detect.c`):** Die großzügigen Debounce-Konstanten (`28 ms` Settle / `45 ms` Max-Wait / `40 ms` Release-Hold) priorisieren hohe Spiel-Ruhe und Staccato-Brücken gegenüber minimaler Umschaltzeit; bei Bedarf lassen sie sich später zentral in `src/core/pl_chord_detect.c` verkleinern.
- **Lokale Artefakte:** `tmp/wp102_harmony_*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-101 (inkl. WP-101b, `pl_lpc` / `sparta_pitch_shift` / `pl_voice_pool` / `pl_poly_engine` / `DpfVizStage` / `PitchLabDpfUI`, Formant Depth & Shift, Live-Analyzer & MIDI-Poly-Onset-Anti-Click)
- **Erledigt:** Hyperbolische LPC-Kennlinie `pl_lpc_mix_curve(t)` (`α = 0,025`, MAE 3,6–4,4 % statt 43 % linear, Glättung im Regler-Raum `t`, exakte Endpunkte `0,0`/`1,0`) + `pl_lpc_reset()`-Fix (erhält `formantMix` über Resets/Preset-Loads); Phase-Vocoder-Anbindung für `Formant Depth` (dB-linear `ref·(env/ref)^mix`, `Preserve` & `Flatten`) und `Formant Shift` (`fEnd^(1 − ratio)·formantScale` in `gFormantWarpedEnv`, `Preserve`, `100/100` bit-identisch); Live-Analyzer mit grauer Quelle (`Src-k64`/`Cepstrum`), violetter Wirk-Kurve (`Target`/`NN-k64`) und halbtransparentem Multi-Voice-Formant-Korridor (`0 %` Audio-CPU, `0` neue Atomics); UI-Label `"Formant Depth"` + Ausgrauung von `"Formant Shift"` bei `Flatten`; **WP-101b:** Live-Signal-gegatete `4 ms` Halbkosinus-Eingangsblende (`PL_VOICE_IN_FADE_MS = 4.0f`, `prevFramePeak > 1e-4f`, `0 ms` Extra-Latenz, alle 5 Motoren, Kaltstart/Sample-0-Impulse bit-identisch) + fehlender `sparta_pitchShift_reset()` in `voice_reset_dsp_state()` (`FastRetrig` `4,94× → 1,08×`, `Steal` `2,26× → 0,94×`, `poly` P4 `0,3522 < 0,5`; `FDS1–FDS6`, `MO1–MO5`, `dpf_viz V1–V5` PASS; Nutzer-Praxistest bestätigt).
- **Lokale Artefakte:** `tmp/wp101*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-100 (inkl. WP-100b–d, `pl_voice_pool` / `pl_poly_engine` / `pl_poly_swap` / `pl_harmony` / `pl_instance` / `hosts/dpf`, Unison-Doubling & Voice-Fill, Glide/Target-Note-Trennung, stufenloser Portamento-Slider & Recent-Cluster-Fix)
- **Erledigt:** Neuer Parameter **`voiceUnison`** (Index 81, gesamt 82, `Off (1x)` / `2x` / `3x` / `4x` / `Fill`, `0 ms` Extra-Latenz, Default `Off (1x)` 100 % bit-identisch) für `MIDI Poly`, `MIDI Mono`, `Scale` und `MIDI Chord` inkl. Clone-First Stealing, `40 ms` Fill-Entprellung, symmetrischem Unison-/Chor-Panning, klickfreiem Mono-Legato-Takeover und Live-Abbau; `Humanize`-Attack-Snap-Fix + Trennung von `Glide` und Live-`Target Note`/`Relative`-Tracking (`0,5 ct` Snap-Schwelle, unbedingtes `prevDetF0`-Update); stufenloser quadratischer **`Portamento`**-Slider (`-1 = Off`, `0 = Overlap`, `1..500 ms = Legato`, `501 = Always`, JSON-Preset-Migration `schemaVersion 1 → 2`), Akkord-Geschwister-Schutz (`< 40 ms`), `MIDI Chord`-Pausenzählung und Jüngster-Quell-Cluster-Filter (`minSourceAge + 40 ms`) gegen `recent[]`-Geister in Akkord-Schleifen (`VU1..VU10`, `PP1..PP15` PASS; Nutzer-Praxistest bestätigt).
- **Bewusster Trade-off (`pl_poly_engine.c`, WP-100b):** Die `detF0`-Sofort-Snap-Schwelle liegt bei **`0,5 ct`** (`0,00029` relativ) mit **unbedingtem** `prevDetF0`-Update pro stimmhaftem Block — feinere Schwellen (`1e-5 Hz`) oder bedingte Updates lösten auf gehaltenen Tönen periodische Motor-Resets aus (`staccato_dynamics` `S1 2,16 dB / S2b 3,39 dB` statt `1,65 / 2,02 dB`). Extrem langsame Glissandi `< 0,5 ct/Block` laufen deshalb über die normale Glättung weiter.
- **Lokale Artefakte:** `tmp/wp100_ui/` und `tmp/wp100c_ui/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-99 (inkl. WP-99b–e, `pl_instance` / `pl_poly_engine` / `pl_humanize` / `pl_lpc` / `sparta_pitch_shift` / `hosts/dpf`, Multi-Voice Free „Fixed Stack“, Expressives Humanizing, 7-Karten-Signalkette & Hochton-LPC-Stabilität)
- **Erledigt:** Pitch-Mode `Fixed Stack` (Index 6, `0 ms` Detector-Sync) mit 8 Halbton-Slidern + `V1..V8`-Toggles + `Fill to Max Voices` + 5 Schnell-Presets + Factory-Preset `Unison Vocal Chorus` (`Voice Mix = 1/N`); Humanize strikt nach Glide (1×), klickfreies Live-Aktivieren, `Formant Spread` bis `±50 %` (quadratischer Slider), stärkerer `Onset Scoop` (`-50..-200 ct`), universeller `Attack Retrigger` (`0 = Off`, `5..200 ms`, Index 80, gesamt 81 Parameter), 16-Voice-Swarm-Canvas, 7-Karten-Signalkette mit horizontalem Scroll, Scale-Onset-Zacken-Fix, Phase-Vocoder-Höhenerhalt + Warp-Cap sowie Hochton-LPC-Stabilität (symmetrische + hochtonabhängige BWE, geglätteter `SpecWarp512`, 8-Sample-Burst-Rampe; verifiziert auf `datasets/Nicolas Vocal Glide up.wav`: Peak `1,299 → 0,449`, `0` Clips).
- **Bewusster Trade-off (`pl_voice_pool.c`):** Die Allpass-Dekorrelation (`ap_coef_for`, `0.22..0.88`) im Poly-Pool blieb unverändert, damit bestehende `MIDI Poly`-Referenzen bit-identisch bleiben (bei 16 Stimmen Unison mit `Humanize = 0 %` / `Spread = 0 %` ist sie deshalb leicht phasenverschoben statt trockengleich).
- **Lokale Artefakte:** `tmp/wp99*` und `datasets/Nicolas Vocal Glide up*.wav` (lokale Nutzer-Testaufnahmen, ungetrackt) liegen nur lokal und wurden nicht committet.

### WP-98 (`pl_humanize` / `sparta_pitch_shift` / `pl_lpc` / `hosts/dpf`, Formant-Humanizing pro Stimme & 16-Stimmen-Humanizer)
- **Erledigt:** Neuer Parameter `humanizeFormantSpread` (in WP-99c auf `0..50 %` erweitert, Default `0 %`, Index 70) mit gleichberechtigter, symmetrischer Formant-Spreizung aller 16 Stimmen (`0 ms` Zusatzlatenz, ohne Pitch-Detection) in allen 5 Klangmotoren (`gFormantWarpedEnv` im Phase Vocoder; `SpecWarp512` → Standard-SIMD-IIR in den 4 LPC-Motoren, **6,7× schneller** als 512-Tap-FIR, in WP-99e mit 25-ms-Glättung gehärtet).
- **Lokale Artefakte:** `tmp/wp98_bench*` und `tmp/wp98_ui/` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-97 (`pl_pitch_detect` / `pl_params` / `pl_instance` / `hosts/dpf`, Umschaltbare Pitch-Detektoren & getrennte Sidechain-Erkennung)
- **Erledigt:** Drei lockfrei umschaltbare Verfahren — **`YIN`** (Default, 100 % bit-identischer Bestand), **`YIN Fast`** (rückwärts verankert, ~16,5 ms schnellerer Bass-Lock, `0` rohe `Bass High Notes`-Glitches) und **`MPM`** (1-FFT Type-II-NSDF, ~30–36 % weniger Kern-CPU, `19,4 ms` Riff-Lock, `0` badFirst) — plus vollständig getrennte Input-1-/Input-2-(Sidechain-)Parameter (64 → 70), detector-bewusstes `Detector Sync = Auto` und zwei Sub-Tabs im `Detection`-Deck. `BACF` (Cycfi-Q 1-Bit) wurde nach Phase-0-Messung verworfen (`E1`-Oktavierung vs. Voiced-Einbruch auf 47–54 %).
- **Praxis-Notizen (2026-12-11):**
  - *Bass-Ausklang & `Level Gate`:* Im `Bass`-Quick-Preset steht `Level Gate` auf `-36 dBFS` (schützt vor Pickup-Brummen/Mitschwingen); bei unverstärkten oder dynamisch abklingenden Bässen kann der Ausklang nach ~1 s darunter fallen — Abhilfe ist `Level Gate` etwas absenken (z. B. `-45..-54 dBFS`) oder ein vorgeschalteter Bass-Kompressor.
  - *Sidechain live:* Der neue `Input 2 (Sidechain)`-Sub-Tab ist per Unit-Tests (`PD4`, `PD6`) abgesichert, aber vom Nutzer noch nicht live im DAW-Setup ausprobiert; eventuelle Praxis-Nachjustierungen folgen bei Bedarf.
- **Lokale Mess-Artefakte:** `tmp/wp97_*` liegen gitignoriert in `tmp/` und können jederzeit gelöscht werden.

### WP-96 / WP-96b / WP-96c (`pl_poly_engine` / `pl_pitch_detect` / `hosts/dpf`, Detector Sync, Wet Attack Swell & Bass High-Note Subharmonic Guard)
- **Erledigt:** Mode-bewusster **Detector Sync** (`Off`/`Auto`/`Manual`, Default `Off`, `0 ms` in `Free`/`Fixed Root`), optionales **Wet Attack Swell** (`0..60 ms`, `0 ms` Extra-Latenz) und `m = 2, 3, 4`-Subharmonik-Guard bis `300 Hz` im `Bass`-Profil (`Bass High Notes.wav`: **11 → 0** Glitches, `Bass Deep Slap`: `0`, `Bass Small Riff 1`: `37,5 ms` Avg; in WP-97 mit `YIN Fast` auf `22,6 ms` / `MPM` auf `19,4 ms` weiter gesenkt).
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

**Vereinbarte Reihenfolge (Nutzer, 2026-12-13):** Refactoring & JUCE-Ausbau (`WP-104`–`WP-107`) sind abgeschlossen. Als Nächstes **Punkt 1 (Formant-Attack-Sweep bei harten tiefen Einsätzen)** in einem neuen Chat. Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6):

1. **Formant-Attack-Sweep bei harten tiefen Einsätzen beheben (`⬜`, Aufwand S–M, Nutzer-Befund 2026-12-13, nächster geplanter Schritt):**
   - *Symptom:* Im Chor (z. B. `Scale C Major`, `Custom Choir` bis Sopran/`+5th`, `Humanize Off`, `Glide 0 ms`, `Formant Preserve`, unabhängig vom Formant-Modell) entsteht bei jedem druckvollen tiefen „Ahh“-Attack (`A2`, leicht knarrend) ein künstlicher Filtersweep von oben nach unten; `Beatbox Bypass` mildert ihn spürbar.
   - *Drei belegte Ursachen in `src/dsp/pl_lpc.c`:* (a) Pausen-Mikrofonrauschen (`> 1e-10`) überschreibt `kCur` laufend Richtung flach/hell, (b) der vorbereitete `snapNextEst`-Sprung nach tiefer Stille wird in `lpc_smooth_reflection()` aktuell verworfen und mit `36–50 ms` Zeitkonstante (~100–150 ms Einschwingzeit) geglättet, (c) das `2048`-Sample-Hamming-Fenster (`42,7 ms`) liegt mit seinem Schwerpunkt `~21,3 ms` hinter dem aktuellen Sample — die erste hochgepitchte Glottis-Welle trifft daher auf ein noch „offenes“ Vor-Attack-Filter.
   - *Geplanter Ansatz (erst messen, kein pauschaler Tiefpass, der Konsonanten „S/T/F“ dumpf macht):* LPC-Update-Noise-Gate/Freeze in Pausen, echter `snapNextEst` nach Stille + Prüfung Fenster-Zeitversatz (`~21 ms` Lookahead-Abgleich aus bestehender Motor-Latenz `delay`, `0 ms` Zusatzlatenz).
2. **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L, profitiert direkt von WP-101, noch nicht in `ROADMAP.md`):**
   - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt an-/abschaltbar machen.
   - *Prinzip (Source-Filter):* Hauptsignal (`Input 1`, z. B. verzerrte E-Gitarre oder Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern → Talkbox-/Vocoder-Effekt; `Formant Depth` regelt die Intensität.
   - *Wichtige Leitplanken:* Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen bei komprimierten Gitarren.
3. **Audio-Freeze / Spielbarer Vocal-Synth (`⬜`, Aufwand L):** Vokal/Ton einfrieren und unabhängig vom Live-Input per MIDI (inkl. Polyphonie) spielen (Zeitdomäne: Ringpuffer/Ping-Pong; Frequenzdomäne: Frame-Pool + HF-Phasenrandomisierung). *Vorab klären:* Trigger-Workflow (UI-Toggle, Sustain-Pedal/CC64) und Dry-Signal-Verhalten.
4. **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):** Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
5. **Piano-Roll Vertikal-Zoom / diskrete Oktav-Stufen (`⬜`, Aufwand S):** Zoom-Steuerung im `Pitch & Piano`-Tab (`DpfVizStage`), damit Gesang und Pfeifen bis C8 auf einen Blick sichtbar sind.
6. **UI-Vereinfachung / „Perform vs. Lab“-Ansicht (`⬜`, Aufwand M, Nutzer-Notiz 2026-12-12):** Mit 82 Parametern wächst die Komplexität der Oberfläche; perspektivisch (ggf. mit externem Feedback nach Open-Source-Release) eine schlanke Perform-Ansicht (~10–15 Hauptregler) neben der vollen Labor-Ansicht prüfen.
7. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`)
   - `WP-84` Sidechain-Anchored MIDI Chords (`⬜`)
   - `WP-87` MPE-Unterstützung (`⬜`)
   - `WP-74` Smart Auto-Engine Routing (`⬜`, erfordert Grundsatzentscheidung zum Latenzausgleich zwischen Motoren)
   - `WP-75` Neural Formant Mapping (`🚧`, 48-kHz-Durchstich hinter Build-Flag `PL_ENABLE_FORMANT_NN`)
   - `WP-76` Neural Transient Trigger (`⬜`)
   - `WP-80` Cleanup und Namenskonventionen (`⬜`)
8. **Cross-Platform-Portierung & GitHub-Actions-Release-Pipeline (`⬜`):** DPF-OpenGL-Einbindung ohne Linux-`<GL/gl.h>`, Windows/macOS-Kompatibilität und automatisierte Builds.
9. **Formant-Test-Metrik (`P2 −12 HT`) härten (`⬜`):** Siehe `ROADMAP.md` § 6 (Median-/Stabilitätskriterium statt Einzelwert).

---

## 4. Bekannte Dokumentations- & Test-Altlasten (identisch auf `main`)

- **`README.md` veraltet:** Enthält noch einen älteren Stand vor WP-86..WP-93 und DPF-Überarbeitung (nennt z. B. Detektion bis `1200 Hz` und P0–P8 als aktuellen Stand) und sollte bei Gelegenheit aktualisiert werden.
- **Kern- & DPF-Testsuite (`make test`):** Seit `WP-104`/`WP-107` **107/107 (100 %) grün** (`0` Projekt-Warnungen, inkl. `ui_param_coverage` `82/82` auf DPF und `state` `S2d`). Einziger vorbestehender optionaler Testfehler außerhalb des Standards: bei explizitem `-DPL_BUILD_DATASET_GEN=ON` schlägt `dataset_gen_extract` gegen die alte `tests/baseline/dataset_golden.csv` an (`k1 = 0,848215` vs. `0,83979`, vorbestehend vor WP-104; wird ggf. bei künftigem NN-Neutraining aktualisiert).
- **`scripts/ci.sh` / `engine_stability`:** `engine_stability` läuft nur am Ende von `scripts/ci.sh` (`PL_ENABLE_ENGINE_STABILITY_TEST=ON`, Label `slow`); die dokumentierte T2-Einschränkung (14–16 kHz, 1,2554 dB) gilt als akzeptiert.
- **Sanitizer-Altlasten:** Laut [`docs/STATUS.md`](docs/STATUS.md) schlagen unter ASan/UBSan (`-O1`) vorbestehende Golden-Hash-Tests unter Debug/`-O1` plus die vier Altlasten an; TSan (`PL_RACE_STRESS=1`) zeigt im WP-93-Pfad keine neuen Befunde, jedoch vorbestehende Befunde außerhalb davon (insb. im Umfeld von `param_race`).
