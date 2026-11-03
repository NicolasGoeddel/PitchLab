/*
 * PitchLab - MIDI-Out Zustandsmaschine (Meilenstein P4), Implementierung.
 *
 * Reine C-Logik, keine Allokation/kein Logging. Siehe pl_midi_out.h.
 */

#include "pl_midi_out.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_BEND_CENTER        ( 8192 )
#define PL_BEND_MAX           ( 16383 )
#define PL_BEND_DEADBAND      ( 8 )     /* Suppression unter der Hoerschwelle */
#define PL_NOTE_CONFIRM_FRAMES ( 3 )    /* ~16 ms Bestaetigung                */
#define PL_NOTE_HYST_CENTS    ( 40.0 )  /* Hysterese zum Notenzentrum         */
#define PL_HANGOVER_SEC       ( 0.150 ) /* 150 ms -> Note-Off + Bend-Reset    */
#define PL_VELOCITY_DEFAULT   ( 100 )

struct PL_MidiOut {
    float a4;
    int   bendRange;   /* 1..24 Halbtoene */
    int   channel;     /* 1..16 */
    float gate;

    int   activeNote;  /* -1 = keine */
    int   lastBend14;
    int   candNote;
    int   candCount;
    float unvoicedTime;
};

PL_MidiOut* pl_midi_out_create(void)
{
    PL_MidiOut* mo = (PL_MidiOut*)calloc(1, sizeof(PL_MidiOut));
    if (mo == NULL)
        return NULL;

    mo->a4 = 440.0f;
    mo->bendRange = 2;
    mo->channel = 1;
    mo->gate = 0.7f;
    pl_midi_out_reset(mo);
    return mo;
}

void pl_midi_out_destroy(PL_MidiOut** mo)
{
    if (mo == NULL || *mo == NULL)
        return;
    free(*mo);
    *mo = NULL;
}

void pl_midi_out_reset(PL_MidiOut* mo)
{
    if (mo == NULL)
        return;
    mo->activeNote = -1;
    mo->lastBend14 = PL_BEND_CENTER;
    mo->candNote = -1;
    mo->candCount = 0;
    mo->unvoicedTime = 0.0f;
}

void pl_midi_out_setA4(PL_MidiOut* mo, float a4Hz)
{
    if (mo == NULL)
        return;
    if (!isfinite(a4Hz) || a4Hz < 300.0f || a4Hz > 600.0f)
        a4Hz = 440.0f;
    mo->a4 = a4Hz;
}

void pl_midi_out_setBendRange(PL_MidiOut* mo, int semitones)
{
    if (mo == NULL)
        return;
    if (semitones < 1)  semitones = 1;
    if (semitones > 24) semitones = 24;
    mo->bendRange = semitones;
}

void pl_midi_out_setChannel(PL_MidiOut* mo, int channel)
{
    if (mo == NULL)
        return;
    if (channel < 1)  channel = 1;
    if (channel > 16) channel = 16;
    mo->channel = channel;
}

void pl_midi_out_setGate(PL_MidiOut* mo, float gate)
{
    if (mo == NULL)
        return;
    if (!isfinite(gate))
        gate = 0.7f;
    mo->gate = gate < 0.0f ? 0.0f : (gate > 1.0f ? 1.0f : gate);
}

int pl_midi_out_getActiveNote(const PL_MidiOut* mo)
{
    return (mo == NULL) ? -1 : mo->activeNote;
}

int pl_midi_out_getBend14(const PL_MidiOut* mo)
{
    return (mo == NULL) ? PL_BEND_CENTER : mo->lastBend14;
}

static void pl_emit_note_on(PL_MidiOut* mo, int note, PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n < maxOut) {
        out[*n].type = PL_MIDI_NOTE_ON;
        out[*n].channel = mo->channel;
        out[*n].note = note;
        out[*n].velocity = PL_VELOCITY_DEFAULT;
        out[*n].bend14 = 0;
        (*n)++;
    }
}

static void pl_emit_note_off(PL_MidiOut* mo, int note, PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n < maxOut) {
        out[*n].type = PL_MIDI_NOTE_OFF;
        out[*n].channel = mo->channel;
        out[*n].note = note;
        out[*n].velocity = 0;
        out[*n].bend14 = 0;
        (*n)++;
    }
}

