/*
 * PitchLab - PL_Instance: audio processing, freeze, harmony & mode dispatch
 * (WP-121 Stage 4 split & instance_process_chunk decomposition).
 */

#include "pl_instance_internal.h"

void pl_inst_mono_stack_clear(PL_Instance* s)
{
    s->monoStackCount = 0;
}

static int mono_stack_find(const PL_Instance* s, int note)
{
    int i;
    for (i = 0; i < s->monoStackCount; ++i)
        if (s->monoStack[i] == note)
            return i;
    return -1;
}

/* Note oben auf den Stapel legen. Eine bereits gehaltene Note wird zuerst
 * entfernt: nach dem erneuten Anschlag ist sie die oberste und klingt. */
static void mono_stack_push(PL_Instance* s, int note)
{
    int idx = mono_stack_find(s, note);
    if (idx >= 0) {
        int i;
        for (i = idx; i + 1 < s->monoStackCount; ++i)
            s->monoStack[i] = s->monoStack[i + 1];
        s->monoStackCount--;
    }
    if (s->monoStackCount
        < (int)(sizeof(s->monoStack) / sizeof(s->monoStack[0])))
        s->monoStack[s->monoStackCount++] = note;
}

/* Note aus dem Stapel entfernen - auch aus der Mitte. Eine nicht enthaltene
 * Note aendert nichts (Note-Off einer nicht oben liegenden Note). */
static void mono_stack_remove(PL_Instance* s, int note)
{
    const int idx = mono_stack_find(s, note);
    int i;
    if (idx < 0)
        return;
    for (i = idx; i + 1 < s->monoStackCount; ++i)
        s->monoStack[i] = s->monoStack[i + 1];
    s->monoStackCount--;
}

static int mono_stack_top(const PL_Instance* s)
{
    return (s->monoStackCount > 0) ? s->monoStack[s->monoStackCount - 1] : -1;
}

/* Bringt den Klingen-Zustand auf den obersten Stapelton:
 *   - gleiche Note klingt bereits: nichts tun (kein neues Einschwingen),
 *   - andere Note: laufende Stimme uebernehmen (kein Fade, kein Warmup),
 *   - keine Stimme aktiv (erster Ton aus der Stille): regulaerer Start mit
 *     Einblendung - das ist der Schutz gegen Knackser,
 *   - Stapel leer: klingende Note loesen (Gate zu, Stimme in den Ruhezustand).
 * Nur Audio-Thread, kein Alloc, kein Lock. */
static void mono_stack_apply(PL_Instance* s, int velocity)
{
    const int top = mono_stack_top(s);

    if (top < 0) {
        if (s->monoPolyPlayedNote >= 0 && s->polySwap != NULL)
            pl_poly_swap_note_off(s->polySwap, s->monoPolyPlayedNote);
        s->monoPolyPlayedNote = -1;
        return;
    }
    if (s->polySwap == NULL)
        return;
    if (top == s->monoPolyPlayedNote)
        return;                       /* gleiche Note: Klang unveraendert */
    if (pl_poly_swap_note_takeover_vel(s->polySwap, top, velocity) < 0) {
        /* Keine laufende Stimme (erster Ton aus der Stille, oder die Stimme
         * ist nach einer Panik bereits ausgelaufen): regulaerer Start. */
        pl_poly_swap_note_on(s->polySwap, top, velocity);
    }
    s->monoPolyPlayedNote = top;
}

/* WP-46 Schritt 3/4/5: Modi, die ueber den Poly-Motor laufen.
 *   FREE      : feste Referenznote, Gate offen, EINE wirksame Stimme.
 *   REFERENCE : gehaltene Stimme, Faktor direkt per Override (nicht ueber die
 *               Notenmathematik), Gate folgt "voiced", EINE wirksame Stimme.
 *   MIDI_MONO : "MIDI_POLY mit genau einer Stimme" - Noten laufen wie im
 *               Poly-Pfad durch den Stimmen-Pool, das Gate wird neutral aus
 *               den gehaltenen Noten abgeleitet, wirksame Grenze 1.
 *   MIDI_POLY : unveraendert (volle Stimmenzahl, neutrales Gate).
 * Damit ist kein Modus mehr auf dem Mono-Codec. */

void pl_inst_clear_poly_keys(PL_Instance* s)
{
    int n;
    for (n = 0; n < 128; ++n) {
        s->polyKeyDown[n] = 0;
        s->polySustained[n] = 0;
    }
}

/* WP-87b: clear active MIDI/MPE/CLAP note tracking and pending bends. */
static void inst_clear_tracked_notes(PL_Instance* s)
{
    int i;
    for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
        s->polyTracked[i].active = 0;
        s->polyTracked[i].keyDown = 0;
        s->polyTracked[i].note = -1;
        s->polyTracked[i].channel = 0;
        s->polyTracked[i].noteId = 0;
        s->polyTracked[i].order = 0ull;
    }
    s->polyTrackedCount = 0;
    s->polyTrackedSeq = 0ull;
    for (i = 0; i < 17; ++i)
        s->mpeChanPendingBend[i] = 0.0f;
    s->voiceOverflowHoldSec = 0.0f;
    s->voiceOverflowPeakExcess = 0;
}

void pl_inst_clear_mpe_input_state(PL_Instance* s)
{
    int i;
    if (s == NULL) return;
    inst_clear_tracked_notes(s);
    for (i = 0; i < 17; ++i) {
        s->mpeRpnMsb[i] = -1;
        s->mpeRpnLsb[i] = -1;
    }
    s->mpeLowerMembers = 0;
    s->mpeUpperMembers = 0;
    s->mpeMemberBendRange = 48;
    atomic_store_explicit(&s->uiMidiInHeldVoices, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiVoiceLimitOverflow, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiMpeInZoneActive, 0, memory_order_relaxed);
}

/* WP-87b: block-local incoming MPE mode (0 Auto, 1..3 forced ranges). */
static int inst_mpe_in_mode(const PL_Instance* s)
{
    return pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MPE_IN_MODE) + 0.5f), 0, 3);
}

static int inst_mpe_forced_bend_range(int mpeInMode)
{
    if (mpeInMode == PL_MPE_IN_MODE_48ST) return 48;
    if (mpeInMode == PL_MPE_IN_MODE_24ST) return 24;
    if (mpeInMode == PL_MPE_IN_MODE_12ST) return 12;
    return 0;
}

static int inst_mpe_is_member_raw(const PL_Instance* s, int mpeInMode, int ch)
{
    if (ch < 1 || ch > 16) return 0;
    if (inst_mpe_forced_bend_range(mpeInMode) > 0) return (ch >= 2 && ch <= 16) ? 1 : 0;
    if (s->mpeLowerMembers > 0 && ch >= 2 && ch <= 1 + s->mpeLowerMembers) return 1;
    if (s->mpeUpperMembers > 0 && ch >= 16 - s->mpeUpperMembers && ch <= 15) return 1;
    return 0;
}

static int inst_mpe_classify_channel(const PL_Instance* s, int mpeInMode, int ch, int* bendRangeOut)
{
    if (bendRangeOut != NULL) *bendRangeOut = 0;
    if (!inst_mpe_is_member_raw(s, mpeInMode, ch)) return 0;
    if (bendRangeOut != NULL) {
        const int forced = inst_mpe_forced_bend_range(mpeInMode);
        *bendRangeOut = (forced > 0) ? forced : pl_inst_clamp(s->mpeMemberBendRange, 1, 96);
    }
    return 1;
}

/* WP-87b: MIDI MCM/RPN parser (CC101/100 = RPN select, CC6 = data MSB). */
static void inst_mpe_handle_cc(PL_Instance* s, int mpeInMode, int ch, int cc, int val)
{
    int msb, lsb;
    if (ch < 1 || ch > 16) return;
    if (cc == 101) {
        s->mpeRpnMsb[ch] = pl_inst_clamp(val, 0, 127);
        return;
    }
    if (cc == 100) {
        s->mpeRpnLsb[ch] = pl_inst_clamp(val, 0, 127);
        return;
    }
    if (cc != 6) return;
    msb = s->mpeRpnMsb[ch];
    lsb = s->mpeRpnLsb[ch];
    if (msb < 0 || lsb < 0) return;
    if (msb == 0 && lsb == 6) {
        const int n = pl_inst_clamp(val, 0, 15);
        if (ch == 1) {
            s->mpeLowerMembers = n;
            if (n > 0 && !(s->mpeMemberBendRange >= 1 && s->mpeMemberBendRange <= 96))
                s->mpeMemberBendRange = 48;
        } else if (ch == 16) {
            s->mpeUpperMembers = n;
        }
    } else if (msb == 0 && lsb == 0) {
        if (inst_mpe_is_member_raw(s, mpeInMode, ch))
            s->mpeMemberBendRange = pl_inst_clamp(val, 1, 96);
    }
}

/* WP-87b: active-note table helpers (fixed size, zero allocation). */
static PL_TrackedMidiNote* inst_tracked_find(PL_Instance* s, int note, int channel, int32_t noteId)
{
    int i;
    for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
        PL_TrackedMidiNote* t = &s->polyTracked[i];
        if (!t->active) continue;
        if (noteId > 0) {
            if (t->noteId == noteId) return t;
        } else if (channel > 0) {
            if (t->channel == channel && t->noteId == 0 && (note < 0 || t->note == note)) return t;
        } else if (t->channel == 0 && t->noteId == 0 && t->note == note) {
            return t;
        }
    }
    return NULL;
}

/* WP-87b polish: release lookup supporting CLAP wildcard note_id == -1
 * (noteId == 0). Matches exact noteId first, otherwise picks the OLDEST active
 * entry on (channel, note) — including entries originally started with a CLAP
 * noteId > 0 — so overlapping same-key notes (bar 10.2 -> 10.3) release ONLY
 * the older note and never leak zombie entries in polyTracked[]. */
static PL_TrackedMidiNote* inst_tracked_find_for_release(PL_Instance* s, int note, int channel,
                                                         int32_t noteId, int preferKeyDown)
{
    int i;
    PL_TrackedMidiNote* best = NULL;

    if (noteId > 0) {
        for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
            PL_TrackedMidiNote* t = &s->polyTracked[i];
            if (t->active && t->noteId == noteId) return t;
        }
        return NULL;
    }

    /* Pass 1: channel-scoped match (matches both CLAP noteId > 0 and MPE). */
    if (channel > 0) {
        for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
            PL_TrackedMidiNote* t = &s->polyTracked[i];
            if (!t->active) continue;
            if (t->channel != channel) continue;
            if (note >= 0 && t->note != note) continue;
            if (best == NULL || (preferKeyDown && t->keyDown > best->keyDown) ||
                ((!preferKeyDown || t->keyDown == best->keyDown) && t->order < best->order)) {
                best = t;
            }
        }
        if (best != NULL) return best;
    }

    /* Pass 2: wildcard channel or cross-channel fallback on matching key. */
    if (note >= 0) {
        for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
            PL_TrackedMidiNote* t = &s->polyTracked[i];
            if (!t->active || t->note != note) continue;
            if (best == NULL || (preferKeyDown && t->keyDown > best->keyDown) ||
                ((!preferKeyDown || t->keyDown == best->keyDown) && t->order < best->order)) {
                best = t;
            }
        }
    }
    return best;
}

static PL_TrackedMidiNote* inst_tracked_add(PL_Instance* s, int note, int channel, int32_t noteId)
{
    PL_TrackedMidiNote* t = inst_tracked_find(s, note, channel, noteId);
    int i;
    if (t != NULL) {
        t->keyDown = 1;
        t->order = ++s->polyTrackedSeq;
        return t;
    }
    for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
        if (!s->polyTracked[i].active) {
            t = &s->polyTracked[i];
            t->active = 1;
            t->keyDown = 1;
            t->note = note;
            t->channel = channel;
            t->noteId = noteId;
            t->order = ++s->polyTrackedSeq;
            s->polyTrackedCount++;
            return t;
        }
    }
    return NULL;
}

static void inst_tracked_remove(PL_Instance* s, PL_TrackedMidiNote* t)
{
    if (t == NULL || !t->active) return;
    t->active = 0;
    t->keyDown = 0;
    t->note = -1;
    t->channel = 0;
    t->noteId = 0;
    t->order = 0ull;
    if (s->polyTrackedCount > 0) s->polyTrackedCount--;
}

/* WP-87b: priority classification on input overflow. High priority events are
 * never dropped before expression-class events. */
static int inst_midi_in_is_expression(int tp)
{
    return (tp == PL_MIDIIN_PITCH_BEND || tp == PL_MIDIIN_MOD_WHEEL ||
            tp == PL_MIDIIN_CHANNEL_PRESSURE || tp == PL_MIDIIN_POLY_AFTERTOUCH ||
            tp == PL_MIDIIN_NOTE_TUNING || tp == PL_MIDIIN_NOTE_PRESSURE ||
            tp == PL_MIDIIN_NOTE_BRIGHTNESS)
               ? 1
               : 0;
}

/* WP-114d: setzt die Harmony-Retrigger-Erkennung auf "kein Vorzustand". */
void pl_inst_reset_harmony_prev(PL_Instance* s)
{
    int i;
    if (s == NULL)
        return;
    s->prevHarmonyCount = 0;
    for (i = 0; i < PL_MAX_VOICES; ++i)
        s->prevHarmonyNotes[i] = -1;
}

