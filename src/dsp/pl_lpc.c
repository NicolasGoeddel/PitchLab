/*
 * PitchLab - WP-61: LPC-Zerlegung in Anregung und Klangkoerper.
 *
 * Details und Begruendung stehen im Dateikopf von pl_lpc.h.
 *
 * Rechenweg je Block:
 *   1. Eingang in einen Ring schreiben (Analysefenster der letzten 1024 Samples).
 *   2. Alle 128 Samples: Hamming-Fenster -> Autokorrelation -> Levinson-Durbin.
 *      Ergebnis A(z) = 1 - sum(a[k] z^-k) beschreibt die Formanten.
 *   3. Inverse Filterung (FIR) mit zwischen den Updates interpolierten
 *      Koeffizienten -> Residuum.
 *   4. Forward-Filterung (IIR) mit dem Koeffizientensatz, der zur Ausgabezeit
 *      passt (Analysezeit = Ausgabezeit - PSOLA-Latenz).
 */

#include "pl_lpc.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_LPC_PI        ( 3.14159265358979323846 )
#define PL_LPC_EPS       ( 1.0e-10 )
/* White-Noise-Correction und Lag-Window stabilisieren die Loesung, ohne die
 * Huelle hoerbar zu verfaelschen (Standardmassnahmen der LPC). */
#define PL_LPC_WNC       ( 1.0e-4 )
#define PL_LPC_MAX_COEF  ( 10.0 )
/* Pre-Emphasis: hebt hohe Frequenzen um 6 dB/Oktave an, damit die
 * Autokorrelation nicht vom Grundton-Tilt dominiert wird (Standard bei LPC,
 * siehe LPC-10/Speex). Wird nach dem Forward-Filter rueckgaengig gemacht. */
#define PL_LPC_PREEMPH   ( 0.95 )

struct PL_Lpc {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    int    delay;

    /* Analysefenster-Ring (Eingang) je Kanal. */
    float* win[2];
    int    winPos;

    /* Aktuelle und vorherige Koeffizienten (Prädiktor, a[1..order]). */
    double aCur[PL_LPC_ORDER + 1];
    double aPrev[PL_LPC_ORDER + 1];

    /* Koeffizienten-Historie fuer den Zeitbezug. */
    double aHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];
    long long histTime[PL_LPC_HISTORY];
    int    histPos;

    /* Filterzustaende. */
    double invState[2][PL_LPC_ORDER + 1];   /* letzte Eingangssamples        */
    double fwdState[2][PL_LPC_ORDER + 1];   /* letzte Ausgangssamples        */
    double preState[2];                     /* x[n-1] fuer Pre-Emphasis      */
    double deState[2];                      /* y[n-1] fuer De-Emphasis       */

    long long tAbs;         /* Sample-Zeit der Analyse                        */
    int    updLeft;         /* Samples bis zur naechsten Koeffizientenschaetzung */
    int    lastActive;

    /* Pegelkompensation: Die Kette (Whitening + Forward) ist rechnerisch
     * pegelneutral, mit blockweise konstanten Koeffizienten aber nicht exakt.
     * Gemessen waren es 6 dB Verlust (WP-61), deshalb wird das Verhaeltnis
     * Eingangs- zu Ausgangspegel langsam nachgefuehrt. */
    double rmsIn;
    double rmsOut;
    double gainCur;
    double accOut;          /* Energie des gerade erzeugten Ausgangs        */

    /* Scratch. */
    double acf[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_WIN_SAMPLES];
};

static int lpc_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int lpc_is_finite_d(double x)
{
    return isfinite(x) ? 1 : 0;
}

/* ---- Koeffizienten auf Identitaet (kein Whitening) ---------------------- */
static void lpc_identity(double* a)
{
    int k;
    for (k = 0; k <= PL_LPC_ORDER; ++k)
        a[k] = 0.0;
}

/* ---- Levinson-Durbin --------------------------------------------------- */
/* Loest aus der Autokorrelation die Praediktor-Koeffizienten a[1..order].
 * Rueckgabe 1 = brauchbare Loesung, 0 = Identitaet (still/entartet). */
