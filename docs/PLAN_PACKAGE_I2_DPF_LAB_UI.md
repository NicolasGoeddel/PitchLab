# Package I.2 (Step 2) Implementation Plan — DPF Modular Lab UI (Dear ImGui + `ImDrawList` / OpenGL Port of HTML Prototype)

- **Target branch:** `feat/package-i2-dpf-lab-ui` (branched from `main` after Package I Step 1)
- **Visual & behavioral blueprint (SINGLE SOURCE OF TRUTH):**
  - `docs/UI/pitchlab_ui_prototype_dpf_nanovg_konzept.html` (exact Dark-Lab design tokens, layout geometry, 6-card interactive signal chain, 4 visualization tabs, always-visible Quick-Bar, 5 contextual parameter tabs, clickable piano keyboard, Parameter-Matrix overlay, contextual Help drawer!)
  - `docs/UI/UI_DESIGN_CONTEXT.md` (complete parameter reference, visibility/disable rules, telemetry sources)
- **Rules (`AGENTS.md` — binding):**
  - Core DSP (`src/core`, `src/dsp`, `src/analysis`, `src/midi`) remains **pure C11** with zero JUCE/DPF/ImGui includes and zero audio-thread allocations/locks/logs.
  - **Zero changes to host parameter IDs, indices, or audio goldens!** (`PL_PARAM_COUNT = 35`, `params_golden.txt`, `ab_null`, `offline_render`, `instance_render` stay 100 % unchanged!).
  - **Minimal additive telemetry only (if needed for Engine X-Ray):** Any new live diagnostic fields added to `PL_UiState` / `DpfTelemetryBridge` must be plain relaxed `_Atomic float` / `_Atomic int` writes (`0` allocations, `0` locks, `0` behavioral change to DSP!).
  - Keep existing JUCE build (`make`, `make buildnn`, `make test`, `make testnn`) 100 % green.
  - Do NOT touch `./datasets/`, do NOT commit `tmp/*` or `build*/*`, and do NOT run `git push`.

---

## Visual Design Tokens (Port 1:1 from `pitchlab_ui_prototype_dpf_nanovg_konzept.html`)

Apply these exact colors, radii (`3–4 px`), `1 px` hairlines, and crisp dark-lab styling to `ImGuiStyle` in `PitchLabDpfUI`:
- **Backgrounds:**
  - Plugin frame: `#0C0F14` (`bg-plugin`)
  - Panels / Cards / Header: `#12171F` (`bg-panel`)
  - Elevated / Active tabs: `#181F2A` (`bg-elevated`)
  - Inputs / Pills / Plot canvas: `#0D1117` (`bg-input`), Signal-chain bar: `#0E131A`
  - Hover: `#1E2736` (`bg-hover`)
- **Borders:** `#232C3B` (`border`), `#324054` (`border-strong`)
- **Semantic Signal Colors (consistent everywhere — Chain, Plots, Knobs, Badges):**
  - **Cyan `#22D3EE`** — Input / `f0` / Harmonic / STFT / Active selection
  - **Emerald `#34D399`** — Output Voices / MIDI / Active Notes / Level meters
  - **Amber `#F59E0B`** — Beatbox / Percussive / `SWAP` badge / Bin-collision warning
  - **Violet `#D946EF`** — Formant Preservation / NN-Formant envelope
  - **Rose `#F43F5E`** — Clipping / Limiter GR / Critical warnings
  - **Blue `#60A5FA`** — `Input 2` Reference pitch trace
