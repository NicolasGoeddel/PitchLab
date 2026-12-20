/*
 * PitchLab - Paket G: Echtzeit-Beatbox-/Gesangs-Separator (reines C11)
 *
 * Siehe pl_beatbox_sep.h fuer API und Schicht-/Echtzeitregeln.
 * Alle mathematischen Konstanten (periodisches Hann-Fenster, COLA-Skalierung,
 * 40 perzeptuelle Baender, Stueckweise-lineare Bin<->Band-Interpolation,
 * log+delta-Merkmale, PyTorch-GRU-Gleichungen) stimmen exakt mit
 * ml/src/pitchlab_ml/beatbox_features.py ueberein.
 */

#include "pl_beatbox_sep.h"
#include "pl_fft.h"
#include "pl_beatbox_weights.h"   /* Namen immer; Gewichte nur bei NN */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PL_BB_PI           ( 3.14159265358979323846 )
#define PL_BB_DEFAULT_HOP  ( 128 )
#define PL_BB_NUM_BANDS    ( 40 )
#define PL_BB_NUM_FEATS    ( 80 )
#define PL_BB_GRU_HIDDEN   ( 48 )
#define PL_BB_LOG_EPS      ( 1.0e-5f )
#define PL_BB_DSP_HIST     ( 11 )

struct PL_BeatboxSep {
    double sampleRate;
    int    hopSize;
    int    nFft;
    int    mode;         /* 0 = Aus, 1 = Nativ, >=2 = NN-Modell        */
    int    modelIndex;   /* gueltig wenn useNn                         */
    int    useNn;        /* 1 = NN-Inferenz, 0 = DSP-Fallback          */
    int    nBins;
    int    nActiveBins;  /* Bins bis 24 kHz (Rest erbt Band 39)        */
    int    inFifoLatency;
    int    rover;
    float  magNorm;

    void*          rfft;
    float*         anaWin;
    float*         synWin;
    float*         inFIFO;
    float*         outHarmFIFO;
    float*         outPercFIFO;
    float*         olaHarm;
    float*         olaPerc;
    float*         tdBuf;
    float*         tdHarm;
    float*         tdPerc;
    float_complex* fdBuf;
    float_complex* fdHarm;
    float_complex* fdPerc;

    /* 40-Band-Filterbank (geschlossene Form, identisch zu Python). */
    int*   binBand0;
    float* binW0;
    float* mBin;
    float  bandDenInv[PL_BB_NUM_BANDS];
    int    bandFallbackBin[PL_BB_NUM_BANDS];

    /* Kausale Zustands-Vektoren (NN + DSP-Fallback). */
    float  prevLogMag[PL_BB_NUM_BANDS];
    float  h1[PL_BB_GRU_HIDDEN];
    float  h2[PL_BB_GRU_HIDDEN];

    /* DSP-v2-Fallback (wenn PL_ENABLE_FORMANT_NN == 0). */
    float  dspHist[PL_BB_NUM_BANDS][PL_BB_DSP_HIST];
    int    dspHistPos;
    float  dspSlow[PL_BB_NUM_BANDS];
    float  dspSlowCoef;
    float  bandFcHz[PL_BB_NUM_BANDS];
};

static int choose_fft_size(double sampleRate)
{
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    return (sampleRate > 50000.0) ? 2048 : 1024;
}

int pl_beatbox_sep_nominal_latency(double sampleRate)
{
    return choose_fft_size(sampleRate);
}

int pl_beatbox_sep_uses_nn(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return 1;
#else
    return 0;
#endif
}

int pl_beatbox_sep_model_count(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return PL_BBNN_MODEL_COUNT;
#else
    return 0;
#endif
}

const char* pl_beatbox_sep_model_name(int index)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    if (index < 0 || index >= PL_BBNN_MODEL_COUNT)
        return NULL;
    return PL_BBNN_MODELS[index].name;
#else
    (void)index;
    return NULL;
#endif
}

