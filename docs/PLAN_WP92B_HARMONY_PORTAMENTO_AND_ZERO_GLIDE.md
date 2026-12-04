# Plan WP-92b: Harmony Zero-Glide (Remove 22 ms Floor) & Portamento (`Off / Legato / Always`) in Scale & MIDI Chord

**Branch:** Continue directly on `feat/package-wp92-choir-tone-and-poly-portamento` (do NOT create a new branch; do NOT push).
**Scope:** Fix two user-reported issues in `Scale` and `MIDI Chord` harmony modes so `Glide` and `Portamento` behave identically and predictably across `MIDI Poly`, `MIDI Mono`, `Scale`, and `MIDI Chord`.

---

## 0. Root Causes (Verified in Code)

1. **Unwanted Glide at `Glide = 0 ms` in `Scale` & `MIDI Chord`:**
   - `src/core/pl_harmony.c:905-906` hardcodes a 22 ms floor:
     ```c
     const float effTargetGlideMs =
         (cfg->glideMs > 22.0f) ? cfg->glideMs : 22.0f;
     ```
   - Even when the user sets `Glide = 0 ms` (with `Pitch Snap = 100 %`, `Humanize = Off`), every new sung note or chord glides over 22 ms instead of snapping cleanly to pitch — especially noticeable and unnatural on large choirs.
2. **`Portamento` (`Off / Legato / Always`) ignored in `Scale` & `MIDI Chord`:**
   - `PL_HarmonyConfig` does not receive `PL_PARAM_PORTAMENTO_MODE` from `src/core/pl_instance.c`.
   - Because Harmony voices stay continuously active internally, `Off`, `Legato`, and `Always` all glide unconditionally whenever `Glide > 0 ms`, making it impossible to stop a slide by pausing singing between phrases.

---

## 1. Strict Guardrails

- Pure C11 in `src/core/` (no C++, no JUCE/DPF includes), zero audio-thread allocations/locks/logs, no `-march=native`, no `-ffast-math`.
- Do NOT add or reorder any host parameters (`PL_PARAM_COUNT` stays 59).
- Keep `tests/baseline/offline_render.txt` and `tests/baseline/instance_render.txt` **100 % untouched** (`git diff` empty).
- Do NOT touch `third_party/`, `datasets/`, or Xvfb displays `:99..:106`.
- Commit locally on `feat/package-wp92-choir-tone-and-poly-portamento` only (include this plan file if untracked); do NOT run `git push`.

---

## 2. Exact Design & Code Changes

