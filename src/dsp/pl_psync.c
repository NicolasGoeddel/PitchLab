/*
 * PitchLab - Pitch-synchrone FFT-Engine, Implementierung.
 *
 * Siehe pl_psync.h fuer die Konstruktion. Reines C11, nutzt nur pl_fft.h.
 * Puffer werden ausschliesslich in create()/prepare() angelegt; im Audio-Pfad
 * wird weder allokiert noch geloggt noch gelockt.
 *
 * VERARBEITUNGSMODELL (pro Kanal)
 *   - Ein Ring haelt die letzte Frame-Eingabe. Jeder Hop wird ein Frame
 *     gebildet: Hann-Fenster der LAENGE L (L folgt der Periode, gedeckelt
 *     durch die Obergrenze). Die FFT-Groesse Ncur ist die kleinste
 *     vorallokierte Zweierpotenz >= L (also >= der Fensterlaenge) und wird
 *     pro Block gewaehlt - kein FFT-Create im Audio-Pfad. Dadurch kostet ein
 *     hoher Ton (kleines L, kleiner Hop, viele Frames/s) pro Frame
 *     entsprechend weniger, statt mit voller Obergroessen-FFT.
 *   - Analyse in Nullphasen-Koordinaten: Die Hann-Fensterung der Laenge L
 *     wird zirkulaer um -L/2 mod Ncur verschoben (Fenstermitte auf Index 0).
 *     Die Phasenfortschreibung nutzt den exakten Mittelpunkt-Abstand
 *     aufeinanderfolgender Frames (hop + (L/2 - L_prev/2)).
 *   - Rigid Peak Phase-Locking (Laroche & Dolson): lokale Betragsmaxima,
 *     Zuordnung jedes Bins zum naechsten Peak, starre Abbildung des
 *     Hauptkeulen-Profils auf k' = pk*Faktor + (k - pk). Die Synthese wird
 *     vor dem Overlap-Add um +L/2 zurueckverschoben.
 *   - Overlap-Add mit Hann-Synthesefenster; Normierung ueber die Summe der
 *     Fensterquadrate an jeder Ausgangsposition (kein festes 2/osamp), damit
 *     beliebige Hops sauber rekonstruieren.
 *
 * KLICKFREIER GROESSENWECHSEL (WP: Knacks)
 *   Fruehere Fassung setzte beim Wechsel der FFT-Groesse die Phasenhistorie
 *   auf null zurueck. Dadurch sprang die Synthesephase an der Wechselstelle -
 *   hoerbar als Knacks, sobald die Stimme eine Groessenschwelle durchlief.
 *   Jetzt laufen beim Wechsel ZWEI Pipelines parallel (beide vorallokiert):
 *       Pipe A: alte FFT-Groesse, laeuft mit ihrer (ggf. auf N_alt gekappten)
 *               Fensterlaenge unveraendert weiter - ihre Phase bleibt stetig.
 *   Pipe B: neue FFT-Groesse, wird mit der bewaehrten (Null-)Initialisierung
 *               gestartet, damit ihr eingeschwungenes Spektrum exakt dem
 *               frueheren Verhalten entspricht (keine Klangveraenderung).
 *   Der Ausgang beider Pipelines wird ueber XFADE_MS linear ueberblendet. Da
 *   beide Signale in sich stetig sind, ist auch die Mischung stetig; der
 *   Wechsel wird zu einem kurzen, unhörbaren Crossfade. Eine Phasenangleichung
 *   der neuen Pipeline an die alte bewusst NICHT: die fraktionale Bin-
 *   Zuordnung macht die Betraege von den relativen Bin-Phasen abhaengig, eine
 *   geaenderte Initialphase wuerde das eingeschwungene Spektrum dauerhaft
 *   veraendern (gemessen ~19 dB im Formantband). Stattdessen wird nur die
 *   Amplitude uebergeblendet - stetig, ohne Sprung.
 *
 * HYSTERESE / ABWAERTS-RUECKKERHR
 *   Die Groessenwahl ist asymmetrisch: nach oben wird sofort geschaltet,
 *   sobald das Fenster die aktuelle FFT uebersteigt (technisch zwingend, denn
 *   die FFT muss das Fenster fassen). Nach unten wird eine kleinere FFT erst
 *   gewaehlt, wenn das Fenster diese groessere Stufe fuer mindestens
 *   DOWN_HOLD_MS durchgehend nicht mehr braucht (Abwaerts-Kandidat ohne
 *   Unterbrechung). Ein gehaltener Ton kommt so nach kurzer Zeit auf die
 *   optimale (kleinste passende) FFT; Vibrato um eine Schwelle bleibt oben,
 *   weil die unter-Schwelle-Phase kuerzer als die Wartezeit ist und den
 *   Kandidaten damit jedes Mal zuruecksetzt. Das vermeidet den frueheren
 *   Lastgipfel (z. B. 660 Hz blieb dauerhaft auf 512 statt 256).
 *
 * LATENZ
 *   Die gemeldete Latenz ist an die OBERGRENZE gekoppelt: delay = NfftMax +
 *   maxHop (NfftMax = Zweierpotenz >= capSamples). Die aktuelle, kleinere
 *   Frame-FFT aendert daran nichts - der Ausgleichspuffer verzoegert weiter
 *   nach der Obergrenze. Deshalb bleiben gemeldete Latenz und Impuls-Einsatz
 *   bei jeder Tonhoehe identisch (Default 40 ms -> 2048 + 961 = 3009 Samples).
 */

#include "pl_psync.h"
#include "pl_fft.h"     /* float_complex, pl_fft_* */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef PL_PSYNC_PI
#define PL_PSYNC_PI ( 3.14159265358979323846 )
#endif

#define PL_PSYNC_MAX_CHANNELS ( 2 )

/* Vorallokierter Satz von FFT-Groessen (Zweierpotenzen 64 .. Obergrenze).
 * 16 Stufen decken bis 64 << 15 = 2.097.152 Samples ab. */
#define PL_PSYNC_MAX_LEVELS   ( 16 )
#define PL_PSYNC_MIN_NFFT     ( 64 )

/* Zwei parallele Pipelines fuer den klickfreien Groessenwechsel. */
#define PL_PSYNC_MAX_PIPES    ( 2 )

