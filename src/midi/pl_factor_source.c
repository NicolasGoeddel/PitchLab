/*
 * PitchLab - steckbare Faktor-Quellen (WP-40), Implementierung.
 *
 * Rechnet exakt die bisherigen Resolver-Pfade nach (gleiche Operationen,
 * gleiche Reihenfolge, gleiche Klemmung). Die Quellen liefern den Faktor
 * direkt in PL_FactorValue.factor; `semitones` ist nur die Anzeige-/Testform.
 * Beim Bit-Identitaets-Nachweis wird bewusst NICHT 2^(s/12) hin und zurueck
 * gerechnet.
 */

#include "pl_factor_source.h"
#include "pl_factor_resolver.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Identisch zu pl_fr_clamp() in pl_factor_resolver.c. */
static float pl_fs_clamp(float f)
{
    if (!isfinite(f))
        return 1.0f;
    if (f < PL_FACTOR_MIN) return PL_FACTOR_MIN;
    if (f > PL_FACTOR_MAX) return PL_FACTOR_MAX;
    return f;
}

static float pl_fs_semitones(float factor)
{
    if (!isfinite(factor) || factor <= 0.0f)
        return 0.0f;
    return (float)(12.0 * (log((double)factor) / log(2.0)));
}

/* Kontinuierlicher Notenwert (MIDI + Cents) einer f0 - identisch zu
 * pl_fr_noteOf() im Resolver. */
static double pl_fs_noteOf(float a4Hz, float f0)
{
    const double a4 = (a4Hz > 1.0f) ? (double)a4Hz : 440.0;
    return 69.0 + 12.0 * (log((double)f0 / a4) / log(2.0));
}

/* ------------------------------------------------------------------ */
/* Interne Zustandstraeger                                            */
/* ------------------------------------------------------------------ */

typedef enum {
    PL_FS_KIND_FREE = 0,
    PL_FS_KIND_INPUT2,
    PL_FS_KIND_MIDI,
    PL_FS_KIND_FIXED,
    PL_FS_KIND_CONST
} PL_FsKind;

/* MIDI-Quelle: Detektions-Plausibilitaet (Oktavschutz) und letzter Faktor. */
typedef struct {
    float    f0;
    int      f0Valid;
    float    heldF0;
    int      heldF0Valid;
    int      octPend;
    float    target;
    unsigned lastBlock;
} PL_FsMidiState;

typedef struct {
    float refFactor;
    int   refIndicated;
} PL_FsInput2State;

typedef struct {
    float target;
} PL_FsFixedState;

typedef struct {
    float value;
    int   valid;
} PL_FsConstState;

struct PL_FactorSource {
    const PL_FactorSourceOps* ops;
    PL_FsKind kind;
    union {
        PL_FsMidiState   midi;
        PL_FsInput2State input2;
        PL_FsFixedState  fixed;
        PL_FsConstState  cst;
    } u;
};

/* ------------------------------------------------------------------ */
/* Gemeinsame Helfer                                                  */
/* ------------------------------------------------------------------ */

/* Oktav-/Ausreisser-Schutz - identische Kontrollflussfolge wie
 * pl_factor_resolver_setDetectedF0(). Genau einmal pro Block anwenden. */
static void pl_fs_midi_observe(PL_FsMidiState* st, const PL_AnalysisFrame* frame)
{
    if (frame->blockIndex == st->lastBlock)
        return;
    st->lastBlock = frame->blockIndex;

    if (!frame->produced)
        return;

    if (!frame->voiced || !isfinite(frame->f0) || frame->f0 <= 0.0f) {
        st->f0Valid = 0;
        st->f0 = 0.0f;
        st->octPend = 0;
        return;
    }

    if (st->heldF0Valid && st->heldF0 > 0.0f) {
        double semis = 12.0 * log((double)frame->f0 / (double)st->heldF0)
                            / log(2.0);
        if (fabs(semis) > 11.0) {
            int sameDir;
            if (st->octPend > 0)
                sameDir = (semis > 0.0) == (frame->f0 > st->heldF0);
            else
                sameDir = 1;
            st->octPend = sameDir ? (st->octPend + 1) : 1;
            if (st->octPend < 3) {
                /* Verwerfen: bisherige (plausible) f0 bleibt aktiv. */
                return;
            }
        }
    }

    st->heldF0 = frame->f0;
    st->heldF0Valid = 1;
    st->octPend = 0;
    st->f0 = frame->f0;
    st->f0Valid = 1;
}

/* Ziel-Faktor der MIDI-Mono-Quelle (Snap/Follow) - exakt die Formeln aus
 * pl_fr_resolve(). `target` ist der Hold-Wert bei ungueltiger f0. */
