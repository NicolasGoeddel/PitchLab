/*
 * PitchLab - Multi-Voice MIDI-Out & MPE-Out (WP-87a), implementation.
 *
 * Pure C11. All note/expression state lives in the handle; the audio path
 * never allocates, frees, locks or logs.
 *
 * Zero stuck notes invariant: every emitted Note-On is owned by exactly one
 * slot (MPE channels 2..16) or counted in noteRef[128] (Voices MIDI), and is
 * matched by one Note-Off on release, mode change, deactivate, disable or
 * panic.
 */

#include "pl_mpe_out.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
#include <stdatomic.h>
#define PL_ATOMIC_INT _Atomic int
#define PL_ATOMIC_FLOAT _Atomic float
#define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
#define PL_ATOMIC_LOAD_RLX(p) atomic_load_explicit((p), memory_order_relaxed)
#else
#define PL_ATOMIC_INT int
#define PL_ATOMIC_FLOAT float
#define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
#define PL_ATOMIC_LOAD_RLX(p) (*(p))
#endif

/* --- Constants (see plans/PLAN_WP87A_MPE_OUT.md § 3.2) -------------------- */
#define PL_MPE_BEND_CENTER (8192)
#define PL_MPE_BEND_MAX (16383)
#define PL_MPE_BEND_DEADBAND (2)
#define PL_MPE_EXPR_MIN_INTERVAL_SEC (0.005f)
#define PL_MPE_HANGOVER_SEC (0.150f)
#define PL_MPE_CONFIRM_SEC (0.015f)
#define PL_MPE_HYST_CENTS (40.0f)
#define PL_MPE_VEL_HYST_DB (3.0f)
#define PL_MPE_ONSET_REFRACTORY_SEC (0.025f)

#define PL_MPE_BEND_RANGE_MIN (1)
#define PL_MPE_BEND_RANGE_MAX (96)
#define PL_MPE_BEND_RANGE_DEF (48)
#define PL_MPE_VEL_FLOOR_DB_DEF (-48.0f)
#define PL_MPE_VEL_CEIL_DB_DEF (-6.0f)
#define PL_MPE_VEL_FLOOR_MIN (-90.0f)
#define PL_MPE_VEL_FLOOR_MAX (-12.0f)
#define PL_MPE_VEL_CEIL_MIN (-30.0f)
#define PL_MPE_VEL_CEIL_MAX (0.0f)

typedef struct {
    int activeNote; /* -1 = none */
    int lastBend14;
    int lastCc74;
    int lastPressure;
    float exprTimerSec;
    float noteAgeSec;
    int candNote;
    float candTimerSec;
} PL_MpeSlot;

struct PL_MpeOut {
    PL_ATOMIC_INT bendRange;
    PL_ATOMIC_FLOAT velocityFloorDb;
    PL_ATOMIC_FLOAT velocityCeilingDb;
    PL_ATOMIC_INT activeVoices;
    PL_ATOMIC_INT clippedVoices;
    PL_ATOMIC_INT polyExpr16;

    int currentMode; /* 0 = none, 1 = Voices MIDI, 2 = Voices MPE */
    int prevExpr16;
    int mpeZoneActive;
    int sentBendRange;
    int voiceCh[PL_MPE_MAX_VOICES]; /* 0 = unassigned, 2..16 = member channel */
    int chOwner[17]; /* -1 = free, 0..15 = owning slot */
    PL_MpeSlot slot[PL_MPE_MAX_VOICES];
    uint8_t noteRef[128]; /* Voices MIDI reference counts */
    int levelGateOpen;
    float hangoverSec;
};

/* --- Slot / runtime helpers ----------------------------------------------- */

static void slot_reset(PL_MpeSlot* s)
{
    s->activeNote = -1;
    s->lastBend14 = PL_MPE_BEND_CENTER;
    s->lastCc74 = 64;
    s->lastPressure = -1;
    s->exprTimerSec = 0.0f;
    s->noteAgeSec = 0.0f;
    s->candNote = -1;
    s->candTimerSec = 0.0f;
}

static void runtime_reset(PL_MpeOut* m)
{
    int i;

    m->currentMode = 0;
    m->prevExpr16 = (PL_ATOMIC_LOAD_RLX(&m->polyExpr16) != 0) ? 1 : 0;
    m->mpeZoneActive = 0;
    m->sentBendRange = 0;
    for (i = 0; i < PL_MPE_MAX_VOICES; ++i)
        m->voiceCh[i] = 0;
    for (i = 0; i < 17; ++i)
        m->chOwner[i] = -1;
    for (i = 0; i < PL_MPE_MAX_VOICES; ++i)
        slot_reset(&m->slot[i]);
    memset(m->noteRef, 0, sizeof(m->noteRef));
    m->levelGateOpen = 0;
    /* Cold start: never treat the initial silence as an active hangover
     * window (prevents a 150 ms phantom chord burst on mode entry). */
    m->hangoverSec = PL_MPE_HANGOVER_SEC;
    PL_ATOMIC_STORE_RLX(&m->activeVoices, 0);
    PL_ATOMIC_STORE_RLX(&m->clippedVoices, 0);
}

