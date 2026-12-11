/*
 * PitchLab - MIDI-In / FactorResolver (Meilenstein P5, monophon), Impl.
 *
 * Reine C-Zustandsmaschine. Keine Allokation/kein Logging im Betrieb.
 * Siehe pl_factor_resolver.h.
 *
 * Semantik (Kurzform):
 *   FREE              : Ziel = freeFactor (pitch-Regler), Detection irrelevant.
 *   REFERENCE         : Ziel = f0(input_2)/f0(input_1) (Audio-Referenz). Kein
 *                       MIDI noetig; anliegende Noten werden IGNORIERT. Ohne
 *                       je gueltige Referenz Neutralwert 1.0, bei Verlust
 *                       letzten gueltigen Faktor halten.
 *   MIDI_MONO/SNAP    : Ziel = f_note / f0(input_1)  (Hard-Tune, Intonation weg)
 *   MIDI_MONO/FOLLOW  : Ziel = 2^((note+bend - round(noteOf(f0)))/12)
 *                       (Intervall relativ zum Notenraster -> Intonation bleibt)
 *   MIDI_MONO/FIXED   : Ziel = (440/a4) * 2^((note+bend - 69)/12)
 *   ohne gueltige f0  : letzten gueltigen Faktor halten (kein 1.0-Sprung)
 *   keine Note        : definierter Neutralwert 1.0 (Glide glaettet)
 */

#include "pl_factor_resolver.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_FR_MAX_HELD ( 16 )

/* Plausibilitaet: ein Sprung von mehr als ~einer Oktave (11 Halbtoene)
 * gegenueber der zuletzt akzeptierten f0 gilt erst nach mehreren Frames als
 * echt (Attack-/Oktavfehler-Schutz). */
#define PL_FR_OCTAVE_JUMP_SEMIS    ( 11.0f )
#define PL_FR_JUMP_CONFIRM_FRAMES  ( 3 )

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

    /* Zuletzt akzeptierte (plausible) f0 als Bezug fuer den Oktavschutz. */
    float heldF0;
    int   heldF0Valid;
    int   octPend;      /* Bestaetigungszaehler eines grossen Sprungs */

    int   fixedReferenceNote; /* P3: Referenz-Note des Fixed-Modus (Default 69) */

    float refFactor;    /* gehaltener Referenzfaktor f0_ref/f0_main */
    int   refIndicated; /* 1 = seit reset mind. einmal gueltige Referenz */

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
    /* Der Pitch-Bend wird NICHT mehr hier in den Faktor eingerechnet.
     *
     * Grund (Feature 3): Der Bend braucht eine eigene, schnelle Glaettung
     * (5..15 ms), getrennt von der 80-ms-Glide der Engine/des Resolvers.
     * Er wird deshalb im PluginProcessor ueber PL_Bend geglaettet und als
     * zusaetzlicher Halbton-Offset auf den Noten-Faktor addiert. Wuerde der
     * Resolver ihn zusaetzlich einrechnen, ergaebe sich eine doppelte
     * Anwendung. `bendRange`/`bend14` bleiben nur zur Information erhalten.
     */
    (void)r;
    return 0.0;
}

/* Kontinuierlicher Notenwert (MIDI + Cents) einer f0. */
static double pl_fr_noteOf(const PL_FactorResolver* r, float f0)
{
    const double a4 = (r->a4 > 1.0f) ? (double)r->a4 : 440.0;
    return 69.0 + 12.0 * (log((double)f0 / a4) / log(2.0));
}

