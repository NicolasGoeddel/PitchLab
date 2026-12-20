# PLAN — Audit Paket A: DAW- & Absturz-Soforthilfe

**Quelle:** [AUDIT.md](../AUDIT.md) — Paket A (P0.1, P0.3, P0.7, P0.9, P0.10, P1.4, P3.5)  
**Ziel:** Alle sofort wirksamen DAW-Vertragsfehler, Absturzursachen, In-Place-Korruptionen, NaN-Fallen und Speicherfehler schließen – **ohne** normales DSP-Verhalten oder Golden-/A/B-Null-Referenzen zu verändern.  
**Geschätzter Aufwand:** S–M · **Regressionsrisiko:** Niedrig

---

## 0. Strikte Abgrenzung (Scope-Lock)

In diesem Paket werden **ausschließlich** die unten definierten Aufgaben **A1 bis A7** umgesetzt.

**Ausdrücklich NICHT Teil von Paket A (bleibt für Paket B–E):**
- Kein Umbau der `PL_PolySwap`-Thread-/Lebensdauer-Architektur (P0.2 / P0.4 / P0.6)
- Keine Änderungen an `pl_formant.c`, `pl_mix.c`, `pl_freeze.c`, `pl_psync.c`, `pl_wsola.c`, `pl_beatbox_sep.c`, `pl_pitch_detect.c`, `pl_harmony.c`
- Keine Änderungen an Zeitkonstanten, Schwellenwerten, Filtern oder Golden-/Referenzdateien (`tests/baseline/*`)
- Kein Entfernen toter Dateien (`pl_factor_*`, `pitch_shifter_codec.c`, `pl_output_gate.c`)
- Kein `git push`, kein Version-Bump, keine nicht abgesprochenen Neben-Refactorings

**Invariante:** Alle bestehenden Tests (`make test`, `make test-dpf`) und A/B-Null-/Golden-Referenzen müssen **ohne Referenz-Update** grün bleiben.

---

## A1 — DAW-Latenzmeldung (PDC) beim Start & bei Swaps reparieren (P0.1)

### Problem
- `hosts/dpf/PitchLabDpfPlugin.cpp:592-593` (`prepareCore`) schreibt `reportedLatency.store(pl_instance_latency(instance))`, ruft aber DPF `setLatency()` **nicht** auf.
- `run()` (`:849-854`) ruft `setLatency(lat)` nur auf, wenn `lat != reportedLatency`. Da `prepareCore()` den Wert schon vorab gesetzt hat, wird `setLatency()` nach `activate()` **nie aufgerufen** → CLAP/VST3/LV2 melden **0 Samples** statt der echten Kern-Latenz.
- `serviceOnceLocked()` (`:671-673`) überschreibt `reportedLatency` ebenfalls ohne `setLatency()`, wodurch Runtime-Swaps (Motor/FFT/Beatbox/Lookahead) per Race verschluckt werden können.

### Umsetzung
1. In `hosts/dpf/PitchLabDpfPlugin.hpp`:
   - `reportedLatency` strikt als „zuletzt **per `setLatency()` an den Host** gemeldete Latenz“ behandeln (Initialwert `0`).
   - Optional ein separates `std::atomic<uint32_t> uiLatency_{0};` führen, falls `uiReportedLatency()` auch im inaktiven/Service-Zustand die Kern-Latenz anzeigen soll.
2. In `hosts/dpf/PitchLabDpfPlugin.cpp`:
   - In `prepareCore()`:
     ```cpp
     const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
     uiLatency_.store(lat, std::memory_order_relaxed);
     reportedLatency.store(lat, std::memory_order_relaxed);
     setLatency(lat);
     ```
     *(DPF erlaubt `setLatency()` explizit im Konstruktor, in `activate()` und in `run()`.)*
   - In `releaseCore()`: `uiLatency_.store(0u, ...)`, `reportedLatency.store(0u, ...)`. *(Hinweis: `setLatency(0)` nur falls DPF-Test-/Host-Vertrag das in `deactivate()` zulässt; ansonsten sorgt `reportedLatency = 0` dafür, dass beim nächsten `activate()`/`run()` sauber gemeldet wird.)*
   - In `serviceOnceLocked()`: **nur** `uiLatency_.store(...)` aktualisieren, **`reportedLatency` NICHT anfassen!**
   - In `run()` (`:847-855`): bei `lat != reportedLatency.load(relaxed)` `reportedLatency.store(lat)`, `uiLatency_.store(lat)` und `setLatency(lat)` aufrufen.
   - `uiReportedLatency()` gibt `uiLatency_.load(relaxed)` zurück (kompatibel zu UI-Anzeige).
