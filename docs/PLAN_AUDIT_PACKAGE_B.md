# PLAN — Audit Paket B: RT-Safety, Thread-Grenze & TSan-Clean

**Quelle:** [AUDIT.md](../AUDIT.md) — Paket B (P0.2, P0.4, P0.6, P2.4, P3.2, P3.4)  
**Ziel:** Alle Use-After-Free-Gefahren und C11/C++17-Data-Races an der Thread-Grenze schließen, die Swap-Priming-Zeitlücke (~85–173 ms) sowie das `retired`-Memory-Leak beheben, `-Wall -Wextra` für alle eigenen Targets aktivieren und `scripts/ci.sh` inkl. **ASan + TSan** (auch mit `NN=1` & `dpf_adapter`) wieder hart als grünes Pflicht-Gate herstellen.  
**Geschätzter Aufwand:** M–L · **Regressionsrisiko:** Mittel  
**Entschiedene Design-Optionen:** 1A (`2× Block` Catch-Up-Priming), 2A (Seqlock-`srcK` + NN-Diagnosezustand im langlebigen `PL_PolySwap`), 3A (sauberer Spiegel-/Generation-Schnitt ohne P1.1-Großumbau), 4 (kein Stereo-Limiter-Umbau → Golden-Referenzen bleiben bit-identisch), 5 (volles Sanitizer-Gate inkl. `NN=1` & DPF).

---

## 0. Strikte Abgrenzung (Scope-Lock)

In diesem Paket werden **ausschließlich** die unten definierten Aufgaben **B1 bis B7** umgesetzt.

**Ausdrücklich NICHT Teil von Paket B (bleibt für Paket C–E):**
- Kein P1.1-Großumbau (kein Entfernen der C-API `pl_poly_swap_set_*`, kein Zerlegen von `pl_instance_process`)
- Keine Stereo-Limiter-Kopplung in `pl_mix.c` (hält alle Stereo-Tests & Golden-Referenzen bit-identisch)
- Keine Änderungen an `pl_formant.c`, `pl_lpc.c`-96-kHz-Skalierung, `pl_beatbox_sep.c`, `pl_pitch_detect.c`, `pl_freeze.c`, `pl_psync.c`, `pl_wsola.c`, `pl_harmony.c` (Paket C/D)
- Kein Entfernen toter Dateien (`pl_factor_*`, `pitch_shifter_codec.c`, `pl_output_gate.c`, Paket E)
- Keine Änderungen an Golden-/Referenzdateien (`tests/baseline/*`) und keine Anpassung der akzeptierten `T2`-Schwelle in `engine_stability`
- Kein `git push`, kein Version-Bump

**Invariante:** Alle Release-Tests (`make test`, `make test-dpf`, `make`) und alle `-O3`-Golden-/A/B-Null-Referenzen bleiben **ohne Referenz-Update** grün.

---

## B1 — Use-After-Free auf `PL_PolySwap::active` & `pending` schließen + Seqlock-Diagnose (P0.2)

### Problem
1. Dutzende Setter und Getter in `src/dsp/pl_poly_swap.c` laden `PL_POLY_ACTIVE_LOAD(s)` (oder `s->pending` mit `memory_order_relaxed` in `:938`, `:1307`, `:1324`) und dereferenzieren `PL_PolyEngine*` aus dem Host-/Control-/UI-Thread, während der Audio-Thread nach einem 15-ms-Crossfade `active` in `retired` legt und `collect_garbage()` / `prepare()` die Engine per `free()` zerstört.
2. `pl_poly_swap_get_formant_diag()` / `compute_formant_nn_diag()` greifen auf dem UI-Thread direkt auf `active->pool->lpcShared` und `active->pool->diagNn` zu (UAF bei Swap/`sampleRateChanged()` + Data Race).
3. `~PitchLabDpfPlugin()` (`hosts/dpf/PitchLabDpfPlugin.cpp:181-191`) ruft `pl_instance_destroy(&instance)` **vor** `bridge.bind(nullptr)` auf.

### Umsetzung
1. **Destruktor-Reihenfolge (`hosts/dpf/PitchLabDpfPlugin.cpp`):**
   - `bridge.bind(nullptr);` als **ersten** Schritt in `~PitchLabDpfPlugin()` (vor `stopServiceThread()`, `releaseCore()`, `pl_instance_destroy(&instance)`), mit `memory_order_release` in `DpfTelemetryBridge::bind()` und `memory_order_acquire` in `DpfTelemetryBridge::instance()`.