static float pl_fs_midi_target(const PL_FsMidiState* st,
                               const PL_AnalysisFrame* frame)
{
    double eff;
    const double a4 = (frame->a4 > 1.0f) ? (double)frame->a4 : 440.0;

    if (frame->playedNote < 0)
        return 1.0f;

    eff = (double)frame->playedNote;

    if (frame->reference == PL_REF_FIXED_A4) {
        /* Robustheit: falls die Fix-Quelle nicht gewaehlt wurde. */
        const double t = (440.0 / a4)
            * pow(2.0, (eff - (double)frame->fixedReferenceNote) / 12.0);
        return pl_fs_clamp((float)t);
    }

    if (!st->f0Valid || !(st->f0 > 0.0f))
        return st->target;   /* Hold: letzter gueltiger Faktor bleibt */

    if (frame->reference == PL_REF_SNAP_TO_NOTE) {
        const double fNote = a4 * pow(2.0, (eff - 69.0) / 12.0);
        return pl_fs_clamp((float)(fNote / (double)st->f0));
    }

    /* PL_REF_FOLLOW_INPUT: naechstes Notenraster als Bezug. */
    {
        const double refNote = floor(pl_fs_noteOf(frame->a4, st->f0) + 0.5);
        return pl_fs_clamp((float)pow(2.0, (eff - refNote) / 12.0));
    }
}

static float pl_fs_fixed_target(const PL_AnalysisFrame* frame)
{
    double eff;
    const double a4 = (frame->a4 > 1.0f) ? (double)frame->a4 : 440.0;

    if (frame->playedNote < 0)
        return 1.0f;

    eff = (double)frame->playedNote;
    return pl_fs_clamp((float)((440.0 / a4)
        * pow(2.0, (eff - (double)frame->fixedReferenceNote) / 12.0)));
}

static void pl_fs_emit(PL_FactorValue* out, float factor)
{
    if (out == NULL)
        return;
    out->valid = 1;
    out->factor = factor;
    out->semitones = pl_fs_semitones(factor);
}

/* ------------------------------------------------------------------ */
/* Ops: free                                                          */
/* ------------------------------------------------------------------ */

static void pl_fs_free_reset(PL_FactorSource* s)
{
    (void)s;
}

static int pl_fs_free_process(PL_FactorSource* s,
                              const PL_AnalysisFrame* frame,
                              float paramSemitones,
                              PL_FactorValue* out)
{
    (void)s;
    (void)frame;
    pl_fs_emit(out, pl_semitones_to_factor(paramSemitones));
    return 1;
}

static const PL_FactorSourceOps pl_fs_free_ops = {
    pl_fs_free_reset, pl_fs_free_process
};

/* ------------------------------------------------------------------ */
/* Ops: input2 (REFERENCE)                                            */
/* ------------------------------------------------------------------ */

static void pl_fs_input2_reset(PL_FactorSource* s)
{
    if (s == NULL)
        return;
    s->u.input2.refFactor = 1.0f;
    s->u.input2.refIndicated = 0;
}

static int pl_fs_input2_process(PL_FactorSource* s,
                                const PL_AnalysisFrame* frame,
                                float paramSemitones,
                                PL_FactorValue* out)
{
    float t;
    (void)paramSemitones;

    if (s == NULL || frame == NULL)
        return 0;

    if (isfinite(frame->refFactor) && frame->refFactor > 0.0f)
        s->u.input2.refFactor = pl_fs_clamp(frame->refFactor);
    if (frame->refEverValid)
        s->u.input2.refIndicated = 1;

    t = s->u.input2.refIndicated ? pl_fs_clamp(s->u.input2.refFactor) : 1.0f;
    pl_fs_emit(out, t);
    return 1;
}

static const PL_FactorSourceOps pl_fs_input2_ops = {
    pl_fs_input2_reset, pl_fs_input2_process
};

/* ------------------------------------------------------------------ */
/* Ops: midi (Snap/Follow)                                            */
/* ------------------------------------------------------------------ */

static void pl_fs_midi_reset(PL_FactorSource* s)
{
    if (s == NULL)
        return;
    memset(&s->u.midi, 0, sizeof(s->u.midi));
    s->u.midi.target = 1.0f;
}

static int pl_fs_midi_process(PL_FactorSource* s,
                              const PL_AnalysisFrame* frame,
                              float paramSemitones,
                              PL_FactorValue* out)
{
    (void)paramSemitones;   /* pitchSemitones wird ausserhalb als Offset addiert */

    if (s == NULL || frame == NULL)
        return 0;

    pl_fs_midi_observe(&s->u.midi, frame);
    s->u.midi.target = pl_fs_midi_target(&s->u.midi, frame);
    pl_fs_emit(out, s->u.midi.target);
    return 1;
}

static const PL_FactorSourceOps pl_fs_midi_ops = {
    pl_fs_midi_reset, pl_fs_midi_process
};