- **Text:** `#E6EDF3` primary, `#9BA8BA` secondary, `#64748B` muted; disabled controls drawn at `0.36` alpha (`ImGui::BeginDisabled(...)`).
- **Fonts:** Load crisp sans + monospace fonts if available on Linux (or embed a tiny clean font / fall back cleanly to ImGui's crisp scaled default with `ImGui::GetIO().FontGlobalScale` HiDPI support — never crash if system font path is missing!).
- **Window:** Default `1140 × 800`, resizable (`min 760 × 640`), smooth layout scaling with zero clipped widgets!

---

## Modular Code Layout under `hosts/dpf/`

Split cleanly into focused C++ files (registered in `hosts/dpf/CMakeLists.txt`) so the UI stays maintainable and extensible:
- `hosts/dpf/DpfUiStyle.hpp/.cpp` — Exact design tokens, custom `ImDrawList` widgets:
  - **Rotary Arc Knob** (`drawRotaryKnob`: bipolar/unipolar arc, drag vertical + Ctrl fine + double-click reset to default + semantic color ring + centered monospace readout — matches `OFFSET` and `DRY / WET` in prototype!),
  - **Segmented Button Group** (`drawSegmentedChoice`: crisp 1px-bordered multi-option toggle bar with semantic active colors — matches `FREE / In 2 / Mono / Poly`, `Aus / Bew. / Entf.`, `1024 / 2048 / 4096 / 8192`, `4x / 8x`, `Aus / Phase-Lock / Gebiet`, `Auto / 512 / 1024 / 2048`!),
  - **Badges** (`SWAP` amber pill, `UI` muted pill, `?` tooltip icon button).
- `hosts/dpf/DpfVizStage.hpp/.cpp` — All **4 real-time 60-fps visualization tabs** (pure `ImDrawList` + OpenGL texture for Waterfall, reusing our existing `pl_rfft` from `libpl_fft` for spectrum/spectrogram — zero new external FFT libraries!):
  1. **Tab 1 — `Pitch & Piano`:**
     - Left: Vertical clickable piano keyboard (`C2..C6`, auto-scrolling or range-fitting) lighting up active MIDI notes (`voiceNote[0..15]`) in Emerald and detected input note in Cyan. **Interactive:** clicking/holding a piano key injects a live Note-On / Note-Off preview event into `PitchLabDpfPlugin` (lock-free atomic queue read in `run()`) so the user can audition harmonies directly from the UI!
     - Right: `~6 s` scrolling pitch history ring (sampled at UI rate ~60 Hz):
       - Cyan `input_1` `f0` curve (alpha/brightness scaled by `confidence`, gaps when `!voiced`),
       - Blue `input_2` reference `f0` trace (when `refActive`),
       - Emerald horizontal/moving target voice lines (computed from `voiceNote[0..15]` + `effectiveFactor`),
       - Optional subtle Amber vertical ticks when Beatbox/Percussive hits exceed threshold!
  2. **Tab 2 — `Spektrum & Formant`:**
     - Real-time `2048`-pt Hann RFFT (`pl_rfft`) on `DpfTelemetryBridge::copyRecent()` (log-frequency axis `40 Hz .. 16 kHz`, `-90 .. 0 dB`):
       - Cyan `input_1` spectrum fill/line, Emerald `output` spectrum line,
       - **Formant Envelopes** from `pl_instance_get_formant_diag()` (mirror `readFormantDiag` cleanly in `DpfTelemetryBridge`!): muted white/cyan source LPC envelope (`kSrc[64]`) + **Violet `#D946EF`** NN target envelope (`kNn[64]`) when `formantMode == Bewahren`!
       - **Interactive Multi-Res `Split Hz` Vertical Line (when `engineMotor == 4`):** Cyan/Amber draggable vertical handle right on the spectrum canvas (`400..4000 Hz`) with shaded transition band (`±4 %`) — dragging it updates `PL_PARAM_MULTIRES_SPLIT_HZ` live while singing!
       - **Bin-Collision / Main-Lobe Warning Indicator:** Compute live `lobeHz = 4.0f * sr / N_active` (using `N_short` in Multi-Res, `N` in Phase Vocoder); when `voiced && f0 > 0 && f0 < lobeHz`, show a crisp Amber badge `"Oberton-/Bin-Ueberlappung (f0 < Main-Lobe)"` with exact Hz values!
  3. **Tab 3 — `Wasserfall` (Real-Time Scrolling Spectrogram):**
     - `256 × 128` (or `320 × 128`) OpenGL `GL_TEXTURE_2D` updated incrementally (`glTexSubImage2D` one column per frame = `< 0.1 ms` GPU cost!) with a dark-lab colormap (`#0C0F14 → #164E63 → #22D3EE → #F59E0B → #FFFFFF`), log-frequency Y-axis (`40 Hz .. 16 kHz`), switchable source toggle (`Input` / `Output` / `Percussive`), plus frequency grid overlay!
  4. **Tab 4 — `Engine X-Ray` (Live Internal Diagnostics):**
     - **16-Voice Pool Grid (`0..15`):** Each voice slot shows state (`IDLE / PRIME / ACT / REL / STEAL`), MIDI note name, pitch-panning bar (`L..R`), and active highlight.
     - **Live Meters & Protection LEDs:**
       - Beatbox Separation dual meter (`Harmonic` Cyan vs `Percussive` Amber RMS — exposed via 2 relaxed atomics from `pl_poly_engine.c`!),
       - Dynamic Protection strip: `LPC Attack-Guard` (`burstGain` dB), `AUTO_AGC` gain (dB), `TransientBypass` activity LED, `Peak-Limiter` ceiling hit LED,
       - Live MIDI-In Expressivity monitor: `Pitch-Wheel`, `Mod-Wheel (CC1)`, `Aftertouch`, `Sustain (CC64)` live bars/LEDs!
- `hosts/dpf/PitchLabDpfUI.{hpp,cpp}` — Main 5-zone layout orchestrating the whole prototype:
  1. **Top Header Bar (`44 px`):** `[PL] PitchLab | Modular Realtime Pitch & Harmonizer Lab` on left; live pills on right: `SR xx.x kHz`, `Latenz xxx.x ms (eng + bb ms)`, flashing Amber `SWAP 15 ms` pill (flashes briefly whenever a structural swap triggers!), stereo `OUT` peak meter, and `buildInfoText`.
  2. **Interactive 6-Card Signal Chain Strip:**
     - `1. INPUT & DETECT` (Cyan: live note, `f0`, `conf`, `cents` → clicks open `Detection` tab)
     - `2. BEATBOX PRE` (Amber: active mode/model, `+21.3 ms`, quick `AN/AUS` toggle badge → clicks open `Formant & Beatbox` tab)
     - `3. PITCH & VOICES` (Emerald: active `pitchSource`, `active/maxVoices`, `factor`, `glideMs` → clicks open `Stimmen & Mix` tab)
     - `4. ENGINE MOTOR` (Cyan: active motor name, `FFT/Short/Split` or `Window` or `Zeitbereich` → clicks open `Engine` tab)
     - `5. FORMANT` (Violet: `formantMode · formantModel`, `Shift/Amt/LPC`, quick `AN/AUS` toggle badge → clicks open `Formant & Beatbox` tab)
     - `6. MIX & OUT` (Emerald: `dryWet %`, `voiceMix`, `spread %`, limiter status → clicks open `Stimmen & Mix` tab)
     - Active card highlighted with semantic border; clicking any card switches the bottom detail tab immediately!
  3. **Visualization Stage (Flexible middle height, ~45 % of window):**
     - Tab bar: `Pitch & Piano` | `Spektrum & Formant` | `Wasserfall` | `Engine X-Ray` + right-aligned legend/controls.
  4. **Always-Visible Quick-Bar (`~58 px`):**
     - `PITCH SOURCE` segmented buttons (`FREE / In 2 / Mono / Poly`)
     - `OFFSET` / `PITCH` bipolar rotary knob (`pitchSemitones`, label dynamically switches `"Pitch"` in FREE vs `"Offset"` in other modes!)
     - `ENGINE MOTOR` combo
     - `FORMANT` segmented buttons (`Aus / Bew. / Entf.`) + active model badge (`Cepstrum` in Phase Vocoder, else `formantModel` name)
     - `BEATBOX BYPASS` combo (`Aus / Nativ / Nicolas / ...`)
     - `DRY / WET` rotary knob (`0..100 %`)
  5. **Contextual Bottom Module Tabs + Modals:**
     - Tabs: `Engine` | `Formant & Beatbox` | `Stimmen & Mix` | `MIDI & Expression` | `Detection`
     - Right-aligned utility buttons:
       - **`? Hilfe: <Tab>`** → clean collapsible side-drawer / modal showing concise German explanations of all parameters in the active tab!
       - **`≡ Parameter-Matrix (35)`** → compact modal table listing all 35 host parameters with live value, ID, range, type, active/inactive status, and reset-to-default button!
     - **`Engine` tab (strictly contextual!):**
       - Left card: `Klangmotor-Auswahl` (`engineMotor` combo, exact motor latency badge, concise 2-line description, `Main-Lobe` / `Zeitbereich` badge, `Crossfade-Swap: 15 ms klickfrei`).
       - Right card (`Kontext-Slot`): shows **ONLY** the active motor's parameters:
         - `Phase Vocoder`: `FFT Size` (segmented), `Oversampling` (segmented), `Phase-Lock` (segmented, `UI` badge).
         - `Multi-Res FFT`: `FFT Size`, `Oversampling`, `Phase-Lock`, `Multi-Res Short FFT` (segmented + `Auto` button), `Multi-Res Split` slider.
         - `Pitch-Sync FFT`: `Pitch-Sync Window` slider (`5..200 ms`).
         - `PSOLA` / `WSOLA`: clean time-domain info card (latency, algorithm summary, active period/voiced status — zero irrelevant FFT clutter!).

---

## Minimal Additive Telemetry in C11 Core (Optional / Zero Audio Overhead)

Extend `PL_UiState` (`src/core/pl_instance.h` / `pl_instance.c`) and `DpfTelemetryBridge` cleanly with **read-only relaxed atomics** (zero locks, zero allocs, zero DSP change):
- `float bbHarmRms`, `float bbPercRms` (from `pl_poly_engine` when `beatboxBypass > 0`)
- `float lpcBurstGain` (current `burstGain` of active voice 0, `0.02..1.0`, for Attack-Guard indicator)
- `float agcGain` (current `AUTO_AGC` gain)
- `float transientBypassEnv` (peak `tbEnv` of last hop)
- `float modWheelIn`, `float pitchWheelIn`, `float aftertouchIn`, `int sustainIn` (live MIDI-In monitor!)
- `int pl_instance_get_formant_diag(...)` (already exists in `pl_instance.h`! Wire cleanly through `DpfTelemetryBridge` for the `Spektrum & Formant` tab!)
- Lock-free SPSC preview-note queue in `DpfTelemetryBridge` (`pushPreviewNote(note, on)` from clickable piano keyboard → drained in `PitchLabDpfPlugin::run()` as standard `PL_MIDIIN_NOTE_ON`/`OFF`!).

---

## Tests & Verification Gate

1. **Extend `tests/dpf_adapter_test.cpp` (`DPF1..DPF6`):**
   - Keep `DPF1..DPF4` 100 % green, PLUS add:
   - **DPF5 — UI Preview Keyboard & Telemetry Bridge:** Push preview Note-On/Off through `DpfTelemetryBridge`, run `PitchLabDpfPlugin::run()`, verify note plays cleanly with `0` RT-Guard violations and `PL_UiState` telemetry fields (`f0`, `activeVoices`, `bbHarmRms/bbPercRms`, `modWheelIn`, `formantDiag`) return finite, valid values!
   - **DPF6 — Resizable & Stability Smoke:** Verify `PitchLabDpfPlugin` + telemetry + `pl_rfft` spectrum/waterfall math have zero NaN/Inf and pass ASan/UBSan + LeakSanitizer cleanly!
2. **Builds & Regressions:**
   - `make dpf` (`-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_ENABLE_FORMANT_NN=ON`): **CLAP, LV2, VST3, Standalone** ALL build cleanly with zero warnings/errors!
   - `make test-dpf`: **100 % PASS** (including ASan/UBSan on `dpf_adapter_test`)!
   - Existing JUCE + Core builds & tests (`make`, `make buildnn`, `make test`, `make testnn`, Core-only `-DPL_WITH_JUCE=OFF -DPL_WITH_DPF=OFF`): **PASS** (zero regressions; only the 3 pre-existing `psync_mod`/`psola_shift`/`psola_mix` permitted!).
   - Zero changes to `tests/baseline/params_golden.txt` and zero changes to audio goldens (`ab_null`, `offline_render`, `instance_render`)!
3. **Documentation & Clean Local Commits:**
   - Update `docs/STATUS.md` and `docs/DSP_AUDIT_2026-11-26.md` (mark Package I Step 1 & Step 2 completed).
   - Clean local commits on `feat/package-i2-dpf-lab-ui` (NO `tmp/*`, NO `build*/*`, NO `datasets/*`, NO `git push`).