/* Abwaerts-Rueckkehr: Die kleinere FFT-Groesse wird erst gewaehlt, wenn das
 * Fenster diese Stufe DOWN_HOLD_MS lang durchgehend nicht mehr braucht (der
 * Abwaerts-Kandidat also ohne Unterbrechung besteht). 200 ms ist rund das
 * Doppelte der Halbperiode eines 5-Hz-Vibratos (~100 ms unter der Schwelle)
 * und laesst es deshalb oben stehen, waehrend ein gehaltener Ton nach 200 ms
 * auf die optimale Groesse kommt. Siehe psync_test.c, P12/P13. */
#define PL_PSYNC_DOWN_HOLD_MS ( 200.0 )

/* Dauer der Ausgangs-Ueberblendung in Millisekunden. 15 ms sind lang genug,
 * um die Restdifferenz zweier stetiger Signale zu maskieren, und kurz genug,
 * um kein Eigenleben zu erzeugen. */
#define PL_PSYNC_XFADE_MS     ( 15.0 )

/* Eine FFT-Pipeline eines Kanals: eigener Overlap-Add-Akkumulator, eigene
 * Normierung und eigene Phasenhistorie. Nfft == 0 bedeutet "frisch/leer". */
typedef struct {
    float*  acc;         /* ringSize: Overlap-Add-Akkumulator             */
    float*  norm;        /* ringSize: Summe der Fensterquadrate           */
    float*  lastPhase;   /* NfftMax/2+1                                   */
    double* sumPhase;    /* NfftMax/2+1                                   */
    int     Nfft;        /* FFT-Groesse dieser Pipeline (0 = unbenutzt)   */
    int lastHalfL; /* halbe Fensterlaenge des letzten Frames        */
} PL_PsyncPipe;

/* Ein Kanal-Zustand. Alle Zeitzaehler sind pro Kanal, laufen aber wegen
 * identischer Eingabelaenge synchron. */
typedef struct {
    float*  inRing;      /* ringSize: letzte NfftMax Eingabe              */
    int     cin;         /* Schreibposition im Ring                       */
    long long nIn;       /* Anzahl je eingegebener Samples               */
    int     hopCount;    /* Samples seit dem letzten Frame               */
    long long lastEmitted; /* naechster auszugebender absoluter Index     */
    PL_PsyncPipe pipe[PL_PSYNC_MAX_PIPES];
} PL_PsyncChan;

struct PL_Psync {
    double sr;
    int    nCh;
    int    maxBlock;
    int    windowMs;

    int    capSamples;   /* Fensterobergrenze in Samples                 */
    int    Nfft;         /* ALLOKATIONS-FFT (Zweierpotenz >= capSamples) */
    int    ringSize;     /* Akkumulator-/Ringlaenge (>= Nfft + maxHop)   */
    int    maxHop;       /* groesster moeglicher Hop (= delay-Anteil)    */
    int    delay;        /* feste Ausgabeverzoegerung = Nfft + maxHop    */

    double factorTarget;
    double factorCur;
    double glideMs;
    int    factorFresh;
    double period;       /* aktuelle Periode in Samples (<=0 = unvoiced) */
    double lastPeriod;   /* zuletzt gueltige Periode (fuer unvoiced-Luecken) */

    /* Vorallokierter FFT-Satz: pro Block wird die kleinste Groesse gewaehlt,
     * die das aktuelle Fenster (L) fasst. Kein pl_rfft_create im Audio-Pfad. */
    void*  fftSet[PL_PSYNC_MAX_LEVELS];
    int    fftSetN[PL_PSYNC_MAX_LEVELS];
    int    fftLevels;

    float*         td;    /* Nfft reelle Samples                          */
    float_complex* fd;    /* Nfft/2 + 1 komplexe Bins                     */
    float_complex* syn;   /* Nfft/2 + 1 komplexe Bins                     */
    float*         win;   /* Nfft: Analysier/Synthese-Fenster (0..L-1 belegt) */

    /* Vorallokierte Kratzpuffer fuer Zero-Phase/Peak-Locking (Audio-Thread). */
    float* mag; /* Nfft/2 + 1: Betraege                      */
    float* anaPhase; /* Nfft/2 + 1: Nullphasen                    */
    uint8_t* isPeak; /* Nfft/2 + 1: lokale Betragsmaxima          */
    int* nearPeak; /* Nfft/2 + 1: Index des naechsten Peaks     */
    float* peakShift; /* Nfft/2 + 1: starrer Shift je Peak (Bins)  */

    /* Groessenwahl / Ueberblendung -------------------------------------- */
    int     crossfadeEnabled;  /* 1 = klickfrei (Default), 0 = Alt-Verhalten */
    int     hysteresisEnabled; /* 1 = asymmetrisch (Default), 0 = roh       */
    int     curLevel;          /* Hysterese-Ziel (Index in fftSet)           */
    long long downHoldSince;   /* Sample, seit dem der Abwaerts-Kandidat gilt */
    int     activeLevel;       /* aktuell klingende Groesse                  */
    int     activePipe;        /* 0/1: welche Pipeline klingt                */
    int     xfadeActive;       /* laeuft gerade eine Ueberblendung?          */
    int     xfadeOldPipe;
    int     xfadeNewPipe;
    int     xfadeOldLevel;
    int     xfadeNewLevel;
    long long xfadeStart;      /* absoluter Sampleindex, ab dem geblendet    */
    int     xfadeLen;          /* Laenge der Ueberblendung in Samples        */

    /* zuletzt benutzte Geometrie (Diagnose) */
    int lastL;
    int lastHop;
    int lastNfft;        /* FFT-Groesse des zuletzt verarbeiteten Frames  */

    PL_PsyncChan ch[PL_PSYNC_MAX_CHANNELS];
};

/* Wickelt einen Phasenwert nach [-pi, pi). */
static double psync_wrap_pi(double x)
{
    return x - 2.0 * PL_PSYNC_PI * floor((x + PL_PSYNC_PI) / (2.0 * PL_PSYNC_PI));
}

int pl_psync_cap_samples(int windowMs, double sampleRate)
{
    double v;
    if (sampleRate <= 0.0)
        sampleRate = 48000.0;
    if (windowMs <= 0)
        windowMs = 1;
    v = (double)windowMs * 0.001 * sampleRate;
    if (v < 64.0)
        v = 64.0;
    return (int)(v + 0.5);
}

static int psync_nfft_for_cap(int capSamples)
{
    int n = 64;
    if (capSamples < 64)
        capSamples = 64;
    while (n < capSamples)
        n <<= 1;
    return n;
}

int pl_psync_nominal_latency(int windowMs, double sampleRate)
{
    int cap = pl_psync_cap_samples(windowMs, sampleRate);
    int nfft = psync_nfft_for_cap(cap);
    int maxHop = (cap / 2) + 1;
    return nfft + maxHop;
}

