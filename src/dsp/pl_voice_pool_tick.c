/*
 * PitchLab - Voice-Pool: per-sample tick, ADSR, smoothing & diagnostics
 * (WP-121 Stage 3 split from monolithic pl_voice_pool.c).
 */

#include "pl_voice_pool_internal.h"

void pl_voice_pool_tick(PL_VoicePool* pool)
{
    int v, ch;
    int maxV;
    int ceiling;
    if (pool == NULL)
        return;
    maxV = pl_vp_effective_max(pool);
    pl_vp_env_refresh(pool);

    /* WP-46: wirksame Obergrenze. Ist sie gesetzt, werden Stimmen jenseits der
     * Grenze HART stumm geschaltet (kein Fade, Nutzerentscheidung). Das
     * geschieht hier im Audio-Pfad: der Control-Thread setzt nur den atomaren
     * Wert, es gibt keinen Lock und keinen Schreibzugriff von aussen. Danach
     * fallen sie in den normalen IDLE-Skip. */
    ceiling = PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling);
    {
        const float apTgt = (ceiling == 1) ? 0.0f : 1.0f;
        if (!pool->v0ApInit || pool->voices[0].state == PL_VOICE_IDLE) {
            pool->v0ApBlend = apTgt;
            pool->v0ApInit = 1;
        } else if (pool->v0ApBlend < apTgt) {
            pool->v0ApBlend += pool->v0ApStep;
            if (pool->v0ApBlend > apTgt)
                pool->v0ApBlend = apTgt;
        } else if (pool->v0ApBlend > apTgt) {
            pool->v0ApBlend -= pool->v0ApStep;
            if (pool->v0ApBlend < apTgt)
                pool->v0ApBlend = apTgt;
        }
    }
    if (ceiling > 0) {
        for (v = maxV; v < PL_MAX_VOICES; v++) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->state == PL_VOICE_IDLE)
                continue;
            vo->state         = PL_VOICE_IDLE;
            vo->note          = -1;
            vo->pendingNote   = -1;
            vo->primeRemaining = 0;
            vo->gain          = 0.0f;
            vo->isClone       = 0;
            vo->pendingIsClone = 0;
            vo->unisonRank    = 0;
            vo->pendingUnisonRank = 0;
            vo->activeAgeMs   = 0.0f;
            vo->releaseAgeMs  = 0.0f;
            vo->releaseSamples = 0;
            vo->envPreRelStage = PL_ENV_LEGACY;
            pl_vp_clear_voice_identity(vo);
        }
    } else {
        /* Audit Paket D (D1): ohne harte Obergrenze (MIDI Poly/Scale/Chord/
         * Fixed Stack) duerfen Stimmen jenseits einer reduzierten maxVoices-
         * Zahl nicht hart abgeschnitten werden: sie laufen in den normalen
         * ~20-ms-Release und werden danach IDLE (keine Geisterstimmen). */
        for (v = maxV; v < PL_MAX_VOICES; v++) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->state == PL_VOICE_ACTIVE
                || vo->state == PL_VOICE_PRIMING
                || vo->state == PL_VOICE_STEALING) {
                vo->pendingNote = -1;
                vo->pendingIsClone = 0;
                vo->pendingUnisonRank = 0;
                vo->pendingIsHeldVoice = 0;
                vo->isHeldVoice = 0;
                vo->primeRemaining = 0;
                vo->envStage = PL_ENV_LEGACY;
                if (vo->gain <= 0.0f) {
                    vo->state = PL_VOICE_IDLE;
                    vo->note = -1;
                    vo->glideCurMidi = -1.0f;
                    vo->polyAftertouch = 0.0f;
                    vo->voiceAtCur = 0.0f;
                    vo->isClone = 0;
                    vo->unisonRank = 0;
                    vo->activeAgeMs = 0.0f;
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->envPreRelStage = PL_ENV_LEGACY;
                    pl_vp_clear_voice_identity(vo);
                } else {
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->state = PL_VOICE_RELEASING;
                }
            }
        }
    }

    /* Pan-Positionen per 1-Pol (~100 ms) glaetten -> kein Springen der anderen
       Stimmen, wenn eine Stimme hinzukommt oder wegfaellt. Reine IDLE-Stimmen
       werden uebersprungen (kein Tick/Aktualisierung); ihr Gain ist 0, ihre
       Pan-Ziele setzt refresh_pans beim Wiedereinsetzen neu. */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        if (pool->nChannels < 2) {
            for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
                vo->panGain[ch] = 1.0f;
        } else {
            for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
                vo->panGain[ch] += pool->panCoef
                                  * (vo->panTargetGain[ch] - vo->panGain[ch]);
        }
    }

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        switch (vo->state) {
            case PL_VOICE_PRIMING:
                /* Waehrend des Primings bleibt der Ausgang stumm (gain = 0).
                   Nach Durchlaufen der Latenz wird ACTIVE erreicht; der
                   Uebergang von stumm auf Signal wird mit einem KURZEN
                   Anticlick-Fade (10 ms) geglaettet (kein 0->Signal-Sprung,
                   keine volle 85-ms-Kaltstart-Blende, keine hoerbare
                   Zusatzansprache). */
                if (vo->primeRemaining > 0)
                    vo->primeRemaining--;
                if (vo->primeRemaining <= 0) {
                    vo->primeRemaining = 0;
                    vo->state = PL_VOICE_ACTIVE;
                    vo->gain = 0.0f;
                    vo->gainInc = pool->primeFadeInc;
                    /* WP-92: Der stumme Vorlauf darf den Portamento-Glide
                     * nicht "verbrauchen". Erst jetzt startet die Engine
                     * exakt am Startfaktor und gleitet dann auf das Ziel.
                     * Bei Start == Ziel bleibt der Aufruf aus (bit-identisch
                     * zum Bestandsverhalten). */
                    if (vo->startFactor != vo->factor)
                        pl_vp_reset_all_factors(vo, vo->startFactor);
                }
                break;
            case PL_VOICE_ACTIVE:
                if (!pool->envIsDefault && vo->isHeldVoice == 0) {
                    pl_vp_env_active_step(pool, vo);
                } else if (vo->gain < 1.0f) {
                    vo->gain += vo->gainInc;
                    if (vo->gain > 1.0f)
                        vo->gain = 1.0f;
                }
                break;
            case PL_VOICE_RELEASING:
                if (!pool->envIsDefault && vo->isHeldVoice == 0
                    && vo->envStage == PL_ENV_RELEASE) {
                    /* Exponential -40 dB at envReleaseMs, bounded below by a
                     * linear ramp that reaches zero at 1.15 * envReleaseMs
                     * (min of both: full exponential curve, finite idle). */
                    const float expGain = vo->gain
                        + pool->envReleaseCoef * (0.0f - vo->gain);
                    vo->envRelStart -= vo->envRelStep;
                    if (vo->envRelStart < 0.0f)
                        vo->envRelStart = 0.0f;
                    vo->gain = (expGain < vo->envRelStart)
                        ? expGain : vo->envRelStart;
                } else {
                    vo->gain -= vo->releaseInc;
                }
                /* WP-119: sample-genaues Release-Alter (auch ohne tick_recent). */
                if (vo->releaseSamples < 1000000000) vo->releaseSamples++;
                if (vo->gain <= 0.0f) {
                    vo->gain = 0.0f;
                    vo->note = -1;
                    vo->pendingNote = -1;
                    vo->glideCurMidi = -1.0f;
                    vo->polyAftertouch = 0.0f;
                    vo->voiceAtCur = 0.0f;
                    vo->state = PL_VOICE_IDLE;
                    vo->isClone = 0;
                    vo->pendingIsClone = 0;
                    vo->unisonRank = 0;
                    vo->pendingUnisonRank = 0;
                    vo->activeAgeMs = 0.0f;
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->envStage = PL_ENV_LEGACY;
                    vo->envPreRelStage = PL_ENV_LEGACY;
                    vo->isHeldVoice = 0;
                    vo->pendingIsHeldVoice = 0;
                    pl_vp_clear_voice_identity(vo);
                }
                break;
            case PL_VOICE_STEALING:
                vo->gain -= vo->releaseInc;
                if (vo->gain <= 0.0f) {
                    vo->gain = 0.0f;
                    if (vo->pendingNote >= 0) {
                        vo->note = vo->pendingNote;
                        vo->factor = vo->pendingFactor;
                        vo->startFactor = vo->pendingStartFactor;
                        vo->glideCurMidi = vo->pendingGlideCurMidi;
                        vo->glideCurFactor = vo->pendingStartFactor;
                        vo->velocity = vo->pendingVelocity;
                        /* WP-87b: per-voice identity & tuning des Wartenden. */
                        vo->voiceChannel = vo->pendingVoiceChannel;
                        vo->voiceNoteId = vo->pendingVoiceNoteId;
                        vo->exprTuneTarget = vo->pendingExprTune;
                        vo->exprTuneCur = vo->pendingExprTune;
                        vo->pendingVoiceChannel = 0;
                        vo->pendingVoiceNoteId = 0;
                        vo->pendingExprTune = 0.0f;
                        /* WP-100: Clone-Metadaten des Wartenden uebernehmen. */
                        vo->isClone = vo->pendingIsClone;
                        vo->unisonRank = vo->pendingUnisonRank;
                        vo->pendingIsClone = 0;
                        vo->pendingUnisonRank = 0;
                        vo->pendingNote = -1;
                        vo->isHeldVoice = vo->pendingIsHeldVoice;
                        vo->pendingIsHeldVoice = 0;
                        vo->envStage = vo->isHeldVoice ? PL_ENV_LEGACY
                                                       : PL_ENV_ATTACK;
                        vo->envPreRelStage = PL_ENV_LEGACY;
                        vo->envRelStart = 0.0f;
                        vo->envRelStep = 0.0f;
                        vo->polyAftertouch = 0.0f;
                        vo->voiceAtCur = 0.0f;
                        vo->exprGainCur = pl_vp_compute_vel_gain(
                            vo->velocity,
                            PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
                        /* WP-92: Start am Portamento-Startfaktor; Ziel steht
                         * bereits in vo->factor -> Glide ab dem ersten
                         * hoerbaren Sample. Ohne Modus sind beide gleich. */
                        pl_vp_reset_dsp_state(pool, vo, vo->startFactor);
                        vo->state = PL_VOICE_ACTIVE; /* Warmup startet bei 0 auf geleerten Puffern */
                        vo->primeRemaining = 0;
                        vo->gainInc = vo->attackInc;
                        vo->activeAgeMs = 0.0f;   /* WP-100c: neuer Ton */
                        vo->releaseAgeMs = 0.0f;
                        vo->releaseSamples = 0;
                    } else {
                        vo->note = -1;
                        vo->polyAftertouch = 0.0f;
                        vo->voiceAtCur = 0.0f;
                        vo->state = PL_VOICE_IDLE;
                        vo->isClone = 0;
                        vo->pendingIsClone = 0;
                        vo->unisonRank = 0;
                        vo->pendingUnisonRank = 0;
                        vo->envStage = PL_ENV_LEGACY;
                        vo->envPreRelStage = PL_ENV_LEGACY;
                        vo->isHeldVoice = 0;
                        vo->pendingIsHeldVoice = 0;
                        vo->activeAgeMs = 0.0f;
                        vo->releaseAgeMs = 0.0f;
                        vo->releaseSamples = 0;
                        pl_vp_clear_voice_identity(vo);
                    }
                }
                break;
            default:
                vo->gain = 0.0f;
                break;
        }
        /* Paket M: Aftertouch & Velocity-Ausdrucks-Gain je aktiver Stimme
         * sampleweise glaetten (IDLE wird uebersprungen). */
        if (vo->state != PL_VOICE_IDLE) {
            const float vDepth  = PL_ATOMIC_LOAD_RLX(&pool->velocityDepth);
            const int   atMode  = PL_ATOMIC_LOAD_RLX(&pool->aftertouchMode);
            const float chPress = PL_ATOMIC_LOAD_RLX(&pool->channelPressure);
            const float atTgt   = (vo->polyAftertouch > chPress)
                                  ? vo->polyAftertouch : chPress;
            const float velGain = pl_vp_compute_vel_gain(vo->velocity, vDepth);
            float exprTgt;

            vo->voiceAtCur += pool->atCoef * (atTgt - vo->voiceAtCur);
            if (atTgt == 0.0f && vo->voiceAtCur < 1e-6f)
                vo->voiceAtCur = 0.0f;

            exprTgt = velGain;
            if (atMode == PL_AFTERTOUCH_VOLUME)
                exprTgt = velGain + (PL_AT_VOL_BOOST - velGain) * vo->voiceAtCur;

            vo->exprGainCur += pool->exprCoef * (exprTgt - vo->exprGainCur);
            if (fabsf(exprTgt - vo->exprGainCur) < 1e-6f)
                vo->exprGainCur = exprTgt;
        }
    }
}