PL_MpeOut* pl_mpe_out_create(void)
{
    PL_MpeOut* m = (PL_MpeOut*)calloc(1, sizeof(PL_MpeOut));
    if (m == NULL) return NULL;

    PL_ATOMIC_STORE_RLX(&m->bendRange, PL_MPE_BEND_RANGE_DEF);
    PL_ATOMIC_STORE_RLX(&m->velocityFloorDb, PL_MPE_VEL_FLOOR_DB_DEF);
    PL_ATOMIC_STORE_RLX(&m->velocityCeilingDb, PL_MPE_VEL_CEIL_DB_DEF);
    PL_ATOMIC_STORE_RLX(&m->polyExpr16, 0);
    runtime_reset(m);
    return m;
}

void pl_mpe_out_destroy(PL_MpeOut** mpe)
{
    if (mpe == NULL || *mpe == NULL) return;
    free(*mpe);
    *mpe = NULL;
}

void pl_mpe_out_reset(PL_MpeOut* mpe)
{
    if (mpe == NULL) return;
    runtime_reset(mpe);
}

/* --- Parameter mirrors ---------------------------------------------------- */

void pl_mpe_out_set_bend_range(PL_MpeOut* mpe, int semitones)
{
    if (mpe == NULL) return;
    if (semitones < PL_MPE_BEND_RANGE_MIN) semitones = PL_MPE_BEND_RANGE_MIN;
    if (semitones > PL_MPE_BEND_RANGE_MAX) semitones = PL_MPE_BEND_RANGE_MAX;
    PL_ATOMIC_STORE_RLX(&mpe->bendRange, semitones);
}

void pl_mpe_out_set_velocity_floor_db(PL_MpeOut* mpe, float db)
{
    if (mpe == NULL) return;
    if (!isfinite(db)) db = PL_MPE_VEL_FLOOR_DB_DEF;
    if (db < PL_MPE_VEL_FLOOR_MIN) db = PL_MPE_VEL_FLOOR_MIN;
    if (db > PL_MPE_VEL_FLOOR_MAX) db = PL_MPE_VEL_FLOOR_MAX;
    PL_ATOMIC_STORE_RLX(&mpe->velocityFloorDb, db);
}

void pl_mpe_out_set_velocity_ceiling_db(PL_MpeOut* mpe, float db)
{
    if (mpe == NULL) return;
    if (!isfinite(db)) db = PL_MPE_VEL_CEIL_DB_DEF;
    if (db < PL_MPE_VEL_CEIL_MIN) db = PL_MPE_VEL_CEIL_MIN;
    if (db > PL_MPE_VEL_CEIL_MAX) db = PL_MPE_VEL_CEIL_MAX;
    PL_ATOMIC_STORE_RLX(&mpe->velocityCeilingDb, db);
}

void pl_mpe_out_set_poly_expr_16(PL_MpeOut* mpe, int enable)
{
    if (mpe == NULL) return;
    PL_ATOMIC_STORE_RLX(&mpe->polyExpr16, enable ? 1 : 0);
}

int pl_mpe_out_get_poly_expr_16(const PL_MpeOut* mpe)
{
    if (mpe == NULL) return 0;
    return (PL_ATOMIC_LOAD_RLX(&mpe->polyExpr16) != 0) ? 1 : 0;
}

int pl_mpe_out_active_voice_count(const PL_MpeOut* mpe)
{
    return (mpe == NULL) ? 0 : PL_ATOMIC_LOAD_RLX(&mpe->activeVoices);
}

int pl_mpe_out_clipped_voice_count(const PL_MpeOut* mpe)
{
    return (mpe == NULL) ? 0 : PL_ATOMIC_LOAD_RLX(&mpe->clippedVoices);
}

/* --- Calculation helpers -------------------------------------------------- */

static void mpe_vel_bounds(const PL_MpeOut* m, float* floorDb, float* ceilDb)
{
    float f = PL_ATOMIC_LOAD_RLX(&m->velocityFloorDb);
    float c = PL_ATOMIC_LOAD_RLX(&m->velocityCeilingDb);
    if (c <= f) c = f + 0.1f;
    *floorDb = f;
    *ceilDb = c;
}

static float mpe_rms_to_db(float rms)
{
    if (!(rms > 0.0f)) return -200.0f;
    return 20.0f * (float)log10((double)rms);
}

/* Same dB-linear curve as pl_midi_out_velocity_from_rms(); 0 = below floor. */
static int mpe_velocity_from_rms(const PL_MpeOut* m, float rms)
{
    float floorDb, ceilDb, db, t;
    int v;

    mpe_vel_bounds(m, &floorDb, &ceilDb);
    db = mpe_rms_to_db(rms);
    if (db < floorDb) return 0;
    if (db >= ceilDb) return 127;
    t = (db - floorDb) / (ceilDb - floorDb);
    v = 1 + (int)floorf(t * 126.0f + 0.5f);
    if (v < 1) v = 1;
    if (v > 127) v = 127;
    return v;
}

static int mpe_compute_vel(const PL_MpeOut* m, float gainScale, float rms, int audioGated)
{
    int base = mpe_velocity_from_rms(m, rms);
    float gs = gainScale;
    int v;

    if (base <= 0) base = (audioGated == 0) ? 100 : 1;
    if (!isfinite(gs) || gs <= 0.0f) gs = 1.0f;
    if (gs < 0.25f) gs = 0.25f;
    if (gs > 2.0f) gs = 2.0f;
    v = (int)floorf((float)base * gs + 0.5f);
    if (v < 1) v = 1;
    if (v > 127) v = 127;
    return v;
}

