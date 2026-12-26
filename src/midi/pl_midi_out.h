/*
 * PitchLab - MIDI-Out mit Pitch-Bend (Meilenstein P4) und Note-Off-Garantie.
 *
 * Zustandsmaschine: Nearest-Note + 14-Bit-Bend, Hysterese (40 cents ueber
 * 3 Frames), Legato-Wechsel (altes Note-Off + neues Note-On), Hangover
 * (150 ms -> Note-Off + Bend-Reset). Maximal EIN Bend-Event pro Hop.
 *
 * Velocity kommt aus dem RMS des Analysesignals (~50 ms Fenster), dB-linear
 * auf MIDI 1..127 abgebildet (Floor/Ceiling). Velocity wird ausschliesslich
 * beim Note-On gesetzt.
 *
 * INVARIANTE: Jedes emittierte Note-On erhaelt spaetestens nach
 * PL_NOTE_HANGOVER (150 ms nach Unvoiced) bzw. unmittelbar beim Legato-Wechsel
 * genau EIN Note-Off. Panik (All-Notes-Off) beendet alle Noten sofort.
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
    PL_MIDI_NOTE_ON = 1,
    PL_MIDI_NOTE_OFF = 2,
    PL_MIDI_PITCH_BEND = 3,
    PL_MIDI_ALL_NOTES_OFF = 4, /* CC 123 */
    PL_MIDI_ALL_SOUND_OFF = 5, /* CC 120 */
    PL_MIDI_CC = 6, /* Control Change: note = CC# (0..127), velocity = val (0..127) */
    PL_MIDI_CHANNEL_PRESSURE = 7 /* Channel Pressure: velocity = val (0..127) */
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

/* Velocity-Kennlinie (dBFS). Intern wird bei ceiling <= floor sortiert,
 * damit die Abbildung stets wohldefiniert ist. */
void pl_midi_out_setVelocityFloorDb(PL_MidiOut* mo, float db);    /* -90..-12 */
void pl_midi_out_setVelocityCeilingDb(PL_MidiOut* mo, float db);  /* -30..0  */

/* Reine Kennlinie: RMS (linear, 1.0 = Full Scale) -> Velocity 1..127.
 * Rueckgabe 0 bedeutet "unter dem Floor" (=> kein Note-On). */
int pl_midi_out_velocity_from_rms(const PL_MidiOut* mo, float rms);

/* MIDI-Konvention: Note-On mit Velocity 0 ist ein Note-Off.
 * Liefert fuer ein solches Event PL_MIDI_NOTE_OFF, sonst ev->type. */
int pl_midi_event_effective_type(const PL_MidiEvent* ev);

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

/* Panik: All-Notes-Off + All-Sound-Off + Pitch-Bend-Reset auf 8192.
 * Schreibt die Events direkt nach `out` (keine Allokation, kein Delay-Ring),
 * setzt den internen Zustand zurueck. Gibt die Anzahl zurueck. */
int pl_midi_out_panic(PL_MidiOut* mo, PL_MidiEvent* out, int maxOut);

/* Panik-Anforderung aus beliebigem Thread (atomar). Wird im Audio-Thread per
 * take_panic() konsumiert und dann ueber pl_midi_out_panic() emittiert. */
void pl_midi_out_request_panic(PL_MidiOut* mo);
int  pl_midi_out_take_panic(PL_MidiOut* mo);   /* 1 = angefordert */

#ifdef __cplusplus
}
#endif

#endif /* PL_MIDI_OUT_H_INCLUDED */