3. In `hosts/dpf/PitchLabDpfPlugin.hpp` unter `#ifdef PL_DPF_TEST_HOOKS`:
   - `uint32_t testHostLatency() const { return getLatency(); }` ergänzen.

### Akzeptanzkriterium
- Direkt nach `testPrepare()` (ohne `testRun()`) gilt `plugin.testHostLatency() == (uint32_t)plugin.testCoreLatency()` (> 0).
- Nach Motor-/FFT-/Beatbox-Wechsel + `testService()` + `testRun()` gilt ebenfalls `plugin.testHostLatency() == (uint32_t)plugin.testCoreLatency()`.

---

## A2 — Multi-Instanz-Absturz durch prozessglobale `ImFont*` beheben (P0.3)

### Problem
- `hosts/dpf/DpfUiStyle.cpp:14-15, 217-234` speichert `gUiFont` und `gMonoFont` in prozessglobalen `static`-Zeigern.
- Jede `PitchLabDpfUI`-Instanz besitzt ihren eigenen `ImGuiContext` und `ImFontAtlas`. Öffnen einer 2. Instanz überschreibt die Globals; Schließen der 2. Instanz gibt deren Atlas frei → Use-After-Free/SIGSEGV in Instanz 1.

### Umsetzung
1. In `hosts/dpf/DpfUiStyle.cpp`:
   - `static ImFont* gUiFont` und `static ImFont* gMonoFont` **komplett entfernen**.
   - In `loadFonts()` die Fonts deterministisch in den aktuellen Kontext-Atlas (`ImGui::GetIO().Fonts`) laden:
     - Font-Slot `0`: UI-Sans-Font (Fallback: `AddFontDefault()`).
     - Font-Slot `1`: Mono-Font (Fallback: wenn kein Mono-TTF gefunden wurde, keinen zweiten Default erzwingen oder `io.Fonts->Fonts.Size == 1` sauber behandeln).
     - `io.FontDefault = ui;`
   - `uiFont()`:
     ```cpp
     ImFont* uiFont()
     {
         ImGuiIO& io = ImGui::GetIO();
         if (io.FontDefault != nullptr)
             return io.FontDefault;
         if (!io.Fonts->Fonts.empty())
             return io.Fonts->Fonts[0];
         return ImGui::GetFont();
     }
     ```
   - `monoFont()`:
     ```cpp
     ImFont* monoFont()
     {
         ImGuiIO& io = ImGui::GetIO();
         if (io.Fonts->Fonts.Size >= 2 && io.Fonts->Fonts[1] != nullptr)
             return io.Fonts->Fonts[1];
         return uiFont();
     }
     ```
2. Sicherstellen, dass `DpfUiStyle.cpp` keinerlei weitere globale veränderliche Kontext-Zeiger hält (`kTextScale` und `theme()` sind konstant/read-only und unkritisch).

### Akzeptanzkriterium
- Kein `gUiFont`/`gMonoFont` mehr in `hosts/dpf/`.
- Zwei `ImGuiContext`-Instanzen können parallel `loadFonts()` aufrufen, eine zerstört werden, und `uiFont()`/`monoFont()` im verbleibenden Kontext liefern gültige Zeiger aus dessen eigenem `ImFontAtlas`.

---

## A3 — In-Place-Puffer-Schutz für Spektrum/Waterfall + echtes Stereo-OUT-Meter (P0.7 + P3.5)

### Problem
1. **In-Place-Korruption (`hosts/dpf/PitchLabDpfPlugin.cpp:770, 788-801`):** `processCore()` ruft zuerst `pl_instance_process()` auf und liest danach `inputs[0]` für `peakIn` und `bridge.pushAnalysis(inputs[0], outputs[0], frames)`. Bei DAWs mit In-Place-Puffern (`inputs[0] == outputs[0]`) ist `inputs[0]` dann bereits mit dem Wet-Ausgang überschrieben → die Input-Kurve im Spektrum/Waterfall zeigt das Ausgangssignal.
2. **Mono-OUT-Meter (`PitchLabDpfPlugin.cpp:795-797`, `PitchLabDpfUIChrome.cpp:90-116`):** Der Header zeichnet zwei Balken („OUT stereo peak meter“), füttert aber beide mit dem identischen linken Kanal `outputs[0]`. Clipping auf Kanal R bleibt unsichtbar.