/* WP-105: gemeinsames Rucksetzen der Humanize-UI-Atomics. */
void pl_inst_reset_ui_humanize_atomics(PL_Instance* s)
{
    int v;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        atomic_store_explicit(&s->uiVoiceHumCents[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumDelayMs[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumFormantPct[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumGain[v], 1.0f,
                              memory_order_relaxed);
    }
}

/* WP-105: Mod-Wheel/Channel-Pressure/Poly-Aftertouch an die Stimmen
 * weitergeben. Rueckgabe 1 = Event war eine dieser drei Arten. */
static int instance_forward_midi_expr(PL_Instance* s, const PL_MidiInEvent* e)
{
    if (e->type == PL_MIDIIN_MOD_WHEEL) {
        pl_poly_swap_set_mod_wheel(s->polySwap,
            (float)pl_inst_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    if (e->type == PL_MIDIIN_CHANNEL_PRESSURE) {
        pl_poly_swap_set_channel_pressure(s->polySwap,
            (float)pl_inst_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    if (e->type == PL_MIDIIN_POLY_AFTERTOUCH) {
        pl_poly_swap_set_poly_aftertouch(s->polySwap, e->note,
            (float)pl_inst_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    return 0;
}

/* 1, solange der Wunsch einer Kategorie noch nicht uebernommen ist. */

static void engine_process(PL_Instance* s,
                           const float* const* in, float* const* out,
                           int nCh, int nSamples)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_process(s->polySwap, in, out, nCh, nSamples);
}

/* WP-46 Schritt 6: definierter Rueckfall, wenn der Poly-Pool NICHT bereit ist
 * (vor dem ersten prepare() oder nach einem fehlgeschlagenen Aufbau). Es gibt
 * keinen Codec-Ersatzpfad mehr. Statt zu schweigen oder zu abstuerzen wird der
 * gesaeuberte Eingang trocken durchgereicht (NaN/Inf -> 0, Denormale -> 0):
 * kein Absturz, kein NaN, keine Allokation, kein Lock, kein Zustand.
 *
 * Wichtig: Der Normalfall (Pool bereit) erreicht diese Funktion nie - alle
 * vier Modi laufen dann ueber den Poly-Motor mit eigener PL_Mix-Instanz. */
static void run_dry_fallback(const float* const* in, float* const* out,
                             int nIn, int nOut, int nSamples)
{
    int ch, i;

    if (out == NULL || nSamples <= 0)
        return;
    if (in == NULL || in[0] == NULL) {
        for (ch = 0; ch < nOut; ++ch)
            if (out[ch] != NULL)
                memset(out[ch], 0, (size_t)nSamples * sizeof(float));
        return;
    }
    for (i = 0; i < nSamples; ++i) {
        const float v0 = pl_inst_audio_sanitize(in[0][i]);
        for (ch = 0; ch < nOut; ++ch) {
            if (out[ch] == NULL)
                continue;
            if (ch > 0 && ch < nIn && in[ch] != NULL)
                out[ch][i] = pl_inst_audio_sanitize(in[ch][i]);
            else
                out[ch][i] = v0;
        }
    }
}

/* WP-99: Fixed-Stack-Aufloesung.
 *
 * Reine Rechnung im Audio-Thread, ausschliesslich Stack-Speicher, keine
 * Allokation. Aus den acht Slot-Offsets wird die klingende Stimmenliste:
 *   - fillToMax != 0: aktive Slots zyklisch bis maxVoices wiederholen.
 *   - sonst: genau min(aktiveSlots, maxVoices) Stimmen.
 * Die Pan-Positionen sind symmetrisch ueber -1..+1 verteilt und stabil nach
 * (Offset, Slot-Index) sortiert: identische Unison-Stimmen faechern gleich-
 * maessig auf, unterschiedliche Intervalle laufen von tief (links) nach hoch
 * (rechts). Rueckgabe: Anzahl aktiver Stimmen (0 = alle Slots Off -> Wet
 * bleibt still). */
static int resolve_fixed_stack(const int slots8[PL_STACK_MAX_SLOTS],
                               int fillToMax, int maxVoices,
                               int outOffsets[PL_MAX_VOICES],
                               int outNotes[PL_MAX_VOICES],
                               float outFactors[PL_MAX_VOICES],
                               float outPans[PL_MAX_VOICES])
{
    int active[PL_STACK_MAX_SLOTS];
    int order[PL_MAX_VOICES];
    int nAct = 0;
    int nOut, k, v;

    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;

    for (k = 0; k < PL_STACK_MAX_SLOTS; ++k) {
        int st = slots8[k];
        if (st <= PL_STACK_SLOT_OFF)
            continue;
        if (st < PL_STACK_SLOT_MIN_ST) st = PL_STACK_SLOT_MIN_ST;
        if (st > PL_STACK_SLOT_MAX_ST) st = PL_STACK_SLOT_MAX_ST;
        active[nAct++] = st;
    }
    if (nAct == 0)
        return 0;

    if (fillToMax != 0 && maxVoices > nAct)
        nOut = maxVoices;
    else
        nOut = (nAct < maxVoices) ? nAct : maxVoices;

    for (v = 0; v < nOut; ++v) {
        const int st = (fillToMax != 0) ? active[v % nAct] : active[v];
        outOffsets[v] = st;
        outNotes[v]   = pl_inst_clamp(60 + st, 0, 127);
        outFactors[v] = exp2f((float)st / 12.0f);
    }

    /* Stabile Einfuege-Sortierung (hoechstens 16 Elemente) nach
     * (Offset, Slot-Index): gleiche Offsets behalten ihre Reihenfolge. */
    for (v = 0; v < nOut; ++v)
        order[v] = v;
    for (v = 1; v < nOut; ++v) {
        const int idx = order[v];
        int j = v - 1;
        while (j >= 0) {
            const int a = order[j];
            const int before = (outOffsets[a] < outOffsets[idx])
                || (outOffsets[a] == outOffsets[idx] && a < idx);
            if (before)
                break;
            order[j + 1] = order[j];
            --j;
        }
        order[j + 1] = idx;
    }

    if (nOut == 1) {
        outPans[0] = 0.0f;
    } else {
        for (v = 0; v < nOut; ++v) {
            const int slot = order[v];
            outPans[slot] = -1.0f + 2.0f * (float)v / (float)(nOut - 1);
        }
    }
    return nOut;
}

/* WP-100: Unison-Erweiterung der Harmonizer-Aufloesung (Scale / MIDI Chord).
 *
 * Reine Stack-Arbeit, keine Allokation. Die Basis-Rollen bleiben IMMER in den
 * Slots 0..nBase-1; Kopien fuellen die Slots danach, damit ein Live-Wechsel
 * von Voice Unison keine bestehende Harmoniestimme verschiebt. Das Panning
 * bleibt choebalanced: einstimmige Voicings faechern voll [-1..+1], der Bass
 * eines mehrstimmigen Satzes bleibt eng um die Mitte, Oberstimmen paaren sich
 * symmetrisch um ihre Basisposition. */
static int expand_harmony_unison(const PL_HarmonyResult* base,
                                 int unisonMode, int maxVoices,
                                 int outNotes[PL_MAX_VOICES],
                                 float outFactors[PL_MAX_VOICES],
                                 float outPans[PL_MAX_VOICES],
                                 uint8_t outRoles[PL_MAX_VOICES])
{
    int nBase, nOut, v, b;
    int cnt[PL_MAX_VOICES];

    if (base == NULL)
        return 0;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    nBase = pl_inst_min(base->nVoices, maxVoices);
    if (nBase <= 0)
        return 0;

    /* Exakter Bypass: Off (1x) ist bit-identisch zum Bestand. */
    if (unisonMode == PL_UNISON_OFF) {
        for (v = 0; v < nBase; ++v) {
            outNotes[v]   = base->targetMidi[v];
            outFactors[v] = base->factor[v];
            outPans[v]    = base->pan[v];
            outRoles[v]   = base->role[v];
        }
        return nBase;
    }

    if (unisonMode == PL_UNISON_FILL)
        nOut = maxVoices;
    else
        nOut = pl_inst_min(nBase * (unisonMode + 1), maxVoices);

    for (v = 0; v < nOut; ++v) {
        b = v % nBase;
        outNotes[v]   = base->targetMidi[b];
        outFactors[v] = base->factor[b];
        outRoles[v]   = base->role[b];
    }
    for (b = 0; b < nBase; ++b)
        cnt[b] = (b < nOut) ? ((nOut - 1 - b) / nBase + 1) : 0;

    for (v = 0; v < nOut; ++v) {
        const int r = v / nBase;
        b = v % nBase;
        if (cnt[b] <= 1) {
            outPans[v] = base->pan[b];
        } else if (nBase == 1) {
            outPans[v] = -1.0f + 2.0f * (float)r / (float)(cnt[0] - 1);
        } else if (base->role[b] == PL_HROLE_BASS) {
            outPans[v] = -0.25f + 0.50f * (float)r / (float)(cnt[b] - 1);
        } else {
            outPans[v] = base->pan[b] * 0.70f
                       + (-0.30f + 0.60f * (float)r / (float)(cnt[b] - 1));
        }
    }
    return nOut;
}

/* WP-46 Schritt 3/5: Audioblock fuer die gehaltene Poly-Stimme (FREE und
 * REFERENCE).
 *
 * Es gibt keine Event-Segmentierung: beide Modi sind nicht MIDI-getrieben,
 * die gehaltene Stimme klingt ueber den ganzen Block. Der Kanalpfad entspricht
 * dem des Poly-Zweigs (Dry/Wet, Gate und Limiter liegen in der PL_Mix-Instanz
 * der Poly-Engine); die intern monophone Engine dupliziert in[0] bei Bedarf
 * selbst auf beide Kanaele. Keine Allokation, kein Lock. */
static void run_held_poly_block(PL_Instance* s, const float* const* in,
                                float* const* out, int nOut, int nSamples)
{
    const int effCh = pl_inst_min(nOut, s->polyChannels);
    const float* segIn[2] = { NULL, NULL };
    float* segOut[2] = { NULL, NULL };
    int ch, i;

    if (s == NULL || s->polySwap == NULL || in == NULL || out == NULL
        || in[0] == NULL || nSamples <= 0)
        return;

    /* WP-114: Der Motor erhaelt den Freeze-Ausgang (bzw. bei Freeze = Off
     * den bit-identischen Live-Eingang). Der Puffer ist nicht mit `out`
     * aliast, ein In-Place-Schutz-Copy ist daher nicht noetig. */
    if (s->blockMonoIn != NULL) {
        segIn[0] = s->blockMonoIn;
    } else if (s->monoScratch != NULL && s->monoScratchCap >= nSamples) {
        for (i = 0; i < nSamples; ++i)
            s->monoScratch[i] = in[0][i];
        segIn[0] = s->monoScratch;
    } else {
        segIn[0] = in[0];
    }
    for (ch = 0; ch < effCh; ++ch) {
        segIn[ch]  = (ch == 0) ? segIn[0] : NULL;
        segOut[ch] = out[ch];
    }

    if (s->blockFreezeActive != 0 && s->liveDryScratch != NULL
        && s->liveDryScratchCap >= nSamples) {
        pl_poly_swap_set_dry_override(s->polySwap, s->liveDryScratch,
                                      nSamples);
    }
    engine_process(s, (const float* const*)segIn, segOut,
                   effCh, nSamples);

    for (ch = effCh; ch < nOut; ++ch)
        if (out[ch] != NULL)
            memset(out[ch], 0, (size_t)nSamples * sizeof(float));
}

/* ------------------------------------------------------------------ */
/*               WP-114b: Freeze / Sustain Routing                    */
/* ------------------------------------------------------------------ */

static void freeze_capture_reset_accum(PL_Instance* s)
{
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
}

static void freeze_capture_finalize(PL_Instance* s)
{
    float f0;
    if (s->freezeRecLogF0Weight > 1.0e-6f) {
        const float avgLog = s->freezeRecLogF0Sum / s->freezeRecLogF0Weight;
        f0 = (isfinite(avgLog)) ? powf(2.0f, avgLog) : 0.0f;
    } else {
        f0 = s->freezeLastDetF0;
    }
    if (!isfinite(f0) || f0 <= 20.0f)
        f0 = 220.0f;
    s->freezeCapturedF0 = f0;
    s->freezeLiveLastF0 = f0;
    freeze_capture_reset_accum(s);
}

/* Processes all four momentary sources (DAW parameter, UI hold, CC64 when
 * sustainMode == Freeze, dedicated Freeze MIDI CC) with OR semantics and
 * drives the unified Hold-to-Sample edge state machine. CC64 is consumed when
 * routed to Freeze so it never sustains MIDI notes. */
static void instance_handle_freeze_triggers(PL_Instance* s,
                                            PL_MidiInEvent* sel, int* nSelPtr,
                                            int sustainMode, int freezeMidiCc,
                                            int* releaseSustainedOut)
{
    int k, outN = 0;
    const int nSel = (nSelPtr != NULL) ? *nSelPtr : 0;

    if (s == NULL)
        return;
    if (releaseSustainedOut != NULL)
        *releaseSustainedOut = 0;
    /* Audit D1: CC64 routing change must also release the chord detector's
     * sustain state (HARMONY_CHORD tracks it in PL_ChordDetect, not in the
     * poly key mirror). */
    if ((s->polySustainDown != 0 || s->chordDetect.sustainPedal != 0)
        && (sustainMode != 0 || s->prevSustainMode != 0)) {
        if (releaseSustainedOut != NULL)
            *releaseSustainedOut = 1;
    }

    if (s->freeze != NULL
        && atomic_exchange_explicit(&s->freezeUiClear, 0,
                                    memory_order_relaxed) != 0) {
        pl_freeze_unfreeze(s->freeze);
    }

    if (freezeMidiCc != s->freezeCcTracked) {
        s->freezeCcTracked = freezeMidiCc;
        s->freezeCcDown = 0;
    }

    if (s->freeze != NULL && sel != NULL) {
        for (k = 0; k < nSel; ++k) {
            PL_MidiInEvent ev = sel[k];
            if (ev.type == PL_MIDIIN_SUSTAIN) {
                s->freezePedalDown = (ev.value >= 64) ? 1 : 0;
                if (sustainMode != 0)
                    continue;   /* CC64 an Freeze geroutet: konsumieren */
                sel[outN++] = ev;
            } else if (ev.type == PL_MIDIIN_CC) {
                if (freezeMidiCc >= 1 && freezeMidiCc <= 119
                    && ev.note == freezeMidiCc) {
                    s->freezeCcDown = (ev.value >= 64) ? 1 : 0;
                }
                sel[outN++] = ev;
            } else {
                sel[outN++] = ev;
            }
        }
        if (nSelPtr != NULL)
            *nSelPtr = outN;
    }

    if (s->freeze != NULL) {
        const int paramDown =
            pl_inst_bget(s, PL_PARAM_FREEZE_ACTIVE) > 0.5f ? 1 : 0;
        const int uiDown =
            atomic_load_explicit(&s->freezeUiHold, memory_order_relaxed)
                ? 1 : 0;
        const int cc64Down = (sustainMode == 1) ? s->freezePedalDown : 0;
        const int ccDown = (freezeMidiCc >= 1 && freezeMidiCc <= 119)
            ? s->freezeCcDown : 0;
        const int anyHold =
            (paramDown || uiDown || cc64Down || ccDown) ? 1 : 0;
        if (anyHold != s->freezeHoldAnyPrev) {
            pl_freeze_trigger_edge(s->freeze, anyHold);
            s->freezeHoldAnyPrev = anyHold;
        }
    }
    s->prevSustainMode = sustainMode;
}

/* Gibt alle noch per Sustain gehaltenen, aber nicht mehr gedrueckten Noten
 * frei (Sicherheitsnetz beim Umschalten von CC64-Routing). */
static void instance_release_sustained_only(PL_Instance* s)
{
    int n;
    const int hadMono = (s->monoStackActivePrev != 0);
    /* Audit D1: Beim Wechsel CC64 Hold -> Freeze darf der Akkorddetektor
     * keinen haengenden Sustain mehr behalten. */
    pl_chord_detect_sustain(&s->chordDetect, 0);
    for (n = 0; n < 128; ++n) {
        if (!s->polySustained[n])
            continue;
        s->polySustained[n] = 0;
        if (!s->polyKeyDown[n]) {
            mono_stack_remove(s, n);
            if (s->polySounding > 0)
                s->polySounding--;
            if (s->polySwap != NULL)
                pl_poly_swap_note_off(s->polySwap, n);
        }
    }
    s->polySustainDown = 0;
    if (hadMono && s->monoStackCount > 0)
        mono_stack_apply(s, 100);
}

void pl_instance_freeze_ui_hold(PL_Instance* inst, int down)
{
    if (inst == NULL)
        return;
    atomic_store_explicit(&inst->freezeUiHold, down ? 1 : 0,
                          memory_order_relaxed);
}

void pl_instance_freeze_ui_clear(PL_Instance* inst)
{
    if (inst == NULL)
        return;
    atomic_store_explicit(&inst->freezeUiClear, 1, memory_order_relaxed);
}

static void add_out_event(PL_MidiOutEvent* arr, int max, int* count,
                          int nSamples, int offset, const PL_MidiEvent* e)
{
    if (arr == NULL || count == NULL || e == NULL)
        return;
    if (*count >= max)
        return;
    arr[*count].sampleOffset = pl_inst_clamp(offset, 0, pl_inst_max(0, nSamples - 1));
    arr[*count].event = *e;
    (*count)++;
}

/* WP-87a: push one MIDI event into the latency-compensated ring (audio path). */
static void push_delay_event(PL_Instance* s, long long emitSample, const PL_MidiEvent* ev)
{
    if (s->midiDelay == NULL || ev == NULL) return;
    if (!pl_midi_delay_push(s->midiDelay, emitSample, ev))
        atomic_fetch_add_explicit(&s->dropped[PL_EVENT_DELAY], 1ull, memory_order_relaxed);
}

/* WP-87a polish: instantaneous block RMS for the fast MIDI velocity/pressure
 * envelope. Non-finite values count as 0; allocation-free. */
static float midi_env_block_rms(const float* buf, int nSamples)
{
    double sum = 0.0;
    int i;

    if (buf == NULL || nSamples <= 0) return 0.0f;
    for (i = 0; i < nSamples; ++i) {
        const float x = isfinite(buf[i]) ? buf[i] : 0.0f;
        sum += (double)x * (double)x;
    }
    return (float)sqrt(sum / (double)nSamples);
}

/* Block-local context shared across instance_process_chunk() phases. */
typedef struct {
    int doPanic;
    int panicClearsChord;
    int midiOutMode;
    int freeMode;
    int refPolyMode;
    int polyMode;
    int monoPolyMode;
    int harmonyScaleMode;
    int harmonyChordMode;
    int fixedStackMode;
    int srcBlock;
    int detOnset;
    int nSel;
    int evDropped;
    int nonExprDropped;
    int freezeActiveNow;
    int sustainReleaseNeeded;
    int freezeStateNow;
    int freezeFollowLive;
    int detFramesProduced;
    float freezeFollowComp;
    float freezeFollowSemis;
    const float* engMonoIn;
    uint16_t harmonyMaskNow;
    int harmonyRootNow;
    uint8_t harmonyRolesNow[PL_MAX_VOICES];
    int chordRootNow;
    int chordBassNow;
    int chordQualityNow;
    int chordHeldNow;
    uint32_t uiSeq0;
    PL_MidiInEvent sel[PL_INSTANCE_MAX_IN_EVENTS];
} PL_ChunkCtx;

/* Unified helper for Scale / MIDI Chord slot expansion, panning & ADSR re-attack. */
static void chunk_apply_harmony_result(PL_Instance* s, PL_ChunkCtx* c,
                                       int maxVoices, int resetOnInit)
{
    int uNotes[PL_MAX_VOICES] = { 0 };
    float uFactors[PL_MAX_VOICES] = { 0 };
    float uPans[PL_MAX_VOICES] = { 0 };
    uint8_t uRoles[PL_MAX_VOICES] = { 0 };
    int nApply, v;
    uint16_t retriggerMask = 0u;
    int rv;
    const int uMode = pl_inst_clamp(
        (int)(pl_inst_bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
        PL_UNISON_OFF, PL_UNISON_MAX);

    nApply = expand_harmony_unison(&s->lastHarmony, uMode, maxVoices,
                                   uNotes, uFactors, uPans, uRoles);
    if (nApply > maxVoices) nApply = maxVoices;
    if (nApply > PL_MAX_VOICES) nApply = PL_MAX_VOICES;
    if (c->freezeFollowLive) {
        int fv;
        for (fv = 0; fv < nApply; ++fv) {
            uFactors[fv] = pl_inst_clampf(uFactors[fv] * c->freezeFollowComp,
                                          PL_FACTOR_MIN, PL_FACTOR_MAX);
        }
    }
    pl_poly_swap_set_harmony_voices(s->polySwap, nApply, uNotes, uFactors);
    if (resetOnInit == 0 || s->harmonyState.initialized != 0) {
        for (rv = 0; rv < nApply; ++rv) {
            if (rv < s->prevHarmonyCount
                && s->prevHarmonyNotes[rv] >= 0
                && uNotes[rv] != s->prevHarmonyNotes[rv])
                retriggerMask |= (uint16_t)(1u << rv);
        }
    }
    if (retriggerMask != 0u)
        pl_poly_swap_retrigger_harmony_slots(s->polySwap, retriggerMask);
    s->prevHarmonyCount = nApply;
    for (rv = 0; rv < PL_MAX_VOICES; ++rv)
        s->prevHarmonyNotes[rv] = (rv < nApply) ? uNotes[rv] : -1;
    pl_poly_swap_set_harmony_pans(s->polySwap, nApply, uPans);
    s->harmonyHeld = 1;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        c->harmonyRolesNow[v] = (v < nApply)
            ? uRoles[v] : (uint8_t)PL_HROLE_NONE;
    }
}

static void chunk_prepare_inputs_and_freeze(PL_Instance* s, PL_ChunkCtx* c,
                                            const float* const* in,
                                            int nIn, int nSamples,
                                            const PL_MidiInEvent* inEvents,
                                            int nInEvents)
{
    (void)nIn;
/* ---- Panik-Ausloeser: anstehende Anforderung (Adapter meldet
   Transport-/Bypass-Flanken ueber request_panic). ---- */
c->doPanic = (s->midiOut != NULL)
          ? (pl_midi_out_take_panic(s->midiOut) != 0) : 0;
c->panicClearsChord = (int)atomic_exchange_explicit(&s->panicClearsChord, 0,
                                                 memory_order_relaxed);

/* WP-34: Deterministische Event-Auswahl bei Ueberlauf des Eingangspuffers.
 * Regulaer (nInEvents <= Kapazitaet) bleibt die Reihenfolge unveraendert -
 * der Normalpfad ist damit unveraendert. Nur bei Ueberlauf greift eine
 * definierte Prioritaet: Noten-/Panik-Events (Note-On/Off, All-Notes-Off,
 * Sustain) VOR Bend-/CC-Events; innerhalb einer Klasse bleibt die
 * Reihenfolge erhalten. Verworfene Events werden gezaehlt und loesen am
 * Blockende eine Panik aus, damit keine Note haengen bleibt. */
if (nInEvents <= PL_INSTANCE_MAX_IN_EVENTS) {
    int k;
    for (k = 0; k < nInEvents; ++k)
        c->sel[k] = inEvents[k];
    c->nSel = nInEvents;
} else {
    int k;
    int nExpr = 0;
    int exprSeen = 0;
    int rem;
    /* WP-87b polish: on overflow keep every non-expression event first and
     * fill the remaining slots with the LATEST expression events (so the
     * tuning/pressure state at block end survives), then restore ascending
     * sampleOffset order for the sub-block renderer. */
    for (k = 0; k < nInEvents; ++k) {
        if (inst_midi_in_is_expression(inEvents[k].type)) continue;
        if (c->nSel < PL_INSTANCE_MAX_IN_EVENTS)
            c->sel[c->nSel++] = inEvents[k];
        else
            ++c->nonExprDropped;
    }
    for (k = 0; k < nInEvents; ++k) {
        if (inst_midi_in_is_expression(inEvents[k].type)) ++nExpr;
    }
    rem = PL_INSTANCE_MAX_IN_EVENTS - c->nSel;
    if (rem > 0) {
        const int skipExpr = (nExpr > rem) ? (nExpr - rem) : 0;
        for (k = 0; k < nInEvents && c->nSel < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
            if (!inst_midi_in_is_expression(inEvents[k].type)) continue;
            if (exprSeen < skipExpr) {
                ++exprSeen;
                continue;
            }
            c->sel[c->nSel++] = inEvents[k];
        }
    }
    for (k = 1; k < c->nSel; ++k) {
        const PL_MidiInEvent key = c->sel[k];
        int j = k - 1;
        while (j >= 0 && c->sel[j].sampleOffset > key.sampleOffset) {
            c->sel[j + 1] = c->sel[j];
            --j;
        }
        c->sel[j + 1] = key;
    }
    c->evDropped = nInEvents - c->nSel;
    if (c->evDropped > 0) {
        atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_IN], (unsigned long long)c->evDropped,
                                  memory_order_relaxed);
    }
}

/* WP-87b polish: a hard panic at block end is only justified when a
 * NOTE_ON/OFF/Control event was lost. Expression-only drops (dense CLAP/MPE
 * streams) keep the voices alive with the latest values. */
if (c->nonExprDropped > 0) c->doPanic = 1;

/* WP-87b: Panic clears per-voice input tracking before this block's events
 * are processed (so Note-Ons in the same block are tracked again). */
if (c->doPanic) inst_clear_tracked_notes(s);

/* WP-DPF-UI: MIDI-In-Live-Monitor spiegeln (reine Anzeige, keine
 * Verhaltensaenderung). Die zuletzt gueltigen Werte bleiben stehen. */
{
    int k;
    for (k = 0; k < c->nSel; ++k) {
        const PL_MidiInEvent* e = &c->sel[k];
        if (e->type == PL_MIDIIN_MOD_WHEEL) {
            atomic_store_explicit(&s->uiModWheelIn,
                (float)pl_inst_clamp(e->value, 0, 127) / 127.0f,
                memory_order_relaxed);
        } else if (e->type == PL_MIDIIN_PITCH_BEND) {
            atomic_store_explicit(&s->uiPitchWheelIn,
                ((float)pl_inst_clamp(e->value, 0, 16383) - 8192.0f) / 8192.0f,
                memory_order_relaxed);
        } else if (e->type == PL_MIDIIN_CHANNEL_PRESSURE
                   || e->type == PL_MIDIIN_POLY_AFTERTOUCH) {
            atomic_store_explicit(&s->uiAftertouchIn,
                (float)pl_inst_clamp(e->value, 0, 127) / 127.0f,
                memory_order_relaxed);
        } else if (e->type == PL_MIDIIN_SUSTAIN) {
            atomic_store_explicit(&s->uiSustainIn,
                (e->value >= 64) ? 1 : 0, memory_order_relaxed);
        }
    }
}

/* WP-114: ADSR blocklokal aus dem Snapshot nachziehen (live, kein
 * Rebuild; Defaults bleiben bit-identisch). */
if (s->polySwap != NULL) {
    pl_poly_swap_set_env_adsr(
        s->polySwap,
        pl_inst_clampf(pl_inst_bget(s, PL_PARAM_ENV_ATTACK_MS), 0.0f, 2000.0f),
        pl_inst_clampf(pl_inst_bget(s, PL_PARAM_ENV_DECAY_MS), 0.0f, 2000.0f),
        pl_inst_clampf(pl_inst_bget(s, PL_PARAM_ENV_SUSTAIN_PCT), 0.0f, 100.0f),
        pl_inst_clampf(pl_inst_bget(s, PL_PARAM_ENV_RELEASE_MS), 20.0f, 4000.0f));
}

/* WP-114b: Freeze-Konfiguration, Trigger-Flaechen (Param/CC64/CC/UI) und
 * Sustain-Routing. CC64 wird bei Freeze-Rolle konsumiert, bevor die
 * Noten-Logik sie sieht. */
{
    const int sustainMode = pl_inst_clamp(
        (int)(pl_inst_bget(s, PL_PARAM_SUSTAIN_MODE) + 0.5f), 0, 1);
    const int freezeMidiCc = pl_inst_clamp(
        (int)(pl_inst_bget(s, PL_PARAM_FREEZE_MIDI_CC) + 0.5f), 0, 119);
    const int freezeMode = pl_inst_clamp(
        (int)(pl_inst_bget(s, PL_PARAM_FREEZE_MODE) + 0.5f), 0,
        PL_FREEZE_MODE_COUNT - 1);
    if (s->freeze != NULL) {
        pl_freeze_set_mode(s->freeze, freezeMode);
        pl_freeze_set_xfade_pct(s->freeze,
                                pl_inst_bget(s, PL_PARAM_FREEZE_XFADE_PCT));
        pl_freeze_set_auto_level(s->freeze,
            pl_inst_bget(s, PL_PARAM_FREEZE_AUTO_LEVEL) > 0.5f ? 1 : 0);
    }
    instance_handle_freeze_triggers(s, c->sel, &c->nSel, sustainMode,
                                    freezeMidiCc,
                                    &c->sustainReleaseNeeded);
}

/* WP-114b Pipeline-Stufe 1-3: Live-Eingang saeubern, Freeze vor der
 * Detection/Motor-Kette ausfuehren, Detektor mit dem Freeze-Ausgang
 * speisen. Bei Freeze = Off ist freezeScratch bit-identisch zu live. */
{
    int fiCap = 0;
    if (s->liveDryScratch != NULL && s->freezeScratch != NULL)
        fiCap = pl_inst_min(s->liveDryScratchCap, s->freezeScratchCap);
    if (s->freeze != NULL && in[0] != NULL && fiCap > 0) {
        const int procN = pl_inst_min(nSamples, fiCap);
        int fi;
        for (fi = 0; fi < procN; ++fi)
            s->liveDryScratch[fi] = pl_inst_audio_sanitize(in[0][fi]);
        c->freezeActiveNow = pl_freeze_process(s->freeze,
                                            s->liveDryScratch,
                                            s->freezeScratch, procN);
        c->engMonoIn = s->freezeScratch;
    } else {
        c->engMonoIn = in[0];
    }
    s->blockMonoIn = c->engMonoIn;
    s->blockFreezeActive = c->freezeActiveNow;
}

/* WP-114b: Capture-f0-Abschluss, Laufzeit-Reset und Pitch-Follow-Modus.
 * Der Uebergang RECORDING -> FROZEN tritt entweder durch das Loslassen
 * (oben in den Triggern) oder durch Auto-Commit nach 8 s (in
 * pl_freeze_process) ein. */
if (s->freeze != NULL) {
    c->freezeStateNow = pl_freeze_get_state(s->freeze);
    if (c->freezeStateNow == PL_FREEZE_STATE_RECORDING
        && s->prevFreezeState != PL_FREEZE_STATE_RECORDING) {
        freeze_capture_reset_accum(s);
    } else if (s->prevFreezeState == PL_FREEZE_STATE_RECORDING
               && c->freezeStateNow == PL_FREEZE_STATE_FROZEN) {
        freeze_capture_finalize(s);
    } else if (c->freezeStateNow == PL_FREEZE_STATE_LIVE) {
        s->freezeCapturedF0 = 0.0f;
        s->freezeLiveLastF0 = 0.0f;
        freeze_capture_reset_accum(s);
    }
} else {
    c->freezeStateNow = PL_FREEZE_STATE_LIVE;
}
{
    const int pitchFollow =
        pl_inst_bget(s, PL_PARAM_FREEZE_PITCH_FOLLOW) > 0.5f ? 1 : 0;
    c->freezeFollowLive = (s->freeze != NULL && pitchFollow
                        && c->freezeActiveNow
                        && c->freezeStateNow == PL_FREEZE_STATE_FROZEN
                        && s->freezeCapturedF0 > 20.0f) ? 1 : 0;
    if (c->freezeFollowLive) {
        float liveF0 = s->freezeLiveLastF0;
        float ratio;
        if (!(liveF0 > 20.0f) || !isfinite(liveF0))
            liveF0 = s->freezeCapturedF0;
        ratio = pl_inst_clampf(liveF0 / s->freezeCapturedF0,
                          0.125f, 16.0f);
        c->freezeFollowComp = ratio;
        c->freezeFollowSemis = 12.0f * log2f(ratio);
    } else {
        c->freezeFollowComp = 1.0f;
        c->freezeFollowSemis = 0.0f;
    }
}


}

static void chunk_run_analysis(PL_Instance* s, PL_ChunkCtx* c,
                               const float* const* in,
                               int nIn, int nSamples,
                               PL_MidiOutEvent* outEvents,
                               int maxOutEvents, int* nOutEvents)
{
    (void)outEvents;
    (void)maxOutEvents;
    (void)nOutEvents;
    PL_PitchResult hopRes[PL_PITCH_DETECT_MAX_BLOCK_HOPS];
    int hopPos[PL_PITCH_DETECT_MAX_BLOCK_HOPS];
    int nHops = 0;

    /* WP-87a: MIDI-Out mode transition cleanup. prevMidiOutMode is updated at
     * the end of chunk_render_and_publish(), so here it still holds the mode
     * of the previous block. */
    if (s->prevMidiOutMode == PL_MIDI_OUT_MODE_PITCH_DETECT &&
        c->midiOutMode != PL_MIDI_OUT_MODE_PITCH_DETECT) {
        if (s->midiOut != NULL) {
            if (pl_midi_out_getActiveNote(s->midiOut) >= 0) {
                PL_MidiEvent tev[8];
                const int np = pl_midi_out_panic(s->midiOut, tev, 8);
                int k;
                for (k = 0; k < np; ++k)
                    push_delay_event(s, s->absSample, &tev[k]);
            } else {
                pl_midi_out_reset(s->midiOut);
            }
        }
        atomic_store_explicit(&s->uiMidiNote, -1, memory_order_relaxed);
        atomic_store_explicit(&s->uiBend14, 8192, memory_order_relaxed);
    } else if (s->prevMidiOutMode != PL_MIDI_OUT_MODE_PITCH_DETECT &&
               c->midiOutMode == PL_MIDI_OUT_MODE_PITCH_DETECT) {
        if (s->mpeOut != NULL) {
            PL_MidiEvent tev[128];
            const int np = pl_mpe_out_deactivate(s->mpeOut, tev, 128);
            int k;
            for (k = 0; k < np; ++k)
                push_delay_event(s, s->absSample, &tev[k]);
        }
    }

    /* WP-33/WP-46 Schritt 6: Der Audio-Thread FORDERT nur an (atomar,
     * allokationsfrei) - er baut nichts. Ein Kanalwunsch bleibt im Poly-Pfad
     * latent; die aktive Engine laeuft unveraendert weiter. */
    pl_instance_request_channels(s, pl_inst_clamp(nIn, 1, PL_INSTANCE_MAX_CHANNELS));

    /* ---- P3 / Dual-Input: Detection input_1, Referenz auf input_2 ----
     * Router-Plan (WP-43) wird hier DURCHGESETZT: der Audio-Thread fuehrt nur
     * die Analysezweige aus, die der Plan nutzt.
     *   det1_used -> Detektor 1 (input_1)          (alle vier Altmodi: 1)
     *   det2_used -> Detektor 2 (input_2)          (nur REFERENCE)
     *   reft_used -> Reference-Tracking            (nur REFERENCE)
     * In FREE/MIDI_MONO/MIDI_POLY laufen Detektor 2 und Reference-Tracking
     * damit nicht mehr ungenutzt mit (Leerlauf-CPU). Die Altmodi bleiben
     * bit-identisch, weil ihre Ergebnisse dort nie gelesen wurden. */
    if (s->detector != NULL && s->monoScratch != NULL && in[0] != NULL && s->blockPlan.det1_used) {
        const int procN = pl_inst_min(nSamples, s->monoScratchCap);
        const int det2On =
            (s->blockPlan.det2_used != 0) && s->refDetector != NULL && s->refScratch != NULL;
        const int reftOn = (s->blockPlan.reft_used != 0) && s->refTrack != NULL;
        const float* c1 = (nIn > 1) ? in[1] : NULL;
        int refActive = 0;
        PL_PitchResult res;
        int framePos = procN;
        int produced = 0;
        int i;

        memset(&res, 0, sizeof(res));
        res.midiNote = -1;

        /* Zustandsreste: sobald ein Zweig weggeschaltet wird, seinen Zustand
         * einmalig verwerfen, damit ein spaeterer Moduswechsel nichts
         * Veraltetes als "aktuell" anzeigt. Rein allokations-/lockfrei. */
        if (!det2On && s->routeDet2Prev && s->refDetector != NULL)
            pl_pitch_detect_reset(s->refDetector);
        if (!reftOn && s->routeReftPrev && s->refTrack != NULL)
            pl_reference_track_reset(s->refTrack);
        s->routeDet2Prev = det2On;
        s->routeReftPrev = reftOn;

        if (reftOn) refActive = pl_reference_track_update_activity(s->refTrack, c1, procN);

        {
            const float* detIn = c->engMonoIn;
            const int detLive =
                (c->freezeStateNow == PL_FREEZE_STATE_RECORDING) || (c->freezeFollowLive != 0);
            if (detLive && s->liveDryScratch != NULL && s->liveDryScratchCap >= procN) {
                detIn = s->liveDryScratch;
            }
            if (detIn == NULL || s->freezeScratchCap < procN) {
                const float* c0 = in[0];
                for (i = 0; i < procN; ++i)
                    s->monoScratch[i] = pl_inst_audio_sanitize(c0[i]);
                detIn = s->monoScratch;
            }
            nHops = pl_pitch_detect_process_hops(s->detector, detIn, procN, hopRes, hopPos,
                                                 PL_PITCH_DETECT_MAX_BLOCK_HOPS, &produced);
            c->detFramesProduced = produced;
            if (nHops > 0) {
                int h;
                int anyOnset = 0;
                res = hopRes[nHops - 1];
                framePos = hopPos[nHops - 1];
                for (h = 0; h < nHops; ++h)
                    if (hopRes[h].onset) anyOnset = 1;
                res.onset = anyOnset;
            }
        }

        if (det2On) {
            const int refN = pl_inst_min(nSamples, s->refScratchCap);
            if (c1 != NULL) {
                for (i = 0; i < refN; ++i)
                    s->refScratch[i] = pl_inst_audio_sanitize(c1[i]);
            } else {
                for (i = 0; i < refN; ++i)
                    s->refScratch[i] = 0.0f;
            }
            pl_pitch_detect_process(s->refDetector, s->refScratch, refN, NULL, NULL);
            atomic_fetch_add_explicit(&s->det2Runs, 1ull, memory_order_relaxed);
        }

        if (reftOn) {
            const PL_PitchResult* mres = pl_pitch_detect_last(s->detector);
            const PL_PitchResult* rres = det2On ? pl_pitch_detect_last(s->refDetector) : NULL;
            float mainF0 = (mres != NULL) ? mres->f0Fast : 0.0f;
            int mainVoiced = (mres != NULL) ? mres->voiced : 0;
            /* WP-114b: Sidechain follows Input 2 against the frozen source
             * f0 while Pitch Follow = Live Input feeds the live mic to the
             * main detector. */
            if (c->freezeFollowLive && c->srcBlock == PL_SRC_REFERENCE &&
                s->freezeCapturedF0 > 20.0f) {
                mainF0 = s->freezeCapturedF0;
                mainVoiced = 1;
            }
            pl_reference_track_set_glide_ms(s->refTrack, pl_inst_bget(s, PL_PARAM_GLIDE_MS));
            pl_reference_track_set_f0(s->refTrack, mainF0, mainVoiced,
                                      (rres != NULL) ? rres->f0Fast : 0.0f,
                                      (rres != NULL) ? rres->voiced : 0);
            /* WP-40: Referenz-Tracking-Ergebnis geht in den Frame, nicht
             * mehr als versteckter Resolver-Zustand. */
            s->frame.refFactor = pl_reference_track_get_factor(s->refTrack);
            s->frame.refEverValid = pl_reference_track_factor_ever_valid(s->refTrack);

            atomic_store_explicit(&s->uiRefActive, refActive, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefValid, pl_reference_track_factor_valid(s->refTrack),
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiRefEver, pl_reference_track_factor_ever_valid(s->refTrack),
                                  memory_order_relaxed);
            if (rres != NULL) {
                atomic_store_explicit(&s->uiRefF0, rres->f0, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefNote, rres->midiNote, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefCents, rres->cents, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefVoiced, rres->voiced, memory_order_relaxed);
            } else {
                atomic_store_explicit(&s->uiRefF0, 0.0f, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefNote, -1, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefCents, 0.0f, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefVoiced, 0, memory_order_relaxed);
            }
            atomic_fetch_add_explicit(&s->reftRuns, 1ull, memory_order_relaxed);
        } else {
            /* Kein Reference-Zweig (FREE/MIDI_*): Frame-Transport und
             * UI-Atome auf einen definierten Ruhezustand setzen. Folge:
             * uiRefF0/uiRefValid/uiRefEver sind dort 0/0/0; die UI zeigt
             * "Ref: -- (no input)". Kein Zweig liest diese Werte. */
            s->frame.refFactor = 1.0f;
            s->frame.refEverValid = 0;
            atomic_store_explicit(&s->uiRefActive, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefValid, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefEver, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefF0, 0.0f, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefNote, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefCents, 0.0f, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefVoiced, 0, memory_order_relaxed);
        }

        if (nHops > 0) {
            /* WP-118b: die Detektor-UI-Atome werden erst am Blockende
             * gemeinsam mit uiVoiceFactor[] veroeffentlicht. */

            /* WP-40: Analyse-Ergebnis ausschliesslich in den Frame. */
            s->frame.f0 = res.f0;
            s->frame.f0Fast = res.f0Fast;
            s->frame.confidence = res.confidence;
            s->frame.rms = res.rms;
            s->frame.cents = res.cents;
            s->frame.voiced = res.voiced ? 1 : 0;
            s->frame.midiNote = res.midiNote;
            s->frame.framePos = framePos;
            s->frame.produced = 1;
            c->detOnset = res.onset ? 1 : 0;

            /* WP-114b: capture source f0 during sampling and keep the live
             * follow f0 anchored to the last valid voiced frame. */
            {
                int h;
                for (h = 0; h < nHops; ++h) {
                    if (hopRes[h].voiced && isfinite(hopRes[h].f0) && hopRes[h].f0 > 20.0f) {
                        s->freezeLastDetF0 = hopRes[h].f0;
                        s->freezeLiveLastF0 = hopRes[h].f0;
                        if (c->freezeStateNow == PL_FREEZE_STATE_RECORDING &&
                            hopRes[h].rms > 0.0f) {
                            s->freezeRecLogF0Sum += log2f(hopRes[h].f0) * hopRes[h].rms;
                            s->freezeRecLogF0Weight += hopRes[h].rms;
                        }
                    }
                }
            }

            if (s->midiOut != NULL && !c->doPanic &&
                c->midiOutMode == PL_MIDI_OUT_MODE_PITCH_DETECT) {
                const int enabled = pl_inst_bget(s, PL_PARAM_MIDI_OUT_ENABLED) > 0.5f;
                const float hopSec = pl_pitch_detect_get_hop_seconds(s->detector);
                int h;
                for (h = 0; h < nHops; ++h) {
                    PL_PitchResult mio = hopRes[h];
                    PL_MidiEvent mevs[8];
                    int cnt;

                    if (!enabled) {
                        mio.voiced = 0;
                        mio.midiNote = -1;
                    }
                    cnt = pl_midi_out_process(s->midiOut, &mio, hopSec, mevs, 8);
                    /* WP-34: MIDI-Out-Puffer (8) ist bei max. 3 Events/Hop nicht
                     * erreichbar; ein Treffer wird dennoch als Verlust gezaehlt. */
                    if (cnt >= 8)
                        atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_OUT], 1ull,
                                                  memory_order_relaxed);

                    if (s->midiDelay != NULL) {
                        const long long emitSample = s->absSample + hopPos[h];
                        int k;
                        for (k = 0; k < cnt; ++k)
                            if (!pl_midi_delay_push(s->midiDelay, emitSample, &mevs[k]))
                                atomic_fetch_add_explicit(&s->dropped[PL_EVENT_DELAY], 1ull,
                                                          memory_order_relaxed);
                    }
                }
                atomic_store_explicit(&s->uiMidiNote, pl_midi_out_getActiveNote(s->midiOut),
                                      memory_order_relaxed);
                atomic_store_explicit(&s->uiBend14, pl_midi_out_getBend14(s->midiOut),
                                      memory_order_relaxed);
            }
        }
}

/* WP-114b: refresh the live/captured pitch ratio after this block's
 * detector frame (silence holds the last valid live pitch). */
if (c->freezeFollowLive) {
    float liveF0 = s->freezeLiveLastF0;
    float ratio;
    if (!(liveF0 > 20.0f) || !isfinite(liveF0))
        liveF0 = s->freezeCapturedF0;
    ratio = pl_inst_clampf(liveF0 / s->freezeCapturedF0, 0.125f, 16.0f);
    c->freezeFollowComp = ratio;
    c->freezeFollowSemis = 12.0f * log2f(ratio);
}

/* WP-96 Teil B: Wet Attack Swell wirkt nur dort, wo die Stimmen-Faktoren
 * vom Detektor abhaengen: Scale, MIDI Chord und MIDI Mono/Poly ohne
 * Fixed Root. Free/Sidechain und Fixed-Root bleiben unberuehrt. */
if (s->polySwap != NULL) {
    const int refBlock = s->frame.reference;
    const int detDriven =
        (c->srcBlock == PL_SRC_HARMONY_SCALE
         || c->srcBlock == PL_SRC_HARMONY_CHORD
         || ((c->srcBlock == PL_SRC_MIDI_MONO || c->srcBlock == PL_SRC_MIDI_POLY)
             && refBlock != PL_REF_FIXED_A4)) ? 1 : 0;
    pl_poly_swap_set_detector_driven(s->polySwap, detDriven);
    /* Carbon 3 (T1-4): feed every real detector hop chronologically so
     * octave guard, pause reset, PSOLA onset snap and Wet Attack Swell see
     * identical hop timing across 128..2048 host buffers. */
    if (c->freezeFollowLive != 0) {
        /* Der Motor erhaelt immer den durchgehend stimmhaften
         * Freeze-Loop bei der erfassten Quell-f0 - auch bei stillem
         * Live-Mikrofon (kein Voiced-Einbruch im Swell/Motor). */
        int reps = c->detFramesProduced;
        if (reps > 4)
            reps = 4;
        if (reps == 0 && !s->freezeFollowDetSent) reps = 1;
        if (reps > 0) {
            int k;
            for (k = 0; k < reps; ++k)
                pl_poly_swap_set_detected_f0_ex(s->polySwap, s->freezeCapturedF0, 1, 0);
            s->freezeFollowDetSent = 1;
        }
    } else {
        if (nHops > 0) {
            int h;
            for (h = 0; h < nHops; ++h) {
                pl_poly_swap_set_detected_f0_ex(s->polySwap, hopRes[h].f0, hopRes[h].voiced ? 1 : 0,
                                                hopRes[h].onset ? 1 : 0);
            }
        }
        s->freezeFollowDetSent = 0;
    }
}


}

static void chunk_mode_midi_mono(PL_Instance* s, PL_ChunkCtx* c)
{
    (void)c;
    pl_poly_swap_set_reference(s->polySwap,
        (int)(pl_inst_bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f));
    pl_poly_swap_set_a4(s->polySwap, pl_inst_bget(s, PL_PARAM_A4));
    pl_poly_swap_set_fixed_reference_note(s->polySwap,
        (int)(pl_inst_bget(s, PL_PARAM_FIXED_REFERENCE_NOTE) + 0.5f));
    /* WP-46 Schritt 5: MIDI_MONO nutzt die Notenmathematik; ein etwaiger
     * REFERENCE-Override muss neutral sein. */
    pl_poly_swap_set_voice_factor_override(s->polySwap, 0, 1.0f, 0);
}

static void chunk_sync_midi_expr_params(PL_Instance* s, PL_ChunkCtx* c)
{
    /* Paket M: Expressivitaet & Pitch-Wheel-Range blocklokal aus Snapshot
     * uebernehmen. Bend selbst laeuft sub-block in den jeweiligen Modi. */
    pl_bend_set_range(&s->bend,
                      (int)(pl_inst_bget(s, PL_PARAM_PITCH_WHEEL_RANGE) + 0.5f));
    if (s->polySwap != NULL) {
        pl_poly_swap_set_velocity_depth(s->polySwap,
            pl_inst_bget(s, PL_PARAM_VELOCITY_DEPTH) * 0.01f);
        pl_poly_swap_set_mod_depth_cents(s->polySwap,
            pl_inst_bget(s, PL_PARAM_MOD_DEPTH_CENTS));
        pl_poly_swap_set_aftertouch_mode(s->polySwap,
            (int)(pl_inst_bget(s, PL_PARAM_AFTERTOUCH_MODE) + 0.5f));
        pl_poly_swap_set_multires_split_hz(s->polySwap,
            pl_inst_bget(s, PL_PARAM_MULTIRES_SPLIT_HZ));
    }
    if (c->doPanic) pl_bend_reset(&s->bend);
}

static int chunk_has_midi_bend_events(const PL_Instance* s, const PL_ChunkCtx* c)
{
    const int bendAct = pl_bend_is_active(&s->bend);
    int k;
    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_PITCH_BEND) return 1;
        if (bendAct && c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF) return 1;
    }
    return 0;
}

static void render_poly_span_with_bend(PL_Instance* s, int freezeActiveNow, const float* monoIn,
                                       float* const* out, int effCh, int pos, int len, int nSamples,
                                       float baseSemis, int snapOnBend)
{
    const float* segIn[2] = {NULL, NULL};
    float* segOut[2] = {NULL, NULL};
    int curPos = pos;
    int rem = len;
    int ch;

    while (rem > 0) {
        int step;
        if (!pl_bend_is_active(&s->bend)) {
            for (ch = 0; ch < effCh; ++ch) {
                segIn[ch] = (ch == 0) ? (monoIn + curPos) : NULL;
                segOut[ch] = out[ch] + curPos;
            }
            if (effCh > 1) segIn[1] = NULL;
            if (freezeActiveNow != 0 && s->polySwap != NULL && s->liveDryScratch != NULL &&
                s->liveDryScratchCap >= nSamples) {
                pl_poly_swap_set_dry_override(s->polySwap, s->liveDryScratch + curPos, rem);
            }
            engine_process(s, (const float* const*)segIn, segOut, effCh, rem);
            break;
        }
        step = (rem > PL_POLY_FRAME_SIZE) ? PL_POLY_FRAME_SIZE : rem;
        pl_bend_advance(&s->bend, step);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                                baseSemis + pl_bend_get_semis(&s->bend));
        if (snapOnBend && pl_bend_is_active(&s->bend)) pl_poly_swap_snap_factors(s->polySwap);
        for (ch = 0; ch < effCh; ++ch) {
            segIn[ch] = (ch == 0) ? (monoIn + curPos) : NULL;
            segOut[ch] = out[ch] + curPos;
        }
        if (effCh > 1) segIn[1] = NULL;
        if (freezeActiveNow != 0 && s->polySwap != NULL && s->liveDryScratch != NULL &&
            s->liveDryScratchCap >= nSamples) {
            pl_poly_swap_set_dry_override(s->polySwap, s->liveDryScratch + curPos, step);
        }
        engine_process(s, (const float* const*)segIn, segOut, effCh, step);
        curPos += step;
        rem -= step;
    }
}

