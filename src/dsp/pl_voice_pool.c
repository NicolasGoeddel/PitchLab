/*
 * PitchLab - Voice-Pool: lifecycle, decorrelation, parameters & state queries
 * (WP-121 Stage 3 split from monolithic pl_voice_pool.c).
 */

#include "pl_voice_pool_internal.h"

static int pool_env_values_are_default(float a, float d, float s, float r)
{
    return (a <= 0.5f && d <= 0.5f && s >= 99.5f
            && fabsf(r - 20.0f) <= 0.5f) ? 1 : 0;
}

int pl_vp_env_is_default(const PL_VoicePool* pool)
{
    if (pool == NULL)
        return 1;
    return pool_env_values_are_default(
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envAttackMs),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envDecayMs),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envSustainPct),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envReleaseMs));
}

/* Rechnet die 1-Pol-/Linear-Koeffizienten neu, sobald sich die Parameter
 * geaendert haben. Laeuft im Audio-Thread nur einmal je Aenderung. */
void pl_vp_env_refresh(PL_VoicePool* pool)
{
    const unsigned gen = (unsigned)PL_ATOMIC_LOAD_RLX(&pool->envGen);
    float a, d, s, r;
    double sr;

    if (pool->envSeenGen == gen)
        return;
    a = PL_ATOMIC_LOAD_RLX(&pool->envAttackMs);
    d = PL_ATOMIC_LOAD_RLX(&pool->envDecayMs);
    s = PL_ATOMIC_LOAD_RLX(&pool->envSustainPct);
    r = PL_ATOMIC_LOAD_RLX(&pool->envReleaseMs);
    pool->envCachedA = a;
    pool->envCachedD = d;
    pool->envCachedS = s;
    pool->envCachedR = r;
    pool->envIsDefault = pool_env_values_are_default(a, d, s, r);
    sr = (pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;
    {
        const double attackMs = (a > 5.0f) ? (double)a : 5.0;
        const double attackSamples = attackMs * 0.001 * sr;
        pool->envAttackInc = (float)(1.0 / ((attackSamples > 1.0)
                                            ? attackSamples : 1.0));
    }
    {
        const double tauMs = ((d > 0.5f) ? (double)d : 1.0) / 3.0;
        pool->envDecayCoef =
            (float)(1.0 - exp(-1.0 / (tauMs * 0.001 * sr)));
        if (!(pool->envDecayCoef > 0.0f))
            pool->envDecayCoef = 1.0f;
    }
    pool->envSustainCoef =
        (float)(1.0 - exp(-1.0 / (0.010 * sr)));
    if (!(pool->envSustainCoef > 0.0f))
        pool->envSustainCoef = 1.0f;
    {
        const double relMs = (r > 0.5f) ? (double)r : 20.0;
        const double tauMs = relMs / 4.6;
        pool->envReleaseCoef =
            (float)(1.0 - exp(-1.0 / (tauMs * 0.001 * sr)));
        if (!(pool->envReleaseCoef > 0.0f))
            pool->envReleaseCoef = 1.0f;
    }
    pool->envSustain01 = (float)((s <= 0.0f) ? 0.0
                                 : ((s >= 100.0f) ? 1.0 : (double)s * 0.01));
    pool->envSeenGen = gen;
}

/* Ein Sample der ADSR-Envelope im ACTIVE-Zustand. */
void pl_vp_env_active_step(PL_VoicePool* pool, PL_Voice* vo)
{
    const float sustain = pool->envSustain01;

    switch (vo->envStage) {
    case PL_ENV_RETRIGGER_DIP:
        vo->gain -= vo->envRelStep;
        if (vo->gain <= 0.0f) {
            vo->gain = 0.0f;
            vo->envStage = PL_ENV_ATTACK;
        }
        break;
    case PL_ENV_ATTACK:
        if (pool->envCachedA > 0.5f) {
            vo->gain += pool->envAttackInc;
            if (vo->gain < 1.0f)
                break;
            vo->gain = 1.0f;
        } else {
            if (vo->gain < 1.0f) {
                vo->gain += vo->gainInc;
                if (vo->gain > 1.0f)
                    vo->gain = 1.0f;
            }
            if (vo->gain < 1.0f)
                break;
        }
        if (pool->envCachedD > 0.5f && sustain < 0.999f) {
            vo->envStage = PL_ENV_DECAY;
        } else {
            vo->envStage = PL_ENV_SUSTAIN;
            if (sustain >= 0.999f)
                vo->gain = 1.0f;
        }
        break;
    case PL_ENV_DECAY:
        vo->gain += pool->envDecayCoef * (sustain - vo->gain);
        if (fabsf(vo->gain - sustain) < 1.0e-4f) {
            vo->gain = sustain;
            vo->envStage = PL_ENV_SUSTAIN;
        }
        break;
    case PL_ENV_SUSTAIN:
        if (fabsf(vo->gain - sustain) > 1.0e-6f) {
            vo->gain += pool->envSustainCoef * (sustain - vo->gain);
            if (fabsf(vo->gain - sustain) < 1.0e-5f)
                vo->gain = sustain;
        } else {
            vo->gain = sustain;
        }
        break;
    case PL_ENV_LEGACY:
    default:
        vo->envStage = PL_ENV_SUSTAIN;
        break;
    }
    if (vo->gain < 0.0f) vo->gain = 0.0f;
    if (vo->gain > 1.0f) vo->gain = 1.0f;
}

/* Startet die Release-Phase. Bei aktivem ADSR wird die Linie/Exponent-
 * Konstante der Stimme festgehalten; gehaltene Voices und Default-ADSR
 * bleiben exakt auf dem Legacy-Pfad (20-ms-releaseInc). */
void pl_vp_begin_release(PL_VoicePool* pool, PL_Voice* vo)
{
    if (pool == NULL || vo == NULL)
        return;
    /* WP-119: Die vor dem Release aktive ADSR-Stufe immer merken, bevor
     * envStage ueberschrieben wird (auch wenn ADSR-Parameter mitten im
     * Release wechseln). */
    if (vo->envStage != PL_ENV_RELEASE) vo->envPreRelStage = vo->envStage;
    if (!vo->isHeldVoice && !pl_vp_env_is_default(pool)) {
        const float relMs =
            PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envReleaseMs);
        double totalSamples = (double)relMs * 1.15 * 0.001
                              * pool->sampleRate;
        if (totalSamples < 1.0)
            totalSamples = 1.0;
        vo->envStage = PL_ENV_RELEASE;
        vo->envRelStart = vo->gain;
        vo->envRelStep = (vo->gain > 0.0f)
            ? (float)((double)vo->gain / totalSamples) : 0.0f;
    }
}

/* WP-119: Sample-genaues Re-Attach-Fenster (15 ms, skalenabhaengig zur
 * Samplerate). Begrenzt auf mindestens 1 Sample. */