### Umsetzung
1. In `hosts/dpf/DpfTelemetryBridge.hpp`:
   - `publishLevels(float peakIn, float peakOutL, float peakOutR)` ergänzen (plus 2-Arg-Overload `publishLevels(in, out)` → `(in, out, out)` falls Tests ihn direkt rufen).
   - Neue atomare Felder `peakOutLDb`, `peakOutRDb` + Getter `getPeakOutL()`, `getPeakOutR()`; `getPeakOut()` liefert `std::max(L, R)` für bestehende Aufrufer.
   - Analyse-Ring In-Place-sicher machen: zwei Methoden `pushAnalysisIn(const float* in, uint32_t n)` und `pushAnalysisOut(const float* out, uint32_t n)` (oder `writePos` erst nach `pushAnalysisOut` mit `memory_order_release` vorrücken!):
     - `pushAnalysisIn(in, n)` schreibt an `(w + i) % kRingCapacity` in `ringIn` (ohne `writePos` zu veröffentlichen).
     - `pushAnalysisOut(out, n)` schreibt an `(w + i) % kRingCapacity` in `ringOut` und veröffentlicht `writePos.store(w + n, memory_order_release)`.
     - Bestehendes `pushAnalysis(in, out, n)` bleibt als Wrapper erhalten (ruft `pushAnalysisIn` + `pushAnalysisOut`), sodass vorhandene Tests (`dpf_viz_test`) unverändert weiterlaufen.
2. In `hosts/dpf/PitchLabDpfPlugin.cpp` (`processCore()`):
   - Wenn `bridge.isUiVisible()`:
     - **Vor** der Verarbeitungs-Schleife (oder pro Sub-Slice **vor** `pl_instance_process()`): `peakIn` über `inputs[0]` messen und `bridge.pushAnalysisIn(inPtr, n)` aufrufen! *(Pro Sub-Slice ist besonders sauber, weil `outputs[0]` genau für `[pos .. pos+n)` überschrieben wird.)*
     - **Nach** `pl_instance_process()` im selben Sub-Slice: `peakOutL` über `outputs[0] + pos` und `peakOutR` über `(outputs[1] != nullptr ? outputs[1] + pos : outputs[0] + pos)` akkumulieren und `bridge.pushAnalysisOut(outputs[0] + pos, n)` aufrufen.
     - Nach der Schleife einmal `bridge.publishLevels(peakIn, peakOutL, peakOutR)` aufrufen.
   - Keine Allokation, kein Lock!
3. In `hosts/dpf/PitchLabDpfUIChrome.cpp:90-117`:
   - `peakL = clampf(plugin->telemetry().getPeakOutL(), 0.0f, 1.0f)` und `peakR = clampf(plugin->telemetry().getPeakOutR(), 0.0f, 1.0f)`.
   - `peakMax = std::max(peakL, peakR)`, `clipL = peakL > 0.98f`, `clipR = peakR > 0.98f`, `clip = clipL || clipR`.
   - dB-/CLIP-Text aus `peakMax`; oberer Balken = `peakL` (`clipL ? t.rose : t.emerald`), unterer Balken = `peakR` (`clipR ? t.rose : t.emerald`).

### Akzeptanzkriterium
- In-Place-Test (`inputs[0] == outputs[0]`): Input-Ring enthält das unmodifizierte Eingangs-Testsignal (z. B. Konstante/Sinus A), Output-Ring das verarbeitete Ausgangssignal (ungleich Input bei Pitch-Shift/DryWet=100%).
- Stereo-Peak-Test: Asymmetrisches Ausgangssignal erzeugt unterschiedliche `getPeakOutL()` und `getPeakOutR()`.

---

## A4 — Speichersicherheit: `pl_instance_process` Block-Chunking & `pl_lpc` Stack-Zero (P0.9)

