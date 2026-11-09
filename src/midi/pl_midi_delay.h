/*
 * PitchLab - MIDI-Latenzausgleich (Meilenstein P4 / Spezifikation F.4)
 *
 * Ringpuffer, der emittierte MIDI-Events um die gemeldete Plugin-Latenz
 * (Default 3200 Samples) verzoegert, damit nachfolgende Instrumente nicht
 * ~66,7 ms zu frueh klingen.
 *
 * Latenzaenderung (FFT-Groesse umgestellt): set_delay() setzt nur atomare
 * Zielwerte; die Neuberechnung aller ausstehenden Zielzeitpunkte
 * (deliver = emit + delay) erfolgt im naechsten pop() im Audio-Thread.
 * Damit gibt es kein Locking und keine Allokation im Audio-Pfad, und es
 * gehen weder Events verloren noch werden welche dupliziert.
 */

#ifndef PL_MIDI_DELAY_H_INCLUDED
#define PL_MIDI_DELAY_H_INCLUDED

#include "pl_midi_out.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct PL_MidiDelay PL_MidiDelay;

/* capacity = max. gleichzeitig ausstehende Events (Vorallokation). */
PL_MidiDelay* pl_midi_delay_create(int capacity);
void pl_midi_delay_destroy(PL_MidiDelay** md);

/* Verwirft Note-Ons/Bends, bewahrt aber gepufferte Note-Offs (werden als
 * sofort faellig zugestellt). Audio-thread-sicher, keine Allokation. */
void pl_midi_delay_reset(PL_MidiDelay* md);

/* Leert den Ring vollstaendig (fuer Panik/frischen Start, wo ein
 * All-Notes-Off die offenen Noten bereits beendet hat). */
void pl_midi_delay_clear(PL_MidiDelay* md);

/* Ziel-Verzoegerung in Samples. Thread-safe; wirkt beim naechsten pop(). */
void pl_midi_delay_set_delay(PL_MidiDelay* md, int delaySamples);
int  pl_midi_delay_get_delay(const PL_MidiDelay* md);

/* Ein Event zum absoluten Host-Sample-Zeitpunkt emitSample einreihen.
 * Gibt 1 bei Erfolg, 0 wenn der Ring voll ist. */
int pl_midi_delay_push(PL_MidiDelay* md,
                       long long emitSample,
                       const PL_MidiEvent* ev);

/* Alle Events entnehmen, deren Zielzeitpunkt in
 * [blockStart, blockStart + blockLen) faellt. `outOffsets[k]` erhaelt den
 * Sample-Offset innerhalb des Blocks (0..blockLen-1; ueberfaellige -> 0).
 * Gibt die Anzahl geschriebener Events zurueck. */
int pl_midi_delay_pop(PL_MidiDelay* md,
                      long long blockStart,
                      int blockLen,
                      PL_MidiEvent* outEvents,
                      int* outOffsets,
                      int maxOut);

/* WP-34: Anzahl der im Ring verdraengten/verworfenen Events (monoton). */
unsigned long long pl_midi_delay_dropped_events(const PL_MidiDelay* md);

#ifdef __cplusplus
}
#endif

#endif /* PL_MIDI_DELAY_H_INCLUDED */