float pl_voice_pool_voice_sample(PL_VoicePool* pool, int voice, int ch, float raw)
{
    PL_Voice* vo;
    float y;

    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0.0f;
    if (ch < 0 || ch >= PL_MAX_CHANNELS)
        return 0.0f;

    vo = &pool->voices[voice];
    if (vo->gain <= 0.0f && vo->state != PL_VOICE_PRIMING)
        return 0.0f;

    /* 1. Ordnung Allpass: y[n] = a*x[n] + x[n-1] - a*y[n-1]
       (reine Phasendrehung, kein Latenzversatz -> P6-Impuls-Einsatz bleibt
       deckungsgleich). apCoef==0 (nur fuer ungueltige voice) laeuft ungefiltert.
       Der Allpass-Zustand wird AUCH waehrend des Primings fortgeschrieben
       (Ausgang wird danach verworfen), damit er nach dem Priming exakt dem
       Dauerlauf entspricht. */
    if (vo->apCoef != 0.0f) {
        if (voice == 0 && pool->v0ApBlend < 1.0f) {
            const float b = pool->v0ApBlend;
            float x1 = vo->apX1[ch];
            float y1 = vo->apY1[ch];
            float apY = vo->apCoef * raw + x1 - vo->apCoef * y1;
            if (!isfinite(apY) || fabsf(apY) < 1.0e-20f)
                apY = 0.0f;
            vo->apX1[ch] = raw;
            vo->apY1[ch] = apY;
            y = (b <= 0.0f) ? raw : (raw + b * (apY - raw));
        } else {
            float x1 = vo->apX1[ch];
            float y1 = vo->apY1[ch];
            y = vo->apCoef * raw + x1 - vo->apCoef * y1;
            vo->apX1[ch] = raw;
            vo->apY1[ch] = y;
        }
    } else {
        y = raw;
    }

    if (!isfinite(y))
        y = 0.0f;

    /* Priming: Ausgang bleibt stumm, bis die Latenz durchlaufen ist. */
    if (vo->state == PL_VOICE_PRIMING && vo->primeRemaining > 0)
        return 0.0f;

    {
        const float g = (vo->exprGainCur == 1.0f)
                        ? vo->gain : (vo->gain * vo->exprGainCur);
        return y * g * vo->panGain[ch];
    }
}