### Problem
1. **Heap-Over-Read (`src/core/pl_instance.c:2625-2639, 3762-3931`):** `freezeScratch` / `liveDryScratch` / `monoScratch` haben Kapazität `max(maxBlock, 1024)`. Ruft ein direkter C-Aufrufer `pl_instance_process()` mit `nSamples > cap` auf, schreibt Freeze nur `cap` Samples, setzt `engMonoIn = freezeScratch`, und die Engine liest danach `nSamples` Samples über das Pufferende hinaus.
2. **Uninitialisierte Stack-Kopie (`src/dsp/pl_lpc.c:937-956, 1554-1556, 2396-2405`):** `lpc_from_reflection()` füllt nur `a[0..order]`, die Aufrufer kopieren aber `sizeof(double) * (PL_LPC_ORDER + 1)` (= 65 Elemente) nach `aCur` → UB bei `order < 64`, und Garbage/NaN bei späterem Erhöhen von `order`.

### Umsetzung
1. In `src/dsp/pl_lpc.c`:
   - In `lpc_from_reflection(const double* k, double* a, int order)` (oder direkt bei den `double aSm[PL_LPC_ORDER + 1]`-Deklarationen in `pl_lpc_shared_process` und `pl_lpc_analyze`):
     - `aSm` vollständig auf `0.0` initialisieren (`memset(aSm, 0, sizeof(aSm))`) **und** in `lpc_from_reflection()` für `i = order + 1 .. PL_LPC_ORDER` explizit `a[i] = 0.0` setzen (sofern `a` garantiert Größe `PL_LPC_ORDER + 1` hat — prüfen für alle Aufrufer von `lpc_from_reflection()`!).
2. In `src/core/pl_instance.c`:
   - Prüfen, welches das minimale interne Scratch-Limit `chunkCap` ist (`s->maxBlock`, `s->monoScratchCap`, `s->freezeScratchCap`, `s->liveDryScratchCap`).
   - Ist `nSamples <= chunkCap`: **exakt bisheriger Pfad** (null Overhead, 100 % bit-identisch!).
   - Ist `nSamples > chunkCap`: `pl_instance_process()` in eine innere Funktion `instance_process_chunk(...)` auslagern und in einer `while (pos < nSamples)`-Schleife mit `chunk = pl_min(nSamples - pos, chunkCap)` abarbeiten:
     - Audio-Zeiger `inChunk[ch] = in[ch] ? in[ch] + pos : NULL`, `outChunk[ch] = out[ch] ? out[ch] + pos : NULL`.
     - MIDI-In-Events filtern, die in `[pos, pos + chunk)` fallen (mit angepasstem `sampleOffset - pos`), in ein kleines Stack-Array (`PL_MidiInEvent chunkIn[PL_INSTANCE_MAX_IN_EVENTS]`) — Events außerhalb `[0, nSamples)` wie bisher auf `[0, nSamples - 1]` klemmen.
     - MIDI-Out-Events mit `sampleOffset += pos` anhängen (bis `maxOutEvents`).
   - **Keine Allokation** im Audio-Pfad (nur feste Stack-Arrays kleiner Größe).

### Akzeptanzkriterium
- ASan/UBSan-Test ruft `pl_instance_process()` mit `nSamples = 2048` bei `maxBlock = 256` (inkl. MIDI-Events) auf: 0 ASan/UBSan-Fehler, endliche Ausgabe.
- ASan/UBSan-Test ruft `pl_lpc` mit `order = 16`, verarbeitet Audio, erhöht dann auf `order = 64`: 0 UB, 0 NaN/Inf.

---

## A5 — NaN-/Inf-Härtung an Parameter-, State-Load- & Audio-Eingängen (P0.10)

### Problem
1. **DPF-Parameter (`hosts/dpf/PitchLabDpfPlugin.cpp:505-507`, `PitchLabDpfUI.cpp:352-353`, `PitchLabDpfUIControls.cpp:668-680`):** `if (v < min) ... if (v > max) ...` lässt `NaN` ungehindert passieren; `std::strtod` akzeptiert `"nan"`/`"inf"`, was zu `std::lround(NaN)` (UB) und vergiftetem Kern führt.
2. **Binär-State-Load (`src/core/pl_instance.c:4712-4736`):** Keine `isfinite()`- oder Bereichsprüfung für geladene `vals[i]`.
3. **LPC NaN-Vergiftung (`src/dsp/pl_lpc.c:1505, 1581-1584, 2345, 2447-2463, 2935-2979`):** Ein einziges `NaN`-Sample vergiftet `preState[ch]`, `trX1/trX2`, `irHist` dauerhaft; der IIR-Notausgang (`fabs(y) > 1e6`, `:2969`) lässt `fwdState[ch]` und `deState[ch]` voller `1e6`-Werte stehen.
4. **Reference-Track `sumSq`-Auslöschung (`src/analysis/pl_reference_track.c:142-167`):** `sumSq -= old*old; sumSq += x*x` kann durch FP-Rundung negativ werden → `sqrt(neg)` = `NaN` → `rms < offThresh` ist `false` → Track bleibt ewig auf `active = 1` hängen.

