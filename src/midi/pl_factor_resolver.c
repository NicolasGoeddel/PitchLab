/*
 * PitchLab - MIDI-In / FactorResolver (Meilenstein P5, monophon), Impl.
 *
 * Reine C-Zustandsmaschine. Keine Allokation/kein Logging im Betrieb.
 * Siehe pl_factor_resolver.h.
 *
 * Semantik (Kurzform):
 *   FREE           : Ziel = freeFactor (pitch-Regler), Detection irrelevant.
 *   MIDI_MONO/ABS  : Ziel = 2^((note+bend - 69)/12)   (relativ zu A4)
 *   MIDI_MONO/FIX  : Ziel = (440/a4) * 2^((note+bend - 69)/12)
 *   MIDI_MONO/REL  : Ziel = 2^((note+bend - noteOf(f0))/12)
 *   ohne gueltige f0 (REL): letzten gueltigen Faktor halten (kein 1.0-Sprung)
 *   keine Note gehalten    : definierter Neutralwert 1.0 (Glide glaettet)
 */

#include "pl_factor_resolver.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_FR_MAX_HELD ( 16 )

struct PL_FactorResolver {
    int   source;       /* PL_PitchSource */
    int   reference;    /* PL_PitchReference */
    float a4;           /* Referenztonhoehe, Hz */
    int   bendRange;    /* Halbtoene fuer vollen Bend */
    float freeFactor;   /* FREE-Ziel */

    int   bend14;       /* 8192 = Mitte */
    int   sustainDown;  /* CC64 >= 64 */

    /* Monophone Last-Note-Priority-Halte-Liste. physical=1: Taste gedrueckt. */
    int   notes[PL_FR_MAX_HELD];
    int   physical[PL_FR_MAX_HELD];
    int   noteCount;

    float f0;           /* erkannte Eingangs-f0 (Hz) */
    int   f0Valid;      /* 1 = gueltig */

    float target;       /* aufgeloester Ziel-Faktor (geclampt) */
};

/* ------------------------------------------------------------------ */
/* Hilfsfunktionen                                                    */
/* ------------------------------------------------------------------ */

static float pl_fr_clamp(float f)
{
    if (!isfinite(f))
        return 1.0f;
    if (f < PL_FACTOR_MIN) return PL_FACTOR_MIN;
    if (f > PL_FACTOR_MAX) return PL_FACTOR_MAX;
    return f;
}

static int pl_fr_activeNote(const PL_FactorResolver* r)
{
    return (r->noteCount > 0) ? r->notes[r->noteCount - 1] : -1;
}

static void pl_fr_removeAt(PL_FactorResolver* r, int idx)
{
    int i;
    if (idx < 0 || idx >= r->noteCount)
        return;
    for (i = idx; i < r->noteCount - 1; i++) {
        r->notes[i] = r->notes[i + 1];
        r->physical[i] = r->physical[i + 1];
    }
    r->noteCount--;
}

static int pl_fr_find(const PL_FactorResolver* r, int note)
{
    int i;
    for (i = 0; i < r->noteCount; i++)
        if (r->notes[i] == note)
            return i;
    return -1;
}

static double pl_fr_bendSemis(const PL_FactorResolver* r)
{
    /* Bend wirkt als Offset auf die gespielte Note (Halbtoene). */
    if (r->bendRange <= 0)
        return 0.0;
    return ((double)r->bend14 - 8192.0) / 8192.0 * (double)r->bendRange;
}