float pl_voice_pool_gain_sum(const PL_VoicePool* pool)
{
    int v;
    int maxV;
    float s = 0.0f;
    if (pool == NULL)
        return 1.0f;
    maxV = pl_vp_effective_max(pool);
    for (v = 0; v < maxV; v++)
        s += pool->voices[v].gain;   /* Summe der klingenden Noten */
    return (s > 1.0f) ? s : 1.0f;
}

int pl_voice_pool_process_limit(const PL_VoicePool* pool)
{
    int maxV, v;
    if (pool == NULL)
        return 0;
    maxV = pl_vp_effective_max(pool);
    for (v = PL_MAX_VOICES - 1; v >= maxV; --v) {
        if (pool->voices[v].state != PL_VOICE_IDLE)
            return v + 1;
    }
    return maxV;
}

int pl_voice_pool_active_count(const PL_VoicePool* pool)
{
    int v, c = 0;
    int maxV;
    if (pool == NULL)
        return 0;
    maxV = pl_voice_pool_process_limit(pool);
    for (v = 0; v < maxV; v++)
        if (pool->voices[v].state != PL_VOICE_IDLE)
            c++;
    return c;
}

int pl_voice_pool_voice_needs_process(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return (pool->voices[voice].state != PL_VOICE_IDLE) ? 1 : 0;
}

