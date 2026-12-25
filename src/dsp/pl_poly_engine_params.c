/*
 * PitchLab - Poly-Engine: parameter setters, getters & bulk apply
 * (WP-121 Stage 2 split from monolithic pl_poly_engine.c).
 */

#include "pl_poly_engine_internal.h"

/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_engine_set_max_voices(PL_PolyEngine* eng, int maxVoices)
{
    if (eng != NULL)
        pl_voice_pool_set_max_voices(eng->pool, maxVoices);
}

void pl_poly_engine_set_mix_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    PL_ATOMIC_STORE_RLX(&eng->mixMode, mode);
}

void pl_poly_engine_set_dry_wet(PL_PolyEngine* eng, float wet01)
{
    if (eng == NULL)
        return;
    if (wet01 < 0.0f) wet01 = 0.0f;
    if (wet01 > 1.0f) wet01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->dryWet, wet01);
    /* Zentrale Mischung (WP-26/S5b): die Engine-eigene Mischung entfaellt,
     * PL_Mix uebernimmt Dry/Wet (thread-safe, nur atomares Ziel). */
    if (eng->mix != NULL)
        pl_mix_set_dry_wet(eng->mix, wet01);
}

void pl_poly_engine_set_spread(PL_PolyEngine* eng, float spread01)
{
    if (eng == NULL)
        return;
    if (spread01 < 0.0f) spread01 = 0.0f;
    if (spread01 > 1.0f) spread01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->spread, spread01);
    pl_voice_pool_set_spread(eng->pool, spread01);
}

void pl_poly_engine_set_reference(PL_PolyEngine* eng, int refMode)
{
    if (eng != NULL)
        PL_ATOMIC_STORE_RLX(&eng->refMode, refMode);
}

/* WP-118: Unified Pitch Snap (0..100 %) / Pitch Pull (0..4 s). Clamp und
 * Non-finite-Fallback; atomar, allokations-/lockfrei. */
void pl_poly_engine_set_pitch_snap(PL_PolyEngine* eng, float snapPct)
{
    if (eng == NULL)
        return;
    if (!isfinite(snapPct))
        snapPct = 100.0f;
    if (snapPct < 0.0f) snapPct = 0.0f;
    if (snapPct > 100.0f) snapPct = 100.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchSnapPct, snapPct);
}

float pl_poly_engine_get_pitch_snap(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->pitchSnapPct) : 100.0f;
}

void pl_poly_engine_set_pitch_pull(PL_PolyEngine* eng, float pullSec)
{
    if (eng == NULL)
        return;
    if (!isfinite(pullSec))
        pullSec = 0.0f;
    if (pullSec < 0.0f) pullSec = 0.0f;
    if (pullSec > 4.0f) pullSec = 4.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchPullSec, pullSec);
}

float pl_poly_engine_get_pitch_pull(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->pitchPullSec) : 0.0f;
}

void pl_poly_engine_set_a4(PL_PolyEngine* eng, float a4Hz)
{
    if (eng != NULL && a4Hz > 0.0f)
        eng->a4 = a4Hz;
}

void pl_poly_engine_set_fixed_reference_note(PL_PolyEngine* eng, int note)
{
    if (eng == NULL)
        return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    eng->fixedReferenceNote = note;
}

