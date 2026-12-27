/*
 * PitchLab - Poly-Swap: parameter mirrors, structural config & note forwarding
 * (WP-121 Stage 2 split from monolithic pl_poly_swap.c).
 */

#include "pl_poly_swap_internal.h"

/* Atomare Spiegel-Setter mit Change-Erkennung: nur bei echter Aenderung wird
 * paramGen erhoeht (Steady-State bleibt 1 atomarer Load). */
int pl_ps_param_store_i(PL_PolySwap* s, _Atomic int* p, int v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

int pl_ps_param_store_f(PL_PolySwap* s, _Atomic float* p, float v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

int pl_ps_param_store_d(PL_PolySwap* s, _Atomic double* p, double v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

void pl_ps_param_commit(PL_PolySwap* s, int changed)
{
    if (changed)
        atomic_fetch_add_explicit(&s->paramGen, 1u, memory_order_release);
}


void pl_ps_apply_params(PL_PolySwap* s, PL_PolyEngine* e)
{
    PL_EngineLiveParams snap;
    if (s == NULL || e == NULL)
        return;
    pl_engine_live_atomic_load(&s->liveMirror, &snap);
    pl_poly_engine_apply_live_params(e, &snap);
}

/* Parameter-Sync im Audio-Thread: wendet die Spiegel nur an, wenn sich seit
 * dem letzten Sync die Generation geaendert hat (oder force gesetzt ist). */
void pl_ps_sync_params(PL_PolySwap* s, PL_PolyEngine* e,
                             uint32_t* seenGen, int force)
{
    uint32_t gen;
    if (s == NULL || e == NULL)
        return;
    gen = atomic_load_explicit(&s->paramGen, memory_order_acquire);
    if (!force && gen == *seenGen)
        return;
    pl_ps_apply_params(s, e);
    *seenGen = gen;
}


/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_set_max_voices(PL_PolySwap* s, int maxVoices)
{
    if (s == NULL) return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.maxVoices, maxVoices));
}

void pl_poly_swap_set_mix_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.mixMode, mode));
}

void pl_poly_swap_set_dry_wet(PL_PolySwap* s, float wet01)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.dryWet, wet01));
}

void pl_poly_swap_set_spread(PL_PolySwap* s, float spread01)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.spread, spread01));
}

void pl_poly_swap_set_reference(PL_PolySwap* s, int refMode)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.refMode, refMode));
}

/* WP-118: Unified Pitch Snap (0..100 %) / Pitch Pull (0..4 s), live-atomar
 * wie Wet Attack Swell: Spiegel fuer Rebuilds, sofort an aktive Engine. */
void pl_poly_swap_set_pitch_snap(PL_PolySwap* s, float snapPct)
{
    if (s == NULL) return;
    if (!isfinite(snapPct)) snapPct = 100.0f;
    if (snapPct < 0.0f) snapPct = 0.0f;
    if (snapPct > 100.0f) snapPct = 100.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.pitchSnapPct, snapPct));
}

float pl_poly_swap_get_pitch_snap(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.pitchSnapPct)
                       : 100.0f;
}

void pl_poly_swap_set_pitch_pull(PL_PolySwap* s, float pullSec)
{
    if (s == NULL) return;
    if (!isfinite(pullSec)) pullSec = 0.0f;
    if (pullSec < 0.0f) pullSec = 0.0f;
    if (pullSec > 4.0f) pullSec = 4.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.pitchPullSec, pullSec));
}

float pl_poly_swap_get_pitch_pull(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.pitchPullSec)
                       : 0.0f;
}

void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.a4, a4Hz));
}

void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note)
{
    if (s == NULL) return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.fixedReferenceNote, note));
}

void pl_poly_swap_set_detected_f0_ex(PL_PolySwap* s, float f0,
                                     int voiced, int onset)
{
    int vFlag;
    if (s == NULL) return;
    vFlag = voiced ? 1 : 0;
    PL_POLY_STORE_RLX(&s->detF0, f0);
    PL_POLY_STORE_RLX(&s->detVoiced, vFlag);
    /* Detected-f0 ist ein Audio-Thread-Trigger (kein Fremd-Thread-Setter);
     * der pending-Slot wird nie beruehrt. Neue Engines erben den Spiegel
     * beim Build/bei der Aktivierung. */
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_set_detected_f0_ex(a, f0, vFlag, onset);
    }
}

