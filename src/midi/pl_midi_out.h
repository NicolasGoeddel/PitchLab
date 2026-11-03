/*
 * PitchLab - MIDI-Out mit Pitch-Bend (Meilenstein P4)
 *
 * Zustandsmaschine: Nearest-Note + 14-Bit-Bend, Hysterese (40 cents ueber
 * 3 Frames), Legato-Wechsel ohne Retrigger, Hangover (150 ms -> Note-Off +
 * Bend-Reset). Maximal EIN Bend-Event pro Hop (Ratenbegrenzung), Bend aus dem
 * ungeglaetteten f0 (im Detektor als f0Fast mit tau = 15 ms vorgefiltert).
 *
 * Reines C, keine Allokation/kein Logging im Audio-Pfad (Zustand im Handle).
 */

#ifndef PL_MIDI_OUT_H_INCLUDED
#define PL_MIDI_OUT_H_INCLUDED

#include "pl_pitch_detect.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PL_MIDI_NOTE_ON    = 1,
    PL_MIDI_NOTE_OFF   = 2,
    PL_MIDI_PITCH_BEND = 3
} PL_MidiEventType;

typedef struct {
    int type;      /* PL_MidiEventType */
    int channel;   /* 1..16 */
    int note;      /* Note-On/Off: 0..127 */
    int velocity;  /* Note-On */
    int bend14;    /* Pitch-Bend: 0..16383 (8192 = Mitte) */
} PL_MidiEvent;

typedef struct PL_MidiOut PL_MidiOut;

PL_MidiOut* pl_midi_out_create(void);
void pl_midi_out_destroy(PL_MidiOut** mo);
void pl_midi_out_reset(PL_MidiOut* mo);

void pl_midi_out_setA4(PL_MidiOut* mo, float a4Hz);
void pl_midi_out_setBendRange(PL_MidiOut* mo, int semitones);  /* 1..24 */
void pl_midi_out_setChannel(PL_MidiOut* mo, int channel);      /* 1..16 */
void pl_midi_out_setGate(PL_MidiOut* mo, float gate);          /* 0..1 */

/* Aktueller Zustand fuer den UI-Monitor. */
int pl_midi_out_getActiveNote(const PL_MidiOut* mo);  /* -1 = keine */
int pl_midi_out_getBend14(const PL_MidiOut* mo);      /* 8192 = Mitte */

/* Verarbeitet ein Detektionsergebnis. dtSec = seit dem letzten Frame
 * verstrichene Zeit (Hop-Dauer). Schreibt bis zu maxOut Events nach `out`
 * und gibt deren Anzahl zurueck. Keine Allokation. */
int pl_midi_out_process(PL_MidiOut* mo,
                        const PL_PitchResult* r,
                        float dtSec,
                        PL_MidiEvent* out,
                        int maxOut);

#ifdef __cplusplus
}
#endif

#endif /* PL_MIDI_OUT_H_INCLUDED */