static void psync_free_buffers(PL_Psync* p)
{
    int c, pi;
    if (p == NULL)
        return;
    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        PL_PsyncChan* q = &p->ch[c];
        free(q->inRing);
        q->inRing = NULL;
        for (pi = 0; pi < PL_PSYNC_MAX_PIPES; ++pi) {
            free(q->pipe[pi].acc);
            free(q->pipe[pi].norm);
            free(q->pipe[pi].lastPhase);
            free(q->pipe[pi].sumPhase);
            q->pipe[pi].acc = NULL;
            q->pipe[pi].norm = NULL;
            q->pipe[pi].lastPhase = NULL;
            q->pipe[pi].sumPhase = NULL;
            q->pipe[pi].Nfft = 0;
        }
    }
    free(p->win);
    p->win = NULL;
    free(p->td);
    p->td = NULL;
    free(p->fd);
    p->fd = NULL;
    free(p->syn);
    p->syn = NULL;
    free(p->mag);
    p->mag = NULL;
    free(p->anaPhase);
    p->anaPhase = NULL;
    free(p->isPeak);
    p->isPeak = NULL;
    free(p->nearPeak);
    p->nearPeak = NULL;
    free(p->peakShift);
    p->peakShift = NULL;
    for (c = 0; c < PL_PSYNC_MAX_LEVELS; ++c) {
        if (p->fftSet[c] != NULL)
            pl_rfft_destroy(&p->fftSet[c]);
        p->fftSet[c] = NULL;
        p->fftSetN[c] = 0;
    }
    p->fftLevels = 0;
}

/* Konfiguriert die Geometrie und allokiert alle Puffer (Control-Thread). */
static int psync_configure(PL_Psync* p, double sampleRate, int nChannels,
                           int maxBlock, int windowMs)
{
    int c, pi, half;

    if (p == NULL)
        return 0;
    if (sampleRate <= 0.0)
        sampleRate = 48000.0;
    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_PSYNC_MAX_CHANNELS) nChannels = PL_PSYNC_MAX_CHANNELS;
    if (maxBlock < 1) maxBlock = 1;
    if (windowMs < 1) windowMs = 1;

    psync_free_buffers(p);

    p->sr = sampleRate;
    p->nCh = nChannels;
    p->maxBlock = maxBlock;
    p->windowMs = windowMs;
    p->capSamples = pl_psync_cap_samples(windowMs, sampleRate);
    p->Nfft = psync_nfft_for_cap(p->capSamples);
    p->maxHop = (p->capSamples / 2) + 1;
    p->ringSize = 2 * p->Nfft + 2 * p->maxHop + 8;
    p->delay = p->Nfft + p->maxHop;
    half = p->Nfft / 2;
    p->lastNfft = p->Nfft;

    /* Reellen FFT-Satz vorallokieren: alle Zweierpotenzen 64 .. Nfft. */
    p->fftLevels = 0;
    {
        int n;
        for (n = PL_PSYNC_MIN_NFFT; n <= p->Nfft && p->fftLevels < PL_PSYNC_MAX_LEVELS;
             n <<= 1) {
            if (!pl_rfft_create(&p->fftSet[p->fftLevels], n)) {
                psync_free_buffers(p);
                return 0;
            }
            p->fftSetN[p->fftLevels] = n;
            p->fftLevels++;
        }
        if (p->fftLevels == 0) {
            psync_free_buffers(p);
            return 0;
        }
    }

    p->win = (float*)calloc((size_t)p->Nfft, sizeof(float));
    p->td = (float*)calloc((size_t)p->Nfft, sizeof(float));
    p->fd = (float_complex*)calloc((size_t)(half + 1), sizeof(float_complex));
    p->syn = (float_complex*)calloc((size_t)(half + 1), sizeof(float_complex));
    p->mag = (float*)calloc((size_t)(half + 1), sizeof(float));
    p->anaPhase = (float*)calloc((size_t)(half + 1), sizeof(float));
    p->isPeak = (uint8_t*)calloc((size_t)(half + 1), sizeof(uint8_t));
    p->nearPeak = (int*)calloc((size_t)(half + 1), sizeof(int));
    p->peakShift = (float*)calloc((size_t)(half + 1), sizeof(float));
    if (p->win == NULL || p->td == NULL || p->fd == NULL || p->syn == NULL || p->mag == NULL ||
        p->anaPhase == NULL || p->isPeak == NULL || p->nearPeak == NULL || p->peakShift == NULL) {
        psync_free_buffers(p);
        return 0;
    }

    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        PL_PsyncChan* q = &p->ch[c];
        q->inRing = (float*)calloc((size_t)p->ringSize, sizeof(float));
        if (q->inRing == NULL) {
            psync_free_buffers(p);
            return 0;
        }
        for (pi = 0; pi < PL_PSYNC_MAX_PIPES; ++pi) {
            PL_PsyncPipe* pp = &q->pipe[pi];
            pp->acc       = (float*)calloc((size_t)p->ringSize, sizeof(float));
            pp->norm      = (float*)calloc((size_t)p->ringSize, sizeof(float));
            pp->lastPhase = (float*)calloc((size_t)(half + 1), sizeof(float));
            pp->sumPhase  = (double*)calloc((size_t)(half + 1), sizeof(double));
            pp->Nfft = 0;
            pp->lastHalfL = 0;
            if (pp->acc == NULL || pp->norm == NULL ||
                pp->lastPhase == NULL || pp->sumPhase == NULL) {
                psync_free_buffers(p);
                return 0;
            }
        }
    }

    pl_psync_reset(p);
    return 1;
}

PL_Psync* pl_psync_create(int nChannels, double sampleRate, int maxBlock,
                          int windowMs)
{
    PL_Psync* p = (PL_Psync*)calloc(1, sizeof(*p));
    if (p == NULL)
        return NULL;
    p->factorTarget = 1.0;
    p->factorCur = 1.0;
    p->glideMs = 0.0;
    p->factorFresh = 1;
    p->period = 0.0;
    p->lastPeriod = 0.0;
    p->lastL = 0;
    p->lastHop = 1;
    p->crossfadeEnabled = 1;
    p->hysteresisEnabled = 1;
    p->curLevel = -1;
    p->downHoldSince = -1;
    p->activeLevel = -1;
    p->activePipe = 0;
    p->xfadeActive = 0;
    if (!psync_configure(p, sampleRate, nChannels, maxBlock, windowMs)) {
        free(p);
        return NULL;
    }
    return p;
}