/* Continuous loudness envelope: same dB-linear curve, 0..127, 0 below floor
 * for audio-gated material; Fixed Root (audioGated == 0) falls back to 100. */
static int mpe_compute_pressure(const PL_MpeOut* m, float gainScale, float rms, int audioGated)
{
    int base = mpe_velocity_from_rms(m, rms);
    float gs = gainScale;
    int v;

    if (base <= 0) {
        if (audioGated != 0) return 0;
        base = 100;
    }
    if (!isfinite(gs) || gs <= 0.0f) gs = 1.0f;
    if (gs < 0.25f) gs = 0.25f;
    if (gs > 2.0f) gs = 2.0f;
    v = (int)floorf((float)base * gs + 0.5f);
    if (v < 0) v = 0;
    if (v > 127) v = 127;
    return v;
}

static int mpe_round_note(float continuousMidi)
{
    int q = (int)floorf(continuousMidi + 0.5f);
    if (q < 0) q = 0;
    if (q > 127) q = 127;
    return q;
}

static int snap_continuous(const PL_MpeVoiceSnap* s, int targetNote, float* out)
{
    if (isfinite(s->continuousMidi) && s->continuousMidi >= -0.5f && s->continuousMidi <= 127.5f) {
        *out = s->continuousMidi;
        return 1;
    }
    if (targetNote >= 0 && targetNote <= 127) {
        *out = (float)targetNote;
        return 1;
    }
    return 0;
}

static int mpe_compute_bend14(float continuousMidi, int baseNote, int bendRange)
{
    double cents, b;
    int bend14;

    if (!isfinite(continuousMidi) || continuousMidi < -0.5f || continuousMidi > 127.5f)
        return PL_MPE_BEND_CENTER;
    if (bendRange < PL_MPE_BEND_RANGE_MIN) bendRange = PL_MPE_BEND_RANGE_MIN;
    if (bendRange > PL_MPE_BEND_RANGE_MAX) bendRange = PL_MPE_BEND_RANGE_MAX;

    cents = 100.0 * ((double)continuousMidi - (double)baseNote);
    b = (double)PL_MPE_BEND_CENTER +
        (cents / (100.0 * (double)bendRange)) * (double)PL_MPE_BEND_CENTER;
    if (!isfinite(b)) return PL_MPE_BEND_CENTER;
    bend14 = (int)floor(b + 0.5);
    if (bend14 < 0) bend14 = 0;
    if (bend14 > PL_MPE_BEND_MAX) bend14 = PL_MPE_BEND_MAX;
    return bend14;
}

static int mpe_clamp_cc74(float formantPct)
{
    float p = formantPct;
    int v;

    if (!isfinite(p)) p = 0.0f;
    if (p < -50.0f) p = -50.0f;
    if (p > 50.0f) p = 50.0f;
    v = (int)floorf(64.0f + (p / 50.0f) * 63.0f + 0.5f);
    if (v < 0) v = 0;
    if (v > 127) v = 127;
    return v;
}

/* --- Event emission helpers ----------------------------------------------- */

static int emit_event(PL_MidiEvent* out, int* n, int maxOut, int type, int ch, int note, int vel,
                      int bend14)
{
    if (out == NULL || n == NULL || *n >= maxOut) return 0;
    out[*n].type = type;
    out[*n].channel = ch;
    out[*n].note = note;
    out[*n].velocity = vel;
    out[*n].bend14 = bend14;
    (*n)++;
    return 1;
}

static int emit_note_on(PL_MidiEvent* out, int* n, int maxOut, int ch, int note, int vel)
{
    if (vel < 1) vel = 1;
    if (vel > 127) vel = 127;
    return emit_event(out, n, maxOut, PL_MIDI_NOTE_ON, ch, note, vel, 0);
}

static int emit_note_off(PL_MidiEvent* out, int* n, int maxOut, int ch, int note)
{
    return emit_event(out, n, maxOut, PL_MIDI_NOTE_OFF, ch, note, 0, 0);
}

static int emit_bend(PL_MidiEvent* out, int* n, int maxOut, int ch, int bend14)
{
    return emit_event(out, n, maxOut, PL_MIDI_PITCH_BEND, ch, 0, 0, bend14);
}

static int emit_cc(PL_MidiEvent* out, int* n, int maxOut, int ch, int cc, int val)
{
    return emit_event(out, n, maxOut, PL_MIDI_CC, ch, cc, val, 0);
}

static int emit_channel_pressure(PL_MidiEvent* out, int* n, int maxOut, int ch, int pressure)
{
    if (pressure < 0) pressure = 0;
    if (pressure > 127) pressure = 127;
    return emit_event(out, n, maxOut, PL_MIDI_CHANNEL_PRESSURE, ch, 0, pressure, 0);
}

/* MCM (RPN 6, Ch 1): 5 events. Returns 1 when written. */
static int emit_mcm_enable(PL_MidiEvent* out, int* n, int maxOut)
{
    if (out == NULL || n == NULL || *n + 5 > maxOut) return 0;
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 101, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 100, 6);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 6, 15);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 101, 127);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 100, 127);
    return 1;
}