void pl_beatbox_sep_set_mode(PL_BeatboxSep* s, int mode)
{
    const int maxMode = 1 + pl_beatbox_sep_model_count();
    const float logSilence = logf(PL_BB_LOG_EPS);
    int b;

    if (s == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > maxMode)
        mode = maxMode;
    if (mode == s->mode)
        return;
    s->mode = mode;

    if (mode <= 1) {
        s->useNn = 0;
        s->modelIndex = 0;
    } else {
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
        s->useNn = 1;
        s->modelIndex = mode - 2;
        if (s->modelIndex >= PL_BBNN_MODEL_COUNT)
            s->modelIndex = PL_BBNN_MODEL_COUNT - 1;
#else
        /* Kein NN einkompiliert: sauber auf Nativ zurueckfallen. */
        s->useNn = 0;
        s->modelIndex = 0;
#endif
    }

    /* Nur die Zustandsvektoren saeubern, Puffer/FIFOs bleiben (kein Klick,
     * keine Allokation, identische Latenz). */
    memset(s->h1, 0, sizeof(s->h1));
    memset(s->h2, 0, sizeof(s->h2));
    memset(s->dspHist, 0, sizeof(s->dspHist));
    memset(s->dspSlow, 0, sizeof(s->dspSlow));
    for (b = 0; b < PL_BB_NUM_BANDS; ++b)
        s->prevLogMag[b] = logSilence;
    s->dspHistPos = 0;
}

int pl_beatbox_sep_get_mode(const PL_BeatboxSep* s)
{
    return (s != NULL) ? s->mode : 0;
}

static void init_band_filterbank(PL_BeatboxSep* s)
{
    double fc[PL_BB_NUM_BANDS];
    double bandSum[PL_BB_NUM_BANDS];
    const double binHzRef = 48000.0 / 1024.0;
    const double ratio = 24000.0 / 750.0;
    int b, k;

    for (b = 0; b < 16; ++b)
        fc[b] = (double)b * binHzRef;
    for (b = 16; b < PL_BB_NUM_BANDS; ++b) {
        const double t = (double)(b - 16) / (double)(PL_BB_NUM_BANDS - 1 - 16);
        fc[b] = 750.0 * pow(ratio, t);
    }
    for (b = 0; b < PL_BB_NUM_BANDS; ++b) {
        s->bandFcHz[b] = (float)fc[b];
        bandSum[b] = 0.0;
    }

    /* C3: nur Bins bis zur hoechsten Bandgrenze (24 kHz) tragen zur
     * Bandenergie bei; hoehere (Ultraschall-)Bins erben Band 39. */
    s->nActiveBins = 0;
    {
        const double binHz = s->sampleRate / (double)s->nFft;
        for (k = 0; k < s->nBins; ++k) {
            const double f = (double)k * binHz;
            if (f <= fc[PL_BB_NUM_BANDS - 1] + 0.5 * binHz)
                s->nActiveBins = k + 1;
        }
        if (s->nActiveBins > s->nBins)
            s->nActiveBins = s->nBins;
    }

    for (k = 0; k < s->nBins; ++k) {
        if (k < s->nActiveBins) {
            const double f = (double)k * s->sampleRate / (double)s->nFft;
            int b0;
            double w0;

            if (f <= fc[0]) {
                b0 = 0;
                w0 = 1.0;
            } else if (f >= fc[PL_BB_NUM_BANDS - 1]) {
                b0 = PL_BB_NUM_BANDS - 2;
                w0 = 0.0;
            } else {
                b0 = 0;
                while (b0 + 1 < PL_BB_NUM_BANDS - 1 && f > fc[b0 + 1])
                    b0++;
                {
                    const double denom = fc[b0 + 1] - fc[b0];
                    double t = (denom > 0.0) ? ((f - fc[b0]) / denom) : 0.0;
                    if (t < 0.0) t = 0.0;
                    if (t > 1.0) t = 1.0;
                    w0 = 1.0 - t;
                }
            }
            s->binBand0[k] = b0;
            s->binW0[k]    = (float)w0;
            bandSum[b0]     += w0;
            bandSum[b0 + 1] += 1.0 - w0;
        } else {
            s->binBand0[k] = PL_BB_NUM_BANDS - 2;
            s->binW0[k]    = 0.0f;
        }
    }

    for (b = 0; b < PL_BB_NUM_BANDS; ++b) {
        int nearBin = (int)(fc[b] * (double)s->nFft / s->sampleRate + 0.5);
        if (nearBin < 0) nearBin = 0;
        if (nearBin >= s->nBins) nearBin = s->nBins - 1;
        s->bandFallbackBin[b] = nearBin;
        s->bandDenInv[b] = (bandSum[b] > 1.0e-12) ? (float)(1.0 / bandSum[b]) : 0.0f;
    }
}