### 2.1 Remove 22 ms Minimum Glide Floor (`src/core/pl_harmony.c`)
- In `apply_live_factors()` (`src/core/pl_harmony.c:905-975`):
  - Compute `effTargetGlideMs` strictly from `cfg->glideMs` and `cfg->portamentoMode` — **NO hardcoded 22 ms minimum**:
    - If `cfg->portamentoMode == 0` (`Off`) OR `!(cfg->glideMs > 0.0f)` OR `snapNow != 0`:
      - Set `effTargetGlideMs = 0.0f` and snap immediately:
        - `st->smoothLockedMidi = (float)locked;`
        - `st->smoothTargetMidi[v] = (float)out->targetMidi[v];`
    - Otherwise (`cfg->glideMs > 0.0f` and portamento active):
      - `effTargetGlideMs = cfg->glideMs;`
      - Advance both `st->smoothLockedMidi` and `st->smoothTargetMidi[v]` with `a = 1.0f - expf(-dtMs / effTargetGlideMs)` (preserving WP-91's synchronized lockstep smoothing!).
- Update `make_compat_config()` (`src/core/pl_harmony.c:1186`) comments if they still mention the 22 ms floor.

### 2.2 Add `portamentoMode` & Pause-Aware Snap to `PL_Harmony` (`src/core/pl_harmony.{h,c}`)
1. **Header (`src/core/pl_harmony.h`):**
   - Add `int snapAfterPause;` to `PL_HarmonyState` (reset to `0` in `pl_harmony_reset()`).
   - Add `int portamentoMode;` to `PL_HarmonyConfig` (`0 = Off`, `1 = Legato`, `2 = Always`, matching `PL_PORTAMENTO_*` values).
   - Update struct comments (remove outdated "mindestens 22 ms" remark).
2. **Pause detection & Portamento semantics (`src/core/pl_harmony.c`):**
   - Define `#define PL_HPORTA_LEGATO_MS 150.0f` (matches `PL_PORTAMENTO_LEGATO_MS` in `pl_voice_pool.h`).
   - In `resolve_grid_impl()`:
     - Inside `if (!voiced)` (~line 1017): after `st->unvoicedMs += dtMs;` (clamped at 1000 ms), add:
       ```c
       if (st->unvoicedMs > PL_HPORTA_LEGATO_MS)
           st->snapAfterPause = 1;
       ```
     - When `voiced != 0`:
       - Determine `snapNow` for `apply_live_factors()`:
         - `cfg->portamentoMode == 0` (`Off`): `snapNow = 1`, `st->snapAfterPause = 0`.
         - `cfg->portamentoMode == 1` (`Legato`): `snapNow = (st->snapAfterPause != 0) ? 1 : 0`.
           - **Critical debounce detail:** Do NOT clear `st->snapAfterPause` on the first un-committed onset frame! Clear `st->snapAfterPause = 0` ONLY once `commit != 0` (and `revoice != 0`, or when `out->nVoices > 0` has been updated with the new phrase's target notes!). That way the 24 ms onset debounce (`PL_HDEB_ONSET_MS`) does not prematurely disarm the snap before the new note's harmony targets are resolved!
         - `cfg->portamentoMode == 2` (`Always`): `snapNow = 0`, `st->snapAfterPause = 0` (always glides with `cfg->glideMs`, even after long vocal pauses; if `cfg->glideMs <= 0.0f`, snaps immediately).
     - Note on `MIDI Chord` (`cfg->isChordGrid != 0`):
       - While singing (`voiced == 1`): `Off` snaps chord changes immediately; `Legato` and `Always` glide chord changes over `cfg->glideMs`.
       - After a vocal pause `> 150 ms`: `Off` and `Legato` snap all harmonies immediately onto the currently held chord on the next vocal attack; `Always` glides smoothly from the previous phrase's harmony targets to the current chord!
     - Note on `Voice-Pool` factor smoothing in Harmony modes:
       - `pl_instance.c:2506` and `2655` already set `pl_poly_swap_set_glide_ms(s->polySwap, 0.0f)` in Harmony modes so `pl_harmony` is the single source of glide; verify `pl_poly_engine_set_harmony_voices` does not add any residual lag when `pl_harmony` snaps!

### 2.3 Wire `portamentoMode` in `src/core/pl_instance.c`
- In both `PL_SRC_HARMONY_CHORD` (~line 2532) and `PL_SRC_HARMONY_SCALE` (~line 2679):
  ```c
  hcfg.portamentoMode = (int)(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);
  ```

### 2.4 Update Descriptions & Tooltips (`src/core/pl_params.c`, `hosts/dpf/PitchLabDpfUI.cpp`, `docs/PARAMETERS.md`)
- Update `PL_PARAM_PORTAMENTO_MODE` and `PL_PARAM_GLIDE_MS` descriptions in `src/core/pl_params.c` (and regenerate `docs/PARAMETERS.md` via `scripts/gen_parameters_doc.py`, plus update `tests/baseline/params_golden.txt` if description text changed) and tooltips in `hosts/dpf/PitchLabDpfUI.cpp` so they clearly document that:
  - `Glide = 0 ms` snaps instantaneously in all modes (including Scale and MIDI Chord).
  - `Portamento` (`Off / Legato / Always`) applies consistently to `MIDI Poly`, `MIDI Mono`, `Scale`, and `MIDI Chord` (in Scale/MIDI Chord, vocal pauses `> 150 ms` reset `Legato` just like lifting MIDI keys).

---

## 3. Tests & Verification Gate

### 3.1 Update & Extend `tests/harmony_test.c`
1. **Audit existing tests (`H1..H20`):**
   - Check `H18` / `H19` / `test_h20_wp91_scale_glide`:
     - Any existing test that explicitly tests smooth gliding MUST set `cfg.portamentoMode = 1` (or `2`) and `cfg.glideMs > 0` (e.g. `22.0f` or `80.0f`).
     - In `test_h20_wp91_scale_glide`:
       - Verify same-interval step (`C4 -> D4` / `F4 -> G4`) has `< 0.02 st` dip at BOTH `glideMs = 0` (`Off`/`Always`) AND `glideMs = 80` (`Legato`/`Always`).
       - Verify smooth glissando thresholds at `glideMs = 22` and `glideMs = 80` (`portamentoMode = 1` / `Legato`).
2. **Add `H21` (WP-92b Zero-Glide & Harmony Portamento):**
   - **H21a (`Glide = 0 ms` instant snap):** `Scale` (C Major, `3rd Above`, `Snap 100 %`, `glideMs = 0`, `portamentoMode = Always`) and `MIDI Chord`: stepping C4 → G4 snaps harmony output to exact target on the **very first committed block** (`|err| < 0.001 st` — proves the 22 ms floor is gone!).
   - **H21b (`Portamento = Off` ignores `Glide = 500 ms`):** `Scale` and `MIDI Chord` with `glideMs = 500`, `portamentoMode = Off`: stepping C4 → G4 snaps immediately on the committed block (`|err| < 0.001 st`).
   - **H21c (`Portamento = Legato` with `Glide = 500 ms`):**
     - Continuous singing (and 80 ms micro-pause `<= 150 ms`) C4 → G4: **glides smoothly** (at `t = 50 ms` after commit, output is clearly between old and new target, e.g. `> 0.5 st` away from both).
     - Vocal pause of **250 ms (`> 150 ms`)** followed by new phrase at G4 (feeding real `dtMs = 2.67` blocks through the 24 ms onset debounce): **snaps immediately** to G4's harmony on the first committed block (`|err| < 0.001 st`, zero glide from C4!).
     - Same 250 ms pause test in `MIDI Chord` mode (holding a new chord during silence, then singing).
   - **H21d (`Portamento = Always` with `Glide = 500 ms`):**
     - Vocal pause of **500 ms (`> 150 ms`)** followed by new phrase at G4: **glides smoothly** from C4's harmony to G4's harmony (at `t = 50 ms` after commit, still well below target; approaches target over ~500 ms).
   - **H21e (End-to-end `pl_instance` check):** Verify `PL_PARAM_PORTAMENTO_MODE` (`Off / Legato / Always`) and `PL_PARAM_GLIDE_MS = 0 / 500` work end-to-end through `pl_instance_process()` in `PL_SRC_HARMONY_SCALE` and `PL_SRC_HARMONY_CHORD` (including checking live `uiVoiceFactor` telemetry!).

### 3.2 Full Regression & Build Gate
- Core tests: `harmony_test`, `poly_portamento`, `mix`, `params_contract`, `parameters_doc_up_to_date`, `ui_param_coverage`, `ab_null`, `offline_render`, `instance_render`, `router`, `factor_source`, `load_profile`, `overload`.
- Builds: `make dpf` (Release) + `dpf_adapter` + `dpf_viz`, and `make` (JUCE).
- Sanitizers: ASan + UBSan on `pl_harmony_test` and `pl_poly_portamento_test` (0 errors, 0 leaks).
- Confirm `tests/baseline/offline_render.txt` and `tests/baseline/instance_render.txt` are **untouched** (`git diff` empty).
- Update `docs/STATUS.md` and `ROADMAP.md` (`WP-92` summary updated with WP-92b), commit locally on `feat/package-wp92-choir-tone-and-poly-portamento` (no `git push`).