void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced)
{
    pl_poly_swap_set_detected_f0_ex(s, f0, voiced, 0);
}

void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.glideMs, ms));
}

/* --- WP-92: Choir Tone & Portamento --------------------------------------- */

void pl_poly_swap_set_choir_bass_db(PL_PolySwap* s, float db)
{
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.choirBassDb, db));
}

float pl_poly_swap_get_choir_bass_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.choirBassDb)
                       : 0.0f;
}

void pl_poly_swap_set_choir_air_db(PL_PolySwap* s, float db)
{
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.choirAirDb, db));
}

float pl_poly_swap_get_choir_air_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.choirAirDb)
                       : 0.0f;
}

void pl_poly_swap_set_portamento_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.portamentoMode, mode));
}

int pl_poly_swap_get_portamento_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.portamentoMode)
        : PL_PORTAMENTO_OFF;
}

/* WP-100: Unison-Betriebsart spiegeln und an die aktive Engine weiterreichen. */
void pl_poly_swap_set_unison_mode(PL_PolySwap* s, int mode, int monoMode)
{
    int changed;
    if (s == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    changed = pl_ps_param_store_i(s, &s->liveMirror.unisonMode, mode);
    changed |= pl_ps_param_store_i(s, &s->liveMirror.unisonMonoMode, (monoMode != 0) ? 1 : 0);
    pl_ps_param_commit(s, changed);
}

int pl_poly_swap_get_unison_mode(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.unisonMode)
                       : PL_UNISON_OFF;
}

/* Noten-/Clone-Spiegel fuer den Reconfigure-Neuaufbau. Nur im Unison-Betrieb
 * benutzt; in Off (1x) bleibt exakt das bisherige Spiegelverhalten. */
void pl_ps_sync_voice_mirror(PL_PolySwap* s, const PL_PolyEngine* a)
{
    int v;
    if (s == NULL || a == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        int note = -1, clone = 0;
        if (pl_poly_engine_voice_state(a, v) == PL_VOICE_ACTIVE
            || pl_poly_engine_voice_state(a, v) == PL_VOICE_PRIMING) {
            note = pl_poly_engine_voice_note(a, v);
            clone = pl_poly_engine_voice_is_clone(a, v);
        }
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceIsClone[v], clone,
                              memory_order_relaxed);
    }
}

void pl_poly_swap_set_formant_shift(PL_PolySwap* s, double ratio)
{
    if (s == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    pl_ps_param_commit(s, pl_ps_param_store_d(s, &s->liveMirror.formantShift, ratio));
}

void pl_poly_swap_set_formant_mix(PL_PolySwap* s, double mix)
{
    if (s == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    pl_ps_param_commit(s, pl_ps_param_store_d(s, &s->liveMirror.formantMix, mix));
}

double pl_poly_swap_get_formant_mix(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.formantMix);
}

/* --- WP-82/WP-99c: Voice-Humanizing --------------------------------------- */

void pl_poly_swap_set_humanize(PL_PolySwap* s, const PL_HumanizeParams* p)
{
    int changed = 0;
    if (s == NULL || p == NULL)
        return;
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humAmount, p->amount);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humTimingMs, p->timingMs);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humDetuneCents, p->detuneCents);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humScoop, p->scoop);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humDynamics, p->dynamics);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humFormantSpreadPct,
                             p->formantSpreadPct);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humRetriggerMs, p->retriggerMs);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.humVoiceCharPct,
                             p->voiceCharacterPct);
    pl_ps_param_commit(s, changed);
}

void pl_poly_swap_get_humanize_telemetry(const PL_PolySwap* s,
                                         float* outCents8,
                                         float* outDelayMs8,
                                         float* outFormantPct,
                                         float* outGain)
{
    pl_ps_diag_get_humanize(s, outCents8, outDelayMs8, outFormantPct,
                                outGain);
}

void pl_poly_swap_set_formant_model(PL_PolySwap* s, int modelIndex)
{
    if (s == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.formantModel, modelIndex));
}