2. **Strikte Zeiger-Hoheit in `src/dsp/pl_poly_swap.c`:**
   - **Keine** Funktion, die vom Host-, Control-, Service- oder UI-Thread aufgerufen werden darf, dereferenziert jemals `s->active` oder `s->pending`.
   - **`s->pending`-Dereferenzierungen komplett entfernen:**
     - In `pl_poly_swap_set_detected_f0_ex()` (`:938`), `pl_poly_swap_set_env_adsr()` (`:1307`), `pl_poly_swap_set_harmony_env_enabled()` (`:1324`) **niemals** `s->pending` laden/schreiben. Eine aus `pending` übernommene Engine erbt alle aktuellen Spiegel beim Aktivieren / beim Priming im Audio-Thread.
   - **Latenz ohne `active`-Zugriff:**
     - Neues `_Atomic int cachedLatency;` in `struct PL_PolySwap`.
     - Geschrieben am Ende von `pl_poly_swap_prepare()` (aus der neu gebauten Start-Engine) und im Audio-Thread direkt beim Aktivieren der geprimten Engine (mit `memory_order_release`).
     - `pl_poly_swap_get_latency()` liest ausschließlich `atomic_load_explicit(&s->cachedLatency, memory_order_acquire)` (Fallback: `pl_latency_samples(activeFft)` vor `prepare()`).
3. **Seqlock-Telemetrie-Snapshot in `PL_PolySwap` (Option 2A):**
   - Neues Seqlock-Struct `PL_PolySwapDiag` innerhalb `struct PL_PolySwap` mit:
     - `_Atomic uint32_t seq;` (ungerade = Schreibvorgang läuft, gerade = konsistent; analog zu `uiWaveSeq` in `pl_instance.c:4582-4599`).
     - Alle Nutzfelder im Snapshot als **`_Atomic`** (`_Atomic int`, `_Atomic float`, `_Atomic long long`, `_Atomic unsigned long long`) abgelegt und per `relaxed` unter dem Seqlock (`acquire`/`release` + `atomic_thread_fence`) gelesen/geschrieben → **100 % TSan-clean** ohne Datenrennen nach C11-Speichermodell.
     - Enthaltene Daten: `activeVoices`, `voiceNote[PL_MAX_VOICES]`, `voiceState[PL_MAX_VOICES]`, `voiceFactor[PL_MAX_VOICES]`, `voiceSmoothedFactor[PL_MAX_VOICES]`, `voiceBurstGain[PL_MAX_VOICES]`, `lastWetRms`, `bbHarmRms`, `bbPercRms`, `agcGain`, `tbEnvPeak`, Humanize-Arrays (`humCents[8]`, `humDelayMs[8]`, `humFormantPct[8]`, `humGain[8]`), `PL_PolyVoiceCounters` (`voicesProcessed`, `voicesSkippedIdle`, `voicePrimeBlocks`, `voiceFrames`) sowie **Formant-Quell-Diagnose** (`srcK[PL_LPC_ORDER]`, `nSrcK`, `formantFactor`, `lpcTime`, `lpcActive`, `formantModel`, `diagNnVoiced`, `sampleRate`).
   - Der Audio-Thread aktualisiert den Snapshot am Ende von `pl_poly_swap_process()` (sowie nach `prepare()`/`reset()` und bei Bedarf für Stimmen-Zustände direkt nach Audio-Thread-`note_on`/`note_off`/`all_notes_off`/`hold_note`/`release_hold`/`set_harmony_voices`/`clear_harmony_voices`, damit sofortige Abfragen im selben Block konsistent bleiben).
   - Alle Diagnose-Getter (`active_voices`, `voice_note`, `voice_state`, `voice_factor`, `voice_smoothed_factor`, `last_wet_rms`, `bb_harm_rms`, `bb_perc_rms`, `agc_gain`, `tb_env_peak`, `voice_burst_gain`, `get_humanize_telemetry`, `get_counters`, `get_formant_src_diag`) lesen **ausschließlich** aus dem Seqlock-Snapshot (kein `PL_POLY_ACTIVE_LOAD`).
4. **Formant-NN-Diagnose im langlebigen `PL_PolySwap` (Option 2A):**
   - `diagNn`, `diagNnInit`, `diagNnTime`, `diagNnBlend` (unter `#if PL_ENABLE_FORMANT_NN`) in `PL_PolySwap` halten (geschützt durch eine leichte Serialisierung nur für den UI-/Diagnose-Aufrufer bzw. rein UI-Thread-gebunden, niemals vom Audio-Thread angefasst; Lebensdauer = Lebensdauer von `PL_PolySwap`, unabhängig von Engine-Swaps/`prepare()`).
   - `pl_poly_swap_get_formant_diag()` und `pl_poly_swap_compute_formant_nn_diag()` lesen `srcK`/Metadaten aus dem Seqlock-Snapshot und rechnen NN-Vorhersage auf dem `PL_PolySwap`-eigenen `diagNn` — **ohne** jemals `active` oder `PL_VoicePool` zu berühren.
   - *(Hinweis: Direkt-C-Tests wie `package_c_test` / `package_d_test`, die `pl_poly_engine_get_formant_diag` direkt auf einer einzelnen `PL_PolyEngine` aufrufen, behalten ihre bisherige Funktion unverändert.)*