void pl_poly_engine_set_detected_f0_ex(PL_PolyEngine* eng, float f0,
                                       int voiced, int onset)
{
    if (eng == NULL)
        return;

    eng->detSeen = 1;

    /* WP-96 Teil B: Uebergaenge fuer die Wet-Attack-Swell-Huellkurve
     * beobachten (nur Zustandsbits, keine Audio-Arithmetik hier).
     *  - Rueckkehr zu voiced: 12-ms-Grain-Flush (verdeckt WSOLA-Kornwechsel).
     *  - expliziter Onset: Pluck-Hold vorbereiten und den Flush setzen;
     *    `swellGotOnset` unterdrueckt die Pluck-Erkennung im selben Block. */
    {
        const int vNow = (voiced && isfinite(f0) && f0 > 0.0f) ? 1 : 0;
        if (vNow) {
            if (eng->swellPrevVoiced == 0)
                eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);
            if (onset != 0) {
                eng->swellPluckLeft = 0;
                eng->swellFlushLeft = (int)(0.012 * eng->sampleRate);
                eng->swellGotOnset = 1;
            }
        }
        eng->swellPrevVoiced = vNow;
    }

    /* Unvoiced / ungueltig: letzten Zustand halten (kein Clamp-Faktor).
     * Nach einer echten Pause (genug unvoiced-Frames) verfaellt die gemerkte
     * Tonhoehe, damit der naechste Attack nicht gegen eine veraltete
     * Vor-Pausen-Tonhoehe geprueft wird (Fix: Attack-Bug bei Oktavsprung). */
    if (!voiced || !isfinite(f0) || f0 <= 0.0f) {
        eng->unvoicedRun++;
        if (eng->unvoicedRun >= PL_POLY_UNVOICED_RESET_FRAMES) {
            eng->heldDetValid = 0;
            eng->heldDetF0 = 0.0f;
        }
        eng->detVoiced = 0;
        eng->detF0 = 0.0f;
        eng->detOctPend = 0;
        eng->periodSnap = 0;
        return;
    }

    /* Voiced: laufende Pause ist beendet. */
    eng->unvoicedRun = 0;

    if (onset != 0) {
        /* WP-118: Onset verankert den Pitch-Snap-Tracker beim naechsten Block. */
        eng->snapOnsetPending = 1;
        /* Expliziter Attack-/Pluck-Onset vom Detektor: Oktavschutz umgehen
         * und sowohl Faktor als auch PSOLA-Periode sofort snappen.
         * WP-99e: Die frueheren WP-82/WP-82b-Humanize-Trigger sind hier
         * ENTFERNT. Sie ignorierten `humRetriggerMs` und loesten bei jedem
         * gesungenen Attack einen Onset-Scoop aus, obwohl
         * "Attack Retrigger = Off" gewaehlt war. Humanize-Trigger entstehen
         * jetzt ausschliesslich bei MIDI-Note-On, Harmonie-Zielwechsel und
         * (bei humRetriggerMs > 0.5f) im universellen Retrigger-Pfad. */
        eng->detOctPend = 0;
        eng->attackSnap = 1;
        eng->periodSnap = 1;
    } else {
        /* Oktav-/Ausreisser-Schutz: Sprung > ~1 Oktave erst nach mehreren
         * Frames uebernehmen. Ein einzelner Falsch-Frame aendert den Faktor so
         * nicht (A4-Kriterium). */
        if (eng->heldDetValid && eng->heldDetF0 > 0.0f) {
            double semis = 12.0 * log2((double)f0 / (double)eng->heldDetF0);
            if (fabs(semis) > (double)PL_POLY_OCTAVE_JUMP_SEMIS) {
                eng->detOctPend++;
                if (eng->detOctPend < PL_POLY_JUMP_CONFIRM_FRAMES) {
                    return; /* verwerfen, bisherige f0 bleibt aktiv */
                }
            }
        }

        /* Uebergang unvoiced -> voiced (Attack): naechster Block setzt die
         * Faktoren und die PSOLA-Periode sofort (Snap). */
        if (!eng->detVoiced) {
            eng->attackSnap = 1;
            eng->periodSnap = 1;
        }
    }

    eng->heldDetF0 = f0;
    eng->heldDetValid = 1;
    eng->detOctPend = 0;
    eng->detF0 = f0;
    eng->detVoiced = 1;
}

void pl_poly_engine_set_detected_f0(PL_PolyEngine* eng, float f0, int voiced)
{
    pl_poly_engine_set_detected_f0_ex(eng, f0, voiced, 0);
}

void pl_poly_engine_set_glide_ms(PL_PolyEngine* eng, float ms)
{
    if (eng == NULL)
        return;
    eng->glideMs = ms;
    pl_voice_pool_set_glide_ms(eng->pool, ms);
}

/* WP-92: Choir Tone. Nur Spiegel + Weitergabe an PL_Mix (thread-safe). */
void pl_poly_engine_set_choir_bass_db(PL_PolyEngine* eng, float db)
{
    if (eng == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_ATOMIC_STORE_RLX(&eng->choirBassDb, db);
    if (eng->mix != NULL)
        pl_mix_set_choir_bass_db(eng->mix, db);
}

void pl_poly_engine_set_choir_air_db(PL_PolyEngine* eng, float db)
{
    if (eng == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    PL_ATOMIC_STORE_RLX(&eng->choirAirDb, db);
    if (eng->mix != NULL)
        pl_mix_set_choir_air_db(eng->mix, db);
}

void pl_poly_engine_set_portamento_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    eng->portamentoMode = mode;
    if (eng->pool != NULL)
        pl_voice_pool_set_portamento_mode(eng->pool, mode);
}

int pl_poly_engine_get_portamento_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->portamentoMode : PL_PORTAMENTO_OFF;
}

/* WP-100: Unison-Betriebsart spiegeln und an den Voice-Pool weiterreichen.
 * Clamp auf PL_UNISON_OFF..PL_UNISON_MAX; keine Allokation, kein Lock. */