static void pl_emit_bend(PL_MidiOut* mo, int bend14, PL_MidiEvent* out, int* n, int maxOut)
{
    if (*n < maxOut) {
        out[*n].type = PL_MIDI_PITCH_BEND;
        out[*n].channel = mo->channel;
        out[*n].note = 0;
        out[*n].velocity = 0;
        out[*n].bend14 = bend14;
        (*n)++;
    }
    mo->lastBend14 = bend14;
}

int pl_midi_out_process(PL_MidiOut* mo,
                        const PL_PitchResult* r,
                        float dtSec,
                        PL_MidiEvent* out,
                        int maxOut)
{
    int n = 0;
    int voiced;
    int note;

    if (mo == NULL || r == NULL || out == NULL || maxOut <= 0)
        return 0;

    if (!(dtSec > 0.0f) || !isfinite(dtSec))
        dtSec = 0.00533f;

    voiced = (r->voiced != 0) && (r->midiNote >= 0) && (r->confidence >= mo->gate);
    note = r->midiNote;

    if (voiced)
        mo->unvoicedTime = 0.0f;
    else
        mo->unvoicedTime += dtSec;

    if (mo->activeNote < 0) {
        /* Noch keine Note aktiv: Note-On erst nach 3 bestaetigenden Frames. */
        if (voiced) {
            if (note == mo->candNote) {
                mo->candCount++;
            } else {
                mo->candNote = note;
                mo->candCount = 1;
            }
            if (mo->candCount >= PL_NOTE_CONFIRM_FRAMES) {
                pl_emit_note_on(mo, note, out, &n, maxOut);
                mo->activeNote = note;
                mo->candCount = 0;
                mo->lastBend14 = PL_BEND_CENTER;
            }
        }
    } else {
        if (voiced) {
            if (note != mo->activeNote) {
                double midiF, centsNew;

                if (note == mo->candNote) {
                    mo->candCount++;
                } else {
                    mo->candNote = note;
                    mo->candCount = 1;
                }

                /* Hysterese: Notenwechsel nur, wenn die neue Note 3 Frames
                   bestaetigt ist UND die Tonhoehe klar (>= 40 cents vom Rand
                   weg, also < 40 cents vom Zentrum) in der neuen Note liegt. */
                midiF = 69.0 + 12.0 * (log((double)r->f0Fast / (double)mo->a4) / log(2.0));
                centsNew = 100.0 * (midiF - (double)note);

                if (mo->candCount >= PL_NOTE_CONFIRM_FRAMES
                    && fabs(centsNew) < PL_NOTE_HYST_CENTS) {
                    /* Legato: Note-On ohne vorheriges Note-Off (kein Retrigger). */
                    pl_emit_note_on(mo, note, out, &n, maxOut);
                    mo->activeNote = note;
                    mo->candCount = 0;
                    mo->lastBend14 = PL_BEND_CENTER;
                }
            } else {
                mo->candNote = note;
                mo->candCount = 0;
            }
        }

        /* Hangover: laenger als 150 ms unvoiced -> Note-Off + Bend-Reset. */
        if (mo->activeNote >= 0 && !voiced
            && mo->unvoicedTime >= (float)PL_HANGOVER_SEC) {
            pl_emit_note_off(mo, mo->activeNote, out, &n, maxOut);
            mo->activeNote = -1;
            mo->candCount = 0;
            mo->candNote = -1;
            if (mo->lastBend14 != PL_BEND_CENTER)
                pl_emit_bend(mo, PL_BEND_CENTER, out, &n, maxOut);
        }
    }

    /* Bend aus dem ungeglaetteten f0 (f0Fast), max. ein Event pro Hop. */
    if (mo->activeNote >= 0 && voiced && r->f0Fast > 0.0f) {
        double noteFreq = (double)mo->a4 * pow(2.0, ((double)mo->activeNote - 69.0) / 12.0);
        double cents = 1200.0 * (log((double)r->f0Fast / noteFreq) / log(2.0));
        double b = (double)PL_BEND_CENTER
                 + cents / (100.0 * (double)mo->bendRange) * (double)PL_BEND_CENTER;
        int bend14;

        if (!isfinite(b))
            b = (double)PL_BEND_CENTER;
        bend14 = (int)floor(b + 0.5);
        if (bend14 < 0)            bend14 = 0;
        if (bend14 > PL_BEND_MAX)  bend14 = PL_BEND_MAX;

        if (abs(bend14 - mo->lastBend14) >= PL_BEND_DEADBAND)
            pl_emit_bend(mo, bend14, out, &n, maxOut);
    }

    return n;
}