int pl_poly_swap_get_formant_model(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.formantModel) : 0;
}

/* WP-62-Rest: LPC-Ordnung. Atomarer Spiegel; neu gebaute Engines erben den
 * Wert, die aktive Engine bekommt ihn sofort (nur Schleifengrenzen). */
void pl_poly_swap_set_lpc_order(PL_PolySwap* s, int order)
{
    if (s == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.lpcOrder, order));
}

int pl_poly_swap_get_lpc_order(const PL_PolySwap* s)
{
    if (s == NULL)
        return PL_LPC_ORDER;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.lpcOrder);
}

double pl_poly_swap_get_formant_shift(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.formantShift);
}

void pl_poly_swap_set_formant_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.formantMode, mode));
}

void pl_poly_swap_set_phase_lock_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.phaseLock, mode));
}

void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones)
{
    if (s == NULL) return;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.pitchOffsetSemis, semitones));
}

void pl_poly_swap_set_velocity_depth(PL_PolySwap* s, float depth01)
{
    if (s == NULL) return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.velocityDepth, depth01));
}

void pl_poly_swap_set_mod_depth_cents(PL_PolySwap* s, float cents)
{
    if (s == NULL) return;
    if (!isfinite(cents) || cents < 0.0f) cents = 0.0f;
    if (cents > 200.0f) cents = 200.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.modDepthCents, cents));
}

void pl_poly_swap_set_aftertouch_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.aftertouchMode, mode));
}

void pl_poly_swap_set_mod_wheel(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.modWheel, val01));
}

void pl_poly_swap_set_channel_pressure(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.channelPressure, val01));
}

void pl_poly_swap_set_poly_aftertouch(PL_PolySwap* s, int note, float val01)
{
    if (s == NULL) return;
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_poly_aftertouch(a, note, val01); }
}

void pl_poly_swap_set_env_adsr(PL_PolySwap* s, float attackMs, float decayMs,
                               float sustainPct, float releaseMs)
{
    int changed = 0;
    if (s == NULL)
        return;
    if (!isfinite(attackMs) || attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (!isfinite(decayMs) || decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (!isfinite(sustainPct) || sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (!isfinite(releaseMs) || releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;
    changed |= pl_ps_param_store_f(s, &s->liveMirror.envAttackMs, attackMs);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.envDecayMs, decayMs);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.envSustainPct, sustainPct);
    changed |= pl_ps_param_store_f(s, &s->liveMirror.envReleaseMs, releaseMs);
    pl_ps_param_commit(s, changed);
}

void pl_poly_swap_set_harmony_env_enabled(PL_PolySwap* s, int enabled)
{
    if (s == NULL)
        return;
    enabled = enabled ? 1 : 0;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.harmonyEnvEnabled, enabled));
}

void pl_poly_swap_retrigger_harmony_slots(PL_PolySwap* s, uint16_t slotMask)
{
    PL_PolyEngine* a;
    if (s == NULL || slotMask == 0u)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_retrigger_harmony_slots(a, slotMask);
    }
}

void pl_poly_swap_set_dry_override(PL_PolySwap* s, const float* dryMono,
                                   int nSamples)
{
    if (s == NULL)
        return;
    if (dryMono == NULL || nSamples <= 0) {
        s->dryOverride = NULL;
        s->dryOverrideLen = 0;
    } else {
        s->dryOverride = dryMono;
        s->dryOverrideLen = nSamples;
    }
}

void pl_poly_swap_set_gate_override(PL_PolySwap* s, int wish)
{
    if (s == NULL) return;
    if (wish != PL_POLY_GATE_FORCE_OPEN && wish != PL_POLY_GATE_FORCE_CLOSED
        && wish != PL_POLY_GATE_FROM_VOICED)
        wish = PL_POLY_GATE_NEUTRAL;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.gateOverride, wish));
}

void pl_poly_swap_set_voice_ceiling(PL_PolySwap* s, int ceiling)
{
    if (s == NULL) return;
    if (ceiling < 0) ceiling = 0;
    if (ceiling > PL_MAX_VOICES) ceiling = PL_MAX_VOICES;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.voiceCeiling, ceiling));
}

