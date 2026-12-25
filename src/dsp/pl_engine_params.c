/*
 * PitchLab - Unified Poly-Engine parameter transfer contract (WP-121 Stage 2).
 */

#include "pl_engine_params.h"

#include "pl_lpc.h"
#include "pl_multires.h"
#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"

#include <string.h>

void pl_engine_live_defaults(PL_EngineLiveParams* out)
{
    int v;
    if (out == NULL) return;

    memset(out, 0, sizeof(*out));
    out->maxVoices = 4;
    out->mixMode = PL_MIX_SUM_1_OVER_N;
    out->dryWet = 1.0f;
    out->spread = 0.35f;
    out->refMode = PL_POLY_REF_SNAP_TO_NOTE;
    out->pitchSnapPct = 100.0f;
    out->pitchPullSec = 0.0f;
    out->a4 = 440.0f;
    out->fixedReferenceNote = 69;
    out->glideMs = 80.0f;
    out->choirBassDb = 0.0f;
    out->choirAirDb = 0.0f;
    out->wetAttackSwellMs = 0.0f;
    out->detectorDriven = 0;
    out->portamentoMode = PL_PORTAMENTO_OFF;
    out->phaseLock = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    out->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    out->formantModel = 0;
    out->formantShift = 1.0;
    out->formantMix = 1.0;
    out->humAmount = 0.0f;
    out->humTimingMs = 12.0f;
    out->humDetuneCents = 10.0f;
    out->humScoop = 0.35f;
    out->humDynamics = 0.30f;
    out->humFormantSpreadPct = 0.0f;
    out->humRetriggerMs = 0.0f;
    out->humVoiceCharPct = 0.0f;
    out->lpcOrder = PL_LPC_ORDER;
    out->pitchOffsetSemis = 0.0f;
    out->velocityDepth = 0.0f;
    out->modDepthCents = 50.0f;
    out->aftertouchMode = PL_AFTERTOUCH_OFF;
    out->modWheel = 0.0f;
    out->channelPressure = 0.0f;
    out->envAttackMs = 0.0f;
    out->envDecayMs = 0.0f;
    out->envSustainPct = 100.0f;
    out->envReleaseMs = 20.0f;
    out->harmonyEnvEnabled = 0;
    out->gateOverride = PL_POLY_GATE_NEUTRAL;
    out->voiceCeiling = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        out->ovrValid[v] = 0;
        out->ovrFactor[v] = 1.0f;
        out->harmonyPan[v] = 0.0f;
    }
    out->harmonyPanActive = 0;
    out->unisonMode = PL_UNISON_OFF;
    out->unisonMonoMode = 0;
    out->multiResSplitHz = PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_engine_build_defaults(PL_EngineBuildConfig* out)
{
    if (out == NULL) return;

    memset(out, 0, sizeof(*out));
    out->fftSize = PL_POLY_FFT_SIZE;
    out->osamp = PL_POLY_OSAMP;
    out->motor = PL_VOICE_MOTOR_VOCODER;
    out->psyncWindowMs = 40;
    out->multiResShortFft = PL_MULTIRES_SHORT_AUTO;
    out->beatboxBypass = 0;
    out->formantLookahead = 0;
    out->detectorSyncMs = 0.0f;
    out->detectorSyncMode = PL_POLY_SYNC_OFF;
    out->detectorSyncAutoMs = 0.0f;
    out->syncActiveForMode = 1;
}