void pl_poly_engine_set_unison_mode(PL_PolyEngine* eng, int mode, int monoMode)
{
    if (eng == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    PL_ATOMIC_STORE_RLX(&eng->unisonMode, mode);
    PL_ATOMIC_STORE_RLX(&eng->unisonMonoMode, (monoMode != 0) ? 1 : 0);
    pl_voice_pool_set_unison_mode(eng->pool, mode);
}

int pl_poly_engine_get_unison_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->unisonMode)
                         : PL_UNISON_OFF;
}

void pl_poly_engine_reconcile_unison_now(PL_PolyEngine* eng)
{
    uint16_t trigMask;
    int hv;
    if (eng == NULL || eng->pool == NULL)
        return;
    trigMask = pl_voice_pool_reconcile_unison(
        eng->pool, 0.0f,
        PL_ATOMIC_LOAD_RLX(&eng->unisonMonoMode), 1);
    if (trigMask != 0u && eng->humanize != NULL) {
        for (hv = 0; hv < PL_HUMANIZE_MAX_VOICES && hv < PL_MAX_VOICES; ++hv)
            if (trigMask & (uint16_t)(1u << hv))
                pl_humanize_trigger_voice(eng->humanize, hv);
    }
}

int pl_poly_engine_voice_is_clone(const PL_PolyEngine* eng, int v)
{
    const PL_Voice* vo;
    if (eng == NULL || eng->pool == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 0;
    vo = pl_voice_pool_get_voice((PL_VoicePool*)eng->pool, v);
    return (vo != NULL) ? vo->isClone : 0;
}

void pl_poly_engine_set_phase_lock_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    eng->phaseLock = mode;
    pl_voice_pool_set_phase_lock_mode(eng->pool, eng->phaseLock);
}

void pl_poly_engine_set_formant_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    eng->formantMode = mode;
    pl_voice_pool_set_formant_mode(eng->pool, eng->formantMode);
}

void pl_poly_engine_set_formant_lookahead(PL_PolyEngine* eng, int enabled)
{
    if (eng == NULL)
        return;
    eng->formantLookahead = enabled ? 1 : 0;
}

int pl_poly_engine_get_formant_lookahead(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->formantLookahead : 0;
}

