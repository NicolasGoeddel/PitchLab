/*
 * PitchLab - Router-Schnittstelle (WP-43)
 *
 * Der Signalfluss ist hier DATEN: eine Maske aus Knoten und Kanten. Sie wird
 * validiert und in einen Ausfuehrungsplan (PL_RoutePlan) uebersetzt, den der
 * Kern pro Block nutzt. Die vier Altmodi (FREE, REFERENCE, MIDI_MONO,
 * MIDI_POLY) sind als kanonische Masken abgebildet und laufen bit-identisch.
 *
 * Reines C11, host-neutral. Keine Allokation, kein Lock, kein Log - auch nicht
 * im Fehlerfall. Fehler werden ausschliesslich als PL_RouteError (Code + Kante)
 * zurueckgegeben, damit UI/Diagnose sie spaeter anzeigen kann.
 *
 * Masken-Layout (PL_RouteMask ist uint64_t):
 *   Bit 0..12  : aktive KANTEN, Bitindex = PL_Edge
 *   Bit 16..26 : aktive KNOTEN, Bitindex = 16 + PL_Node
 *   Bit 63     : Flag "Gate aus Noten" (PL_ROUTE_FLAG_GATE_FROM_NOTES)
 * Eine Kante gilt nur als gueltig, wenn BEIDE Endknoten als aktiv markiert
 * sind (sonst PL_ROUTE_ERR_ORPHAN).
 */
#ifndef PL_ROUTER_H_INCLUDED
#define PL_ROUTER_H_INCLUDED

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Knoten des Signalflusses. */
typedef enum {
    PL_NODE_INPUT1 = 0, PL_NODE_INPUT2, PL_NODE_DET1, PL_NODE_DET2,
    PL_NODE_REF_TRACK, PL_NODE_MIDI_IN, PL_NODE_RESOLVER /* Faktor-Kette */,
    PL_NODE_ENGINE, PL_NODE_MIX, PL_NODE_OUT, PL_NODE_MIDI_OUT,
    PL_NODE_COUNT
} PL_Node;

/* Kanten als benannte Bits in uint64_t. */
typedef enum {
    PL_EDGE_IN1_TO_DET1 = 0,
    PL_EDGE_IN2_TO_DET2,      /* Input 2 ist ausschliesslich Steuersignal */
    PL_EDGE_DET2_TO_REFT, PL_EDGE_REFT_TO_RESOLVER,
    PL_EDGE_IN1_TO_ENGINE, PL_EDGE_MIDIIN_TO_RESOLVER,
    PL_EDGE_RESOLVER_TO_ENGINE, PL_EDGE_ENGINE_TO_MIX,
    PL_EDGE_IN1_TO_MIX,        /* Dry-Zweig, nie gegated */
    PL_EDGE_MIX_TO_OUT, PL_EDGE_DET1_TO_MIDIOUT,
    /* Reservierte Rueckkante RESOLVER -> REF_TRACK. Sie wird von KEINER
     * Altmodus-Maske erzeugt; sie existiert, damit die Zyklus-Validierung
     * einen Rueckkopplungspfad tatsaechlich erkennen und ablehnen kann. */
    PL_EDGE_RESOLVER_TO_REFT,
    PL_EDGE_COUNT
} PL_Edge;

typedef uint64_t PL_RouteMask;

/* Masken-Helfer (nur Bit-Operationen, keine Allokation). */
#define PL_ROUTE_EDGE_BIT(edge)       ((PL_RouteMask)1u << (unsigned)(edge))
#define PL_ROUTE_NODE_BIT(node)       ((PL_RouteMask)1u << (16u + (unsigned)(node)))
/* Flag "Gate wird aus Noten gespeist" (nur mit aktivem MIDI_IN gueltig). */
#define PL_ROUTE_FLAG_GATE_FROM_NOTES ((PL_RouteMask)1u << 63)

/* Faktor-Slot-Bits fuer PL_RoutePlan.factor_slots. */
#define PL_ROUTE_SLOT_FREE   (1 << 0)   /* fester pitchSemitones-Wert */
#define PL_ROUTE_SLOT_INPUT2 (1 << 1)   /* input_2-Referenz           */
#define PL_ROUTE_SLOT_MIDI   (1 << 2)   /* gespielte MIDI-Note        */

typedef enum {
    PL_ROUTE_OK = 0,
    PL_ROUTE_ERR_NO_ENGINE,        /* keine Kante fuehrt in die Engine */
    PL_ROUTE_ERR_NO_OUT,           /* kein Pfad zum Ausgang */
    PL_ROUTE_ERR_INPUT2_AUDIO,     /* Input 2 als Audiosignal verwendet */
    PL_ROUTE_ERR_CYCLE,            /* Graph enthaelt einen Zyklus */
    PL_ROUTE_ERR_MULTI_FACTOR,     /* mehr als eine Faktorquelle auf die Engine */
    PL_ROUTE_ERR_GATE_NOT_NOTE,    /* Gate aus einer Quelle ohne Notenbezug */
    PL_ROUTE_ERR_ORPHAN            /* Kante ohne beide Endknoten aktiv */
} PL_RouteErrorCode;

typedef struct {
    PL_RouteErrorCode code;
    PL_Edge           edge;   /* betroffene Kante (bei OK: undefiniert/0) */
} PL_RouteError;

/* Ausfuehrungsplan, den der Kern pro Block nutzt. Alle Felder 0/1 ausser
 * factor_slots (Bitmaske der PL_ROUTE_SLOT_*-Konstanten). */
typedef struct {
    int engine_used;          /* PL_NODE_ENGINE aktiv */
    int det1_used, det2_used, reft_used;
    int midiout_used;
    int dry_in_mix;           /* Dry-Zweig aktiv */
    int factor_slots;         /* welche Kettenslots die Kette treiben (Bitmaske) */
    int gate_from_notes;      /* 1 = Gate aus Noten, 0 = offen/voiced */
} PL_RoutePlan;

/* Validiert eine Maske. Bei Erfolg PL_ROUTE_OK (err->code = OK, falls err !=
 * NULL). Bei Fehler steht Code UND betroffene Kante in *err. Kein Log. */
PL_RouteErrorCode pl_router_validate(PL_RouteMask mask, PL_RouteError* err);

/* Uebersetzt eine gueltige Maske in den Plan. Bei ungueltiger Maske wird der
 * Plan genullt und der Validierungsfehler zurueckgegeben. Determinismus:
 * gleiche Maske -> byte-identischer Plan; keine Allokation. */
PL_RouteErrorCode pl_router_plan(PL_RouteMask mask, PL_RoutePlan* plan);

/* Kanonische Maske eines Altmodus (PL_PitchSource-Wert). Unbekannte Werte
 * werden auf FREE abgebildet. */
PL_RouteMask pl_router_legacy_mask(int pitch_source);

#ifdef __cplusplus
}
#endif

#endif /* PL_ROUTER_H_INCLUDED */