### Umsetzung
1. **`PitchLabDpfPlugin::setParameterValue()` (`PitchLabDpfPlugin.cpp:505`):**
   ```cpp
   float v = std::isfinite(value) ? value : static_cast<float>(d->def);
   ```
   *(Gleiches in `PitchLabDpfUI::setParamValue()` in `PitchLabDpfUI.cpp:352`.)*
2. **`PitchLabDpfUIControls.cpp:668-674`:**
   `if (end != tmp && std::isfinite(dv))` prüfen, bevor `parsed` gesetzt und `std::lround()` gerufen wird.
3. **`pl_instance_state_load()` (`src/core/pl_instance.c:4712-4736`):**
   - Zuerst `tests/state_test.c` prüfen, welche Fehlercodes erwartet werden.
   - Für jedes `i = 0 .. PL_PARAM_COUNT - 1`: wenn `!isfinite(vals[i])`, `return PL_STATE_ERR_CORRUPT;`. Endliche Werte gegen `pl_params_at(i)` auf `[d->min, d->max]` klemmen.
4. **`src/dsp/pl_lpc.c`:**
   - In `pl_lpc_shared_process()` (RMS-Schleife + Pre-Emphasis-Schleife), `pl_lpc_analyze()` (RMS + Pre-Emphasis) und `pl_lpc_synthesize()` (`double e = ...`): `if (!isfinite(raw)) raw = 0.0;` (bzw. `e`).
   - Im IIR-Notausgang (`pl_lpc.c:2969`): wenn `!isfinite(y) || fabs(y) > 1.0e6`:
     - `y = 0.0;`
     - `memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));`
     - `l->deState[ch] = 0.0;`
5. **`src/analysis/pl_reference_track.c:142-160`:**
   - Nach `if (t->pos >= t->winLen) { t->pos = 0; ... }` oder sobald `t->sumSq < 0.0`: `t->sumSq` exakt über `0 .. t->filled - 1` neu summieren (`double s = 0.0; for (j = 0; j < t->filled; ++j) s += (double)t->win[j] * (double)t->win[j]; t->sumSq = s;`).
   - Vor `sqrt(...)`: `const double safeSum = (t->sumSq > 0.0 && isfinite(t->sumSq)) ? t->sumSq : 0.0;`.

### Akzeptanzkriterium
- Kein `NaN`/`Inf` überlebt `setParameterValue`, Textfeld-Eingabe, `pl_instance_state_load`, `pl_lpc` (nach NaN-Spike erholt sich Ausgang wieder auf endliches Audio) oder `pl_reference_track` (nach `1e6`-Peak + Stille kehrt `active` sauber auf `0` und `rms` auf `0.0` zurück).

---

## A6 — DAW-Automation-Edit-Gestures (`editParameter`) & `phaseLockMode` via `UI::setState` (P1.4)