void pl_poly_engine_set_formant_model(PL_PolyEngine* eng, int modelIndex)
{
    if (eng == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    eng->formantModel = modelIndex;
    pl_voice_pool_set_formant_model(eng->pool, modelIndex);
}

int pl_poly_engine_get_formant_model(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->formantModel : 0;
}

/* WP-62: Formant-Shift-Ratio 0..1 (1.0 = Huelle bleibt, 0.0 = wandert mit). */
void pl_poly_engine_set_formant_shift(PL_PolyEngine* eng, double ratio)
{
    if (eng == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    eng->formantShift = ratio;
    pl_voice_pool_set_formant_shift(eng->pool, eng->formantShift);
}

/* WP-70a: Praegestaerke der Formant-Stufe 0..1. */
void pl_poly_engine_set_formant_mix(PL_PolyEngine* eng, double mix)
{
    if (eng == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    eng->formantMix = mix;
    pl_voice_pool_set_formant_mix(eng->pool, eng->formantMix);
}

/* WP-62-Rest: LPC-Ordnung (4..64). Kein Umbau, nur Schleifengrenzen. */
void pl_poly_engine_set_lpc_order(PL_PolyEngine* eng, int order)
{
    if (eng == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    eng->lpcOrder = order;
    pl_voice_pool_set_lpc_order(eng->pool, eng->lpcOrder);
}

void pl_poly_engine_set_pitch_offset_semitones(PL_PolyEngine* eng, float semitones)
{
    if (eng == NULL)
        return;
    if (!isfinite(semitones))
        semitones = 0.0f;
    /* Der Parameter pitchSemitones reicht bis +/-24. FREE (WP-46 Schritt 3)
     * addiert hier zusaetzlich den A4-Ausgleich 12*log2(a4/440) (max. rund
     * +/-1,5 Halbtoene), damit die Poly-Notenmathematik den A4-Faktor
     * neutralisiert. Deshalb +/-36 als innere Grenze; der Faktor selbst wird
     * weiterhin auf 0.25..4.0 begrenzt. Fuer die uebrigen Modi aendert sich
     * damit nichts (deren Werte liegen ohnehin in +/-24). */
    if (semitones < -36.0f) semitones = -36.0f;
    if (semitones >  36.0f) semitones =  36.0f;
    PL_ATOMIC_STORE_RLX(&eng->pitchOffsetSemis, semitones);
}

void pl_poly_engine_set_velocity_depth(PL_PolyEngine* eng, float depth01)
{
    if (eng == NULL)
        return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->velocityDepth, depth01);
    if (eng->pool != NULL)
        pl_voice_pool_set_velocity_depth(eng->pool, depth01);
}

void pl_poly_engine_set_mod_depth_cents(PL_PolyEngine* eng, float cents)
{
    if (eng == NULL)
        return;
    if (!isfinite(cents) || cents < 0.0f) cents = 0.0f;
    if (cents > 200.0f) cents = 200.0f;
    PL_ATOMIC_STORE_RLX(&eng->modDepthCents, cents);
}

void pl_poly_engine_set_aftertouch_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    PL_ATOMIC_STORE_RLX(&eng->aftertouchMode, mode);
    if (eng->pool != NULL)
        pl_voice_pool_set_aftertouch_mode(eng->pool, mode);
}

void pl_poly_engine_set_mod_wheel(PL_PolyEngine* eng, float val01)
{
    if (eng == NULL)
        return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&eng->modWheelTarget, val01);
}

void pl_poly_engine_set_channel_pressure(PL_PolyEngine* eng, float val01)
{
    if (eng != NULL && eng->pool != NULL)
        pl_voice_pool_set_channel_pressure(eng->pool, val01);
}

void pl_poly_engine_set_poly_aftertouch(PL_PolyEngine* eng, int note, float val01)
{
    if (eng != NULL && eng->pool != NULL)
        pl_voice_pool_set_poly_aftertouch(eng->pool, note, val01);
}

void pl_poly_engine_set_env_adsr(PL_PolyEngine* eng, float attackMs,
                                 float decayMs, float sustainPct,
                                 float releaseMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(attackMs) || attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (!isfinite(decayMs) || decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (!isfinite(sustainPct) || sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (!isfinite(releaseMs) || releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;
    PL_ATOMIC_STORE_RLX(&eng->envAttackMs, attackMs);
    PL_ATOMIC_STORE_RLX(&eng->envDecayMs, decayMs);
    PL_ATOMIC_STORE_RLX(&eng->envSustainPct, sustainPct);
    PL_ATOMIC_STORE_RLX(&eng->envReleaseMs, releaseMs);
    if (eng->pool != NULL)
        pl_voice_pool_set_env_adsr(eng->pool, attackMs, decayMs,
                                   sustainPct, releaseMs);
}

void pl_poly_engine_set_harmony_env_enabled(PL_PolyEngine* eng, int enabled)
{
    if (eng == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&eng->harmonyEnvEnabled, enabled ? 1 : 0);
    if (eng->pool != NULL)
        pl_voice_pool_set_harmony_env_enabled(eng->pool, enabled ? 1 : 0);
}

void pl_poly_engine_retrigger_harmony_slots(PL_PolyEngine* eng,
                                            uint16_t slotMask)
{
    if (eng == NULL || eng->pool == NULL)
        return;
    pl_voice_pool_retrigger_harmony_slots(eng->pool, slotMask);
}

void pl_poly_engine_set_dry_override(PL_PolyEngine* eng,
                                      const float* dryMono, int nSamples)
{
    if (eng == NULL)
        return;
    if (dryMono == NULL || nSamples <= 0) {
        eng->dryOverride = NULL;
        eng->dryOverrideLen = 0;
    } else {
        eng->dryOverride = dryMono;
        eng->dryOverrideLen = nSamples;
    }
}

void pl_poly_engine_set_gate_override(PL_PolyEngine* eng, int wish)
{
    if (eng == NULL)
        return;
    if (wish != PL_POLY_GATE_FORCE_OPEN && wish != PL_POLY_GATE_FORCE_CLOSED
        && wish != PL_POLY_GATE_FROM_VOICED)
        wish = PL_POLY_GATE_NEUTRAL;
    PL_ATOMIC_STORE_RLX(&eng->gateOverride, wish);
}

int pl_poly_engine_get_gate_override(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->gateOverride)
                         : PL_POLY_GATE_NEUTRAL;
}

void pl_poly_engine_set_voice_factor_override(PL_PolyEngine* eng, int voice,
                                              float factor, int valid)
{
    if (eng == NULL || eng->pool == NULL)
        return;
    pl_voice_pool_set_factor_override(eng->pool, voice, factor, valid);
}

/* WP-99e: Trigger in set_harmony_voices koennen VOR dem ersten
 * pl_poly_engine_process() laufen (Fixed-Stack-Slots werden im ersten Block
 * aktiviert). Dann hat der process()-Pfad die Humanize-Einstellungen noch
 * nicht auf die Humanize-Instanz gespiegelt, und der Onset-Zug liefe mit
 * den Defaults (amount = 0). Daher hier vor dem Trigger einmal spiegeln -
 * audio-thread-tauglich (nur Atomik-Lesen + float-Kopien, keine Allokation). */
static void hum_params_sync(PL_PolyEngine* eng)
{
    PL_HumanizeParams hp;

    if (eng == NULL || eng->humanize == NULL)
        return;
    hp.amount      = PL_ATOMIC_LOAD_RLX(&eng->humAmount);
    hp.timingMs    = PL_ATOMIC_LOAD_RLX(&eng->humTimingMs);
    hp.detuneCents = PL_ATOMIC_LOAD_RLX(&eng->humDetuneCents);
    hp.scoop       = PL_ATOMIC_LOAD_RLX(&eng->humScoop);
    hp.dynamics    = PL_ATOMIC_LOAD_RLX(&eng->humDynamics);
    hp.formantSpreadPct = PL_ATOMIC_LOAD_RLX(&eng->humFormantSpreadPct);
    hp.retriggerMs = PL_ATOMIC_LOAD_RLX(&eng->humRetriggerMs);
    hp.voiceCharacterPct = PL_ATOMIC_LOAD_RLX(&eng->humVoiceCharPct);
    pl_humanize_set_params(eng->humanize, &hp);
}

void pl_poly_engine_set_harmony_voices(PL_PolyEngine* eng, int nVoices,
                                       const int* targetNotes,
                                       const float* factors)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;
    hum_params_sync(eng);
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES)
        nV = PL_MAX_VOICES;
    if (targetNotes == NULL || factors == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    if (nVoices > nV)
        nVoices = nV;

    for (v = 0; v < nV; ++v) {
        PL_Voice* vo = pl_voice_pool_get_voice(eng->pool, v);
        if (vo == NULL)
            continue;
        if (v < nVoices) {
            const float f = factors[v];
            /* WP-82: neuer Onset ODER neuer Ziel-Ton -> Humanize neu ziehen. */
            if (!eng->humPrevHarmonyActive[v]
                || eng->humPrevHarmonyNote[v] != targetNotes[v])
                pl_humanize_trigger_voice(eng->humanize, v);
            pl_voice_pool_activate_slot(eng->pool, v, targetNotes[v], 127, f);
            pl_voice_pool_set_factor_override(eng->pool, v, f, 1);
            eng->humPrevHarmonyActive[v] = 1;
            eng->humPrevHarmonyNote[v] = targetNotes[v];
        } else {
            pl_voice_pool_release_slot(eng->pool, v);
            if (vo->state == PL_VOICE_IDLE)
                pl_voice_pool_set_factor_override(eng->pool, v, 1.0f, 0);
            eng->humPrevHarmonyActive[v] = 0;
            eng->humPrevHarmonyNote[v] = -1;
        }
    }
}

void pl_poly_engine_clear_harmony_voices(PL_PolyEngine* eng)
{
    int nV, v;

    if (eng == NULL || eng->pool == NULL)
        return;
    nV = pl_voice_pool_get_effective_max_voices(eng->pool);
    if (nV > PL_MAX_VOICES)
        nV = PL_MAX_VOICES;
    for (v = 0; v < nV; ++v) {
        pl_voice_pool_release_slot(eng->pool, v);
        pl_voice_pool_set_factor_override(eng->pool, v, 1.0f, 0);
        eng->humPrevHarmonyActive[v] = 0;
        eng->humPrevHarmonyNote[v] = -1;
    }
}

/* --- WP-82/WP-99c: Voice-Humanizing --------------------------------------- */

void pl_poly_engine_set_humanize(PL_PolyEngine* eng,
                                 const PL_HumanizeParams* p)
{
    if (eng == NULL)
        return;
    if (p == NULL) {
        PL_ATOMIC_STORE_RLX(&eng->humAmount, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humTimingMs, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humScoop, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humDynamics, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, 0.0f);
        PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, 0.0f);
        return;
    }
    PL_ATOMIC_STORE_RLX(&eng->humAmount, p->amount);
    PL_ATOMIC_STORE_RLX(&eng->humTimingMs, p->timingMs);
    PL_ATOMIC_STORE_RLX(&eng->humDetuneCents, p->detuneCents);
    PL_ATOMIC_STORE_RLX(&eng->humScoop, p->scoop);
    PL_ATOMIC_STORE_RLX(&eng->humDynamics, p->dynamics);
    PL_ATOMIC_STORE_RLX(&eng->humFormantSpreadPct, p->formantSpreadPct);
    PL_ATOMIC_STORE_RLX(&eng->humRetriggerMs, p->retriggerMs);
    {
        float vc = isfinite(p->voiceCharacterPct) ? p->voiceCharacterPct
                                                  : 0.0f;
        if (vc < 0.0f) vc = 0.0f;
        if (vc > 100.0f) vc = 100.0f;
        PL_ATOMIC_STORE_RLX(&eng->humVoiceCharPct, vc);
    }
}

void pl_poly_engine_get_humanize_telemetry(const PL_PolyEngine* eng,
                                           float* outCents8,
                                           float* outDelayMs8,
                                           float* outFormantPct,
                                           float* outGain)
{
    if (eng == NULL || eng->humanize == NULL) {
        int v;
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (outCents8 != NULL)
                outCents8[v] = 0.0f;
            if (outDelayMs8 != NULL)
                outDelayMs8[v] = 0.0f;
            if (outFormantPct != NULL)
                outFormantPct[v] = 0.0f;
            if (outGain != NULL)
                outGain[v] = 1.0f;
        }
        return;
    }
    pl_humanize_get_telemetry(eng->humanize, outCents8, outDelayMs8,
                              outFormantPct, outGain);
}

