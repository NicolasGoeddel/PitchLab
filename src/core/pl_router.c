/*
 * PitchLab - Router-Schnittstelle (WP-43 / P3.1), reines C11, host-neutral.
 *
 * Kompakte Zuordnungstabelle pitchSource -> PL_RoutePlan (O(1)).
 * Keine Allokation, kein Lock, kein Log.
 */
#include "pl_router.h"

#include "pl_midi_types.h"   /* PL_PitchSource */

#include <stddef.h>

static const PL_RoutePlan k_free_plan = {
    1, 1, 0, 0, 0, 1, PL_ROUTE_SLOT_FREE, 0
};
static const PL_RoutePlan k_reference_plan = {
    1, 1, 1, 1, 0, 1, PL_ROUTE_SLOT_INPUT2, 0
};
static const PL_RoutePlan k_midi_mono_plan = {
    1, 1, 0, 0, 0, 1, PL_ROUTE_SLOT_MIDI, 1
};
static const PL_RoutePlan k_midi_poly_plan = {
    1, 1, 0, 0, 1, 1, PL_ROUTE_SLOT_MIDI, 1
};
static const PL_RoutePlan k_chord_plan = {
    1, 1, 0, 0, 1, 1, PL_ROUTE_SLOT_MIDI, 0
};

void pl_router_plan_for_source(int pitch_source, PL_RoutePlan* plan)
{
    const PL_RoutePlan* src;
    if (plan == NULL)
        return;
    switch (pitch_source) {
    case PL_SRC_REFERENCE:     src = &k_reference_plan; break;
    case PL_SRC_MIDI_MONO:     src = &k_midi_mono_plan; break;
    case PL_SRC_MIDI_POLY:     src = &k_midi_poly_plan; break;
    case PL_SRC_HARMONY_CHORD: src = &k_chord_plan;     break;
    case PL_SRC_HARMONY_SCALE:
    case PL_SRC_FIXED_STACK:
    case PL_SRC_FREE:
    default:                   src = &k_free_plan;      break;
    }
    *plan = *src;
}