int pl_vp_reattach_max_samples(const PL_VoicePool* pool)
{
    const double sr = (pool != NULL && pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;
    const int n = (int)((double)PL_SAME_NOTE_REATTACH_MS * 0.001 * sr + 0.5);
    return (n > 0) ? n : 1;
}

/* WP-119: prueft, ob eine ausklingende Stimme derselben Note noch innerhalb
 * des nahtlosen Wiederaufnahme-Fensters liegt und hoerbar laeuft. */
int pl_vp_can_reattach_same_note(const PL_VoicePool* pool, const PL_Voice* vo, int note,
                                        int maxRelSamples)
{
    if (pool == NULL || vo == NULL) return 0;
    return (vo->state == PL_VOICE_RELEASING && vo->note == note &&
            vo->releaseSamples <= maxRelSamples && vo->gain > 1.0e-4f)
               ? 1
               : 0;
}

/* WP-119: holt eine kurzzeitig in PL_VOICE_RELEASING befindliche Stimme
 * derselben Note bruchlos in denselben Slot zurueck (kein DSP-Reset, kein
 * Priming, kein Humanizer-Retrigger). Gilt auch bei aktivem Per-Voice-ADSR:
 * die Envelope setzt an der vor Note-Off aktiven Stufe nahtlos fort.
 * WP-87b polish: refresh startOrder so a same-sample reattach counts as "new"
 * for subsequent voice stealing (no stale oldest-age kill). */
void pl_vp_reattach_releasing(PL_VoicePool* pool, PL_Voice* vo, int vel, float factor)
{
    if (vo->gain < 0.0f) vo->gain = 0.0f;
    if (vo->gain > 1.0f) vo->gain = 1.0f;
    vo->state = PL_VOICE_ACTIVE;
    vo->primeRemaining = 0;
    vo->factor = factor;
    vo->pendingFactor = factor;
    vo->velocity = vel;
    vo->pendingVelocity = vel;
    vo->polyAftertouch = 0.0f;
    vo->isHeldVoice = 0;
    vo->pendingIsHeldVoice = 0;
    vo->releaseAgeMs = 0.0f;
    vo->releaseSamples = 0;
    vo->startOrder = ++pool->orderCounter;
    /* Kurze 10-ms-Anticlick-Rampe statt 85-ms-Kaltstart, falls der Pegel
     * waehrend einer 1..15-ms-Luecke bereits leicht abgefallen ist. */
    vo->gainInc = (pool->primeFadeInc > 0.0f) ? pool->primeFadeInc : vo->attackInc;
    /* Aktives Per-Voice-ADSR nahtlos fortsetzen (ATTACK/DECAY/SUSTAIN). */
    if (vo->envStage == PL_ENV_RELEASE) {
        if (vo->envPreRelStage == PL_ENV_ATTACK || vo->envPreRelStage == PL_ENV_DECAY ||
            vo->envPreRelStage == PL_ENV_SUSTAIN) {
            vo->envStage = vo->envPreRelStage;
        } else {
            vo->envStage = PL_ENV_SUSTAIN;
        }
    } else if (vo->envStage == PL_ENV_LEGACY) {
        vo->envStage = PL_ENV_SUSTAIN;
    }
    vo->envRelStart = 0.0f;
    vo->envRelStep = 0.0f;
}

/* WP-114d: startet einen klickfreien Re-Attack auf einer bereits klingenden
 * Harmony-Stimme. Pitch/Faktor bleiben unberuehrt, damit Glide weiterlaeuft. */
void pl_vp_trigger_harmony_reattack(const PL_VoicePool* pool,
                                           PL_Voice* vo)
{
    const float aMs =
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envAttackMs);
    const double sr = (pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;

    if (vo == NULL)
        return;
    vo->isHeldVoice = 0;
    vo->pendingIsHeldVoice = 0;
    if (aMs > 0.5f) {
        const double attackMs = (aMs > 5.0f) ? (double)aMs : 5.0;
        double attackSamples = attackMs * 0.001 * sr;
        float attackInc = (float)(1.0 / ((attackSamples > 1.0)
                                          ? attackSamples : 1.0));
        if (vo->gain <= 0.05f) {
            /* Already faded out (e.g. Sustain = 0 %): attack immediately,
             * no dip delay. */
            vo->envStage = PL_ENV_ATTACK;
            vo->gainInc = attackInc;
        } else {
            /* 15 ms smooth dip to 0.0, then attack from 0.0. */
            const double dipSamples = 0.015 * sr;
            vo->envStage = PL_ENV_RETRIGGER_DIP;
            vo->envRelStep = (dipSamples > 1.0)
                ? (float)((double)vo->gain / dipSamples) : vo->gain;
            vo->gainInc = attackInc;
        }
    } else {
        /* Percussive/plucked synth (Attack <= 0.5 ms): fast 5 ms anti-click
         * ramp from the current level up to 1.0, then Decay/Sustain. */
        vo->envStage = PL_ENV_ATTACK;
        vo->gainInc = (float)(1.0 / (0.005 * sr));
    }
    vo->envRelStart = 0.0f;
}

/* Wirksame Stimmenzahl: der gewuenschte Parameterwert maxVoices, zusaetzlich
 * durch die optionale harte Obergrenze (WP-46) begrenzt. 0 = neutral. Jede
 * Audio-Funktion laedt den Wert EINMAL in eine lokale Kopie (konsistente
 * Schleifengrenzen innerhalb der Funktion). Kein Lock, keine Allokation. */
int pl_vp_effective_max(const PL_VoicePool* pool)
{
    int mv   = PL_ATOMIC_LOAD_RLX(&pool->maxVoices);
    int ceil = PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling);

    if (ceil > 0 && ceil < mv)
        mv = ceil;
    if (mv < 1)
        mv = 1;
    return mv;
}

/* Paket I.4: wirksame LPC-Ordnung. NN-Formantmodelle sind auf Ordnung 64
 * kalibriert und brauchen den vollen Vektor; sobald im Preserve-Modus ein
 * NN-Modell aktiv ist, wird hart auf 64 gesperrt. Classic LPC (Modell 0)
 * respektiert weiterhin die Nutzer-Ordnung 4..64. */
/* WP-103: Anzahl der NN-Modelle in der Choice-Tabelle (0 = Classic LPC,
 * 1..nnCount = NN-Modelle, nnCount + 1 = Cepstrum LPC). */
static int voice_pool_nn_model_count(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return pl_formant_nn_model_count();
#else
    return PL_FNN_MODEL_COUNT;
#endif
}

int pl_vp_is_nn_model(int modelIdx)
{
    return (modelIdx >= 1 && modelIdx <= voice_pool_nn_model_count()) ? 1 : 0;
}

int pl_voice_pool_formant_cepstrum_index(void)
{
    return voice_pool_nn_model_count() + 1;
}

/* Paket I.4: wirksame LPC-Ordnung. Bei aktivem Formant-NN-Modell ist das
 * Eingangs-k fest auf 64 trainiert - der Regler wird dann auf PL_LPC_ORDER
 * hochgezogen (Classic LPC und Cepstrum LPC folgen der gewaehlten Ordnung). */
static int voice_pool_effective_lpc_order(const PL_VoicePool* pool)
{
    if (pool == NULL)
        return PL_LPC_ORDER;
    if (pool->formantMode == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE
        && pl_vp_is_nn_model(pool->formantModel)
        && !(pool->sampleRate > PL_FNN_MAX_SAFE_SR))
        return PL_LPC_ORDER;
    return pool->lpcOrder;
}

/* ------------------------------------------------------------------------- */
/*                        Deterministische Dekorrelation                       */
/* ------------------------------------------------------------------------- */

/* Fester Allpass-Koeffizient aus der Stimmen-ID (KEIN Zufall -> T7/P5
 * Determinismus bleibt erhalten). Es gibt keine Carrier-Stimme mehr; jede
 * Stimme ist eine gespielte Note. Koeffizienten fuer 0..PL_MAX_VOICES-1:
 * Stimme 0 = 0.22 (entspricht der frueheren ersten Harmoniestimme), monoton
 * +0.06, immer < 1 (stabil). */
static float ap_coef_for(int voice)
{
    if (voice < 0)
        return 0.0f;
    if (voice < 8)
        return 0.22f + 0.06f * (float)voice;   /* 0.22..0.64: bit-identisch fuer 0..7 */
    return 0.67f + 0.03f * (float)(voice - 8); /* 0.67..0.88: stabil < 1.0 fuer 8..15 */
}

float pl_vp_compute_vel_gain(int velocity, float depth01)
{
    float vn, d;
    if (!isfinite(depth01) || depth01 <= 0.0f)
        return 1.0f;
    d = (depth01 > 1.0f) ? 1.0f : depth01;
    if (velocity < 1)   velocity = 1;
    if (velocity > 127) velocity = 127;
    vn = (float)velocity / 127.0f;
    return (1.0f - d) + d * (vn * vn);
}

/* Equal-Power-Pan-Gains einer Position pos in [-1,1] (nur stereo). */
static void pan_gains_from_pos(const PL_VoicePool* pool, float pos,
                               float out[PL_MAX_CHANNELS])
{
    int ch;
    if (pool->nChannels < 2) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            out[ch] = 1.0f;
        return;
    }
    if (pos < -1.0f) pos = -1.0f;
    if (pos >  1.0f) pos =  1.0f;
    {
        const float ang = (pos + 1.0f) * 0.78539816f; /* (pos+1)*pi/4 */
        out[0] = cosf(ang);
        out[1] = sinf(ang);
    }
}