void pl_psync_destroy(PL_Psync** p)
{
    if (p == NULL || *p == NULL)
        return;
    psync_free_buffers(*p);
    free(*p);
    *p = NULL;
}

void pl_psync_prepare(PL_Psync* p, double sampleRate, int nChannels,
                      int maxBlock, int windowMs)
{
    if (p == NULL)
        return;
    (void)psync_configure(p, sampleRate, nChannels, maxBlock, windowMs);
}

/* Leert eine Pipeline vollstaendig (Puffer nullen, Nfft = 0 = frisch). */
static void psync_clear_pipe(PL_Psync* p, PL_PsyncPipe* pp, int nfft)
{
    int bins;
    if (nfft <= 0 || nfft > p->Nfft)
        nfft = p->Nfft;
    bins = nfft / 2 + 1;
    if (pp->acc != NULL)
        memset(pp->acc, 0, (size_t)p->ringSize * sizeof(float));
    if (pp->norm != NULL)
        memset(pp->norm, 0, (size_t)p->ringSize * sizeof(float));
    if (pp->lastPhase != NULL)
        memset(pp->lastPhase, 0, (size_t)bins * sizeof(float));
    if (pp->sumPhase != NULL)
        memset(pp->sumPhase, 0, (size_t)bins * sizeof(double));
    pp->Nfft = 0;
    pp->lastHalfL = 0;
}

void pl_psync_reset(PL_Psync* p)
{
    int c, pi;
    if (p == NULL)
        return;
    for (c = 0; c < PL_PSYNC_MAX_CHANNELS; ++c) {
        PL_PsyncChan* q = &p->ch[c];
        if (q->inRing != NULL)
            memset(q->inRing, 0, (size_t)p->ringSize * sizeof(float));
        for (pi = 0; pi < PL_PSYNC_MAX_PIPES; ++pi)
            psync_clear_pipe(p, &q->pipe[pi], p->Nfft);
        q->cin = 0;
        q->nIn = 0;
        q->hopCount = 0;
        q->lastEmitted = 0;
    }
    p->lastL = 0;
    p->lastHop = 1;
    p->lastNfft = p->Nfft;
    p->activePipe = 0;
    p->xfadeActive = 0;
    p->curLevel = -1;
    p->downHoldSince = -1;
    p->activeLevel = -1;
    p->factorCur = p->factorTarget;
    p->factorFresh = 1;
    p->lastPeriod = 0.0;
}

void pl_psync_set_crossfade_enabled(PL_Psync* p, int enabled)
{
    if (p != NULL)
        p->crossfadeEnabled = (enabled != 0) ? 1 : 0;
}

void pl_psync_set_hysteresis_enabled(PL_Psync* p, int enabled)
{
    if (p != NULL)
        p->hysteresisEnabled = (enabled != 0) ? 1 : 0;
}

int pl_psync_latency(const PL_Psync* p)
{
    return (p != NULL) ? p->delay : 0;
}

int pl_psync_fft_size(const PL_Psync* p)
{
    int li;
    if (p == NULL)
        return 0;
    /* Zuletzt tatsaechlich benutzte Groesse (kann < Allokations-Nfft sein). */
    li = p->activeLevel;
    if (li >= 0 && li < p->fftLevels)
        return p->fftSetN[li];
    return (p->lastNfft > 0) ? p->lastNfft : p->Nfft;
}

int pl_psync_window_samples(const PL_Psync* p)
{
    return (p != NULL) ? p->lastL : 0;
}

int pl_psync_hop_samples(const PL_Psync* p)
{
    return (p != NULL) ? p->lastHop : 0;
}

void pl_psync_set_period(PL_Psync* p, float periodSamples)
{
    if (p == NULL)
        return;
    if (isfinite(periodSamples) && periodSamples > 0.0f) {
        p->period = (double)periodSamples;
        p->lastPeriod = p->period;
    } else {
        p->period = 0.0;
    }
}

void pl_psync_set_factor(PL_Psync* p, float factor)
{
    double f;
    if (p == NULL)
        return;
    f = (double)factor;
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < PL_PSYNC_MIN_FACTOR)
        f = PL_PSYNC_MIN_FACTOR;
    if (f > PL_PSYNC_MAX_FACTOR)
        f = PL_PSYNC_MAX_FACTOR;
    p->factorTarget = f;
    if (p->glideMs <= 0.0)
        p->factorCur = f;
}

void pl_psync_set_glide_ms(PL_Psync* p, float ms)
{
    double m;
    if (p == NULL)
        return;
    m = isfinite((double)ms) ? (double)ms : 0.0;
    if (m < 0.0)
        m = 0.0;
    p->glideMs = m;
    if (m <= 0.0)
        p->factorCur = p->factorTarget;
}

void pl_psync_reset_factor(PL_Psync* p, float factor)
{
    double f;
    if (p == NULL)
        return;
    f = (double)factor;
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < PL_PSYNC_MIN_FACTOR)
        f = PL_PSYNC_MIN_FACTOR;
    if (f > PL_PSYNC_MAX_FACTOR)
        f = PL_PSYNC_MAX_FACTOR;
    p->factorTarget = f;
    p->factorCur = f;
    p->factorFresh = 0;
}

float pl_psync_smoothed_factor(const PL_Psync* p)
{
    return (p != NULL) ? (float)p->factorCur : 1.0f;
}

/* Berechnet Fensterlaenge L und Hop aus der aktuellen Periode, gedeckelt durch
 * die Fensterobergrenze. Unvoiced/unklar -> sichere Referenzperiode. */
static void psync_geometry(const PL_Psync* p, int* outL, int* outHop)
{
    const double fallback = (p->sr > 0.0)
                                ? p->sr / (double)PL_PSYNC_FALLBACK_HZ
                                : 240.0;
    const double P = (p->period > 0.0)
                         ? p->period
                         : ((p->lastPeriod > 0.0) ? p->lastPeriod : fallback);
    int L = (int)((double)PL_PSYNC_PERIODS * P + 0.5);
    int hop = (int)(0.5 * P + 0.5);

    if (L < 16)
        L = 16;
    if (L > p->capSamples)
        L = p->capSamples;
    if (L > p->Nfft)
        L = p->Nfft;

    if (hop < 1)
        hop = 1;
    if (hop > p->maxHop)
        hop = p->maxHop;
    if (hop > L / 4)
        hop = L / 4;
    if (hop < 1)
        hop = 1;

    *outL = L;
    *outHop = hop;
}