void pl_poly_engine_set_harmony_pans(PL_PolyEngine* eng, int nVoices,
                                     const float* pans)
{
    int v;

    if (eng == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        eng->harmonyPan[v] = 0.0f;
    if (pans != NULL && nVoices > 0) {
        if (nVoices > PL_MAX_VOICES)
            nVoices = PL_MAX_VOICES;
        for (v = 0; v < nVoices; ++v) {
            float p = pans[v];
            if (!isfinite(p)) p = 0.0f;
            if (p < -1.0f) p = -1.0f;
            if (p >  1.0f) p =  1.0f;
            eng->harmonyPan[v] = p;
        }
        eng->harmonyPanActive = 1;
    } else {
        eng->harmonyPanActive = 0;
    }
}

void pl_poly_engine_clear_harmony_pans(PL_PolyEngine* eng)
{
    int v;

    if (eng == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        eng->harmonyPan[v] = 0.0f;
    eng->harmonyPanActive = 0;
}

void pl_poly_engine_set_voice_ceiling(PL_PolyEngine* eng, int ceiling)
{
    if (eng != NULL)
        pl_voice_pool_set_voice_ceiling(eng->pool, ceiling);
}

int pl_poly_engine_get_max_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_get_max_voices(eng->pool) : 0;
}

int pl_poly_engine_get_effective_max_voices(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? pl_voice_pool_get_effective_max_voices(eng->pool) : 0;
}



void pl_poly_engine_set_transient_bypass(PL_PolyEngine* eng, int enabled)
{
    int on;
    if (eng == NULL)
        return;
    on = enabled ? 1 : 0;
    PL_ATOMIC_STORE_RLX(&eng->tbEnabled, on);
}

int pl_poly_engine_get_transient_bypass(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->tbEnabled) : 0;
}