### Akzeptanzkriterium
- Kein einziger Fremd-Thread-Setter oder Diagnose-Getter in `pl_poly_swap.c` dereferenziert `s->active` oder `s->pending`.
- Paralleler Stresstest (`process()` + kontinuierliche Motor-/FFT-Swaps + `get_formant_diag()` + `get_latency()` + `get_counters()` + `prepare()`) läuft unter ASan **und** TSan ohne UAF und ohne Data Race.

---

## B2 — C11/C++17 Data Races schließen (P0.4, Option 3A)

### Problem
1. **Nicht-atomare Engine-/VoicePool-Felder:** `pl_poly_swap_set_*` schreibt vom Host-/Control-Thread direkt in `active` (`glideMs`, `portamentoMode`, `spread`, `phaseLock`, `formantMode`, `formantModel`, `formantShift`, `formantMix`, `lpcOrder`, `humanize`, `envAdsr`, `harmonyEnvEnabled`, `maxVoices`, `mixMode`, `dryWet`, `refMode`, `choirBass/Air`, `unisonMode`, `velocityDepth`, `modDepthCents`, `aftertouchMode`, `modWheel`, `channelPressure`, `gateOverride`, `voiceCeiling`, `pitchOffsetSemis`, `wetAttackSwellMs`, `detectorDriven`), während der Audio-Thread diese Felder liest/mutiert (inkl. `formantWarm`/`directWarm` in `pl_voice_pool.c:1368-1388`).
2. **`src/midi/pl_bend.c:44-45`:** `pl_bend_set_range(..., 0)` schreibt nicht-atomar `b->curSemis = 0.0f` parallel zu `pl_bend_advance()`.
3. **`src/core/pl_instance.c:1525-1541, 1831-1847` (`pl_instance_resync` / `state_load`):** Überschreibt direkt `s->block` (Audio-Thread-Eigentum) parallel zu `pl_instance_begin_block()`.
4. **`hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`:** `sampleRate`, `maxBlock`, `prepared` und `dspLoadSmoothed_` sind nicht-atomar zwischen Host-/Service-/UI- und Audio-Thread geteilt.
5. **`hosts/dpf/DpfTelemetryBridge.hpp`:** `ringIn`/`ringOut` werden ohne Überhol-Prüfung/Atomics gelesen (TSan-Data-Race) und `uint32_t writePos` läuft nach ~6–12 h über.

### Umsetzung
1. **Single-Writer-Spiegel in `src/dsp/pl_poly_swap.c`:**
   - Alle Laufzeit-Setter `pl_poly_swap_set_*` schreiben **ausschließlich** in ihre atomaren Spiegelfelder in `PL_PolySwap` und inkrementieren `_Atomic uint32_t paramGen` (`memory_order_release`).
   - Neue Audio-Thread-Hilfsfunktion `swap_sync_params(PL_PolySwap* s, PL_PolyEngine* e, uint32_t* seenGen)`:
     - Prüft `gen = atomic_load_explicit(&s->paramGen, memory_order_acquire)`. Nur wenn `gen != *seenGen`, wendet sie die atomaren Spiegel per `apply_params(s, e)` an und setzt `*seenGen = gen` (im Steady-State 1 atomarer Load = ~0 ns Overhead!).
     - Aufgerufen am Blockanfang von `pl_poly_swap_process()` für `active` (und `fading`, falls aktiv), direkt nach Aktivierung einer neuen Engine (erzwingt Sync), **und** zu Beginn der Audio-Thread-Trigger-Funktionen (`note_on`, `note_takeover_vel`, `hold_note`, `set_harmony_voices`, `snap_factors`, `retrigger_harmony_slots`), damit innerhalb eines Blocks vom Audio-Thread gesetzte Werte (z. B. `set_pitch_offset_semitones` vor `snap_factors`, `set_glide_ms` in Harmony-Modi) sofort vor dem Trigger wirken.
   - `pl_poly_swap_set_dry_wet`, `set_glide_ms`, `set_formant_mode`, `set_humanize`, `set_env_adsr` usw. sind damit zu 100 % data-race- und UAF-frei.
