/*
 * PitchLab - Pitch-Bend-Offset mit eigener, schneller Glaettung (Feature 3).
 *
 * Pitch-Bend kommt als 14-Bit-Wert (0..16383, Mitte 8192) in Schritten herein.
 * Der daraus abgeleitete Halbton-Offset
 *
 *     offsetSemis = (bend14 - 8192) / 8192 * bendRange
 *
 * wird mit einer Zeitkonstante von 10 ms (Bereich 5..15 ms) geglaettet, damit
 * der Bend ohne hoerbare Stufen laeuft, aber schnell genug fuer Vibrato ist.
 * Das ist BEWUSST getrennt von der 80-ms-Glide-Glaettung der Engine.
 *
 * Reines C, ohne Allokation/Locking/Logging. Der Zustand liegt im Handle.
 *
 * Bend-Bereich 0: kein Effekt (Offset immer 0, keine Division durch null).
 */

#ifndef PL_BEND_H_INCLUDED
#define PL_BEND_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Glaettungs-Zeitkonstante des Bend-Offsets (5..15 ms gefordert). */
#define PL_BEND_SMOOTH_MS   ( 10.0f )

/* MIDI-Bend-Mitte (kein Bend). */
#define PL_BEND_CENTER_14   ( 8192 )

/* Klasse-2-Atomik (WP-32a): `bendRange` wird vom Control-Thread gesetzt und
 * im Audio-Thread (`pl_bend_advance`) gelesen. Dieser Header wird
 * ausschliesslich aus C11-Uebersetzungseinheiten eingebunden; die Makros
 * bleiben fuer den Fall ohne <stdatomic.h> verhaltensneutral (plain int).
 * Relaxed genuegt (kein Ordnungsbedarf gegenueber anderen Feldern). */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_BEND_ATOMIC_INT   _Atomic int
# define PL_BEND_LOAD_RLX(p)      atomic_load_explicit((p), memory_order_relaxed)
# define PL_BEND_STORE_RLX(p, v)  atomic_store_explicit((p), (v), memory_order_relaxed)
#else
# define PL_BEND_ATOMIC_INT   int
# define PL_BEND_LOAD_RLX(p)      (*(p))
# define PL_BEND_STORE_RLX(p, v)  (*(p) = (v))
#endif

typedef struct {
    double sampleRate;
    PL_BEND_ATOMIC_INT bendRange;   /* 0..24 Halbtoene */
    int    target14;    /* Ziel-Bendwert 0..16383 */
    float  curSemis;    /* geglaetteter Halbton-Offset */
    float  coef;        /* 1-Pol-Koeffizient pro Sample */
} PL_Bend;

/* Initialisiert (Default: kein Bend, Bereich 2 Halbtoene). */
void pl_bend_init(PL_Bend* b, double sampleRate);

/* Bend-Bereich in Halbtoenen (0 = aus, Obergrenze 24). */
void pl_bend_set_range(PL_Bend* b, int semitones);

/* Neuen Ziel-Bendwert setzen (wird geglaettet, springt nicht). */
void pl_bend_set_bend14(PL_Bend* b, int value14);

/* Ziel auf Mitte (8192) -> Offset laeuft weich auf 0 (Note-Off/All-Notes-Off). */
void pl_bend_reset(PL_Bend* b);

/* 1-Pol-Glaettung um n Samples fortschreiben. */
void pl_bend_advance(PL_Bend* b, int nSamples);

/* Aktueller geglaetteter Offset in Halbtoenen. */
float pl_bend_get_semis(const PL_Bend* b);

/* 1 = Bend wirkt gerade (Ziel nicht Mitte oder Offset != 0). Wird genutzt, um
 * die schnelle Snap-Uebernahme (Bend) von der langsamen Glide (Note/Offset) zu
 * trennen. */
int pl_bend_is_active(const PL_Bend* b);

#ifdef __cplusplus
}
#endif

#endif /* PL_BEND_H_INCLUDED */