static void run_held_poly_block_with_bend(PL_Instance* s, PL_ChunkCtx* c, const float* const* in,
                                          float* const* out, int nOut, int nSamples,
                                          float baseSemis, int snapOnBend)
{
    if (!chunk_has_midi_bend_events(s, c) && !pl_bend_is_active(&s->bend)) {
        pl_bend_advance(&s->bend, nSamples);
        run_held_poly_block(s, in, out, nOut, nSamples);
        return;
    }
    if (s == NULL || s->polySwap == NULL || in == NULL || out == NULL || in[0] == NULL ||
        nSamples <= 0)
        return;

    {
        const int effCh = pl_inst_min(nOut, s->polyChannels);
        const int lastOff = pl_inst_max(0, nSamples - 1);
        const float* monoIn;
        int pos = 0;
        int k, ch, i;

        if (s->blockMonoIn != NULL) {
            monoIn = s->blockMonoIn;
        } else if (s->monoScratch != NULL && s->monoScratchCap >= nSamples) {
            for (i = 0; i < nSamples; ++i)
                s->monoScratch[i] = in[0][i];
            monoIn = s->monoScratch;
        } else {
            monoIn = in[0];
        }

        for (k = 0; k < c->nSel; ++k) {
            const PL_MidiInEvent* e = &c->sel[k];
            int off;
            if (e->type != PL_MIDIIN_PITCH_BEND && e->type != PL_MIDIIN_ALL_NOTES_OFF) continue;
            off = pl_inst_clamp(e->sampleOffset, 0, lastOff);
            if (off > pos) {
                render_poly_span_with_bend(s, s->blockFreezeActive, monoIn, out, effCh, pos,
                                           off - pos, nSamples, baseSemis, snapOnBend);
                pos = off;
            }
            if (e->type == PL_MIDIIN_PITCH_BEND) {
                pl_bend_set_bend14(&s->bend, pl_inst_clamp(e->value, 0, 16383));
            } else {
                pl_bend_reset(&s->bend);
            }
            pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                                    baseSemis + pl_bend_get_semis(&s->bend));
            if (snapOnBend && pl_bend_is_active(&s->bend)) pl_poly_swap_snap_factors(s->polySwap);
        }
        if (pos < nSamples) {
            render_poly_span_with_bend(s, s->blockFreezeActive, monoIn, out, effCh, pos,
                                       nSamples - pos, nSamples, baseSemis, snapOnBend);
        }

        for (ch = effCh; ch < nOut; ++ch)
            if (out[ch] != NULL) memset(out[ch], 0, (size_t)nSamples * sizeof(float));
    }
}