void pl_poly_engine_set_psync_window_ms(PL_PolyEngine* eng, int windowMs)
{
    if (eng == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    eng->psyncWindowMs = windowMs;
}

int pl_poly_engine_get_psync_window_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->psyncWindowMs : 40;
}

/* WP-96 Teil A: Detector Sync. Vor prepare() setzen; prepare() cacht die
 * wirksame Zusatzverzoegerung und legt die gemeldete Latenz (poly_latency)
 * inklusive Lookahead fest. */
void pl_poly_engine_set_detector_sync_ms(PL_PolyEngine* eng, float syncMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(syncMs) || syncMs < 0.0f)
        syncMs = 0.0f;
    if (syncMs > PL_POLY_SYNC_MAX_MS)
        syncMs = PL_POLY_SYNC_MAX_MS;
    if (syncMs <= 0.5f)
        syncMs = 0.0f;
    eng->detectorSyncMs = syncMs;
}

float pl_poly_engine_get_detector_sync_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncMs : 0.0f;
}

/* WP-96b: Betriebsart, automatisches Ziel und Freigabe fuer den Modus. */
void pl_poly_engine_set_detector_sync_mode(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < PL_POLY_SYNC_OFF)
        mode = PL_POLY_SYNC_OFF;
    if (mode > PL_POLY_SYNC_MANUAL)
        mode = PL_POLY_SYNC_MANUAL;
    eng->detectorSyncMode = mode;
}

int pl_poly_engine_get_detector_sync_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncMode : PL_POLY_SYNC_OFF;
}