/* Member pitch-bend sensitivity (RPN 0, Ch 2): 6 events. */
static int emit_rpn0_bend_range(PL_MidiEvent* out, int* n, int maxOut, int bendRange)
{
    if (out == NULL || n == NULL || *n + 6 > maxOut) return 0;
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 101, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 100, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 6, bendRange & 0x7F);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 38, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 101, 127);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_FIRST_CH, 100, 127);
    return 1;
}

/* MCM disable (RPN 6, CC6 = 0, Ch 1): 5 events. */
static int emit_mcm_disable(PL_MidiEvent* out, int* n, int maxOut)
{
    if (out == NULL || n == NULL || *n + 5 > maxOut) return 0;
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 101, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 100, 6);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 6, 0);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 101, 127);
    emit_cc(out, n, maxOut, PL_MPE_LOWER_MASTER_CH, 100, 127);
    return 1;
}

/* --- Snapshot helpers ----------------------------------------------------- */

static void get_snap(const PL_MpeFrame* f, int v, PL_MpeVoiceSnap* out)
{
    if (v >= 0 && v < f->nVoices && v < PL_MPE_MAX_VOICES) {
        *out = f->voice[v];
    } else {
        out->active = 0;
        out->targetNote = -1;
        out->continuousMidi = -1.0f;
        out->formantPct = 0.0f;
        out->gainScale = 1.0f;
    }
}

static int snap_has_pitch(const PL_MpeVoiceSnap* s)
{
    if (s->targetNote >= 0 && s->targetNote <= 127) return 1;
    if (isfinite(s->continuousMidi) && s->continuousMidi >= 0.0f && s->continuousMidi <= 127.0f)
        return 1;
    return 0;
}

static int snap_wants_sound(const PL_MpeVoiceSnap* s, int audioOpen)
{
    return (s->active != 0 && audioOpen && snap_has_pitch(s)) ? 1 : 0;
}

/* Resolve the sounding note for one slot. Returns 0..127 or -1 when a
 * pitch-derived note still needs confirmation. Updates per-slot candidate. */
static int resolve_desired_note(PL_MpeSlot* slot, const PL_MpeVoiceSnap* s, float dtSec)
{
    int q;
    float cents;

    if (s->targetNote >= 0 && s->targetNote <= 127) {
        slot->candNote = -1;
        slot->candTimerSec = 0.0f;
        return s->targetNote;
    }
    if (!(isfinite(s->continuousMidi) && s->continuousMidi >= 0.0f && s->continuousMidi <= 127.0f))
        return (slot->activeNote >= 0) ? slot->activeNote : -1;

    q = (int)floorf(s->continuousMidi + 0.5f);
    if (q < 0) q = 0;
    if (q > 127) q = 127;
    if (slot->candNote != q) {
        slot->candNote = q;
        slot->candTimerSec = 0.0f;
    }
    slot->candTimerSec += dtSec;

    if (slot->activeNote < 0) {
        if (slot->candTimerSec >= PL_MPE_CONFIRM_SEC) return q;
        return -1;
    }
    if (slot->activeNote != q) {
        cents = 100.0f * (s->continuousMidi - (float)q);
        if (slot->candTimerSec >= PL_MPE_CONFIRM_SEC && fabsf(cents) < PL_MPE_HYST_CENTS) return q;
        return slot->activeNote;
    }
    return slot->activeNote;
}

/* --- Teardown helpers ----------------------------------------------------- */

/* Release every active MPE member note + center bend, optionally MCM disable.
 * Leaves the MPE state reset. */
static void teardown_mpe_zone(PL_MpeOut* m, PL_MidiEvent* out, int* n, int maxOut,
                              int sendMcmDisable)
{
    int v;

    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        const int ch = m->voiceCh[v];
        if (m->slot[v].activeNote >= 0 && ch >= 1 && ch <= PL_MPE_LOWER_LAST_CH) {
            if (!emit_note_off(out, n, maxOut, ch, m->slot[v].activeNote))
                continue; /* keep ownership; retried when budget allows */
            if (m->slot[v].lastBend14 != PL_MPE_BEND_CENTER)
                (void)emit_bend(out, n, maxOut, ch, PL_MPE_BEND_CENTER);
            if (ch >= 0 && ch <= 16) m->chOwner[ch] = -1;
            m->voiceCh[v] = 0;
            slot_reset(&m->slot[v]);
        } else if (m->slot[v].activeNote < 0) {
            m->voiceCh[v] = 0;
            slot_reset(&m->slot[v]);
        }
    }
    if (sendMcmDisable && m->mpeZoneActive) (void)emit_mcm_disable(out, n, maxOut);
    m->mpeZoneActive = 0;
    m->sentBendRange = 0;
}

/* Release every open Voices-MIDI note on Channel 1 and clear slots. */
static void teardown_midi_notes(PL_MpeOut* m, PL_MidiEvent* out, int* n, int maxOut)
{
    int note;
    int v;

    for (note = 0; note < 128; ++note) {
        if (m->noteRef[note] == 0) continue;
        if (!emit_note_off(out, n, maxOut, 1, note)) continue;
        m->noteRef[note] = 0;
    }
    memset(m->noteRef, 0, sizeof(m->noteRef));
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v)
        slot_reset(&m->slot[v]);
}