/* Setzt alle Stimmen mittig (Ausgangszustand). */
static void pan_center_all(PL_VoicePool* pool)
{
    int v, ch;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            vo->panGain[ch]       = (pool->nChannels < 2) ? 1.0f : 0.70710678f;
            vo->panTargetGain[ch] = (pool->nChannels < 2) ? 1.0f : 0.70710678f;
        }
    }
}

void pl_vp_reset_all_factors(PL_Voice* vo, float factor)
{
    if (vo == NULL)
        return;
    vo->appliedFactor = factor;   /* Paket I.4: Telemetrie-Spiegel */
    if (vo->engine != NULL)
        sparta_pitchShift_resetFactor(vo->engine, factor);
    if (vo->psola != NULL)
        pl_psola_voice_reset_factor(vo->psola, factor);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_reset_factor(vo->psolaLpc, factor);
    if (vo->psync != NULL)
        pl_psync_reset_factor((PL_Psync*)vo->psync, factor);
    if (vo->psyncLpc != NULL)
        pl_psync_reset_factor((PL_Psync*)vo->psyncLpc, factor);
    if (vo->wsola != NULL)
        pl_wsola_voice_reset_factor(vo->wsola, factor);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_reset_factor(vo->wsolaLpc, factor);
    if (vo->multires != NULL)
        pl_multires_voice_reset_factor(vo->multires, factor);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_reset_factor(vo->multiresLpc, factor);
}

/* WP-87b polish: shared start state for the formant path (reused AND fresh
 * voice slots). When a formant mode is active AND the shared LPC analysis is
 * already full, the voice starts directly on the LPC path (formantWarm == -1
 * keeps btgt at 0.0f, so no 200-ms direct-path pre-roll). Otherwise it starts
 * on the direct path with the original warm-up. */