void pl_poly_engine_set_detector_sync_auto_ms(PL_PolyEngine* eng, float autoMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(autoMs) || autoMs < 0.0f)
        autoMs = 0.0f;
    if (autoMs > PL_POLY_SYNC_MAX_MS)
        autoMs = PL_POLY_SYNC_MAX_MS;
    if (autoMs <= 0.5f)
        autoMs = 0.0f;
    eng->detectorSyncAutoMs = autoMs;
}

float pl_poly_engine_get_detector_sync_auto_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->detectorSyncAutoMs : 0.0f;
}

void pl_poly_engine_set_sync_active_for_mode(PL_PolyEngine* eng, int active)
{
    if (eng == NULL)
        return;
    eng->syncActiveForMode = active ? 1 : 0;
}

int pl_poly_engine_get_sync_active_for_mode(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->syncActiveForMode : 1;
}

int pl_poly_engine_get_sync_delay_samples(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->syncDelaySamples : 0;
}

/* WP-96 Teil B: Wet Attack Swell (live atomar) und Detektor-Modus. */
void pl_poly_engine_set_wet_attack_swell_ms(PL_PolyEngine* eng, float swellMs)
{
    if (eng == NULL)
        return;
    if (!isfinite(swellMs) || swellMs < 0.0f)
        swellMs = 0.0f;
    if (swellMs > PL_POLY_SWELL_MAX_MS)
        swellMs = PL_POLY_SWELL_MAX_MS;
    if (swellMs <= 0.5f)
        swellMs = 0.0f;
    PL_ATOMIC_STORE_RLX(&eng->wetAttackSwellMs, swellMs);
}

float pl_poly_engine_get_wet_attack_swell_ms(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->wetAttackSwellMs) : 0.0f;
}

void pl_poly_engine_set_detector_driven(PL_PolyEngine* eng, int driven)
{
    if (eng == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&eng->detectorDriven, driven ? 1 : 0);
}