/* Waehlt die kleinste vorallokierte FFT-Groesse, die das Fenster L fasst.
 * Die Frequenzaufloesung wird allein durch die Fensterlaenge L bestimmt (die
 * FFT darf nur nicht KLEINER als L sein). Damit sinkt die FFT-Groesse bei
 * hohen Toenen auf das fuer L noetige Mass, ohne Aufloesung zu verlieren. */
static int psync_pick_level(const PL_Psync* p, int L)
{
    int li;
    for (li = 0; li < p->fftLevels; ++li) {
        if (p->fftSetN[li] >= L)
            return li;
    }
    return (p->fftLevels > 0) ? (p->fftLevels - 1) : 0;
}

/* Asymmetrische Groessenwahl mit zeitbasierter Abwaerts-Rueckkehr (Dateikopf):
 *   - nach OBEN sofort, sobald L die aktuelle FFT uebersteigt (technisch
 *     zwingend, die FFT muss das Fenster fassen);
 *   - nach UNTEN auf die optimale (kleinste passende) FFT erst, wenn dieser
 *     Kandidat DOWN_HOLD_MS lang ununterbrochen gueltig war. Ein kurzer
 *     Ausflug zurueck auf die aktuelle Stufe (Vibrato) setzt die Wartezeit
 *     zurueck, sodass die Groesse dort stehen bleibt.
 * nowSample ist der absolute Sampleindex am Blockbeginn (nIn). */
static int psync_choose_level(PL_Psync* p, int L, long long nowSample)
{
    int pick = psync_pick_level(p, L);
    long long hold;

    if (!p->hysteresisEnabled) {
        p->downHoldSince = -1;
        return pick;
    }
    if (p->curLevel < 0) {
        p->downHoldSince = -1;
        return pick;
    }
    if (pick > p->curLevel) {
        p->downHoldSince = -1;
        return pick;                 /* aufwaerts sofort */
    }
    if (pick < p->curLevel) {
        /* 2+ Stufen tiefer (z. B. Oktav-Glide): sofort schalten, Vibrato
         * umspannt nie 2 FFT-Oktaven. */
        if (pick <= p->curLevel - 2) {
            p->downHoldSince = -1;
            return pick;
        }
        /* 1 Stufe tiefer und mindestens 25 % unter kleinerer Nfft (~5 HT
         * jenseits der Schwelle): sofort schalten; nahe der Grenze bleibt
         * die 200-ms-Vibrato-Hysterese aktiv. */
        if (L <= (p->fftSetN[pick] * 3) / 4) {
            p->downHoldSince = -1;
            return pick;
        }
        hold = (long long)(PL_PSYNC_DOWN_HOLD_MS * 0.001 * p->sr + 0.5);
        if (hold < 1)
            hold = 1;
        if (p->downHoldSince < 0)
            p->downHoldSince = nowSample;
        if (nowSample - p->downHoldSince >= hold) {
            p->downHoldSince = -1;
            return pick;             /* Wartezeit abgelaufen: optimale Groesse */
        }
        return p->curLevel;          /* noch warten, oben bleiben */
    }
    p->downHoldSince = -1;           /* pick == curLevel */
    return p->curLevel;
}

/* Startet eine klickfreie Ueberblendung von oldLevel nach newLevel. Die neue
 * Pipeline wird geleert und startet mit der bewaehrten (Null-)Initialisierung,
 * damit ihr Spektrum unveraendert bleibt; die alte laeuft unveraendert weiter. */
static void psync_start_crossfade(PL_Psync* p, int oldLevel, int newLevel,
                                  long long startAbs)
{
    int c, len, newNfft;

    p->xfadeOldPipe = p->activePipe;
    p->xfadeNewPipe = 1 - p->activePipe;
    p->xfadeOldLevel = oldLevel;
    p->xfadeNewLevel = newLevel;
    p->xfadeStart = startAbs;

    len = (int)(PL_PSYNC_XFADE_MS * 0.001 * p->sr + 0.5);
    if (len < 64)
        len = 64;
    if (len > p->ringSize / 2)
        len = p->ringSize / 2;
    p->xfadeLen = len;

    newNfft = (newLevel >= 0 && newLevel < p->fftLevels)
                  ? p->fftSetN[newLevel]
                  : p->Nfft;
    for (c = 0; c < p->nCh; ++c)
        psync_clear_pipe(p, &p->ch[c].pipe[p->xfadeNewPipe], newNfft);

    p->activePipe = p->xfadeNewPipe;
    p->xfadeActive = 1;
}

/* Bildet und verarbeitet einen Frame fuer eine Kanal-Pipeline (Audio-Thread).
 * L <= Ncur, fft passt zu Ncur. fresh (Nfft != Ncur) bedeutet: erste Frame
 * dieser Groesse -> Phasenhistorie wie frueher auf null setzen.
 * Zero-Phase-Analyse (±L/2 mod Ncur) + starre Peak-Phasenverriegelung. */