static void chunk_mode_free(PL_Instance* s, PL_ChunkCtx* c,
                            const float* const* in, float* const* out,
                            int nOut, int nSamples)
{
    /* WP-46 Schritt 3: FREE ueber den Poly-Motor.
     *
     * Faktor-Exaktheit: Die Poly-Notenmathematik bildet im Modus
     * PL_POLY_REF_FIXED_A4
     *     f = (440/a4) * 2^((note - fixedRefNote)/12) * 2^(offset/12).
     * Mit note == fixedRefNote bleibt der A4-Anteil 440/a4. Er wird ueber
     * den eingespeisten Halbton-Aufschlag neutralisiert:
     *     offset = pitchSemitones + bendSemis + 12*log2(a4/440)
     * => f = 2^((pitchSemitones + bendSemis)/12), unabhaengig von a4
     *    und von der Tonhoehenerkennung. */
    const int   refNote = (int)(pl_inst_bget(s, PL_PARAM_FIXED_REFERENCE_NOTE)
                                + 0.5f);
    const float a4       = pl_inst_bget(s, PL_PARAM_A4);
    const float semis    = pl_inst_block_semitones(s) + pl_bend_get_semis(&s->bend)
                         + (c->freezeFollowLive ? c->freezeFollowSemis : 0.0f);
    const double a4Comp  = (a4 > 0.0f)
        ? 12.0 * log2((double)a4 / 440.0) : 0.0;
    int k;
    int freeReset = c->doPanic;

    /* Dry/Wet blocklokal (wie im Poly-Zweig; die Mischung liegt in der
     * PL_Mix-Instanz der Poly-Engine). */
    pl_poly_swap_set_dry_wet(s->polySwap,
                             pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);

    /* Feste Referenznote + A4-neutralisierter Halbton-Aufschlag. Die
     * Setter spiegeln fuer kuenftige Builds; a4/Referenznote werden von
     * pl_poly_swap_process zusaetzlich blocklokal auf die aktive Engine
     * angewendet. */
    pl_poly_swap_set_reference(s->polySwap, PL_POLY_REF_FIXED_A4);
    pl_poly_swap_set_a4(s->polySwap, a4);
    pl_poly_swap_set_fixed_reference_note(s->polySwap, refNote);
    pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                            semis + (float)a4Comp);
    /* WP-46 Schritt 5: FREE nutzt die Notenmathematik; ein etwaiger
     * REFERENCE-Override muss neutral sein. */
    pl_poly_swap_set_voice_factor_override(s->polySwap, 0, 1.0f, 0);

    /* Panik/All-Notes-Off + Mod-Wheel/Aftertouch im FREE-Pfad. */
    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
            freeReset = 1;
        else if (instance_forward_midi_expr(s, &c->sel[k])) {
            /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
        }
    }
    if (freeReset) {
        pl_poly_swap_all_notes_off(s->polySwap);
    }
    /* Dauerhaft gehaltene Note: idempotent; setzt sie nach einem Reset
     * (oder beim Eintritt in FREE) neu. Kein Alloc, kein Lock. */
    pl_poly_swap_hold_note(s->polySwap, refNote);
    if (pl_bend_is_active(&s->bend))
        pl_poly_swap_snap_factors(s->polySwap);
    const float baseSemis = pl_inst_block_semitones(s) +
                            (c->freezeFollowLive ? c->freezeFollowSemis : 0.0f) + (float)a4Comp;
    s->freeHeld     = 1;
    s->freeHeldNote = refNote;

    run_held_poly_block_with_bend(s, c, in, out, nOut, nSamples, baseSemis, 1);
}

static void chunk_mode_sidechain(PL_Instance* s, PL_ChunkCtx* c,
                                 const float* const* in, float* const* out,
                                 int nOut, int nSamples)
{
    /* WP-46 Schritt 5: REFERENCE ueber den Poly-Motor. */
    const int   holdNote = 69;   /* A4; nur Traeger der Stimme */
    const float semis    = pl_inst_block_semitones(s) + pl_bend_get_semis(&s->bend);
    const float refF     = (s->frame.refEverValid
                            && isfinite(s->frame.refFactor)
                            && s->frame.refFactor > 0.0f)
                           ? s->frame.refFactor : 1.0f;
    int k;
    int refReset = c->doPanic || (s->freeHeld == 0);

    pl_poly_swap_set_dry_wet(s->polySwap,
                             pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);
    pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);
    /* Carbon 2 (T2-4): Engine-Glide im Sidechain-Modus auf 0, da glideMs
     * bereits ausschliesslich log2(f0_ref) in PL_ReferenceTrack glaettet
     * (analog zu Scale / MIDI Chord). So bleibt 1/f0_main ohne Glide-Lag. */
    pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);

    /* Referenzfaktor direkt in Stimme 0 (gueltig, auch 1.0 bei "nie eine
     * Referenz" - so kann keine Notenmathematik/A4 hineinspielen). */
    pl_poly_swap_set_voice_factor_override(s->polySwap, 0, refF, 1);

    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
            refReset = 1;
        else if (instance_forward_midi_expr(s, &c->sel[k])) {
            /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
        }
    }
    if (refReset) {
        pl_poly_swap_all_notes_off(s->polySwap);
    }
    pl_poly_swap_hold_note(s->polySwap, holdNote);
    s->freeHeld     = 1;
    s->freeHeldNote = holdNote;

    /* Start-/Erstton-Snap: bei Moduseintritt (refSnapPending) oder nach
     * einem Reset sofort auf den Referenzfaktor springen; bei aktivem
     * Bend ebenfalls snappen (10-ms-Bend-Glaettung ohne 80-ms-Glide). */
    if (refReset
        || (atomic_load_explicit(&s->refSnapPending,
                                 memory_order_relaxed) != 0
            && s->frame.refEverValid)) {
        pl_poly_swap_snap_factors(s->polySwap);
        atomic_store_explicit(&s->refSnapPending, 0,
                              memory_order_relaxed);
    } else if (pl_bend_is_active(&s->bend)) {
        pl_poly_swap_snap_factors(s->polySwap);
    }

    run_held_poly_block_with_bend(s, c, in, out, nOut, nSamples, pl_inst_block_semitones(s), 1);
}