void pl_vp_init_formant_path(const PL_VoicePool* pool, PL_Voice* vo)
{
    const int modeActive = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(pool->formantMode) ||
                           (pool->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    const int sharedFull = (pool->lpcShared != NULL) && pl_lpc_shared_window_full(pool->lpcShared);
    if (modeActive && sharedFull) {
        vo->formantBlend = 0.0f;
        vo->formantWarm = -1;
    } else {
        vo->formantBlend = 1.0f;
        vo->formantWarm = 0;
    }
}

/* Setzt alle DSP-Puffer und Formant-Zustaende einer Stimme sauber auf null
 * zurueck (allokationsfrei, Audio-Thread). Laeuft bei MIDI Note-On auf einer
 * zuvor benutzten Stimme sowie beim Abschluss eines Voice-Steals. */
void pl_vp_reset_dsp_state(const PL_VoicePool* pool, PL_Voice* vo,
                                  float factor)
{
    if (pool == NULL || vo == NULL)
        return;

    memset(vo->outFIFO, 0, sizeof(vo->outFIFO));
    memset(vo->apX1, 0, sizeof(vo->apX1));
    memset(vo->apY1, 0, sizeof(vo->apY1));
    memset(vo->lpcResid, 0, sizeof(vo->lpcResid));
    memset(vo->lpcOut, 0, sizeof(vo->lpcOut));

    if (vo->psola != NULL)
        pl_psola_voice_reset(vo->psola);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_reset(vo->psolaLpc);
    if (vo->psync != NULL)
        pl_psync_reset((PL_Psync*)vo->psync);
    if (vo->psyncLpc != NULL)
        pl_psync_reset((PL_Psync*)vo->psyncLpc);
    if (vo->wsola != NULL)
        pl_wsola_voice_reset(vo->wsola);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_reset(vo->wsolaLpc);
    if (vo->multires != NULL)
        pl_multires_voice_reset(vo->multires);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_reset(vo->multiresLpc);
    /* WP-101b: auch der Phase Vocoder wird zurueckgesetzt. Sonst kollidiert
     * bei schnellem Re-Trigger/Steal der alte gInFIFO-/gOutputAccum-Zustand
     * mit der neuen Note (Klick). reset() ist allokations- und lockfrei und
     * erhaelt Hop-Offset sowie Formant-Einstellungen. */
    if (vo->engine != NULL)
        sparta_pitchShift_reset(vo->engine);
    if (vo->lpc != NULL)
        pl_lpc_reset((PL_Lpc*)vo->lpc);

    /* WP-101b: Eingangsblende neu scharf schalten. */
    vo->inFadePos = 0;

    vo->directWasRun = 0;
    vo->directHasRun = 0;
    vo->directWarm = 0;
    vo->lpcWasRun = 0;
    vo->lpcHasRun = 0;
    vo->removeGain = 0.0f;
    vo->warmInRms = 0.0f;
    vo->warmPathRms = 0.0f;
    vo->lastActiveFormant = 0;

    pl_vp_init_formant_path(pool, vo);

    pl_vp_reset_all_factors(vo, factor);
}

static void voice_apply_glide_ms(PL_Voice* vo, float ms)
{
    if (vo == NULL)
        return;
    if (vo->engine != NULL)
        sparta_pitchShift_setSmoothingTimeSec(vo->engine, (double)ms * 0.001);
    if (vo->psola != NULL)
        pl_psola_voice_set_glide_ms(vo->psola, ms);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_set_glide_ms(vo->psolaLpc, ms);
    if (vo->psync != NULL)
        pl_psync_set_glide_ms((PL_Psync*)vo->psync, ms);
    if (vo->psyncLpc != NULL)
        pl_psync_set_glide_ms((PL_Psync*)vo->psyncLpc, ms);
    if (vo->wsola != NULL)
        pl_wsola_voice_set_glide_ms(vo->wsola, ms);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_set_glide_ms(vo->wsolaLpc, ms);
    if (vo->multires != NULL)
        pl_multires_voice_set_glide_ms(vo->multires, ms);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_set_glide_ms(vo->multiresLpc, ms);
}

/* ------------------------------------------------------------------------- */
/*                             Lifecycle                                     */
/* ------------------------------------------------------------------------- */

PL_VoicePool* pl_voice_pool_create(void)
{
    PL_VoicePool* pool = (PL_VoicePool*)calloc(1, sizeof(PL_VoicePool));
    int v;

    if (pool == NULL)
        return NULL;

    pool->sampleRate = 48000.0;
    pool->nChannels  = 1;
    PL_ATOMIC_STORE_RLX(&pool->maxVoices, 4);
    /* WP-46: Default ist NEUTRAL (nur maxVoices wirkt, wie bisher). */
    PL_ATOMIC_STORE_RLX(&pool->voiceCeiling, 0);
    pool->fftSize    = PL_POLY_FFT_SIZE;
    pool->osamp      = PL_POLY_OSAMP;
    pool->psyncWindowMs = 40;
    pool->multiResShortFft = PL_MULTIRES_SHORT_AUTO;
    pool->multiResSplitHz  = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    pool->glideMs    = 80.0f;
    /* WP-92: Default Off -> identisches Verhalten wie vor dem Paket. */
    pool->portamentoMode = PL_PORTAMENTO_OFF;
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
    /* WP-100: Default Off (1x); Reconciler-Zustand neutral. */
    PL_ATOMIC_STORE_RLX(&pool->unisonMode, PL_UNISON_OFF);
    pool->lastReconcileMode = PL_UNISON_OFF;
    pool->lastReconcileMaxV = 4;
    pool->unisonFillTimerMs = 0.0f;
    pool->unisonFillPending = 0;
    pool->spread     = 0.0f;
    pool->phaseLock  = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    pool->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    pool->formantModel = 0;
    pool->formantShift = 1.0;
    pool->formantMix   = 1.0;
    pool->lpcOrder     = PL_LPC_ORDER;
    pool->lpcShared    = NULL;
    pool->panCoef    = 0.0f;
    PL_ATOMIC_STORE_RLX(&pool->velocityDepth, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    pool->atCoef     = 0.0f;
    pool->exprCoef   = 0.0f;
    pool->exprTuneCoef = 0.0f;
    PL_ATOMIC_STORE_RLX(&pool->envAttackMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->envDecayMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->envSustainPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&pool->envReleaseMs, 20.0f);
    PL_ATOMIC_STORE_RLX(&pool->envGen, 1);
    PL_ATOMIC_STORE_RLX(&pool->harmonyEnvEnabled, 0);
    pool->envSeenGen = 0u;
    pool->envIsDefault = 1;
    pool->envCachedA = 0.0f;
    pool->envCachedD = 0.0f;
    pool->envCachedS = 100.0f;
    pool->envCachedR = 20.0f;
    pool->envAttackInc = 1.0f;
    pool->envDecayCoef = 0.0f;
    pool->envSustainCoef = 0.0f;
    pool->envReleaseCoef = 0.0f;
    pool->envSustain01 = 1.0f;
    pool->v0ApBlend = 1.0f;
    pool->v0ApStep  = 1.0f;
    pool->v0ApInit  = 0;
    pool->orderCounter = 0;

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->engine = NULL;
        vo->note = -1;
        vo->pendingNote = -1;
        vo->factor = 1.0f;
        vo->pendingFactor = 1.0f;
        vo->startFactor = 1.0f;
        vo->pendingStartFactor = 1.0f;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = 1.0f;
        vo->pendingGlideCurMidi = -1.0f;
        vo->appliedFactor = 1.0f;
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;   /* WP-46 S5: Default neutral */
        vo->state = PL_VOICE_IDLE;
        vo->primeRemaining = 0;
        vo->gain = 0.0f;
        vo->startOrder = 0;
        vo->apCoef = ap_coef_for(v);
        vo->isClone = 0;
        vo->pendingIsClone = 0;
        vo->unisonRank = 0;
        vo->pendingUnisonRank = 0;
        vo->formantBlend = 1.0f;   /* Fix WP-48: Start im Direktpfad */
        vo->formantWarm = 0;
        vo->warmInRms = 0.0f;      /* Fix WP-72: Pegel-Einmessung */
        vo->warmPathRms = 0.0f;
        vo->removeGain = 0.0f;     /* WP-75: Pegelausgleich "entfernen" */
        vo->lpcWasRun = 0;
        vo->lpcHasRun = 0;
        vo->directWarm = 0;
        vo->directWasRun = 0;
        vo->directHasRun = 0;
        vo->lastActiveFormant = 0;
        vo->velocity = 127;
        vo->pendingVelocity = 127;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        vo->activeAgeMs = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->envStage = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        pl_vp_clear_voice_identity(vo);
    }
    pan_center_all(pool);
    return pool;
}

void pl_voice_pool_destroy(PL_VoicePool** pool)
{
    int v;
    if (pool == NULL || *pool == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if ((*pool)->voices[v].engine != NULL)
            sparta_pitchShift_destroy(&(*pool)->voices[v].engine);
        if ((*pool)->voices[v].psync != NULL)
            pl_psync_destroy((PL_Psync**)&(*pool)->voices[v].psync);
        if ((*pool)->voices[v].psyncLpc != NULL)
            pl_psync_destroy((PL_Psync**)&(*pool)->voices[v].psyncLpc);
        if ((*pool)->voices[v].psola != NULL)
            pl_psola_voice_destroy(&(*pool)->voices[v].psola);
        if ((*pool)->voices[v].psolaLpc != NULL)
            pl_psola_voice_destroy(&(*pool)->voices[v].psolaLpc);
        if ((*pool)->voices[v].wsola != NULL)
            pl_wsola_voice_destroy(&(*pool)->voices[v].wsola);
        if ((*pool)->voices[v].wsolaLpc != NULL)
            pl_wsola_voice_destroy(&(*pool)->voices[v].wsolaLpc);
        if ((*pool)->voices[v].multires != NULL)
            pl_multires_voice_destroy(&(*pool)->voices[v].multires);
        if ((*pool)->voices[v].multiresLpc != NULL)
            pl_multires_voice_destroy(&(*pool)->voices[v].multiresLpc);
        if ((*pool)->voices[v].lpc != NULL)
            pl_lpc_destroy((PL_Lpc**)&(*pool)->voices[v].lpc);
    }
    if ((*pool)->lpcShared != NULL)
        pl_lpc_shared_destroy(&(*pool)->lpcShared);
    free(*pool);
    *pool = NULL;
}

void pl_voice_pool_set_motor(PL_VoicePool* pool, int motor)
{
    if (pool == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    pool->motor = motor;
}

int pl_voice_pool_get_motor(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->motor : PL_VOICE_MOTOR_VOCODER;
}

void pl_voice_pool_set_psync_window_ms(PL_VoicePool* pool, int windowMs)
{
    if (pool == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    pool->psyncWindowMs = windowMs;
}

int pl_voice_pool_get_psync_window_ms(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->psyncWindowMs : 40;
}

void pl_voice_pool_set_multires_short_fft(PL_VoicePool* pool, int shortChoice)
{
    if (pool == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    pool->multiResShortFft = shortChoice;
}

int pl_voice_pool_get_multires_short_fft(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->multiResShortFft : PL_MULTIRES_SHORT_AUTO;
}

void pl_voice_pool_set_multires_split_hz(PL_VoicePool* pool, float splitHz)
{
    int v;
    float clamped;

    if (pool == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;

    if (fabsf(clamped - pool->multiResSplitHz) <= 0.5f)
        return;
    pool->multiResSplitHz = clamped;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].multires != NULL)
            pl_multires_voice_set_split_hz(pool->voices[v].multires, clamped);
        if (pool->voices[v].multiresLpc != NULL)
            pl_multires_voice_set_split_hz(pool->voices[v].multiresLpc, clamped);
    }
}

float pl_voice_pool_get_multires_split_hz(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->multiResSplitHz : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

/* WP-85 / Audit P2.2: 16-slot bit-reversed voice hop grid.
 * Voices 0..7 map to exact even slots (0,8,4,12,2,10,6,14)/16 == old /8
 * -> 100% bit-identical for 1..8 voices; voices 8..15 fill the odd 1/16
 * slots so zero pairs collide at 16 voices. */
static const int kPlVoiceHopBitRev16[16] = {
    0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15
};

/* Baut alle Engines (vor)neu. Nur in prepare / Nicht-Audio-Thread. */
void pl_voice_pool_prepare(PL_VoicePool* pool, double sampleRate, int nChannels)
{
    int v;
    if (pool == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;

    pool->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    /* WP-114: ADSR-Koeffizienten haengen von der Samplerate ab. */
    pool->envSeenGen = 0u;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_init(&pool->diagNn, pool->sampleRate, PL_FNN_SMOOTH_MS);
    /* WP-81f: prepare() darf die Modellwahl der Diagnose nicht still auf
     * Default (0) zuruecksetzen. Motor-/Fenster-/FFT-Wechsel bauen den Pool
     * neu; die gewaehlte NN-Kurve muss danach dieselbe bleiben. */
    pl_formant_nn_set_model(&pool->diagNn,
                            pl_vp_is_nn_model(pool->formantModel)
                                ? (pool->formantModel - 1) : 0);
    pool->diagNnInit = 1;
    pool->diagNnTime = 0;
    pool->diagNnBlend = 1.0f;
#endif
    PL_ATOMIC_STORE_RLX(&pool->diagNnVoiced, 1);
    pool->nChannels  = nChannels;

    /* Priming-Dauer = gemeldete Gruppenlaufzeit des aktiven Motors (inkl.
     * 128-Sample-Poly-Frame-FIFO fuer PSOLA und PSYNC). Eine reaktivierte
     * Stimme bleibt so lange stumm, bis die Engine diese Latenz mit dem
     * AKTUELLEN Eingang durchlaufen hat. lpcDelay bleibt davon unberuehrt. */
    if (pool->motor == PL_VOICE_MOTOR_PSOLA)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_psola_nominal_latency(pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_PSYNC)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_psync_nominal_latency(pool->psyncWindowMs,
                                                      pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_WSOLA)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_wsola_nominal_latency(pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_MULTIRES)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_multires_nominal_latency(pool->fftSize);
    else
        pool->primeSamples = pl_latency_samples(pool->fftSize);
    /* Kurzer Anticlick-Fade (10 ms) am Priming-Ende. */
    pool->primeFadeInc = 1.0f /
        (float)(PL_PRIME_FADE_MS * 0.001 * pool->sampleRate);
    if (pool->primeFadeInc > 1.0f)
        pool->primeFadeInc = 1.0f;

    /* Zeitkonstante der Pan-Glaettung (~100 ms) als 1-Pol-Koeffizient pro Sample. */
    pool->panCoef = (float)(1.0 - exp(-1.0 /
                    ((double)PL_PAN_SMOOTH_MS * 0.001 * pool->sampleRate)));
    pool->atCoef = (float)(1.0 - exp(-1.0 /
                   ((double)PL_AT_SMOOTH_MS * 0.001 * pool->sampleRate)));
    pool->exprCoef = (float)(1.0 - exp(-1.0 /
                     ((double)PL_EXPR_SMOOTH_MS * 0.001 * pool->sampleRate)));
    /* WP-87b: per-voice tuning smoother at PL_POLY_FRAME_SIZE frame rate. */
    {
        const double dtFrameMs = (double)PL_POLY_FRAME_SIZE * 1000.0 / pool->sampleRate;
        pool->exprTuneCoef = (float)(1.0 - exp(-dtFrameMs / (double)PL_EXPR_TUNE_SMOOTH_MS));
        if (!(pool->exprTuneCoef > 0.0f)) pool->exprTuneCoef = 1.0f;
    }

    pool->v0ApStep = (pool->sampleRate > 0.0)
        ? (float)(1.0 / (0.010 * pool->sampleRate)) : 1.0f;
    pool->v0ApInit = 0;
    pool->v0ApBlend = (PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling) == 1)
        ? 0.0f : 1.0f;

    /* Gemeinsame Analyse neu aufbauen (vor den Stimmen, damit die Verzoegerung
     * aus einer Quelle stammt). Mono-intern: 1 Kanal statt nChannels.
     * Audit E / P1.5: der Phase Vocoder nutzt seinen eingebauten
     * Cepstrum-Formantpfad und braucht keine gemeinsame LPC-Analyse. */
    if (pool->lpcShared != NULL) {
        pl_lpc_shared_destroy(&pool->lpcShared);
        pool->lpcShared = NULL;
    }
    if (pool->motor != PL_VOICE_MOTOR_VOCODER) {
        pool->lpcShared = pl_lpc_shared_create(1, pool->sampleRate,
                                               PL_POLY_FRAME_SIZE);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared,
                                    voice_pool_effective_lpc_order(pool));
    }

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];

        /* Vorhandene Engines immer zuerst freigeben (Konfig kann sich aendern). */
        if (vo->engine != NULL) {
            sparta_pitchShift_destroy(&vo->engine);
            vo->engine = NULL;
        }
        if (vo->psync != NULL) {
            pl_psync_destroy((PL_Psync**)&vo->psync);
            vo->psync = NULL;
        }
        if (vo->psyncLpc != NULL) {
            pl_psync_destroy((PL_Psync**)&vo->psyncLpc);
            vo->psyncLpc = NULL;
        }
        if (vo->psolaLpc != NULL) {
            pl_psola_voice_destroy(&vo->psolaLpc);
            vo->psolaLpc = NULL;
        }
        if (vo->psola != NULL) {
            pl_psola_voice_destroy(&vo->psola);
            vo->psola = NULL;
        }
        if (vo->wsola != NULL) {
            pl_wsola_voice_destroy(&vo->wsola);
            vo->wsola = NULL;
        }
        if (vo->wsolaLpc != NULL) {
            pl_wsola_voice_destroy(&vo->wsolaLpc);
            vo->wsolaLpc = NULL;
        }
        if (vo->multires != NULL) {
            pl_multires_voice_destroy(&vo->multires);
            vo->multires = NULL;
        }
        if (vo->multiresLpc != NULL) {
            pl_multires_voice_destroy(&vo->multiresLpc);
            vo->multiresLpc = NULL;
        }
        /* Audit E / P1.5: LPC-Kette unabhaengig vom PSOLA-Handle freigeben
         * (vorher war sie versehentlich an vo->psola != NULL gebunden). */
        if (vo->lpc != NULL) {
            pl_lpc_destroy((PL_Lpc**)&vo->lpc);
            vo->lpc = NULL;
        }

        /* Audit E / P1.5: nur die Handles des AKTIVEN Motors allokieren. Ein
         * Motorwechsel baut ohnehin eine frische PL_PolyEngine ueber PL_PolySwap;
         * ungenutzte Motoren wuerden sonst 16x RAM und Prepare-Zeit kosten.
         * Schlaegt eine Allokation fehl, bleibt die Stimme sauber stumm. */
        switch (pool->motor) {
        case PL_VOICE_MOTOR_PSOLA:
            vo->psola = pl_psola_voice_create(1, pool->sampleRate,
                                              PL_POLY_FRAME_SIZE);
            if (vo->psola != NULL)
                pl_psola_voice_set_factor(vo->psola, 1.0f);
            /* Fix (WP-48): eigene PSOLA-Voice fuer den LPC-Pfad. */
            vo->psolaLpc = pl_psola_voice_create(1, pool->sampleRate,
                                                 PL_POLY_FRAME_SIZE);
            if (vo->psolaLpc != NULL)
                pl_psola_voice_set_factor(vo->psolaLpc, 1.0f);
            break;
        case PL_VOICE_MOTOR_PSYNC:
            vo->psync = pl_psync_create(1, pool->sampleRate,
                                        PL_POLY_FRAME_SIZE,
                                        pool->psyncWindowMs);
            /* WP-71: zweite pitch-synchrone FFT fuer den Formantpfad
             * P(Residuum), identische Konfiguration wie der Direktpfad. */
            vo->psyncLpc = pl_psync_create(1, pool->sampleRate,
                                           PL_POLY_FRAME_SIZE,
                                           pool->psyncWindowMs);
            break;
        case PL_VOICE_MOTOR_WSOLA:
            vo->wsola = pl_wsola_voice_create(1, pool->sampleRate,
                                              PL_POLY_FRAME_SIZE);
            if (vo->wsola != NULL)
                pl_wsola_voice_set_factor(vo->wsola, 1.0f);
            vo->wsolaLpc = pl_wsola_voice_create(1, pool->sampleRate,
                                                 PL_POLY_FRAME_SIZE);
            if (vo->wsolaLpc != NULL)
                pl_wsola_voice_set_factor(vo->wsolaLpc, 1.0f);
            break;
        case PL_VOICE_MOTOR_MULTIRES:
            vo->multires = pl_multires_voice_create_ex(1, pool->sampleRate,
                                                       PL_POLY_FRAME_SIZE,
                                                       pool->fftSize, pool->osamp,
                                                       pool->multiResShortFft,
                                                       pool->multiResSplitHz);
            if (vo->multires != NULL) {
                pl_multires_voice_set_phase_lock_mode(vo->multires,
                                                      pool->phaseLock);
                pl_multires_voice_set_factor(vo->multires, 1.0f);
                /* WP-85: Long-/Short-Band-Hops je Stimme versetzen. */
                pl_multires_voice_set_hop_stagger(vo->multires, v,
                                                  PL_MAX_VOICES);
            }
            vo->multiresLpc = pl_multires_voice_create_ex(1, pool->sampleRate,
                                                          PL_POLY_FRAME_SIZE,
                                                          pool->fftSize, pool->osamp,
                                                          pool->multiResShortFft,
                                                          pool->multiResSplitHz);
            if (vo->multiresLpc != NULL) {
                pl_multires_voice_set_phase_lock_mode(vo->multiresLpc,
                                                      pool->phaseLock);
                pl_multires_voice_set_factor(vo->multiresLpc, 1.0f);
                /* WP-85: Long-/Short-Band-Hops je Stimme versetzen. */
                pl_multires_voice_set_hop_stagger(vo->multiresLpc, v,
                                                  PL_MAX_VOICES);
            }
            break;
        case PL_VOICE_MOTOR_VOCODER:
        default:
            sparta_pitchShift_create(&vo->engine, 1,
                                     pool->fftSize, pool->osamp,
                                     (float)pool->sampleRate);
            /* WP-85b: Hop-Burst-Stagger fuer den Vocoder-Pfad. Voice 0 (Slot 0)
             * behaelt Offset 0; die acht bit-reversed Slots verteilen die Stimmen
             * gleichmaessig ueber den ganzen Hop [0 .. 7/8] — dasselbe 8er-Raster
             * wie in pl_multires.c. Voice 1 (Slot 4) landet dadurch von selbst auf
             * step/2 (0/50 %), ohne Sonderfall. Die Latenz bleibt exakt
             * fftFrameSize, reset() erhaelt den Offset. */
            if (vo->engine != NULL) {
                const int slotPos = kPlVoiceHopBitRev16[v & 15];
                const int step = (pool->osamp > 0)
                               ? (pool->fftSize / pool->osamp) : 0;
                int off = (step > 0) ? (slotPos * step) / 16 : 0;

                sparta_pitchShift_setHopPhaseOffset(vo->engine, off);
            }
            break;
        }
        /* WP-61: LPC-Kette nur fuer die vier LPC-Motoren. Sie laeuft nur bei
         * formantMode == PRESERVE; die Verzoegerung des Forward-Filters ist
         * die Latenz des aktiven Motors (Koeffizienten-Zeitbezug). */
        if (pool->motor != PL_VOICE_MOTOR_VOCODER) {
            vo->lpc = pl_lpc_create(1, pool->sampleRate,
                                    PL_POLY_FRAME_SIZE);
        }
        /* Delay des Forward-Filters = Gruppenlaufzeit des AKTIVEN Motors.
         * PSYNC meldet seine feste Verzoegerung (NfftMax + maxHop), PSOLA und
         * WSOLA jeweils ihre eigene. Die Analyse laeuft auf dem Eingang, die
         * Synthese auf dem um genau diesen Betrag verzoegerten Ausgang ->
         * Koeffizienten-Zeitbezug bleibt sample-genau (lpc_sync_coefs). */
        if (vo->lpc != NULL) {
            int lpcDelay = 0;
            if (pool->motor == PL_VOICE_MOTOR_PSYNC)
                lpcDelay = pl_psync_nominal_latency(pool->psyncWindowMs,
                                                    pool->sampleRate);
            else if (pool->motor == PL_VOICE_MOTOR_WSOLA)
                lpcDelay = pl_wsola_nominal_latency(pool->sampleRate);
            else if (pool->motor == PL_VOICE_MOTOR_MULTIRES)
                lpcDelay = pl_multires_nominal_latency(pool->fftSize);
            else if (vo->psola != NULL)
                lpcDelay = pl_psola_voice_latency(vo->psola);
            pl_lpc_set_delay((PL_Lpc*)vo->lpc, lpcDelay);
        }
        /* WP-62: gespiegelte Formant-Shift-Ratio vererben. */
        if (vo->lpc != NULL) {
            pl_lpc_set_formant_shift((PL_Lpc*)vo->lpc, pool->formantShift);
            pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, 1.0);
            /* WP-70a: Praegestaerke ebenfalls. */
            pl_lpc_set_formant_mix((PL_Lpc*)vo->lpc, pool->formantMix);
            /* WP-62-Rest: Ordnung ebenfalls (nur Schleifengrenzen). */
            pl_lpc_set_order((PL_Lpc*)vo->lpc,
                             voice_pool_effective_lpc_order(pool));
        }
        if (vo->engine != NULL) {
            sparta_pitchShift_setBinAxisInterpolation(vo->engine, 1);
            /* WP-45: gespiegelten Phase-Lock-Modus beim Aufbau uebernehmen. */
            sparta_pitchShift_setPhaseLockMode(vo->engine, pool->phaseLock);
            /* WP-60: gespiegelte Formant-Betriebsart ebenfalls vererben. */
            sparta_pitchShift_setFormantMode(vo->engine, pool->formantMode);
            /* WP-98: jede neue Stimme startet neutral. */
            sparta_pitchShift_setFormantScale(vo->engine, 1.0f);
            /* WP-101: Formant Depth & Shift auch in den Phase Vocoder. */
            sparta_pitchShift_setFormantShift(vo->engine,
                                              (float)pool->formantShift);
            sparta_pitchShift_setFormantMix(vo->engine,
                                            (float)pool->formantMix);
        }
        voice_apply_glide_ms(vo, pool->glideMs);
        pl_vp_reset_all_factors(vo, 1.0f);

        vo->attackInc  = 1.0f / (float)(PL_WARMUP_MS * 0.001 * pool->sampleRate);
        vo->gainInc    = vo->attackInc;
        vo->releaseInc = 1.0f / (float)(PL_STEAL_MS  * 0.001 * pool->sampleRate);
        /* WP-101b: Laenge der Eingangs-Einblendung (2 ms, mindestens 1 Sample). */
        {
            int fadeLen = (int)lround((double)PL_VOICE_IN_FADE_MS * 0.001
                                      * pool->sampleRate);
            if (fadeLen < 1)
                fadeLen = 1;
            vo->inFadeLen = fadeLen;
            vo->inFadePos = 0;
        }
        memset(vo->outFIFO, 0, sizeof(vo->outFIFO));
        memset(vo->apX1, 0, sizeof(vo->apX1));
        memset(vo->apY1, 0, sizeof(vo->apY1));
        vo->formantBlend = 1.0f;   /* Fix WP-48: Start im Direktpfad */
        vo->formantWarm = 0;
        vo->warmInRms = 0.0f;      /* Fix WP-72: Pegel-Einmessung */
        vo->warmPathRms = 0.0f;
        vo->lpcWasRun = 0;
        vo->lpcHasRun = 0;
        vo->directWarm = 0;
        vo->directWasRun = 0;
        vo->directHasRun = 0;
        vo->lastActiveFormant = 0;
    }

    /* Gemeinsame Verzoegerung aus EINER Quelle (alle Stimmen haben motorabhaengig
     * dieselbe Latenz) und alle Stimmen anhaengen. Die Zusicherung im Code:
     * attach_shared koppelt die Stimmen-Verzoegerung an diese eine Quelle. */
    if (pool->lpcShared != NULL) {
        int dl = 0;
        if (pool->voices[0].lpc != NULL)
            dl = pl_lpc_get_delay((PL_Lpc*)pool->voices[0].lpc);
        pl_lpc_shared_set_delay(pool->lpcShared, dl);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_attach_shared((PL_Lpc*)pool->voices[v].lpc,
                                     pool->lpcShared);
    }

    /* WP-103: gespeicherte Formant-Modellwahl (Classic / NN / Cepstrum LPC)
     * auch auf frisch angelegte LPC-Instanzen uebertragen. */
    pl_voice_pool_set_formant_model(pool, pool->formantModel);
    /* WP-111: Lookahead-Flag auf gemeinsame und Stimmen-LPC-Instanzen. */
    pl_voice_pool_set_formant_lookahead(pool, pool->formantLookahead);

    pl_voice_pool_reset(pool);
    pan_center_all(pool);
}