static void psync_run_frame(PL_Psync* p, PL_PsyncChan* q, PL_PsyncPipe* pp,
                            int L, int hop, int Ncur, void* fft)
{
    const int half = Ncur / 2;
    const int halfL = L / 2;
    const long long frameStart = q->nIn - Ncur; /* absoluter Index des aeltesten Samples */
    const double omegaStep = 2.0 * PL_PSYNC_PI / (double)Ncur;
    const int fresh = (pp->Nfft != Ncur);
    /* Exakter Mittelpunkt-Abstand zweier Frames (auch bei dynamischem L). */
    const int hopCenter = fresh ? hop : (hop + (halfL - pp->lastHalfL));
    const double hopCenterD = (double)hopCenter;
    int i, k, rp, pos;

    /* Defensive Geometrie-Pruefung (begrenzt auch die Puffergroessen fuer
     * die statische Analyse): Ncur ist eine vorallokierte Zweierpotenz
     * 64..2^21 und muss das Fenster L fassen. */
    if (Ncur < 2 || Ncur > p->Nfft || Ncur > (1 << 21) || L < 1 || L > Ncur) return;

    pp->lastHalfL = halfL;

    if (fresh) {
        /* Phasenhistorie beim (Neu-)Start dieser Groesse auf null; der Knacks
         * wird durch die parallele Ueberblendung im Ausgang beseitigt. */
        memset(pp->lastPhase, 0, (size_t)(half + 1) * sizeof(float));
        memset(pp->sumPhase, 0, (size_t)(half + 1) * sizeof(double));
        pp->Nfft = Ncur;
    }

    /* Analysefenster (Hann der Laenge L) zirkulaer um -L/2 verschieben:
     * Fenstermitte (Peak) liegt auf Index 0 -> Nullphasen-Spektrum. */
    {
        const double dth = 2.0 * PL_PSYNC_PI / (double)L;
        const double k2 = 2.0 * cos(dth);
        double c0 = 1.0;
        double c1 = cos(dth);

        rp = (int)(((long long)q->cin - Ncur) % p->ringSize);
        if (rp < 0)
            rp += p->ringSize;

        memset(p->td, 0, (size_t)Ncur * sizeof(float));
        for (i = 0; i < L; ++i) {
            const float w = (float)(0.5 - 0.5 * c0);
            const double c2 = k2 * c1 - c0;
            int zIdx;

            c0 = c1;
            c1 = c2;
            p->win[i] = w;
            zIdx = i - halfL;
            if (zIdx < 0) zIdx += Ncur;
            p->td[zIdx] = q->inRing[rp] * w;
            if (++rp >= p->ringSize)
                rp = 0;
        }
    }

    pl_rfft_forward(fft, p->td, p->fd);

    /* Betraege und Nullphasen extrahieren. */
    for (k = 0; k <= half; ++k) {
        const float re = crealf(p->fd[k]);
        const float im = cimagf(p->fd[k]);
        p->mag[k] = sqrtf(re * re + im * im);
        p->anaPhase[k] = atan2f(im, re);
    }

    /* Lokale Betragsmaxima (k = 1..half-1) suchen. Schwelle relativ zum
     * Maximum (-80 dB): der float-FFT-Rauschboden liegt relativ bei ~1e-6.
     * Eine feste 1e-12-Schwelle wuerde Rauschbins als Peaks erkennen; starke
     * DC-nahe Baender (z. B. B0) wuerden dann dem entferntesten Rauschpeak
     * zugeordnet und in hohe Ausgangsbins abgebildet. */
    {
        float maxMag = 0.0f;
        float thr;
        for (k = 1; k < half; ++k) {
            if (p->mag[k] > maxMag) maxMag = p->mag[k];
        }
        thr = maxMag * 1.0e-4f;
        memset(p->isPeak, 0, (size_t)half + 1u);
        for (k = 1; k < half; ++k) {
            if (p->mag[k] >= p->mag[k - 1] && p->mag[k] >= p->mag[k + 1] && p->mag[k] > thr)
                p->isPeak[k] = 1u;
        }
    }

    /* Jeden Bin dem naechsten Peak zuordnen (zwei lineare Durchlaeufe). */
    {
        int lastP = -1;
        int nextP = -1;
        for (k = 1; k < half; ++k) {
            if (p->isPeak[k]) lastP = k;
            p->nearPeak[k] = lastP;
        }
        for (k = half - 1; k >= 1; --k) {
            if (p->isPeak[k]) nextP = k;
            if (nextP >= 0) {
                const int cur = p->nearPeak[k];
                if (cur < 0 || (nextP - k) < (k - cur)) p->nearPeak[k] = nextP;
            }
        }
    }

    /* 1. Phasenabweichung und echte (fraktionale) Bin-Position je Bin.
     *    peakShift dient hier voruebergehend als trueBin-Speicher. In der
     *    ersten Frame einer Groesse (fresh) ist die Phasenhistorie genullt;
     *    dann keine Frequenzschaetzung, sondern trueBin = k. */
    {
        const double phaseStep = omegaStep * hopCenterD;
        for (k = 1; k < half; ++k) {
            const double omega = omegaStep * (double)k;
            const double dphi = psync_wrap_pi((double)p->anaPhase[k] - (double)pp->lastPhase[k] -
                                              omega * hopCenterD);
            double frac = 0.0;
            if (!fresh && fabs(phaseStep) > 1.0e-12) frac = dphi / phaseStep;
            p->peakShift[k] = (float)((double)k + frac);
        }
    }

    /* 2. Starre Peak-Phasenverriegelung (Laroche & Dolson): Je Peak-Region
     *    eine gemeinsame Phasen-Referenz (Offset = sumPhase - anaPhase) und
     *    eine gemeinsame, mag²-gewichtete Zielfrequenz. Der Offset wird um
     *    (Faktor - 1) * echte Phasenweite fortgeschrieben; die Hauptkeule
     *    wird starr auf Faktor * trueBin verschoben. So bleibt die Region
     *    phasenkohaerent, auch wenn der lokale Maximalbin zwischen zwei
     *    Frames wechselt (Halbperioden-Hops). Bei Faktor 1 ist der Offset 0
     *    (bit-exakte Rekonstruktion bleibt erhalten). */
    {
        const double phaseStep = omegaStep * hopCenterD;
        for (k = 1; k < half; ++k) {
            int lo, hi, kk;
            double wsum = 0.0, wtrue = 0.0, avgTrue, offPrev, offNew;

            if (!p->isPeak[k]) continue;
            lo = k;
            while (lo > 1 && p->nearPeak[lo - 1] == k)
                --lo;
            hi = k;
            while (hi < half - 1 && p->nearPeak[hi + 1] == k)
                ++hi;
            for (kk = lo; kk <= hi; ++kk) {
                const double w = (double)p->mag[kk] * (double)p->mag[kk];
                wsum += w;
                wtrue += w * (double)p->peakShift[kk];
            }
            avgTrue = (wsum > 0.0) ? (wtrue / wsum) : (double)k;
            offPrev = psync_wrap_pi(pp->sumPhase[k] - (double)pp->lastPhase[k]);
            offNew = psync_wrap_pi(offPrev + (p->factorCur - 1.0) * phaseStep * avgTrue);
            for (kk = lo; kk <= hi; ++kk) {
                pp->sumPhase[kk] = psync_wrap_pi((double)p->anaPhase[kk] + offNew);
            }
            p->peakShift[k] = (float)((p->factorCur - 1.0) * avgTrue);
        }
    }

    /* 3. Bins ohne Peak-Region: klassische Phasenfortschreibung (nur wenn
     *    ueberhaupt kein Peak gefunden wurde, nearPeak == -1). In der ersten
     *    Frame (fresh) ist die Phasenhistorie genullt; dann startet die
     *    Referenz direkt auf der Analysephase (kein Offset). */
    {
        const double phaseStep = omegaStep * hopCenterD;
        for (k = 1; k < half; ++k) {
            if (p->nearPeak[k] >= 1 && p->nearPeak[k] < half) continue;
            if (fresh)
                pp->sumPhase[k] = psync_wrap_pi((double)p->anaPhase[k]);
            else
                pp->sumPhase[k] = psync_wrap_pi(pp->sumPhase[k] +
                                                p->factorCur * phaseStep * (double)p->peakShift[k]);
        }
    }

    /* 4. Analyse-Phasenhistorie fortschreiben (erst nach offPrev). */
    pp->lastPhase[0] = p->anaPhase[0];
    pp->lastPhase[half] = p->anaPhase[half];
    for (k = 1; k < half; ++k)
        pp->lastPhase[k] = p->anaPhase[k];

    /* Synthese: starre Peak-Phasenverriegelung (Laroche & Dolson). */
    memset(p->syn, 0, ((size_t)half + 1u) * sizeof(float_complex));
    for (k = 1; k < half; ++k) {
        const float mag = p->mag[k];
        int pk;
        double synPhase, ppos;
        int i0, i1;
        float fr, cs, sn, mag0;

        if (mag <= 1.0e-12f) continue;
        pk = p->nearPeak[k];
        if (pk >= 1 && pk < half)
            ppos = (double)k + (double)p->peakShift[pk];
        else
            ppos = (double)k * p->factorCur;
        i0 = (int)floor(ppos);
        if (i0 < 1 || i0 >= half) continue;
        fr = (float)(ppos - (double)i0);
        i1 = (i0 < half - 1) ? (i0 + 1) : i0;

        synPhase = pp->sumPhase[k];
        cs = cosf((float)synPhase);
        sn = sinf((float)synPhase);
        mag0 = mag * (1.0f - fr);
        p->syn[i0] += cmplxf(mag0 * cs, mag0 * sn);
        if (i1 != i0 && fr > 0.0f) {
            const float mag1 = mag * fr;
            p->syn[i1] += cmplxf(mag1 * cs, mag1 * sn);
        }
    }
    p->syn[0]    = cmplxf(crealf(p->syn[0]), 0.0f);
    p->syn[half] = cmplxf(crealf(p->syn[half]), 0.0f);

    pl_rfft_backward(fft, p->syn, p->td);

    /* Inverse Zero-Phase-Verschiebung (+L/2) im OLA: td[(i - L/2) mod Ncur]
     * gehoert zu Fensterposition i (absoluter Index frameStart + i).
     * Negative Indizes (vor t=0) werden uebersprungen, damit sie nicht nach
     * einem Ring-Umlauf bei oi ~ 4000..6000 mit dem Nutzsignal kollidieren. */
    {
        const int iStart = (frameStart < 0) ? (int)(-frameStart) : 0;
        if (iStart < L) {
            pos = (int)((frameStart + iStart) % p->ringSize);
            if (pos < 0)
                pos += p->ringSize;
            for (i = iStart; i < L; ++i) {
                const float w = p->win[i];
                int zIdx = i - halfL;
                if (zIdx < 0) zIdx += Ncur;
                pp->acc[pos] += p->td[zIdx] * w;
                pp->norm[pos] += w * w;
                if (++pos >= p->ringSize)
                    pos = 0;
            }
        }
    }
}