void pl_engine_live_atomic_init(PL_EngineLiveAtomic* dst, const PL_EngineLiveParams* src)
{
    int v;
    if (dst == NULL || src == NULL) return;

    atomic_init(&dst->maxVoices, src->maxVoices);
    atomic_init(&dst->mixMode, src->mixMode);
    atomic_init(&dst->dryWet, src->dryWet);
    atomic_init(&dst->spread, src->spread);
    atomic_init(&dst->refMode, src->refMode);
    atomic_init(&dst->pitchSnapPct, src->pitchSnapPct);
    atomic_init(&dst->pitchPullSec, src->pitchPullSec);
    atomic_init(&dst->a4, src->a4);
    atomic_init(&dst->fixedReferenceNote, src->fixedReferenceNote);
    atomic_init(&dst->glideMs, src->glideMs);
    atomic_init(&dst->choirBassDb, src->choirBassDb);
    atomic_init(&dst->choirAirDb, src->choirAirDb);
    atomic_init(&dst->wetAttackSwellMs, src->wetAttackSwellMs);
    atomic_init(&dst->detectorDriven, src->detectorDriven);
    atomic_init(&dst->portamentoMode, src->portamentoMode);
    atomic_init(&dst->phaseLock, src->phaseLock);
    atomic_init(&dst->formantMode, src->formantMode);
    atomic_init(&dst->formantModel, src->formantModel);
    atomic_init(&dst->formantShift, src->formantShift);
    atomic_init(&dst->formantMix, src->formantMix);
    atomic_init(&dst->humAmount, src->humAmount);
    atomic_init(&dst->humTimingMs, src->humTimingMs);
    atomic_init(&dst->humDetuneCents, src->humDetuneCents);
    atomic_init(&dst->humScoop, src->humScoop);
    atomic_init(&dst->humDynamics, src->humDynamics);
    atomic_init(&dst->humFormantSpreadPct, src->humFormantSpreadPct);
    atomic_init(&dst->humRetriggerMs, src->humRetriggerMs);
    atomic_init(&dst->humVoiceCharPct, src->humVoiceCharPct);
    atomic_init(&dst->lpcOrder, src->lpcOrder);
    atomic_init(&dst->pitchOffsetSemis, src->pitchOffsetSemis);
    atomic_init(&dst->velocityDepth, src->velocityDepth);
    atomic_init(&dst->modDepthCents, src->modDepthCents);
    atomic_init(&dst->aftertouchMode, src->aftertouchMode);
    atomic_init(&dst->modWheel, src->modWheel);
    atomic_init(&dst->channelPressure, src->channelPressure);
    atomic_init(&dst->envAttackMs, src->envAttackMs);
    atomic_init(&dst->envDecayMs, src->envDecayMs);
    atomic_init(&dst->envSustainPct, src->envSustainPct);
    atomic_init(&dst->envReleaseMs, src->envReleaseMs);
    atomic_init(&dst->harmonyEnvEnabled, src->harmonyEnvEnabled);
    atomic_init(&dst->gateOverride, src->gateOverride);
    atomic_init(&dst->voiceCeiling, src->voiceCeiling);
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        atomic_init(&dst->ovrValid[v], src->ovrValid[v]);
        atomic_init(&dst->ovrFactor[v], src->ovrFactor[v]);
        atomic_init(&dst->harmonyPan[v], src->harmonyPan[v]);
    }
    atomic_init(&dst->harmonyPanActive, src->harmonyPanActive);
    atomic_init(&dst->unisonMode, src->unisonMode);
    atomic_init(&dst->unisonMonoMode, src->unisonMonoMode);
    atomic_init(&dst->multiResSplitHz, src->multiResSplitHz);
}