void pl_voice_pool_set_engine_config(PL_VoicePool* pool, int fftSize, int osamp)
{
    if (pool == NULL)
        return;
    if (fftSize < 512)   fftSize = 512;
    if (fftSize > 16384) fftSize = 16384;
    if (osamp < 2)       osamp = 2;
    if (osamp > 32)      osamp = 32;
    pool->fftSize = fftSize;
    pool->osamp   = osamp;
}

void pl_voice_pool_reset(PL_VoicePool* pool)
{
    int v;
    if (pool == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->note = -1;
        vo->pendingNote = -1;
        vo->factor = 1.0f;
        vo->pendingFactor = 1.0f;
        vo->startFactor = 1.0f;
        vo->pendingStartFactor = 1.0f;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = 1.0f;
        vo->pendingGlideCurMidi = -1.0f;
        vo->appliedFactor = 1.0f;
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;
        vo->gain = 0.0f;
        vo->state = PL_VOICE_IDLE;
        vo->primeRemaining = 0;
        vo->ranSinceReset = 0;
        vo->isClone = 0;
        vo->pendingIsClone = 0;
        vo->unisonRank = 0;
        vo->pendingUnisonRank = 0;
        vo->gainInc = 0.0f;
        vo->velocity = 127;
        vo->pendingVelocity = 127;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        vo->activeAgeMs = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->envStage = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        pl_vp_clear_voice_identity(vo);
        pl_vp_reset_dsp_state(pool, vo, 1.0f);
        /* WP-98: Formant-Spreizung ist Live-Parameter, kein Reset-Zustand. */
        if (vo->engine != NULL)
            sparta_pitchShift_setFormantScale(vo->engine, 1.0f);
        if (vo->lpc != NULL)
            pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, 1.0);
    }
    /* WP-92: Recent-History beim Reset vollstaendig leeren. Ein Reset ist ein
     * definierter Neuanfang; danach gibt es keine Glide-Quelle aus alten
     * Noten (auch nicht im ALWAYS-Modus). */
    memset(pool->recent, 0, sizeof(pool->recent));
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
    /* WP-100: kein offener Abgleich nach einem Reset; der Reconciler startet
     * neutral auf dem AKTUELLEN Zustand (erst eine spaetere Live-Aenderung
     * reagiert sofort). */
    pool->unisonFillTimerMs = 0.0f;
    pool->unisonFillPending = 0;
    pool->lastReconcileMode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);
    pool->lastReconcileMaxV = pl_vp_effective_max(pool);

    /* Gemeinsamen Koeffizientenverlauf ebenfalls zuruecksetzen. */
    if (pool->lpcShared != NULL)
        pl_lpc_shared_reset(pool->lpcShared);
    /* Keine Carrier-Stimme mehr: alle Stimmen starten IDLE. */
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    pool->orderCounter = 0;
    pool->v0ApInit = 0;
    pool->v0ApBlend = (PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling) == 1)
        ? 0.0f : 1.0f;
    pan_center_all(pool);
}