/* WP-46 Schritt 5: nur der atomare Spiegel. Die aktive Engine wird zu Beginn
 * von pl_poly_swap_process() im Audio-Thread versorgt (kein Schreibzugriff
 * aus dem Control-Thread auf Engine-Felder). */
void pl_poly_swap_set_voice_factor_override(PL_PolySwap* s, int voice,
                                            float factor, int valid)
{
    int changed;
    if (s == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    if (!valid || !isfinite(factor) || factor <= 0.0f) {
        valid  = 0;
        factor = 1.0f;
    }
    changed = pl_ps_param_store_f(s, &s->liveMirror.ovrFactor[voice], factor);
    changed |= pl_ps_param_store_i(s, &s->liveMirror.ovrValid[voice], valid);
    pl_ps_param_commit(s, changed);
}

void pl_poly_swap_set_harmony_voices(PL_PolySwap* s, int nVoices,
                                     const int* targetNotes,
                                     const float* factors)
{
    PL_PolyEngine* a;
    int v, maxV;
    int changed = 0;

    if (s == NULL)
        return;
    if (targetNotes == NULL || factors == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    maxV = PL_POLY_LOAD_RLX(&s->liveMirror.maxVoices);
    if (maxV > PL_MAX_VOICES) maxV = PL_MAX_VOICES;
    if (nVoices > maxV)
        nVoices = maxV;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (v < nVoices) {
            const float f = factors[v];
            const int note = (targetNotes[v] >= 0 && targetNotes[v] <= 127)
                           ? targetNotes[v] : -1;
            changed |= pl_ps_param_store_f(s, &s->liveMirror.ovrFactor[v], f);
            changed |= pl_ps_param_store_i(s, &s->liveMirror.ovrValid[v], 1);
            changed |= pl_ps_param_store_i(s, &s->voiceNote[v], note);
            changed |= pl_ps_param_store_i(s, &s->voiceVelocity[v], 127);
        } else {
            changed |= pl_ps_param_store_f(s, &s->liveMirror.ovrFactor[v], 1.0f);
            changed |= pl_ps_param_store_i(s, &s->liveMirror.ovrValid[v], 0);
            changed |= pl_ps_param_store_i(s, &s->voiceNote[v], -1);
            changed |= pl_ps_param_store_i(s, &s->voiceVelocity[v], 127);
        }
    }
    pl_ps_param_commit(s, changed);

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_set_harmony_voices(a, nVoices, targetNotes, factors);
        pl_ps_diag_publish(s);
    }
}

void pl_poly_swap_clear_harmony_voices(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        changed |= pl_ps_param_store_f(s, &s->liveMirror.ovrFactor[v], 1.0f);
        changed |= pl_ps_param_store_i(s, &s->liveMirror.ovrValid[v], 0);
        changed |= pl_ps_param_store_i(s, &s->voiceNote[v], -1);
        changed |= pl_ps_param_store_i(s, &s->voiceVelocity[v], 127);
        changed |= pl_ps_param_store_f(s, &s->liveMirror.harmonyPan[v], 0.0f);
    }
    changed |= pl_ps_param_store_i(s, &s->liveMirror.harmonyPanActive, 0);
    pl_ps_param_commit(s, changed);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_clear_harmony_voices(a);
        pl_poly_engine_clear_harmony_pans(a);
        pl_ps_diag_publish(s);
    }
}

void pl_poly_swap_set_harmony_pans(PL_PolySwap* s, int nVoices,
                                   const float* pans)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    if (pans == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    if (nVoices > PL_MAX_VOICES)
        nVoices = PL_MAX_VOICES;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float p = (v < nVoices) ? pans[v] : 0.0f;
        if (!isfinite(p))
            p = 0.0f;
        if (p < -1.0f) p = -1.0f;
        if (p >  1.0f) p =  1.0f;
        changed |= pl_ps_param_store_f(s, &s->liveMirror.harmonyPan[v], p);
    }
    changed |= pl_ps_param_store_i(s, &s->liveMirror.harmonyPanActive,
                             (nVoices > 0) ? 1 : 0);
    pl_ps_param_commit(s, changed);

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        if (nVoices > 0)
            pl_poly_engine_set_harmony_pans(a, nVoices, pans);
        else
            pl_poly_engine_clear_harmony_pans(a);
    }
}

