/*
 * PitchLab - Router-Schnittstelle (WP-43), reines C11, host-neutral.
 *
 * Macht den Signalfluss zu Daten: Knoten/Kanten-Maske -> Validierung -> Plan.
 * Keine Allokation, kein Lock, kein Log (auch nicht im Fehlerfall).
 */
#include "pl_router.h"

#include "pl_factor_resolver.h"   /* PL_PitchSource (nur Konstanten) */

#include <string.h>

/* Endknoten jeder Kante, Index = PL_Edge. */
typedef struct {
    PL_Node from;
    PL_Node to;
} PL_EdgeEnds;

static const PL_EdgeEnds k_edge_ends[PL_EDGE_COUNT] = {
    { PL_NODE_INPUT1,    PL_NODE_DET1     }, /* IN1_TO_DET1          */
    { PL_NODE_INPUT2,    PL_NODE_DET2     }, /* IN2_TO_DET2          */
    { PL_NODE_DET2,      PL_NODE_REF_TRACK}, /* DET2_TO_REFT         */
    { PL_NODE_REF_TRACK, PL_NODE_RESOLVER }, /* REFT_TO_RESOLVER     */
    { PL_NODE_INPUT1,    PL_NODE_ENGINE   }, /* IN1_TO_ENGINE        */
    { PL_NODE_MIDI_IN,   PL_NODE_RESOLVER }, /* MIDIIN_TO_RESOLVER   */
    { PL_NODE_RESOLVER,  PL_NODE_ENGINE   }, /* RESOLVER_TO_ENGINE   */
    { PL_NODE_ENGINE,    PL_NODE_MIX      }, /* ENGINE_TO_MIX        */
    { PL_NODE_INPUT1,    PL_NODE_MIX      }, /* IN1_TO_MIX           */
    { PL_NODE_MIX,       PL_NODE_OUT      }, /* MIX_TO_OUT           */
    { PL_NODE_DET1,      PL_NODE_MIDI_OUT }, /* DET1_TO_MIDIOUT      */
    { PL_NODE_RESOLVER,  PL_NODE_REF_TRACK}  /* RESOLVER_TO_REFT (reserviert) */
};

static int edge_active(PL_RouteMask m, PL_Edge e)
{
    return (m & PL_ROUTE_EDGE_BIT(e)) != 0;
}

static int node_active(PL_RouteMask m, PL_Node n)
{
    return (m & PL_ROUTE_NODE_BIT(n)) != 0;
}

static void set_error(PL_RouteError* err, PL_RouteErrorCode code, PL_Edge edge)
{
    if (err != NULL) {
        err->code = code;
        err->edge = edge;
    }
}

/* Tiefensuche ueber aktive Kanten; meldet 1, wenn ein Zyklus gefunden wird. */
static int dfs_cycle(PL_RouteMask m, PL_Node n, int* color)
{
    int e;
    color[n] = 1;   /* grau: auf dem aktuellen Pfad */
    for (e = 0; e < (int)PL_EDGE_COUNT; ++e) {
        if (!edge_active(m, (PL_Edge)e))
            continue;
        if (k_edge_ends[e].from != n)
            continue;
        {
            const PL_Node to = k_edge_ends[e].to;
            if (color[to] == 1)
                return 1;
            if (color[to] == 0 && dfs_cycle(m, to, color))
                return 1;
        }
    }
    color[n] = 2;   /* schwarz: fertig */
    return 0;
}

/* Erreichbarkeit von `from` nach `to` ueber aktive Kanten (BFS-Ersatz, da der
 * Graph winzig ist). Kein Allok, feste Felder auf dem Stack. */