void pl_voice_pool_set_max_voices(PL_VoicePool* pool, int maxVoices)
{
    if (pool == NULL)
        return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    PL_ATOMIC_STORE_RLX(&pool->maxVoices, maxVoices);
    /* Pan-Positionen werden nach Tonhoehe in der Poly-Engine berechnet;
       hier ist kein Neuverteilen noetig. */
}

int pl_voice_pool_get_max_voices(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->maxVoices) : 1;
}

void pl_voice_pool_set_voice_ceiling(PL_VoicePool* pool, int ceiling)
{
    if (pool == NULL)
        return;
    if (ceiling < 0)
        ceiling = 0;
    if (ceiling > PL_MAX_VOICES)
        ceiling = PL_MAX_VOICES;
    PL_ATOMIC_STORE_RLX(&pool->voiceCeiling, ceiling);
    /* Die Abschaltung der Stimmen jenseits der Grenze erfolgt im Audio-Pfad
       (tick): kein Schreibzugriff auf Stimmen aus dem Control-Thread, kein
       Lock. Der Wechsel ist damit hart (Schnitt ohne Fade). */
}

int pl_voice_pool_get_voice_ceiling(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling) : 0;
}

int pl_voice_pool_get_effective_max_voices(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pl_vp_effective_max(pool) : 1;
}

