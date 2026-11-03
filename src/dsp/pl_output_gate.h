/*
 * PitchLab - Output-Gate (Problem 2: Stummschaltung ohne gehaltene MIDI-Note)
 *
 * Reines C, ohne Allokation/Locking/Logging im Audio-Pfad. Ein lineares
 * 10-ms-Fade zwischen "offen" (Gain 1) und "stumm" (Gain 0) verhindert
 * Klicks beim Ein-/Ausschalten. Der Gain wird pro Sample fortgeschrieben.
 *
 * Das Gate aendert die Latenz NICHT (reine Amplituden-Multiplikation).
 */

#ifndef PL_OUTPUT_GATE_H_INCLUDED
#define PL_OUTPUT_GATE_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Fade-Dauer in ms. */
#define PL_GATE_FADE_MS ( 10.0f )

typedef struct PL_OutputGate PL_OutputGate;

PL_OutputGate* pl_output_gate_create(void);
void           pl_output_gate_destroy(PL_OutputGate** g);

/* Konfiguration (Nicht-Audio-Thread). */
void pl_output_gate_prepare(PL_OutputGate* g, double sampleRate);

/* Setzt den Zustand ohne Fade (z. B. beim Start: FREE = offen).
 * open = 1 -> Gain sofort 1; open = 0 -> Gain sofort 0. */
void pl_output_gate_reset(PL_OutputGate* g, int open);

/* Ziel-Zustand (blockweise, Audio-Thread): open = 1/0. Die internen Gains
 * naehern sich linear mit 10 ms an. */
void pl_output_gate_set_open(PL_OutputGate* g, int open);

/* Ein Sample fortschreiten; gibt den aktuellen Gain (0..1) zurueck. */
float pl_output_gate_next(PL_OutputGate* g);

/* Aktueller Gain (lesend). */
float pl_output_gate_current(const PL_OutputGate* g);

#ifdef __cplusplus
}
#endif

#endif /* PL_OUTPUT_GATE_H_INCLUDED */