int pl_voice_pool_voice_prime_remaining(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return pool->voices[voice].primeRemaining;
}

PL_Voice* pl_voice_pool_get_voice(PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return NULL;
    return &pool->voices[voice];
}

PL_LpcShared* pl_voice_pool_get_lpc_shared(PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->lpcShared : NULL;
}

int pl_voice_pool_get_nvoice(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->maxVoices) : 0;
}

int pl_voice_pool_get_formant_src_diag(const PL_VoicePool* pool, float* srcK,
                                       int maxK, float* factorOut,
                                       long long* timeOut, int* activeOut)
{
    int v, n = 0;
    float fac = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;

    if (pool == NULL || srcK == NULL || maxK <= 0) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    if (maxK > PL_LPC_ORDER)
        maxK = PL_LPC_ORDER;

    if (pool->lpcShared != NULL) {
        double kd[PL_LPC_ORDER];
        int got = pl_lpc_shared_debug_k(pool->lpcShared, kd, maxK);
        int i;
        n = (got < maxK) ? got : maxK;
        for (i = 0; i < n; ++i)
            srcK[i] = (float)kd[i];
        lpcActive = pl_lpc_shared_last_active(pool->lpcShared);
        lpcTime = pl_lpc_shared_time(pool->lpcShared);
        if (lpcActive) {
            const int mv = pl_vp_effective_max(pool);
            for (v = 0; v < mv; ++v) {
                if (pool->voices[v].lpc != NULL) {
                    fac = pool->voices[v].factor;
                    break;
                }
            }
        }
    }

    if (factorOut != NULL) *factorOut = fac;
    if (timeOut != NULL) *timeOut = lpcTime;
    if (activeOut != NULL) *activeOut = lpcActive;
    return n;
}