void pl_voice_pool_set_env_adsr(PL_VoicePool* pool, float attackMs,
                                float decayMs, float sustainPct,
                                float releaseMs)
{
    int changed = 0;
    if (pool == NULL)
        return;
    if (!isfinite(attackMs)) attackMs = 0.0f;
    if (!isfinite(decayMs)) decayMs = 0.0f;
    if (!isfinite(sustainPct)) sustainPct = 100.0f;
    if (!isfinite(releaseMs)) releaseMs = 20.0f;
    if (attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;

    if (fabsf(PL_ATOMIC_LOAD_RLX(&pool->envAttackMs) - attackMs) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envDecayMs) - decayMs) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envSustainPct) - sustainPct) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envReleaseMs) - releaseMs) > 1.0e-4f)
        changed = 1;
    PL_ATOMIC_STORE_RLX(&pool->envAttackMs, attackMs);
    PL_ATOMIC_STORE_RLX(&pool->envDecayMs, decayMs);
    PL_ATOMIC_STORE_RLX(&pool->envSustainPct, sustainPct);
    PL_ATOMIC_STORE_RLX(&pool->envReleaseMs, releaseMs);
    if (changed)
        PL_ATOMIC_ADD_RLX(&pool->envGen, 1);
}

void pl_voice_pool_set_harmony_env_enabled(PL_VoicePool* pool, int enabled)
{
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->harmonyEnvEnabled, enabled ? 1 : 0);
}

void pl_voice_pool_set_velocity_depth(PL_VoicePool* pool, float depth01)
{
    if (pool == NULL)
        return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&pool->velocityDepth, depth01);
}

void pl_voice_pool_set_aftertouch_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    PL_ATOMIC_STORE_RLX(&pool->aftertouchMode, mode);
}

void pl_voice_pool_set_channel_pressure(PL_VoicePool* pool, float pressure01)
{
    if (pool == NULL)
        return;
    if (!isfinite(pressure01) || pressure01 < 0.0f) pressure01 = 0.0f;
    if (pressure01 > 1.0f) pressure01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, pressure01);
}

void pl_voice_pool_set_poly_aftertouch(PL_VoicePool* pool, int note, float pressure01)
{
    int v, maxV;
    if (pool == NULL || note < 0 || note > 127)
        return;
    if (!isfinite(pressure01) || pressure01 < 0.0f) pressure01 = 0.0f;
    if (pressure01 > 1.0f) pressure01 = 1.0f;
    maxV = pl_vp_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
             || vo->state == PL_VOICE_PRIMING)
            && vo->note == note) {
            vo->polyAftertouch = pressure01;
        }
    }
}

float pl_voice_pool_get_voice_at(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0.0f;
    return pool->voices[voice].voiceAtCur;
}

void pl_voice_pool_set_glide_ms(PL_VoicePool* pool, float ms)
{
    int v;
    if (pool == NULL)
        return;
    if (!isfinite(ms) || ms < 0.0f) ms = 0.0f;
    pool->glideMs = ms;
    for (v = 0; v < PL_MAX_VOICES; v++)
        voice_apply_glide_ms(&pool->voices[v], ms);
}

void pl_voice_pool_set_phase_lock_mode(PL_VoicePool* pool, int mode)
{
    int v;
    if (pool == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    pool->phaseLock = mode;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setPhaseLockMode(pool->voices[v].engine,
                                               pool->phaseLock);
        if (pool->voices[v].multires != NULL)
            pl_multires_voice_set_phase_lock_mode(pool->voices[v].multires,
                                                  pool->phaseLock);
        if (pool->voices[v].multiresLpc != NULL)
            pl_multires_voice_set_phase_lock_mode(pool->voices[v].multiresLpc,
                                                  pool->phaseLock);
    }
}

