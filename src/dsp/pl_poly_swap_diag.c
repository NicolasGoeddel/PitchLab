/*
 * PitchLab - Poly-Swap: seqlock telemetry & formant/NN diagnostics
 * (WP-121 Stage 2 split from monolithic pl_poly_swap.c).
 */

#include "pl_poly_swap_internal.h"

void pl_ps_diag_init_defaults(PL_PolySwap* s)
{
    int i;
    atomic_init(&s->diag.seq, 0u);
    atomic_init(&s->diag.activeVoices, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        atomic_init(&s->diag.voiceNote[i], -1);
        atomic_init(&s->diag.voiceState[i], PL_VOICE_IDLE);
        atomic_init(&s->diag.voiceFactor[i], 0.0f);
        atomic_init(&s->diag.voiceSmoothedFactor[i], 1.0f);
        atomic_init(&s->diag.voiceBurstGain[i], 1.0f);
    }
    atomic_init(&s->diag.lastWetRms, 0.0f);
    atomic_init(&s->diag.bbHarmRms, 0.0f);
    atomic_init(&s->diag.bbPercRms, 0.0f);
    atomic_init(&s->diag.agcGain, 1.0f);
    atomic_init(&s->diag.tbEnvPeak, 0.0f);
    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
        atomic_init(&s->diag.humCents[i], 0.0f);
        atomic_init(&s->diag.humDelayMs[i], 0.0f);
        atomic_init(&s->diag.humFormantPct[i], 0.0f);
        atomic_init(&s->diag.humGain[i], 1.0f);
    }
    atomic_init(&s->diag.voicesProcessed, 0ull);
    atomic_init(&s->diag.voicesSkippedIdle, 0ull);
    atomic_init(&s->diag.voicePrimeBlocks, 0ull);
    atomic_init(&s->diag.voiceFrames, 0ull);
    for (i = 0; i < PL_LPC_ORDER; ++i)
        atomic_init(&s->diag.srcK[i], 0.0f);
    atomic_init(&s->diag.nSrcK, 0);
    atomic_init(&s->diag.formantFactor, 1.0f);
    atomic_init(&s->diag.lpcTime, 0);
    atomic_init(&s->diag.lpcActive, 0);
    atomic_init(&s->diag.formantModel, 0);
    atomic_init(&s->diag.diagNnVoiced, 0);
    atomic_init(&s->diag.sampleRate, 48000.0);
}


/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

#define PL_PS_DIAG_RETRY   ( 8 )

static int ps_nn_model_count(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return pl_formant_nn_model_count();
#else
    return PL_FNN_MODEL_COUNT;
#endif
}

static int ps_is_nn_model(int modelIdx)
{
    return (modelIdx >= 1 && modelIdx <= ps_nn_model_count()) ? 1 : 0;
}

/* Audio-Thread: schreibt den kompletten Diagnose-Snapshot unter dem Seqlock.
 * Alle Nutzfelder sind atomar (relaxed); die Ordnung liefert seq + Fence. */