void pl_poly_swap_clear_harmony_pans(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        changed |= pl_ps_param_store_f(s, &s->liveMirror.harmonyPan[v], 0.0f);
    changed |= pl_ps_param_store_i(s, &s->liveMirror.harmonyPanActive, 0);
    pl_ps_param_commit(s, changed);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_clear_harmony_pans(a);
    }
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity)
{
    int v;
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        v = (a != NULL)
            ? pl_poly_engine_note_on(a, note, velocity) : -1;
    }
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
}

int pl_poly_swap_note_takeover_vel(PL_PolySwap* s, int note, int velocity)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return -1;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return -1;
    pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
    v = pl_poly_engine_note_takeover_vel(a, note, velocity);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
    return v;
}

int pl_poly_swap_note_takeover(PL_PolySwap* s, int note)
{
    return pl_poly_swap_note_takeover_vel(s, note, 127);
}

void pl_poly_swap_note_off(PL_PolySwap* s, int note)
{
    int v;
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_note_off(a, note);
        }
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note) {
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
        }
    }
    pl_ps_diag_publish(s);
}

void pl_poly_swap_all_notes_off(PL_PolySwap* s)
{
    int v;
    if (s == NULL)
        return;
    PL_POLY_STORE_RLX(&s->liveMirror.channelPressure, 0.0f);
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_all_notes_off(a);
        }
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
}

int pl_poly_swap_note_on_expr(PL_PolySwap* s, int note, int velocity, int channel, int32_t noteId,
                              float initTuneSemis)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL) return -1;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (channel == 0 && noteId == 0 && initTuneSemis == 0.0f) {
        if (a != NULL) pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        v = (a != NULL) ? pl_poly_engine_note_on(a, note, velocity) : -1;
        if (v >= 0 && v < PL_MAX_VOICES) {
            atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
        }
        pl_ps_diag_publish(s);
        return v;
    }
    if (a == NULL) return -1;
    pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
    v = pl_poly_engine_note_on_expr(a, note, velocity, channel, noteId, initTuneSemis);
    if (s->fading != NULL)
        pl_poly_engine_note_on_expr(s->fading, note, velocity, channel, noteId, initTuneSemis);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
    return v;
}

void pl_poly_swap_note_off_expr(PL_PolySwap* s, int note, int channel, int32_t noteId)
{
    PL_PolyEngine* a;
    if (s == NULL) return;
    if (channel == 0 && noteId == 0) {
        pl_poly_swap_note_off(s, note);
        return;
    }
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_note_off_expr(a, note, channel, noteId);
    }
    if (s->fading != NULL) pl_poly_engine_note_off_expr(s->fading, note, channel, noteId);
    if (noteId > 0) {
        int v;
        for (v = 0; v < PL_MAX_VOICES; v++) {
            if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note) {
                atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
                atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
            }
        }
    }
    pl_ps_diag_publish(s);
}

void pl_poly_swap_set_voice_tuning_expr(PL_PolySwap* s, int note, int channel, int32_t noteId,
                                        float tuneSemis, int snapNow)
{
    PL_PolyEngine* a;
    if (s == NULL) return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_set_voice_tuning_expr(a, note, channel, noteId, tuneSemis, snapNow);
    }
    if (s->fading != NULL)
        pl_poly_engine_set_voice_tuning_expr(s->fading, note, channel, noteId, tuneSemis, snapNow);
}

void pl_poly_swap_set_voice_pressure_expr(PL_PolySwap* s, int note, int channel, int32_t noteId,
                                          float pressure01)
{
    PL_PolyEngine* a;
    if (s == NULL) return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_set_voice_pressure_expr(a, note, channel, noteId, pressure01);
    }
    if (s->fading != NULL)
        pl_poly_engine_set_voice_pressure_expr(s->fading, note, channel, noteId, pressure01);
}

void pl_poly_swap_hold_note(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return;
    pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
    v = pl_poly_engine_hold_note(a, note);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
}

void pl_poly_swap_release_hold(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_release_hold(a, note);
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note)
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
    }
    pl_ps_diag_publish(s);
}