void pl_engine_live_atomic_load(const PL_EngineLiveAtomic* src, PL_EngineLiveParams* out)
{
    int v;
    if (src == NULL || out == NULL) return;

    out->maxVoices = atomic_load_explicit(&src->maxVoices, memory_order_relaxed);
    out->mixMode = atomic_load_explicit(&src->mixMode, memory_order_relaxed);
    out->dryWet = atomic_load_explicit(&src->dryWet, memory_order_relaxed);
    out->spread = atomic_load_explicit(&src->spread, memory_order_relaxed);
    out->refMode = atomic_load_explicit(&src->refMode, memory_order_relaxed);
    out->pitchSnapPct = atomic_load_explicit(&src->pitchSnapPct, memory_order_relaxed);
    out->pitchPullSec = atomic_load_explicit(&src->pitchPullSec, memory_order_relaxed);
    out->a4 = atomic_load_explicit(&src->a4, memory_order_relaxed);
    out->fixedReferenceNote = atomic_load_explicit(&src->fixedReferenceNote, memory_order_relaxed);
    out->glideMs = atomic_load_explicit(&src->glideMs, memory_order_relaxed);
    out->choirBassDb = atomic_load_explicit(&src->choirBassDb, memory_order_relaxed);
    out->choirAirDb = atomic_load_explicit(&src->choirAirDb, memory_order_relaxed);
    out->wetAttackSwellMs = atomic_load_explicit(&src->wetAttackSwellMs, memory_order_relaxed);
    out->detectorDriven = atomic_load_explicit(&src->detectorDriven, memory_order_relaxed);
    out->portamentoMode = atomic_load_explicit(&src->portamentoMode, memory_order_relaxed);
    out->phaseLock = atomic_load_explicit(&src->phaseLock, memory_order_relaxed);
    out->formantMode = atomic_load_explicit(&src->formantMode, memory_order_relaxed);
    out->formantModel = atomic_load_explicit(&src->formantModel, memory_order_relaxed);
    out->formantShift = atomic_load_explicit(&src->formantShift, memory_order_relaxed);
    out->formantMix = atomic_load_explicit(&src->formantMix, memory_order_relaxed);
    out->humAmount = atomic_load_explicit(&src->humAmount, memory_order_relaxed);
    out->humTimingMs = atomic_load_explicit(&src->humTimingMs, memory_order_relaxed);
    out->humDetuneCents = atomic_load_explicit(&src->humDetuneCents, memory_order_relaxed);
    out->humScoop = atomic_load_explicit(&src->humScoop, memory_order_relaxed);
    out->humDynamics = atomic_load_explicit(&src->humDynamics, memory_order_relaxed);
    out->humFormantSpreadPct =
        atomic_load_explicit(&src->humFormantSpreadPct, memory_order_relaxed);
    out->humRetriggerMs = atomic_load_explicit(&src->humRetriggerMs, memory_order_relaxed);
    out->humVoiceCharPct = atomic_load_explicit(&src->humVoiceCharPct, memory_order_relaxed);
    out->lpcOrder = atomic_load_explicit(&src->lpcOrder, memory_order_relaxed);
    out->pitchOffsetSemis = atomic_load_explicit(&src->pitchOffsetSemis, memory_order_relaxed);
    out->velocityDepth = atomic_load_explicit(&src->velocityDepth, memory_order_relaxed);
    out->modDepthCents = atomic_load_explicit(&src->modDepthCents, memory_order_relaxed);
    out->aftertouchMode = atomic_load_explicit(&src->aftertouchMode, memory_order_relaxed);
    out->modWheel = atomic_load_explicit(&src->modWheel, memory_order_relaxed);
    out->channelPressure = atomic_load_explicit(&src->channelPressure, memory_order_relaxed);
    out->envAttackMs = atomic_load_explicit(&src->envAttackMs, memory_order_relaxed);
    out->envDecayMs = atomic_load_explicit(&src->envDecayMs, memory_order_relaxed);
    out->envSustainPct = atomic_load_explicit(&src->envSustainPct, memory_order_relaxed);
    out->envReleaseMs = atomic_load_explicit(&src->envReleaseMs, memory_order_relaxed);
    out->harmonyEnvEnabled = atomic_load_explicit(&src->harmonyEnvEnabled, memory_order_relaxed);
    out->gateOverride = atomic_load_explicit(&src->gateOverride, memory_order_relaxed);
    out->voiceCeiling = atomic_load_explicit(&src->voiceCeiling, memory_order_relaxed);
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        out->ovrValid[v] = atomic_load_explicit(&src->ovrValid[v], memory_order_relaxed);
        out->ovrFactor[v] = atomic_load_explicit(&src->ovrFactor[v], memory_order_relaxed);
        out->harmonyPan[v] = atomic_load_explicit(&src->harmonyPan[v], memory_order_relaxed);
    }
    out->harmonyPanActive = atomic_load_explicit(&src->harmonyPanActive, memory_order_relaxed);
    out->unisonMode = atomic_load_explicit(&src->unisonMode, memory_order_relaxed);
    out->unisonMonoMode = atomic_load_explicit(&src->unisonMonoMode, memory_order_relaxed);
    out->multiResSplitHz = atomic_load_explicit(&src->multiResSplitHz, memory_order_relaxed);
}

int pl_engine_build_equal(const PL_EngineBuildConfig* a, const PL_EngineBuildConfig* b)
{
    if (a == NULL || b == NULL) return (a == b);

    return (a->fftSize == b->fftSize && a->osamp == b->osamp && a->motor == b->motor &&
            a->psyncWindowMs == b->psyncWindowMs && a->multiResShortFft == b->multiResShortFft &&
            a->beatboxBypass == b->beatboxBypass && a->formantLookahead == b->formantLookahead &&
            a->detectorSyncMs == b->detectorSyncMs && a->detectorSyncMode == b->detectorSyncMode &&
            a->detectorSyncAutoMs == b->detectorSyncAutoMs &&
            a->syncActiveForMode == b->syncActiveForMode);
}