2. **`src/midi/pl_bend.c`:**
   - Zeilen 43–45 (`if (PL_BEND_LOAD_RLX(&b->bendRange) == 0) b->curSemis = 0.0f;`) entfernen.
   - `pl_bend_advance()` setzt `b->curSemis = 0.0f` bereits im Audio-Thread bei `bendRange <= 0` (`:71-74`).
   - In `pl_bend_get_semis()` ergänzen: `if (PL_BEND_LOAD_RLX(&b->bendRange) <= 0) return 0.0f;`, damit auch direkte Abfragen ohne vorheriges `advance()` sofort `0.0f` liefern.
3. **`src/core/pl_instance.c` (`resync` / `state_load` vs. `s->block`):**
   - `store_initial()` trennen in:
     - `store_initial_prepare()` (nur in `pl_instance_prepare()`, wenn kein Audio läuft — darf `s->block` initialisieren), und
     - `store_resync_params()` (in `pl_instance_resync()` / `pl_instance_state_load()`): schreibt **nur** die atomaren `s->param[]` und erhöht ein `_Atomic uint32_t resyncSeq` (`memory_order_release`).
   - `s->block` bleibt strikt Audio-Thread-Eigentum: `pl_instance_begin_block()` merkt sich `s->seenResyncSeq`; falls `pl_instance_process()` ohne zwischenzeitliches `begin_block()` läuft und `resyncSeq != seenResyncSeq`, übernimmt der Audio-Thread die Werte aus `s->param[]` in `s->block`.
   - Zusätzlich `s->prepared` und `s->polyPrepared` als `_Atomic int` führen (gelesen von `pl_instance_state_get()` / `pending_*()` / `service()`).
   - Alle weiteren Control-Thread-Setter in `apply_parameter()` (`pl_pitch_detect_set*`, `pl_midi_out_set*`, `pl_freeze_*`) im Zuge der TSan-Verifikation mitprüfen und verbleibende nicht-atomare Felder (falls TSan welche meldet) atomar absichern.
4. **`hosts/dpf/PitchLabDpfPlugin.{hpp,cpp}`:**
   - `sampleRate` → `std::atomic<double> sampleRate{48000.0};`
   - `maxBlock` → `std::atomic<uint32_t> maxBlock{512u};`
   - `prepared` → `std::atomic<bool> prepared{false};`
   - `dspLoadSmoothed_` bleibt strikt Audio-Thread-eigen; `activate()`/`sampleRateChanged()` setzen nur ein `std::atomic<bool> dspLoadReset_{true};`, das `run()` beim nächsten Block mit `exchange(false)` übernimmt und dann `dspLoadSmoothed_ = 0.0f` setzt.
5. **`hosts/dpf/DpfTelemetryBridge.hpp`:**
   - `writePos` von `std::atomic<uint32_t>` auf **`std::atomic<uint64_t>`** umstellen (`writePosition()` gibt `uint64_t` zurück; alle Aufrufer wie `DpfVizStage` auf `uint64_t` anpassen).
   - `ringIn` und `ringOut` als `std::atomic<float>` (relaxed store/load) **plus** konsistente Seqlock-/Cursor-Prüfung in `copyRecent()`:
     - `copyRecent()` liest `w1 = writePos.load(acquire)`, kopiert `[w1 - margin - n .. w1 - margin)` mit `relaxed`, führt `atomic_thread_fence(acquire)` aus und prüft `w2 = writePos.load(acquire)`: falls `(w2 - w1) >= kRingCapacity - margin - n` (Schreiber hat Leser überholt), erneut versuchen (max. 4 Versuche, sonst `return 0`).
     - In `pushAnalysisIn`/`pushAnalysisOut`: `uint64_t` Indexmaske `(w + i) & (kRingCapacity - 1u)` (da `kRingCapacity = 1u << 16` Zweierpotenz ist).

### Akzeptanzkriterium
- `param_race` (erweitert auf alle 7 Modi + Freeze + Formant-Diag + `state_load`) und ein neuer Multi-Thread-Test in `dpf_adapter` melden unter **TSan (`PL_RACE_STRESS=1`) exakt 0 Data Races**.

---

## B3 — Swap-Priming-Zeitlücke & `retired`-Memory-Leak beheben (P0.6, Option 1A)

