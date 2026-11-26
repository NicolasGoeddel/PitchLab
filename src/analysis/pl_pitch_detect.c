/*
 * PitchLab - Pitch Detection (Meilenstein P3 + Tiefe-Toene-Pfad), Impl.
 *
 * Siehe pl_pitch_detect.h fuer das Verfahren. Keine Allokation im
 * Audio-Pfad: alle Puffer werden in pl_pitch_detect_prepare() angelegt.
 * Denormal-/NaN-Schutz: alle Eingangswerte und Zwischensummen werden
 * geprueft, bevor sie in die Glaettung gelangen.
 *
 * Zweipfad-Detektion (Tiefe-Toene-Erweiterung):
 *   - kurzer Pfad N'=512 (~43 ms @12 kHz) fuer Reaktion und f0 > 100 Hz,
 *   - langer Pfad N'=1024 (~85 ms @12 kHz) nur ausgewertet, wenn der kurze
 *     Pfad unvoiced ist oder eine f0 < 100 Hz liefert (dort reicht das kurze
 *     Fenster physikalisch nicht fuer 2 Perioden).
 *   Der Suchbereich des langen Pfads reicht bis 25 Hz hinunter. Der kurze
 *   Pfad bleibt unveraendert (55..1200 Hz), damit Reaktionszeit und
 *   bestehende Tests (D1-D5) identisch bleiben.
 */

#include "pl_pitch_detect.h"
#include "pl_fft.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Klasse-2-Atomik (WP-32a): Konfigurationsfelder, die vom Control-Thread
 * gesetzt und im Audio-Thread gelesen werden. Relaxed genuegt (nur ein
 * einzelner skalarer Wert je Zugriff; kein Ordnungsbedarf gegenueber anderen
 * Feldern). Fallback ohne <stdatomic.h> bleibt verhaltensneutral. */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_FLOAT           _Atomic float
# define PL_ATOMIC_LOAD_RLX(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_ULL             _Atomic unsigned long long
# define PL_ATOMIC_LOAD_ULL(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_ADD_ULL(p, v)   atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_STORE_ULL(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
#else
# define PL_ATOMIC_FLOAT           float
# define PL_ATOMIC_LOAD_RLX(p)     (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
# define PL_ATOMIC_ULL             unsigned long long
# define PL_ATOMIC_LOAD_ULL(p)     (*(p))
# define PL_ATOMIC_ADD_ULL(p, v)   (*(p) += (v))
# define PL_ATOMIC_STORE_ULL(p, v) (*(p) = (v))
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PL_FIR_TAPS            ( 64 )
#define PL_ANALYSIS_WIN        ( 512 )  /* kurzer Pfad N'=512 (42,7 ms @12 kHz) */
#define PL_ANALYSIS_WIN_LONG   ( 1024 ) /* langer Pfad N'=1024 (85,3 ms @12 kHz) */
#define PL_ANALYSIS_HOP        ( 64 )   /* 5,3 ms @12 kHz             */
#define PL_F_MIN_HZ            ( 25.0 ) /* untere Grenze (langer Pfad) */
#define PL_F_SHORT_MIN_HZ      ( 55.0 ) /* untere Grenze kurzer Pfad  */
#define PL_F_MAX_HZ            ( 1200.0 )
#define PL_LOW_SPLIT_HZ        ( 100.0 )/* unterhalb -> langer Pfad    */
#define PL_TAU_SMOOTH_SEC      ( 0.025 ) /* 1-Pol Glaettung (Noten/Pitch) */
#define PL_TAU_FAST_SEC        ( 0.008 ) /* adaptiv bei grossen Spruengen */
#define PL_TAU_BEND_SEC        ( 0.015 ) /* Bend-Pfad (Vibrato erhalten)   */
#define PL_LARGE_JUMP_OCT      ( 0.1 )   /* ab hier schnelle Glaettung     */

struct PL_PitchDetector {
    /* Konfiguration */
    double fs;
    int    decim;          /* Dezimationsfaktor D */
    double fsDec;          /* fs / D */
    PL_ATOMIC_FLOAT a4;
    PL_ATOMIC_FLOAT gate;           /* Konfidenz-Gate */
    PL_ATOMIC_FLOAT threshold;      /* CMNDF-Schwelle */
    /* WP-62-Rest: gueltiger f0-Bereich und Zeitverhalten der Nachfuehrung. */
    PL_ATOMIC_FLOAT fMinHz;
    PL_ATOMIC_FLOAT fMaxHz;
    PL_ATOMIC_FLOAT resp;
    float  rmsGate;

    /* Geometrie */
    int    win;            /* kurzes Analysefenster */
    int    winLong;        /* langes Analysefenster */
    int    hop;
    int    tauMin;         /* kurzer Pfad */
    int    tauMax;
    int    tauMinLong;     /* langer Pfad */
    int    tauMaxLong;
    int    bufLen;         /* Ring-/Arbeitspuffer (langer Pfad) */