/* Deactivation used for switching back to Pitch Detect / disabling MIDI Out. */
static int emit_deactivate(PL_MpeOut* m, PL_MidiEvent* out, int maxOut)
{
    int n = 0;
    int v;

    /* MPE member notes + bend center + MCM disable. */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        const int ch = m->voiceCh[v];
        if (m->slot[v].activeNote >= 0 && ch >= 1 && ch <= PL_MPE_LOWER_LAST_CH) {
            if (emit_note_off(out, &n, maxOut, ch, m->slot[v].activeNote)) {
                if (m->slot[v].lastBend14 != PL_MPE_BEND_CENTER)
                    (void)emit_bend(out, &n, maxOut, ch, PL_MPE_BEND_CENTER);
            }
        }
    }
    if (m->mpeZoneActive) (void)emit_mcm_disable(out, &n, maxOut);
    /* Voices-MIDI open notes on Channel 1. */
    {
        int note;
        for (note = 0; note < 128; ++note) {
            if (m->noteRef[note] == 0) continue;
            (void)emit_note_off(out, &n, maxOut, 1, note);
        }
    }
    runtime_reset(m);
    return n;
}

/* --- Mode A: MPE Lower Zone ----------------------------------------------- */

static int mpe_allocate_channel(PL_MpeOut* m, int v, int firstCh, int lastCh)
{
    int pref = (v < PL_MPE_MAX_VOICES) ? (firstCh + v) : 0;
    int c;

    if (pref >= firstCh && pref <= lastCh && m->chOwner[pref] < 0) {
        m->voiceCh[v] = pref;
        m->chOwner[pref] = v;
        return pref;
    }
    for (c = firstCh; c <= lastCh; ++c) {
        if (m->chOwner[c] < 0) {
            m->voiceCh[v] = c;
            m->chOwner[c] = v;
            return c;
        }
    }
    return 0;
}