/* Normierter Ausgang einer Pipeline an einer Ringposition. */
static double psync_pipe_out(const PL_PsyncPipe* pp, int pos, int useFloor)
{
    const float nv = pp->norm[pos];
    if (nv <= 1.0e-8f)
        return 0.0;
    /* Bei voll ueberlappenden Hann^2-Fenstern (hop <= L/4) ist nv >= 1.0
     * (typisch 1.5). An unvollstaendigen Fensterrand-Positionen (z. B.
     * erster Frame einer frischen Crossfade-Pipeline) begrenzt der Floor
     * 0.25 den Teiler, damit 1/w^2 niemals zu Clipping-Spitzen eskaliert.
     * Bei crossfadeEnabled==0 (Alt-Verhalten fuer P12-A/B-Nachweis) bleibt
     * die unbegrenzte Division aktiv. */
    if (!useFloor)
        return (double)pp->acc[pos] / (double)nv;
    return (double)pp->acc[pos] / (double)((nv < 0.25f) ? 0.25f : nv);
}

static void psync_process_chunk(PL_Psync* p,
                                const float* const* in, float* const* out,
                                int nChannels, int nSamples)
{
    int L, hop, ch, s, pi;
    int Ncur;
    void* fft;
    int oldN;
    void* oldFft;
    int xfadeFinished = 0;

    if (p->factorFresh || p->glideMs <= 0.0) {
        p->factorCur = p->factorTarget;
        p->factorFresh = 0;
    } else if (p->sr > 0.0) {
        const double coef = 1.0 - exp(-(double)nSamples
            / (p->glideMs * 0.001 * p->sr));
        const double logCur = log2(p->factorCur);
        const double logTgt = log2(p->factorTarget);
        p->factorCur = exp2(logCur + (logTgt - logCur) * coef);
    }

    psync_geometry(p, &L, &hop);
    p->lastL = L;
    p->lastHop = hop;

    /* Groesse mit Hysterese (zeitbasierte Abwaerts-Rueckkehr) waehlen und ggf.
     * Ueberblendung anstossen. nowSample = Blockbeginn (nIn vor diesem Block). */
    p->curLevel = psync_choose_level(p, L, p->ch[0].nIn);
    if (!p->xfadeActive) {
        if (p->activeLevel < 0) {
            p->activeLevel = p->curLevel;   /* Start: keine Ueberblendung */
        } else if (p->curLevel != p->activeLevel) {
            /* Fix 1b (WP-72, korrigiert): Der Groessenwechsel wird IMMER
             * ueberblendet. Die fruehere Abkuerzung "beim Kaltstart sofort
             * umschalten" war falsch: die alte Pipeline ist am Ausgang zwar
             * noch stumm, ihr Akkumulator haelt aber bereits den Toneinsatz
             * vor, der erst nach der Latenz gelesen wird. Wird sie geleert,
             * verwirft man genau diesen Einsatz; der Ausgang bleibt dann um
             * (Erkennungszeit - neue Fensterlaenge) laenger stumm (gemessen
             * +18 ms bei 390 Hz, +23 ms bei 1000 Hz). Mit Ueberblendung liegt
             * der Einsatz wieder exakt auf der gemeldeten Latenz. Die alte
             * Pipeline laeuft nur bis zum Blendenende weiter (siehe unten),
             * der Kaltstart kostet also hoechstens ein bis zwei Frames. */
            if (p->crossfadeEnabled) {
                psync_start_crossfade(p, p->activeLevel, p->curLevel,
                                      p->ch[0].nIn);
            }
            p->activeLevel = p->curLevel;
        }
    }

    /* Aktive FFT-Groesse/Handle. */
    Ncur = p->fftSetN[p->activeLevel];
    fft  = p->fftSet[p->activeLevel];
    p->lastNfft = Ncur;

    /* Alte FFT-Groesse/Handle fuer die Ueberblendung (nur wenn aktiv). */
    oldN = 0;
    oldFft = NULL;
    int runHop = hop;
    if (p->xfadeActive) {
        oldN = p->fftSetN[p->xfadeOldLevel];
        oldFft = p->fftSet[p->xfadeOldLevel];
        if (oldN > 0) {
            int oldMaxHop = oldN / 4;
            if (oldMaxHop < 1)
                oldMaxHop = 1;
            if (runHop > oldMaxHop)
                runHop = oldMaxHop;
        }
    }

    for (ch = 0; ch < nChannels; ++ch) {
        PL_PsyncChan* q = &p->ch[ch];
        const float* src = in[ch];
        float* dst = out[ch];

        for (s = 0; s < nSamples; ++s) {
            long long oi;
            int pos;
            float val;

            q->inRing[q->cin] = (src != NULL) ? src[s] : 0.0f;
            q->cin++;
            if (q->cin >= p->ringSize)
                q->cin = 0;
            q->nIn++;
            q->hopCount++;

            if (q->hopCount >= runHop) {
                int actualHop = q->hopCount;
                if (actualHop < 1)
                    actualHop = 1;
                /* Fix 1 (WP-72): Die alte Pipeline nur so lange weiterrechnen,
                 * wie ihr Ausgang fuer die Blende noch gebraucht wird. Ein Frame
                 * deckt [frameStart .. nIn-1] = [nIn-oldN .. nIn-1]; die Blende
                 * endet bei xfadeStart+xfadeLen. Solange frameStart noch vor dem
                 * Blendenende liegt, kann der Frame einen Blendenplatz fuellen.
                 * Sobald frameStart das Blendenende erreicht oder ueberschreitet,
                 * traegt die alte Pipeline nur noch zu Positionen hinter der
                 * Blende bei - dort ist ihr Gewicht ohnehin 0. Dann ihre Frames
                 * einstellen. Frueher lief sie bis die LESEposition (oi) das
                 * Blendenende passierte - also delay-Samples (3009) laenger als
                 * noetig. Das verkuerzt die Doppelrechnung von (delay+xfadeLen)
                 * auf (Nfft_old+xfadeLen). Die bereits gefuellten Ausgangs-
                 * positionen bleiben unberuehrt, die Blende und damit der
                 * klickfreie Uebergang aendern sich NICHT (bit-identisch). */
                if (p->xfadeActive
                    && q->nIn - (long long)oldN
                           < p->xfadeStart + (long long)p->xfadeLen) {
                    int Lold = (L > oldN) ? oldN : L;
                    psync_run_frame(p, q, &q->pipe[p->xfadeOldPipe],
                                    Lold, actualHop, oldN, oldFft);
                }
                psync_run_frame(p, q, &q->pipe[p->activePipe],
                                L, actualHop, Ncur, fft);
                q->hopCount = 0;
            }

            /* Feste, tonhoehenunabhaengige Ausgabeverzoegerung. */
            oi = q->nIn - 1 - p->delay;
            if (oi >= 0) {
                double gn, go, vn, vo;
                pos = (int)(oi % p->ringSize);
                if (pos < 0)
                    pos += p->ringSize;

                if (p->xfadeActive) {
                    const long long xEnd = p->xfadeStart + (long long)p->xfadeLen;
                    if (oi < p->xfadeStart) {
                        go = 1.0; gn = 0.0;
                    } else if (oi >= xEnd) {
                        go = 0.0; gn = 1.0;
                    } else {
                        gn = (double)(oi - p->xfadeStart) / (double)p->xfadeLen;
                        go = 1.0 - gn;
                    }
                } else {
                    go = 0.0; gn = 1.0;
                }

                vn = psync_pipe_out(&q->pipe[p->activePipe], pos,
                                    p->crossfadeEnabled);
                vo = p->xfadeActive
                         ? psync_pipe_out(&q->pipe[p->xfadeOldPipe], pos,
                                          p->crossfadeEnabled)
                         : 0.0;
                val = (float)(gn * vn + go * vo);
                if (!isfinite(val))
                    val = 0.0f;
                if (fabsf(val) < 1.0e-30f)
                    val = 0.0f;
                dst[s] = val;

                /* Final gelesen: Position in beiden Pipelines leeren. */
                for (pi = 0; pi < PL_PSYNC_MAX_PIPES; ++pi) {
                    q->pipe[pi].acc[pos] = 0.0f;
                    q->pipe[pi].norm[pos] = 0.0f;
                }
                q->lastEmitted = oi + 1;

                /* Ueberblendung abgeschlossen: alte Pipeline abschalten.
                 * Erst NACH der Kanalschleife umschalten, damit ein
                 * Stereo-Kanal nicht mitten im Frame den Fade verliert. */
                if (p->xfadeActive &&
                    oi >= p->xfadeStart + (long long)p->xfadeLen)
                    xfadeFinished = 1;
            } else {
                dst[s] = 0.0f;
            }
        }
    }
    if (xfadeFinished)
        p->xfadeActive = 0;
}

