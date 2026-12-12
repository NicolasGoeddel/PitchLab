# Plan WP-100: Unison-Doubling & Adaptive Voice-Fill (`MIDI Poly`, `MIDI Mono`, `Scale`, `MIDI Chord`)

**Branch:** `feat/package-wp100-unison-doubling-and-voice-fill` (branch off `main` after WP-99 `3fb4c05`)
**Dependencies:** WP-98 (16-voice `pl_humanize` + per-voice Formant Spread), WP-99 (16-voice `Fixed Stack`, expressive Humanizer), WP-92 (polyphonic Portamento & `PL_RecentNote`), WP-46/WP-49 (unified `MIDI Mono` on Poly-Engine)

**Scope & User-Approved Design Decisions:**
1. **Single New Host Parameter `Voice Unison` (`81 -> 82` Host Parameters):**
   - Append strictly at the end of `PL_ParamId` (index `81`): `PL_PARAM_VOICE_UNISON` (`"voiceUnison"`, Label `"Voice Unison"`, Type `PL_PARAM_CHOICE`, `automatable = 1`, Group `"Mix"`, Target `PL_TARGET_POLY_ENGINE`).
   - Five choices (`0..4`): **`Off (1x)`** (Default, **100 % bit-identical** to all existing baselines), **`2x`**, **`3x`**, **`4x`**, and **`Fill`**.
   - Zero extra latency (`0 ms`), zero engine rebuilds, zero audio-thread allocations/locks.
2. **Fixed Multiplier (`2x / 3x / 4x`) for `MIDI Poly` & `MIDI Mono`:**
   - Each pressed MIDI key occupies `K` voices (`2`, `3`, or `4`, capped by `Max Voices`), fanned symmetrically L/R via `Stereo Spread` and processed through independent `pl_humanize` slots (micro-timing, pitch drift, scoop, dynamics, WP-98 formant spread) and allpass decorrelation.
   - **Calm chord transitions (`Clone-First Stealing`):** If all `Max Voices` slots are full (e.g., 4 held keys × `3x` = `12` voices) and a 5th key overlaps briefly during a chord change, the 5th key's **primary** voice smoothly steals **one clone** (20-ms fade) — NEVER dropping an active chord note and NEVER redistributing the other held notes. When old keys lift and slots free up, under-filled held notes smoothly top up to `K` after the `40 ms` debounce.
   - **`MIDI Mono` Unison Lead:** A single mono line spawns `min(K, maxVoices)` unison voices (or `maxVoices` in `Fill`). Legato note changes take over **all** active unison voices in-place (zero 20-ms steal cut, zero 85-ms re-attack), gliding together via `Glide` + `Portamento`. Lowering `Voice Unison` live fades surplus clones out cleanly over 20 ms (no hard `voiceCeiling` click).
3. **Adaptive `Fill` Mode (`PL_UNISON_FILL`) with Debounce & Clone-First Stealing in `MIDI Poly`:**
   - Pressed keys ALWAYS get priority as **primary** voices (`isClone = 0`) immediately on `Note-On` (`0 ms` delay, stealing an idle slot, releasing slot, or over-allocated clone first — never another held primary key unless `nHeld > maxVoices`).
   - Free slots are NOT churned mid-chord press: after a **`40 ms` debounce** (`PL_UNISON_FILL_DEBOUNCE_MS`) following the last key event, `reconcile_unison()` smoothly distributes remaining slots up to `Max Voices` evenly across all held primary notes (`base = maxV / nHeld`, remainder to lowest notes deterministically).
   - Brief overlapping notes during a chord change only steal excess clones; once old keys lift and the new chord settles (`40 ms`), the pool cleanly fills to `Max Voices`.
4. **Harmony Modes (`Scale` & `MIDI Chord`):**
   - Round-robin expansion of resolved base harmony voices (`nOut = min(nBase * K, maxVoices)` for `2x/3x/4x`; `nOut = maxVoices` for `Fill`), identical in spirit to `Fixed Stack` (`WP-99`).
   - Base roles ALWAYS stay in slots `0..nBase-1` (clones occupy `nBase..nOut-1`), so toggling `Voice Unison` live never shifts or glitches existing harmony voices.
   - Choir-balanced stereo panning: single-part voicings (`nBase == 1`) fan full `[-1..+1]`; multi-part choirs keep doubled Bass tightly centered (`±0.25`) and fan upper-voice doubles symmetrically around `base->pan * 0.70 ± 0.30` (exact zero clip, preserves choir seating and L/R balance).
5. **Unaffected Modes:**
   - `Free` (index `0`) and `Sidechain` (index `1`) remain single-voice modes (`voiceCeiling = 1`).
   - `Fixed Stack` (index `6`) continues to use its dedicated `Fill to Max Voices` (`stackFill`) parameter unchanged (no double-multiplying).