### Problem
1. **Zeitlücke (~85–173 ms):** `begin_priming()` merkt sich `primeBaseAbs = histAbs - need`; `prime_step()` füttert pro Callback höchstens `1× block`, während die Echtzeit ebenfalls um `1× block` weiterläuft. Nach `need` Samples steht die neue Engine bei `histAbs_0`, die Gegenwart aber bei `histAbs_0 + need` → beim Crossfade-Start werden `need` Samples Eingangsaudio übersprungen.
2. **Zu kleiner Historie-Ring bei 96 kHz:** `PL_SWAP_HIST_LEN` ist fest `16640` — bei 96 kHz + 16384-FFT/Sync/Beatbox/Lookahead überschreibt `hist_push()` benötigte Priming-Samples.
3. **Memory-Leak bei schnellen Swaps:** `atomic_store_explicit(&s->retired, s->fading, ...)` (`pl_poly_swap.c:2304`) überschreibt einen noch nicht von `collect_garbage()` geleerten Slot → komplette `PL_PolyEngine` (mehrere MB) wird dauerhaft geleakt.

### Umsetzung
1. **Dynamische Historie-Länge (`src/dsp/pl_poly_swap.c`):**
   - `int histLen;` im `PL_PolySwap`-Struct (statt konstantem `PL_SWAP_HIST_LEN`).
   - In `pl_poly_swap_prepare()`: `histLen` großzügig genug für alle Motoren/Optionen bei `sampleRate` bemessen: mindestens `PL_POLY_FRAME_SIZE + 16384 + (int)(0.10 * sampleRate) + maxBlock + 2048` (z. B. bei 48 kHz ~24k, bei 96 kHz ~32k Samples → ~256 KB für Stereo, einmalig in `prepare()` allokiert).
   - Alle Modulo-/Wrap-Stellen in `hist_get()`, `hist_push()`, `pl_poly_swap_reset()` auf `s->histLen` umstellen.
2. **Catch-Up-Priming mit `2× Block` Budget (Option 1A):**
   - Statt festem `primeRemaining = need` arbeitet `PL_PolySwap` mit einem laufenden Cursor `long long primeCursorAbs`:
     - In `begin_priming()`: `primeCursorAbs = s->histAbs - need;` (wobei `need = min(engineLatency, s->histCount)`).
     - In `pl_poly_swap_process()`:
       - Zuerst `hist_push(s, in, nCh, nSamples)`? **Achtung Reihenfolge!** Wenn `prime_step()` **vor** `hist_push()` läuft, soll `primeCursorAbs` bis exakt `s->histAbs` (Stand vor aktuellem Block) aufholen, damit die neue Engine anschließend exakt denselben aktuellen Block `in[0..nSamples)` verarbeitet wie `fading`!
       - In `prime_step(s, budget)` ist `remaining = s->histAbs - s->primeCursorAbs` (Anzahl Samples, die die neue Engine noch hinter der Gegenwart zurückliegt).
       - Budget pro Callback: **`2 * min(nSamples, s->maxBlock)`** (in max. zwei `maxBlock`-Häppchen über `scratchB`/`scratchA`, damit `scratchA`/`scratchB` nicht vergrößert werden müssen!).
       - Pro Callback rückt `primeCursorAbs` um bis zu `2 * nSamples` vor, während `histAbs` im selben Callback (durch `hist_push`) um `nSamples` vorrückt → der Rückstand `histAbs - primeCursorAbs` schrumpft in jedem Callback um `nSamples`, bis `primeCursorAbs == s->histAbs` (Rückstand = **0 Samples**!).
       - `s->primeRemaining = (int)(s->histAbs - s->primeCursorAbs);` und `s->lastPrimeChunk` zählt die tatsächlich in diesem Callback geprimten Samples (`<= 2 * nSamples`).
       - Sobald `primeCursorAbs >= s->histAbs`: Aktivierung + Start des 15-ms-Crossfades — **exakt sample-lückenlos an der Gegenwart**!
   - **Bestehende Priming-Tests anpassen:**
     - `tests/poly_reinit_test.c` (`R1`): Budget-Check auf `chunk <= 2 * block`, Gesamtsumme `sum >= need` und `rem == 0` bei Aktivierung, **plus** neuer Testfall für lückenlose Zeitkontinuität über den Swap (Impuls/Rampensignal: kein 85-ms-Zeitsprung vor/nach Crossfade!).
     - `tests/reconfigure_load_test.c`: Strukturelle Assertion von `lp > block` auf `lp > 2 * block` anpassen und im Kommentar dokumentieren.
