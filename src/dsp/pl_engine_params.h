/*
 * PitchLab - Unified Poly-Engine parameter transfer contract (WP-121 Stage 2).
 *
 * Pure C11, zero host dependencies, zero audio-thread allocations/locks.
 * Consolidates the live and structural parameter sets shared between
 * PL_PolySwap and PL_PolyEngine so parameter mirroring has one source of truth.
 */

#ifndef PL_ENGINE_PARAMS_H_INCLUDED
#define PL_ENGINE_PARAMS_H_INCLUDED

#ifndef __cplusplus
#include <stdatomic.h>
#endif

#include "pl_voice_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/* All live, non-rebuild parameters applied to an active or freshly built
 * PL_PolyEngine. Order matches pl_poly_swap's historic apply_params(). */
typedef struct
{
    int maxVoices;
    int mixMode;
    float dryWet;
    float spread;
    int refMode;
    float pitchSnapPct;
    float pitchPullSec;
    float a4;
    int fixedReferenceNote;
    float glideMs;
    float choirBassDb;
    float choirAirDb;
    float wetAttackSwellMs;
    int detectorDriven;
    int portamentoMode;
    int phaseLock;
    int formantMode;
    int formantModel;
    double formantShift;
    double formantMix;
    float humAmount;
    float humTimingMs;
    float humDetuneCents;
    float humScoop;
    float humDynamics;
    float humFormantSpreadPct;
    float humRetriggerMs;
    float humVoiceCharPct;
    int lpcOrder;
    float pitchOffsetSemis;
    float velocityDepth;
    float modDepthCents;
    int aftertouchMode;
    float modWheel;
    float channelPressure;
    float envAttackMs;
    float envDecayMs;
    float envSustainPct;
    float envReleaseMs;
    int harmonyEnvEnabled;
    int gateOverride;
    int voiceCeiling;
    int ovrValid[PL_MAX_VOICES];
    float ovrFactor[PL_MAX_VOICES];
    int harmonyPanActive;
    float harmonyPan[PL_MAX_VOICES];
    int unisonMode;
    int unisonMonoMode;
    float multiResSplitHz;
} PL_EngineLiveParams;

#ifndef __cplusplus
/* Lock-free atomic mirror matching every field of PL_EngineLiveParams.
 * Relaxed loads/stores are synchronized externally by paramGen release/acquire. */
typedef struct
{
    _Atomic int maxVoices;
    _Atomic int mixMode;
    _Atomic float dryWet;
    _Atomic float spread;
    _Atomic int refMode;
    _Atomic float pitchSnapPct;
    _Atomic float pitchPullSec;
    _Atomic float a4;
    _Atomic int fixedReferenceNote;
    _Atomic float glideMs;
    _Atomic float choirBassDb;
    _Atomic float choirAirDb;
    _Atomic float wetAttackSwellMs;
    _Atomic int detectorDriven;
    _Atomic int portamentoMode;
    _Atomic int phaseLock;
    _Atomic int formantMode;
    _Atomic int formantModel;
    _Atomic double formantShift;
    _Atomic double formantMix;
    _Atomic float humAmount;
    _Atomic float humTimingMs;
    _Atomic float humDetuneCents;
    _Atomic float humScoop;
    _Atomic float humDynamics;
    _Atomic float humFormantSpreadPct;
    _Atomic float humRetriggerMs;
    _Atomic float humVoiceCharPct;
    _Atomic int lpcOrder;
    _Atomic float pitchOffsetSemis;
    _Atomic float velocityDepth;
    _Atomic float modDepthCents;
    _Atomic int aftertouchMode;
    _Atomic float modWheel;
    _Atomic float channelPressure;
    _Atomic float envAttackMs;
    _Atomic float envDecayMs;
    _Atomic float envSustainPct;
    _Atomic float envReleaseMs;
    _Atomic int harmonyEnvEnabled;
    _Atomic int gateOverride;
    _Atomic int voiceCeiling;
    _Atomic int ovrValid[PL_MAX_VOICES];
    _Atomic float ovrFactor[PL_MAX_VOICES];
    _Atomic int harmonyPanActive;
    _Atomic float harmonyPan[PL_MAX_VOICES];
    _Atomic int unisonMode;
    _Atomic int unisonMonoMode;
    _Atomic float multiResSplitHz;
} PL_EngineLiveAtomic;
#endif /* !__cplusplus */

/* Structural parameters that must be set before pl_poly_engine_prepare(). */
typedef struct
{
    int fftSize;
    int osamp;
    int motor;
    int psyncWindowMs;
    int multiResShortFft;
    int beatboxBypass;
    int formantLookahead;
    float detectorSyncMs;
    int detectorSyncMode;
    float detectorSyncAutoMs;
    int syncActiveForMode;
} PL_EngineBuildConfig;

void pl_engine_live_defaults(PL_EngineLiveParams* out);
void pl_engine_build_defaults(PL_EngineBuildConfig* out);

#ifndef __cplusplus
void pl_engine_live_atomic_init(PL_EngineLiveAtomic* dst, const PL_EngineLiveParams* src);
void pl_engine_live_atomic_load(const PL_EngineLiveAtomic* src, PL_EngineLiveParams* out);
#endif /* !__cplusplus */

int pl_engine_build_equal(const PL_EngineBuildConfig* a, const PL_EngineBuildConfig* b);

#ifdef __cplusplus
}
#endif

#endif /* PL_ENGINE_PARAMS_H_INCLUDED */