/* Berechnet den Ziel-Faktor aus dem aktuellen Zustand neu. */
static void pl_fr_resolve(PL_FactorResolver* r)
{
    float t;

    if (r->source == PL_SRC_FREE || r->source == PL_SRC_FIXED_STACK) {
        /* WP-99: Fixed Stack ist audio-getrieben wie FREE. Der Faktor der
         * gehaltenen Stimme kommt blockweise aus dem Master-Pitch-Offset;
         * der Stimmenstapel selbst laeuft ueber die Override-Faktoren der
         * Poly-Engine. */
        r->target = pl_fr_clamp(r->freeFactor);
        return;
    }

    /* ---- REFERENCE: reine Audio-Referenz, MIDI wird ignoriert ----------- */
    if (r->source == PL_SRC_REFERENCE) {
        /* War nie eine gueltige Referenz vorhanden -> Neutralwert 1.0 (plus
         * spaeteren pitchSemitones-Offset im Processor). Bei kurzem Verlust
         * haelt der Tracker den letzten Faktor (refIndicated bleibt 1). */
        r->target = r->refIndicated ? pl_fr_clamp(r->refFactor) : 1.0f;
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

        if (r->reference == PL_REF_SNAP_TO_NOTE) {
            /* Hard-Tune: Ziel-Note exakt treffen -> Intonation wird verworfen.
             * WICHTIG: Ohne gueltige/plausible Eingangs-f0 wird NICHTS neu
             * berechnet (Hold) - der zuletzt gueltige Faktor bleibt stehen.
             * So entsteht nie ein Faktor, der nur aus einem Clamping resultiert
             * (Ursache des "von ganz tief unten"-Attacks). */
            if (!r->f0Valid || !(r->f0 > 0.0f)) {
                return; /* Hold */
            }
            {
                const double a4 = (r->a4 > 1.0f) ? (double)r->a4 : 440.0;
                const double fNote = a4 * pow(2.0, (eff - 69.0) / 12.0);
                t = (float)(fNote / (double)r->f0);
            }
        }
        else if (r->reference == PL_REF_FIXED_A4) {
            /* Referenz-Note einstellbar (Default 69 = A4 -> bisheriges
             * Verhalten). Wirkt unabhaengig von der Detection. */
            const double a4 = (r->a4 > 1.0f) ? (double)r->a4 : 440.0;
            t = (float)((440.0 / a4)
                * pow(2.0, (eff - (double)r->fixedReferenceNote) / 12.0));
        }
        else { /* PL_REF_FOLLOW_INPUT */
            if (!r->f0Valid || !(r->f0 > 0.0f)) {
                /* Hold: letzten gueltigen Faktor stehen lassen (kein Sprung). */
                return;
            }
            {
                /* Bezug auf das NAECHSTE Notenraster (ganzzahlig), damit die
                 * Feinstimmung des Eingangs erhalten bleibt (R7). */
                const double refNote = floor(pl_fr_noteOf(r, r->f0) + 0.5);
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
    r->reference = PL_REF_SNAP_TO_NOTE;
    r->a4 = 440.0f;
    r->bendRange = 2;
    r->freeFactor = 1.0f;
    r->fixedReferenceNote = 69;   /* A4 */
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
    r->heldF0 = 0.0f;
    r->heldF0Valid = 0;
    r->octPend = 0;
    r->refFactor = 1.0f;
    r->refIndicated = 0;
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
    switch (source) {
        case PL_SRC_FREE:
        case PL_SRC_REFERENCE:
        case PL_SRC_MIDI_MONO:
        case PL_SRC_MIDI_POLY:
        case PL_SRC_HARMONY_SCALE:
        case PL_SRC_HARMONY_CHORD:
        case PL_SRC_FIXED_STACK:
            r->source = source;
            break;
        default:
            r->source = PL_SRC_FREE;
            break;
    }
    pl_fr_resolve(r);
}

void pl_factor_resolver_setReference(PL_FactorResolver* r, int reference)
{
    if (r == NULL)
        return;
    if (reference < PL_REF_SNAP_TO_NOTE || reference > PL_REF_FIXED_A4)
        reference = PL_REF_SNAP_TO_NOTE;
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

void pl_factor_resolver_setFixedReferenceNote(PL_FactorResolver* r, int note)
{
    if (r == NULL)
        return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    r->fixedReferenceNote = note;
    pl_fr_resolve(r);
}

/* WP-32b: blockgranulare Aufloesung durch den Audio-Thread. Setzt die
 * Konfigurationsfelder (validiert wie die Setter) und berechnet das Ziel aus
 * dem aktuellen Noten-/Detektionszustand neu. Nur der Audio-Thread schreibt
 * diese Felder im laufenden Betrieb -> keine data races mit den Settern. */
void pl_factor_resolver_resolve_block(PL_FactorResolver* r,
                                      int source, int reference,
                                      float a4Hz, int bendRange,
                                      int fixedReferenceNote, float freeFactor)
{
    if (r == NULL)
        return;

    switch (source) {
        case PL_SRC_FREE:
        case PL_SRC_REFERENCE:
        case PL_SRC_MIDI_MONO:
        case PL_SRC_MIDI_POLY:
        case PL_SRC_HARMONY_SCALE:
        case PL_SRC_HARMONY_CHORD:
        case PL_SRC_FIXED_STACK:
            r->source = source;
            break;
        default:
            r->source = PL_SRC_FREE;
            break;
    }

    if (reference < PL_REF_SNAP_TO_NOTE || reference > PL_REF_FIXED_A4)
        reference = PL_REF_SNAP_TO_NOTE;
    r->reference = reference;

    if (!isfinite(a4Hz) || a4Hz < 300.0f || a4Hz > 600.0f)
        a4Hz = 440.0f;
    r->a4 = a4Hz;

    if (bendRange < 1)  bendRange = 1;
    if (bendRange > 24) bendRange = 24;
    r->bendRange = bendRange;

    if (fixedReferenceNote < 0)   fixedReferenceNote = 0;
    if (fixedReferenceNote > 127) fixedReferenceNote = 127;
    r->fixedReferenceNote = fixedReferenceNote;

    r->freeFactor = freeFactor;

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

    /* Unvoiced / ungueltig: Detection verwerfen, letzten Zustand halten.
     * heldF0/heldF0Valid bleiben als Bezug fuer den Oktavschutz erhalten. */
    if (!voiced || !isfinite(f0) || f0 <= 0.0f) {
        r->f0Valid = 0;
        r->f0 = 0.0f;
        r->octPend = 0;
        pl_fr_resolve(r);   /* Snap/Follow halten den letzten gueltigen Faktor */
        return;
    }

    /* Plausibilitaet gegen Oktav-/Ausreisser-Spruenge: ein Sprung von mehr
     * als ~einer Oktave wird erst nach mehreren bestaetigenden Frames
     * uebernommen. Ein einzelner Falsch-Frame (Attack) veraendert damit den
     * Faktor nicht. */
    if (r->heldF0Valid && r->heldF0 > 0.0f) {
        double semis = 12.0 * log((double)f0 / (double)r->heldF0) / log(2.0);
        if (fabs(semis) > (double)PL_FR_OCTAVE_JUMP_SEMIS) {
            int sameDir;
            if (r->octPend > 0)
                sameDir = (semis > 0.0) == (f0 > r->heldF0);
            else
                sameDir = 1;
            r->octPend = sameDir ? (r->octPend + 1) : 1;
            if (r->octPend < PL_FR_JUMP_CONFIRM_FRAMES) {
                /* Verwerfen: bisherige (plausible) f0 bleibt aktiv. */
                pl_fr_resolve(r);
                return;
            }
        }
    }

    r->heldF0 = f0;
    r->heldF0Valid = 1;
    r->octPend = 0;
    r->f0 = f0;
    r->f0Valid = 1;
    pl_fr_resolve(r);
}

void pl_factor_resolver_setReferenceFactor(PL_FactorResolver* r,
                                           float factor, int everValid)
{
    if (r == NULL)
        return;
    if (isfinite(factor) && factor > 0.0f)
        r->refFactor = pl_fr_clamp(factor);
    if (everValid)
        r->refIndicated = 1;
    pl_fr_resolve(r);
}

int pl_reference_migrate_legacy(int legacyIndex)
{
    switch (legacyIndex) {
        case PL_REF_LEGACY_ABSOLUTE:       return PL_REF_SNAP_TO_NOTE;
        case PL_REF_LEGACY_RELATIVE_INPUT: return PL_REF_FOLLOW_INPUT;
        case PL_REF_LEGACY_FIXED_A4:       return PL_REF_FIXED_A4;
        default:                           return PL_REF_SNAP_TO_NOTE;
    }
}

void pl_migrate_legacy_state(int legacySchema,
                             int oldSource, int oldReference,
                             int* newSource, int* newReference)
{
    int src = PL_SRC_FREE;
    int ref = PL_REF_SNAP_TO_NOTE;

    /* pitchSource: alt 0 FREE, 1 MIDI_MONO, 2 MIDI_POLY.
     * Neu:      0 FREE, 1 REFERENCE, 2 MIDI_MONO, 3 MIDI_POLY. */
    switch (oldSource) {
        case 0:  src = PL_SRC_FREE;      break;
        case 1:  src = PL_SRC_MIDI_MONO; break;
        case 2:  src = PL_SRC_MIDI_POLY; break;
        default: src = PL_SRC_FREE;      break;
    }

    if (legacySchema >= 2) {
        /* Schema 2: 0 Snap, 1 Follow Input, 2 Follow Reference, 3 Fixed A4. */
        switch (oldReference) {
            case 0: ref = PL_REF_SNAP_TO_NOTE; break;
            case 1: ref = PL_REF_FOLLOW_INPUT; break;
            case 2: /* Follow Reference -> eigener Quellmodus REFERENCE */
                ref = PL_REF_SNAP_TO_NOTE;
                src = PL_SRC_REFERENCE;
                break;
            case 3: ref = PL_REF_FIXED_A4; break;
            default: ref = PL_REF_SNAP_TO_NOTE; break;
        }
    } else {
        /* Altes 3er-Schema: 0 ABSOLUTE, 1 RELATIVE_INPUT, 2 FIXED_A4. */
        switch (oldReference) {
            case PL_REF_LEGACY_ABSOLUTE:       ref = PL_REF_SNAP_TO_NOTE; break;
            case PL_REF_LEGACY_RELATIVE_INPUT: ref = PL_REF_FOLLOW_INPUT; break;
            case PL_REF_LEGACY_FIXED_A4:       ref = PL_REF_FIXED_A4;     break;
            default:                           ref = PL_REF_SNAP_TO_NOTE; break;
        }
    }

    if (newSource != NULL)    *newSource = src;
    if (newReference != NULL) *newReference = ref;
}

int pl_pitch_reference_applicable(int source)
{
    /* pitchReference beschreibt die Interpretation einer MIDI-Note; in FREE
     * und REFERENCE (reine Audio-Referenz) ist er wirkungslos. */
    return (source == PL_SRC_MIDI_MONO || source == PL_SRC_MIDI_POLY) ? 1 : 0;
}

const char* pl_reference_name(int reference)
{
    switch (reference) {
        case PL_REF_SNAP_TO_NOTE: return "Snap to Note";
        case PL_REF_FOLLOW_INPUT: return "Follow Input";
        case PL_REF_FIXED_A4:     return "Fixed A4";
        default:                  return "Snap to Note";
    }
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