void pl_voice_pool_set_formant_mode(PL_VoicePool* pool, int mode)
{
    int v;
    int changed;
    int newActive;

    if (pool == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    changed = (pool->formantMode != mode);
    pool->formantMode = mode;
    newActive = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(mode)
                || (mode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantMode(pool->voices[v].engine,
                                             pool->formantMode);
        if (changed) {
            if (newActive) {
                /* Eintritt in einen aktiven Formant-Modus: Blende stetig
                 * lassen (1.0 aus IGNORE -> Vorlauf startet; <1.0 aus
                 * anderem aktivem Modus -> ohne harten Ruecksprung). */
                if (pool->voices[v].formantBlend >= 1.0f)
                    pool->voices[v].formantWarm = 0;
                else if (pool->voices[v].formantWarm == 0)
                    pool->voices[v].formantWarm = -1;
                pool->voices[v].directWarm = 0;
                pool->voices[v].warmInRms = 0.0f;
                pool->voices[v].warmPathRms = 0.0f;
                pool->voices[v].removeGain = 0.0f;
            } else {
                /* Rueckkehr auf IGNORE: formantBlend NICHT hart auf 1.0
                 * setzen, damit ein pausierter Direktpfad vor dem Einblenden
                 * seine Latenz durchlaufen und weich crossfaden kann. */
                if (pool->voices[v].formantWarm > 0
                    && pool->voices[v].formantBlend >= 1.0f)
                    pool->voices[v].formantWarm = 0;
            }
        }
    }
    /* Paket I.4: Ordnung sofort nachziehen - Wechsel Classic <-> NN sperrt
     * auf 64 bzw. stellt die Nutzer-Ordnung wieder her, ohne Re-Init. */
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

void pl_voice_pool_set_formant_model(PL_VoicePool* pool, int modelIndex)
{
    int v;
    int nnEnabled = 0;
    int cepsEnabled = 0;
    int idx = modelIndex;
    const int cepsIdx = voice_pool_nn_model_count() + 1;

    if (pool == NULL)
        return;
    if (idx < 0)
        idx = 0;
    if (idx == cepsIdx) {
        cepsEnabled = 1;
    } else if (idx > 0) {
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
        if (idx > voice_pool_nn_model_count())
            idx = 0;             /* ungueltig -> Classic LPC */
        else
            nnEnabled = 1;
#else
        idx = 0;                 /* kein NN im Build -> Classic LPC */
#endif
    }
    /* C3: oberhalb 54 kHz ist der NN-Kern nicht sicher -> Cepstrum-LPC als
     * Fallback aktivieren, die gespeicherte Modellwahl aber erhalten. */
    if (nnEnabled && pool->sampleRate > PL_FNN_MAX_SAFE_SR) {
        nnEnabled = 0;
        cepsEnabled = 1;
    }
    pool->formantModel = idx;
    if (pool->lpcShared != NULL)
        pl_lpc_shared_set_cepstrum_enabled(pool->lpcShared, cepsEnabled);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL) {
            PL_Lpc* lpc = (PL_Lpc*)pool->voices[v].lpc;
            pl_lpc_set_nn_model(lpc, nnEnabled ? (idx - 1) : 0);
            pl_lpc_set_nn_enabled(lpc, nnEnabled);
            pl_lpc_set_cepstrum_enabled(lpc, cepsEnabled);
        }
    }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    if (pool->diagNnInit)
        pl_formant_nn_set_model(&pool->diagNn, nnEnabled ? (idx - 1) : 0);
#endif
    /* Paket I.4: NN-Modellwechsel zieht die wirksame Ordnung sofort nach. */
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

int pl_voice_pool_get_formant_model(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->formantModel : 0;
}

/* WP-111: optionaler zentrierter LPC-Lookahead. Reine Konfiguration,
 * allokationsfrei; wirkt auf gemeinsame Analyse und alle Stimmen. */
void pl_voice_pool_set_formant_lookahead(PL_VoicePool* pool, int enabled)
{
    int v;
    const int on = enabled ? 1 : 0;

    if (pool == NULL)
        return;
    pool->formantLookahead = on;
    if (pool->lpcShared != NULL)
        pl_lpc_shared_set_lookahead_enabled(pool->lpcShared, on);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_lookahead_enabled((PL_Lpc*)pool->voices[v].lpc, on);
    }
}

int pl_voice_pool_get_formant_lookahead(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->formantLookahead : 0;
}

/* WP-62: Formant-Shift-Ratio (1.0 = Huelle bleibt, 0.0 = wandert mit der
 * Tonhoehe). Kein Rebuild noetig - die LPC-Kette liest den Wert selbst. */
void pl_voice_pool_set_formant_shift(PL_VoicePool* pool, double ratio)
{
    int v;

    if (pool == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    pool->formantShift = ratio;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_formant_shift((PL_Lpc*)pool->voices[v].lpc, ratio);
        /* WP-101: derselbe Wert im Phase Vocoder. */
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantShift(pool->voices[v].engine,
                                              (float)ratio);
    }
}

/* WP-70a: Praegestaerke der Formant-Stufe (1.0 = voller Erhalt, 0.0 = neutral). */
void pl_voice_pool_set_formant_mix(PL_VoicePool* pool, double mix)
{
    int v;

    if (pool == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    pool->formantMix = mix;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_formant_mix((PL_Lpc*)pool->voices[v].lpc, mix);
        /* WP-101: derselbe Wert im Phase Vocoder. */
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantMix(pool->voices[v].engine,
                                            (float)mix);
    }
}

/* WP-98: Pro-Stimme-Formant-Skalierung auf beide Pfade spiegeln. */
void pl_voice_pool_set_voice_formant_scale(PL_VoicePool* pool, int voice,
                                           float scale)
{
    PL_Voice* vo;

    if (pool == NULL || voice < 0 || voice >= pool->maxVoices)
        return;
    if (!isfinite(scale))
        scale = 1.0f;
    if (scale < 0.5f) scale = 0.5f;
    if (scale > 2.0f) scale = 2.0f;

    vo = &pool->voices[voice];
    if (vo->engine != NULL)
        sparta_pitchShift_setFormantScale(vo->engine, scale);
    if (vo->lpc != NULL)
        pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, (double)scale);
}

/* WP-62-Rest: LPC-Ordnung. Kein Umbau; nur Schleifengrenzen in den bereits
 * vorallokierten LPC-Instanzen. */
void pl_voice_pool_set_lpc_order(PL_VoicePool* pool, int order)
{
    int v;

    if (pool == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    pool->lpcOrder = order;
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

void pl_voice_pool_set_spread(PL_VoicePool* pool, float spread01)
{
    if (pool == NULL)
        return;
    if (spread01 < 0.0f) spread01 = 0.0f;
    if (spread01 > 1.0f) spread01 = 1.0f;
    pool->spread = spread01;
    /* Positionsberechnung erfolgt in der Poly-Engine pro Block (nach Tonhoehe). */
}

void pl_voice_pool_set_pan_position(PL_VoicePool* pool, int voice, float pos)
{
    float g[PL_MAX_CHANNELS];
    int ch;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    pan_gains_from_pos(pool, pos, g);
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
        pool->voices[voice].panTargetGain[ch] = g[ch];
}

float pl_voice_pool_get_smoothed_factor(const PL_VoicePool* pool, int voice)
{
    const PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    vo = &pool->voices[voice];
    if (pool->motor == PL_VOICE_MOTOR_PSOLA) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->psolaLpc != NULL)
            return pl_psola_voice_smoothed_factor(vo->psolaLpc);
        if (vo->psola != NULL)
            return pl_psola_voice_smoothed_factor(vo->psola);
    } else if (pool->motor == PL_VOICE_MOTOR_PSYNC) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->psyncLpc != NULL)
            return pl_psync_smoothed_factor((const PL_Psync*)vo->psyncLpc);
        if (vo->psync != NULL)
            return pl_psync_smoothed_factor((const PL_Psync*)vo->psync);
    } else if (pool->motor == PL_VOICE_MOTOR_WSOLA) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->wsolaLpc != NULL)
            return pl_wsola_voice_smoothed_factor(vo->wsolaLpc);
        if (vo->wsola != NULL)
            return pl_wsola_voice_smoothed_factor(vo->wsola);
    } else if (pool->motor == PL_VOICE_MOTOR_MULTIRES) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->multiresLpc != NULL)
            return pl_multires_voice_smoothed_factor(vo->multiresLpc);
        if (vo->multires != NULL)
            return pl_multires_voice_smoothed_factor(vo->multires);
    }
    if (vo->engine == NULL)
        return 1.0f;
    return sparta_pitchShift_getSmoothedFactor(vo->engine);
}

/* ------------------------------------------------------------------------- */
/*                 WP-92: Portamento (Recent Notes, Startfaktor)             */
/* ------------------------------------------------------------------------- */

/* Aktueller, tatsaechlich geglaetteter Faktor einer Stimme; faellt auf den
 * Zielwert zurueck, falls die Engine (noch) keinen brauchbaren Wert liefert. */