void pl_poly_swap_snap_factors(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            /* Der Snap muss den aktuellen Override-Spiegel sehen. */
            pl_ps_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_snap_factors(a);
        }
    }
}


void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp)
{
    if (s == NULL)
        return;
    fftSize = pl_ps_clamp_fft(fftSize);
    osamp   = pl_ps_clamp_osamp(osamp);

    /* Unveraenderter Wunsch: nichts tun (kein redundanter Build, entspricht dem
     * frueheren Early-Return bei gleicher Konfiguration). */
    if (atomic_load_explicit(&s->desiredFft, memory_order_relaxed) == fftSize
        && atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed) == osamp)
        return;

    /* Ausschliesslich den Wunsch hinterlegen. Kein Build, keine Entscheidung
     * anhand von s->fftSize. Die Reihenfolge (erst Werte, dann Seq mit Release)
     * stellt sicher, dass der Service mit dem neuen Seq auch die neuen Werte
     * sieht. Mehrere Aufrufe in kurzer Folge koalescieren; der zuletzt
     * gesetzte Wert gewinnt. */
    atomic_store_explicit(&s->desiredFft, fftSize, memory_order_relaxed);
    atomic_store_explicit(&s->desiredOsamp, osamp, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_motor(PL_PolySwap* s, int motor)
{
    if (s == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed) == motor)
        return;
    atomic_store_explicit(&s->desiredMotor, motor, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_psync_window_ms(PL_PolySwap* s, int windowMs)
{
    if (s == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    if (atomic_load_explicit(&s->psyncWindowMs, memory_order_relaxed)
            == windowMs)
        return;
    atomic_store_explicit(&s->psyncWindowMs, windowMs, memory_order_relaxed);
    /* Fensterobergrenze bestimmt FFT-Groesse/Latenz -> Reconfigure-Wunsch. */
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

/* WP-96 Teil A: Detector Sync ist eine LATENZAENDERUNG und daher ein
 * Reconfigure-Wunsch (kein Live-Setter). Der Service baut die neue Engine mit
 * dem neuen syncDelaySamples; gemeldet wird die neue Latenz erst nach dem
 * Priming/Crossfade (pl_poly_swap_get_latency liest die AKTIVE Engine). */
void pl_poly_swap_set_detector_sync_ms(PL_PolySwap* s, float syncMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(syncMs) || syncMs < 0.0f)
        syncMs = 0.0f;
    if (syncMs > PL_POLY_SYNC_MAX_MS)
        syncMs = PL_POLY_SYNC_MAX_MS;
    if (syncMs <= 0.5f)
        syncMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncMs, memory_order_relaxed);
    if (fabsf(syncMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncMs, syncMs, memory_order_relaxed);
    /* WP-96b: Der Manual-Regler wirkt nur im Modus MANUAL. In OFF/AUTO nie
     * einen Rebuild ausloesen. */
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_MANUAL)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Betriebsart wechseln. Der Modus bestimmt, ob und welches Ziel
 * wirkt; jede Aenderung kann die wirksame Latenz aendern -> Rebuild. */
void pl_poly_swap_set_detector_sync_mode(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < PL_POLY_SYNC_OFF)
        mode = PL_POLY_SYNC_OFF;
    if (mode > PL_POLY_SYNC_MANUAL)
        mode = PL_POLY_SYNC_MANUAL;
    old = atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->detectorSyncMode, mode, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_detector_sync_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMode,
                               memory_order_relaxed)
        : PL_POLY_SYNC_OFF;
}

/* WP-96b: Automatisches Ziel. Rebuild nur im AUTO-Modus und nur bei echter
 * Aenderung (> 0.25 ms); reine Profil-/Pitch-Min-Wechsel in OFF/MANUAL bleiben
 * damit rebuild-frei. */
void pl_poly_swap_set_detector_sync_auto_ms(PL_PolySwap* s, float autoMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(autoMs) || autoMs < 0.0f)
        autoMs = 0.0f;
    if (autoMs > PL_POLY_SYNC_MAX_MS)
        autoMs = PL_POLY_SYNC_MAX_MS;
    if (autoMs <= 0.5f)
        autoMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncAutoMs, memory_order_relaxed);
    if (fabsf(autoMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncAutoMs, autoMs, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_AUTO)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_auto_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncAutoMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Freigabe fuer den aktiven Modus. Nur ein Wechsel ausserhalb von OFF
 * lohnt einen Rebuild; in OFF ist die Verzoegerung ohnehin 0. */
void pl_poly_swap_set_sync_active_for_mode(PL_PolySwap* s, int active)
{
    int old;
    if (s == NULL)
        return;
    active = active ? 1 : 0;
    old = atomic_load_explicit(&s->syncActiveForMode, memory_order_relaxed);
    if (old == active)
        return;
    atomic_store_explicit(&s->syncActiveForMode, active, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        != PL_POLY_SYNC_OFF)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_sync_active_for_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->syncActiveForMode,
                               memory_order_relaxed)
        : 1;
}