    /* Anti-Alias-FIR */
    float  firCoef[PL_FIR_TAPS];
    float  firHist[PL_FIR_TAPS];
    int    firPos;
    int    decPhase;

    /* Dezimiertes Signal (Ring) */
    float* ring;
    long long decCount;
    long long lastAnalysis;

    /* Arbeitspuffer fuer einen Analyseframe */
    float*  work;          /* bufLen Samples, linear */
    double* diff;          /* tauMaxLong+1 */
    double* cmndf;         /* tauMaxLong+1 */

    /* Vorallokierte Real-FFT-Kreuzkorrelation fuer YIN (0 Alloc im Audio-Pfad). */
    void*          fftShort;
    void*          fftLong;
    int            nfftShort;
    int            nfftLong;
    float*         fftBufA;
    float*         fftBufB;
    float_complex* fftSpecA;
    float_complex* fftSpecB;
    double*        prefixSq;

    /* Glaettung */
    double smLog;          /* 1-Pol Zustand (Noten-/Pitch-Pfad) */
    double fastLog;        /* 1-Pol Zustand (Bend-Pfad) */
    double stableF0;       /* letzter geglaetteter Wert (Oktavschutz) */
    int    stableValid;

    double medHist[5];
    int    medPos;
    int    medCount;

    int    octPending;
    int    prevVoiced;     /* Voiced-Zustand des VORHERIGEN Analyse-Frames */

    /* Diagnose-Zaehler des Analysepfads (allokationsfrei, atomar). */
    PL_ATOMIC_ULL framesTotal;
    PL_ATOMIC_ULL framesSkippedSilence;
    PL_ATOMIC_ULL framesExpensive;

    PL_PitchResult last;
};

/* -------------------------------------------------------------------------- */
/* Hilfsfunktionen                                                            */
/* -------------------------------------------------------------------------- */

static int pl_next_pow2(int n)
{
    int p = 64;
    while (p < n)
        p <<= 1;
    return p;
}

static double pl_log2(double x)
{
    return log(x) / log(2.0);
}

/* Median der bis zu 5 gespeicherten log2-Werte. */
static double pl_median5(const double* hist, int count)
{
    double tmp[5];
    int i, j;

    if (count <= 0)
        return 0.0;
    for (i = 0; i < count; i++)
        tmp[i] = hist[i];
    /* Einfache Sortierung (max. 5 Elemente). */
    for (i = 1; i < count; i++) {
        double v = tmp[i];
        j = i - 1;
        while (j >= 0 && tmp[j] > v) {
            tmp[j + 1] = tmp[j];
            j--;
        }
        tmp[j + 1] = v;
    }
    if (count & 1)
        return tmp[count / 2];
    return 0.5 * (tmp[count / 2 - 1] + tmp[count / 2]);
}

/* Blackman-fensterbehafteter Sinc-Tiefpass, Gleichverstaerkung 1. */
static void pl_design_fir(PL_PitchDetector* d, double cutoffHz)
{
    const int n = PL_FIR_TAPS;
    const double m = (double)(n - 1) * 0.5;
    const double fc = cutoffHz / d->fs;   /* normiert auf 0..0.5 */
    double sum = 0.0;
    int k;

    for (k = 0; k < n; k++) {
        double x = (double)k - m;
        double sinc = (fabs(x) < 1e-9) ? (2.0 * fc)
                                       : (sin(2.0 * M_PI * fc * x) / (M_PI * x));
        double wn = 0.42
                  - 0.5  * cos(2.0 * M_PI * (double)k / (double)(n - 1))
                  + 0.08 * cos(4.0 * M_PI * (double)k / (double)(n - 1));
        d->firCoef[k] = (float)(sinc * wn);
        sum += (double)d->firCoef[k];
    }
    if (fabs(sum) > 1e-12) {
        for (k = 0; k < n; k++)
            d->firCoef[k] = (float)((double)d->firCoef[k] / sum);
    }
}

/* Ein Anti-Alias-FIR-Schritt um einen Host-Sample. */
static float pl_fir_step(PL_PitchDetector* d, float x)
{
    float y = 0.0f;
    int k;

    d->firHist[d->firPos] = x;
    for (k = 0; k < PL_FIR_TAPS; k++) {
        int idx = d->firPos - k;
        if (idx < 0)
            idx += PL_FIR_TAPS;
        y += d->firCoef[k] * d->firHist[idx];
    }
    d->firPos = (d->firPos + 1) % PL_FIR_TAPS;
    return y;
}

/* -------------------------------------------------------------------------- */
/* Lifecycle                                                                  */
/* -------------------------------------------------------------------------- */