3. **Lock-free `retired`-Ringqueue statt Einzel-Slot:**
   - Konstante `#define PL_SWAP_RETIRED_CAP ( 8 )` (Zweierpotenz).
   - Im Struct: `_Atomic(PL_PolyEngine*) retiredRing[PL_SWAP_RETIRED_CAP];`, `_Atomic uint32_t retiredHead;`, `_Atomic uint32_t retiredTail;` (SPSC: Audio-Thread schreibt an `retiredHead`, Service-Thread liest/freigibt ab `retiredTail`).
   - Im Audio-Thread bei Fade-Ende: Engine in `retiredRing[head & mask]` ablegen (`memory_order_release`), `retiredHead` erhöhen (`memory_order_release`).
   - In `run_build_service()`: neuen Build nur starten, wenn `(head - tail) < (PL_SWAP_RETIRED_CAP - 1)` (garantiert, dass der Audio-Thread niemals in eine volle Queue läuft!).
   - In `pl_poly_swap_collect_garbage()`: Schleife über alle Einträge `while (tail != head)` → alle ausgemusterten Engines freigeben.
   - In `pl_poly_swap_prepare()` und `pl_poly_swap_destroy()`: ebenfalls alle Einträge der `retiredRing` sauber freigeben.

### Akzeptanzkriterium
- Kein Zeitsprung mehr beim FFT-/Motor-Swap (gemessen mit Zeitstempel-/Chirp-/Impuls-Test in `poly_reinit_test.c`).
- 20 schnelle Swaps in Folge ohne zwischenzeitliches `collect_garbage()` verlieren unter ASan/LSan **0 Bytes**.

---

## B4 — `pl_mix.c`: Weak-Memory-Order-Race, Mid-Fade-Sprung & Choir-Shelf-Reset (P2.4)

### Problem
1. `pl_mix_set_latency()` und `pl_mix_push()` synchronisieren `latPending`/`latPendingFlag` nur mit `memory_order_relaxed` und löschen das Flag *vor* dem Laden des Werts → Race/verlorene Updates auf ARM64 und unter TSan.
2. Trifft während eines laufenden 10-ms-Dry-Tap-Fades (`m->fading != 0`) eine neue Latenz ein, springt `pl_mix_push()` hart auf `fadeFrom = fadeTo` (hörbarer Klick).
3. `pl_mix_reset()` nullt `z1`/`z2` der Choir-Shelves nur bei `0 dB`, nicht bei aktivem Bass/Air-EQ.

### Umsetzung
1. **Ein einziges `_Atomic int latPending` (`src/dsp/pl_mix.c`):**
   - `latPendingFlag` entfernen; `latPending` mit Sentinel `-1` („kein ausstehender Wechsel“) initialisieren.
   - `pl_mix_set_latency()`: `atomic_store_explicit(&m->latPending, l, memory_order_release);`
   - `pl_mix_push()`: nur wenn `!m->fading`, per `req = atomic_exchange_explicit(&m->latPending, -1, memory_order_acq_rel);` abholen:
     - Ist `req >= 0 && req != m->latency`: sauberen 10-ms-Crossfade von `m->latency` → `req` starten.
     - Läuft gerade ein Fade (`m->fading != 0`), bleibt der neue Zielwert in `latPending` stehen (Koalescieren: der neueste gewinnt!) und wird sofort am Ende des laufenden 10-ms-Fades klickfrei angefahren → **kein Mid-Fade-Sprung mehr**.
2. **Bedingungsloser Shelf-Reset in `pl_mix_reset()`:**
   - Nach `mix_shelf_set_db(...)` für `bassShelf` und `airShelf` explizit `z1[ch] = 0.0; z2[ch] = 0.0;` für alle Kanäle setzen (unabhängig vom dB-Wert).
3. **Stereo-Limiter bleibt unverändert** (Entscheidung 4 → Golden-Referenzen bleiben 100 % bit-identisch).

### Akzeptanzkriterium
- Bestehende Mix-/Latency-/Golden-Tests bleiben bit-identisch grün.
- Neuer Test prüft: (a) Reset bei Bass/Air = `+6 dB` hinterlässt exakte `0.0`-Ausgabe auf Stille; (b) Latenzwechsel mitten im laufenden Tap-Fade erzeugt keinen Sprung (differenz-stetig) und landet sauber auf der letzten Ziel-Latenz.

---

## B5 — Falsch-grüner Blockgrößen-Test `O4` & Sanitizer-Golden-Hash-Gate (P3.2)

### Problem
1. `tests/overload_test.c:366` (`O4`) rendert nur `nSamples = 4096` bei Default-Latenz `4224` Samples → alle gehashten Samples sind `0.0f` (Stille).
2. `tests/offline_render_test.c:617` und `tests/instance_render_test.c:500` vergleichen auch in Debug/`-O1`-Sanitizer-Builds per hartem Bit-Hash gegen die `-O3`-Referenzdatei → Sanitizer-Läufe scheiterten deterministisch als „bekannte Altlast“.
3. `scripts/ci.sh` (`step_asan`, `step_tsan`) baut mit `PL_WITH_DPF=OFF` und `PL_ENABLE_FORMANT_NN=OFF` → weder NN-Pfade noch DPF-Adapter/Telemetrie werden unter ASan/TSan geprüft.