void pl_psync_process(PL_Psync* p,
                      const float* const* in, float* const* out,
                      int nChannels, int nSamples)
{
    if (p == NULL || in == NULL || out == NULL || nSamples <= 0)
        return;
    if (nChannels < 1) nChannels = 1;
    if (nChannels > p->nCh) nChannels = p->nCh;

    /* Kleine Bloecke laufen direkt (kein Overhead). Groessere Bloecke werden
     * in maxBlock-Stuecke zerlegt, statt den Rest still zu verwerfen. */
    if (nSamples <= p->maxBlock) {
        psync_process_chunk(p, in, out, nChannels, nSamples);
        return;
    }
    {
        int off = 0;
        while (off < nSamples) {
            const float* inCh[PL_PSYNC_MAX_CHANNELS];
            float* outCh[PL_PSYNC_MAX_CHANNELS];
            int chunk = nSamples - off;
            int ch;
            if (chunk > p->maxBlock)
                chunk = p->maxBlock;
            for (ch = 0; ch < nChannels; ++ch) {
                inCh[ch]  = (in[ch] != NULL) ? (in[ch] + off) : NULL;
                outCh[ch] = (out[ch] != NULL) ? (out[ch] + off) : NULL;
            }
            psync_process_chunk(p, (const float* const*)inCh,
                                (float* const*)outCh, nChannels, chunk);
            off += chunk;
        }
    }
}