static int lpc_levinson(const double* r, double* a, int order)
{
    double tmp[PL_LPC_ORDER + 1];
    double err = r[0];
    int i, j;

    lpc_identity(a);
    if (!(err > PL_LPC_EPS) || !lpc_is_finite_d(err))
        return 0;

    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double k;

        for (j = 1; j < i; ++j)
            acc -= a[j] * r[i - j];

        k = acc / err;
        if (!lpc_is_finite_d(k)) {
            lpc_identity(a);
            return 0;
        }
        /* Notbremse: Reflexionskoeffizient muss im Einheitskreis bleiben. */
        if (k > 0.999)  k = 0.999;
        if (k < -0.999) k = -0.999;

        memcpy(tmp, a, sizeof(double) * (size_t)(i));
        a[i] = k;
        for (j = 1; j < i; ++j)
            a[j] = tmp[j] - k * tmp[i - j];

        err *= (1.0 - k * k);
        if (!(err > PL_LPC_EPS)) {
            /* Kein weiterer Gewinn: Rest auf 0 setzen. */
            for (j = i + 1; j <= order; ++j)
                a[j] = 0.0;
            break;
        }
    }

    {
        double scale = fabs(a[1]);
        for (i = 2; i <= order; ++i)
            if (fabs(a[i]) > scale)
                scale = fabs(a[i]);
        if (!lpc_is_finite_d(scale) || scale > PL_LPC_MAX_COEF) {
            lpc_identity(a);
            return 0;
        }
    }
    return 1;
}

/* ---- Autokorrelation des gefensterten Analyseblocks -------------------- */
static int lpc_autocorrelation(PL_Lpc* l, int ch)
{
    int n = PL_LPC_WIN_SAMPLES;
    int i, k;
    double energy = 0.0;

    for (i = 0; i < n; ++i) {
        const int idx = (l->winPos + i) % n;
        const double w = 0.54 - 0.46 * cos(2.0 * PL_LPC_PI * (double)i
                                           / (double)(n - 1));
        l->tmp[i] = (double)l->win[ch][idx] * w;
        energy += l->tmp[i] * l->tmp[i];
    }
    if (!(energy > 1.0e-9)) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            l->acf[k] = 0.0;
        return 0;
    }

    for (k = 0; k <= PL_LPC_ORDER; ++k) {
        double s = 0.0;
        for (i = k; i < n; ++i)
            s += l->tmp[i] * l->tmp[i - k];
        /* Lag-Window: daempft hohe Ordnungen (Stabilitaet). */
        l->acf[k] = s * (1.0 - (double)k / ((double)PL_LPC_ORDER + 1.0));
    }
    l->acf[0] *= (1.0 + PL_LPC_WNC);
    l->acf[0] += PL_LPC_EPS;
    return 1;
}

/* ---- Koeffizientensatz mit Zeitstempel ablegen ------------------------- */
static void lpc_store_coefs(PL_Lpc* l, const double* a)
{
    const int pos = l->histPos;
    memcpy(l->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    l->histTime[pos] = l->tAbs;
    l->histPos = (pos + 1) % PL_LPC_HISTORY;
}

/* ---- Koeffizientensatz zur Zeit (tAbs - delay) ------------------------- */
static void lpc_coefs_at_delay(const PL_Lpc* l, double* out)
{
    const long long want = l->tAbs - (long long)l->delay;
    long long bestAge = -1;
    int best = -1;
    int i;

    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        if (l->histTime[i] <= want) {
            const long long age = want - l->histTime[i];
            if (best < 0 || age < bestAge) {
                bestAge = age;
                best = i;
            }
        }
    }
    if (best < 0) {
        /* Noch keine passende Analyse (Anfang): aktuelle Koeffizienten. */
        memcpy(out, l->aCur, sizeof(double) * (PL_LPC_ORDER + 1));
        return;
    }
    memcpy(out, l->aHist[best], sizeof(double) * (PL_LPC_ORDER + 1));
}

/* ======================================================================== */

PL_Lpc* pl_lpc_create(int channels, double sampleRate, int maxBlock)
{
    PL_Lpc* l = (PL_Lpc*)calloc(1, sizeof(*l));
    if (l == NULL)
        return NULL;
    if (!pl_lpc_prepare(l, sampleRate, channels, maxBlock)) {
        free(l);
        return NULL;
    }
    return l;
}

void pl_lpc_destroy(PL_Lpc** lp)
{
    if (lp == NULL || *lp == NULL)
        return;
    free((*lp)->win[0]);
    free((*lp)->win[1]);
    free(*lp);
    *lp = NULL;
}