static int reachable(PL_RouteMask m, PL_Node from, PL_Node to)
{
    int seen[PL_NODE_COUNT];
    int frontier[PL_NODE_COUNT];
    int nf, i;
    int n;
    for (n = 0; n < (int)PL_NODE_COUNT; ++n)
        seen[n] = 0;
    nf = 0;
    frontier[nf++] = (int)from;
    seen[from] = 1;
    for (i = 0; i < nf; ++i) {
        int e;
        const PL_Node cur = (PL_Node)frontier[i];
        if (cur == to)
            return 1;
        for (e = 0; e < (int)PL_EDGE_COUNT; ++e) {
            if (!edge_active(m, (PL_Edge)e))
                continue;
            if (k_edge_ends[e].from != cur)
                continue;
            {
                const PL_Node nx = k_edge_ends[e].to;
                if (!seen[nx] && nf < (int)PL_NODE_COUNT) {
                    seen[nx] = 1;
                    frontier[nf++] = (int)nx;
                }
            }
        }
    }
    return 0;
}

PL_RouteErrorCode pl_router_validate(PL_RouteMask mask, PL_RouteError* err)
{
    int e, n;

    set_error(err, PL_ROUTE_OK, (PL_Edge)0);

    /* 1. Jede aktive Kante setzt beide Endknoten voraus. */
    for (e = 0; e < (int)PL_EDGE_COUNT; ++e) {
        if (!edge_active(mask, (PL_Edge)e))
            continue;
        if (!node_active(mask, k_edge_ends[e].from)
            || !node_active(mask, k_edge_ends[e].to)) {
            set_error(err, PL_ROUTE_ERR_ORPHAN, (PL_Edge)e);
            return PL_ROUTE_ERR_ORPHAN;
        }
    }

    /* 2. INPUT2 ist ausschliesslich Steuersignal: nur IN2_TO_DET2 zulaessig. */
    for (e = 0; e < (int)PL_EDGE_COUNT; ++e) {
        if (!edge_active(mask, (PL_Edge)e))
            continue;
        if (k_edge_ends[e].from == PL_NODE_INPUT2
            && k_edge_ends[e].to != PL_NODE_DET2) {
            set_error(err, PL_ROUTE_ERR_INPUT2_AUDIO, (PL_Edge)e);
            return PL_ROUTE_ERR_INPUT2_AUDIO;
        }
    }
    if (node_active(mask, PL_NODE_INPUT2)
        && !edge_active(mask, PL_EDGE_IN2_TO_DET2)) {
        set_error(err, PL_ROUTE_ERR_INPUT2_AUDIO, PL_EDGE_IN2_TO_DET2);
        return PL_ROUTE_ERR_INPUT2_AUDIO;
    }

    /* 3. Azyklisch. */
    {
        int color[PL_NODE_COUNT];
        for (n = 0; n < (int)PL_NODE_COUNT; ++n)
            color[n] = 0;
        for (n = 0; n < (int)PL_NODE_COUNT; ++n) {
            if (color[n] == 0 && node_active(mask, (PL_Node)n)
                && dfs_cycle(mask, (PL_Node)n, color)) {
                set_error(err, PL_ROUTE_ERR_CYCLE, PL_EDGE_RESOLVER_TO_REFT);
                return PL_ROUTE_ERR_CYCLE;
            }
        }
    }

    /* 4. Genau eine Faktorquelle auf die Engine. */
    if (edge_active(mask, PL_EDGE_RESOLVER_TO_ENGINE)) {
        const int fromRef  = edge_active(mask, PL_EDGE_REFT_TO_RESOLVER);
        const int fromMidi = edge_active(mask, PL_EDGE_MIDIIN_TO_RESOLVER);
        if (fromRef && fromMidi) {
            set_error(err, PL_ROUTE_ERR_MULTI_FACTOR,
                      PL_EDGE_MIDIIN_TO_RESOLVER);
            return PL_ROUTE_ERR_MULTI_FACTOR;
        }
    }

    /* 5. Gate nur aus einer notenfuehrenden Quelle. */
    if ((mask & PL_ROUTE_FLAG_GATE_FROM_NOTES) != 0) {
        if (!node_active(mask, PL_NODE_MIDI_IN)
            || !edge_active(mask, PL_EDGE_MIDIIN_TO_RESOLVER)) {
            set_error(err, PL_ROUTE_ERR_GATE_NOT_NOTE,
                      PL_EDGE_MIDIIN_TO_RESOLVER);
            return PL_ROUTE_ERR_GATE_NOT_NOTE;
        }
    }

    /* 6. Es muss eine Kante in die Engine fuehren. */
    {
        int intoEngine = 0;
        for (e = 0; e < (int)PL_EDGE_COUNT; ++e) {
            if (edge_active(mask, (PL_Edge)e)
                && k_edge_ends[e].to == PL_NODE_ENGINE) {
                intoEngine = 1;
                break;
            }
        }
        if (!intoEngine) {
            set_error(err, PL_ROUTE_ERR_NO_ENGINE, PL_EDGE_RESOLVER_TO_ENGINE);
            return PL_ROUTE_ERR_NO_ENGINE;
        }
    }

    /* 7. Pfad zum Ausgang muss existieren. */
    if (!reachable(mask, PL_NODE_ENGINE, PL_NODE_OUT)) {
        set_error(err, PL_ROUTE_ERR_NO_OUT, PL_EDGE_MIX_TO_OUT);
        return PL_ROUTE_ERR_NO_OUT;
    }

    return PL_ROUTE_OK;
}

