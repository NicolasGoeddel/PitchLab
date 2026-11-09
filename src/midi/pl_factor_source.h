/*
 * PitchLab - steckbare Faktor-Quellen (WP-40)
 *
 * Jede Pitch-/Faktor-Quelle ist eine Rolle mit einheitlicher Schnittstelle.
 * Der Transport zwischen Analyse und Faktorlogik ist ausschliesslich eine
 * PL_AnalysisFrame; die Quelle liest nur aus dem Frame plus dem blocklokalen
 * pitchSemitones-Wert. Reines C11, keine Host-Includes, keine Allokation im
 * Rechenpfad (Allokation nur in den create-Funktionen).
 *
 * Ergebnis:
 *   PL_FactorValue.semitones : Pitch-Shift in Halbtoenen (Diagnose/Tests).
 *   PL_FactorValue.factor    : exakter Ziel-Faktor, wie ihn der bestehende
 *                              Faktorpfad der Instanz verwendet. Er ist die
 *                              bit-identische Transfergroesse; deshalb wird
 *                              NICHTS ueber 2^(s/12) hin und zurueck gerechnet.
 *   PL_FactorValue.valid     : 0 = kein Faktor-Update (Aufrufer laesst den
 *                              letzten Faktor stehen).
 *
 * Die vier produktiven Quellen bilden exakt die heutigen Pfade ab:
 *   free    : fester pitchSemitones-Wert            (bisher FREE)
 *   input2  : f0(input_2)/f0(input_1)               (bisher REFERENCE)
 *   midi    : gespielte Note, Snap/Follow           (bisher MIDI_MONO)
 *   fixed   : gespielte Note gegen feste Referenz   (bisher MIDI_MONO + Fixed A4)
 * Dazu ein Test-Double `const`, das immer denselben Wert liefert.
 */

#ifndef PL_FACTOR_SOURCE_H_INCLUDED
#define PL_FACTOR_SOURCE_H_INCLUDED

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Analyse-Transport eines Audio-Blocks (WP-40).
 *
 * Die ersten neun Felder sind das Analyse-Ergebnis des Detektors. Die Felder
 * ab `refFactor` sind der zusaetzliche Transport fuer die Faktor-Quellen:
 * Referenz-Tracking-Ergebnisse, die aktive MIDI-Note und die blocklokal
 * aufgeloeste Resolver-Konfiguration. Der Frame ist der einzige Kanal, ueber
 * den die Faktorlogik diese Werte sieht; es gibt keinen versteckten
 * Member-Zustand mehr, der pro Block ueber die Frame-Grenze hinaus mutiert. */
typedef struct PL_AnalysisFrame {
    float f0;          /* akzeptierte/gelieferte Eingangs-f0 (Hz)            */
    float f0Fast;      /* schnell geglaettete f0 (Bend-Pfad), Hz             */
    float confidence;  /* 0..1                                               */
    float rms;         /* RMS des Analysefensters                            */
    float cents;       /* -50..+50 relativ zur naechsten Note                */
    int   voiced;      /* 1 = validierte Tonhoehe                            */
    int   midiNote;    /* detektierte Note 0..127 oder -1                    */
    int   produced;    /* 1 = in diesem Block wurde ein neuer Frame geliefert */
    int   framePos;    /* Host-Sample-Index des letzten Frames im Block      */

    /* WP-40: Transport fuer die Faktor-Quellen */
    float refFactor;   /* f0(input_2)/f0(input_1) aus pl_reference_track     */
    int   refEverValid;/* 1 = seit Reset mind. einmal gueltige Referenz     */
    int   playedNote;  /* aktive gespielte MIDI-Note (-1 = keine)            */
    int   reference;   /* PL_PitchReference (blocklokal)                     */
    float a4;          /* Referenztonhoehe in Hz (blocklokal)                */
    int   fixedReferenceNote; /* Referenz-Note Fixed A4 (blocklokal)         */
    unsigned blockIndex;      /* monoton, je Audio-Block um 1 erhoeht        */
} PL_AnalysisFrame;

/* Ergebnis einer Quelle. */
typedef struct {
    int   valid;       /* 1 = Ergebnis verwenden, 0 = Faktor halten          */
    float semitones;   /* Pitch-Shift in Halbtoenen (Diagnose/Tests)         */
    float factor;      /* exakter Ziel-Faktor (bit-identisch zum Altpfad)    */
} PL_FactorValue;

typedef struct PL_FactorSource PL_FactorSource;

/* Schnittstelle jeder Quelle. */
typedef struct {
    void (*reset)(PL_FactorSource*);
    int  (*process_block)(PL_FactorSource*,
                          const PL_AnalysisFrame* frame,
                          float paramSemitones,
                          PL_FactorValue* out);
} PL_FactorSourceOps;

/* Fabriken (einzige Allokationsstellen). */
PL_FactorSource* pl_factor_source_free(void);      /* fester Semitone-Wert */
PL_FactorSource* pl_factor_source_input2(void);    /* REFERENCE (Input 2)  */
PL_FactorSource* pl_factor_source_midi(void);      /* MIDI-Note Snap/Follow */
PL_FactorSource* pl_factor_source_fixed(void);     /* MIDI-Note + Fixed A4  */
PL_FactorSource* pl_factor_source_const(float semitones); /* Test-Double   */

void pl_factor_source_destroy(PL_FactorSource** s);

/* Test-Double: valid steuerbar (Default 1). */
void pl_factor_source_const_set_valid(PL_FactorSource* s, int valid);

/* Einheitliche Aufrufe (Dispatch ueber die Ops-Tabelle). */
void pl_factor_source_reset(PL_FactorSource* s);
int  pl_factor_source_process_block(PL_FactorSource* s,
                                    const PL_AnalysisFrame* frame,
                                    float paramSemitones,
                                    PL_FactorValue* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_FACTOR_SOURCE_H_INCLUDED */