PL_BeatboxSep* pl_beatbox_sep_create(double sampleRate, int hopSize)
{
    PL_BeatboxSep* s;
    double winEnergy = 0.0;
    float cola;
    int n;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    if (hopSize <= 0)
        hopSize = PL_BB_DEFAULT_HOP;

    s = (PL_BeatboxSep*)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;

    s->sampleRate    = sampleRate;
    s->nFft          = choose_fft_size(sampleRate);
    /* C3: Default-Hop zeitkonstant halten (128 @ 1024 = 375 Hz;
     * 256 @ 2048 bei 88,2/96 kHz = exakt dieselben 375 Frames/s). */
    if (hopSize == PL_BB_DEFAULT_HOP)
        s->hopSize = PL_BB_DEFAULT_HOP * (s->nFft / 1024);
    else
        s->hopSize = hopSize;
    if (s->hopSize >= s->nFft)
        s->hopSize = s->nFft / 4;
    s->nBins         = s->nFft / 2 + 1;
    s->inFifoLatency = s->nFft - s->hopSize;
    s->magNorm       = 2.0f / (float)s->nFft;
    s->dspSlowCoef   = (float)(1.0 - exp(-(double)s->hopSize / (0.080 * s->sampleRate)));

    if (!pl_rfft_create(&s->rfft, s->nFft)) {
        pl_beatbox_sep_destroy(&s);
        return NULL;
    }

    s->anaWin      = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->synWin      = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->inFIFO      = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->outHarmFIFO = (float*)calloc((size_t)s->hopSize, sizeof(float));
    s->outPercFIFO = (float*)calloc((size_t)s->hopSize, sizeof(float));
    s->olaHarm     = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->olaPerc     = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->tdBuf       = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->tdHarm      = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->tdPerc      = (float*)calloc((size_t)s->nFft, sizeof(float));
    s->fdBuf       = (float_complex*)calloc((size_t)s->nBins, sizeof(float_complex));
    s->fdHarm      = (float_complex*)calloc((size_t)s->nBins, sizeof(float_complex));
    s->fdPerc      = (float_complex*)calloc((size_t)s->nBins, sizeof(float_complex));
    s->binBand0    = (int*)calloc((size_t)s->nBins, sizeof(int));
    s->binW0       = (float*)calloc((size_t)s->nBins, sizeof(float));
    s->mBin        = (float*)calloc((size_t)s->nBins, sizeof(float));

    if (!s->anaWin || !s->synWin || !s->inFIFO || !s->outHarmFIFO
        || !s->outPercFIFO || !s->olaHarm || !s->olaPerc || !s->tdBuf
        || !s->tdHarm || !s->tdPerc || !s->fdBuf || !s->fdHarm || !s->fdPerc
        || !s->binBand0 || !s->binW0 || !s->mBin) {
        pl_beatbox_sep_destroy(&s);
        return NULL;
    }

    for (n = 0; n < s->nFft; ++n) {
        const double w = 0.5 * (1.0 - cos(2.0 * PL_BB_PI * (double)n / (double)s->nFft));
        s->anaWin[n] = (float)w;
        winEnergy += (double)s->anaWin[n] * (double)s->anaWin[n];
    }
    cola = (winEnergy > 1.0e-12) ? (float)((double)s->hopSize / winEnergy) : 1.0f;
    for (n = 0; n < s->nFft; ++n)
        s->synWin[n] = s->anaWin[n] * cola;

    init_band_filterbank(s);
    pl_beatbox_sep_reset(s);
    /* Paket H: Default = NN-Modell 0 im NN-Build, sonst Nativ (DSP). */
    s->useNn = pl_beatbox_sep_uses_nn();
    s->modelIndex = 0;
    s->mode = s->useNn ? 2 : 1;
    return s;
}