static void chunk_mode_harmony_chord(PL_Instance* s, PL_ChunkCtx* c,
                                     const float* const* in, float* const* out,
                                     int nOut, int nSamples)
{
    /* WP-81b: akkordbewusster MIDI-Harmonizer.
     *
     * Die MIDI-Noten laufen ausschliesslich in den Akkorddetektor; die
     * Harmonierollen bilden echte Akkordtoene um die gesungene Melodie.
     * Ohne gueltigen Akkord werden die Rollen klickfrei freigegeben, der
     * Dry-Pfad laeuft normal weiter. */
    const int   voicing  = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_HARMONY_VOICING)
                                          + 0.5f), 0,
                                    PL_HVOICE_COUNT - 1);
    const float snapPct  = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_TRACK),
                                     0.0f, 100.0f);
    const float pullSec  = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_PULL_SEC),
                                     0.0f, 4.0f);
    const int   avoidLead = pl_inst_bget(s, PL_PARAM_HARMONY_AVOID_LEAD) > 0.5f;
    const int   maxVoices = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MAX_VOICES)
                                          + 0.5f), 1, PL_MAX_VOICES);
    const float motionPct = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_MOTION),
                                      0.0f, 100.0f);
    const int   chordHold = pl_inst_bget(s, PL_PARAM_HARMONY_CHORD_HOLD) > 0.5f;
    const float a4 = (pl_inst_bget(s, PL_PARAM_A4) > 0.0f)
                   ? pl_inst_bget(s, PL_PARAM_A4) : 440.0f;
    const float semis = pl_inst_block_semitones(s) + pl_bend_get_semis(&s->bend);
    uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS];
    PL_HarmonyConfig hcfg;
    int k, v;
    int harmonyReset = c->doPanic;
    int explicitChordReset = 0;
    float dtMs;
    int voicedNow;
    float inputMidiF;
    PL_ChordInfo chordInfo;

    for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k) {
        slots[k] = (uint8_t)pl_inst_clamp(
            (int)(pl_inst_bget(s, pl_params_harmony_slot_id(k))
                  + 0.5f), 0, PL_HSLOT_COUNT - 1);
    }

    pl_poly_swap_set_dry_wet(s->polySwap,
                             pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);
    pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);

    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_NOTE_ON)
            pl_chord_detect_note_on(&s->chordDetect, c->sel[k].note);
        else if (c->sel[k].type == PL_MIDIIN_NOTE_OFF)
            pl_chord_detect_note_off(&s->chordDetect, c->sel[k].note);
        else if (c->sel[k].type == PL_MIDIIN_SUSTAIN)
            pl_chord_detect_sustain(&s->chordDetect,
                                    c->sel[k].value >= 64 ? 1 : 0);
        else if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF) {
            harmonyReset = 1;
            explicitChordReset = 1;
        }
        else if (instance_forward_midi_expr(s, &c->sel[k])) {
            /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
        }
    }
    if (harmonyReset) {
        /* WP-81f: Nur ein explizites All-Notes-Off, ein externer Panic-
         * Wunsch oder Chord Hold = Off verwirft den gehaltenen Akkord.
         * Ein reconfig-bedingter Panic (Motor/Fenster/prepare) laesst ihn
         * stehen; die Stimmen werden trotzdem neu aufgebaut. */
        if (c->panicClearsChord || explicitChordReset || !chordHold)
            pl_chord_detect_reset(&s->chordDetect);
        else if (s->chordDetect.committed.valid
                 && s->chordDetect.committed.pcMask != 0)
            pl_chord_detect_reset_keep_held(&s->chordDetect, 1);
        else
            pl_chord_detect_reset(&s->chordDetect);
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
        pl_harmony_reset(&s->harmonyState);
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        s->harmonyHeld = 0;
        pl_inst_reset_harmony_prev(s);
    }

    /* WP-81e/WP-92b: Der Engine-Glide steht im Harmony-Modus auf 0, weil
     * der Glide (Dauer = `glideMs`, gesteuert von `portamentoMode`) auf
     * der ZIELHoehe in pl_harmony laeuft. So folgt der Faktor der
     * LIVE-Stimme ohne Zacken, und der Wechsel zwischen zwei Chornoten
     * gleitet mit exakt der Nutzer-Zeitkonstante. */
    pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);

    dtMs = (s->sampleRate > 0.0)
        ? (1000.0f * (float)nSamples / (float)s->sampleRate) : 2.67f;
    voicedNow = (s->frame.voiced && s->frame.f0 > 0.0f
                 && isfinite(s->frame.f0)) ? 1 : 0;
    if (!voicedNow && c->freezeFollowLive != 0) {
        float fallbackF0 = s->freezeLiveLastF0;
        if (!(fallbackF0 > 20.0f) || !isfinite(fallbackF0))
            fallbackF0 = s->freezeCapturedF0;
        inputMidiF = 69.0f + 12.0f * log2f(fallbackF0 / a4);
        voicedNow = 1;
    } else if (voicedNow) {
        inputMidiF = 69.0f + 12.0f * log2f(s->frame.f0 / a4);
    } else if (s->harmonyState.initialized) {
        inputMidiF = (float)s->harmonyState.lockedMidi;
    } else {
        inputMidiF = 60.0f;
    }

    pl_chord_detect_tick(&s->chordDetect, dtMs, chordHold, &chordInfo);

    if (chordInfo.valid && chordInfo.pcMask != 0) {
        memset(&hcfg, 0, sizeof(hcfg));
        hcfg.gridMask = chordInfo.pcMask;
        hcfg.rootPc = chordInfo.rootPc;
        hcfg.bassPc = chordInfo.bassPc;
        hcfg.isChordGrid = 1;
        hcfg.voicing = (PL_HarmonyVoicing)voicing;
        /* WP-102: Qualitaet und expliziter Bass fuer das DP-Voice-Leading. */
        hcfg.chordQuality = (int)chordInfo.quality;
        hcfg.explicitBass = chordInfo.explicitBass;
        memcpy(hcfg.customSlots, slots, sizeof(slots));
        hcfg.snapPct = snapPct;
        hcfg.pullSec = pullSec;
        hcfg.avoidLead = avoidLead;
        hcfg.glideMs = pl_inst_bget(s, PL_PARAM_GLIDE_MS);
        /* WP-92b/WP-100c: Portamento gilt auch fuer Scale/MIDI Chord.
         * floorf wegen negativem Off-Wert (-1). */
        hcfg.portamentoMode =
            (int)floorf(pl_inst_bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);
        hcfg.motionPct = motionPct;
        hcfg.maxVoices = maxVoices;
        pl_harmony_resolve_ex(&s->harmonyState, inputMidiF, &hcfg,
                              dtMs, voicedNow, &s->lastHarmony);

        if (!s->harmonyState.initialized) {
            int nslot = pl_harmony_voicing_voice_count_ex(
                            (PL_HarmonyVoicing)voicing, slots);
            if (nslot > maxVoices) nslot = maxVoices;
            if (nslot > PL_MAX_VOICES) nslot = PL_MAX_VOICES;
            memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
            s->lastHarmony.nVoices = nslot;
            s->lastHarmony.activeMask = chordInfo.pcMask;
            for (v = 0; v < nslot; ++v) {
                s->lastHarmony.targetMidi[v] = 69;
                s->lastHarmony.factor[v] = 1.0f;
                s->lastHarmony.role[v] = PL_HROLE_NONE;
            }
        }

        {
            chunk_apply_harmony_result(s, c, maxVoices, 0);
        }

        c->harmonyMaskNow = chordInfo.pcMask;
        c->harmonyRootNow = chordInfo.rootPc;
        c->chordRootNow = chordInfo.rootPc;
        c->chordBassNow = chordInfo.bassPc;
        c->chordQualityNow = (int)chordInfo.quality;
        c->chordHeldNow = chordInfo.held;
    } else {
        /* Kein aktiver/gehaltener Akkord: Rollen klickfrei freigeben.
         * Der Dry-Pfad laeuft ueber den normalen Poly-Block weiter.
         * WP-100c: Die Akkord-Pause zaehlt wie eine Stimmpause - nach
         * Ueberschreiten des Legato-Fensters snappt der naechste Akkord. */
        pl_harmony_notify_chord_gap(&s->harmonyState, dtMs,
            (int)floorf(pl_inst_bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f));
        if (s->harmonyHeld) {
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            s->harmonyHeld = 0;
        }
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        pl_inst_reset_harmony_prev(s);
    }

    run_held_poly_block_with_bend(s, c, in, out, nOut, nSamples, pl_inst_block_semitones(s), 0);
}

static void chunk_mode_harmony_scale(PL_Instance* s, PL_ChunkCtx* c,
                                     const float* const* in, float* const* out,
                                     int nOut, int nSamples)
{
    /* WP-81a: diatonischer Skalen-Harmonizer.
     *
     * Die Stimmen folgen der erkannten Eingangstonhoehe; beim kurzen
     * Verlust der Stimme (Konsonant/Pause) bleibt die letzte Rastung
     * stehen, damit die Harmonien nicht springen. CC1/Aftertouch wirken
     * wie in FREE/REFERENCE auf alle Rollen. */
    const int   key      = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_HARMONY_KEY)
                                          + 0.5f), 0, 11);
    const int   scaleIdx = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_HARMONY_SCALE)
                                          + 0.5f), 0, 11);
    const int   voicing  = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_HARMONY_VOICING)
                                          + 0.5f), 0,
                                    PL_HVOICE_COUNT - 1);
    const float snapPct  = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_TRACK),
                                     0.0f, 100.0f);
    const float pullSec  = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_PULL_SEC),
                                     0.0f, 4.0f);
    const int   avoidLead = pl_inst_bget(s, PL_PARAM_HARMONY_AVOID_LEAD) > 0.5f;
    const int   maxVoices = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MAX_VOICES)
                                          + 0.5f), 1, PL_MAX_VOICES);
    const float motionPct = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_MOTION),
                                      0.0f, 100.0f);
    const float a4 = (pl_inst_bget(s, PL_PARAM_A4) > 0.0f)
                   ? pl_inst_bget(s, PL_PARAM_A4) : 440.0f;
    const float semis = pl_inst_block_semitones(s) + pl_bend_get_semis(&s->bend);
    const uint16_t mask = pl_harmony_scale_mask(key,
                            (PL_HarmonyScale)scaleIdx);
    uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS];
    PL_HarmonyConfig hcfg;
    int k, v;
    int harmonyReset = c->doPanic;
    float dtMs;
    int voicedNow;
    float inputMidiF;

    for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k) {
        slots[k] = (uint8_t)pl_inst_clamp(
            (int)(pl_inst_bget(s, pl_params_harmony_slot_id(k))
                  + 0.5f), 0, PL_HSLOT_COUNT - 1);
    }

    pl_poly_swap_set_dry_wet(s->polySwap,
                             pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);
    pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);

    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
            harmonyReset = 1;
        else if (instance_forward_midi_expr(s, &c->sel[k])) {
            /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
        }
    }
    if (harmonyReset) {
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
        pl_harmony_reset(&s->harmonyState);
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        pl_inst_reset_harmony_prev(s);
    }

    /* WP-81e/WP-92b: kein Engine-Faktor-Glide im Harmony-Modus. Der
     * Glide (Dauer = `glideMs`, 0 = sofort; gesteuert von
     * `portamentoMode`) laeuft auf der Zieltonhoehe in pl_harmony; die
     * Faktoren folgen der LIVE-Stimme blockweise ohne Zacken. Beim
     * Verlassen des Modus wird der Nutzer-Glide wiederhergestellt
     * (Cleanup oben), damit die Altmodi 0..3 bit-identisch bleiben. */
    pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);

    /* Blockdauer (ms) und Stimmlage fuer die Noten-Entprellung. */
    dtMs = (s->sampleRate > 0.0)
        ? (1000.0f * (float)nSamples / (float)s->sampleRate) : 2.67f;
    voicedNow = (s->frame.voiced && s->frame.f0 > 0.0f
                 && isfinite(s->frame.f0)) ? 1 : 0;
    if (!voicedNow && c->freezeFollowLive != 0) {
        float fallbackF0 = s->freezeLiveLastF0;
        if (!(fallbackF0 > 20.0f) || !isfinite(fallbackF0))
            fallbackF0 = s->freezeCapturedF0;
        inputMidiF = 69.0f + 12.0f * log2f(fallbackF0 / a4);
        voicedNow = 1;
    } else if (voicedNow) {
        inputMidiF = 69.0f + 12.0f * log2f(s->frame.f0 / a4);
    } else if (s->harmonyState.initialized) {
        inputMidiF = (float)s->harmonyState.lockedMidi;
    } else {
        inputMidiF = 60.0f;
    }

    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.gridMask = mask;
    hcfg.rootPc = key;
    hcfg.bassPc = -1;
    hcfg.isChordGrid = 0;
    hcfg.voicing = (PL_HarmonyVoicing)voicing;
    memcpy(hcfg.customSlots, slots, sizeof(slots));
    hcfg.snapPct = snapPct;
    hcfg.pullSec = pullSec;
    hcfg.avoidLead = avoidLead;
    hcfg.glideMs = pl_inst_bget(s, PL_PARAM_GLIDE_MS);
    /* WP-92b/WP-100c: Portamento gilt auch fuer Scale/MIDI Chord.
     * floorf wegen negativem Off-Wert (-1). */
    hcfg.portamentoMode =
        (int)floorf(pl_inst_bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);
    hcfg.motionPct = motionPct;
    hcfg.maxVoices = maxVoices;
    pl_harmony_resolve_ex(&s->harmonyState, inputMidiF, &hcfg, dtMs,
                          voicedNow, &s->lastHarmony);

    if (!s->harmonyState.initialized) {
        /* Noch keine stabile Note (Onset-Entprellung ~24 ms): neutrale
         * 1.0-Faktoren auf den Rollen-Slots, damit die Anzeige steht und
         * die Stimmen beim ersten Ton ohne Sprung uebernehmen. */
        int nslot = pl_harmony_voicing_voice_count_ex(
                        (PL_HarmonyVoicing)voicing, slots);
        if (nslot > maxVoices) nslot = maxVoices;
        if (nslot > PL_MAX_VOICES) nslot = PL_MAX_VOICES;
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        s->lastHarmony.nVoices = nslot;
        s->lastHarmony.activeMask = mask;
        for (v = 0; v < nslot; ++v) {
            s->lastHarmony.targetMidi[v] = 69;
            s->lastHarmony.factor[v] = 1.0f;
            s->lastHarmony.role[v] = PL_HROLE_NONE;
        }
    }

    {
        chunk_apply_harmony_result(s, c, maxVoices, 1);
    }

    c->harmonyMaskNow = mask;
    c->harmonyRootNow = key;

    run_held_poly_block_with_bend(s, c, in, out, nOut, nSamples, pl_inst_block_semitones(s), 0);
}

static void chunk_mode_fixed_stack(PL_Instance* s, PL_ChunkCtx* c,
                                   const float* const* in, float* const* out,
                                   int nOut, int nSamples)
{
    /* WP-99: Fixed Stack - freier Stimmenstapel mit festen Halbton-
     * Offsets, audio-getrieben wie FREE und ohne jeden Bezug zur
     * Tonhoehenerkennung. Master-Pitch und Pitch-Bend transponieren
     * alle Stimmen gemeinsam; Glide wirkt auf den Master-Offset. */
    const int maxVoices = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MAX_VOICES)
                                         + 0.5f), 1, PL_MAX_VOICES);
    const int fillToMax = pl_inst_bget(s, PL_PARAM_STACK_FILL) > 0.5f;
    const float semis = pl_inst_block_semitones(s) + pl_bend_get_semis(&s->bend)
                      + (c->freezeFollowLive ? c->freezeFollowSemis : 0.0f);
    int slots8[PL_STACK_MAX_SLOTS];
    int stackOffsets[PL_MAX_VOICES];
    int stackNotes[PL_MAX_VOICES];
    float stackFactors[PL_MAX_VOICES];
    float stackPans[PL_MAX_VOICES];
    int k, nApply;
    int stackReset = c->doPanic;

    /* Negative Offsets brauchen echtes Runden: (int)(-25 + 0.5) waere
     * in C -24 (Trunkierung Richtung Null) und wuerde "Off" aktiv machen. */
    for (k = 0; k < PL_STACK_MAX_SLOTS; ++k)
        slots8[k] = (int)floorf(
            pl_inst_bget(s, (PL_ParamId)(PL_PARAM_STACK_SLOT_1 + k)) + 0.5f);

    pl_poly_swap_set_dry_wet(s->polySwap,
                             pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);
    pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);
    pl_poly_swap_set_glide_ms(s->polySwap, pl_inst_bget(s, PL_PARAM_GLIDE_MS));

    /* Panik/All-Notes-Off + Mod-Wheel/Aftertouch wie in FREE. */
    for (k = 0; k < c->nSel; ++k) {
        if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
            stackReset = 1;
        else if (instance_forward_midi_expr(s, &c->sel[k])) {
            /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
        }
    }
    if (stackReset) {
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
        s->harmonyHeld = 0;
    }

    nApply = resolve_fixed_stack(slots8, fillToMax, maxVoices,
                                 stackOffsets, stackNotes,
                                 stackFactors, stackPans);
    if (nApply > 0) {
        pl_poly_swap_set_harmony_voices(s->polySwap, nApply,
                                        stackNotes, stackFactors);
        pl_poly_swap_set_harmony_pans(s->polySwap, nApply, stackPans);
        if (pl_bend_is_active(&s->bend))
            pl_poly_swap_snap_factors(s->polySwap);
        s->harmonyHeld = 1;
    } else if (s->harmonyHeld) {
        /* Alle acht Slots Off: Wet-Bus sauber verstummen lassen. */
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
        s->harmonyHeld = 0;
    }

    {
        const float baseSemis =
            pl_inst_block_semitones(s) + (c->freezeFollowLive ? c->freezeFollowSemis : 0.0f);
        run_held_poly_block_with_bend(s, c, in, out, nOut, nSamples, baseSemis, 1);
    }
}

/* WP-87b polish: per-event view of the MIDI Poly renderer (type: 1 ON, 2 OFF,
 * 3 All-Notes-Off, 4 Sustain, 5..8/10..12 expressions, 9 CC, 13 CHOKE). */
struct PolyEv {
    int off;
    int type;
    int note;
    int vel;
    int channel;
    int32_t noteId;
    float exprVal;
};

static int poly_ev_is_expression_type(int ty)
{
    return (ty >= 5 && ty <= 8) || (ty >= 10 && ty <= 12);
}

/* WP-87b polish: 1 if NOTE_OFF/NOTE_CHOKE could refer to the same note/identity
 * as NOTE_ON. A matching OFF must never be reordered before its ON (zero-length
 * note protection). CLAP wildcard OFF (noteId == 0) matches by key+channel;
 * wildcard all-keys OFF (note < 0) blocks every reorder. */
static int poly_ev_same_identity(const struct PolyEv* on, const struct PolyEv* off)
{
    if (off->note < 0) return 1;
    if (on->noteId > 0 && off->noteId > 0) return (on->noteId == off->noteId) ? 1 : 0;
    if (on->noteId > 0 && off->noteId == 0)
        return (on->note == off->note && (off->channel == 0 || on->channel == off->channel)) ? 1
                                                                                             : 0;
    return (on->note == off->note &&
            (on->channel == off->channel || on->channel == 0 || off->channel == 0))
               ? 1
               : 0;
}