PL_PitchDetector* pl_pitch_detect_create(void)
{
    PL_PitchDetector* d = (PL_PitchDetector*)calloc(1, sizeof(PL_PitchDetector));
    if (d == NULL)
        return NULL;

    d->fs        = 48000.0;
    d->decim     = 4;
    d->fsDec     = 12000.0;
    PL_ATOMIC_STORE_RLX(&d->a4, 440.0f);
    PL_ATOMIC_STORE_RLX(&d->gate, 0.7f);
    PL_ATOMIC_STORE_RLX(&d->threshold, 0.15f);
    PL_ATOMIC_STORE_RLX(&d->fMinHz, 25.0f);
    PL_ATOMIC_STORE_RLX(&d->fMaxHz, 1200.0f);
    PL_ATOMIC_STORE_RLX(&d->resp, 1.0f);
    d->rmsGate   = 0.0005f;   /* ~ -66 dBFS */
    d->win       = PL_ANALYSIS_WIN;
    d->winLong   = PL_ANALYSIS_WIN_LONG;
    d->hop       = PL_ANALYSIS_HOP;
    d->tauMin    = 10;
    d->tauMax    = 219;
    d->tauMinLong = 10;
    d->tauMaxLong = 480;
    d->bufLen    = PL_ANALYSIS_WIN_LONG + d->tauMaxLong + 2;

    pl_pitch_detect_reset(d);
    return d;
}

void pl_pitch_detect_destroy(PL_PitchDetector** d)
{
    if (d == NULL || *d == NULL)
        return;
    pl_rfft_destroy(&(*d)->fftShort);
    pl_rfft_destroy(&(*d)->fftLong);
    free((*d)->fftBufA);
    free((*d)->fftBufB);
    free((*d)->fftSpecA);
    free((*d)->fftSpecB);
    free((*d)->prefixSq);
    free((*d)->ring);
    free((*d)->work);
    free((*d)->diff);
    free((*d)->cmndf);
    free(*d);
    *d = NULL;
}