void pl_beatbox_sep_destroy(PL_BeatboxSep** s)
{
    PL_BeatboxSep* p;
    if (s == NULL || *s == NULL)
        return;
    p = *s;
    pl_rfft_destroy(&p->rfft);
    free(p->anaWin);
    free(p->synWin);
    free(p->inFIFO);
    free(p->outHarmFIFO);
    free(p->outPercFIFO);
    free(p->olaHarm);
    free(p->olaPerc);
    free(p->tdBuf);
    free(p->tdHarm);
    free(p->tdPerc);
    free(p->fdBuf);
    free(p->fdHarm);
    free(p->fdPerc);
    free(p->binBand0);
    free(p->binW0);
    free(p->mBin);
    free(p);
    *s = NULL;
}

void pl_beatbox_sep_reset(PL_BeatboxSep* s)
{
    const float logSilence = logf(PL_BB_LOG_EPS);
    int b, j;

    if (s == NULL)
        return;

    memset(s->inFIFO,      0, (size_t)s->nFft * sizeof(float));
    memset(s->outHarmFIFO, 0, (size_t)s->hopSize * sizeof(float));
    memset(s->outPercFIFO, 0, (size_t)s->hopSize * sizeof(float));
    memset(s->olaHarm,     0, (size_t)s->nFft * sizeof(float));
    memset(s->olaPerc,     0, (size_t)s->nFft * sizeof(float));
    memset(s->h1,          0, sizeof(s->h1));
    memset(s->h2,          0, sizeof(s->h2));
    memset(s->dspHist,     0, sizeof(s->dspHist));
    memset(s->dspSlow,     0, sizeof(s->dspSlow));

    for (b = 0; b < PL_BB_NUM_BANDS; ++b)
        s->prevLogMag[b] = logSilence;
    for (j = 0; j < s->nBins; ++j)
        s->mBin[j] = 1.0f;

    s->dspHistPos = 0;
    s->rover      = s->inFifoLatency;
}

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN

#if PL_BB_BANDS != PL_BB_NUM_BANDS || PL_BB_FEATS != PL_BB_NUM_FEATS || PL_BB_HIDDEN != PL_BB_GRU_HIDDEN
#error "pl_beatbox_weights.h dimensions do not match pl_beatbox_sep.c"
#endif

static float bb_sigmoid(float x)
{
    if (x > 20.0f) return 1.0f;
    if (x < -20.0f) return 0.0f;
    return 1.0f / (1.0f + expf(-x));
}

static void bb_gru_step(const float* x, float* h,
                        const float* w_ih, const float* b_ih,
                        const float* w_hh, const float* b_hh)
{
    float gi[3 * PL_BB_GRU_HIDDEN];
    float gh[3 * PL_BB_GRU_HIDDEN];
    int row, i, j;

    for (row = 0; row < 3 * PL_BB_GRU_HIDDEN; ++row) {
        const float* wRowI = w_ih + row * PL_BB_GRU_HIDDEN;
        const float* wRowH = w_hh + row * PL_BB_GRU_HIDDEN;
        float accI = b_ih[row];
        float accH = b_hh[row];
        for (i = 0; i < PL_BB_GRU_HIDDEN; ++i) {
            accI += wRowI[i] * x[i];
            accH += wRowH[i] * h[i];
        }
        gi[row] = accI;
        gh[row] = accH;
    }

    for (j = 0; j < PL_BB_GRU_HIDDEN; ++j) {
        const float r = bb_sigmoid(gi[j] + gh[j]);
        const float z = bb_sigmoid(gi[PL_BB_GRU_HIDDEN + j] + gh[PL_BB_GRU_HIDDEN + j]);
        const float n = tanhf(gi[2 * PL_BB_GRU_HIDDEN + j] + r * gh[2 * PL_BB_GRU_HIDDEN + j]);
        float hNew = (1.0f - z) * n + z * h[j];
        if (!isfinite(hNew) || fabsf(hNew) < 1.0e-20f)
            hNew = 0.0f;
        h[j] = hNew;
    }
}