/* Berechnet den Ziel-Faktor aus dem aktuellen Zustand neu. */
static void pl_fr_resolve(PL_FactorResolver* r)
{
    float t;

    if (r->source == PL_SRC_FREE) {
        r->target = pl_fr_clamp(r->freeFactor);
        return;
    }

    /* MIDI_MONO */
    if (r->noteCount == 0) {
        /* Definierter Neutralwert; die Engine glaettet den Uebergang. */
        r->target = 1.0f;
        return;
    }

    {
        const double eff = (double)pl_fr_activeNote(r) + pl_fr_bendSemis(r);

        if (r->reference == PL_REF_ABSOLUTE) {
            t = (float)pow(2.0, (eff - 69.0) / 12.0);
        }
        else if (r->reference == PL_REF_FIXED_A4) {
            const double a4 = (r->a4 > 1.0f) ? (double)r->a4 : 440.0;
            t = (float)((440.0 / a4) * pow(2.0, (eff - 69.0) / 12.0));
        }
        else { /* PL_REF_RELATIVE_INPUT */
            if (!r->f0Valid || !(r->f0 > 0.0f)) {
                /* Hold: letzten gueltigen Faktor stehen lassen (kein Sprung). */
                return;
            }
            {
                const double a4 = (r->a4 > 1.0f) ? (double)r->a4 : 440.0;
                const double refNote = 69.0 + 12.0 * (log((double)r->f0 / a4) / log(2.0));
                t = (float)pow(2.0, (eff - refNote) / 12.0);
            }
        }
    }

    r->target = pl_fr_clamp(t);
}

/* ------------------------------------------------------------------ */
/* Lifecycle                                                          */
/* ------------------------------------------------------------------ */

PL_FactorResolver* pl_factor_resolver_create(void)
{
    PL_FactorResolver* r = (PL_FactorResolver*)calloc(1, sizeof(PL_FactorResolver));
    if (r == NULL)
        return NULL;

    r->source = PL_SRC_FREE;
    r->reference = PL_REF_ABSOLUTE;
    r->a4 = 440.0f;
    r->bendRange = 2;
    r->freeFactor = 1.0f;
    pl_factor_resolver_reset(r);
    return r;
}

void pl_factor_resolver_destroy(PL_FactorResolver** r)
{
    if (r == NULL || *r == NULL)
        return;
    free(*r);
    *r = NULL;
}

void pl_factor_resolver_reset(PL_FactorResolver* r)
{
    if (r == NULL)
        return;
    r->bend14 = 8192;
    r->sustainDown = 0;
    r->noteCount = 0;
    r->f0 = 0.0f;
    r->f0Valid = 0;
    r->target = 1.0f;
    pl_fr_resolve(r);
}

/* ------------------------------------------------------------------ */
/* Konfiguration                                                      */
/* ------------------------------------------------------------------ */

void pl_factor_resolver_setSource(PL_FactorResolver* r, int source)
{
    if (r == NULL)
        return;
    r->source = (source == PL_SRC_MIDI_MONO) ? PL_SRC_MIDI_MONO : PL_SRC_FREE;
    pl_fr_resolve(r);
}

void pl_factor_resolver_setReference(PL_FactorResolver* r, int reference)
{
    if (r == NULL)
        return;
    if (reference < PL_REF_ABSOLUTE || reference > PL_REF_FIXED_A4)
        reference = PL_REF_ABSOLUTE;
    r->reference = reference;
    pl_fr_resolve(r);
}

void pl_factor_resolver_setA4(PL_FactorResolver* r, float a4Hz)
{
    if (r == NULL)
        return;
    if (!isfinite(a4Hz) || a4Hz < 300.0f || a4Hz > 600.0f)
        a4Hz = 440.0f;
    r->a4 = a4Hz;
    pl_fr_resolve(r);
}

void pl_factor_resolver_setBendRange(PL_FactorResolver* r, int semitones)
{
    if (r == NULL)
        return;
    if (semitones < 1)  semitones = 1;
    if (semitones > 24) semitones = 24;
    r->bendRange = semitones;
    pl_fr_resolve(r);
}

void pl_factor_resolver_setFreeFactor(PL_FactorResolver* r, float factor)
{
    if (r == NULL)
        return;
    r->freeFactor = factor;
    pl_fr_resolve(r);
}

float pl_semitones_to_factor(float semitones)
{
    double f;
    if (!isfinite(semitones))
        return 1.0f;
    f = pow(2.0, (double)semitones / 12.0);
    return pl_fr_clamp((float)f);
}

float pl_factor_apply_semitones_offset(float factor, float semitones)
{
    double f;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    if (!isfinite(semitones))
        return pl_fr_clamp(factor);
    f = (double)factor * pow(2.0, (double)semitones / 12.0);
    return pl_fr_clamp((float)f);
}