void pl_pitch_detect_prepare(PL_PitchDetector* d, double sampleRate)
{
    int d2;
    double fsDec;

    if (d == NULL)
        return;

    if (!(sampleRate > 8000.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    d->fs = sampleRate;

    /* Dezimationsfaktor: Ziel ~12 kHz (4 @48k, 8 @96k). */
    d2 = (int)floor(sampleRate / 12000.0 + 0.5);
    if (d2 < 1)
        d2 = 1;
    d->decim = d2;
    fsDec = sampleRate / (double)d2;
    d->fsDec = fsDec;

    d->win     = PL_ANALYSIS_WIN;
    d->winLong = PL_ANALYSIS_WIN_LONG;
    d->hop     = PL_ANALYSIS_HOP;

    /* Kurzer Pfad: 55..1200 Hz (unveraendert). */
    d->tauMin = (int)floor(fsDec / PL_F_MAX_HZ);
    if (d->tauMin < 2)
        d->tauMin = 2;
    d->tauMax = (int)ceil(fsDec / PL_F_SHORT_MIN_HZ);
    if (d->tauMax <= d->tauMin)
        d->tauMax = d->tauMin + 1;

    /* Langer Pfad: 25..1200 Hz. */
    d->tauMinLong = d->tauMin;
    d->tauMaxLong = (int)ceil(fsDec / PL_F_MIN_HZ);
    if (d->tauMaxLong <= d->tauMinLong)
        d->tauMaxLong = d->tauMinLong + 1;

    /* Ring muss das lange Fenster + groessten tau aufnehmen. */
    d->bufLen = d->winLong + d->tauMaxLong + 2;

    /* Puffer (neu) allokieren - ausschliesslich hier, nie im Audio-Pfad. */
    pl_rfft_destroy(&d->fftShort);
    pl_rfft_destroy(&d->fftLong);
    free(d->fftBufA);
    free(d->fftBufB);
    free(d->fftSpecA);
    free(d->fftSpecB);
    free(d->prefixSq);
    free(d->ring);
    free(d->work);
    free(d->diff);
    free(d->cmndf);
    d->nfftShort = pl_next_pow2(d->win + d->tauMax);
    d->nfftLong  = pl_next_pow2(d->winLong + d->tauMaxLong);
    {
        const int maxNfft = (d->nfftLong > d->nfftShort)
                            ? d->nfftLong : d->nfftShort;
        pl_rfft_create(&d->fftShort, d->nfftShort);
        pl_rfft_create(&d->fftLong, d->nfftLong);
        d->fftBufA  = (float*)calloc((size_t)maxNfft, sizeof(float));
        d->fftBufB  = (float*)calloc((size_t)maxNfft, sizeof(float));
        d->fftSpecA = (float_complex*)calloc((size_t)(maxNfft / 2 + 1),
                                             sizeof(float_complex));
        d->fftSpecB = (float_complex*)calloc((size_t)(maxNfft / 2 + 1),
                                             sizeof(float_complex));
        d->prefixSq = (double*)calloc((size_t)(maxNfft + 1), sizeof(double));
    }
    d->ring  = (float*)calloc((size_t)d->bufLen, sizeof(float));
    d->work  = (float*)calloc((size_t)d->bufLen, sizeof(float));
    d->diff  = (double*)calloc((size_t)(d->tauMaxLong + 3), sizeof(double));
    d->cmndf = (double*)calloc((size_t)(d->tauMaxLong + 3), sizeof(double));

    {
        double cutoff = 5000.0;
        double nyq = 0.45 * fsDec;
        if (nyq < cutoff)
            cutoff = nyq;
        pl_design_fir(d, cutoff);
    }

    pl_pitch_detect_reset(d);
}

void pl_pitch_detect_reset(PL_PitchDetector* d)
{
    if (d == NULL)
        return;

    memset(d->firHist, 0, sizeof(d->firHist));
    d->firPos = 0;
    d->decPhase = 0;
    d->decCount = 0;
    d->lastAnalysis = 0;

    if (d->ring != NULL)
        memset(d->ring, 0, (size_t)d->bufLen * sizeof(float));
    if (d->work != NULL)
        memset(d->work, 0, (size_t)d->bufLen * sizeof(float));

    pl_pitch_detect_reset_stats(d);

    d->smLog = 0.0;
    d->fastLog = 0.0;
    d->stableF0 = 0.0;
    d->stableValid = 0;
    d->medPos = 0;
    d->medCount = 0;
    d->octPending = 0;
    d->prevVoiced = 0;
    memset(d->medHist, 0, sizeof(d->medHist));

    memset(&d->last, 0, sizeof(d->last));
    d->last.midiNote = -1;
}

/* -------------------------------------------------------------------------- */
/* Parameter                                                                  */
/* -------------------------------------------------------------------------- */

void pl_pitch_detect_setA4(PL_PitchDetector* d, float a4Hz)
{
    if (d == NULL)
        return;
    if (!isfinite(a4Hz) || a4Hz < 300.0f || a4Hz > 600.0f)
        a4Hz = 440.0f;
    PL_ATOMIC_STORE_RLX(&d->a4, a4Hz);
}

void pl_pitch_detect_setConfidenceGate(PL_PitchDetector* d, float gate)
{
    if (d == NULL)
        return;
    if (!isfinite(gate))
        gate = 0.7f;
    PL_ATOMIC_STORE_RLX(&d->gate, gate < 0.0f ? 0.0f : (gate > 1.0f ? 1.0f : gate));
}

void pl_pitch_detect_setThreshold(PL_PitchDetector* d, float threshold)
{
    if (d == NULL)
        return;
    if (!isfinite(threshold))
        threshold = 0.15f;
    PL_ATOMIC_STORE_RLX(&d->threshold,
                        threshold < 0.01f ? 0.01f : (threshold > 1.0f ? 1.0f : threshold));
}

void pl_pitch_detect_setRmsGate(PL_PitchDetector* d, float rmsGate)
{
    if (d == NULL)
        return;
    if (!isfinite(rmsGate) || rmsGate < 0.0f)
        rmsGate = 0.0f;
    d->rmsGate = rmsGate;
}

/* WP-62-Rest: Untergrenze des Suchbereichs. Hebt eine zu grosse Grenze auf
 * (Obergrenze - 1 Hz) an, damit stets min < max gilt. */
void pl_pitch_detect_setMinHz(PL_PitchDetector* d, float minHz)
{
    float maxHz;
    if (d == NULL)
        return;
    if (!isfinite(minHz) || minHz < 1.0f)
        minHz = 1.0f;
    maxHz = PL_ATOMIC_LOAD_RLX(&d->fMaxHz);
    if (!isfinite(maxHz) || maxHz <= minHz)
        maxHz = minHz + 1.0f;
    if (maxHz > 1200.0f && minHz >= maxHz)   /* Sicherheitsnetz */
        maxHz = minHz + 1.0f;
    PL_ATOMIC_STORE_RLX(&d->fMaxHz, maxHz);
    PL_ATOMIC_STORE_RLX(&d->fMinHz, minHz);
}

/* WP-62-Rest: Obergrenze des Suchbereichs. Senkt eine zu kleine Grenze auf
 * (Untergrenze + 1 Hz) ab, damit stets min < max gilt. */
void pl_pitch_detect_setMaxHz(PL_PitchDetector* d, float maxHz)
{
    float minHz;
    if (d == NULL)
        return;
    if (!isfinite(maxHz) || maxHz < 2.0f)
        maxHz = 2.0f;
    minHz = PL_ATOMIC_LOAD_RLX(&d->fMinHz);
    if (!isfinite(minHz) || minHz < 1.0f)
        minHz = 1.0f;
    if (minHz >= maxHz)
        minHz = maxHz - 1.0f;
    if (minHz < 1.0f)
        minHz = 1.0f;
    PL_ATOMIC_STORE_RLX(&d->fMinHz, minHz);
    PL_ATOMIC_STORE_RLX(&d->fMaxHz, maxHz);
}

/* WP-62-Rest: Multiplikator der Glaettungszeit (Default 1.0). */
void pl_pitch_detect_setResponsiveness(PL_PitchDetector* d, float factor)
{
    if (d == NULL)
        return;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    if (factor < 0.05f) factor = 0.05f;
    if (factor > 20.0f) factor = 20.0f;
    PL_ATOMIC_STORE_RLX(&d->resp, factor);
}

/* -------------------------------------------------------------------------- */
/* Rohe YIN/CMNDF-Analyse eines Fensters (ohne Glaettung/Zustand)             */
/* -------------------------------------------------------------------------- */
/* w[0..W-1] ist das Referenzfenster; w[W-1+tauMax] muss gueltig sein.        */
static void pl_analyse_window(PL_PitchDetector* d,
                              const float* w, int W,
                              int tauMin, int tauMax,
                              double* outF0, double* outConf, double* outRms)
{
    int i, tau, k;
    double running = 0.0;
    double bestVal;
    int    tau0;
    double tauRef;
    double confidence;
    double rms = 0.0;
    double f0raw = 0.0;
    const int total = W + tauMax;
    const int useShort = (total <= d->nfftShort);
    void* const fft = useShort ? d->fftShort : d->fftLong;
    const int nfft = useShort ? d->nfftShort : d->nfftLong;
    const int half = nfft / 2;
    double E0;

    /* Prefix-Summe der Quadrate ueber [0 .. W + tauMax - 1] und RMS (VAD). */
    d->prefixSq[0] = 0.0;
    for (i = 0; i < total; i++) {
        const double wi = (double)w[i];
        d->prefixSq[i + 1] = d->prefixSq[i] + wi * wi;
    }
    E0 = d->prefixSq[W];
    rms = sqrt(E0 / (double)W);

    /* Kreuzkorrelation r[tau] = sum_{j=0}^{W-1} w[j] * w[j + tau] via rfft. */
    memcpy(d->fftBufA, w, (size_t)W * sizeof(float));
    if (W < nfft)
        memset(d->fftBufA + W, 0, (size_t)(nfft - W) * sizeof(float));
    memcpy(d->fftBufB, w, (size_t)total * sizeof(float));
    if (total < nfft)
        memset(d->fftBufB + total, 0, (size_t)(nfft - total) * sizeof(float));

    pl_rfft_forward(fft, d->fftBufA, d->fftSpecA);
    pl_rfft_forward(fft, d->fftBufB, d->fftSpecB);

    for (k = 0; k <= half; k++) {
        const float ar = crealf(d->fftSpecA[k]);
        const float ai = cimagf(d->fftSpecA[k]);
        const float br = crealf(d->fftSpecB[k]);
        const float bi = cimagf(d->fftSpecB[k]);
        d->fftSpecA[k] = cmplxf(ar * br + ai * bi, ar * bi - ai * br);
    }
    pl_rfft_backward(fft, d->fftSpecA, d->fftBufA);

    /* Differenzfunktion d(tau) = E0 + Etau - 2 * r[tau]. */
    d->diff[0] = 0.0;
    for (tau = 1; tau <= tauMax; tau++) {
        const double Etau = d->prefixSq[W + tau] - d->prefixSq[tau];
        double val = E0 + Etau - 2.0 * (double)d->fftBufA[tau];
        if (val < 0.0)
            val = 0.0;
        d->diff[tau] = val;
    }

    /* CMNDF. */
    d->cmndf[0] = 1.0;
    for (tau = 1; tau <= tauMax; tau++) {
        running += d->diff[tau];
        d->cmndf[tau] = (running > 1e-12) ? (d->diff[tau] * (double)tau / running)
                                          : 1.0;
    }

    /* Erster lokales Minimum unterhalb der Schwelle suchen. */
    tau = tauMin;
    while (tau <= tauMax && d->cmndf[tau] >= (double)PL_ATOMIC_LOAD_RLX(&d->threshold))
        tau++;

    if (tau > tauMax) {
        /* Kein Kandidat unter der Schwelle: globales Minimum (Konfidenz
           wird damit automatisch niedrig). */
        tau0 = tauMin;
        bestVal = d->cmndf[tauMin];
        for (tau = tauMin + 1; tau <= tauMax; tau++) {
            if (d->cmndf[tau] < bestVal) {
                bestVal = d->cmndf[tau];
                tau0 = tau;
            }
        }
    } else {
        /* Zum lokalen Minimum absteigen. */
        while (tau + 1 <= tauMax && d->cmndf[tau + 1] < d->cmndf[tau])
            tau++;
        tau0 = tau;
    }

    /* Parabolische Interpolation um tau0.
       Bewusst auf der *unnormalisierten* Differenzfunktion d(tau), nicht auf
       der CMNDF: der Normierungsfaktor tau/sum(d) verschiebt das Minimum
       systematisch zu kleineren tau und erzeugt sonst einen Hochton-Bias. */
    tauRef = (double)tau0;
    if (tau0 > tauMin && tau0 < tauMax) {
        double a = d->diff[tau0 - 1];
        double b = d->diff[tau0];
        double c = d->diff[tau0 + 1];
        double denom = (a - 2.0 * b + c);
        if (fabs(denom) > 1e-12) {
            double delta = 0.5 * (a - c) / denom;
            if (isfinite(delta) && fabs(delta) <= 1.0)
                tauRef = (double)tau0 + delta;
        }
    }

    confidence = 1.0 - d->cmndf[tau0];
    if (!isfinite(confidence))
        confidence = 0.0;
    if (confidence < 0.0) confidence = 0.0;
    if (confidence > 1.0) confidence = 1.0;

    if (tauRef > 0.0 && isfinite(tauRef))
        f0raw = d->fsDec / tauRef;

    *outF0 = f0raw;
    *outConf = confidence;
    *outRms = rms;
}

/* -------------------------------------------------------------------------- */
/* Analyse eines Frames: kurzer Pfad, bei Bedarf langer Pfad, dann Glaettung   */
/* -------------------------------------------------------------------------- */

static void pl_analyse_frame(PL_PitchDetector* d)
{
    const int sLen = d->win + d->tauMax + 2;  /* alte kurze Puffergroesse */
    long long start = d->decCount - (long long)d->bufLen;
    int i;
    double f0S = 0.0, cS = 0.0, rS = 0.0;
    double f0L = 0.0, cL = 0.0, rL = 0.0;
    int shortOK, longOK = 0, haveLong = 0;
    double cand = 0.0, confidence, rms;
    int voiced;
    const float* ws;
    double eShort = 0.0, eLong = 0.0;
    double rmsShort, rmsLong;

    /* Ring linearisieren: work[0] = aeltestes, work[bufLen-1] = neuestes. */
    for (i = 0; i < d->bufLen; i++) {
        int idx = (int)((start + (long long)i) % (long long)d->bufLen);
        float v = d->ring[idx];
        /* Denormal-Flush. */
        if (fabsf(v) < 1e-20f)
            v = 0.0f;
        d->work[i] = v;
    }

    /* Kurzer Pfad nutzt die letzten sLen Samples (= exakt das alte Fenster). */
    ws = d->work + (d->bufLen - sLen);

    /* ---- Billige Stille-Vorpruefung (O(win + winLong)) -----------------
     * Die teure Differenzfunktion (O(win * tauMax)) wird nur gebraucht, wenn
     * ein Pfad ueberhaupt voiced werden kann. BEIDE Voiced-Bedingungen
     * verlangen rms >= rmsGate; liegt also sowohl das kurze als auch das
     * lange Analysefenster unter dem Gate, ist das Ergebnis zwingend
     * unvoiced. In diesem Fall wird exakt der bisherige unvoiced-Zweig
     * ausgefuehrt (f0 = 0, voiced = 0, midiNote = -1, rms = rms des kurzen
     * Fensters, confidence = 0 - die CMNDF ist bei fehlendem Kandidaten
     * konstant 1, also 1 - 1 = 0). Verhaltensneutral: kein Frame, der heute
     * voiced waere, wird uebersprungen. */
    for (i = 0; i < d->win; i++)
        eShort += (double)ws[i] * (double)ws[i];
    for (i = 0; i < d->winLong; i++)
        eLong += (double)d->work[i] * (double)d->work[i];
    rmsShort = sqrt(eShort / (double)d->win);
    rmsLong  = sqrt(eLong / (double)d->winLong);

    PL_ATOMIC_ADD_ULL(&d->framesTotal, 1ull);

    if (rmsShort < (double)d->rmsGate && rmsLong < (double)d->rmsGate) {
        PL_ATOMIC_ADD_ULL(&d->framesSkippedSilence, 1ull);
        d->last.confidence = 0.0f;
        d->last.rms        = (float)rmsShort;
        d->last.f0         = 0.0f;
        d->last.f0Fast     = 0.0f;
        d->last.voiced     = 0;
        d->last.midiNote   = -1;
        d->last.cents      = 0.0f;
        /* Glaettungszustand bleibt erhalten (wie im regulaeren unvoiced-Zweig). */
        d->prevVoiced = 0;
        return;
    }

    PL_ATOMIC_ADD_ULL(&d->framesExpensive, 1ull);

    pl_analyse_window(d, ws, d->win, d->tauMin, d->tauMax, &f0S, &cS, &rS);

    shortOK = (cS >= (double)PL_ATOMIC_LOAD_RLX(&d->gate))
           && (rS >= (double)d->rmsGate)
           && isfinite(f0S)
           && (f0S >= PL_F_SHORT_MIN_HZ * 0.9)
           && (f0S <= PL_F_MAX_HZ * 1.1);

    /* Langer Pfad nur, wenn kurz unvoiced ist oder f0 < 100 Hz liefert. */
    if (!(shortOK && f0S >= PL_LOW_SPLIT_HZ)) {
        pl_analyse_window(d, d->work, d->winLong,
                          d->tauMinLong, d->tauMaxLong, &f0L, &cL, &rL);
        haveLong = 1;
    }

    longOK = haveLong
          && (cL >= (double)PL_ATOMIC_LOAD_RLX(&d->gate))
          && (rL >= (double)d->rmsGate)
          && isfinite(f0L)
          && (f0L >= PL_F_MIN_HZ * 0.9)
          && (f0L <= PL_F_MAX_HZ * 1.1);

    /* Auswahl: Prioritaet kurze Latenz (kurzer Pfad), langer Pfad nur fuer
       tiefe/unklare Faelle. Mehrfach-Konsistenz uebernimmt die bestehende
       Oktav-/Glaettungsstufe weiter unten. */
    if (shortOK && f0S >= PL_LOW_SPLIT_HZ) {
        cand = f0S;
        confidence = cS;
        rms = rS;
        voiced = 1;
    } else if (longOK) {
        cand = f0L;
        confidence = cL;
        rms = rL;
        voiced = 1;
    } else if (shortOK) {
        cand = f0S;
        confidence = cS;
        rms = rS;
        voiced = 1;
    } else {
        confidence = cS;
        rms = rS;
        voiced = 0;
    }

    /* WP-62-Rest: Nutzer-Suchbereich. Ein Kandidat ausserhalb [minHz, maxHz]
     * gilt als unvoiced (letzter gueltiger Wert wird gehalten), statt auf die
     * Grenze geklemmt zu werden. Default 25/1200 Hz aendert das bisherige
     * Verhalten nicht. Die physischen Pfadgrenzen oben bleiben unangetastet;
     * diese Pruefung ist die zusaetzliche, einstellbare Huelle. */
    if (voiced) {
        const double lo = (double)PL_ATOMIC_LOAD_RLX(&d->fMinHz);
        const double hi = (double)PL_ATOMIC_LOAD_RLX(&d->fMaxHz);
        if ((lo > 0.0 && cand < lo) || (hi > 0.0 && cand > hi))
            voiced = 0;
    }

    d->last.confidence = (float)confidence;
    d->last.rms = (float)rms;

    if (voiced) {
        double dt = (double)d->hop / d->fsDec;
        double alpha, alphaFast;
        double medianLog;
        /* Fast-Attack: erster stimmhafter Frame nach einer unvoiced-Phase.
         * Median- und Oktav-Historie werden zurueckgesetzt und der Wert ohne
         * Kontinuitaets-/Glaettungsverzoegerung uebernommen. Damit steht die
         * Tonhoehe am Attack sofort und wird nicht durch alte Frames
         * verwaessert. */
        const int rising = !d->prevVoiced;

        if (rising) {
            d->octPending = 0;
            d->medPos = 0;
            d->medCount = 0;
            d->stableValid = 0;
        }

        /* Oktav-Kontinuitaetspruefung: bei einem Sprung von ~1 Oktave wird
           der kontinuitaetsnahe Kandidat verwendet, sofern der Sprung nicht
           3 Frames lang anhaelt (dann ist er echt, z.B. Notenwechsel). */
        if (d->stableValid) {
            double cents = 1200.0 * pl_log2(cand / d->stableF0);
            if (fabs(cents) > 950.0 && fabs(cents) < 1450.0) {
                if (++d->octPending < 3) {
                    if (cents > 0.0) cand *= 0.5;
                    else             cand *= 2.0;
                } else {
                    /* Neuer Oktavbereich 3 Frames bestaetigt: als echten
                       Wechsel akzeptieren und Glaettungszustand umsetzen,
                       damit der naechste Frame nicht erneut als Sprung
                       gewertet wird (keine Oszillation). */
                    double cl = pl_log2(cand);
                    int m;
                    d->octPending = 0;
                    d->smLog = cl;
                    d->fastLog = cl;
                    for (m = 0; m < 5; m++)
                        d->medHist[m] = cl;
                    d->medCount = 5;
                    d->medPos = 0;
                }
            } else {
                d->octPending = 0;
            }
        }

        /* Median-5 auf log2(f0). */
        d->medHist[d->medPos] = pl_log2(cand);
        d->medPos = (d->medPos + 1) % 5;
        if (d->medCount < 5)
            d->medCount++;
        medianLog = pl_median5(d->medHist, d->medCount);

        if (!d->stableValid) {
            d->smLog = medianLog;
            d->fastLog = pl_log2(cand);
            d->stableValid = 1;
        } else {
            double diffOct = medianLog - d->smLog;
            double resp = (double)PL_ATOMIC_LOAD_RLX(&d->resp);
            double tau = (fabs(diffOct) > PL_LARGE_JUMP_OCT) ? PL_TAU_FAST_SEC
                                                             : PL_TAU_SMOOTH_SEC;
            if (!(resp > 0.0) || !isfinite(resp))
                resp = 1.0;
            tau *= resp;   /* WP-62-Rest: >1 traeger, <1 flinker */
            alpha = 1.0 - exp(-dt / tau);
            d->smLog += alpha * diffOct;

            alphaFast = 1.0 - exp(-dt / PL_TAU_BEND_SEC);
            d->fastLog += alphaFast * (pl_log2(cand) - d->fastLog);
        }

        d->stableF0 = pow(2.0, d->smLog);

        d->last.f0 = (float)d->stableF0;
        d->last.f0Fast = (float)pow(2.0, d->fastLog);
        d->last.voiced = 1;

        /* MIDI-Note + Cent-Offset aus der geglaetteten f0. */
        {
            double midiF = 69.0 + 12.0 * pl_log2((double)d->last.f0
                                                 / (double)PL_ATOMIC_LOAD_RLX(&d->a4));
            int note = (int)floor(midiF + 0.5);
            if (note >= 0 && note <= 127) {
                d->last.midiNote = note;
                d->last.cents = (float)(100.0 * (midiF - (double)note));
            } else {
                d->last.midiNote = -1;
                d->last.cents = 0.0f;
            }
        }
    } else {
        d->last.f0 = 0.0f;
        d->last.f0Fast = 0.0f;
        d->last.voiced = 0;
        d->last.midiNote = -1;
        d->last.cents = 0.0f;
        /* Glaettungszustand bleibt erhalten (fuer Kontinuitaet nach Pause). */
    }

    /* Voiced-Zustand fuer die Fast-Attack-Erkennung im naechsten Frame. */
    d->prevVoiced = voiced;
}

/* -------------------------------------------------------------------------- */
/* Verarbeitung                                                               */
/* -------------------------------------------------------------------------- */

int pl_pitch_detect_process(PL_PitchDetector* d,
                            const float* mono,
                            int nSamples,
                            PL_PitchResult* result,
                            int* framePos)
{
    int i;
    int produced = 0;
    int pos = nSamples;

    if (d == NULL || mono == NULL || nSamples <= 0)
        return 0;
    if (d->ring == NULL || d->work == NULL || d->diff == NULL
        || d->cmndf == NULL || d->fftShort == NULL || d->fftLong == NULL
        || d->fftBufA == NULL || d->fftBufB == NULL || d->fftSpecA == NULL
        || d->fftSpecB == NULL || d->prefixSq == NULL)
        return 0;

    for (i = 0; i < nSamples; i++) {
        float x = mono[i];
        float y;

        if (!isfinite(x))
            x = 0.0f;

        y = pl_fir_step(d, x);

        if (++d->decPhase >= d->decim) {
            d->decPhase = 0;

            if (fabsf(y) < 1e-20f)
                y = 0.0f;

            d->ring[(int)(d->decCount % (long long)d->bufLen)] = y;
            d->decCount++;

            if (d->decCount >= (long long)d->bufLen
                && (d->decCount - d->lastAnalysis) >= (long long)d->hop) {
                d->lastAnalysis = d->decCount;
                pl_analyse_frame(d);
                produced = 1;
                pos = i;
            }
        }
    }

    if (produced) {
        if (result != NULL)
            *result = d->last;
        if (framePos != NULL)
            *framePos = pos;
    }
    return produced;
}

const PL_PitchResult* pl_pitch_detect_last(const PL_PitchDetector* d)
{
    if (d == NULL)
        return NULL;
    return &d->last;
}

float pl_pitch_detect_get_hop_seconds(const PL_PitchDetector* d)
{
    if (d == NULL || d->fsDec <= 0.0)
        return 0.00533f;
    return (float)((double)d->hop / d->fsDec);
}

void pl_pitch_detect_get_stats(const PL_PitchDetector* d, PL_PitchDetectStats* out)
{
    if (out == NULL)
        return;
    out->framesTotal          = 0ull;
    out->framesSkippedSilence = 0ull;
    out->framesExpensive      = 0ull;
    if (d == NULL)
        return;
    /* Cast auf nicht-const: die Zaehler sind atomar und werden nur gelesen;
     * die Atomik-Makros verlangen einen nicht-qualifizierten Zeiger. */
    out->framesTotal = PL_ATOMIC_LOAD_ULL(
        (PL_ATOMIC_ULL*)(void*)&d->framesTotal);
    out->framesSkippedSilence = PL_ATOMIC_LOAD_ULL(
        (PL_ATOMIC_ULL*)(void*)&d->framesSkippedSilence);
    out->framesExpensive = PL_ATOMIC_LOAD_ULL(
        (PL_ATOMIC_ULL*)(void*)&d->framesExpensive);
}

void pl_pitch_detect_reset_stats(PL_PitchDetector* d)
{
    if (d == NULL)
        return;
    PL_ATOMIC_STORE_ULL(&d->framesTotal, 0ull);
    PL_ATOMIC_STORE_ULL(&d->framesSkippedSilence, 0ull);
    PL_ATOMIC_STORE_ULL(&d->framesExpensive, 0ull);
}