static void compute_band_mask_nn(PL_BeatboxSep* s, const float* bandMag,
                                 float* mBandOut)
{
    const PL_BeatboxModelWeights* m = &PL_BBNN_MODELS[s->modelIndex];
    float feats[PL_BB_NUM_FEATS];
    float x0[PL_BB_GRU_HIDDEN];
    int b, i, j;

    for (b = 0; b < PL_BB_NUM_BANDS; ++b) {
        const float lm = logf(bandMag[b] + PL_BB_LOG_EPS);
        const float dl = lm - s->prevLogMag[b];
        s->prevLogMag[b] = lm;
        feats[b] = (lm - m->inputMean[b]) / m->inputStd[b];
        feats[PL_BB_NUM_BANDS + b] =
            (dl - m->inputMean[PL_BB_NUM_BANDS + b])
            / m->inputStd[PL_BB_NUM_BANDS + b];
    }

    for (j = 0; j < PL_BB_GRU_HIDDEN; ++j) {
        const float* wRow = m->fcInW + j * PL_BB_NUM_FEATS;
        float acc = m->fcInB[j];
        for (i = 0; i < PL_BB_NUM_FEATS; ++i)
            acc += wRow[i] * feats[i];
        x0[j] = tanhf(acc);
    }

    bb_gru_step(x0, s->h1,
                m->gru1WIh, m->gru1BIh, m->gru1WHh, m->gru1BHh);
    bb_gru_step(s->h1, s->h2,
                m->gru2WIh, m->gru2BIh, m->gru2WHh, m->gru2BHh);

    for (j = 0; j < PL_BB_NUM_BANDS; ++j) {
        const float* wRow = m->fcOutW + j * PL_BB_GRU_HIDDEN;
        float acc = m->fcOutB[j];
        for (i = 0; i < PL_BB_GRU_HIDDEN; ++i)
            acc += wRow[i] * s->h2[i];
        mBandOut[j] = bb_sigmoid(acc);
    }
}

#endif /* PL_ENABLE_FORMANT_NN */

/* Reiner C11-DSP-Fallback ("Nativ"). In beiden Builds vorhanden, damit
 * beatboxBypass == 1 auch im NN-Build den DSP-Pfad waehlen kann.
 * Nutzt kausale perzeptuelle Band-Median-Stabilitaet + Spektral-Flachheit
 * fuer HiHat/Snares + Tieffrequenz-Kick-Onset-Erkennung. */
