/*
 * PitchLab - komponierbare Faktor-Kette (WP-41)
 *
 * Statt genau EINE Faktor-Quelle exklusiv zu waehlen, setzt die Kette mehrere
 * Slots zusammen. Jeder Slot kapselt eine PL_FactorSource und eine Rolle:
 *
 *   PL_SLOT_OFFSET   : der Beitrag der Quelle wird als Halbton-Offset addiert.
 *   PL_SLOT_ABSOLUTE : die Quelle liefert eine Referenz-/Grundnote P. Ihr
 *                      Beitrag geht als -P in die Summe ein, damit die
 *                      OFFSET-Beitraege als Intervalle relativ zu dieser
 *                      Referenz wirken. Beispiel "Input 2 als Grundton":
 *                      Input-2-Basis P + MIDI-Note N => N - P.
 *
 * Es ist hoechstens EIN ABSOLUTE-Slot erlaubt. Ein zweiter wird abgelehnt
 * (Fehler, kein stilles Ignorieren).
 *
 * Am Ende wird die Halbton-Summe EINMAL in einen Faktor umgerechnet:
 *   factor = 2^(semitones/12), geklemmt auf 0.25..4.0 (PL_FACTOR_MIN/MAX).
 * Wird geklemmt, meldet PL_FactorResult.clamped == 1 (Roadmap-Diagnose), statt
 * still zu geschehen.
 *
 * Sonderfall Bit-Identitaet: besteht die Kette aus GENAU EINEM aktiven
 * OFFSET-Slot, wird der Faktor der Quelle unveraendert durchgereicht (kein
 * Roundtrip ueber 2^(s/12)). Damit bilden die bestehenden pitchSource-Modi
 * (FREE/REFERENCE/MIDI_MONO/MIDI_POLY) ihre bisherigen Faktoren bit-identisch
 * ab.
 *
 * Die Kette ist rein C11, ohne Host-Includes. create() allokiert einmalig;
 * set_slot()/eval()/reset() sind allokations- und lockfrei und damit fuer den
 * Audio-Thread geeignet.
 */

#ifndef PL_FACTOR_CHAIN_H_INCLUDED
#define PL_FACTOR_CHAIN_H_INCLUDED

#include "pl_factor_source.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Maximale Slot-Zahl einer Kette (Index 0..MAX-1). */
#define PL_FACTOR_CHAIN_MAX_SLOTS ( 8 )

/* Rueckgabecodes der Ketten-API. */
#define PL_FACTOR_CHAIN_OK                 (  0 )
#define PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE ( -1 ) /* >1 ABSOLUTE-Slot */
#define PL_FACTOR_CHAIN_ERR_RANGE          ( -2 ) /* Index/Pointer ungueltig */

typedef enum {
    PL_SLOT_OFFSET   = 0,   /* summiert Halbtoene                       */
    PL_SLOT_ABSOLUTE = 1    /* setzt die Referenz-/Grundnote (max. 1)   */
} PL_SlotKind;

typedef struct {
    PL_FactorSource* source;    /* NULL = inaktiv                            */
    PL_SlotKind      kind;      /* OFFSET summiert, ABSOLUTE setzt Referenz  */
    float            semitones; /* Offset bzw. Root-/Transpose-Wert          */
} PL_FactorSlot;

typedef struct {
    float semitones;   /* Summe bzw. resultierender Halbton-Wert           */
    float factor;      /* 2^(semitones/12), geklemmt                        */
    int   valid;       /* 0 = kein Faktor-Update (Aufrufer haelt den Wert)  */
    int   clamped;     /* 1 = Klemmung 0.25..4.0 war aktiv                  */
} PL_FactorResult;

typedef struct PL_FactorChain PL_FactorChain;

/* Lebenszyklus (create ist die einzige Allokationsstelle). */
PL_FactorChain* pl_factor_chain_create(void);
void            pl_factor_chain_destroy(PL_FactorChain** chain);

/* Setzt die Kette auf "keine Slots" zurueck (alle inaktiv). Allokationsfrei. */
void pl_factor_chain_clear(PL_FactorChain* chain);

/* Setzt Slot `index` (0..PL_FACTOR_CHAIN_MAX_SLOTS-1). Rueckgabe:
 *   PL_FACTOR_CHAIN_OK                 bei Erfolg,
 *   PL_FACTOR_CHAIN_ERR_RANGE          bei ungueltigem Index/Pointer,
 *   PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE wenn dadurch ein zweiter aktiver
 *                                      ABSOLUTE-Slot entstuende (der Slot
 *                                      bleibt dann UNVERAENDERT).
 * Allokationsfrei. */
int pl_factor_chain_set_slot(PL_FactorChain* chain, int index,
                             const PL_FactorSlot* slot);

/* Anzahl aktiver Slots (source != NULL). */
int pl_factor_chain_active_count(const PL_FactorChain* chain);

/* Wertet die Kette gegen den Analyse-Frame aus. Allokations-/lockfrei.
 * Result.valid == 0, wenn keine beteiligte Quelle ein Ergebnis liefert
 * (z. B. unvoiced Basis ohne absolute Note) - der Aufrufer haelt dann den
 * letzten Faktor. */
PL_FactorResult pl_factor_chain_eval(PL_FactorChain* chain,
                                     const PL_AnalysisFrame* frame);

/* Freie Kombinationsfunktion auf einem Slot-Array (Roadmap: pl_factor_combine_eval).
 * Liefert PL_FACTOR_CHAIN_OK oder PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE; im
 * Fehlerfall ist out->valid == 0. Allokationsfrei. */
int pl_factor_combine_eval(PL_FactorSlot* slots, int nSlots,
                           const PL_AnalysisFrame* frame,
                           PL_FactorResult* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_FACTOR_CHAIN_H_INCLUDED */