void pl_factor_resolver_setDetectedF0(PL_FactorResolver* r, float f0, int voiced)
{
    if (r == NULL)
        return;
    r->f0Valid = (voiced && isfinite(f0) && f0 > 0.0f) ? 1 : 0;
    r->f0 = (r->f0Valid) ? f0 : 0.0f;
    pl_fr_resolve(r);
}

/* ------------------------------------------------------------------ */
/* Event-Verarbeitung                                                 */
/* ------------------------------------------------------------------ */

static void pl_fr_noteOn(PL_FactorResolver* r, int note, int velocity)
{
    int idx;

    if (velocity <= 0) {
        /* Note-On mit Velocity 0 gilt als Note-Off. */
        int i = pl_fr_find(r, note);
        if (i >= 0) {
            if (r->sustainDown) r->physical[i] = 0;
            else                pl_fr_removeAt(r, i);
        }
        return;
    }

    if (note < 0 || note > 127)
        return;

    /* Bestehende gleiche Note zuerst entfernen (Retrigger ohne Duplikat). */
    idx = pl_fr_find(r, note);
    if (idx >= 0)
        pl_fr_removeAt(r, idx);

    if (r->noteCount >= PL_FR_MAX_HELD) {
        /* Overflow: aelteste (nicht physisch gehaltene) Noten zuerst verwerfen. */
        int i;
        for (i = 0; i < r->noteCount; i++) {
            if (!r->physical[i]) { pl_fr_removeAt(r, i); break; }
        }
        if (r->noteCount >= PL_FR_MAX_HELD)
            pl_fr_removeAt(r, 0);
    }

    r->notes[r->noteCount] = note;
    r->physical[r->noteCount] = 1;
    r->noteCount++;
}

static void pl_fr_noteOff(PL_FactorResolver* r, int note)
{
    int i = pl_fr_find(r, note);
    if (i < 0)
        return;
    if (r->sustainDown)
        r->physical[i] = 0;   /* weiter klingend, bis Sustain geloest wird */
    else
        pl_fr_removeAt(r, i);
}

static void pl_fr_sustain(PL_FactorResolver* r, int value)
{
    int wasDown = r->sustainDown;
    int i;

    r->sustainDown = (value >= 64) ? 1 : 0;
    if (wasDown && !r->sustainDown) {
        /* Alle nur-noch-durch-Sustain klingenden Noten entfernen. */
        for (i = r->noteCount - 1; i >= 0; i--)
            if (!r->physical[i])
                pl_fr_removeAt(r, i);
    }
}

void pl_factor_resolver_handleEvent(PL_FactorResolver* r, const PL_MidiInEvent* ev)
{
    if (r == NULL || ev == NULL)
        return;

    switch (ev->type) {
        case PL_MIDIIN_NOTE_ON:
            pl_fr_noteOn(r, ev->note, ev->velocity);
            break;
        case PL_MIDIIN_NOTE_OFF:
            pl_fr_noteOff(r, ev->note);
            break;
        case PL_MIDIIN_ALL_NOTES_OFF:
            r->noteCount = 0;
            break;
        case PL_MIDIIN_PITCH_BEND:
            r->bend14 = (ev->value < 0) ? 0 : (ev->value > 16383 ? 16383 : ev->value);
            break;
        case PL_MIDIIN_SUSTAIN:
            pl_fr_sustain(r, ev->value);
            break;
        default:
            break;
    }

    pl_fr_resolve(r);
}

/* ------------------------------------------------------------------ */
/* Abfragen                                                           */
/* ------------------------------------------------------------------ */

float pl_factor_resolver_getTargetFactor(const PL_FactorResolver* r)
{
    return (r == NULL) ? 1.0f : r->target;
}

int pl_factor_resolver_getActiveNote(const PL_FactorResolver* r)
{
    return (r == NULL) ? -1 : pl_fr_activeNote(r);
}

int pl_factor_resolver_getSource(const PL_FactorResolver* r)
{
    return (r == NULL) ? PL_SRC_FREE : r->source;
}