void pl_voice_pool_set_nn_voiced(PL_VoicePool* pool, int voiced)
{
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->diagNnVoiced, voiced ? 1 : 0);
}

int pl_voice_pool_compute_formant_nn_diag(PL_VoicePool* pool, const float* srcK,
                                          int nSrcK, float factor,
                                          long long lpcTime, int lpcActive,
                                          float* nnK, int maxNnK)
{
    if (pool == NULL || srcK == NULL || nnK == NULL || !lpcActive
        || nSrcK < PL_VP_NN_K_COUNT || maxNnK < PL_VP_NN_K_COUNT)
        return 0;

    /* WP-81f / WP-103: Classic LPC (0) und Cepstrum LPC haben keine NN-Kurve. */
    if (!pl_vp_is_nn_model(pool->formantModel)) {
        int i;
        for (i = 0; i < PL_VP_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
    /* C3: > 54 kHz Cepstrum-Fallback -> keine 48-kHz-NN-Diagnose ausgeben. */
    if (pool->sampleRate > PL_FNN_MAX_SAFE_SR) {
        int i;
        for (i = 0; i < PL_VP_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    {
        float pred[PL_VP_NN_K_COUNT];
        long long dt = (pool->diagNnTime > 0) ? (lpcTime - pool->diagNnTime) : 1;
        const int voiced = PL_ATOMIC_LOAD_RLX(&pool->diagNnVoiced);
        const float target = voiced ? 1.0f : 0.0f;
        const double tauSec = (target > pool->diagNnBlend) ? 0.015 : 0.035;
        float coef, b;
        int i;

        if (dt < 1)
            dt = 1;
        if (dt > 48000)          /* lange Pause: nicht "aufholen" */
            dt = 48000;
        pool->diagNnTime = lpcTime;
        if (!pool->diagNnInit) {
            pl_formant_nn_init(&pool->diagNn, pool->sampleRate,
                               PL_FNN_SMOOTH_MS);
            pool->diagNnInit = 1;
            pool->diagNnBlend = target;
        }
        pl_formant_nn_predict(&pool->diagNn, srcK, factor, (int)dt, pred);

        coef = (float)(1.0 - exp(-(double)dt / (tauSec * pool->sampleRate)));
        pool->diagNnBlend += (target - pool->diagNnBlend) * coef;
        if (target == 0.0f && pool->diagNnBlend < 1.0e-5f)
            pool->diagNnBlend = 0.0f;
        else if (target == 1.0f && pool->diagNnBlend > 1.0f - 1.0e-5f)
            pool->diagNnBlend = 1.0f;

        b = pool->diagNnBlend;
        for (i = 0; i < PL_VP_NN_K_COUNT; ++i)
            nnK[i] = (1.0f - b) * srcK[i] + b * pred[i];
        return PL_VP_NN_K_COUNT;
    }
#else
    (void)factor;
    (void)lpcTime;
    return 0;
#endif
}

int pl_voice_pool_get_formant_diag(PL_VoicePool* pool, float* srcK,
                                   float* nnK, int maxK, float* factorOut)
{
    float fac = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;
    int n = pl_voice_pool_get_formant_src_diag(pool, srcK, maxK, &fac,
                                               &lpcTime, &lpcActive);

    if (nnK != NULL && maxK > 0) {
        int i;
        /* WP-81f: immer definiert zurueckgeben; ohne aktive NN-Kurve (Classic
         * LPC, kein LPC, keine NN-Inferenz) bleibt nnK sauber genullt. */
        for (i = 0; i < maxK && i < PL_VP_NN_K_COUNT; ++i)
            nnK[i] = 0.0f;
        if (maxK >= PL_VP_NN_K_COUNT && n >= PL_VP_NN_K_COUNT && lpcActive) {
            if (pl_voice_pool_compute_formant_nn_diag(pool, srcK, n, fac,
                                                      lpcTime, lpcActive,
                                                      nnK, maxK) > 0) {
                if (factorOut != NULL)
                    *factorOut = fac;
            }
        }
    }
    return n;
}
