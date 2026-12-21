/*
 * PitchLab - Router-Schnittstelle (WP-43 / P3.1)
 *
 * Der Ausfuehrungsplan je pitchSource wird direkt aus einer kompakten
 * Zuordnungstabelle abgeleitet (O(1), keine Graphvalidierung im Audio-Block).
 * Reines C11, host-neutral. Keine Allokation, kein Lock, kein Log.
 */
#ifndef PL_ROUTER_H_INCLUDED
#define PL_ROUTER_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Faktor-Slot-Bits fuer PL_RoutePlan.factor_slots. */
#define PL_ROUTE_SLOT_FREE   (1 << 0)   /* fester pitchSemitones-Wert */
#define PL_ROUTE_SLOT_INPUT2 (1 << 1)   /* input_2-Referenz           */
#define PL_ROUTE_SLOT_MIDI   (1 << 2)   /* gespielte MIDI-Note        */

/* Ausfuehrungsplan, den der Kern pro Block nutzt. Alle Felder 0/1 ausser
 * factor_slots (Bitmaske der PL_ROUTE_SLOT_*-Konstanten). */
typedef struct {
    int engine_used;          /* Engine aktiv */
    int det1_used, det2_used, reft_used;
    int midiout_used;
    int dry_in_mix;           /* Dry-Zweig aktiv */
    int factor_slots;         /* welche Kettenslots die Kette treiben (Bitmaske) */
    int gate_from_notes;      /* 1 = Gate aus Noten, 0 = offen/voiced */
} PL_RoutePlan;

/* Schreibt den Ausfuehrungsplan fuer einen PL_PitchSource-Wert. Unbekannte
 * Werte werden auf PL_SRC_FREE abgebildet. `plan` darf NULL sein. */
void pl_router_plan_for_source(int pitch_source, PL_RoutePlan* plan);

#ifdef __cplusplus
}
#endif

#endif /* PL_ROUTER_H_INCLUDED */