PL_RouteErrorCode pl_router_plan(PL_RouteMask mask, PL_RoutePlan* plan)
{
    PL_RouteError err;
    PL_RouteErrorCode rc = pl_router_validate(mask, &err);
    int slots = 0;

    if (plan == NULL)
        return rc;

    memset(plan, 0, sizeof(*plan));
    if (rc != PL_ROUTE_OK)
        return rc;

    plan->engine_used  = node_active(mask, PL_NODE_ENGINE) ? 1 : 0;
    plan->det1_used    = node_active(mask, PL_NODE_DET1) ? 1 : 0;
    plan->det2_used    = node_active(mask, PL_NODE_DET2) ? 1 : 0;
    plan->reft_used    = node_active(mask, PL_NODE_REF_TRACK) ? 1 : 0;
    plan->midiout_used = node_active(mask, PL_NODE_MIDI_OUT) ? 1 : 0;
    plan->dry_in_mix   = edge_active(mask, PL_EDGE_IN1_TO_MIX) ? 1 : 0;
    plan->gate_from_notes =
        (mask & PL_ROUTE_FLAG_GATE_FROM_NOTES) != 0 ? 1 : 0;

    if (edge_active(mask, PL_EDGE_REFT_TO_RESOLVER))
        slots |= PL_ROUTE_SLOT_INPUT2;
    if (edge_active(mask, PL_EDGE_MIDIIN_TO_RESOLVER))
        slots |= PL_ROUTE_SLOT_MIDI;
    if (slots == 0)
        slots = PL_ROUTE_SLOT_FREE;   /* parametergetriebener FREE-Faktor */
    plan->factor_slots = slots;

    return PL_ROUTE_OK;
}

/* ------------------------------------------------------------------ */
/*                       Kanonische Altmodi                            */
/* ------------------------------------------------------------------ */

#define NODE(n) PL_ROUTE_NODE_BIT(n)
#define EDGE(e) PL_ROUTE_EDGE_BIT(e)

static PL_RouteMask legacy_free(void)
{
    return NODE(PL_NODE_INPUT1) | NODE(PL_NODE_DET1)
         | NODE(PL_NODE_ENGINE) | NODE(PL_NODE_MIX) | NODE(PL_NODE_OUT)
         | EDGE(PL_EDGE_IN1_TO_DET1) | EDGE(PL_EDGE_IN1_TO_ENGINE)
         | EDGE(PL_EDGE_ENGINE_TO_MIX) | EDGE(PL_EDGE_IN1_TO_MIX)
         | EDGE(PL_EDGE_MIX_TO_OUT);
}

