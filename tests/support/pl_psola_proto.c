/*
 * PitchLab - PSOLA-Bewertungsprototyp (WP-47, nur Testhilfe)
 *
 * Reines C11, keine Host-Abhaengigkeit. Details und Grenzen stehen im
 * Dateikopf von pl_psola_proto.h.
 *
 * Die Implementierung ist bewusst klein und offline: sie akkumuliert die
 * ueberlappenden Koerner in zwei Puffern (Signal + Fensterflaeche) und
 * normalisiert am Ende. Damit gibt es keine Zustands- oder Reihenfolge-
 * Abhaengigkeit und der Test ist bit-deterministisch.
 */

#include "pl_psola_proto.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_PSOLA_PI ( 3.14159265358979323846 )

struct PL_PsolaProto {
    double sampleRate;
    int    maxSamples;
    float* acc;     /* gewichtete Summe */
    float* wsum;    /* summierte Fensterflaeche */
};

PL_PsolaProto* pl_psola_proto_create(double sampleRate, int maxSamples)
{
    PL_PsolaProto* p;

    if (maxSamples <= 0)
        return NULL;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    p = (PL_PsolaProto*)calloc(1, sizeof(*p));
    if (p == NULL)
        return NULL;

    p->sampleRate = sampleRate;
    p->maxSamples = maxSamples;
    p->acc  = (float*)calloc((size_t)maxSamples, sizeof(float));
    p->wsum = (float*)calloc((size_t)maxSamples, sizeof(float));
    if (p->acc == NULL || p->wsum == NULL) {
        free(p->acc);
        free(p->wsum);
        free(p);
        return NULL;
    }
    return p;
}

void pl_psola_proto_destroy(PL_PsolaProto** p)
{
    if (p == NULL || *p == NULL)
        return;
    free((*p)->acc);
    free((*p)->wsum);
    free(*p);
    *p = NULL;
}

/* Periode am Eingangsindex a (Samples) linear zwischen den Stuetzstellen
 * interpolieren. 0 = unvoiced; ist eine der beiden Stuetzstellen 0, wird die
 * andere verwendet (kein kuenstlicher Einbruch an der Voiced-Grenze). */
static double psola_period_at(const float* periods, int nPeriods,
                              int stride, double a)
{
    double fi, fr;
    int i0;
    double p0, p1;

    if (periods == NULL || nPeriods <= 0 || stride <= 0)
        return 0.0;

    fi = a / (double)stride;
    if (fi < 0.0)
        fi = 0.0;
    i0 = (int)floor(fi);
    fr = fi - (double)i0;
    if (i0 >= nPeriods) {
        i0 = nPeriods - 1;
        fr = 0.0;
    }
    p0 = (double)periods[i0];
    p1 = (i0 + 1 < nPeriods) ? (double)periods[i0 + 1] : p0;

    if (p0 > 0.0 && p1 > 0.0)
        return p0 * (1.0 - fr) + p1 * fr;
    if (p0 > 0.0)
        return p0;
    if (p1 > 0.0)
        return p1;
    return 0.0;
}

/* Linear interpolierter Eingangswert (Rand wird geklemmt). */
static double psola_read(const float* in, int n, double pos)
{
    int i0, i1;
    double fr;

    if (n <= 0)
        return 0.0;
    if (pos < 0.0)
        pos = 0.0;
    if (pos > (double)(n - 1))
        pos = (double)(n - 1);

    i0 = (int)floor(pos);
    fr = pos - (double)i0;
    i1 = i0 + 1;
    if (i1 >= n)
        i1 = n - 1;
    return (1.0 - fr) * (double)in[i0] + fr * (double)in[i1];
}

int pl_psola_proto_process(PL_PsolaProto* p,
                           const float* in, int n,
                           const float* periodSamples, int periodStride,
                           float factor, float* out)
{
    int nPeriods;
    int voicedFrames = 0;
    int i;
    double p0 = 0.0;
    double D;
    double a, s;
    double lastP;
    int guard = 0;
    const int maxGrains = 1000000;

    if (p == NULL || in == NULL || out == NULL || n <= 0)
        return 0;
    if (n > p->maxSamples)
        return 0;

    /* Faktor wie im Produktivpfad begrenzen. */
    if (!(factor > 0.0f) || !isfinite((double)factor))
        factor = 1.0f;
    if (factor < 0.25f)
        factor = 0.25f;
    if (factor > 4.0f)
        factor = 4.0f;

    if (periodSamples == NULL || periodStride <= 0) {
        memcpy(out, in, (size_t)n * sizeof(float));
        return 0;
    }

    nPeriods = (n + periodStride - 1) / periodStride;
    for (i = 0; i < nPeriods; ++i) {
        if (periodSamples[i] > 0.0f) {
            p0 += (double)periodSamples[i];
            voicedFrames++;
        }
    }
    if (voicedFrames == 0) {
        /* Komplett unvoiced: nichts zu shiften, kein kuenstlicher Delay. */
        memcpy(out, in, (size_t)n * sizeof(float));
        return 0;
    }
    p0 /= (double)voicedFrames;
    if (p0 < 2.0)
        p0 = 2.0;

    /* Synthese-Offset: zwei Perioden Mitte, bei Abwaerts-Shift zusaetzlich
     * der Resampling-Lookahead. */
    D = 2.0 * p0;
    if ((double)factor < 1.0)
        D = 2.0 * p0 / (double)factor;
    if (D < 1.0)
        D = 1.0;

    memset(p->acc, 0, (size_t)n * sizeof(float));
    memset(p->wsum, 0, (size_t)n * sizeof(float));

    a = D * (double)factor;   /* erste Analyse-Marke (Eingangszeit) */
    s = D;                    /* erste Synthese-Marke (Ausgangszeit) */
    lastP = p0;

    while (s < (double)n + 2.0 * p0 && guard < maxGrains) {
        double per = psola_period_at(periodSamples, nPeriods, periodStride, a);
        int unvoiced = (per <= 0.0);
        double ps;
        int m0, m1;

        if (unvoiced) {
            per = lastP;             /* Durchreichen mit Faktor 1 */
        } else {
            lastP = per;
        }
        ps = unvoiced ? per : per / (double)factor;
        if (ps < 1.0)
            ps = 1.0;

        m0 = (int)floor(s - ps);
        m1 = (int)ceil(s + ps);
        if (m0 < 0)
            m0 = 0;
        if (m1 >= n)
            m1 = n - 1;

        if (m1 >= m0) {
            int m;
            for (m = m0; m <= m1; ++m) {
                double v = ((double)m - s) / ps;
                double w;
                double rd;
                double sample;

                if (v < -1.0)
                    v = -1.0;
                if (v > 1.0)
                    v = 1.0;
                w = 0.5 * (1.0 + cos(PL_PSOLA_PI * v));

                /* Korn-Achse auf die Zielperiode resampled. Bei unvoiced
                 * ist ps == per, also Faktor 1 (nur Durchreichen). */
                rd = a + v * per;
                sample = psola_read(in, n, rd);
                if (!isfinite(sample))
                    sample = 0.0;

                p->acc[m]  += (float)(w * sample);
                p->wsum[m] += (float)w;
            }
        }

        s += ps;
        a += per;
        guard++;
    }

    for (i = 0; i < n; ++i) {
        const float w = p->wsum[i];
        float v = (w > 1.0e-6f) ? (p->acc[i] / w) : 0.0f;
        if (!isfinite(v))
            v = 0.0f;
        out[i] = v;
    }

    return (int)(D + 0.5);
}