### Umsetzung
1. **`tests/overload_test.c` (`O4`):**
   - `nSamples` auf mindestens `pl_instance_latency(inst) + 8192` (z. B. `16384`) anheben und nach dem Render-Loop `rms > 0.01` prüfen, damit `O4` nachweislich echtes Audio testet.
   - **Vorher messen!** Vor dem Anpassen der Vergleichslogik prüfen, ob `{1, 33, 64, 127, 512, 1024}` auf echtem Audio bit-identisch hashen (falls Blockgrößen-Abweichungen aus P2.3 sichtbar werden, dem Nutzer das Messergebnis melden, statt still Schwellen aufzuweichen).
2. **`tests/offline_render_test.c` & `tests/instance_render_test.c`:**
   - Sanitizer-Erkennung über Compiler-Makros:
     ```c
     #if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
     #  define PL_IS_SANITIZER_BUILD 1
     #elif defined(__has_feature)
     #  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
     #    define PL_IS_SANITIZER_BUILD 1
     #  endif
     #endif
     ```
   - Im normalen Release-Build (`!PL_IS_SANITIZER_BUILD`): **100 % unveränderter** harter Bit-Hash- + RMS/Peak/Mean-Vergleich gegen die `-O3`-Golden-Datei.
   - Im Sanitizer-Build (`PL_IS_SANITIZER_BUILD`):
     - Gegen die `-O3`-Golden-Datei hart auf **RMS, Peak und Mean (`PL_RENDER_REL_TOL = 1e-6`)** prüfen (kein `-O3`-Bit-Hash-Abbruch wegen `-O1`/FMA-Unterschied).
     - **Zusätzlich** bleiben die 2-Lauf-Eigen-Determinismus-Checks (`render_determinism`, harter Bit-Hash zwischen Lauf 1 und Lauf 2 im selben Build) vollständig aktiv!
3. **`scripts/ci.sh` (`step_asan` & `step_tsan`):**
   - Beide Schritte erhalten:
     - `-DPL_ENABLE_FORMANT_NN=ON`
     - `-DPL_WITH_DPF=ON`
     - `-DCMAKE_CXX_FLAGS=...` (identische Sanitizer-Flags wie `CMAKE_C_FLAGS`) und `-DCMAKE_SHARED_LINKER_FLAGS=...` (bzw. gezielter Build der Test-Targets inkl. `pl_dpf_adapter_test`, `pl_dpf_presets_test`, `pl_dpf_viz_test` ohne Plugin-Shared-Lib-Linkprobleme unter TSan — im Aufbau verifizieren).
   - `step_tsan` setzt weiterhin `PL_RACE_STRESS=1` und läuft als **hartes Pflicht-Gate** (`Exitcode != 0` bei jedem Race oder Test-Fail).

### Akzeptanzkriterium
- `O4` verifiziert echtes Audio (`RMS > 0.01`).
- `offline_render` und `instance_render` sind unter `-O3` (Bit-Hash) **und** unter ASan/TSan (`-O1`, RMS/Peak/Mean `1e-6` + Eigen-Determinismus-Bit-Hash) grün.
- `./scripts/ci.sh` läuft vollständig grün durch (Schritte 1, 2, 3a ASan, 3b TSan, 4 Slow mit bekannter T2-Ausnahme).

---

## B6 — `-Wall -Wextra` für alle eigenen Targets aktivieren (P3.4)

### Problem
16 Kern-C-Dateien (u. a. `pl_fft*.c`, `pl_mix.c`, `pl_poly_engine.c`, `pl_poly_swap.c`, `pl_voice_pool.c`, `pl_lpc.c`, `pl_wsola.c`, `pl_psola.c`, `pl_psync.c`, `pl_bend.c`) sowie alle 15 DPF-Dateien unter `hosts/dpf/` bauen derzeit ohne `-Wall -Wextra`.

### Umsetzung
1. **`CMakeLists.txt`:**
   - `-Wall -Wextra` für alle eigenen Quellen von `pl_fft` (`pl_fft.c`, `pl_fft_simd.c`), `pl_dsp` (alle `src/dsp/*.c`, **nicht** `third_party/md_malloc/md_malloc.c`), `pl_midi` (`pl_bend.c` ergänzen), `pl_analysis`, `pl_core`, `pl_engine` aktivieren.