static int process_mpe_mode(PL_MpeOut* m, const PL_MpeFrame* frame, float dtSec, int gateActive,
                            int holdOpen, PL_MidiEvent* out, int maxOut)
{
    int n = 0;
    int bendRange = PL_ATOMIC_LOAD_RLX(&m->bendRange);
    const int expr16 = (PL_ATOMIC_LOAD_RLX(&m->polyExpr16) != 0) ? 1 : 0;
    const int firstCh = expr16 ? 1 : PL_MPE_LOWER_FIRST_CH;
    const int lastCh = PL_MPE_LOWER_LAST_CH;
    int clippedNow = 0;
    int activeNow = 0;
    int v;

    /* 1. Zone & RPN handshake. Native poly-expression hosts (e.g. CLAP)
     * translate channels 1..16 into note_id expressions and need no MPE
     * Lower-Zone MCM/RPN CCs. */
    if (expr16) {
        m->mpeZoneActive = 0;
        m->sentBendRange = bendRange;
    } else if (!m->mpeZoneActive) {
        if (n + 11 > maxOut) return n; /* wait for a block with enough event budget */
        emit_mcm_enable(out, &n, maxOut);
        emit_rpn0_bend_range(out, &n, maxOut, bendRange);
        m->mpeZoneActive = 1;
        m->sentBendRange = bendRange;
    } else if (m->sentBendRange != bendRange) {
        if (emit_rpn0_bend_range(out, &n, maxOut, bendRange)) m->sentBendRange = bendRange;
    }

    /* Age every sounding note once per block (25 ms onset refractory guard). */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v)
        if (m->slot[v].activeNote >= 0) m->slot[v].noteAgeSec += dtSec;

    /* 2. Step 1: release pass FIRST (frees channels in the same block).
     * Already-sounding notes are held across brief unvoiced dips (holdOpen). */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        PL_MpeVoiceSnap snap;
        int ch;
        int sendBend;

        if (m->slot[v].activeNote < 0) continue;
        get_snap(frame, v, &snap);
        if (snap_wants_sound(&snap, holdOpen)) continue;

        ch = m->voiceCh[v];
        if (ch < firstCh || ch > lastCh) {
            slot_reset(&m->slot[v]);
            m->voiceCh[v] = 0;
            continue;
        }
        sendBend = (m->slot[v].lastBend14 != PL_MPE_BEND_CENTER) ? 1 : 0;
        if (n + 1 + sendBend > maxOut) continue; /* try again next block, keep note ownership */
        emit_note_off(out, &n, maxOut, ch, m->slot[v].activeNote);
        if (sendBend) emit_bend(out, &n, maxOut, ch, PL_MPE_BEND_CENTER);
        m->chOwner[ch] = -1;
        m->voiceCh[v] = 0;
        slot_reset(&m->slot[v]);
    }

    /* 3. Step 2: allocation & update pass (ascending slot order). */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        PL_MpeVoiceSnap snap;
        PL_MpeSlot* slot = &m->slot[v];
        int targetNote;
        int ch;
        int bend14;
        int cc74;
        int vel;
        int pressure;
        float contMidi = -1.0f;

        get_snap(frame, v, &snap);

        if (slot->activeNote < 0) {
            int desired;
            /* Brand-new notes require an open audio gate, never merely the
             * hangover hold window. */
            if (!gateActive || !snap_wants_sound(&snap, 1)) continue;
            /* WP-87a polish: zero extra confirmation wait in Voices (MPE).
             * The detector already validated voiced + confidence and Pitch
             * Bend tracks continuously from the first frame. */
            if (snap.targetNote >= 0 && snap.targetNote <= 127) {
                desired = snap.targetNote;
            } else {
                if (!(isfinite(snap.continuousMidi) && snap.continuousMidi >= 0.0f &&
                      snap.continuousMidi <= 127.0f))
                    continue;
                desired = mpe_round_note(snap.continuousMidi);
            }
            if (n + 4 > maxOut) continue; /* Bend + CC74 + NoteOn + Pressure */
            if (m->voiceCh[v] == 0) {
                ch = mpe_allocate_channel(m, v, firstCh, lastCh);
                if (ch == 0) {
                    clippedNow++;
                    continue;
                }
            } else {
                ch = m->voiceCh[v];
            }
            targetNote = (snap.targetNote >= 0 && snap.targetNote <= 127) ? snap.targetNote : -1;
            (void)snap_continuous(&snap, targetNote, &contMidi);
            bend14 = mpe_compute_bend14(contMidi, desired, bendRange);
            cc74 = mpe_clamp_cc74(snap.formantPct);
            vel = mpe_compute_vel(m, snap.gainScale, frame->rms, frame->audioGated);
            pressure = mpe_compute_pressure(m, snap.gainScale, frame->rms, frame->audioGated);
            emit_bend(out, &n, maxOut, ch, bend14);
            emit_cc(out, &n, maxOut, ch, 74, cc74);
            emit_note_on(out, &n, maxOut, ch, desired, vel);
            emit_channel_pressure(out, &n, maxOut, ch, pressure);
            slot->activeNote = desired;
            slot->lastBend14 = bend14;
            slot->lastCc74 = cc74;
            slot->lastPressure = pressure;
            slot->exprTimerSec = 0.0f;
            slot->noteAgeSec = 0.0f;
            slot->candTimerSec = 0.0f;
            continue;
        }

        if (!snap_wants_sound(&snap, holdOpen)) continue;
        ch = m->voiceCh[v];
        if (ch < firstCh || ch > lastCh) {
            /* Defensive: an active note without a member channel cannot be
             * continued; release the bookkeeping without events. */
            slot_reset(slot);
            continue;
        }
        targetNote = (snap.targetNote >= 0 && snap.targetNote <= 127) ? snap.targetNote : -1;
        if (!snap_continuous(&snap, targetNote, &contMidi)) continue;

        /* Unified MPE legato: a sounding note never retriggers on semitone
         * crossings or harmony target-note changes. It only re-anchors on a
         * genuine onset (25 ms refractory guard) or the bend-range rail. */
        {
            int newNote = slot->activeNote;
            int retrigger = 0;
            if (frame->onset != 0 && gateActive != 0 &&
                slot->noteAgeSec >= PL_MPE_ONSET_REFRACTORY_SEC) {
                newNote = (targetNote >= 0) ? targetNote : mpe_round_note(contMidi);
                retrigger = 1;
            } else if (fabsf(contMidi - (float)slot->activeNote) > (float)bendRange - 0.25f) {
                newNote = mpe_round_note(contMidi);
                retrigger = 1;
            }
            if (retrigger) {
                if (n + 5 > maxOut) continue;
                bend14 = mpe_compute_bend14(contMidi, newNote, bendRange);
                cc74 = mpe_clamp_cc74(snap.formantPct);
                vel = mpe_compute_vel(m, snap.gainScale, frame->rms, frame->audioGated);
                pressure = mpe_compute_pressure(m, snap.gainScale, frame->rms, frame->audioGated);
                emit_note_off(out, &n, maxOut, ch, slot->activeNote);
                emit_bend(out, &n, maxOut, ch, bend14);
                if (cc74 != slot->lastCc74) emit_cc(out, &n, maxOut, ch, 74, cc74);
                emit_note_on(out, &n, maxOut, ch, newNote, vel);
                emit_channel_pressure(out, &n, maxOut, ch, pressure);
                slot->activeNote = newNote;
                slot->lastBend14 = bend14;
                slot->lastCc74 = cc74;
                slot->lastPressure = pressure;
                slot->exprTimerSec = 0.0f;
                slot->noteAgeSec = 0.0f;
                slot->candTimerSec = 0.0f;
                continue;
            }
        }

        /* Sustained note: rate-limited continuous expression updates relative
         * to the triggered base note. */
        slot->exprTimerSec += dtSec;
        if (slot->exprTimerSec >= PL_MPE_EXPR_MIN_INTERVAL_SEC) {
            slot->exprTimerSec = 0.0f;
            bend14 = mpe_compute_bend14(contMidi, slot->activeNote, bendRange);
            cc74 = mpe_clamp_cc74(snap.formantPct);
            pressure = mpe_compute_pressure(m, snap.gainScale, frame->rms, frame->audioGated);
            if (abs(bend14 - slot->lastBend14) >= PL_MPE_BEND_DEADBAND && n < maxOut) {
                emit_bend(out, &n, maxOut, ch, bend14);
                slot->lastBend14 = bend14;
            }
            if (cc74 != slot->lastCc74 && n < maxOut) {
                emit_cc(out, &n, maxOut, ch, 74, cc74);
                slot->lastCc74 = cc74;
            }
            if (pressure != slot->lastPressure && n < maxOut) {
                emit_channel_pressure(out, &n, maxOut, ch, pressure);
                slot->lastPressure = pressure;
            }
        }
    }

    for (v = 0; v < PL_MPE_MAX_VOICES; ++v)
        if (m->slot[v].activeNote >= 0) activeNow++;
    PL_ATOMIC_STORE_RLX(&m->activeVoices, activeNow);
    PL_ATOMIC_STORE_RLX(&m->clippedVoices, clippedNow);
    return n;
}