/* WP-96 Teil B: Wet Attack Swell ist live-atomar (kein Rebuild, keine Latenz).
 * Der Spiegel wird von jeder neu gebauten Engine geerbt; die aktive Engine
 * erhaelt den Wert sofort. */
void pl_poly_swap_set_wet_attack_swell_ms(PL_PolySwap* s, float swellMs)
{
    if (s == NULL)
        return;
    if (!isfinite(swellMs) || swellMs < 0.0f)
        swellMs = 0.0f;
    if (swellMs > PL_POLY_SWELL_MAX_MS)
        swellMs = PL_POLY_SWELL_MAX_MS;
    if (swellMs <= 0.5f)
        swellMs = 0.0f;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.wetAttackSwellMs, swellMs));
}

float pl_poly_swap_get_wet_attack_swell_ms(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.wetAttackSwellMs)
                       : 0.0f;
}

void pl_poly_swap_set_detector_driven(PL_PolySwap* s, int driven)
{
    if (s == NULL)
        return;
    driven = driven ? 1 : 0;
    pl_ps_param_commit(s, pl_ps_param_store_i(s, &s->liveMirror.detectorDriven, driven));
}

void pl_poly_swap_set_multires_short_fft(PL_PolySwap* s, int shortChoice)
{
    if (s == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    if (atomic_load_explicit(&s->multiResShortFft, memory_order_relaxed)
            == shortChoice)
        return;
    atomic_store_explicit(&s->multiResShortFft, shortChoice, memory_order_relaxed);
    /* Rebuild nur ausloesen, wenn Multi-Res aktiv bzw. gewuenscht ist. */
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed)
            == PL_VOICE_MOTOR_MULTIRES)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_multires_short_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->multiResShortFft,
                               memory_order_relaxed)
        : PL_MULTIRES_SHORT_AUTO;
}

void pl_poly_swap_set_multires_split_hz(PL_PolySwap* s, float splitHz)
{
    float clamped;
    if (s == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;
    pl_ps_param_commit(s, pl_ps_param_store_f(s, &s->liveMirror.multiResSplitHz, clamped));
}

float pl_poly_swap_get_multires_split_hz(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->liveMirror.multiResSplitHz)
        : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_poly_swap_set_beatbox_bypass(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > 1 + pl_beatbox_sep_model_count())
        mode = 1 + pl_beatbox_sep_model_count();
    old = atomic_load_explicit(&s->beatboxBypass, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->beatboxBypass, mode, memory_order_relaxed);
    /* Struktureller Umbau (Latenz 0 <-> +1024) NUR beim Wechsel zwischen
     * Aus (0) und An (>=1). Nativ <-> NN-Modelle laufen live im Audio-Thread
     * ueber pl_poly_engine_set_beatbox_bypass (kein Rebuild, keine Latenz). */
    if ((old == 0) != (mode == 0))
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_beatbox_bypass(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeBeatboxBypass,
                               memory_order_acquire)
        : 0;
}

void pl_poly_swap_set_formant_lookahead(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    int old;
    if (s == NULL)
        return;
    old = atomic_load_explicit(&s->formantLookahead, memory_order_relaxed);
    if (old == on)
        return;
    atomic_store_explicit(&s->formantLookahead, on, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_formant_lookahead(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(
              &((PL_PolySwap*)s)->activeFormantLookahead,
              memory_order_acquire)
        : 0;
}