2. **`hosts/dpf/CMakeLists.txt`:**
   - `-Wall -Wextra` für alle eigenen Quellen in `hosts/dpf/` (`PitchLabDpfPlugin.cpp`, `PitchLabDpfUI*.cpp`, `DpfPresets.cpp`, `DpfUiStyle.cpp`, `DpfVizStage.cpp`, `DpfImguiBackend.cpp`, `DpfGlxKeepCurrent.c`), **nicht** für `third_party/DPF` und `third_party/imgui` (Third-Party-Includes ggf. als `SYSTEM` einbinden, falls Header Warnungen werfen).
3. Alle realen Compiler-Warnungen sauber im eigenen Code beheben (keine Verhaltensänderung).

### Akzeptanzkriterium
- `make` (Release, `NN=1`), `make NN=0`, `make test` und `make debug` bauen mit **0 Compiler-Warnungen** in allen eigenen Dateien.

---

## B7 — Erweiterte Parallel-/Stress-Tests & Verifikations-Gate

### Neue/erweiterte Tests
1. **`tests/param_race_test.c`:**
   - Auf alle 7 `pitchSource`-Modi (`FREE`, `REFERENCE`, `MIDI_MONO`, `MIDI_POLY`, `HARMONY_SCALE`, `HARMONY_CHORD`, `FIXED_STACK`), `Freeze`-Parameter, `Motor`-/`Formant-Lookahead`-/`Beatbox`-Wechsel, `pl_instance_get_formant_diag()` (3. Leser-Thread oder im Control-Thread) und `pl_instance_state_load()` erweitern.
2. **`tests/dpf_adapter_test.cpp`:**
   - Neuer Multi-Thread-Stresstest (aktiv unter `PL_RACE_STRESS=1` bzw. kurz auch regulär): Audio-Thread (`testRun`), Service-Thread (`testService` + `testSetParameter` inkl. Motor-/FFT-Wechsel) und UI-Thread (`telemetry().copyRecent()`, `getUi()`, `getFormantDiag()`, `uiSampleRate()`, `uiReportedLatency()`) laufen gleichzeitig → 0 ASan-/TSan-Befunde.
3. **`tests/poly_reinit_test.c`:**
   - `R1` auf `2× Block` Catch-Up-Budget anpassen + neuer Test auf **0-Sample-Zeitlücke** beim Swap + neuer Test für **20 schnelle Swaps** ohne `collect_garbage()` (0 Leaks in `retiredRing`).
4. **`tests/mix_test.c` (oder entsprechender bestehender Mix-Test):**
   - Reset-Test mit aktivem Choir Bass/Air (`+6 dB`) + Mid-Fade-Latenzwechsel-Test (kein Sprung).

### Pflicht-Verifikations-Gate (alle müssen grün sein)
1. `make test` (Release, `NN=1`, inkl. DPF-Tests)
2. `make test NN=0` (sicherstellen, dass `NN=0` warnungs- und fehlerfrei baut/läuft)
3. `make test-dpf` (ASan/UBSan auf `dpf_adapter`, `dpf_presets`, `dpf_viz`)
4. `make` (Release-Build aller 4 DPF-Artefakte: CLAP, LV2, VST3, Standalone; 0 eigene Warnungen)
5. `./scripts/ci.sh` (vollständiger Lauf: `step_core`, `step_full`, `step_asan` mit `NN=1` & DPF, `step_tsan` mit `NN=1` & DPF & `PL_RACE_STRESS=1`, `step_slow` inkl. bekannter T2-Ausnahme)

---

## Checkliste der berührten Dateien (Übersicht)

- `src/dsp/pl_poly_swap.c` (B1, B2, B3)
- `src/dsp/pl_mix.c` (B4)
- `src/midi/pl_bend.c` (B2)
- `src/core/pl_instance.c` (B2)
- `hosts/dpf/PitchLabDpfPlugin.hpp`, `hosts/dpf/PitchLabDpfPlugin.cpp` (B1, B2)
- `hosts/dpf/DpfTelemetryBridge.hpp`, `hosts/dpf/DpfVizStage.hpp/.cpp` (B1, B2 — `uint64_t writePos`)
- `CMakeLists.txt`, `hosts/dpf/CMakeLists.txt` (B6)
- `scripts/ci.sh` (B5)
- `tests/overload_test.c`, `tests/offline_render_test.c`, `tests/instance_render_test.c` (B5)
- `tests/poly_reinit_test.c`, `tests/reconfigure_load_test.c`, `tests/param_race_test.c`, `tests/dpf_adapter_test.cpp`, Mix-Test (B3, B4, B7)
- Ggf. kleine Warnungsbereinigungen in eigenen C-/C++-Dateien (B6)