static void chunk_mode_midi_poly(PL_Instance* s, PL_ChunkCtx* c,
                                 const float* const* in, float* const* out,
                                 int nOut, int nSamples)
{
    struct PolyEv pev[PL_INSTANCE_MAX_IN_EVENTS];
    int npev = 0;
    const int lastOff = pl_inst_max(0, nSamples - 1);
    const int mpeInMode = inst_mpe_in_mode(s);
    int k;

    /* WP-30.2: Dry/Wet blocklokal vorrangig an die Poly-Mischung.
     * WP-118: Pitch Snap/Pull blocklokal an die Engine (MIDI Mono/Poly). */
    if (s->polySwap != NULL) {
        pl_poly_swap_set_dry_wet(s->polySwap,
                                 pl_inst_bget(s, PL_PARAM_DRY_WET) * 0.01f);
        pl_poly_swap_set_pitch_snap(s->polySwap,
                                    pl_inst_bget(s, PL_PARAM_HARMONY_TRACK));
        pl_poly_swap_set_pitch_pull(s->polySwap,
                                    pl_inst_bget(s, PL_PARAM_HARMONY_PULL_SEC));
    }

    for (k = 0; k < c->nSel && npev < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
        const PL_MidiInEvent* e = &c->sel[k];
        int off = pl_inst_clamp(e->sampleOffset, 0, lastOff);
        int ty = 0;
        struct PolyEv* pe = &pev[npev];
        if (e->type == PL_MIDIIN_NOTE_ON)
            ty = 1;
        else if (e->type == PL_MIDIIN_NOTE_OFF)
            ty = 2;
        else if (e->type == PL_MIDIIN_ALL_NOTES_OFF)
            ty = 3;
        else if (e->type == PL_MIDIIN_SUSTAIN)
            ty = 4;
        else if (e->type == PL_MIDIIN_MOD_WHEEL)
            ty = 5;
        else if (e->type == PL_MIDIIN_CHANNEL_PRESSURE)
            ty = 6;
        else if (e->type == PL_MIDIIN_POLY_AFTERTOUCH)
            ty = 7;
        else if (e->type == PL_MIDIIN_PITCH_BEND)
            ty = 8;
        else if (e->type == PL_MIDIIN_CC)
            ty = 9;
        else if (e->type == PL_MIDIIN_NOTE_TUNING)
            ty = 10;
        else if (e->type == PL_MIDIIN_NOTE_PRESSURE)
            ty = 11;
        else if (e->type == PL_MIDIIN_NOTE_BRIGHTNESS)
            ty = 12;
        else if (e->type == PL_MIDIIN_NOTE_CHOKE)
            ty = 13;
        else
            continue;
        pe->off = off;
        pe->type = ty;
        pe->note = -1;
        pe->vel = 0;
        pe->channel = e->channel;
        pe->noteId = e->noteId;
        pe->exprVal = e->exprValue;
        if (ty == 1) {
            pe->note = e->note;
            pe->vel = e->velocity;
        } else if (ty == 2 || ty == 13) {
            pe->note = e->note;
        } else if (ty == 4) {
            pe->vel = (e->value >= 64) ? 127 : 0;
        } else if (ty == 5 || ty == 6) {
            pe->vel = pl_inst_clamp(e->value, 0, 127);
        } else if (ty == 7) {
            pe->note = e->note;
            pe->vel = pl_inst_clamp(e->value, 0, 127);
        } else if (ty == 8) {
            pe->vel = pl_inst_clamp(e->value, 0, 16383);
        } else if (ty == 9) {
            pe->note = e->note; /* CC number */
            pe->vel = pl_inst_clamp(e->value, 0, 127);
        } else if (ty == 10 || ty == 11 || ty == 12) {
            pe->note = e->note;
            pe->exprVal = e->exprValue;
        }
        ++npev;
    }

    /* WP-87b polish: stable ascending sampleOffset order (no-op for already
     * sorted streams, so regular host paths stay bit-identical). */
    {
        int i;
        for (i = 1; i < npev; ++i) {
            const struct PolyEv key = pev[i];
            int j = i - 1;
            while (j >= 0 && pev[j].off > key.off) {
                pev[j + 1] = pev[j];
                --j;
            }
            pev[j + 1] = key;
        }
    }
    /* WP-87b polish: at the SAME sample offset, process NOTE_OFF/NOTE_CHOKE of
     * a DIFFERENT identity before NOTE_ON, so a same-sample chord transition
     * releases the old voice before the new Note-On asks for a slot.
     * Guards: SUSTAIN (4) and ALL_NOTES_OFF (3) are barriers; an OFF never
     * crosses an ON that may refer to the same note/identity; expression
     * events are crossed only when their nearest preceding ON is a different
     * identity (so ON+expression pairs stay attached). No preceding
     * different-identity ON -> event order is 100% unchanged. */
    {
        int i;
        for (i = 0; i < npev; ++i) {
            int j;
            if (pev[i].type != 2 && pev[i].type != 13) continue;
            j = i;
            while (j > 0) {
                const struct PolyEv* prev = &pev[j - 1];
                const struct PolyEv* cur = &pev[j];
                int canSwap = 0;
                if (prev->off != cur->off) break;
                if (prev->type == 3 || prev->type == 4) break;
                if (prev->type == 1) {
                    if (poly_ev_same_identity(prev, cur)) break;
                    canSwap = 1;
                } else if (poly_ev_is_expression_type(prev->type)) {
                    int b = j - 1;
                    while (b >= 0 && pev[b].off == cur->off &&
                           poly_ev_is_expression_type(pev[b].type))
                        --b;
                    if (b >= 0 && pev[b].off == cur->off && pev[b].type == 1 &&
                        !poly_ev_same_identity(&pev[b], cur))
                        canSwap = 1;
                }
                if (!canSwap) break;
                {
                    const struct PolyEv tmp = pev[j - 1];
                    pev[j - 1] = pev[j];
                    pev[j] = tmp;
                }
                --j;
            }
        }
    }

    {
        const float snapPct = pl_inst_clampf(pl_inst_bget(s, PL_PARAM_HARMONY_TRACK),
                                        0.0f, 100.0f);
        const float liveFollowWeight = (c->freezeFollowLive
                                        && s->frame.reference == PL_REF_SNAP_TO_NOTE
                                        && snapPct < 99.5f)
                                       ? (1.0f - snapPct * 0.01f) : 0.0f;
        const float baseSemis =
            pl_inst_block_semitones(s) + liveFollowWeight * c->freezeFollowSemis;
        const float semis = baseSemis + pl_bend_get_semis(&s->bend);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);
        if (pl_bend_is_active(&s->bend))
            pl_poly_swap_snap_factors(s->polySwap);

        {
            const int effCh = pl_inst_min(nOut, s->polyChannels);
            int pos = 0;
            int e;
            const float* monoIn = c->engMonoIn;

            if (monoIn == NULL) {
                if (s->monoScratch != NULL && s->monoScratchCap >= nSamples) {
                    int i;
                    for (i = 0; i < nSamples; ++i)
                        s->monoScratch[i] = in[0][i];
                    monoIn = s->monoScratch;
                } else {
                    monoIn = in[0];
                }
            }

            for (e = 0; e < npev; ++e) {
                const int off = pev[e].off;
                const int ch = pev[e].channel;
                int bendRange = 0;
                const int isMember = (ch >= 1 && ch <= 16)
                                         ? inst_mpe_classify_channel(s, mpeInMode, ch, &bendRange)
                                         : 0;

                if (off > pos) {
                    render_poly_span_with_bend(s, c->freezeActiveNow, monoIn, out, effCh, pos,
                                               off - pos, nSamples, baseSemis, 1);
                    pos = off;
                }
                if (pev[e].type == 9) {
                    inst_mpe_handle_cc(s, mpeInMode, ch, pev[e].note, pev[e].vel);
                    continue;
                }
                if (pev[e].type == 5) {
                    pl_poly_swap_set_mod_wheel(s->polySwap, (float)pev[e].vel / 127.0f);
                    continue;
                }
                if (pev[e].type == 7) {
                    pl_poly_swap_set_poly_aftertouch(s->polySwap, pev[e].note,
                                                     (float)pev[e].vel / 127.0f);
                    continue;
                }
                if (pev[e].type == 10) {
                    if (c->monoPolyMode) {
                        pl_poly_swap_set_voice_tuning_expr(s->polySwap, -1, 0, 0, pev[e].exprVal,
                                                           0);
                    } else {
                        pl_poly_swap_set_voice_tuning_expr(s->polySwap, pev[e].note, ch,
                                                           pev[e].noteId, pev[e].exprVal, 0);
                    }
                    continue;
                }
                if (pev[e].type == 11) {
                    if (c->monoPolyMode) {
                        pl_poly_swap_set_voice_pressure_expr(s->polySwap, -1, 0, 0, pev[e].exprVal);
                    } else {
                        pl_poly_swap_set_voice_pressure_expr(s->polySwap, pev[e].note, ch,
                                                             pev[e].noteId, pev[e].exprVal);
                    }
                    continue;
                }
                if (pev[e].type == 12) {
                    /* NOTE_BRIGHTNESS accepted, neutral in WP-87b. */
                    continue;
                }
                if (pev[e].type == 6) {
                    if (isMember) {
                        pl_poly_swap_set_voice_pressure_expr(s->polySwap, -1, ch, 0,
                                                             (float)pev[e].vel / 127.0f);
                    } else {
                        pl_poly_swap_set_channel_pressure(s->polySwap, (float)pev[e].vel / 127.0f);
                    }
                    continue;
                }
                if (pev[e].type == 8) {
                    if (isMember) {
                        const float bsemis =
                            (((float)pev[e].vel - 8192.0f) / 8192.0f) * (float)bendRange;
                        if (ch >= 1 && ch <= 16) s->mpeChanPendingBend[ch] = bsemis;
                        pl_poly_swap_set_voice_tuning_expr(s->polySwap, -1, ch, 0, bsemis, 0);
                    } else {
                        pl_bend_set_bend14(&s->bend, pev[e].vel);
                        pl_poly_swap_set_pitch_offset_semitones(
                            s->polySwap, baseSemis + pl_bend_get_semis(&s->bend));
                        if (pl_bend_is_active(&s->bend)) pl_poly_swap_snap_factors(s->polySwap);
                    }
                    continue;
                }

                if (c->monoPolyMode) {
                    /* WP-49: Ein-Stimmen-Spielverhalten mit Notenstapel.
                     * WP-87b: MPE/CLAP expressions apply to the active mono
                     * voice via the wildcard (note -1, ch 0, noteId 0). */
                    if (pev[e].type == 1) {
                        const int n = pev[e].note;
                        if (n >= 0 && n < 128) {
                            if (s->polySustained[n]) s->polySustained[n] = 0;
                            s->polyKeyDown[n] = 1;
                            mono_stack_push(s, n);
                            mono_stack_apply(s, pev[e].vel);
                            if (isMember && ch >= 1 && ch <= 16 &&
                                s->mpeChanPendingBend[ch] != 0.0f) {
                                pl_poly_swap_set_voice_tuning_expr(s->polySwap, -1, 0, 0,
                                                                   s->mpeChanPendingBend[ch], 1);
                            }
                        }
                    } else if (pev[e].type == 2 || pev[e].type == 13) {
                        const int n = pev[e].note;
                        const int ignoreSustain = (pev[e].type == 13) ? 1 : 0;
                        if (n >= 0 && n < 128) {
                            if (!ignoreSustain && s->polySustainDown) {
                                if (s->polyKeyDown[n]) {
                                    s->polyKeyDown[n] = 0;
                                    s->polySustained[n] = 1;
                                }
                            } else {
                                s->polyKeyDown[n] = 0;
                                s->polySustained[n] = 0;
                                mono_stack_remove(s, n);
                                mono_stack_apply(s, 100);
                            }
                        }
                    } else if (pev[e].type == 4) {
                        const int on = (pev[e].vel >= 64) ? 1 : 0;
                        if (s->polySustainDown && !on) {
                            int n;
                            for (n = 0; n < 128; ++n) {
                                if (s->polySustained[n]) {
                                    s->polySustained[n] = 0;
                                    mono_stack_remove(s, n);
                                }
                            }
                            mono_stack_apply(s, 100);
                        }
                        s->polySustainDown = on;
                    } else {
                        /* Panik/All-Notes-Off: Stapel leeren, Stimme stumm -
                         * der naechste Ton ist danach wieder spielbar. */
                        pl_poly_swap_all_notes_off(s->polySwap);
                        pl_bend_reset(&s->bend);
                        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, baseSemis);
                        pl_inst_clear_poly_keys(s);
                        pl_inst_mono_stack_clear(s);
                        s->monoPolyPlayedNote = -1;
                        inst_clear_tracked_notes(s);
                    }
                } else if (pev[e].type == 1) {
                    const int n = pev[e].note;
                    const int noteIdOn = (pev[e].noteId > 0) ? 1 : 0;
                    const int scopedCh = noteIdOn ? ch : (isMember ? ch : 0);
                    const int32_t nid = noteIdOn ? pev[e].noteId : 0;
                    const float initTune =
                        noteIdOn
                            ? 0.0f
                            : (isMember && ch >= 1 && ch <= 16 ? s->mpeChanPendingBend[ch] : 0.0f);
                    if (!noteIdOn && !isMember) {
                        if (n >= 0 && n < 128 && !s->polyKeyDown[n]) {
                            s->polyKeyDown[n] = 1;
                            if (s->polySustained[n])
                                s->polySustained[n] = 0;
                            else
                                s->polySounding++;
                        }
                        pl_poly_swap_note_on(s->polySwap, n, pev[e].vel);
                        if (n >= 0 && n < 128) inst_tracked_add(s, n, 0, 0);
                    } else {
                        if (n >= 0 && n < 128) inst_tracked_add(s, n, scopedCh, nid);
                        pl_poly_swap_note_on_expr(s->polySwap, n, pev[e].vel, scopedCh, nid,
                                                  initTune);
                    }
                    s->polySounding = s->polyTrackedCount;
                } else if (pev[e].type == 2) {
                    const int n = pev[e].note;
                    const int noteIdOn = (pev[e].noteId > 0) ? 1 : 0;
                    if (n < 0 && ch == 0 && !noteIdOn) {
                        /* CLAP wildcard NOTE_OFF (all channels, all keys). */
                        pl_poly_swap_all_notes_off(s->polySwap);
                        pl_inst_clear_poly_keys(s);
                        inst_clear_tracked_notes(s);
                        s->polySounding = 0;
                    } else if (!noteIdOn && !isMember && n >= 0 && n < 128 &&
                               (s->polyKeyDown[n] || s->polySustained[n])) {
                        if (s->polySustainDown) {
                            if (s->polyKeyDown[n]) {
                                s->polyKeyDown[n] = 0;
                                s->polySustained[n] = 1;
                            }
                            {
                                PL_TrackedMidiNote* t = inst_tracked_find(s, n, 0, 0);
                                if (t != NULL) t->keyDown = 0;
                            }
                        } else {
                            PL_TrackedMidiNote* t = inst_tracked_find(s, n, 0, 0);
                            if (s->polyKeyDown[n]) {
                                s->polyKeyDown[n] = 0;
                                s->polySounding--;
                            } else if (s->polySustained[n]) {
                                s->polySustained[n] = 0;
                                s->polySounding--;
                            }
                            pl_poly_swap_note_off(s->polySwap, n);
                            inst_tracked_remove(s, t);
                        }
                    } else {
                        /* CLAP (exact or wildcard note_id == -1) and MPE Note-Off. */
                        PL_TrackedMidiNote* t =
                            inst_tracked_find_for_release(s, n, ch, pev[e].noteId, 1);
                        if (t != NULL) {
                            const int tnote = t->note;
                            const int tch = t->channel;
                            const int32_t tnid = t->noteId;
                            if (s->polySustainDown) {
                                if (t->keyDown) t->keyDown = 0;
                            } else {
                                inst_tracked_remove(s, t);
                                pl_poly_swap_note_off_expr(s->polySwap, tnote, tch, tnid);
                            }
                        } else if (!s->polySustainDown && n >= 0 && n < 128) {
                            pl_poly_swap_note_off_expr(s->polySwap, n, ch, pev[e].noteId);
                        }
                    }
                    s->polySounding = s->polyTrackedCount;
                } else if (pev[e].type == 13) {
                    if (pev[e].note < 0 && ch == 0 && pev[e].noteId == 0) {
                        /* CLAP wildcard NOTE_CHOKE (all channels, all keys). */
                        pl_poly_swap_all_notes_off(s->polySwap);
                        pl_inst_clear_poly_keys(s);
                        inst_clear_tracked_notes(s);
                        s->polySounding = 0;
                    } else {
                        PL_TrackedMidiNote* t =
                            inst_tracked_find_for_release(s, pev[e].note, ch, pev[e].noteId, 0);
                        if (t != NULL) {
                            const int tnote = t->note;
                            const int tch = t->channel;
                            const int32_t tnid = t->noteId;
                            if (tch == 0 && tnid == 0 && tnote >= 0 && tnote < 128) {
                                s->polyKeyDown[tnote] = 0;
                                s->polySustained[tnote] = 0;
                            }
                            inst_tracked_remove(s, t);
                            pl_poly_swap_note_off_expr(s->polySwap, tnote, tch, tnid);
                        } else if (pev[e].note >= 0 && pev[e].note < 128) {
                            pl_poly_swap_note_off_expr(s->polySwap, pev[e].note, ch, pev[e].noteId);
                        }
                        s->polySounding = s->polyTrackedCount;
                    }
                } else if (pev[e].type == 4) {
                    const int on = (pev[e].vel >= 64) ? 1 : 0;
                    if (s->polySustainDown && !on) {
                        int n;
                        for (n = 0; n < 128; ++n) {
                            if (s->polySustained[n]) {
                                PL_TrackedMidiNote* t;
                                s->polySustained[n] = 0;
                                if (s->polySounding > 0) s->polySounding--;
                                pl_poly_swap_note_off(s->polySwap, n);
                                t = inst_tracked_find(s, n, 0, 0);
                                if (t != NULL) inst_tracked_remove(s, t);
                            }
                        }
                        {
                            int i;
                            for (i = 0; i < PL_INST_MAX_TRACKED_NOTES; ++i) {
                                PL_TrackedMidiNote* t = &s->polyTracked[i];
                                if (t->active && !t->keyDown &&
                                    (t->channel != 0 || t->noteId != 0)) {
                                    const int tnote = t->note;
                                    const int tch = t->channel;
                                    const int32_t tnid = t->noteId;
                                    inst_tracked_remove(s, t);
                                    pl_poly_swap_note_off_expr(s->polySwap, tnote, tch, tnid);
                                }
                            }
                        }
                    }
                    s->polySustainDown = on;
                    s->polySounding = s->polyTrackedCount;
                } else if (pev[e].type == 3) {
                    pl_poly_swap_all_notes_off(s->polySwap);
                    pl_bend_reset(&s->bend);
                    pl_poly_swap_set_pitch_offset_semitones(s->polySwap, baseSemis);
                    pl_inst_clear_poly_keys(s);
                    s->polySounding = 0;
                    inst_clear_tracked_notes(s);
                }
            }
            if (pos < nSamples) {
                render_poly_span_with_bend(s, c->freezeActiveNow, monoIn, out, effCh, pos,
                                           nSamples - pos, nSamples, baseSemis, 1);
            }

            {
                int ch;
                for (ch = effCh; ch < nOut; ++ch)
                    if (out[ch] != NULL) memset(out[ch], 0, (size_t)nSamples * sizeof(float));
            }
        }
    }
}

