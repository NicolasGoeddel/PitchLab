/*
 * PitchLab - WP-75: Inferenz des Formant-Mappings (reines C11)
 *
 * Siehe pl_formant_nn.h. Keine Allokation, keine Sperre, kein Log, kein
 * Datei-IO: alle Puffer liegen auf dem Stack, die Gewichte sind const-Arrays
 * aus dem generierten Header.
 */

#include "pl_formant_nn.h"
#include "pl_formant_weights.h"

#include <math.h>
#include <stddef.h>   /* NULL */

/* Der Header ist generiert; diese Datei ist auf die Architektur des
 * 48-kHz-Modells zugeschnitten. Ein anderes Netz braucht hier eine Anpassung
 * (oder eine generische Schleife), keine stille Fehlbedienung. */
#if PL_FNN_IN != 13
#error "pl_formant_nn.c erwartet 13 Eingaenge (12 k + Pitchfaktor)"
#endif
#if PL_FNN_OUT != PL_FNN_K_COUNT
#error "pl_formant_nn.c erwartet 12 Ausgaenge (k1..k12)"
#endif
#if PL_FNN_HIDDEN != 64
#error "pl_formant_nn.c erwartet 64 Neuronen je versteckter Schicht"
#endif
#if PL_FNN_DENSE_LAYERS != 4
#error "pl_formant_nn.c erwartet drei versteckte Schichten plus Ausgang"
#endif

/* Eine dichte Schicht: y[j] = b[j] + sum_i x[i] * w[i*nOut + j].
 * `w` liegt als [eingang][ausgang] (RTNeural-Konvention). `activate` wendet
 * tanh an; die Ausgangsschicht bleibt linear. */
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
    float x[PL_FNN_IN];
    float h1[PL_FNN_HIDDEN];
    float h2[PL_FNN_HIDDEN];
    float delta[PL_FNN_OUT];
    float alpha, fresh;
    int i;

    if (nn == NULL || k == NULL || out == NULL)
        return;

    if (!(factor > 0.0f) || !isfinite((double)factor))
        factor = 1.0f;

    /* Eingang: normierte Quell-Koeffizienten plus Pitchfaktor in Oktaven.
     * Die Normierung stammt aus dem Modell (center_mean/std), nicht aus einer
     * zweiten, hier nachgerechneten Statistik. */
    for (i = 0; i < PL_FNN_OUT; ++i) {
        double sd = (double)pl_fnn_center_std[i];
        double z;
        if (!(sd > 1.0e-8))
            sd = 1.0;
        z = ((double)k[i] - (double)pl_fnn_center_mean[i]) / sd;
        x[i] = isfinite(z) ? (float)z : 0.0f;
    }
    x[PL_FNN_OUT] = log2f(factor);

    /* 13 -> 64 -> 64 -> 64 -> 12 */
    fnn_dense(x, PL_FNN_IN, pl_fnn_w1, pl_fnn_b1, PL_FNN_HIDDEN, h1, 1);
    fnn_dense(h1, PL_FNN_HIDDEN, pl_fnn_w2, pl_fnn_b2, PL_FNN_HIDDEN, h2, 1);
    fnn_dense(h2, PL_FNN_HIDDEN, pl_fnn_w3, pl_fnn_b3, PL_FNN_HIDDEN, h1, 1);
    fnn_dense(h1, PL_FNN_HIDDEN, pl_fnn_w4, pl_fnn_b4, PL_FNN_OUT, delta, 0);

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
        double sd = (double)pl_fnn_center_std[i];
        float zt, kt;
        if (!(sd > 1.0e-8))
            sd = 1.0;
        /* Skip-Verbindung: Ziel = Quelle + Netzausgabe. */
        zt = x[i] + delta[i];
        kt = (float)((double)zt * sd + (double)pl_fnn_center_mean[i]);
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