/* --- Mode B: Standard Poly MIDI (16 voices on Channel 1) ------------------ */

static int process_midi_mode(PL_MpeOut* m, const PL_MpeFrame* frame, float dtSec, int gateActive,
                             int holdOpen, PL_MidiEvent* out, int maxOut)
{
    int n = 0;
    int activeNow = 0;
    int v;

    /* Release pass. Sounding notes are held across brief unvoiced dips
     * (holdOpen) up to the 150 ms hangover window. */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        PL_MpeVoiceSnap snap;
        int want;
        int oldNote;
        uint8_t ref;

        if (m->slot[v].activeNote < 0) continue;
        get_snap(frame, v, &snap);
        want = snap_wants_sound(&snap, holdOpen);
        if (want) continue;
        oldNote = m->slot[v].activeNote;
        ref = m->noteRef[oldNote];
        if (ref == 1 && n >= maxOut) continue; /* keep ownership, retry next block */
        if (ref > 0) {
            if (ref == 1) emit_note_off(out, &n, maxOut, 1, oldNote);
            m->noteRef[oldNote] = (uint8_t)(ref - 1u);
        }
        slot_reset(&m->slot[v]);
    }

    /* Start / switch pass. */
    for (v = 0; v < PL_MPE_MAX_VOICES; ++v) {
        PL_MpeVoiceSnap snap;
        PL_MpeSlot* slot = &m->slot[v];
        int want;
        int desired;
        int oldNote;
        int vel;

        get_snap(frame, v, &snap);
        if (slot->activeNote < 0) {
            /* Brand-new notes require an open audio gate, never merely the
             * hangover hold window. */
            if (!gateActive || !snap_wants_sound(&snap, 1)) continue;
        } else {
            want = snap_wants_sound(&snap, holdOpen);
            if (!want) continue;
        }
        desired = resolve_desired_note(slot, &snap, dtSec);
        if (desired < 0) continue;
        oldNote = slot->activeNote;
        if (oldNote == desired) continue;

        vel = mpe_compute_vel(m, snap.gainScale, frame->rms, frame->audioGated);
        if (oldNote >= 0) {
            uint8_t oldRef = m->noteRef[oldNote];
            uint8_t newRef = m->noteRef[desired];
            int needOff = (oldRef <= 1u) ? 1 : 0;
            int needOn = (newRef == 0u) ? 1 : 0;
            if (n + needOff + needOn > maxOut) continue;
            if (oldRef > 0u) {
                if (oldRef == 1u) emit_note_off(out, &n, maxOut, 1, oldNote);
                m->noteRef[oldNote] = (uint8_t)(oldRef - 1u);
            }
            m->noteRef[desired] = (uint8_t)(newRef + 1u);
            if (newRef == 0u) emit_note_on(out, &n, maxOut, 1, desired, vel);
            slot->activeNote = desired;
            slot->candTimerSec = 0.0f;
        } else {
            uint8_t newRef = m->noteRef[desired];
            int needOn = (newRef == 0u) ? 1 : 0;
            if (n + needOn > maxOut) continue;
            m->noteRef[desired] = (uint8_t)(newRef + 1u);
            if (newRef == 0u) emit_note_on(out, &n, maxOut, 1, desired, vel);
            slot->activeNote = desired;
            slot->candTimerSec = 0.0f;
        }
    }

    for (v = 0; v < PL_MPE_MAX_VOICES; ++v)
        if (m->slot[v].activeNote >= 0) activeNow++;
    PL_ATOMIC_STORE_RLX(&m->activeVoices, activeNow);
    PL_ATOMIC_STORE_RLX(&m->clippedVoices, 0);
    return n;
}

/* --- Public processing ---------------------------------------------------- */

static void update_audio_gate(PL_MpeOut* mpe, const PL_MpeFrame* frame, float dtSec,
                              int* gateActiveOut, int* holdOpenOut)
{
    float floorDb, ceilDb, levelDb;
    int gateActive;

    mpe_vel_bounds(mpe, &floorDb, &ceilDb);
    levelDb = mpe_rms_to_db(frame->rms);
    if (!mpe->levelGateOpen) {
        if (levelDb >= floorDb) mpe->levelGateOpen = 1;
    } else if (levelDb < floorDb - PL_MPE_VEL_HYST_DB) {
        mpe->levelGateOpen = 0;
    }
    /* Fixed Root (audioGated == 0) follows the voices directly. Otherwise the
     * gate needs voiced input AND an open level gate. */
    gateActive = (frame->audioGated == 0) || ((frame->voiced != 0) && (mpe->levelGateOpen != 0));
    if (frame->audioGated) {
        if (gateActive)
            mpe->hangoverSec = 0.0f;
        else
            mpe->hangoverSec += dtSec;
    } else {
        mpe->hangoverSec = 0.0f;
    }
    *gateActiveOut = gateActive ? 1 : 0;
    /* holdOpen keeps sounding notes alive across brief unvoiced dips;
     * gateActive is required to start a brand-new note. */
    *holdOpenOut =
        ((frame->audioGated == 0) || gateActive || (mpe->hangoverSec < PL_MPE_HANGOVER_SEC)) ? 1
                                                                                             : 0;
}