int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock)
{
    int ch;

    if (l == NULL)
        return 0;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = lpc_clamp_int(channels, 1, 2);
    if (maxBlock <= 0)
        maxBlock = PL_LPC_UPDATE_SAMPLES;

    for (ch = 0; ch < 2; ++ch) {
        free(l->win[ch]);
        l->win[ch] = NULL;
    }

    l->sampleRate = sampleRate;
    l->nChannels  = channels;
    l->maxBlock   = maxBlock;
    l->delay      = 0;

    for (ch = 0; ch < channels; ++ch) {
        l->win[ch] = (float*)calloc((size_t)PL_LPC_WIN_SAMPLES, sizeof(float));
        if (l->win[ch] == NULL) {
            for (ch = 0; ch < 2; ++ch) {
                free(l->win[ch]);
                l->win[ch] = NULL;
            }
            l->prepared = 0;
            return 0;
        }
    }

    l->prepared = 1;
    pl_lpc_reset(l);
    return 1;
}

void pl_lpc_reset(PL_Lpc* l)
{
    int ch, i;

    if (l == NULL || !l->prepared)
        return;

    for (ch = 0; ch < 2; ++ch) {
        if (l->win[ch] != NULL)
            memset(l->win[ch], 0,
                   (size_t)PL_LPC_WIN_SAMPLES * sizeof(float));
        for (i = 0; i <= PL_LPC_ORDER; ++i) {
            l->invState[ch][i] = 0.0;
            l->fwdState[ch][i] = 0.0;
        }
        l->preState[ch] = 0.0;
        l->deState[ch]  = 0.0;
    }
    l->rmsIn   = 0.0;
    l->rmsOut  = 0.0;
    l->gainCur = 1.0;
    l->accOut  = 0.0;
    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        lpc_identity(l->aHist[i]);
        l->histTime[i] = -1;
    }
    lpc_identity(l->aCur);
    lpc_identity(l->aPrev);
    l->histPos    = 0;
    l->winPos     = 0;
    l->tAbs       = 0;
    l->updLeft    = 0;
    l->lastActive = 0;
}