/* ------------------------------------------------------------------ */
/* Ops: fixed (MIDI-Note + Fixed A4)                                  */
/* ------------------------------------------------------------------ */

static void pl_fs_fixed_reset(PL_FactorSource* s)
{
    if (s == NULL)
        return;
    s->u.fixed.target = 1.0f;
}

static int pl_fs_fixed_process(PL_FactorSource* s,
                               const PL_AnalysisFrame* frame,
                               float paramSemitones,
                               PL_FactorValue* out)
{
    (void)paramSemitones;

    if (s == NULL || frame == NULL)
        return 0;

    s->u.fixed.target = pl_fs_fixed_target(frame);
    pl_fs_emit(out, s->u.fixed.target);
    return 1;
}

static const PL_FactorSourceOps pl_fs_fixed_ops = {
    pl_fs_fixed_reset, pl_fs_fixed_process
};

/* ------------------------------------------------------------------ */
/* Ops: const (Test-Double)                                           */
/* ------------------------------------------------------------------ */

static void pl_fs_const_reset(PL_FactorSource* s)
{
    if (s == NULL)
        return;
    s->u.cst.valid = 1;
}

static int pl_fs_const_process(PL_FactorSource* s,
                               const PL_AnalysisFrame* frame,
                               float paramSemitones,
                               PL_FactorValue* out)
{
    (void)frame;
    (void)paramSemitones;

    if (s == NULL || out == NULL)
        return 0;

    out->valid = s->u.cst.valid;
    out->semitones = s->u.cst.value;
    out->factor = pl_semitones_to_factor(s->u.cst.value);
    return out->valid;
}

static const PL_FactorSourceOps pl_fs_const_ops = {
    pl_fs_const_reset, pl_fs_const_process
};

/* ------------------------------------------------------------------ */
/* Fabriken / Dispatch                                                */
/* ------------------------------------------------------------------ */

static PL_FactorSource* pl_fs_alloc(const PL_FactorSourceOps* ops,
                                    PL_FsKind kind)
{
    PL_FactorSource* s = (PL_FactorSource*)calloc(1, sizeof(PL_FactorSource));
    if (s == NULL)
        return NULL;
    s->ops = ops;
    s->kind = kind;
    return s;
}

PL_FactorSource* pl_factor_source_free(void)
{
    PL_FactorSource* s = pl_fs_alloc(&pl_fs_free_ops, PL_FS_KIND_FREE);
    if (s != NULL)
        pl_factor_source_reset(s);
    return s;
}

PL_FactorSource* pl_factor_source_input2(void)
{
    PL_FactorSource* s = pl_fs_alloc(&pl_fs_input2_ops, PL_FS_KIND_INPUT2);
    if (s != NULL)
        pl_factor_source_reset(s);
    return s;
}

PL_FactorSource* pl_factor_source_midi(void)
{
    PL_FactorSource* s = pl_fs_alloc(&pl_fs_midi_ops, PL_FS_KIND_MIDI);
    if (s != NULL)
        pl_factor_source_reset(s);
    return s;
}

PL_FactorSource* pl_factor_source_fixed(void)
{
    PL_FactorSource* s = pl_fs_alloc(&pl_fs_fixed_ops, PL_FS_KIND_FIXED);
    if (s != NULL)
        pl_factor_source_reset(s);
    return s;
}

PL_FactorSource* pl_factor_source_const(float semitones)
{
    PL_FactorSource* s = pl_fs_alloc(&pl_fs_const_ops, PL_FS_KIND_CONST);
    if (s == NULL)
        return NULL;
    s->u.cst.value = semitones;
    s->u.cst.valid = 1;
    return s;
}

void pl_factor_source_destroy(PL_FactorSource** s)
{
    if (s == NULL || *s == NULL)
        return;
    free(*s);
    *s = NULL;
}

void pl_factor_source_const_set_valid(PL_FactorSource* s, int valid)
{
    if (s == NULL || s->kind != PL_FS_KIND_CONST)
        return;
    s->u.cst.valid = valid ? 1 : 0;
}

void pl_factor_source_reset(PL_FactorSource* s)
{
    if (s == NULL || s->ops == NULL || s->ops->reset == NULL)
        return;
    s->ops->reset(s);
}

int pl_factor_source_process_block(PL_FactorSource* s,
                                   const PL_AnalysisFrame* frame,
                                   float paramSemitones,
                                   PL_FactorValue* out)
{
    if (out != NULL) {
        out->valid = 0;
        out->semitones = 0.0f;
        out->factor = 1.0f;
    }
    if (s == NULL || s->ops == NULL || s->ops->process_block == NULL)
        return 0;
    return s->ops->process_block(s, frame, paramSemitones, out);
}
