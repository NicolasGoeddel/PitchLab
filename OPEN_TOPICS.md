# PitchLab — Offene Themen & Session-Übergabe

**Stand:** 2026-12-21 · **Branch:** `main` (reines DPF + C11, `make test` 116/116 grün, `make test-dpf` 3/3 grün, `./scripts/ci.sh` inkl. ASan + TSan mit `NN=1` & DPF komplett grün) · **Version:** `0.12.0`

Einstiegspunkt für jeden neuen Feature-Chat (ergänzend zu [`AGENTS.md`](AGENTS.md)). Nach Abschluss und Merge eines Features nach `main` fliegt Erledigtes hier raus — die vollständige Historie steht in [`docs/STATUS.md`](docs/STATUS.md) und [`ROADMAP.md`](ROADMAP.md).

---

## 1. Arbeitsmodus & Leitplanken

- **Rollenverteilung:** Dieser Chat analysiert, misst in `tmp/`, schreibt englische Pläne (`docs/PLAN_*.md`), reviewt, pflegt Doku (`docs/STATUS.md`, `ROADMAP.md`, `OPEN_TOPICS.md`) und mergt lokal per Fast-Forward nach `main`. **DeepSeek** implementiert auf einem Feature-Branch (`feat/...`).
- **Tabus:** Kein `git push` ohne ausdrückliche Nutzerfreigabe; kein `-march=native` / `-ffast-math`; `datasets/`, `build-dg/`, `third_party/`, `tests/baseline/*` und Xvfb `:99..:106` nicht anfassen; temporäre Skripte/Messprogramme nur nach `tmp/`.
- **Aktueller Vertrag:** **95 Host-Parameter** (`src/core/pl_params.c`, [`docs/PARAMETERS.md`](docs/PARAMETERS.md), `tests/baseline/params_golden.txt`, `ui_param_coverage.py` 95/95 auf DPF-UI).

---

## 2. Offene Backlog-Kandidaten

**Nächster Schritt:** Auswahl aus den offenen Kandidaten unten im neuen Chat. Details und Abhängigkeiten stehen in [`ROADMAP.md`](ROADMAP.md) (§ 5 und § 6).

1. **`WP-75` — Neural Formant Mapping: Neutraining auf Cepstrum-LPC-Features & 44,1/96-kHz-Fähigkeit (`🚧`, Aufwand M–L):**
   - Bestehende 48-kHz-NN-Formantmodelle auf dem neuen `Cepstrum LPC`-Feature-Pfad (`WP-103`/`WP-111`) neu trainieren und auf Samplerate-Unabhängigkeit (44,1 / 48 / 96 kHz) erweitern; einheitliche Cepstrum-LPC-Features (`k1..k64`) könnten WSOLA/PSOLA und Phase Vocoder (via `|1/A(ω)|`) aus einem gemeinsamen Modellformat bedienen.
2. **Sidechain Formant Transfer / „Digital Talkbox“ (`⬜`, Aufwand M–L, noch nicht in `ROADMAP.md`):**
   - **Pitch-** und **Formant-Übernahme** von `Input 2` (Sidechain) getrennt schaltbar machen: `Input 1` (z. B. E-Gitarre/Synth) per `Flatten` spektral glätten und mit der live aus `Input 2` (Gesang/Sprache) geschätzten LPC-/Cepstrum-Formanthülle filtern (`Formant Depth` regelt die Intensität; Bandbreiten-/Pol-Schutz und Pegel-Normierung gegen Resonanzspitzen beachten).
3. **Audio-Freeze Stufe 2 (optional, `⬜`, Aufwand M–XL):** Geparkte Erweiterungen auf Basis von `WP-114`: **Vokal-Morph** (`Slot A ↔ B` per Regler/Mod-Wheel) sowie ggf. polyphoner **3-Teile-Silben-Sampler („Ba-aaah“: Attack + Sustain-Loop + Release pro Stimme)**; zudem mögliche Kombination aus Freeze + Sidechain Formant Transfer („Digital Talkbox“).
4. **Separater Beatbox-Ausgang / Aux-Bus (`⬜`, Aufwand M):** Eigener Stereo-Ausgang nur für das per Beatbox-Bypass abgetrennte Signal (Vorstufe oder Teil von `WP-83`).
5. **UI-Vereinfachung / „Perform vs. Lab“-Ansicht (`⬜`, Aufwand M):** Schlanke Perform-Ansicht (~10–15 Hauptregler) neben der vollen 95-Parameter-Labor-Ansicht (ggf. nach externem Feedback).
6. **Weitere geplante `ROADMAP`-Pakete:**
   - `WP-83` Multi-Out pro Stimme (`⬜`), `WP-84` Sidechain-Anchored MIDI Chords (`⬜`), `WP-87` MPE-Unterstützung (`⬜`)
7. **Stimmen-, Pegel- & Live-Bleed-Robustheit + Multi-Stimmen-Evaluierungskorpus (`⬜`, Aufwand M–L, noch nicht in `ROADMAP.md`):**
   - **Gegen Overfitting auf eine Einzelstimme vor Open-Source-Release:** Breite, stimmenübergreifende Evaluierungs-Suite (z. B. Sopran > 850 Hz, Alt, Tenor, Bass, raue/kratzige Männerstimme, unterschiedliche Preamp-Pegel, Sprache und Live-Bühnen-Bleed mit Becken/Snare — z. B. über freie Datensätze wie VocalSet/NUS-48E) inkl. Offline-Metrik-/Parameter-Prüfwerkzeug.
   - **Ziel im DSP:** Schrittweise Ablösung starrer absoluter Pegel- und fester Frequenzgrenzen (z. B. `850-Hz`-LowGuard, feste `hfRatio`/`zcr`/`rmsShort`-Schwellen in `pl_pitch_detect.c` und `pl_transient_bypass.c`) durch **invariante Merkmale** (Periodizität/Harmonicity, spektrale Flachheit, `Level-Gate`-gekoppelte bzw. relative Pegelschwellen); optional simples 1-Klick-„Learn“ für das `Level Gate` im Live-Einsatz.