### Problem
1. **Offen hängende Gesten an QuickBar-Knobs (`hosts/dpf/DpfUiStyle.cpp:407-413`):** `knob()` nutzt `ImGui::InvisibleButton` + `ImGui::IsItemDeactivatedAfterEdit()`. Da `InvisibleButton` niemals `MarkItemEdited()` setzt, wird `*endedGesture` **nie `true`** → Touch/Latch-Automation der DAW bleibt dauerhaft im Edit-Modus hängen.
2. **Fehlende Gesten an diskreten Widgets:** `drawLabeledSegmented`, `drawLabeledCombo`, `PL_PARAM_BOOL` (`PitchLabDpfUIControls.cpp:767, 802, 860`) und die Reset-/Preset-/Mode-Buttons in `PitchLabDpfUIChrome.cpp`, `PitchLabDpfUIDeck*.cpp`, `PitchLabDpfUIHelp.cpp` rufen `setParamValue()` ohne `beginParamEdit()`/`endParamEdit()` auf.
3. **Doppeltes Begin bei `slDouble` (`PitchLabDpfUIDeckHarmony.cpp:277-289`):** `IsItemActivated()` ruft `beginParamEdit(pid)` und direkt danach ruft `slDouble` erneut `beginParamEdit(pid)`/`endParamEdit(pid)`, worauf später `IsItemDeactivated()` ein zweites `endParamEdit(pid)` sendet.
4. **`phaseLockMode` umgeht `UI::setState` (`PitchLabDpfUIDeckCore.cpp:143`, `PitchLabDpfUIPresets.cpp:125`, `PitchLabDpfUI.cpp:204, 704-758`):** Änderungen werden nur über Direct-Access `plugin->uiSetPhaseLock()` geschrieben; DAW wird nicht als dirty markiert, Out-of-Process-UI ignoriert Klicks, `stateChanged("phaseLockMode")` wird verworfen, und `persistUiState()` bricht bei `plugin == nullptr` ab.

### Umsetzung
1. **`hosts/dpf/DpfUiStyle.cpp:407-415` (`knob()`):**
   - `*endedGesture = ImGui::IsItemDeactivated();` statt `ImGui::IsItemDeactivatedAfterEdit()`.
   - Prüfen, ob Doppelklick-Reset im `knob()` (Zeilen 440–460) sauber mit den Gesten zusammenspielt (bei `IsItemActivated()`/`IsItemDeactivated()` ist jeder Klick sauber geklammert; wenn Doppelklick ohne separates Begin/End nur `*value = def` setzt, schließt `IsItemDeactivated()` die Geste sauber).
2. **`hosts/dpf/PitchLabDpfUI.hpp/.cpp`:**
   - Zentrale Hilfsmethode `void commitParamValue(int index, float value);` einführen:
     ```cpp
     void PitchLabDpfUI::commitParamValue(int index, float value)
     {
         beginParamEdit(index);
         setParamValue(index, value);
         endParamEdit(index);
     }
     ```
   - Alle diskreten Einmal-Klick-Aufrufe von `setParamValue(...)` (Segmented, Combo, Bool, Mode-/Preset-/Auto-/Clear-Buttons in `PitchLabDpfUIControls.cpp`, `PitchLabDpfUIChrome.cpp`, `PitchLabDpfUIDeckCore.cpp`, `PitchLabDpfUIDeckDetection.cpp`, `PitchLabDpfUIDeckFreeze.cpp`, `PitchLabDpfUIDeckHarmony.cpp`, `PitchLabDpfUIDeckHumanize.cpp`, `PitchLabDpfUIHelp.cpp`) auf `commitParamValue(...)` umstellen.
   - *(Hinweis: Kontinuierliche Drag-Slider/Knobs behalten `beginParamEdit` bei Aktivierung, `setParamValue` während Drag, `endParamEdit` bei Deaktivierung!)*
3. **`hosts/dpf/PitchLabDpfUIDeckHarmony.cpp:277-290`:**
   - Bei `slDouble` kein zweites `beginParamEdit`/`endParamEdit`, da `IsItemActivated()`/`IsItemDeactivated()` den Doppelklick bereits exakt einmal klammern (nur `setParamValue(pid, 0.0f); sliderResetSuppressParam_ = pid;`).
4. **`phaseLockMode` & `persistUiState()`:**
   - In `PitchLabDpfUI.hpp`: Member `int phaseLockMode_{1};` (aus `plugin->uiPhaseLock()` im Konstruktor initialisiert, falls `plugin != nullptr`).
   - Hilfsmethode `setPhaseLockMode(int mode)` in `PitchLabDpfUI`: klemmt `mode` auf `0..2`, setzt `phaseLockMode_ = mode`, ruft `setState("phaseLockMode", buf)` auf **und** bei `plugin != nullptr` `plugin->uiSetPhaseLock(mode)`.
   - In `PitchLabDpfUIDeckCore.cpp:138-144` und `PitchLabDpfUIPresets.cpp:125`: `phaseLockMode_` lesen und über `setPhaseLockMode(cur)` schreiben.
   - In `PitchLabDpfUI::stateChanged()` (`PitchLabDpfUI.cpp:704-758`): Key `"phaseLockMode"` behandeln (`phaseLockMode_ = clampi(parsed, 0, 2);`).
   - In `PitchLabDpfUI::persistUiState()` (`:204`): `if (applyingHostState_) return;` (ohne `plugin == nullptr`-Abbruch).