**Hard Constraints (`AGENTS.md`):**
- `src/core/`, `src/dsp/`, `src/midi/` MUST be pure C11 (no C++, no JUCE/DPF includes).
- Audio thread: zero allocations, locks, logs, or file I/O.
- `voiceUnison == 0` (`Off (1x)`) MUST remain **100 % bit-identical** to `main` across ALL existing audio goldens (`ab_null`, `offline_render`, `instance_render`, `staccato_dynamics`, `latency_matrix`, `router`, `unified_mode`, `free_mode`, `poly_portamento`).
- Existing parameter indices `0..80` and all choice indices MUST NOT change. Append `PL_PARAM_VOICE_UNISON` strictly at index `81`.
- Update `docs/PARAMETERS.md` (via `scripts/gen_parameters_doc.py`), `docs/SIGNAL_PATHS.md`, `tests/baseline/params_golden.txt`, DPF UI, and JUCE `PluginEditor` (`ui_param_coverage.py` **82/82 PASS**).
- No `-march=native`, no `-ffast-math`. Do NOT touch `datasets/`, `third_party/`, or existing audio baselines.
- **Xvfb:** NEVER use displays `:99..:106` (user's live DAW). Use e.g. `:95`.
- No `git push`.

---

## 1. Parameter Descriptor (`81 -> 82` Host Parameters)

### 1.1 `src/core/pl_params.{h,c}`
1. In `src/core/pl_params.h`, append strictly at the end of `PL_ParamId` (index `81`, right before `PL_PARAM_COUNT`):
   ```c
   /* WP-100: Unison-Doubling & Voice-Fill fuer MIDI Poly, MIDI Mono, Scale
    * und MIDI Chord. Ausschliesslich am Ende angehaengt (gesamt 82); Default
    * 0 = Off (1x) haelt jede Audio-Referenzdatei 100 % bit-identisch. */
   PL_PARAM_VOICE_UNISON,
   ```
   Define the mode constants in `src/core/pl_params.h` (or in `src/dsp/pl_voice_pool.h` and include/mirror cleanly — putting the enum in `src/dsp/pl_voice_pool.h` matches `PL_PORTAMENTO_*` and keeps `pl_params.h` dependency-free):
   ```c
   /* WP-100: Voice-Unison-Betriebsarten (Vertrag = Choice-Indizes von
    * PL_PARAM_VOICE_UNISON). */
   #define PL_UNISON_OFF   ( 0 ) /* Default: 1x, 100 % bit-identischer Bestand */
   #define PL_UNISON_2X    ( 1 ) /* Fester Faktor 2x pro Note / Harmoniestimme */
   #define PL_UNISON_3X    ( 2 ) /* Fester Faktor 3x pro Note / Harmoniestimme */
   #define PL_UNISON_4X    ( 3 ) /* Fester Faktor 4x pro Note / Harmoniestimme */
   #define PL_UNISON_FILL  ( 4 ) /* Adaptives Auffuellen bis Max Voices        */
   #define PL_UNISON_MAX   ( 4 )

   /* Entprellzeit (ms) fuer adaptives Voice-Fill / Nachfuellen in MIDI Poly. */
   #define PL_UNISON_FILL_DEBOUNCE_MS ( 40.0f )
   ```
2. In `src/core/pl_params.c`:
   - Add choice table:
     ```c
     static const char* const kVoiceUnisonChoices[] = {
         "Off (1x)", "2x", "3x", "4x", "Fill"
     };
     ```
   - Append to `kParams[PL_PARAM_COUNT]`:
     | Index | Enum | ID | Label | Type | Min | Max | Def | Step | Automatable | Unit | Group | Target |
     |---:|---|---|---|---|---:|---:|---:|---:|---:|---|---|---|
     | 81 | `PL_PARAM_VOICE_UNISON` | `voiceUnison` | `Voice Unison` | `CHOICE` | `0` | `4` | **`0`** | `1` | `1` | `""` | `Mix` | `PL_TARGET_POLY_ENGINE` |
   - Doc string:
     `"Doubles active notes or harmony voices up to Max Voices in MIDI Poly, MIDI Mono, Scale and MIDI Chord (Off 1x, fixed 2x/3x/4x, or adaptive Fill with clone-first stealing; 0 ms extra latency)."`
   - Add `[PL_PARAM_VOICE_UNISON] = PL_TARGET_POLY_ENGINE` to `kTargets[]`.
3. Regenerate `docs/PARAMETERS.md` via `python3 scripts/gen_parameters_doc.py` and append the 1 new line to `tests/baseline/params_golden.txt` (verify `git diff main -- tests/baseline/params_golden.txt` shows ONLY the single appended `voiceUnison` line!).
4. Update `docs/SIGNAL_PATHS.md` briefly to note Voice Unison / Voice-Fill expansion in `MIDI Poly`, `MIDI Mono`, `Scale`, and `MIDI Chord`.

---

## 2. Voice Pool: Unison Allocation, Clone-First Stealing & Reconciler (`src/dsp/pl_voice_pool.{h,c}`)

### 2.1 Struct Extensions (`src/dsp/pl_voice_pool.h` & `.c`)
1. Add four plain integer fields to `PL_Voice` in `src/dsp/pl_voice_pool.h` (zero alloc, default `0` in `create()`/`reset()`):
   ```c
   /* WP-100: Unison-Doubling & Clone-First Stealing.
    *   isClone    : 0 = Primaerstimme (echte gedrueckte Taste), 1 = Unison-Kopie.
    *   unisonRank : 0 = Primaerstimme, 1..PL_MAX_VOICES-1 = Kopien-Rang innerhalb
    *                derselben MIDI-Note (fuer symmetrisches Panning & Steal-Folge). */
   int    isClone;
   int    pendingIsClone;
   int    unisonRank;
   int    pendingUnisonRank;
   ```
2. Add pool-level unison state to `struct PL_VoicePool` in `src/dsp/pl_voice_pool.c`:
   ```c
   PL_ATOMIC_INT unisonMode;      /* PL_UNISON_OFF..PL_UNISON_FILL */
   int    lastReconcileMode;      /* erkennt Live-Wechsel von unisonMode */
   int    lastReconcileMaxV;      /* erkennt Live-Wechsel von maxVoices  */
   float  unisonFillTimerMs;      /* Entprell-Timer seit letztem Note-Event */
   int    unisonFillPending;      /* 1 = nach Ablauf der Entprellzeit abgleichen */
   ```
   Initialize `unisonMode = PL_UNISON_OFF`, `lastReconcileMode = PL_UNISON_OFF`, `lastReconcileMaxV = 4`, `unisonFillTimerMs = 0.0f`, `unisonFillPending = 0` in `create()` and clear `unisonFillTimerMs = 0.0f`, `unisonFillPending = 0` in `reset()`.
3. Update `pl_voice_pool_tick()` (`src/dsp/pl_voice_pool.c`):
   - In `PL_VOICE_RELEASING` when `vo->gain <= 0.0f` (`-> IDLE`): reset `vo->isClone = 0; vo->pendingIsClone = 0; vo->unisonRank = 0; vo->pendingUnisonRank = 0;`.
   - In `PL_VOICE_STEALING` when `vo->gain <= 0.0f`:
     - If `vo->pendingNote >= 0`: copy `vo->isClone = vo->pendingIsClone; vo->unisonRank = vo->pendingUnisonRank; vo->pendingIsClone = 0; vo->pendingUnisonRank = 0;`.
     - Else (`-> IDLE`): reset `vo->isClone = 0; vo->pendingIsClone = 0; vo->unisonRank = 0; vo->pendingUnisonRank = 0;`.
   - In `ceiling > 0` hard-cut loop: also clear `vo->isClone = 0; vo->pendingIsClone = 0; vo->unisonRank = 0; vo->pendingUnisonRank = 0;`.

### 2.2 Portamento & Note-Off Fixes for Multi-Voice Notes (`src/dsp/pl_voice_pool.c`)
1. **`pool_find_portamento_start_factor()` (line ~1338):**
   In the held-voices loop `(1)`:
   ```c
   if (vo->isClone)
       continue;
   ```
   Why: A note with 4 unison voices must count as **one** chord source in 1:1 chord Portamento pairing, never 4 duplicate sources. When `unisonMode == PL_UNISON_OFF`, every voice has `isClone == 0`, so behavior is 100 % bit-identical.
2. **`pl_voice_pool_note_off(PL_VoicePool* pool, int note)` (line ~1856):**
   Remove the early `return;` statements so **ALL** voices (primary + all clones) belonging to `note` are released cleanly:
   - Loop `v = 0..maxV-1`:
     - If `(vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) && vo->note == note`:
       - Record `pool_recent_record(...)` **only if `!vo->isClone`** (prevents clones from polluting `recent[]` with duplicate entries; in `1x` mode `isClone == 0`, so 100 % identical!).
       - Set `vo->state = PL_VOICE_RELEASING; vo->polyAftertouch = 0.0f;`.
     - Else if `vo->state == PL_VOICE_STEALING && vo->pendingNote == note`:
       - Cancel pending takeover: `vo->pendingNote = -1; vo->pendingIsClone = 0; vo->pendingUnisonRank = 0;`.
   - After the loop, if `PL_ATOMIC_LOAD_RLX(&pool->unisonMode) != PL_UNISON_OFF`, reset `pool->unisonFillTimerMs = 0.0f; pool->unisonFillPending = 1;` so remaining held notes can reclaim freed slots after the debounce.

### 2.3 Clone-First Victim Selection Helpers (Pure C11, Zero Alloc)
Add internal static helpers in `src/dsp/pl_voice_pool.c`:

1. **`pool_count_voices_for_note(const PL_VoicePool* pool, int maxV, int note)`:**
   Counts slots `v in 0..maxV-1` currently dedicated to `note`:
   - `(vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) && vo->note == note`
   - OR `(vo->state == PL_VOICE_STEALING && vo->pendingNote == note)`.

2. **`pool_find_unused_rank(const PL_VoicePool* pool, int maxV, int note)`:**
   Returns the smallest integer `r >= 1` not currently used as `unisonRank` (or `pendingUnisonRank` while `STEALING`) by any active/priming/stealing voice of `note` (capped to `PL_MAX_VOICES - 1`). Guarantees deterministic, gap-free ranks for symmetric panning.

3. **`pool_pick_victim_primary(const PL_VoicePool* pool, int maxV)`:**
   Strict priority order for allocating a **primary** voice (`isClone == 0`):
   - **Tier 0:** First `PL_VOICE_IDLE` slot (`0..maxV-1`).
   - **Tier 1:** `PL_VOICE_RELEASING` with `isClone == 1` (quietest `gain`, then highest `unisonRank`, then oldest `startOrder`).
   - **Tier 2:** `PL_VOICE_STEALING` with `pendingNote < 0` or `pendingIsClone == 1` (hijack a slot that was only going to become a clone or idle — quietest `gain`, then oldest).
   - **Tier 3:** `PL_VOICE_ACTIVE` or `PL_VOICE_PRIMING` with `isClone == 1` — **prefer the note with the LARGEST `pool_count_voices_for_note()`** so stealing stays balanced across chord tones! Tie-breakers: highest `unisonRank`, then quietest `gain`, then oldest `startOrder`.
   - **Tier 4:** `PL_VOICE_RELEASING` with `isClone == 0` (quietest `gain`, then oldest `startOrder`).
   - **Tier 5:** Any remaining non-idle primary (`isClone == 0`) — quietest `gain`, then oldest `startOrder` (exact legacy fallback when `nHeld > maxV`).

4. **`pool_pick_victim_clone(const PL_VoicePool* pool, int maxV, int allowRebalanceSteal, int targetPerNoteForOwner)`:**
   Strict priority order for allocating a **clone** voice (`isClone == 1`). A clone **NEVER** steals an `ACTIVE`/`PRIMING` primary voice or a `STEALING` slot with `pendingIsClone == 0`!
   - **Tier 0:** First `PL_VOICE_IDLE` slot (`0..maxV-1`).
   - **Tier 1:** `PL_VOICE_RELEASING` with `isClone == 1` (quietest `gain`, then highest `unisonRank`, then oldest).
   - **Tier 2:** `PL_VOICE_RELEASING` with `isClone == 0` (quietest `gain`, then oldest).
   - **Tier 3:** `PL_VOICE_STEALING` with `pendingNote < 0` (cancelled steal fading to idle — quietest `gain`).
   - **Tier 4 (ONLY when `allowRebalanceSteal != 0`, used by `reconcile_unison` to rebalance over-allocated notes in `Fill`):** `ACTIVE`/`PRIMING` clone (`isClone == 1`) belonging to a note whose current voice count is **strictly greater** than its target count (`excess > 0`), choosing the note with the largest `excess` first, then highest `unisonRank`, then quietest `gain`, then oldest `startOrder`.
   - Returns `-1` if no eligible slot exists.

5. **`pool_assign_slot(PL_VoicePool* pool, int slot, int note, int vel, float factor, float startFactor, float startMidi, int isClone, int unisonRank, float polyAt)`:**
   Clean unified helper that initializes an `IDLE` slot directly (exact same `ranSinceReset`/priming/attack logic as `note_on_vel`), OR initiates `PL_VOICE_STEALING` on a non-idle slot (recording `pool_recent_record` ONLY if `!vo->isClone && vo->note >= 0`!). Sets `isClone`/`unisonRank` (or `pendingIsClone`/`pendingUnisonRank` for `STEALING`).

### 2.4 Public Unison API on `PL_VoicePool` (`src/dsp/pl_voice_pool.{h,c}`)
Add the following functions (pure C11, RT-safe, zero alloc/lock):

```c
void pl_voice_pool_set_unison_mode(PL_VoicePool* pool, int mode);
int  pl_voice_pool_get_unison_mode(const PL_VoicePool* pool);

int  pl_voice_pool_note_on_unison(PL_VoicePool* pool, int note, int velocity,
                                  float factor, int monoMode,
                                  uint16_t* triggeredMaskOut);

int  pl_voice_pool_takeover_unison_vel(PL_VoicePool* pool, int note,
                                       int velocity, float factor,
                                       uint16_t* triggeredMaskOut);

uint16_t pl_voice_pool_reconcile_unison(PL_VoicePool* pool, float dtMs,
                                        int monoMode, int forceNow);
```

Exact behavior of each function:
1. **`pl_voice_pool_note_on_unison(...)`:**
   - Read `mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode)`.
   - **Fast-path exact bypass:** If `mode == PL_UNISON_OFF`:
     - Call `v = pl_voice_pool_note_on_vel(pool, note, velocity, factor);`
     - If `triggeredMaskOut`: `*triggeredMaskOut = (v >= 0) ? (uint16_t)(1u << v) : 0u;`
     - Return `v;` (**100 % bit-identical** to legacy!).
   - Otherwise (`mode` in `2x / 3x / 4x / Fill`):
     - `maxV = pool_effective_max(pool);`
     - Update Portamento cluster: if `pool->portamentoMode != PL_PORTAMENTO_OFF`, call `pool_recent_new_cluster(pool);`.
     - **Duplicate Note-On check:** Check if `note` already has a primary voice (`(ACTIVE || PRIMING) && vo->note == note && !vo->isClone`, or `STEALING && vo->pendingNote == note && !vo->pendingIsClone`):
       - If found at `primaryV`: update `factor`/`velocity` on ALL voices of `note` (`0..maxV-1`), clear `polyAftertouch` on active voices, do NOT spawn duplicate clones, return `primaryV`.
     - **Compute Portamento start ONCE per MIDI note:**
       `startFactor = pool_find_portamento_start_factor(pool, note, factor, &startMidi);`
     - **Allocate primary voice (`isClone = 0, unisonRank = 0`):**
       Pick `primaryV = pool_pick_victim_primary(pool, maxV)`. Call `pool_assign_slot(..., isClone = 0, unisonRank = 0, 0.0f)`. Set bit `primaryV` in `triggeredMask`.
     - **Allocate immediate clones:**
       - For **`MIDI Mono`** (`monoMode != 0`): target `K = (mode == PL_UNISON_FILL) ? maxV : pl_min(mode + 1, maxV)`. Immediately spawn `K - 1` clones using `pool_pick_victim_clone(pool, maxV, 0, 0)`, all inheriting the same `(startFactor, startMidi)`!
       - For **`MIDI Poly` + Fixed `2x / 3x / 4x`**: target `K = pl_min(mode + 1, maxV)`. Spawn up to `K - 1` clones using `pool_pick_victim_clone(pool, maxV, 0, 0)` (only `IDLE` / `RELEASING` / cancelled-steal slots — NEVER disturbing already-held chord tones!).
       - For **`MIDI Poly` + `Fill`**: spawn **0** clones immediately on `Note-On` (primary sounds at `0 ms`, clones fill smoothly after the `40 ms` debounce!).
     - Reset `pool->unisonFillTimerMs = 0.0f; pool->unisonFillPending = 1;` (in `MIDI Poly`, covers both `Fill` and post-overlap `2x/3x/4x` top-up!).
     - Return `primaryV`.

2. **`pl_voice_pool_takeover_unison_vel(...)` (used by `MIDI Mono` legato):**
   - Read `mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode)`.
   - **Fast-path exact bypass:** If `mode == PL_UNISON_OFF`:
     - Call `v = pl_voice_pool_takeover_note_vel(pool, note, velocity, factor);`
     - If `triggeredMaskOut`: `*triggeredMaskOut = 0u;` (exact legacy behavior!).
     - Return `v;`.
   - Otherwise (`mode` in `2x / 3x / 4x / Fill`):
     - `maxV = pool_effective_max(pool);`
     - `targetK = (mode == PL_UNISON_FILL) ? maxV : pl_min(mode + 1, maxV);`
     - Scan `v = 0..maxV-1` for non-idle voices:
       - If NO non-idle voice exists at all: return `-1` (caller falls back to `note_on_unison` so first note from silence gets the 85-ms cold-start anticlick fade!).
       - Otherwise: record the FIRST non-idle voice's `oldNote`/`oldMidi`/`oldFactor` into `pool_recent_record()` ONCE.
       - For the first `targetK` non-idle voices found (sorted by `!isClone` first, then `unisonRank`, then index):
         - Take over in-place with exact same logic as `pl_voice_pool_takeover_note_vel()` (keep gain, `RELEASING/STEALING -> ACTIVE`, update `note`/`factor`/`velocity`, compute `startFactor`/`glideCurMidi` from this voice's `oldMidi` when `glideMs > 0` and `portamentoMode != OFF`, or snap when `glideMs <= 0`).
         - Assign `isClone = (keptIdx == 0) ? 0 : 1`, `unisonRank = keptIdx`.
       - Any surplus non-idle voices beyond `targetK` (e.g., entering `MIDI Mono` from a larger `MIDI Poly` chord, or after lowering `Voice Unison`): smoothly set `vo->state = PL_VOICE_RELEASING; vo->pendingNote = -1;`!
       - If `keptCount < targetK`: spawn `targetK - keptCount` additional clones into free/releasing slots via `pool_pick_victim_clone(pool, maxV, 0, 0)`, copying `startFactor`/`glideCurMidi`/`glideCurFactor` from the primary voice so all clones glide in lockstep, and set their bits in `*triggeredMaskOut`!
     - Return primary voice index.

3. **`pl_voice_pool_reconcile_unison(PL_VoicePool* pool, float dtMs, int monoMode, int forceNow)`:**
   Runs once per audio block in `pl_poly_engine_process()` when `harmonyPanActive == 0` (`MIDI Poly` / `MIDI Mono`).
   - Load `mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode)` and `maxV = pool_effective_max(pool)`.
   - Detect live parameter change: `paramChanged = (mode != pool->lastReconcileMode) || (maxV != pool->lastReconcileMaxV);`
   - If `paramChanged`:
     - Update `pool->lastReconcileMode = mode; pool->lastReconcileMaxV = maxV;`
     - Set `pool->unisonFillPending = 1;` and `pool->unisonFillTimerMs = PL_UNISON_FILL_DEBOUNCE_MS;` (immediate reaction on live parameter change — no artificial 40 ms lag!).
   - If `!pool->unisonFillPending && !forceNow`: return `0u` (**O(1) fast-path**, zero work in steady state and zero work in `Off (1x)`!).
   - Advance `pool->unisonFillTimerMs += dtMs;`
   - If `!forceNow && !paramChanged && pool->unisonFillTimerMs < PL_UNISON_FILL_DEBOUNCE_MS`: return `0u` (still debouncing!).
   - Now execute deterministic reconciliation (stack-only arrays of size `PL_MAX_VOICES`):
     - **Case A (`mode == PL_UNISON_OFF`):**
       - For every `v = 0..maxV-1`:
         - If `vo->isClone && (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)`: set `vo->state = PL_VOICE_RELEASING; vo->polyAftertouch = 0.0f;` (smooth 20-ms fade-out!).
         - If `vo->state == PL_VOICE_STEALING && vo->pendingIsClone`: set `vo->pendingNote = -1; vo->pendingIsClone = 0;`.
       - Set `pool->unisonFillPending = 0;` and return `0u`.
     - **Case B (`mode` in `2x / 3x / 4x / Fill`):**
       1. Collect distinct held primary notes `held[0..nHeld-1]` (each entry stores `note`, `primaryIdx`, `count`, `target`, `vel`, `factor`, `curFactor`, `curMidi`, `polyAt`) from `0..maxV-1`:
          - A voice represents a held primary if `!vo->isClone && (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)` OR `(vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0 && !vo->pendingIsClone)`.
          - Sort `held[0..nHeld-1]` ascending by `note` (tiny insertion sort, max 16 items → deterministic remainder allocation!).
          - If `nHeld == 0`: `pool->unisonFillPending = 0; return 0u;`.
          - Compute current `held[i].count = pool_count_voices_for_note(pool, maxV, held[i].note)`.
       2. Compute `held[i].target` for `i = 0..nHeld-1`:
          - If `mode == PL_UNISON_FILL`:
            `base = maxV / nHeld; rem = maxV % nHeld;`
            `held[i].target = base + ((i < rem) ? 1 : 0);` (always `>= 1` since `nHeld <= maxV`).
          - Else (`2x / 3x / 4x`, `K = mode + 1`):
            Start with `held[i].target = 1` for all `i`, remaining budget `budget = maxV - nHeld`. Distribute round-robin while `budget > 0` and any `held[i].target < K`.
       3. **Trim over-allocated clones (`count > target`, e.g., user lowered `4x -> 2x` or `Fill -> 2x`):**
          - For each `i` with `held[i].count > held[i].target`:
            - Repeatedly find the highest-`unisonRank` clone of `held[i].note` (preferring `STEALING` with `pendingIsClone`, then `ACTIVE`/`PRIMING` with `isClone`) and release it (`STEALING`: `pendingNote = -1`; `ACTIVE`/`PRIMING`: `state = PL_VOICE_RELEASING`), decrementing `held[i].count` until `count == target`.
       4. **Fill under-allocated notes (`count < target`):**
          - Round-robin over `i = 0..nHeld-1` while any `held[i].count < held[i].target`:
            - First try `slot = pool_pick_victim_clone(pool, maxV, /*allowRebalanceSteal=*/0, 0)` (idle / releasing / cancelled-steal).
            - If `slot < 0` and `mode == PL_UNISON_FILL` (or any other note `j` has `held[j].count > held[j].target`):
              - Pick the highest-`unisonRank` `ACTIVE`/`PRIMING` clone from the note `j` with the largest excess `held[j].count - held[j].target > 0`!
            - If still `slot < 0`: break (pool full).
            - Compute `rank = pool_find_unused_rank(pool, maxV, held[i].note)`.
            - Call `pool_assign_slot(pool, slot, held[i].note, held[i].vel, held[i].factor, held[i].curFactor, held[i].curMidi, /*isClone=*/1, rank, held[i].polyAt)`.
            - Update `held[i].count++` (and if stolen from `j`, `held[j].count--`).
            - Set bit `slot` in `triggeredMask`.
       5. Clear `pool->unisonFillPending = 0;` and return `triggeredMask`.

---

## 3. Poly Engine & Swap Layer (`src/dsp/pl_poly_engine.{h,c}`, `src/dsp/pl_poly_swap.{h,c}`)

### 3.1 `src/dsp/pl_poly_engine.{h,c}`
1. Add atomic mirrors to `struct PL_PolyEngine`:
   ```c
   PL_ATOMIC_INT unisonMode;     /* PL_UNISON_OFF..PL_UNISON_FILL */
   PL_ATOMIC_INT unisonMonoMode; /* 1 when MIDI_MONO, 0 otherwise */
   ```
   Initialize both to `0` in `pl_poly_engine_create()`.
2. Add API functions in `pl_poly_engine.h` / `.c`:
   ```c
   void pl_poly_engine_set_unison_mode(PL_PolyEngine* eng, int mode, int monoMode);
   int  pl_poly_engine_get_unison_mode(const PL_PolyEngine* eng);
   void pl_poly_engine_reconcile_unison_now(PL_PolyEngine* eng);
   int  pl_poly_engine_voice_is_clone(const PL_PolyEngine* eng, int v);
   ```
   - `pl_poly_engine_set_unison_mode()` clamps `mode` to `[PL_UNISON_OFF, PL_UNISON_MAX]`, stores both atomics, and forwards `pl_voice_pool_set_unison_mode(eng->pool, mode)`.
   - `pl_poly_engine_prepare()` forwards the mirrored `unisonMode` to `eng->pool`.
3. Update `pl_poly_engine_note_on()` (line ~1970):
   - Call `v = pl_voice_pool_note_on_unison(eng->pool, note, velocity, note_factor(eng, note), PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), &trigMask);`
   - Trigger `pl_humanize_trigger_voice(eng->humanize, hv)` for every bit `hv` set in `trigMask`! (When `unisonMode == 0`, `trigMask` is `(1u << v)`, 100 % identical!)
4. Update `pl_poly_engine_note_takeover_vel()` (line ~2016):
   - Call `v = pl_voice_pool_takeover_unison_vel(eng->pool, note, velocity, note_factor(eng, note), &trigMask);`
   - Trigger `pl_humanize_trigger_voice(eng->humanize, hv)` for every bit `hv` set in `trigMask`! (When `unisonMode == 0`, `trigMask == 0`, 100 % identical!)
5. Update `pl_poly_engine_process()` (right before `refresh_pans(eng, nV)`):
   - When `eng->harmonyPanActive == 0`:
     ```c
     const float dtMs = (eng->sampleRate > 0.0)
         ? (1000.0f * (float)nSamples / (float)eng->sampleRate) : 2.67f;
     const uint16_t trigMask = pl_voice_pool_reconcile_unison(
         eng->pool, dtMs, PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), 0);
     if (trigMask != 0u && eng->humanize != NULL) {
         int hv;
         for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES; ++hv)
             if (trigMask & (1u << hv))
                 pl_humanize_trigger_voice(eng->humanize, hv);
     }
     ```
   - `pl_poly_engine_reconcile_unison_now()` runs the same call with `forceNow = 1` (used by `pl_poly_swap` during `build_engine()`).
6. **Symmetric Unison Stereo Panning in `refresh_pans()` (`src/dsp/pl_poly_engine.c:751-810`):**
   - If `eng->harmonyPanActive != 0`: keep existing path untouched (`Scale` / `MIDI Chord` / `Fixed Stack`).
   - Collect sounding voices (`vo->state != PL_VOICE_IDLE && vo->gain > 1e-4f`) as today (`semi[]`, `idx[]`, `smin`, `smax`, `count`).
   - Check if unison panning applies:
     `const int unisonOn = (PL_ATOMIC_LOAD_RLX(&eng->unisonMode) != PL_UNISON_OFF);`
   - **If `!unisonOn`:** execute the **exact legacy formula** (`pos = (count > 1 && (smax - smin) > 1e-4f) ? 2*(semi-smin)/(smax-smin) - 1 : 0; pos *= spread;`) → **100 % bit-identical**!
   - **If `unisonOn` and `count > 1`:**
     - **Subcase A — Single pitch sounding (`(smax - smin) <= 1e-4f`, e.g., `MIDI Mono` unison or 1 held note in `MIDI Poly`):**
       Sort `0..count-1` stably by `(vo->unisonRank, idx[k])` and assign symmetric linear pan:
       `pos = -1.0f + 2.0f * (float)r / (float)(count - 1);`
       `pos *= spread;`
     - **Subcase B — Multiple distinct pitches sounding (`(smax - smin) > 1e-4f`, e.g., chord with unison doubles):**
       For each sounding voice `i`, compute its group (all sounding voices sharing `vo->note == voices[idx[i]].note`):
       - Base pitch position: `basePos = 2.0f * (semi[i] - smin) / (smax - smin) - 1.0f;`
       - If `groupCount == 1`: `pos = basePos;`
       - If `groupCount >= 2`: compute this voice's sorted rank `r` (`0..groupCount-1`) within its note group by `(unisonRank, voiceIdx)`, and assign:
         `pos = basePos * 0.70f + (-0.30f + 0.60f * (float)r / (float)(groupCount - 1));`
       - Scale by `spread` and clamp to `[-1, +1]`.
     - Properties: exact `0.0` for `count == 1`, exact `mean == 0.0` for single-note unison and symmetric chords, zero clipping (`0.70 + 0.30 == 1.0`), smooth `100 ms` pan-glide via `pl_voice_pool_tick()`.

### 3.2 `src/dsp/pl_poly_swap.{h,c}`
1. Add atomic mirrors to `struct PL_PolySwap`:
   ```c
   _Atomic int unisonMode;
   _Atomic int unisonMonoMode;
   _Atomic int voiceIsClone[PL_MAX_VOICES];
   ```
   Initialize to `0` in `pl_poly_swap_create()`.
2. Add API:
   ```c
   void pl_poly_swap_set_unison_mode(PL_PolySwap* s, int mode, int monoMode);
   int  pl_poly_swap_get_unison_mode(const PL_PolySwap* s);
   ```
   Stores atomics and forwards to active engine `a` if non-NULL.
3. Add tiny static helper `sync_voice_mirror(PL_PolySwap* s, const PL_PolyEngine* a)`:
   Copies `voiceNote[v]`, `voiceIsClone[v]` from `a` into `s->voiceNote[v]` / `s->voiceIsClone[v]` (for voices in `ACTIVE` / `PRIMING`; `-1` / `0` otherwise) after `note_on`, `note_off`, `note_takeover_vel`, and when `unisonMode != PL_UNISON_OFF` after `pl_poly_swap_process()`.
   (When `unisonMode == PL_UNISON_OFF`, keep the exact existing mirror behavior!)
4. In `apply_params(s, e)`: forward `pl_poly_engine_set_unison_mode(e, unisonMode, unisonMonoMode)`.
5. In `build_engine()`:
   - When `unisonMode == PL_UNISON_OFF`: keep exact existing loop (`0..maxV-1`).
   - When `unisonMode != PL_UNISON_OFF`: replay only primary notes (`note >= 0 && !isClone`, deduplicated by note via a tiny `uint8_t seen[128]` stack array) via `pl_poly_engine_note_on(e, note, vel)`, then call `pl_poly_engine_reconcile_unison_now(e)` so rebuilt engines immediately inherit full `Fill` / `2x..4x` clones across the 15-ms crossfade!

---

## 4. Instance Orchestration (`src/core/pl_instance.c`)

### 4.1 Parameter Handling & `MIDI Mono` Voice Ceiling
1. In `apply_parameter_from_params()` (and `pl_instance_prepare` / resync switch):
   Add `case PL_PARAM_VOICE_UNISON:` alongside `PL_PARAM_STACK_FILL` (read block-locally from the snapshot in `pl_instance_process`; no rebuild, no lock, no alloc).
2. In `PL_RQ_MODE` (`pl_instance.c:1099-1108`, `src == PL_SRC_MIDI_MONO`):
   ```c
   const int uMode = pl_clamp((int)(pget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
                              PL_UNISON_OFF, PL_UNISON_MAX);
   pl_poly_swap_set_gate_override(s->polySwap, PL_POLY_GATE_NEUTRAL);
   pl_poly_swap_set_voice_ceiling(s->polySwap, (uMode == PL_UNISON_OFF) ? 1 : 0);
   ```
3. In `pl_instance_process()`:
   - Read once per block:
     ```c
     const int unisonMode = pl_clamp(
         (int)(bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
         PL_UNISON_OFF, PL_UNISON_MAX);
     ```
   - In `monoPolyMode`:
     - If `unisonMode != PL_UNISON_OFF`: call `pl_poly_swap_set_voice_ceiling(s->polySwap, 0);`.
     - Else (`unisonMode == PL_UNISON_OFF`): only restore `pl_poly_swap_set_voice_ceiling(s->polySwap, 1);` once `pl_poly_swap_active_voices(s->polySwap) <= 1`! (When `unisonMode` was already `0`, active voices are `<= 1`, so `voiceCeiling` stays `1` bit-identically; when the user lowers `4x -> Off (1x)` live, clones finish their smooth 20-ms release fade first and `voiceCeiling` returns to `1` once they reach `IDLE`!)
   - Set `pl_poly_swap_set_unison_mode(s->polySwap, (polyMode || monoPolyMode) ? unisonMode : PL_UNISON_OFF, monoPolyMode ? 1 : 0);` before running the active mode branch.
   - Note on `MIDI Mono` entry (`monoPolyMode && !s->monoStackActivePrev`): make sure `pl_poly_swap_set_unison_mode()` and `voiceCeiling` are updated BEFORE `mono_stack_apply(s, 100)` so switching `MIDI Poly -> MIDI Mono` with unison active immediately respects the unison count!

### 4.2 Harmony Unison Expander for `Scale` & `MIDI Chord` (`src/core/pl_instance.c`)
Add a pure-C11, stack-only, zero-alloc helper right next to `resolve_fixed_stack()`:

```c
static int expand_harmony_unison(const PL_HarmonyResult* base,
                                 int unisonMode, int maxVoices,
                                 int outNotes[PL_MAX_VOICES],
                                 float outFactors[PL_MAX_VOICES],
                                 float outPans[PL_MAX_VOICES],
                                 uint8_t outRoles[PL_MAX_VOICES])
```
Algorithm:
1. Clamp `maxVoices` to `[1, PL_MAX_VOICES]`. `nBase = pl_min(base->nVoices, maxVoices)`. If `nBase <= 0`, return `0`.
2. **Exact bypass when `unisonMode == PL_UNISON_OFF`:**
   Copy `targetMidi`, `factor`, `pan`, `role` for `0..nBase-1` verbatim and return `nBase` (**100 % bit-identical** to existing `Scale` / `MIDI Chord`!).
3. Determine `nOut`:
   - If `unisonMode == PL_UNISON_FILL`: `nOut = maxVoices;`
   - Else (`K = unisonMode + 1` in `2..4`): `nOut = pl_min(nBase * K, maxVoices);`
4. Round-robin slot assignment for `v = 0..nOut-1`:
   - `b = v % nBase;` (guarantees base slots `0..nBase-1` NEVER move when toggling `Voice Unison` live, and all harmony parts are heard before any part is doubled!).
   - `outNotes[v] = base->targetMidi[b];`
   - `outFactors[v] = base->factor[b];`
   - `outRoles[v] = base->role[b];`
5. Count copies `cnt[b]` of each base part `b = 0..nBase-1` (`cnt[b] = (nOut - 1 - b) / nBase + 1` for `b < nOut`, else `0`).
6. Compute symmetric choir-balanced `outPans[v]` for `v = 0..nOut-1` with `b = v % nBase`, `r = v / nBase` (`0..cnt[b]-1`):
   - If `cnt[b] <= 1`: `outPans[v] = base->pan[b];`
   - Else if `nBase == 1`:
     - Single-part voicing (e.g., `3rd Above`, `5th`, `Octave Bass`): full symmetric stereo fan `outPans[v] = -1.0f + 2.0f * (float)r / (float)(cnt[0] - 1);`.
   - Else if `base->role[b] == PL_HROLE_BASS`:
     - Multi-part choir bass stays anchored tightly around center:
       `outPans[v] = -0.25f + 0.50f * (float)r / (float)(cnt[b] - 1);`
   - Else (multi-part choir upper voices):
     - Fan symmetrically around `base->pan[b] * 0.70f` with half-width `0.30f`:
       `outPans[v] = base->pan[b] * 0.70f + (-0.30f + 0.60f * (float)r / (float)(cnt[b] - 1));`
7. Return `nOut`.

Wire `expand_harmony_unison()` in BOTH `harmonyChordMode` (lines ~2886–2901) and `harmonyScaleMode` (lines ~3040–3055) right before `pl_poly_swap_set_harmony_voices`, `pl_poly_swap_set_harmony_pans`, and `harmonyRolesNow[]`!

---

## 5. DPF UI, Viz Badge & JUCE Parity

### 5.1 DPF UI (`hosts/dpf/PitchLabDpfUI.cpp`)
1. **`DeckVoices` (`line ~3833`, right card `##vmB` `"Voice Pool & Stereo Mix"`):**
   - Right below `Max Voices`, add `Voice Unison` as a compact 5-way segmented control:
     ```cpp
     static const char* const shortUnison[5] = { "1x", "2x", "3x", "4x", "Fill" };
     drawLabeledSegmented("Voice Unison", PL_PARAM_VOICE_UNISON,
                          t.emerald, cw, shortUnison, 5);
     ```
   - Update card header badge of `##vmB`: when `voiceUnison > 0` and active in current Pitch Mode (`MIDI Mono` / `MIDI Poly` / `Scale` / `MIDI Chord`), show `"Unison 2x"` / `"Unison 3x"` / `"Unison 4x"` / `"Voice Fill"`; when in `Fixed Stack` and `voiceUnison > 0`, show `"Fixed Stack uses Stack Fill"` (or muted badge); otherwise keep `"Latency-compensated Dry"`.
   - Verify card height fits cleanly without clipping at both **`1140×800`** and **`760×640`** (if needed on compact height `< 190 px`, `beginCard` scrolls cleanly or uses compact spacing).
2. **Signal Chain Card 3 (`line ~2066`):**
   - Let `uMode = static_cast<int>(values[PL_PARAM_VOICE_UNISON] + 0.5f);`.
   - For `MIDI Mono` (`src == 2`): when `uMode > 0`, treat as multi-voice so `v2` displays the real active/target voice count (`MIDI Mono · 4/4` for `4x` or `4/8` for `Fill`, instead of `1/1`!) and append `· 2x` / `· 3x` / `· 4x` / `· Fill` to `s2`.
   - For `MIDI Poly` (`src == 3`), `Scale` (`src == 4`), `MIDI Chord` (`src == 5`): when `uMode > 0`, append compact tag (`· 2x` / `· 3x` / `· 4x` / `· Fill`) to `s2` (while keeping `s2` concise so it never overflows card width!).
3. **Exhaustive Switch & Helper Sites in `PitchLabDpfUI.cpp`:**
   - `paramTooltip(PL_PARAM_VOICE_UNISON)`: musician-friendly explanation (fixed `2x/3x/4x` vs. adaptive `Fill` with clone-first stealing; applies to `MIDI Poly`, `MIDI Mono`, `Scale`, `MIDI Chord`; pair with `Humanize`, `Formant Spread`, `Stereo Spread`, and `1/N` Voice Mix).
   - `formatParamValue(PL_PARAM_VOICE_UNISON)`: return `pl_params_choice_label(...)`.
   - `paramsForDeckTab`: include `PL_PARAM_VOICE_UNISON` in `DeckVoices`.
   - Parameter Matrix & Help Modal (`DeckVoices`): include `PL_PARAM_VOICE_UNISON` (total `82`).

### 5.2 Piano-Roll Viz Badge (`hosts/dpf/DpfVizStage.cpp`)
- Around `line ~1089`: when `voiceUnison > 0`:
  - In `Scale` (`4`) and `MIDI Chord` (`5`): append compact `· 2x` / `· 3x` / `· 4x` / `· Fill` to the existing emerald harmony/chord badge.
  - In `MIDI Mono` (`2`) and `MIDI Poly` (`3`): draw a compact emerald badge top-left of the timeline, e.g. `"MIDI Mono · Unison 4x"` / `"MIDI Poly · Voice Fill"`.

### 5.3 JUCE Minimal Binding (`src/gui/PluginEditor.{h,cpp}`)
- Add `juce::ComboBox voiceUnisonBox;` and `std::unique_ptr<ComboAttachment> voiceUnisonAttachment;` bound to `"voiceUnison"` with choice labels from `pl_params_choice_label(PL_PARAM_VOICE_UNISON, i)` so `tests/ui_param_coverage.py` passes **82/82**.

---

## 6. Verification Plan & Mandatory Test Suite

### 6.1 New Pure-C11 Unit Test: `tests/voice_unison_test.c`
Register in `tests/CMakeLists.txt` as `pl_voice_unison_test` (`ctest` name `voice_unison`, Label `core`, linked against `pl_instance pl_dsp m`, with `-Wall -Wextra` and `pl_add_rt_guard(pl_voice_unison_test)`).

Cover all 10 cases (`VU1..VU10`):
- **`VU1` (`Off (1x)` Bit-Identity):** Render `MIDI Poly`, `MIDI Mono`, `Scale`, and `MIDI Chord` with `voiceUnison = 0` and verify exact bit-identical FNV-1a hashes vs. baseline path, `voiceCeiling == 1` in `MIDI Mono`, and zero clones.
- **`VU2` (`MIDI Poly` Fixed `2x / 3x / 4x`):** Single note (`60`) spawns exactly `2 / 3 / 4` active voices (`1` primary + `K-1` clones); symmetric L/R pan (`|L - R| > 0.05` on spread = 100 %, mean pan ≈ `0.0`); duplicate `Note-On(60)` does NOT double the count; `Note-Off(60)` releases ALL `K` voices cleanly to `IDLE` (`0` stuck voices).
- **`VU3` (`MIDI Poly` Clone-First Stealing in `3x` @ `Max Voices = 12`):** Hold 4 notes (`60, 64, 67, 71` → `12` voices). Press transient 5th note (`65`): verify all 4 original notes STILL have an active primary voice (zero chord-note drops!), `65` sounds immediately by stealing 1 clone, and releasing the 4 old notes + pressing 3 new notes settles cleanly to `12` voices (`4 × 3`) after `> 40 ms`.
- **`VU4` (`MIDI Poly` Adaptive `Fill` @ `Max Voices = 12`):**
  - Staggered 4-note chord (`60 @ 0 ms`, `64 @ 8 ms`, `67 @ 16 ms`, `71 @ 24 ms`): immediately after `24 ms`, exactly `4` active voices (zero premature clone churn!); after `> 40 ms` debounce, all `12` voices active (`3` per note).
  - Press transient 5th note (`65`) for `20 ms` and release: steals only 1 clone, all 4 primaries uninterrupted, and tops back up to `12` cleanly after debounce.
  - Hold 2 notes (`60, 67` → `6 + 6`), add 3rd note (`64`), wait `> 40 ms` → smoothly rebalances to `4 + 4 + 4 = 12` voices with zero NaN/Inf and bounded peak jump (no hard click).
- **`VU5` (`MIDI Mono` Unison `2x / 4x / Fill` & Click-Free Live Reduction):**
  - `Max Voices = 8`, `MIDI Mono`, `4x`: `Note-On(60)` → `4` active voices, symmetric stereo panning (`L` and `R` decorrelated, mean pan `0.0`).
  - Legato `Note-On(67)` while holding `60` (`Portamento = Legato`, `Glide = 200 ms`): all `4` voices stay `ACTIVE` (no `STEALING`, no gain dip to `0`), all `4` glide smoothly from `60` toward `67` in lockstep.
  - Switch `voiceUnison` live `4x -> Off (1x)` while holding `67`: clones fade out smoothly (max sample-to-sample jump bounded, no hard click!), and once `IDLE`, `active_voices == 1` and `voiceCeiling` restores to `1`.
  - `Fill` @ `Max Voices = 8` → `8` active voices on 1 mono note; `Note-Off` silences all `8` to `IDLE`.
- **`VU6` (`Scale` & `MIDI Chord` Unison `2x / 3x / 4x / Fill`):**
  - `Scale` (`3rd Above`, `nBase = 1`) + `4x` → `4` voices fanned symmetrically `[-1..+1]`; + `Fill` @ `Max Voices = 8` → `8` voices.
  - `Scale` / `MIDI Chord` (`SATB`, `nBase = 4`) + `2x` @ `Max Voices = 8` → `8` voices; slots `0..3` keep exact base roles/notes; bass copies stay within `|pan| <= 0.25`; upper-voice copies fan symmetrically without clipping.
  - Live toggle `Off -> 2x -> Fill -> Off` keeps base slots `0..nBase-1` continuous (zero gain reset on base slots).
- **`VU7` (Portamento 1:1 Chord Pairing with Unison):**
  - `MIDI Poly`, `Portamento = Legato`, `Glide = 500 ms`, `voiceUnison = 2x`: hold `C4-E4-G4`, release, immediately play `F4-A4-C5`. Verify both voices of `F4` start gliding from `E4` (same start factor/MIDI!), both voices of `A4` from `G4`, etc. — clones never consume another chord tone's `recent[]` entry.
- **`VU8` (Reconfigure-Swap Continuity):**
  - Hold 2-note chord in `MIDI Poly` with `Fill` (`Max Voices = 8`), trigger `FFT 2048 -> 4096` swap via `pl_instance_service()`, pump blocks through priming + 15-ms crossfade → zero NaN/Inf, all `8` voices survive on the new engine!
- **`VU9` (Humanize + WP-98 Formant Spread Diversity on Unison Clones):**
  - `MIDI Mono` `4x` with `Humanize = 60 %`, `Formant Spread = 10 %`, `Spread = 100 %`: verify active voices have distinct humanize telemetry (`delayMs`, `cents`, `formantPct`) and finite stereo output (`L != R`).
- **`VU10` (`PL_RT_CHECK` & Stress):**
  - Rapid mode switches, chord storms, sustain pedal storms, live `voiceUnison` sweeps (`0..4`), odd block sizes (`1 / 33 / 64 / 128 / 512`): `0` RT allocations/locks, `0` NaN/Inf, `0` stuck voices after `All-Notes-Off`.

### 6.2 Existing Tests to Update
- `tests/params_test.c`: append `"voiceUnison"` to `kExpectedIds[]`, add `"voiceUnison"` to `is_automatable()`, update `81 -> 82` assertions, verify 5 choice labels (`Off (1x)`..`Fill`).
- `tests/dpf_adapter_test.cpp`: update `81 -> 82` parameter count checks and add a quick end-to-end `voiceUnison` check in `MIDI Poly` / `MIDI Mono`.
- `tests/dpf_presets_test.cpp`: verify backward compatibility of an 81-parameter JSON preset (missing `voiceUnison` defaults to `0.0`).

### 6.3 Mandatory Build, Sanitizer & UI Verification Gates
1. **Core build (0 warnings):**
   ```bash
   cmake -S . -B build-core -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF
   cmake --build build-core --parallel
   ctest --test-dir build-core --output-on-failure -R "^(voice_unison|fixed_stack|poly_portamento|unified_mode|free_mode|harmony|formant_humanize|humanize_test|detector_sync|router|state|params_descriptor|params_contract|parameters_doc_up_to_date|offline_render|instance_render|overload)$"
   ```
2. **Bit-identity check:**
   `git diff main -- tests/baseline/offline_render.txt tests/baseline/instance_render.txt` MUST be empty (`0` bytes).
   `git diff main -- tests/baseline/params_golden.txt` MUST show ONLY the 1 new `voiceUnison` line.
3. **Parameter coverage:**
   `python3 tests/ui_param_coverage.py` → **82/82 PASS**.
4. **DPF build & tests:**
   ```bash
   make dpf
   make test-dpf
   cmake -S . -B build-dpf-test -DCMAKE_BUILD_TYPE=Release -DPL_WITH_JUCE=OFF -DPL_WITH_DPF=ON -DPL_BUILD_TESTS=ON
   cmake --build build-dpf-test --parallel --target pl_dpf_adapter_test pl_dpf_presets_test pl_dpf_viz_test
   ctest --test-dir build-dpf-test --output-on-failure -R "^(dpf_adapter|dpf_presets|dpf_viz)$"
   ```
5. **Sanitizers (ASan/UBSan + TSan):**
   - ASan/UBSan (`-O1`, `PL_RT_CHECK=OFF`): run `voice_unison`, `poly_portamento`, `unified_mode`, `harmony`, `state`, `params_descriptor`, `dpf_adapter` → **0 errors / 0 leaks**.
   - TSan (`-O1`, `PL_RT_CHECK=OFF`): run `voice_unison`, `poly_portamento`, `unified_mode` → **0 data races**.
6. **UI Visual Verification (Xvfb `:95` — NEVER `:99..:106`):**
   Capture screenshots to `tmp/wp100_ui/` at `1140×800` and `760×640` showing:
   - `Voices & Mix` tab with `Voice Unison` (`1x | 2x | 3x | 4x | Fill`) active in `MIDI Poly` and `MIDI Mono`
   - Signal Chain Card 3 + Piano-Roll badge with active Unison tag (`MIDI Mono · 4/8 · 4x`, `Scale · ... · Fill`, `MIDI Poly · Voice Fill`)
   Verify zero clipping, zero text overlap, zero unwanted scrollbars.