void pl_ps_diag_publish(PL_PolySwap* s)
{
    PL_PolySwapDiag* d;
    PL_PolyEngine* a;
    uint32_t seq;
    int i;

    if (s == NULL)
        return;
    d = &s->diag;
    a = PL_POLY_ACTIVE_LOAD(s);

    seq = atomic_load_explicit(&d->seq, memory_order_relaxed);
    atomic_store_explicit(&d->seq, seq + 1u, memory_order_relaxed);
    PL_FENCE_RELEASE();

    if (a != NULL) {
        atomic_store_explicit(&d->activeVoices,
                              pl_poly_engine_active_voices(a),
                              memory_order_relaxed);
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->voiceNote[i],
                pl_poly_engine_voice_note(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceState[i],
                pl_poly_engine_voice_state(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceFactor[i],
                pl_poly_engine_voice_factor(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceSmoothedFactor[i],
                pl_poly_engine_voice_smoothed_factor(a, i),
                memory_order_relaxed);
            atomic_store_explicit(&d->voiceBurstGain[i],
                pl_poly_engine_voice_burst_gain(a, i), memory_order_relaxed);
        }
        atomic_store_explicit(&d->lastWetRms,
            pl_poly_engine_last_wet_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->bbHarmRms,
            pl_poly_engine_bb_harm_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->bbPercRms,
            pl_poly_engine_bb_perc_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->agcGain,
            pl_poly_engine_agc_gain(a), memory_order_relaxed);
        atomic_store_explicit(&d->tbEnvPeak,
            pl_poly_engine_tb_env_peak(a), memory_order_relaxed);
        {
            float cents[PL_HUMANIZE_MAX_VOICES];
            float delay[PL_HUMANIZE_MAX_VOICES];
            float pct[PL_HUMANIZE_MAX_VOICES];
            float gain[PL_HUMANIZE_MAX_VOICES];
            for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
                cents[i] = 0.0f;
                delay[i] = 0.0f;
                pct[i] = 0.0f;
                gain[i] = 1.0f;
            }
            pl_poly_engine_get_humanize_telemetry(a, cents, delay, pct, gain);
            for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
                atomic_store_explicit(&d->humCents[i], cents[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humDelayMs[i], delay[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humFormantPct[i], pct[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humGain[i], gain[i],
                                      memory_order_relaxed);
            }
        }
        {
            PL_PolyVoiceCounters pc;
            memset(&pc, 0, sizeof(pc));
            pl_poly_engine_get_counters(a, &pc);
            atomic_store_explicit(&d->voicesProcessed, pc.voicesProcessed,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voicesSkippedIdle,
                                  pc.voicesSkippedIdle, memory_order_relaxed);
            atomic_store_explicit(&d->voicePrimeBlocks, pc.voicePrimeBlocks,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceFrames, pc.voiceFrames,
                                  memory_order_relaxed);
        }
        {
            float srcTmp[PL_LPC_ORDER];
            float fac = 1.0f;
            long long tm = 0;
            int act = 0;
            int n, k;
            memset(srcTmp, 0, sizeof(srcTmp));
            n = pl_poly_engine_get_formant_src_diag(a, srcTmp, PL_LPC_ORDER,
                                                    &fac, &tm, &act);
            if (n < 0) n = 0;
            if (n > PL_LPC_ORDER) n = PL_LPC_ORDER;
            for (k = 0; k < PL_LPC_ORDER; ++k)
                atomic_store_explicit(&d->srcK[k], srcTmp[k],
                                      memory_order_relaxed);
            atomic_store_explicit(&d->nSrcK, n, memory_order_relaxed);
            atomic_store_explicit(&d->formantFactor, fac,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->lpcTime, tm, memory_order_relaxed);
            atomic_store_explicit(&d->lpcActive, act, memory_order_relaxed);
        }
        atomic_store_explicit(&d->formantModel,
            pl_poly_engine_get_formant_model(a), memory_order_relaxed);
        atomic_store_explicit(&d->diagNnVoiced,
            PL_POLY_LOAD_RLX(&s->detVoiced), memory_order_relaxed);
        atomic_store_explicit(&d->sampleRate, s->sampleRate,
                              memory_order_relaxed);
    } else {
        atomic_store_explicit(&d->activeVoices, 0, memory_order_relaxed);
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->voiceNote[i], -1, memory_order_relaxed);
            atomic_store_explicit(&d->voiceState[i], PL_VOICE_IDLE,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceFactor[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceSmoothedFactor[i], 1.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceBurstGain[i], 1.0f,
                                  memory_order_relaxed);
        }
        atomic_store_explicit(&d->lastWetRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->bbHarmRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->bbPercRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->agcGain, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&d->tbEnvPeak, 0.0f, memory_order_relaxed);
        for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->humCents[i], 0.0f, memory_order_relaxed);
            atomic_store_explicit(&d->humDelayMs[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->humFormantPct[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->humGain[i], 1.0f, memory_order_relaxed);
        }
        atomic_store_explicit(&d->voicesProcessed, 0ull, memory_order_relaxed);
        atomic_store_explicit(&d->voicesSkippedIdle, 0ull,
                              memory_order_relaxed);
        atomic_store_explicit(&d->voicePrimeBlocks, 0ull,
                              memory_order_relaxed);
        atomic_store_explicit(&d->voiceFrames, 0ull, memory_order_relaxed);
        for (i = 0; i < PL_LPC_ORDER; ++i)
            atomic_store_explicit(&d->srcK[i], 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->nSrcK, 0, memory_order_relaxed);
        atomic_store_explicit(&d->formantFactor, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&d->lpcTime, 0, memory_order_relaxed);
        atomic_store_explicit(&d->lpcActive, 0, memory_order_relaxed);
        atomic_store_explicit(&d->formantModel, 0, memory_order_relaxed);
        atomic_store_explicit(&d->diagNnVoiced, 0, memory_order_relaxed);
        atomic_store_explicit(&d->sampleRate, s->sampleRate,
                              memory_order_relaxed);
    }

    PL_FENCE_RELEASE();
    atomic_store_explicit(&d->seq, seq + 2u, memory_order_release);
}

static int diag_read_int(const PL_PolySwap* s, const _Atomic int* p, int def)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt;
    int v = def;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        v = atomic_load_explicit(p, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
    return v;
}

static float diag_read_float(const PL_PolySwap* s, const _Atomic float* p,
                             float def)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt;
    float v = def;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        v = atomic_load_explicit(p, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
    return v;
}

typedef struct {
    float srcK[PL_LPC_ORDER];
    int nSrcK;
    float factor;
    long long lpcTime;
    int lpcActive;
    int formantModel;
    int voiced;
    double sampleRate;
} PSFormantSnap;

static void diag_read_formant(const PL_PolySwap* s, PSFormantSnap* out)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt, k;
    memset(out, 0, sizeof(*out));
    out->factor = 1.0f;
    out->sampleRate = 48000.0;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        for (k = 0; k < PL_LPC_ORDER; ++k)
            out->srcK[k] = atomic_load_explicit(&d->srcK[k],
                                                memory_order_relaxed);
        out->nSrcK = atomic_load_explicit(&d->nSrcK, memory_order_relaxed);
        out->factor = atomic_load_explicit(&d->formantFactor,
                                           memory_order_relaxed);
        out->lpcTime = atomic_load_explicit(&d->lpcTime, memory_order_relaxed);
        out->lpcActive = atomic_load_explicit(&d->lpcActive,
                                              memory_order_relaxed);
        out->formantModel = atomic_load_explicit(&d->formantModel,
                                                 memory_order_relaxed);
        out->voiced = atomic_load_explicit(&d->diagNnVoiced,
                                           memory_order_relaxed);
        out->sampleRate = atomic_load_explicit(&d->sampleRate,
                                               memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

void pl_ps_diag_get_humanize(const PL_PolySwap* s,
                                        float* outCents8,
                                        float* outDelayMs8,
                                        float* outFormantPct,
                                        float* outGain)
{
    const PL_PolySwapDiag* d;
    int attempt, v;

    if (outCents8 != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outCents8[v] = 0.0f;
    if (outDelayMs8 != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outDelayMs8[v] = 0.0f;
    if (outFormantPct != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outFormantPct[v] = 0.0f;
    if (outGain != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outGain[v] = 1.0f;
    if (s == NULL)
        return;
    d = &s->diag;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (outCents8 != NULL)
                outCents8[v] = atomic_load_explicit(&d->humCents[v],
                                                    memory_order_relaxed);
            if (outDelayMs8 != NULL)
                outDelayMs8[v] = atomic_load_explicit(&d->humDelayMs[v],
                                                      memory_order_relaxed);
            if (outFormantPct != NULL)
                outFormantPct[v] = atomic_load_explicit(&d->humFormantPct[v],
                                                        memory_order_relaxed);
            if (outGain != NULL)
                outGain[v] = atomic_load_explicit(&d->humGain[v],
                                                  memory_order_relaxed);
        }
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

static int poly_swap_compute_nn_internal(PL_PolySwap* s, const float* srcK,
                                         int nSrcK, float factor,
                                         long long lpcTime, int lpcActive,
                                         const PSFormantSnap* snap,
                                         float* nnK, int maxNnK)
{
    int i;
    if (srcK == NULL || nnK == NULL || !lpcActive
        || nSrcK < PL_PS_NN_K_COUNT || maxNnK < PL_PS_NN_K_COUNT)
        return 0;
    /* C3: > 54 kHz ist der NN-Kern nicht sicher -> UI zeigt Cepstrum-Fallback. */
    if (snap->sampleRate > PL_FNN_MAX_SAFE_SR) {
        for (i = 0; i < PL_PS_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
    if (!ps_is_nn_model(snap->formantModel)) {
        for (i = 0; i < PL_PS_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    while (atomic_exchange_explicit(&s->diagBusy, 1, memory_order_acquire)
           != 0) {
        /* UI-/Diagnose-Serialisierung; der Audio-Thread beruehrt das nie. */
    }
    {
        float pred[PL_PS_NN_K_COUNT];
        long long dt = (s->diagNnTime > 0) ? (lpcTime - s->diagNnTime) : 1;
        const float target = snap->voiced ? 1.0f : 0.0f;
        const double tauSec = (target > s->diagNnBlend) ? 0.015 : 0.035;
        const int modelIdx = snap->formantModel - 1;
        float coef, b;
        const double sr = (snap->sampleRate > 0.0) ? snap->sampleRate
                                                   : 48000.0;

        if (dt < 1) dt = 1;
        if (dt > 48000) dt = 48000;
        s->diagNnTime = lpcTime;
        if (!s->diagNnInit
            || s->diagNn.sampleRate != sr) {
            pl_formant_nn_init(&s->diagNn, sr, PL_FNN_SMOOTH_MS);
            s->diagNnInit = 1;
            s->diagNnModel = modelIdx;
            s->diagNnBlend = target;
        } else if (s->diagNnModel != modelIdx) {
            pl_formant_nn_set_model(&s->diagNn, modelIdx);
            s->diagNnModel = modelIdx;
        }
        pl_formant_nn_predict(&s->diagNn, srcK, factor, (int)dt, pred);
        coef = (float)(1.0 - exp(-(double)dt / (tauSec * sr)));
        s->diagNnBlend += (target - s->diagNnBlend) * coef;
        if (target == 0.0f && s->diagNnBlend < 1.0e-5f)
            s->diagNnBlend = 0.0f;
        else if (target == 1.0f && s->diagNnBlend > 1.0f - 1.0e-5f)
            s->diagNnBlend = 1.0f;
        b = s->diagNnBlend;
        for (i = 0; i < PL_PS_NN_K_COUNT; ++i)
            nnK[i] = (1.0f - b) * srcK[i] + b * pred[i];
    }
    atomic_store_explicit(&s->diagBusy, 0, memory_order_release);
    return PL_PS_NN_K_COUNT;
#else
    (void)s;
    (void)factor;
    (void)lpcTime;
    return 0;
#endif
}

int pl_poly_swap_active_voices(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0;
    return diag_read_int(s, &s->diag.activeVoices, 0);
}

int pl_poly_swap_voice_note(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return -1;
    return diag_read_int(s, &s->diag.voiceNote[v], -1);
}

int pl_poly_swap_voice_state(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return PL_VOICE_IDLE;
    return diag_read_int(s, &s->diag.voiceState[v], PL_VOICE_IDLE);
}

float pl_poly_swap_voice_factor(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 0.0f;
    return diag_read_float(s, &s->diag.voiceFactor[v], 0.0f);
}

float pl_poly_swap_voice_smoothed_factor(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 1.0f;
    return diag_read_float(s, &s->diag.voiceSmoothedFactor[v], 1.0f);
}

float pl_poly_swap_last_wet_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.lastWetRms, 0.0f);
}

float pl_poly_swap_bb_harm_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.bbHarmRms, 0.0f);
}

float pl_poly_swap_bb_perc_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.bbPercRms, 0.0f);
}

float pl_poly_swap_agc_gain(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0f;
    return diag_read_float(s, &s->diag.agcGain, 1.0f);
}

float pl_poly_swap_tb_env_peak(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.tbEnvPeak, 0.0f);
}

float pl_poly_swap_voice_burst_gain(const PL_PolySwap* s, int voice)
{
    if (s == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    return diag_read_float(s, &s->diag.voiceBurstGain[voice], 1.0f);
}

void pl_poly_swap_get_counters(const PL_PolySwap* s, PL_PolyVoiceCounters* out)
{
    const PL_PolySwapDiag* d;
    int attempt;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    d = &s->diag;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        out->voicesProcessed = atomic_load_explicit(
            &d->voicesProcessed, memory_order_relaxed);
        out->voicesSkippedIdle = atomic_load_explicit(
            &d->voicesSkippedIdle, memory_order_relaxed);
        out->voicePrimeBlocks = atomic_load_explicit(
            &d->voicePrimeBlocks, memory_order_relaxed);
        out->voiceFrames = atomic_load_explicit(
            &d->voiceFrames, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

int pl_poly_swap_get_formant_diag(const PL_PolySwap* s, float* srcK,
                                  float* nnK, int maxK, float* factorOut)
{
    PSFormantSnap snap;
    int n, i, lim;

    if (s == NULL)
        return 0;
    diag_read_formant(s, &snap);
    if (srcK == NULL || maxK <= 0)
        n = 0;
    else {
        lim = maxK;
        if (lim > PL_LPC_ORDER)
            lim = PL_LPC_ORDER;
        n = snap.nSrcK;
        if (n > lim)
            n = lim;
        for (i = 0; i < n; ++i)
            srcK[i] = snap.srcK[i];
    }
    if (nnK != NULL && maxK > 0) {
        for (i = 0; i < maxK && i < PL_PS_NN_K_COUNT; ++i)
            nnK[i] = 0.0f;
        if (srcK != NULL && maxK >= PL_PS_NN_K_COUNT
            && n >= PL_PS_NN_K_COUNT && snap.lpcActive) {
            if (poly_swap_compute_nn_internal((PL_PolySwap*)s, srcK, n,
                    snap.factor, snap.lpcTime, snap.lpcActive, &snap,
                    nnK, maxK) > 0) {
                if (factorOut != NULL)
                    *factorOut = snap.factor;
            }
        }
    }
    return n;
}

int pl_poly_swap_get_formant_src_diag(const PL_PolySwap* s, float* srcK,
                                      int maxK, float* factorOut,
                                      long long* timeOut, int* activeOut)
{
    PSFormantSnap snap;
    int n, i, lim;

    if (factorOut != NULL) *factorOut = 1.0f;
    if (timeOut != NULL) *timeOut = 0;
    if (activeOut != NULL) *activeOut = 0;
    if (s == NULL || srcK == NULL || maxK <= 0)
        return 0;
    diag_read_formant(s, &snap);
    lim = maxK;
    if (lim > PL_LPC_ORDER)
        lim = PL_LPC_ORDER;
    n = snap.nSrcK;
    if (n > lim)
        n = lim;
    for (i = 0; i < n; ++i)
        srcK[i] = snap.srcK[i];
    if (factorOut != NULL) *factorOut = snap.factor;
    if (timeOut != NULL) *timeOut = snap.lpcTime;
    if (activeOut != NULL) *activeOut = snap.lpcActive;
    return n;
}

int pl_poly_swap_compute_formant_nn_diag(const PL_PolySwap* s,
                                         const float* srcK, int nSrcK,
                                         float factor, long long lpcTime,
                                         int lpcActive, float* nnK,
                                         int maxNnK)
{
    PSFormantSnap snap;
    if (s == NULL)
        return 0;
    diag_read_formant(s, &snap);
    return poly_swap_compute_nn_internal((PL_PolySwap*)s, srcK, nSrcK,
                                         factor, lpcTime, lpcActive, &snap,
                                         nnK, maxNnK);
}