static void compute_band_mask_dsp(PL_BeatboxSep* s, const float* bandMag,
                                  float* mBandOut)
{
    int b, k;
    double sumLog = 0.0, sumLin = 0.0;
    int cntFlat = 0;
    float flatness = 0.0f;
    float hfFlux = 0.0f;

    /* Spektrale Flachheit im Mittel-/Hochton (> 750 Hz) als Mass fuer Rauschen/HiHat. */
    for (b = 16; b < PL_BB_NUM_BANDS; ++b) {
        const float m = bandMag[b] + 1.0e-7f;
        sumLog += log((double)m);
        sumLin += (double)m;
        cntFlat++;
        if (bandMag[b] > 2.0f * s->dspSlow[b] + 1.0e-4f)
            hfFlux += bandMag[b];
    }
    if (cntFlat > 0 && sumLin > 1.0e-9) {
        const double geom = exp(sumLog / (double)cntFlat);
        const double arith = sumLin / (double)cntFlat;
        flatness = (float)(geom / arith);
    }

    for (b = 0; b < PL_BB_NUM_BANDS; ++b) {
        float sorted[PL_BB_DSP_HIST];
        float cur = bandMag[b];
        float med, slow, harmEst, percEst, ratio, mask;
        int i, j;

        s->dspHist[b][s->dspHistPos] = cur;
        for (i = 0; i < PL_BB_DSP_HIST; ++i)
            sorted[i] = s->dspHist[b][i];

        /* Kleine Insertion-Sort fuer Median (11 Elemente, O(1)). */
        for (i = 1; i < PL_BB_DSP_HIST; ++i) {
            float key = sorted[i];
            j = i - 1;
            while (j >= 0 && sorted[j] > key) {
                sorted[j + 1] = sorted[j];
                j--;
            }
            sorted[j + 1] = key;
        }
        med = sorted[PL_BB_DSP_HIST / 2];

        /* Kausaler langsamer Basispegel (schneller abwaerts, gedaempft aufwaerts
         * bei Ploetzlichkeit). */
        slow = s->dspSlow[b];
        if (cur < slow)
            slow += 0.25f * (cur - slow);
        else
            slow += s->dspSlowCoef * (cur - slow);
        if (fabsf(slow) < 1.0e-20f)
            slow = 0.0f;
        s->dspSlow[b] = slow;

        /* Harmonische Schaetzung: Minimum aus aktuellem Wert und stabiler
         * Zeitbasis (schuetzt gehaltene Toene und daempft kurze Transienten). */
        harmEst = (med > slow) ? med : slow;
        if (b > 0 && s->dspSlow[b - 1] > harmEst)
            harmEst = 0.7f * harmEst + 0.3f * s->dspSlow[b - 1];
        if (b + 1 < PL_BB_NUM_BANDS && s->dspSlow[b + 1] > harmEst)
            harmEst = 0.7f * harmEst + 0.3f * s->dspSlow[b + 1];

        percEst = (cur > harmEst) ? (cur - harmEst) : 0.0f;

        /* Im Tiefton (< 300 Hz): zusaetzlicher HF-Klick-Hinweis deutet auf Kick. */
        if (b <= 6 && cur > 1.8f * slow + 1.0e-4f && hfFlux > 0.002f)
            percEst += 1.5f * (cur - slow);

        /* Im Hochton (> 3000 Hz): breites Rauschen / Zischlaute nach perc. */
        if (s->bandFcHz[b] > 3000.0f && flatness > 0.28f) {
            float noiseWeight = (flatness - 0.28f) * 2.5f;
            if (noiseWeight > 1.0f) noiseWeight = 1.0f;
            percEst += noiseWeight * cur;
            harmEst *= (1.0f - 0.8f * noiseWeight);
        }

        if (harmEst + percEst < 1.0e-9f) {
            mask = 1.0f;
        } else {
            ratio = harmEst / (harmEst + percEst + 1.0e-9f);
            /* Wiener-Verschaerfung. */
            mask = ratio * ratio / (ratio * ratio + (1.0f - ratio) * (1.0f - ratio) + 1.0e-9f);
        }
        if (mask < 0.02f) mask = 0.02f;
        if (mask > 0.995f) mask = 0.995f;
        mBandOut[b] = mask;
    }

    s->dspHistPos = (s->dspHistPos + 1) % PL_BB_DSP_HIST;
    (void)k;
}