static void chunk_dispatch_midi_and_modes(PL_Instance* s, PL_ChunkCtx* c,
                                          const float* const* in,
                                          float* const* out,
                                          int nIn, int nOut, int nSamples)
{
/* WP-30.2: Modus-Dispatch ausschliesslich aus dem Block-Snapshot. Der
 * AKTIVE Modus (WP-33, pl_instance_active_mode) ist nur fuer
 * Latenz/Service/Diagnose (Message-Thread) relevant. */
/* WP-43: Die Entscheidung "laeuft eine Engine und auf welchem Pfad" kommt
 * aus dem Plan (engine_used).
 * WP-46 Schritt 3/4/5/6: ALLE vier Modi laufen ueber den Poly-Motor (FREE,
 * REFERENCE, MIDI_MONO je eine wirksame Stimme; MIDI_POLY unveraendert).
 * Es gibt keinen Mono-Codec-Zweig mehr. Ist der Pool nicht bereit
 * (polySwap == NULL oder nicht vorbereitet), greift run_dry_fallback(). */
c->freeMode = s->blockPlan.engine_used && (c->srcBlock == PL_SRC_FREE)
           && s->polySwap != NULL && s->polyPrepared;
c->refPolyMode = s->blockPlan.engine_used && (c->srcBlock == PL_SRC_REFERENCE)
              && s->polySwap != NULL && s->polyPrepared;
c->polyMode = s->blockPlan.engine_used && (c->srcBlock == PL_SRC_MIDI_POLY)
           && s->polySwap != NULL && s->polyPrepared;
c->monoPolyMode = s->blockPlan.engine_used && (c->srcBlock == PL_SRC_MIDI_MONO)
               && s->polySwap != NULL && s->polyPrepared;
c->harmonyScaleMode = s->blockPlan.engine_used
                   && (c->srcBlock == PL_SRC_HARMONY_SCALE)
                   && s->polySwap != NULL && s->polyPrepared;
c->harmonyChordMode = s->blockPlan.engine_used
                   && (c->srcBlock == PL_SRC_HARMONY_CHORD)
                   && s->polySwap != NULL && s->polyPrepared;
c->fixedStackMode = s->blockPlan.engine_used
                 && (c->srcBlock == PL_SRC_FIXED_STACK)
                 && s->polySwap != NULL && s->polyPrepared;
/* WP-114d: Per-Voice-ADSR gilt in MIDI Chord und Scale. */
if (s->polySwap != NULL)
    pl_poly_swap_set_harmony_env_enabled(s->polySwap,
        (c->harmonyChordMode || c->harmonyScaleMode) ? 1 : 0);
/* WP-114: Beim Verlassen einer CC64-Freeze-Rolle keine per Sustain
 * haengenden Noten stehen lassen. */
if (c->sustainReleaseNeeded) {
    instance_release_sustained_only(s);
    c->sustainReleaseNeeded = 0;
}
/* WP-100: Voice Unison blocklokal aus dem Snapshot (keine Allokation,
 * kein Lock). */
{
    const int unisonMode = pl_inst_clamp(
        (int)(pl_inst_bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
        PL_UNISON_OFF, PL_UNISON_MAX);
    if (s->polySwap != NULL) {
        /* Nur die Modi, die die Poly-Engine selbst betreiben, nutzen
         * Unison; Fixed Stack behaelt seinen eigenen Fill-Schalter. */
        pl_poly_swap_set_unison_mode(
            s->polySwap,
            (c->polyMode || c->monoPolyMode) ? unisonMode : PL_UNISON_OFF,
            c->monoPolyMode ? 1 : 0);
        if (c->monoPolyMode) {
            if (unisonMode != PL_UNISON_OFF) {
                pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
            } else if (pl_poly_swap_active_voices(s->polySwap) <= 1) {
                /* Erst wenn die Kopien sauber ausgeblendet sind, kehrt die
                 * Ein-Stimmen-Grenze zurueck (kein harter Klick). */
                pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
            }
        }
    }
}

/* WP-81b: Moduswechsel in/aus MIDI Chord verwirft den Event-Zustand des
 * Detektors, damit keine Tasten aus einem frueheren Take nachklingen. */
if (c->harmonyChordMode && !s->harmonyChordActive) {
    pl_chord_detect_reset(&s->chordDetect);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
} else if (!c->harmonyChordMode && s->harmonyChordActive) {
    pl_chord_detect_reset(&s->chordDetect);
}
s->harmonyChordActive = c->harmonyChordMode;
/* WP-114d: Verlassen der Harmony-Modi verwirft den Vorzustand. */
if (!c->harmonyScaleMode && !c->harmonyChordMode) {
    int pv;
    s->prevHarmonyCount = 0;
    for (pv = 0; pv < PL_MAX_VOICES; ++pv)
        s->prevHarmonyNotes[pv] = -1;
}
/* Audit D1 / Carbon 2 (T2-4): Nach dem Verlassen von MIDI Chord/Scale oder
 * Sidechain stets den Nutzer-Glide wiederherstellen - unabhaengig davon, ob
 * ein Akkord/eine Skala gehalten wurde (sonst bleibt glideMs dauerhaft 0). */
const int extGlideMode = (c->harmonyScaleMode || c->harmonyChordMode
                          || c->srcBlock == PL_SRC_REFERENCE) ? 1 : 0;
if (s->prevHarmonyGlideActive && !extGlideMode) {
    if (s->polySwap != NULL)
        pl_poly_swap_set_glide_ms(s->polySwap,
                                  pl_inst_bget(s, PL_PARAM_GLIDE_MS));
}
s->prevHarmonyGlideActive = extGlideMode;

/* Audit D1: Beim Verlassen von {MIDI_MONO, MIDI_POLY} duerfen weder
 * gedrueckte/gesustainete Tasten noch klingende Stimmen in einen anderen
 * Modus lecken. Direkter Wechsel MIDI_MONO <-> MIDI_POLY bleibt nahtlos. */
if (s->prevPolyMidiActive && !(c->polyMode || c->monoPolyMode)) {
    if (s->polySwap != NULL)
        pl_poly_swap_all_notes_off(s->polySwap);
    pl_inst_clear_poly_keys(s);
    pl_inst_mono_stack_clear(s);
    s->monoPolyPlayedNote = -1;
    s->polySounding = 0;
    inst_clear_tracked_notes(s);
}
s->prevPolyMidiActive = (c->polyMode || c->monoPolyMode) ? 1 : 0;

/* WP-99: Uebergang zwischen Fixed Stack und den Harmonizer-Modi sauber
 * trennen. Bei einem Wechsel werden die alten Rollen-/Stapel-Stimmen und
 * Pan-Positionen sofort freigegeben; der Zielzweig baut denselben Block
 * frisch auf. So bleibt weder eine Haltenote noch eine veraltete
 * Stereo-Position stehen. */
if (c->fixedStackMode != s->prevFixedStack && s->harmonyHeld) {
    if (s->polySwap != NULL) {
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
    }
    pl_harmony_reset(&s->harmonyState);
    pl_chord_detect_reset(&s->chordDetect);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    pl_inst_reset_harmony_prev(s);
}
s->prevFixedStack = c->fixedStackMode;

/* WP-81a/WP-81b/WP-99: Harmonizer/Stack verlassen -> Rollen freigeben,
 * beide Gitter-Zustaende loeschen und den Nutzer-Glide wiederherstellen. */
if (!c->harmonyScaleMode && !c->harmonyChordMode && !c->fixedStackMode
    && s->harmonyHeld) {
    if (s->polySwap != NULL) {
        pl_poly_swap_clear_harmony_voices(s->polySwap);
        pl_poly_swap_clear_harmony_pans(s->polySwap);
        /* Smooth-Fix: der 22-ms-Mindest-Glide gilt ausschliesslich in
         * den Harmonizer-Modi. Alle anderen Modi erhalten hier sofort
         * wieder exakt den Nutzer-Glide (bit-identisches Altverhalten). */
        pl_poly_swap_set_glide_ms(s->polySwap,
                                  pl_inst_bget(s, PL_PARAM_GLIDE_MS));
    }
    pl_harmony_reset(&s->harmonyState);
    pl_chord_detect_reset(&s->chordDetect);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    pl_inst_reset_harmony_prev(s);
}

/* FREE/REFERENCE verlassen: Haltenote loesen und die Referenz-Semantik des
 * Poly-Pfads wieder auf den (unveraenderten) Parameter stellen. Ohne
 * diesen Schritt bliebe die Haltenote in MIDI_POLY haengen bzw. der
 * FIXED-A4-Modus stehen. */
if (!c->freeMode && !c->refPolyMode && s->freeHeld) {
    if (s->polySwap != NULL) {
        pl_poly_swap_release_hold(s->polySwap, s->freeHeldNote);
        /* Referenz-Semantik und Halbton-Offset auf den Parameterzustand
         * zurueckstellen, damit ein spaeterer Build nicht die
         * FREE-Kompensation (12*log2(a4/440)) erbt. */
        pl_poly_swap_set_reference(s->polySwap,
            (int)(pl_inst_bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f));
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                                pl_inst_block_semitones(s));
    }
    s->freeHeld = 0;
    s->freeHeldNote = -1;
}

/* WP-49: Notenstapel nur im Ein-Stimmen-Modus fuehren.
 *  - Eintritt: Stapel aus den aktuell gehaltenen Tasten aufbauen, damit
 *    kein Ton verloren geht und keine Note haengen bleibt; der oberste Ton
 *    klingt (Uebernahme der laufenden Stimme).
 *  - Austritt: Stapel leeren. Die klingende Note bleibt stehen - ein
 *    Moduswechsel MIDI_MONO <-> MIDI_POLY erzeugt keinen Aussetzer.
 * Nur Audio-Thread, kein Alloc, kein Lock. */
if (c->monoPolyMode && !s->monoStackActivePrev) {
    int n;
    pl_inst_mono_stack_clear(s);
    for (n = 0; n < 128; ++n)
        if (s->polyKeyDown[n] || s->polySustained[n])
            mono_stack_push(s, n);
    mono_stack_apply(s, 100);
} else if (!c->monoPolyMode && s->monoStackActivePrev) {
    pl_inst_mono_stack_clear(s);
}
s->monoStackActivePrev = c->monoPolyMode;


    if (c->monoPolyMode) {
        chunk_mode_midi_mono(s, c);
    }
    chunk_sync_midi_expr_params(s, c);

    if (c->freeMode) {
        chunk_mode_free(s, c, in, out, nOut, nSamples);
    } else if (c->refPolyMode) {
        chunk_mode_sidechain(s, c, in, out, nOut, nSamples);
    } else if (c->harmonyChordMode) {
        chunk_mode_harmony_chord(s, c, in, out, nOut, nSamples);
    } else if (c->harmonyScaleMode) {
        chunk_mode_harmony_scale(s, c, in, out, nOut, nSamples);
    } else if (c->fixedStackMode) {
        chunk_mode_fixed_stack(s, c, in, out, nOut, nSamples);
    } else if (c->polyMode || c->monoPolyMode) {
        chunk_mode_midi_poly(s, c, in, out, nOut, nSamples);
    } else {
        int k;
        for (k = 0; k < c->nSel; ++k) {
            if (c->sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
                pl_bend_reset(&s->bend);
            else if (c->sel[k].type == PL_MIDIIN_PITCH_BEND)
                pl_bend_set_bend14(&s->bend, c->sel[k].value);
        }
        pl_bend_advance(&s->bend, nSamples);
        run_dry_fallback(in, out, nIn, nOut, nSamples);
    }
}

static void chunk_render_and_publish(PL_Instance* s, PL_ChunkCtx* c,
                                     int nSamples,
                                     PL_MidiOutEvent* outEvents,
                                     int maxOutEvents, int* nOutEvents)
{
/* ---- P4: Latenz-kompensierte MIDI-Events in den Ausgang ---- */
if (c->doPanic) {
    PL_MidiEvent pev[96];
    int np = 0;
    int k;
    if (c->midiOutMode == PL_MIDI_OUT_MODE_PITCH_DETECT) {
        if (s->midiOut != NULL) np = pl_midi_out_panic(s->midiOut, pev, 96);
    } else {
        if (s->mpeOut != NULL) np = pl_mpe_out_panic(s->mpeOut, pev, 96);
        if (s->midiOut != NULL) pl_midi_out_reset(s->midiOut);
    }
    if (s->midiDelay != NULL)
        pl_midi_delay_reset(s->midiDelay);
    for (k = 0; k < np; ++k)
        add_out_event(outEvents, maxOutEvents, nOutEvents,
                      nSamples, 0, &pev[k]);
    atomic_store_explicit(&s->uiMidiNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiBend14, 8192, memory_order_relaxed);
}

/* WP-87a: Multi-Voice / MPE MIDI-Out. Runs after chunk_dispatch_midi_and_modes()
 * has updated PL_VoicePool and before the latency-compensated delay ring is
 * drained. Stack-only, allocation-free. */
if (c->midiOutMode != PL_MIDI_OUT_MODE_PITCH_DETECT && s->mpeOut != NULL && !c->doPanic) {
    PL_MpeFrame mf;
    const PL_PitchResult* lastRes =
        (s->detector != NULL) ? pl_pitch_detect_last(s->detector) : NULL;
    int fixedRefNote = s->frame.fixedReferenceNote;
    int hasDiscreteTarget;
    int isFixedRootMidi;
    int freezeFrozen;
    int v;
    float a4;
    float baseF0 = 0.0f;
    float humFormant[PL_HUMANIZE_MAX_VOICES];
    float humGain[PL_HUMANIZE_MAX_VOICES];
    float dtSec;
    int cnt;

    memset(&mf, 0, sizeof(mf));
    mf.enabled = (pl_inst_bget(s, PL_PARAM_MIDI_OUT_ENABLED) > 0.5f) ? 1 : 0;
    mf.mode = c->midiOutMode;
    isFixedRootMidi =
        ((c->polyMode || c->monoPolyMode) && s->frame.reference == PL_REF_FIXED_A4) ? 1 : 0;
    mf.audioGated = isFixedRootMidi ? 0 : 1;
    a4 = (s->frame.a4 > 0.0f && isfinite(s->frame.a4)) ? s->frame.a4 : 440.0f;

    dtSec = (s->sampleRate > 0.0) ? (float)((double)nSamples / s->sampleRate) : 0.0f;

    /* WP-87a polish: fast asymmetric RMS envelope (3 ms attack / 30 ms
     * release) so plucked E-Bass / vocal onsets reach high velocity and
     * pressure immediately, without 41 Hz ripple on the release tail. */
    {
        const float blkRms = midi_env_block_rms(c->engMonoIn, nSamples);
        const float tau = (blkRms > s->midiEnvRms) ? 0.003f : 0.030f;
        const float alpha = (dtSec > 0.0f) ? (1.0f - expf(-dtSec / tau)) : 0.0f;
        s->midiEnvRms += (blkRms - s->midiEnvRms) * alpha;
        if (s->midiEnvRms < 1.0e-12f) s->midiEnvRms = 0.0f;
        if (!isfinite(s->midiEnvRms)) s->midiEnvRms = 0.0f;
    }

    freezeFrozen = (c->freezeActiveNow && c->freezeStateNow == PL_FREEZE_STATE_FROZEN &&
                    s->freezeCapturedF0 > 20.0f)
                       ? 1
                       : 0;
    if (freezeFrozen) {
        baseF0 = s->freezeCapturedF0;
        mf.voiced = 1;
        mf.rms = (s->midiEnvRms > 0.25f) ? s->midiEnvRms : 0.25f;
    } else {
        const float confGate = pl_inst_bget(s, PL_PARAM_CONFIDENCE_GATE);
        baseF0 = (lastRes != NULL && lastRes->f0Fast > 0.0f)
                     ? lastRes->f0Fast
                     : ((lastRes != NULL) ? lastRes->f0 : 0.0f);
        mf.voiced = (lastRes != NULL && lastRes->voiced != 0 && lastRes->confidence >= confGate &&
                     baseF0 > 0.0f)
                        ? 1
                        : 0;
        mf.rms = s->midiEnvRms;
    }
    /* A frozen loop holds the chord steady; its detector onsets must not
     * retrigger MPE notes. */
    mf.onset = (freezeFrozen ? 0 : c->detOnset);

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        humFormant[v] = 0.0f;
        humGain[v] = 1.0f;
    }
    if (s->polySwap != NULL)
        pl_poly_swap_get_humanize_telemetry(s->polySwap, NULL, NULL, humFormant, humGain);

    hasDiscreteTarget =
        (c->harmonyScaleMode || c->harmonyChordMode || c->polyMode || c->monoPolyMode) ? 1 : 0;
    {
        /* Do not emit placeholder key=69 harmony slots during the initial
         * ~24 ms cold-start debounce before pl_harmony resolves real chord
         * notes (audio voices stay untouched and bit-identical). */
        const int harmonyReady =
            (!(c->harmonyChordMode || c->harmonyScaleMode) || s->harmonyState.initialized) ? 1 : 0;
        for (v = 0; v < PL_MAX_VOICES && v < PL_MPE_MAX_VOICES; ++v) {
            PL_MpeVoiceSnap* snap = &mf.voice[v];
            int st = PL_VOICE_IDLE;
            float fac = 0.0f;
            if (s->polySwap != NULL) {
                st = pl_poly_swap_voice_state(s->polySwap, v);
                fac = pl_poly_swap_voice_factor(s->polySwap, v);
                if (st == PL_VOICE_ACTIVE && !(fac > 0.0f))
                    fac = pl_poly_swap_voice_smoothed_factor(s->polySwap, v);
            }
            snap->active = (harmonyReady && st == PL_VOICE_ACTIVE) ? 1 : 0;
            snap->targetNote =
                hasDiscreteTarget
                    ? ((s->polySwap != NULL) ? pl_poly_swap_voice_note(s->polySwap, v) : -1)
                    : -1;
            snap->formantPct = humFormant[v];
            snap->gainScale = (isfinite(humGain[v]) && humGain[v] > 0.0f) ? humGain[v] : 1.0f;
            if (isFixedRootMidi) {
                snap->continuousMidi =
                    (fac > 0.0f && isfinite(fac))
                        ? ((float)fixedRefNote + 12.0f * log2f(fac * (a4 / 440.0f)))
                        : (float)snap->targetNote;
            } else if (baseF0 > 0.0f && fac > 0.0f && isfinite(fac)) {
                snap->continuousMidi = 69.0f + 12.0f * log2f((baseF0 * fac) / a4);
            } else {
                snap->continuousMidi = -1.0f;
            }
        }
    }
    mf.nVoices = PL_MAX_VOICES;

    {
        PL_MidiEvent mevs[128];
        int k;
        cnt = pl_mpe_out_process(s->mpeOut, &mf, dtSec, mevs, 128);
        if (cnt >= 128)
            atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_OUT], 1ull, memory_order_relaxed);
        for (k = 0; k < cnt; ++k)
            push_delay_event(s, s->absSample, &mevs[k]);
    }
}

s->prevMidiOutMode = c->midiOutMode;

/* WP-114/WP-114b: Freeze-Telemetrie fuer die UI spiegeln (entspannte
 * Atomics; Wellenform nur bei Aufnahme oder Zustandswechsel, mit
 * monotonic waveSeq als Snapshot-Guard). */
if (s->freeze != NULL) {
    const int stNow = pl_freeze_get_state(s->freeze);
    atomic_store_explicit(&s->uiFreezeState, stNow,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeLoopSec,
                          pl_freeze_get_loop_sec(s->freeze),
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos01,
                          pl_freeze_get_play_pos01(s->freeze),
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos2,
                          pl_freeze_get_play_pos2(s->freeze),
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeNormGain,
                          pl_freeze_get_norm_gain(s->freeze),
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeXfadeEffMs,
                          pl_freeze_get_xfade_eff_ms(s->freeze),
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeCapturedF0,
                          s->freezeCapturedF0, memory_order_relaxed);

    if (stNow == PL_FREEZE_STATE_RECORDING
        || stNow != s->prevFreezeState) {
        float wmin[PL_FREEZE_WAVE_BINS];
        float wmax[PL_FREEZE_WAVE_BINS];
        uint32_t seq;
        int wi;
        (void)pl_freeze_get_waveform(s->freeze, wmin, wmax,
                                     PL_FREEZE_WAVE_BINS);
        seq = atomic_load_explicit(&s->uiWaveSeq, memory_order_relaxed);
        atomic_store_explicit(&s->uiWaveSeq, seq + 1u,
                              memory_order_release);
        PL_FENCE_RELEASE();
        for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
            atomic_store_explicit(&s->uiFreezeWaveMin[wi], wmin[wi],
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiFreezeWaveMax[wi], wmax[wi],
                                  memory_order_relaxed);
        }
        PL_FENCE_RELEASE();
        atomic_store_explicit(&s->uiWaveSeq, seq + 2u,
                              memory_order_release);
    }
    s->prevFreezeState = stNow;
} else {
    s->prevFreezeState = PL_FREEZE_STATE_LIVE;
}

/* WP-34: Bei Verlust von Non-Expression-Events (Note-On/Off/Panik/Control)
 * zusaetzlich die Poly-Stimmen und den Bend hart zuruecksetzen. Die Panik
 * oben beendet nur die MIDI-Out-Note; ohne diesen Schritt koennten im
 * Poly-Modus Stimmen klingen, deren Note-On/Off verworfen wurde.
 * WP-87b polish: reine Expression-Drops (dichte CLAP/MPE-Stroeme) loesen
 * KEINE Panik aus - die Stimmen bleiben mit den neuesten Werten stehen. */
if (c->nonExprDropped > 0) {
    inst_clear_tracked_notes(s);
}
if (c->nonExprDropped > 0 && s->polySwap != NULL) {
    pl_poly_swap_all_notes_off(s->polySwap);
    pl_bend_reset(&s->bend);
    pl_inst_clear_poly_keys(s);
    s->polySounding = 0;
    s->polySustainDown = 0;
    /* WP-49: Bei Event-Verlust ist der Notenstapel des Ein-Stimmen-Modus
     * nicht mehr vertrauenswuerdig - leeren, damit keine Geister-Note
     * weiterklingt. */
    if (c->monoPolyMode) {
        pl_inst_mono_stack_clear(s);
        s->monoPolyPlayedNote = -1;
    }
    /* FREE/REFERENCE duerfen nach einem Event-Ueberlauf nicht verstummen:
     * die Haltenote wird sofort wieder gesetzt (kein Block Aussetzer). */
    if ((c->freeMode || c->refPolyMode) && s->freeHeld)
        pl_poly_swap_hold_note(s->polySwap, s->freeHeldNote);
}

if (s->midiDelay != NULL) {
    PL_MidiEvent outEvs[256];
    int offsets[256];
    const int nDel = pl_midi_delay_pop(s->midiDelay, s->absSample, nSamples, outEvs, offsets, 256);
    int k;
    for (k = 0; k < nDel; ++k)
        add_out_event(outEvents, maxOutEvents, nOutEvents,
                      nSamples, offsets[k], &outEvs[k]);
}

s->absSample += nSamples;