### Akzeptanzkriterium
- Kein `IsItemDeactivatedAfterEdit()` mehr auf `InvisibleButton` in `DpfUiStyle.cpp`.
- Jede UI-Parameteränderung ist exakt 1:1 von `beginParamEdit`/`endParamEdit` geklammert (keine verwaisten offenen Gesten, keine Doppel-Begins).
- `phaseLockMode` ruft `UI::setState("phaseLockMode", ...)` auf und reagiert auf `stateChanged("phaseLockMode", ...)`.

---

## A7 — Pflicht-Tests & Verifikations-Gate

Alle neuen/erweiterten Tests werden ergänzt und ausgeführt:

1. **`tests/dpf_adapter_test.cpp`:**
   - Host-Latenz-Check (`testHostLatency() == testCoreLatency()`) unmittelbar nach `testPrepare()` (Start-PDC) und nach Motor-/FFT-/Beatbox-Wechseln.
   - In-Place-Test (`inputs[0] == outputs[0]`): Input-Ring erhält Original-Eingang, Output-Ring erhält Ausgang.
   - Stereo-OUT-Peak-Test: `getPeakOutL()` und `getPeakOutR()` spiegeln L und R getrennt wider.
   - NaN-Parameter-Test: `testSetParameter(idx, NAN)` wird auf Default zurückgesetzt und erzeugt keine NaNs im Audio.
2. **`tests/lpc_test.c` (oder `tests/lpc_formant_test.c` — bestehende Datei prüfen):**
   - `pl_lpc` mit `order = 16 → 64` unter ASan/UBSan + NaN-Injection + Erholung auf endliches Audio.
3. **`tests/reference_test.c`:**
   - Hoher Pegelstoß gefolgt von Stille → `pl_reference_track` liefert niemals `NaN`, `active` geht sauber auf `0`.
4. **`tests/overload_test.c`:**
   - `pl_instance_process()` mit `nSamples = 2048` bei `maxBlock = 256` → kein ASan-OOB, endliche Ausgabe.
   - `pl_instance_state_load()` mit `NaN` im `PL_REC_PARAMS`-Blob → sauber abgelehnt (`PL_STATE_ERR_CORRUPT`).
5. **Build- & Test-Kommandos (Pflicht vor Abschluss):**
   - `make test` (inkl. DPF-Tests)
   - `make test-dpf` (ASan/UBSan auf `dpf_adapter`, `dpf_presets`, `dpf_viz`)
   - `make` (Release-Build aller 4 DPF-Artefakte: CLAP, LV2, VST3, Standalone)
   - ASan/UBSan-Lauf auf den geänderten Core-Tests (`lpc`, `reference`, `overload`, `state`)

---

## Checkliste der berührten Dateien (Übersicht)

- `hosts/dpf/PitchLabDpfPlugin.hpp`, `hosts/dpf/PitchLabDpfPlugin.cpp` (A1, A3, A5)
- `hosts/dpf/DpfTelemetryBridge.hpp` (A3)
- `hosts/dpf/DpfUiStyle.cpp` (A2, A6)
- `hosts/dpf/PitchLabDpfUIChrome.cpp` (A3, A6)
- `hosts/dpf/PitchLabDpfUI.hpp`, `hosts/dpf/PitchLabDpfUI.cpp`, `hosts/dpf/PitchLabDpfUIControls.cpp`, `hosts/dpf/PitchLabDpfUIDeck*.cpp`, `hosts/dpf/PitchLabDpfUIPresets.cpp`, `hosts/dpf/PitchLabDpfUIHelp.cpp` (A5, A6)
- `src/core/pl_instance.c` (A4, A5)
- `src/dsp/pl_lpc.c` (A4, A5)
- `src/analysis/pl_reference_track.c` (A5)
- `tests/dpf_adapter_test.cpp`, `tests/overload_test.c`, `tests/reference_test.c`, `tests/state_test.c` / LPC-Test (A7)
