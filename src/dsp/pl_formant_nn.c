/*
 * PitchLab - WP-75 / Paket H: Inferenz des Formant-Mappings (reines C11)
 *
 * Siehe pl_formant_nn.h. Keine Allokation, keine Sperre, kein Log, kein
 * Datei-IO: alle Puffer liegen auf dem Stack, die Gewichte sind const-Arrays
 * aus dem generierten Multi-Modell-Header. Ein Modellwechsel tauscht nur einen
 * const-Zeiger (PL_FNN_MODELS[nn->modelIndex]).
 */

#include "pl_formant_nn.h"
#include "pl_formant_weights.h"

#include <math.h>
#include <stddef.h>   /* NULL */

/* Der Header ist generiert; diese Datei ist auf die Architektur des
 * 48-kHz-Modells zugeschnitten (alle Modelle muessen dieselbe Form haben). */
#if PL_FNN_IN != 65
#error "pl_formant_nn.c erwartet 65 Eingaenge (64 k + Pitchfaktor)"
#endif
#if PL_FNN_OUT != PL_FNN_K_COUNT
#error "pl_formant_nn.c erwartet 64 Ausgaenge (k1..k64)"
#endif
#if PL_FNN_DENSE_LAYERS != 4
#error "pl_formant_nn.c erwartet drei versteckte Schichten plus Ausgang"
#endif

static const int kLayerIn[PL_FNN_DENSE_LAYERS] = { 65, 64, 128, 64 };
static const int kLayerOut[PL_FNN_DENSE_LAYERS] = { 64, 128, 64, 64 };

int pl_formant_nn_model_count(void)
{
    return PL_FNN_MODEL_COUNT;
}

const char* pl_formant_nn_model_name(int index)
{
    if (index < 0 || index >= PL_FNN_MODEL_COUNT)
        return NULL;
    return PL_FNN_MODELS[index].name;
}

void pl_formant_nn_set_model(PL_FormantNN* nn, int modelIndex)
{
    if (nn == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    if (modelIndex >= PL_FNN_MODEL_COUNT)
        modelIndex = PL_FNN_MODEL_COUNT - 1;
    nn->modelIndex = modelIndex;
}

/* Eine dichte Schicht: y[j] = b[j] + sum_i x[i] * w[i*nOut + j].
 * `w` liegt als [eingang][ausgang] (RTNeural-Konvention). */
static void fnn_dense(const float* x, int nIn, const float* w, const float* b,
                      int nOut, float* y, int activate)
{
    int i, j;

    for (j = 0; j < nOut; ++j) {
        float acc = b[j];
        for (i = 0; i < nIn; ++i)
            acc += x[i] * w[(long)i * (long)nOut + (long)j];
        y[j] = activate ? tanhf(acc) : acc;
    }
}

void pl_formant_nn_init(PL_FormantNN* nn, double sampleRate, double tauMs)
{
    if (nn == NULL)
        return;
    nn->sampleRate = (sampleRate > 0.0) ? sampleRate : (double)PL_FNN_RATE;
    nn->tauMs = (tauMs > 0.0) ? tauMs : PL_FNN_SMOOTH_MS;
    nn->modelIndex = 0;
    pl_formant_nn_reset(nn);
}

void pl_formant_nn_reset(PL_FormantNN* nn)
{
    int i;

    if (nn == NULL)
        return;
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        nn->smoothK[i] = 0.0f;
    nn->primed = 0;
}

void pl_formant_nn_predict(PL_FormantNN* nn, const float* k, float factor,
                           int nSamples, float* out)
{
    const PL_FormantModelWeights* m;
    const float* w[PL_FNN_DENSE_LAYERS];
    const float* b[PL_FNN_DENSE_LAYERS];
    float zsrc[PL_FNN_OUT];
    float bufA[PL_FNN_MAX_WIDTH];
    float bufB[PL_FNN_MAX_WIDTH];
    float delta[PL_FNN_OUT];
    float alpha, fresh;
    int i, layer;

    if (nn == NULL || k == NULL || out == NULL)
        return;

    if (nn->modelIndex < 0 || nn->modelIndex >= PL_FNN_MODEL_COUNT)
        nn->modelIndex = 0;
    m = &PL_FNN_MODELS[nn->modelIndex];
    w[0] = m->w0; b[0] = m->b0;
    w[1] = m->w1; b[1] = m->b1;
    w[2] = m->w2; b[2] = m->b2;
    w[3] = m->w3; b[3] = m->b3;

    if (!(factor > 0.0f) || !isfinite((double)factor))
        factor = 1.0f;
    if (factor < 0.25f)
        factor = 0.25f;
    if (factor > 4.0f)
        factor = 4.0f;

    /* Eingang: normierte Quell-Koeffizienten plus Pitchfaktor in Oktaven.
     * Die Normierung stammt aus dem Modell (center_mean/std). */
    for (i = 0; i < PL_FNN_OUT; ++i) {
        double sd = (double)m->outStd[i];
        double z;
        if (!(sd > 1.0e-8))
            sd = 1.0;
        z = ((double)k[i] - (double)m->outMean[i]) / sd;
        zsrc[i] = isfinite(z) ? (float)z : 0.0f;
        bufA[i] = zsrc[i];
    }
    bufA[PL_FNN_OUT] = log2f(factor);

    /* Generische Schichtschleife mit den Zeigern des gewaehlten Modells. Die
     * letzte Schicht ist linear, alle davor sind tanh. */
    for (layer = 0; layer < PL_FNN_DENSE_LAYERS; ++layer) {
        const int lin = kLayerIn[layer];
        const int lout = kLayerOut[layer];
        const int act = (layer + 1 < PL_FNN_DENSE_LAYERS) ? 1 : 0;
        fnn_dense(bufA, lin, w[layer], b[layer], lout, bufB, act);
        for (i = 0; i < lout; ++i)
            bufA[i] = bufB[i];
    }
    for (i = 0; i < PL_FNN_OUT; ++i)
        delta[i] = bufA[i];

    /* Zeitbasierte Glaettung: unabhaengig davon, ob der Aufrufer pro Block
     * oder pro Koeffizienten-Update rechnet. */
    if (nSamples < 1)
        nSamples = 1;
    alpha = expf(-(float)nSamples
                 / (float)(nn->tauMs * 0.001 * nn->sampleRate));
    if (!(alpha >= 0.0f) || alpha > 1.0f)
        alpha = 1.0f;
    fresh = 1.0f - alpha;

    for (i = 0; i < PL_FNN_OUT; ++i) {
        double sd = (double)m->outStd[i];
        float zt, kt;
        if (!(sd > 1.0e-8))
            sd = 1.0;
        /* Skip-Verbindung: Ziel = Quelle + Netzausgabe. */
        zt = zsrc[i] + delta[i];
        kt = (float)((double)zt * sd + (double)m->outMean[i]);
        if (!isfinite((double)kt))
            kt = 0.0f;
        if (kt > (float)PL_FNN_K_MAX) kt = (float)PL_FNN_K_MAX;
        if (kt < -(float)PL_FNN_K_MAX) kt = -(float)PL_FNN_K_MAX;

        if (nn->primed)
            nn->smoothK[i] += (kt - nn->smoothK[i]) * fresh;
        else
            nn->smoothK[i] = kt;
        out[i] = nn->smoothK[i];
    }
    nn->primed = 1;
}