static void process_hop_frame(PL_BeatboxSep* s)
{
    float bandMag[PL_BB_NUM_BANDS];
    float mBand[PL_BB_NUM_BANDS];
    int n, k, b;

    for (n = 0; n < s->nFft; ++n)
        s->tdBuf[n] = s->inFIFO[n] * s->anaWin[n];

    pl_rfft_forward(s->rfft, s->tdBuf, s->fdBuf);

    memset(bandMag, 0, sizeof(bandMag));
    for (k = 0; k < s->nActiveBins; ++k) {
        const float re = crealf(s->fdBuf[k]);
        const float im = cimagf(s->fdBuf[k]);
        const float mag = sqrtf(re * re + im * im) * s->magNorm;
        const int b0 = s->binBand0[k];
        const float w0 = s->binW0[k];
        bandMag[b0]     += w0 * mag;
        bandMag[b0 + 1] += (1.0f - w0) * mag;
    }
    for (b = 0; b < PL_BB_NUM_BANDS; ++b) {
        if (s->bandDenInv[b] > 0.0f) {
            bandMag[b] *= s->bandDenInv[b];
        } else {
            const int fb = s->bandFallbackBin[b];
            const float re = crealf(s->fdBuf[fb]);
            const float im = cimagf(s->fdBuf[fb]);
            bandMag[b] = sqrtf(re * re + im * im) * s->magNorm;
        }
    }

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    if (s->useNn)
        compute_band_mask_nn(s, bandMag, mBand);
    else
        compute_band_mask_dsp(s, bandMag, mBand);
#else
    compute_band_mask_dsp(s, bandMag, mBand);
#endif

    for (k = 0; k < s->nBins; ++k) {
        const int b0 = s->binBand0[k];
        const float w0 = s->binW0[k];
        float m = w0 * mBand[b0] + (1.0f - w0) * mBand[b0 + 1];
        if (m < 0.0f) m = 0.0f;
        if (m > 1.0f) m = 1.0f;
        s->mBin[k] = m;

        {
            const float re = crealf(s->fdBuf[k]);
            const float im = cimagf(s->fdBuf[k]);
            const float mp = 1.0f - m;
            s->fdHarm[k] = cmplxf(re * m,  im * m);
            s->fdPerc[k] = cmplxf(re * mp, im * mp);
        }
    }

    pl_rfft_backward(s->rfft, s->fdHarm, s->tdHarm);
    pl_rfft_backward(s->rfft, s->fdPerc, s->tdPerc);

    for (n = 0; n < s->nFft; ++n) {
        const float sw = s->synWin[n];
        float vh = s->olaHarm[n] + s->tdHarm[n] * sw;
        float vp = s->olaPerc[n] + s->tdPerc[n] * sw;
        if (fabsf(vh) < 1.0e-30f) vh = 0.0f;
        if (fabsf(vp) < 1.0e-30f) vp = 0.0f;
        s->olaHarm[n] = vh;
        s->olaPerc[n] = vp;
    }

    memcpy(s->outHarmFIFO, s->olaHarm, (size_t)s->hopSize * sizeof(float));
    memcpy(s->outPercFIFO, s->olaPerc, (size_t)s->hopSize * sizeof(float));

    memmove(s->olaHarm, s->olaHarm + s->hopSize,
            (size_t)(s->nFft - s->hopSize) * sizeof(float));
    memset(s->olaHarm + (s->nFft - s->hopSize), 0,
           (size_t)s->hopSize * sizeof(float));

    memmove(s->olaPerc, s->olaPerc + s->hopSize,
            (size_t)(s->nFft - s->hopSize) * sizeof(float));
    memset(s->olaPerc + (s->nFft - s->hopSize), 0,
           (size_t)s->hopSize * sizeof(float));

    memmove(s->inFIFO, s->inFIFO + s->hopSize,
            (size_t)s->inFifoLatency * sizeof(float));
}

void pl_beatbox_sep_process(PL_BeatboxSep* s, const float* inMono,
                            float* harmOut, float* percOut, int nSamples)
{
    int i;

    if (nSamples <= 0)
        return;

    if (s == NULL || inMono == NULL || harmOut == NULL || percOut == NULL) {
        if (harmOut != NULL)
            memset(harmOut, 0, (size_t)nSamples * sizeof(float));
        if (percOut != NULL)
            memset(percOut, 0, (size_t)nSamples * sizeof(float));
        return;
    }

    for (i = 0; i < nSamples; ++i) {
        const float x = isfinite(inMono[i]) ? inMono[i] : 0.0f;
        const int outIdx = s->rover - s->inFifoLatency;
        harmOut[i] = s->outHarmFIFO[outIdx];
        percOut[i] = s->outPercFIFO[outIdx];
        s->inFIFO[s->rover] = x;
        s->rover++;
        if (s->rover >= s->nFft) {
            s->rover = s->inFifoLatency;
            process_hop_frame(s);
        }
    }
}