/* WP-87b: Max-Voices overflow hold timer & MIDI/MPE input telemetry. */
if (c->polyMode) {
    const int maxV =
        pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MAX_VOICES) + 0.5f), 1, PL_MAX_VOICES);
    const int held = s->polyTrackedCount;
    const int excess = (held > maxV) ? (held - maxV) : 0;
    if (excess > 0) {
        s->voiceOverflowHoldSec = 1.5f;
        if (excess > s->voiceOverflowPeakExcess) s->voiceOverflowPeakExcess = excess;
    } else if (s->voiceOverflowHoldSec > 0.0f) {
        const double sr = (s->sampleRate > 0.0) ? s->sampleRate : 48000.0;
        s->voiceOverflowHoldSec -= (float)((double)nSamples / sr);
        if (s->voiceOverflowHoldSec <= 0.0f) {
            s->voiceOverflowHoldSec = 0.0f;
            s->voiceOverflowPeakExcess = 0;
        }
    }
    atomic_store_explicit(&s->uiMidiInHeldVoices, held, memory_order_relaxed);
    atomic_store_explicit(&s->uiVoiceLimitOverflow,
                          (excess > 0) ? excess : s->voiceOverflowPeakExcess, memory_order_relaxed);
} else {
    s->voiceOverflowHoldSec = 0.0f;
    s->voiceOverflowPeakExcess = 0;
    atomic_store_explicit(&s->uiMidiInHeldVoices, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiVoiceLimitOverflow, 0, memory_order_relaxed);
}
{
    const int mpeInMode = inst_mpe_in_mode(s);
    const int zoneActive =
        (mpeInMode != 0 || s->mpeLowerMembers > 0 || s->mpeUpperMembers > 0) ? 1 : 0;
    atomic_store_explicit(&s->uiMpeInZoneActive, zoneActive, memory_order_relaxed);
}

/* ---- P5/P6: UI-Anzeige ---- */
/* WP-118b: Detektor-f0 und Stimmen-Faktoren werden im selben
 * Seqlock-Schnappschuss veroeffentlicht, damit die UI nie neues uiF0 mit
 * dem uiVoiceFactor des Vorgaengerblocks kombiniert. */
c->uiSeq0 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
atomic_store_explicit(&s->uiSeq, c->uiSeq0 + 1u, memory_order_relaxed);
PL_FENCE_RELEASE();
atomic_store_explicit(&s->uiF0, s->frame.f0, memory_order_relaxed);
atomic_store_explicit(&s->uiConfidence, s->frame.confidence,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiDetectedNote, s->frame.midiNote,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiCents, s->frame.cents,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiVoiced, s->frame.voiced ? 1 : 0,
                      memory_order_relaxed);
if (c->polyMode || c->freeMode || c->refPolyMode || c->monoPolyMode
    || c->harmonyScaleMode || c->harmonyChordMode || c->fixedStackMode) {
    int v;
    /* MIDI_POLY meldet wie bisher 1.0 (der Faktor steckt in den Stimmen).
     * FREE, REFERENCE und MIDI_MONO melden den tatsaechlich geglaetteten
     * Faktor der einen wirksamen Stimme - das ist der Wert, den der
     * Hoerer als Verschiebung hoert. */
    atomic_store_explicit(&s->uiEffectiveFactor,
        (c->freeMode || c->refPolyMode || c->monoPolyMode || c->harmonyScaleMode
         || c->harmonyChordMode || c->fixedStackMode)
            ? pl_poly_swap_voice_smoothed_factor(s->polySwap, 0)
            : 1.0f,
        memory_order_relaxed);
    atomic_store_explicit(&s->uiActiveVoices,
        pl_poly_swap_active_voices(s->polySwap), memory_order_relaxed);
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        atomic_store_explicit(&s->uiVoiceNote[v],
            pl_poly_swap_voice_note(s->polySwap, v), memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceState[v],
            pl_poly_swap_voice_state(s->polySwap, v), memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceFactor[v],
            pl_poly_swap_voice_factor(s->polySwap, v), memory_order_relaxed);
    }
    /* WP-82/WP-99d: Humanize-Telemetrie je Stimme (reine Anzeige). */
    {
        float humCents[PL_HUMANIZE_MAX_VOICES];
        float humDelay[PL_HUMANIZE_MAX_VOICES];
        float humFormant[PL_HUMANIZE_MAX_VOICES];
        float humGain[PL_HUMANIZE_MAX_VOICES];
        pl_poly_swap_get_humanize_telemetry(s->polySwap, humCents, humDelay,
                                            humFormant, humGain);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            atomic_store_explicit(&s->uiVoiceHumCents[v], humCents[v],
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceHumDelayMs[v], humDelay[v],
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceHumFormantPct[v],
                                  humFormant[v], memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceHumGain[v], humGain[v],
                                  memory_order_relaxed);
        }
    }
    /* WP-DPF-UI: X-Ray-Telemetrie (nur Anzeige). */
    atomic_store_explicit(&s->uiBbHarmRms,
        pl_poly_swap_bb_harm_rms(s->polySwap), memory_order_relaxed);
    atomic_store_explicit(&s->uiBbPercRms,
        pl_poly_swap_bb_perc_rms(s->polySwap), memory_order_relaxed);
    atomic_store_explicit(&s->uiLpcBurstGain,
        pl_poly_swap_voice_burst_gain(s->polySwap, 0), memory_order_relaxed);
    atomic_store_explicit(&s->uiAgcGain,
        pl_poly_swap_agc_gain(s->polySwap), memory_order_relaxed);
    atomic_store_explicit(&s->uiTransientEnv,
        pl_poly_swap_tb_env_peak(s->polySwap), memory_order_relaxed);
    /* MIDI_MONO behaelt seine UI-Notenanziege (zuletzt gespielte Note);
     * MIDI_POLY bleibt wie bisher -1 (Anzeige kommt aus den Stimmen). */
    atomic_store_explicit(&s->uiPlayedNote,
        c->monoPolyMode ? s->monoPolyPlayedNote : -1,
        memory_order_relaxed);
} else {
    /* Pool nicht bereit (Dry-Fallback): neutraler Faktor, keine Note. */
    atomic_store_explicit(&s->uiEffectiveFactor, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiPlayedNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiBbHarmRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiBbPercRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiLpcBurstGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiAgcGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiTransientEnv, 0.0f, memory_order_relaxed);
    pl_inst_reset_ui_humanize_atomics(s);
}
/* WP-87a: MIDI-Out live telemetry (inside the same seqlock snapshot). */
{
    int midiActive = 0;
    int midiClipped = 0;
    if (c->midiOutMode == PL_MIDI_OUT_MODE_PITCH_DETECT) {
        midiActive = (s->midiOut != NULL && pl_midi_out_getActiveNote(s->midiOut) >= 0) ? 1 : 0;
    } else if (s->mpeOut != NULL) {
        midiActive = pl_mpe_out_active_voice_count(s->mpeOut);
        midiClipped = pl_mpe_out_clipped_voice_count(s->mpeOut);
    }
    atomic_store_explicit(&s->uiMidiOutActiveVoices, midiActive, memory_order_relaxed);
    atomic_store_explicit(&s->uiMidiOutClippedVoices, midiClipped, memory_order_relaxed);
}
PL_FENCE_RELEASE();
atomic_store_explicit(&s->uiSeq, c->uiSeq0 + 2u, memory_order_relaxed);

/* WP-81a: Skalen-/Rollen-Telemetrie (entspannte Atomics, reine Anzeige).
 * Ausserhalb des Scale-Modus bleiben Maske und Rollen null. */
atomic_store_explicit(&s->uiHarmonyMask, (int)c->harmonyMaskNow,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiHarmonyRoot, c->harmonyRootNow,
                      memory_order_relaxed);
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        atomic_store_explicit(&s->uiHarmonyRole[v],
                              (int)c->harmonyRolesNow[v],
                              memory_order_relaxed);
}
/* WP-81b: Akkord-Telemetrie (nur MIDI-Chord-Modus, sonst -1/0). */
atomic_store_explicit(&s->uiChordRootPc, c->chordRootNow,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiChordBassPc, c->chordBassNow,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiChordQuality, c->chordQualityNow,
                      memory_order_relaxed);
atomic_store_explicit(&s->uiChordHeld, c->chordHeldNow,
                      memory_order_relaxed);


}

static int instance_process_chunk(PL_Instance* s, const float* const* in, float* const* out,
                                  int nIn, int nOut, int nSamples, const PL_MidiInEvent* inEvents,
                                  int nInEvents, int inNonExprDropped, PL_MidiOutEvent* outEvents,
                                  int maxOutEvents, int* nOutEvents)
{
    PL_ChunkCtx ctx;

    if (nOutEvents != NULL)
        *nOutEvents = 0;
    if (s == NULL || out == NULL || in == NULL)
        return 0;
    if (inEvents == NULL)
        nInEvents = 0;

    memset(&ctx, 0, sizeof(ctx));
    ctx.nonExprDropped = inNonExprDropped;
    ctx.freezeStateNow   = PL_FREEZE_STATE_LIVE;
    ctx.freezeFollowComp = 1.0f;
    ctx.chordRootNow     = -1;
    ctx.chordBassNow     = -1;
    ctx.chordQualityNow  = PL_CHORD_NONE;

    ctx.srcBlock = (int)(pl_inst_bget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
    ctx.midiOutMode = pl_inst_clamp((int)(pl_inst_bget(s, PL_PARAM_MIDI_OUT_MODE) + 0.5f), 0, 2);
    pl_router_plan_for_source(ctx.srcBlock, &s->blockPlan);

    s->frame.blockIndex = ++s->blockCounter;
    s->frame.produced = 0;
    s->frame.reference = (int)(pl_inst_bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f);
    s->frame.a4 = pl_inst_bget(s, PL_PARAM_A4);
    s->frame.fixedReferenceNote =
        (int)(pl_inst_bget(s, PL_PARAM_FIXED_REFERENCE_NOTE) + 0.5f);

    chunk_prepare_inputs_and_freeze(s, &ctx, in, nIn, nSamples,
                                    inEvents, nInEvents);
    chunk_run_analysis(s, &ctx, in, nIn, nSamples,
                       outEvents, maxOutEvents, nOutEvents);
    chunk_dispatch_midi_and_modes(s, &ctx, in, out, nIn, nOut, nSamples);
    chunk_render_and_publish(s, &ctx, nSamples,
                             outEvents, maxOutEvents, nOutEvents);
    return 0;
}

/* Audio-Thread: uebernimmt einen parallel erfolgten resync/state_load aus den
 * atomaren param[]-Spiegeln, falls seit dem letzten begin_block() ein
 * Resync-Zaehler gestiegen ist. Kein Lock, keine Allokation. */
static void sync_block_from_resync(PL_Instance* s)
{
    uint32_t seq = atomic_load_explicit(&s->resyncSeq, memory_order_acquire);
    int i;
    if (seq == s->seenResyncSeq)
        return;
    for (i = 0; i < PL_PARAM_COUNT; ++i)
        s->block.value[i] = atomic_load_explicit(&s->param[i],
                                                 memory_order_relaxed);
    s->seenResyncSeq = seq;
}

/* Oeffentlicher Audio-Einstieg. Regulaere Host-Bloecke (nSamples <=
 * maxBlock/Scratch-Limit) laufen ohne Zusatzaufwand durch den bisherigen
 * Pfad (bit-identisch). Groessere Bloeke eines direkten C-Aufrufers werden
 * in sichere Teilstuecke zerlegt, damit kein Scratch-Puffer ueberlesen oder
 * ueberschrieben wird. Keine Allokation, nur feste Stack-Arrays. */
PL_RT_NONBLOCKING int pl_instance_process(PL_Instance* s, const float* const* in, float* const* out,
                                          int nIn, int nOut, int nSamples,
                                          const PL_MidiInEvent* inEvents, int nInEvents,
                                          PL_MidiOutEvent* outEvents, int maxOutEvents,
                                          int* nOutEvents)
{
    int chunkCap;
    int pos;
    int nOutTotal = 0;

    if (nOutEvents != NULL)
        *nOutEvents = 0;

    if (s == NULL || nSamples <= 0 || in == NULL || out == NULL)
        return instance_process_chunk(s, in, out, nIn, nOut, nSamples, inEvents, nInEvents, 0,
                                      outEvents, maxOutEvents, nOutEvents);
    if (inEvents == NULL)
        nInEvents = 0;

    sync_block_from_resync(s);

    /* Kleinstes internes Pufferlimit: maxBlock und alle Scratch-Puffer. */
    chunkCap = s->maxBlock;
    if (chunkCap > 0) {
        if (s->monoScratchCap > 0 && s->monoScratchCap < chunkCap)
            chunkCap = s->monoScratchCap;
        if (s->freezeScratchCap > 0 && s->freezeScratchCap < chunkCap)
            chunkCap = s->freezeScratchCap;
        if (s->liveDryScratchCap > 0 && s->liveDryScratchCap < chunkCap)
            chunkCap = s->liveDryScratchCap;
    }
    if (chunkCap <= 0 || nSamples <= chunkCap)
        return instance_process_chunk(s, in, out, nIn, nOut, nSamples, inEvents, nInEvents, 0,
                                      outEvents, maxOutEvents, nOutEvents);

    pos = 0;
    while (pos < nSamples) {
        const int chunk = (nSamples - pos < chunkCap)
                        ? (nSamples - pos) : chunkCap;
        const float* inChunk[PL_INSTANCE_MAX_CHANNELS];
        float* outChunk[PL_INSTANCE_MAX_CHANNELS];
        PL_MidiInEvent chunkIn[PL_INSTANCE_MAX_IN_EVENTS];
        PL_MidiOutEvent chunkOut[PL_INSTANCE_MAX_OUT_EVENTS];
        int nChunkIn = 0;
        int nChunkOut = 0;
        int chunkNonExprDropped = 0;
        int maxChunkOut;
        int chIn, chOut, ch, k;

        chIn = (nIn > PL_INSTANCE_MAX_CHANNELS)
             ? PL_INSTANCE_MAX_CHANNELS : ((nIn > 0) ? nIn : 0);
        chOut = (nOut > PL_INSTANCE_MAX_CHANNELS)
              ? PL_INSTANCE_MAX_CHANNELS : ((nOut > 0) ? nOut : 0);
        for (ch = 0; ch < PL_INSTANCE_MAX_CHANNELS; ++ch) {
            inChunk[ch] = NULL;
            outChunk[ch] = NULL;
        }
        for (ch = 0; ch < chIn; ++ch) {
            if (in[ch] != NULL)
                inChunk[ch] = in[ch] + pos;
        }
        for (ch = 0; ch < chOut; ++ch) {
            if (out[ch] != NULL)
                outChunk[ch] = out[ch] + pos;
        }

        {
            int nMatch = 0;
            for (k = 0; k < nInEvents; ++k) {
                int so = inEvents[k].sampleOffset;
                if (so < 0) so = 0;
                if (so >= nSamples) so = nSamples - 1;
                if (so >= pos && so < pos + chunk) ++nMatch;
            }
            if (nMatch <= PL_INSTANCE_MAX_IN_EVENTS) {
                for (k = 0; k < nInEvents && nChunkIn < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
                    int so = inEvents[k].sampleOffset;
                    if (so < 0) so = 0;
                    if (so >= nSamples) so = nSamples - 1;
                    if (so >= pos && so < pos + chunk) {
                        int rel = so - pos;
                        if (rel < 0) rel = 0;
                        if (rel >= chunk) rel = chunk - 1;
                        chunkIn[nChunkIn] = inEvents[k];
                        chunkIn[nChunkIn].sampleOffset = rel;
                        ++nChunkIn;
                    }
                }
            } else {
                /* WP-87b polish: same selection as the core overflow path -
                 * all non-expression events first, then the latest expression
                 * events, stable ascending sampleOffset sort, drop accounting. */
                int nExpr = 0;
                int exprSeen = 0;
                int rem, skipExpr;
                for (k = 0; k < nInEvents; ++k) {
                    int so = inEvents[k].sampleOffset;
                    if (so < 0) so = 0;
                    if (so >= nSamples) so = nSamples - 1;
                    if (so < pos || so >= pos + chunk) continue;
                    if (inst_midi_in_is_expression(inEvents[k].type)) continue;
                    if (nChunkIn < PL_INSTANCE_MAX_IN_EVENTS) {
                        int rel = so - pos;
                        if (rel < 0) rel = 0;
                        if (rel >= chunk) rel = chunk - 1;
                        chunkIn[nChunkIn] = inEvents[k];
                        chunkIn[nChunkIn].sampleOffset = rel;
                        ++nChunkIn;
                    } else {
                        ++chunkNonExprDropped;
                    }
                }
                for (k = 0; k < nInEvents; ++k) {
                    int so = inEvents[k].sampleOffset;
                    if (so < 0) so = 0;
                    if (so >= nSamples) so = nSamples - 1;
                    if (so < pos || so >= pos + chunk) continue;
                    if (inst_midi_in_is_expression(inEvents[k].type)) ++nExpr;
                }
                rem = PL_INSTANCE_MAX_IN_EVENTS - nChunkIn;
                skipExpr = (nExpr > rem) ? (nExpr - rem) : 0;
                for (k = 0; k < nInEvents && nChunkIn < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
                    int so = inEvents[k].sampleOffset;
                    if (so < 0) so = 0;
                    if (so >= nSamples) so = nSamples - 1;
                    if (so < pos || so >= pos + chunk) continue;
                    if (!inst_midi_in_is_expression(inEvents[k].type)) continue;
                    if (exprSeen < skipExpr) {
                        ++exprSeen;
                        continue;
                    }
                    {
                        int rel = so - pos;
                        if (rel < 0) rel = 0;
                        if (rel >= chunk) rel = chunk - 1;
                        chunkIn[nChunkIn] = inEvents[k];
                        chunkIn[nChunkIn].sampleOffset = rel;
                        ++nChunkIn;
                    }
                }
                for (k = 1; k < nChunkIn; ++k) {
                    const PL_MidiInEvent key = chunkIn[k];
                    int j = k - 1;
                    while (j >= 0 && chunkIn[j].sampleOffset > key.sampleOffset) {
                        chunkIn[j + 1] = chunkIn[j];
                        --j;
                    }
                    chunkIn[j + 1] = key;
                }
                {
                    const int dropped = nMatch - nChunkIn;
                    if (dropped > 0)
                        atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_IN],
                                                  (unsigned long long)dropped,
                                                  memory_order_relaxed);
                }
            }
        }

        maxChunkOut = (outEvents != NULL) ? (maxOutEvents - nOutTotal) : 0;
        if (maxChunkOut < 0)
            maxChunkOut = 0;
        if (maxChunkOut > PL_INSTANCE_MAX_OUT_EVENTS)
            maxChunkOut = PL_INSTANCE_MAX_OUT_EVENTS;

        instance_process_chunk(s, (const float* const*)inChunk, outChunk, nIn, nOut, chunk,
                               (nChunkIn > 0) ? chunkIn : NULL, nChunkIn, chunkNonExprDropped,
                               (outEvents != NULL) ? chunkOut : NULL, maxChunkOut, &nChunkOut);

        for (k = 0; k < nChunkOut && nOutTotal < maxOutEvents; ++k) {
            chunkOut[k].sampleOffset += pos;
            outEvents[nOutTotal++] = chunkOut[k];
        }

        pos += chunk;
    }

    if (nOutEvents != NULL)
        *nOutEvents = nOutTotal;
    return 0;
}

/* ------------------------------------------------------------------ */
/*                        Service und Auslese                          */
/* ------------------------------------------------------------------ */