static PL_RouteMask legacy_reference(void)
{
    return NODE(PL_NODE_INPUT1) | NODE(PL_NODE_INPUT2) | NODE(PL_NODE_DET1)
         | NODE(PL_NODE_DET2) | NODE(PL_NODE_REF_TRACK) | NODE(PL_NODE_RESOLVER)
         | NODE(PL_NODE_ENGINE) | NODE(PL_NODE_MIX) | NODE(PL_NODE_OUT)
         | EDGE(PL_EDGE_IN1_TO_DET1) | EDGE(PL_EDGE_IN2_TO_DET2)
         | EDGE(PL_EDGE_DET2_TO_REFT) | EDGE(PL_EDGE_REFT_TO_RESOLVER)
         | EDGE(PL_EDGE_IN1_TO_ENGINE) | EDGE(PL_EDGE_RESOLVER_TO_ENGINE)
         | EDGE(PL_EDGE_ENGINE_TO_MIX) | EDGE(PL_EDGE_IN1_TO_MIX)
         | EDGE(PL_EDGE_MIX_TO_OUT);
}

/* Basis fuer MIDI_MONO/MIDI_POLY: die Engine wird von der MIDI-Notenquelle
 * (ueber die Faktor-Kette) getrieben, das Gate kommt aus den Noten. */
static PL_RouteMask legacy_midi(int poly)
{
    PL_RouteMask m =
        NODE(PL_NODE_INPUT1) | NODE(PL_NODE_DET1) | NODE(PL_NODE_MIDI_IN)
      | NODE(PL_NODE_RESOLVER) | NODE(PL_NODE_ENGINE) | NODE(PL_NODE_MIX)
      | NODE(PL_NODE_OUT)
      | EDGE(PL_EDGE_IN1_TO_DET1) | EDGE(PL_EDGE_IN1_TO_ENGINE)
      | EDGE(PL_EDGE_MIDIIN_TO_RESOLVER) | EDGE(PL_EDGE_RESOLVER_TO_ENGINE)
      | EDGE(PL_EDGE_ENGINE_TO_MIX) | EDGE(PL_EDGE_IN1_TO_MIX)
      | EDGE(PL_EDGE_MIX_TO_OUT)
      | PL_ROUTE_FLAG_GATE_FROM_NOTES;
    if (poly)
        m |= NODE(PL_NODE_MIDI_OUT) | EDGE(PL_EDGE_DET1_TO_MIDIOUT);
    return m;
}

/* WP-81b MIDI Chord: Audio-getrieben wie FREE, aber MIDI-In liefert das
 * Akkord-Gitter. Die Engine bleibt fuer alle Harmonierollen aktiv, das Gate
 * ist offen (gate_from_notes = 0). MIDI-Out folgt der Detection von input_1. */
static PL_RouteMask legacy_chord(void)
{
    return NODE(PL_NODE_INPUT1) | NODE(PL_NODE_DET1) | NODE(PL_NODE_MIDI_IN)
         | NODE(PL_NODE_RESOLVER) | NODE(PL_NODE_ENGINE) | NODE(PL_NODE_MIX)
         | NODE(PL_NODE_OUT) | NODE(PL_NODE_MIDI_OUT)
         | EDGE(PL_EDGE_IN1_TO_DET1) | EDGE(PL_EDGE_IN1_TO_ENGINE)
         | EDGE(PL_EDGE_MIDIIN_TO_RESOLVER) | EDGE(PL_EDGE_RESOLVER_TO_ENGINE)
         | EDGE(PL_EDGE_ENGINE_TO_MIX) | EDGE(PL_EDGE_IN1_TO_MIX)
         | EDGE(PL_EDGE_MIX_TO_OUT) | EDGE(PL_EDGE_DET1_TO_MIDIOUT);
}

PL_RouteMask pl_router_legacy_mask(int pitch_source)
{
    switch (pitch_source) {
    case PL_SRC_REFERENCE:      return legacy_reference();
    case PL_SRC_MIDI_MONO:      return legacy_midi(0);
    case PL_SRC_MIDI_POLY:      return legacy_midi(1);
    case PL_SRC_HARMONY_CHORD:  return legacy_chord();
    case PL_SRC_HARMONY_SCALE:  /* WP-81a: audio-getrieben wie FREE. */
    case PL_SRC_FIXED_STACK:    /* WP-99: audio-getrieben wie FREE. */
    case PL_SRC_FREE:
    default:                    return legacy_free();
    }
}

#undef NODE
#undef EDGE