int pl_mpe_out_process(PL_MpeOut* mpe, const PL_MpeFrame* frame, float dtSec, PL_MidiEvent* out,
                       int maxOut)
{
    int mode;
    int gateActive = 0;
    int holdOpen = 1;
    int nPre = 0;

    if (mpe == NULL || frame == NULL || out == NULL || maxOut <= 0) return 0;
    if (!(dtSec > 0.0f) || !isfinite(dtSec)) dtSec = 0.00533f;

    if (!frame->enabled) return emit_deactivate(mpe, out, maxOut);

    mode = (frame->mode == PL_MIDI_OUT_MODE_VOICES_MPE) ? PL_MIDI_OUT_MODE_VOICES_MPE
                                                        : PL_MIDI_OUT_MODE_VOICES_MIDI;

    if (mpe->currentMode != mode) {
        if (mpe->currentMode == PL_MIDI_OUT_MODE_VOICES_MPE || mpe->mpeZoneActive)
            teardown_mpe_zone(mpe, out, &nPre, maxOut, 1);
        if (mpe->currentMode == PL_MIDI_OUT_MODE_VOICES_MIDI)
            teardown_midi_notes(mpe, out, &nPre, maxOut);
        runtime_reset(mpe);
        mpe->currentMode = mode;
    }

    /* Dynamic host-capability switch (e.g. CLAP bridge attaching): release
     * open notes before changing channel layout. */
    {
        const int expr16Now = (PL_ATOMIC_LOAD_RLX(&mpe->polyExpr16) != 0) ? 1 : 0;
        if (expr16Now != mpe->prevExpr16) {
            if (mode == PL_MIDI_OUT_MODE_VOICES_MPE || mpe->mpeZoneActive)
                teardown_mpe_zone(mpe, out, &nPre, maxOut, mpe->mpeZoneActive);
            mpe->prevExpr16 = expr16Now;
        }
    }

    update_audio_gate(mpe, frame, dtSec, &gateActive, &holdOpen);

    /* When a mode switch produced teardown events, append the new mode's
     * events after them. The temporary buffer keeps state and events
     * consistent with the budget actually available. */
    if (nPre > 0) {
        int rem = maxOut - nPre;
        PL_MidiEvent tmp[128];
        int cnt = 0;
        int k;
        if (rem <= 0) return nPre;
        if (rem > (int)(sizeof(tmp) / sizeof(tmp[0]))) rem = (int)(sizeof(tmp) / sizeof(tmp[0]));
        if (mode == PL_MIDI_OUT_MODE_VOICES_MPE)
            cnt = process_mpe_mode(mpe, frame, dtSec, gateActive, holdOpen, tmp, rem);
        else
            cnt = process_midi_mode(mpe, frame, dtSec, gateActive, holdOpen, tmp, rem);
        for (k = 0; k < cnt; ++k)
            out[nPre + k] = tmp[k];
        return nPre + cnt;
    }

    if (mode == PL_MIDI_OUT_MODE_VOICES_MPE)
        return process_mpe_mode(mpe, frame, dtSec, gateActive, holdOpen, out, maxOut);
    return process_midi_mode(mpe, frame, dtSec, gateActive, holdOpen, out, maxOut);
}

int pl_mpe_out_deactivate(PL_MpeOut* mpe, PL_MidiEvent* out, int maxOut)
{
    if (mpe == NULL) return 0;
    if (out == NULL || maxOut <= 0) {
        runtime_reset(mpe);
        return 0;
    }
    return emit_deactivate(mpe, out, maxOut);
}

int pl_mpe_out_panic(PL_MpeOut* mpe, PL_MidiEvent* out, int maxOut)
{
    int n = 0;
    int mode = 0;
    int lastCh;
    int ch;

    if (mpe != NULL) {
        mode = mpe->currentMode;
        runtime_reset(mpe);
    }
    if (mpe == NULL || out == NULL || maxOut <= 0) return 0;

    lastCh = (mode == PL_MIDI_OUT_MODE_VOICES_MPE) ? 16 : 1;
    for (ch = 1; ch <= lastCh; ++ch) {
        emit_event(out, &n, maxOut, PL_MIDI_ALL_NOTES_OFF, ch, 0, 0, 0);
        emit_event(out, &n, maxOut, PL_MIDI_ALL_SOUND_OFF, ch, 0, 0, 0);
        emit_event(out, &n, maxOut, PL_MIDI_PITCH_BEND, ch, 0, 0, PL_MPE_BEND_CENTER);
    }
    return n;
}