void pl_poly_engine_set_multires_short_fft(PL_PolyEngine* eng, int shortChoice)
{
    if (eng == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    eng->multiResShortFft = shortChoice;
}

int pl_poly_engine_get_multires_short_fft(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->multiResShortFft : PL_MULTIRES_SHORT_AUTO;
}

void pl_poly_engine_set_multires_split_hz(PL_PolyEngine* eng, float splitHz)
{
    float clamped;
    if (eng == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;
    PL_ATOMIC_STORE_RLX(&eng->multiResSplitHz, clamped);
}

void pl_poly_engine_set_beatbox_bypass(PL_PolyEngine* eng, int mode)
{
    if (eng == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > 1 + pl_beatbox_sep_model_count())
        mode = 1 + pl_beatbox_sep_model_count();
    eng->beatboxBypass = mode;
    /* Live-Wechsel Nativ <-> NN-Modelle: nur Index/Zeiger, kein Rebuild und
     * keine Latenzaenderung. Bei bereits vorhandenem Separator direkt setzen. */
    if (eng->bbSep != NULL)
        pl_beatbox_sep_set_mode(eng->bbSep, mode);
}

int pl_poly_engine_get_beatbox_bypass(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? eng->beatboxBypass : 0;
}

float pl_poly_engine_get_multires_split_hz(const PL_PolyEngine* eng)
{
    return (eng != NULL) ? PL_ATOMIC_LOAD_RLX(&eng->multiResSplitHz)
                         : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_poly_engine_set_fft_size(PL_PolyEngine* eng, int fftSize, int osamp)
{
    if (eng == NULL)
        return;
    if (fftSize < 512)   fftSize = 512;
    if (fftSize > 16384) fftSize = 16384;
    if (osamp < 2)       osamp = 2;
    if (osamp > 32)      osamp = 32;
    eng->fftSize = fftSize;
    eng->osamp = osamp;
    /* Dry-Tap an die neue (gemeldete) Latenz nachziehen; wirksam beim
     * naechsten prepare bzw. per pl_mix_set_latency-Request. */
    if (eng->mix != NULL)
        pl_mix_set_latency(eng->mix, pl_pe_latency(eng));
}


/* ------------------------------------------------------------------------- */
/*               Bulk parameter transfer (WP-121 Stage 2)                    */
/* ------------------------------------------------------------------------- */

void pl_poly_engine_apply_build_config(PL_PolyEngine* eng,
                                       const PL_EngineBuildConfig* cfg)
{
    if (eng == NULL || cfg == NULL)
        return;

    pl_poly_engine_set_fft_size(eng, cfg->fftSize, cfg->osamp);
    pl_poly_engine_set_motor(eng, cfg->motor);
    pl_poly_engine_set_psync_window_ms(eng, cfg->psyncWindowMs);
    pl_poly_engine_set_multires_short_fft(eng, cfg->multiResShortFft);
    pl_poly_engine_set_beatbox_bypass(eng, cfg->beatboxBypass);
    pl_poly_engine_set_formant_lookahead(eng, cfg->formantLookahead);
    pl_poly_engine_set_detector_sync_ms(eng, cfg->detectorSyncMs);
    pl_poly_engine_set_detector_sync_mode(eng, cfg->detectorSyncMode);
    pl_poly_engine_set_detector_sync_auto_ms(eng, cfg->detectorSyncAutoMs);
    pl_poly_engine_set_sync_active_for_mode(eng, cfg->syncActiveForMode);
}

void pl_poly_engine_apply_live_params(PL_PolyEngine* eng,
                                      const PL_EngineLiveParams* p)
{
    PL_HumanizeParams hp;
    int v;

    if (eng == NULL || p == NULL)
        return;

    pl_poly_engine_set_max_voices(eng, p->maxVoices);
    pl_poly_engine_set_mix_mode(eng, p->mixMode);
    pl_poly_engine_set_dry_wet(eng, p->dryWet);
    pl_poly_engine_set_spread(eng, p->spread);
    pl_poly_engine_set_reference(eng, p->refMode);
    pl_poly_engine_set_pitch_snap(eng, p->pitchSnapPct);
    pl_poly_engine_set_pitch_pull(eng, p->pitchPullSec);
    pl_poly_engine_set_a4(eng, p->a4);
    pl_poly_engine_set_fixed_reference_note(eng, p->fixedReferenceNote);
    pl_poly_engine_set_glide_ms(eng, p->glideMs);
    pl_poly_engine_set_choir_bass_db(eng, p->choirBassDb);
    pl_poly_engine_set_choir_air_db(eng, p->choirAirDb);
    pl_poly_engine_set_wet_attack_swell_ms(eng, p->wetAttackSwellMs);
    pl_poly_engine_set_detector_driven(eng, p->detectorDriven);
    pl_poly_engine_set_portamento_mode(eng, p->portamentoMode);
    pl_poly_engine_set_phase_lock_mode(eng, p->phaseLock);
    pl_poly_engine_set_formant_mode(eng, p->formantMode);
    pl_poly_engine_set_formant_model(eng, p->formantModel);
    pl_poly_engine_set_formant_shift(eng, p->formantShift);
    pl_poly_engine_set_formant_mix(eng, p->formantMix);
    hp.amount           = p->humAmount;
    hp.timingMs         = p->humTimingMs;
    hp.detuneCents      = p->humDetuneCents;
    hp.scoop            = p->humScoop;
    hp.dynamics         = p->humDynamics;
    hp.formantSpreadPct = p->humFormantSpreadPct;
    hp.retriggerMs      = p->humRetriggerMs;
    hp.voiceCharacterPct = p->humVoiceCharPct;
    pl_poly_engine_set_humanize(eng, &hp);
    pl_poly_engine_set_lpc_order(eng, p->lpcOrder);
    pl_poly_engine_set_pitch_offset_semitones(eng, p->pitchOffsetSemis);
    pl_poly_engine_set_velocity_depth(eng, p->velocityDepth);
    pl_poly_engine_set_mod_depth_cents(eng, p->modDepthCents);
    pl_poly_engine_set_aftertouch_mode(eng, p->aftertouchMode);
    pl_poly_engine_set_mod_wheel(eng, p->modWheel);
    pl_poly_engine_set_channel_pressure(eng, p->channelPressure);
    pl_poly_engine_set_env_adsr(eng, p->envAttackMs, p->envDecayMs,
                                p->envSustainPct, p->envReleaseMs);
    pl_poly_engine_set_harmony_env_enabled(eng, p->harmonyEnvEnabled);
    pl_poly_engine_set_gate_override(eng, p->gateOverride);
    pl_poly_engine_set_voice_ceiling(eng, p->voiceCeiling);
    for (v = 0; v < PL_MAX_VOICES; ++v)
        pl_poly_engine_set_voice_factor_override(eng, v, p->ovrFactor[v],
                                                 p->ovrValid[v]);
    if (p->harmonyPanActive != 0)
        pl_poly_engine_set_harmony_pans(eng, PL_MAX_VOICES, p->harmonyPan);
    else
        pl_poly_engine_clear_harmony_pans(eng);
    pl_poly_engine_set_unison_mode(eng, p->unisonMode, p->unisonMonoMode);
    pl_poly_engine_set_multires_split_hz(eng, p->multiResSplitHz);
}