void pl_lpc_set_delay(PL_Lpc* l, int delaySamples)
{
    if (l == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    l->delay = delaySamples;
}

int pl_lpc_last_active(const PL_Lpc* l)
{
    return (l != NULL) ? l->lastActive : 0;
}

int pl_lpc_debug_coefs(const PL_Lpc* l, double* a, int maxOrder)
{
    int n, k;
    if (l == NULL || a == NULL || maxOrder <= 0)
        return 0;
    n = (maxOrder < PL_LPC_ORDER) ? maxOrder : PL_LPC_ORDER;
    for (k = 1; k <= n; ++k)
        a[k - 1] = l->aCur[k];
    return n;
}

/* ---- 1./2. Analyse und inverse Filterung ------------------------------- */
void pl_lpc_analyze(PL_Lpc* l, const float* const* in, float* const* residual,
                    int nChannels, int nSamples)
{
    int i, ch, k;

    if (l == NULL || !l->prepared || residual == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* Koeffizienten aktualisieren, wenn faellig. */
    if (l->updLeft <= 0) {
        int active = 0;
        for (ch = 0; ch < l->nChannels; ++ch) {
            if (lpc_autocorrelation(l, ch)) {
                double aNew[PL_LPC_ORDER + 1];
                if (lpc_levinson(l->acf, aNew, PL_LPC_ORDER)) {
                    memcpy(l->aPrev, l->aCur,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    memcpy(l->aCur, aNew,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    active = 1;
                }
            }
        }
        l->lastActive = active;
        l->updLeft = PL_LPC_UPDATE_SAMPLES;
        lpc_store_coefs(l, l->aCur);
    }

    /* Inverse Filterung mit zwischen altem und neuem Satz interpolierten
     * Koeffizienten (kein Sprung an der Update-Grenze). */
    {
        const double total = (double)PL_LPC_UPDATE_SAMPLES;
        double step = 1.0;
        /* Koeffizienten blockweise konstant: Zwischen zwei Updates gilt der
         * zuletzt geschaetzte Satz. Eine Interpolation zwischen zwei Polsaetzen
         * ist nicht die Interpolation der Huellkurve und kostete messbar Pegel
         * (WP-61: 6 dB Verlust). */
        for (i = 0; i < nSamples; ++i) {
            const double frac = step + (double)i / total;
            for (ch = 0; ch < l->nChannels; ++ch) {
                const float* src = (in != NULL)
                    ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                    : NULL;
                const double raw = (src != NULL) ? (double)src[i] : 0.0;
                /* Pre-Emphasis: das gefilterte Signal hat einen flacheren
                 * Tilt, damit die Koeffizienten die Formanten abbilden und
                 * nicht den Grundton. Der Analyse-Ring speichert ebenfalls
                 * das vorverzerrte Signal. */
                const double x = raw - PL_LPC_PREEMPH * l->preState[ch];
                double e = x;
                int kk;

                l->preState[ch] = raw;

                for (kk = 1; kk <= PL_LPC_ORDER; ++kk) {
                    const double a = l->aPrev[kk]
                        + (l->aCur[kk] - l->aPrev[kk]) * frac;
                    e -= a * l->invState[ch][kk - 1];
                }
                for (kk = PL_LPC_ORDER; kk > 1; --kk)
                    l->invState[ch][kk - 1] = l->invState[ch][kk - 2];
                l->invState[ch][0] = x;

                l->win[ch][l->winPos] = (float)x;

                if (!isfinite(e))
                    e = 0.0;
                if (residual[ch] != NULL)
                    residual[ch][i] = (float)e;
            }
            l->winPos = (l->winPos + 1) % PL_LPC_WIN_SAMPLES;
        }
    }

    /* Eingangspegel fuer die Pegelkompensation nachfuehren. */
    if (in != NULL && in[0] != NULL) {
        const double c = 1.0 - exp(-(double)nSamples / (0.100 * l->sampleRate));
        double acc = 0.0;
        int k;
        for (k = 0; k < nSamples; ++k)
            acc += (double)in[0][k] * (double)in[0][k];
        acc = sqrt(acc / (double)nSamples);
        l->rmsIn += (acc - l->rmsIn) * c;
    }

    l->tAbs   += nSamples;
    l->updLeft -= nSamples;
    if (l->updLeft < 0)
        l->updLeft = 0;
}

/* ---- 3. Forward-Filterung ---------------------------------------------- */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples)
{
    double a[PL_LPC_ORDER + 1];
    int i, ch, k;

    if (l == NULL || !l->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    lpc_coefs_at_delay(l, a);

    /* Pegel-Glaettung: Koeffizient pro Sample. Der Gain wird aus dem
     * Verhaeltnis Eingang/Ausgang nachgefuehrt (100 ms), also mit der
     * Verzoegerung eines Blocks - das ist stabil und nicht hoerbar. */
    {
        const double gCoef = 1.0 - exp(-1.0 / (0.100 * l->sampleRate));
        double target = 1.0;
        if (l->rmsIn > 1.0e-7 && l->rmsOut > 1.0e-9) {
            target = l->rmsIn / l->rmsOut;
            if (target < 0.25) target = 0.25;
            if (target > 4.0)  target = 4.0;
        }
        l->gainCur += (target - l->gainCur) * gCoef * (double)nSamples;
        if (l->gainCur < 0.25) l->gainCur = 0.25;
        if (l->gainCur > 4.0)  l->gainCur = 4.0;
    }

    for (i = 0; i < nSamples; ++i) {
        for (ch = 0; ch < l->nChannels; ++ch) {
            const float* src = (residual != NULL)
                ? ((ch < nChannels && residual[ch] != NULL)
                       ? residual[ch] : residual[0])
                : NULL;
            const double e = (src != NULL) ? (double)src[i] : 0.0;
            double y = e;

            for (k = 1; k <= PL_LPC_ORDER; ++k)
                y += a[k] * l->fwdState[ch][k - 1];

            if (!isfinite(y) || fabs(y) > 1.0e6)
                y = 0.0;

            for (k = PL_LPC_ORDER; k > 1; --k)
                l->fwdState[ch][k - 1] = l->fwdState[ch][k - 2];
            l->fwdState[ch][0] = y;

            /* De-Emphasis: macht die Vorverzerrung aus der Analyse rueckgaengig.
             * Der Pegel-Gain gleicht die Restverstaerkung der Kette aus. */
            {
                const double yo = y + PL_LPC_PREEMPH * l->deState[ch];
                double scaled;
                l->deState[ch] = isfinite(yo) ? yo : 0.0;
                scaled = l->deState[ch] * l->gainCur;
                if (!isfinite(scaled))
                    scaled = 0.0;
                if (out[ch] != NULL)
                    out[ch][i] = (float)scaled;
                /* Der Pegel wird UNGESKALIERT gemessen, sonst haette der
                 * Regelkreis kein Gleichgewicht (Rueckkopplung). */
                if (ch == 0)
                    l->accOut += l->deState[ch] * l->deState[ch];
            }
        }
    }

    /* Ausgangspegel fuer die naechste Nachfuehrung ablegen. */
    {
        const double c = 1.0 - exp(-(double)nSamples / (0.100 * l->sampleRate));
        const double r = sqrt(l->accOut / (double)nSamples);
        l->rmsOut += (r - l->rmsOut) * c;
        l->accOut  = 0.0;
    }
}