8. **Pre-1.0.0-Cleanup & Release-Vorbereitung (`⬜`, Aufwand M):**
   - Gebündeltes Aufräumpaket vor Version `1.0.0`: `WP-80` (Namenskonventionen/`SAF_`-Reste/Include-Bereinigung), optionale Code-Lesbarkeit aus `WP-105` (`pl_lpc_synthesize`, `pl_instance_process`), `README.md`-Aktualisierung, Cross-Platform-Portierung (DPF-OpenGL ohne Linux-`<GL/gl.h>`, Windows/macOS-Builds, GitHub-Actions-Release-Pipeline) und Härtung der Formant-Test-Metrik (`P2 −12 HT`, siehe `ROADMAP.md` § 6).
9. **Phase-Vocoder Shared-STFT-Analyse (optional nach v1.0, `⬜`, Aufwand L):**
   - In Audit Paket D (`P2.2`) bewusst zugunsten der risikoarmen 16-Slot-Bit-Reverse-Tabelle ausgeklammert: gemeinsame Vorwärts-STFT-/Formant-Analyse für alle 16 Vocoder-Stimmen (analog zu `PL_LpcShared`; hohes Eingriffsrisiko wegen Hop-Staggering, Phase-Lock und Transienten-Bypass).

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
  - `pl_pitch_detect.c`, `pl_transient_bypass.c`, `pl_wsola.c` & `pl_lpc.c` (`WP-115`): Kaltstart-Ultrakurz-Rettung nutzt `rmsShort >= 0,08` & `coldGate >= 0,85` (schont `S2b-NoFadeInDip`), Kaltstart-Oktavprüfung `> 400 Hz` (`rmsShort >= 0,04`), Vollraten-Zischlaut-Gate `hfR > 0,88 / lfR < 0,38 / zcr > 0,30` (hält `UB1b` 5-kHz-Rauschen unberührt), `Cue A` `fullRms > 0,005 && > 0,04 × slowRms` (`Cue B` bewusst unverändert wegen `S5-Pres-Att`), adaptives WSOLA-Korn strikt ab `factor < 0,40` (Rampe `0,40 → 0,28`, hält `S3a-8v` und alle Pfade `>= -15 HT` bit-identisch) und fehlergesteuerte `lpc_spec_warp`-EMA (`25 → 3 ms` über `meanDiff 0,04..0,16`) nur unter `Cepstrum LPC` (hält `WP-99e`-Glides ruhig). Die absoluten Pegel-/Frequenzgrenzen sind mittelfristig über Backlog-Punkt 8 durch invariante Merkmale abzulösen.
- **Bereits vermessene und verworfene Ideen (nicht wiederholen):**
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
- **Pre-1.0-Audit (`AUDIT.md`):**
  - **Paket A** (`docs/PLAN_AUDIT_PACKAGE_A.md`: P0.1, P0.3, P0.7, P0.9, P0.10, P1.4, P3.5), **Paket B** (`docs/PLAN_AUDIT_PACKAGE_B.md`: P0.2, P0.4, P0.6, P2.4, P3.2, P3.4), **Paket C** (`docs/PLAN_AUDIT_PACKAGE_C.md`: P0.5, P0.8, P1.2, P1.7, P2.3, P2.5, P2.6 Whistle-Teil) und **Paket D** (`docs/PLAN_AUDIT_PACKAGE_D.md`: P1.3, P1.6, P2.1, P2.2 16-Slot-Staggering, P2.6 Harmony-Teil, P2.7) sind abgeschlossen und nach `main` gemergt (`116/116` Tests inkl. `mode_switch_stress_test` & `DPF17` MIDI-Overflow, `./scripts/ci.sh` inkl. ASan + TSan mit `NN=1` & DPF grün, `0` TSan-Reports, `tests/baseline/` unverändert).
  - **Offenes Audit-Paket:** Paket E (Pre-1.0-Entschlackung & State-Vertrag: P1.5, P1.8, P3.1, P3.3).
- **Vorbestehender `make debug`-Befund (GCC 16):** `make debug` scheitert vorbestehend an einem GCC-16-AVX2-Immediate-Compilefehler in `src/dsp/pl_simd_math.c` (Release, `make test`, ASan und TSan sind davon nicht betroffen).
- **Vorbestehende Einzel-Warnungen im CI-Log:** 3 vorbestehende Warnungen in unveränderten Dateien (`tests/voice_unison_test.c`, `tests/instance_test.c`, `hosts/dpf/PitchLabDpfUIDeckHarmony.cpp`) sowie `-Wtsan` auf `atomic_thread_fence` in `src/dsp/pl_poly_swap.c:2841` (alte Diagnosefunktion; bei Gelegenheit in Paket E aufräumen).
- **Kosmetischer Test-Hinweis (`tests/dpf_adapter_test.cpp`, `DPF16`):** Im neuen Multi-Thread-Stresstest ruft der Audio-Thread alle 48 Blöcke zusätzlich `testService()` auf (unbedenklich, da `service` bereits parallel läuft; bei Gelegenheit entfernen).
