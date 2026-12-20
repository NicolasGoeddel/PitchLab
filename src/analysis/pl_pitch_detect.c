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

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Klasse-2-Atomik (WP-32a): Konfigurationsfelder, die vom Control-Thread
 * gesetzt und im Audio-Thread gelesen werden. Relaxed genuegt (nur ein
 * einzelner skalarer Wert je Zugriff; kein Ordnungsbedarf gegenueber anderen
 * Feldern). Fallback ohne <stdatomic.h> bleibt verhaltensneutral. */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_PD_HAS_ATOMICS         1
# define PL_ATOMIC_FLOAT           _Atomic float
# define PL_ATOMIC_LOAD_RLX(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
/* WP-95: ganzzahlige Atomik fuer das Detektionsprofil (Control -> Audio). */
# define PL_ATOMIC_INT             _Atomic int
# define PL_ATOMIC_LOAD_INT(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_INT(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_ULL             _Atomic unsigned long long
# define PL_ATOMIC_LOAD_ULL(p)     atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_ADD_ULL(p, v)   atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_STORE_ULL(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
/* C7: gepackte f0-Bereichsgrenzen (min | max << 32) in einem Atomic. */
# define PL_ATOMIC_U64             _Atomic uint64_t
#else
# define PL_PD_HAS_ATOMICS         0
# define PL_ATOMIC_FLOAT           float
# define PL_ATOMIC_LOAD_RLX(p)     (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
# define PL_ATOMIC_INT             int
# define PL_ATOMIC_LOAD_INT(p)     (*(p))
# define PL_ATOMIC_STORE_INT(p, v) (*(p) = (v))
# define PL_ATOMIC_ULL             unsigned long long
# define PL_ATOMIC_LOAD_ULL(p)     (*(p))
# define PL_ATOMIC_ADD_ULL(p, v)   (*(p) += (v))
# define PL_ATOMIC_STORE_ULL(p, v) (*(p) = (v))
# define PL_ATOMIC_U64             uint64_t
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PL_FIR_MAX_TAPS        ( 256 )  /* C3: skaliert mit der Dezimation */
#define PL_HIGH_FIR_MAX_TAPS   ( 64 )   /* C3: Hochton-Anti-Aliasing-FIR */
#define PL_ANALYSIS_WIN        ( 512 )  /* kurzer Pfad N'=512 (42,7 ms @12 kHz) */
#define PL_ANALYSIS_WIN_LONG   ( 1024 ) /* langer Pfad N'=1024 (85,3 ms @12 kHz) */
#define PL_ANALYSIS_WIN_ULTRA  ( 192 )  /* adaptiver Ultrakurz-Pfad (16,0 ms @12 kHz) */
#define PL_ANALYSIS_HOP        ( 64 )   /* 5,3 ms @12 kHz             */
#define PL_F_MIN_HZ            ( 25.0 ) /* untere Grenze (langer Pfad) */
#define PL_F_SHORT_MIN_HZ      ( 55.0 ) /* untere Grenze kurzer Pfad  */
#define PL_F_ULTRA_MIN_HZ      ( 120.0 )/* untere Grenze Ultrakurz    */
#define PL_F_MAX_HZ            ( 1200.0 )
#define PL_ANALYSIS_WIN_HIGH   ( 512 )   /* 10,67 ms @ 48 kHz (Hochton-Pfad) */
#define PL_F_HIGH_MIN_HZ       ( 450.0 ) /* untere Grenze Hochton-Pfad */
#define PL_F_HIGH_ABS_MAX_HZ   ( 4400.0 )/* 4000 * 1,1 Rand                  */
#define PL_LOW_SPLIT_HZ        ( 100.0 )/* unterhalb -> langer Pfad    */
#define PL_TAU_SMOOTH_SEC      ( 0.025 ) /* 1-Pol Glaettung (Noten/Pitch) */
#define PL_TAU_FAST_SEC        ( 0.008 ) /* adaptiv bei grossen Spruengen */
#define PL_TAU_BEND_SEC        ( 0.015 ) /* Bend-Pfad (Vibrato erhalten)   */
#define PL_LARGE_JUMP_OCT      ( 0.1 )   /* ab hier schnelle Glaettung     */
/* WP-93b: Verhaeltnis H1/Hm, unter dem ein tieferer Kandidat als
 * Fry-Subharmonik (schwacher Grundton) gilt. Gemessen: echte tiefe
 * Bass-/Vokaltoene >= 0.41 (E-Bass) bzw. >= 2.16 (Vokale), VFOO-Fry < 0.42. */
#define PL_FRY_MAG_RATIO       ( 0.42 )

/* WP-97: Nominaler Sync-Zielwert aus der Detektor-Fenstergeometrie.
 * Phase-0-Messungen (siehe docs/PLAN_WP97_SWITCHABLE_PITCH_DETECTORS.md)
 * ergeben je nach Verfahren verschiedene Optima (hoch / Bass bzw. tief /
 * Gesang): Legacy-YIN 35/54/52 ms, YIN Fast 28/40/44 ms, MPM 24/44/36 ms.
 * Nur Verfahren, Profil und Pitch Min gehen ein - alle nicht automatisierbar. */
float pl_pitch_detect_nominal_sync_ms(int detector, int profile, float minHz)
{
    if (!isfinite(minHz) || minHz <= 0.0f)
        minHz = (float)PL_F_MIN_HZ;
    if (detector == PL_DETECT_ALGO_YIN_FAST) {
        if (minHz >= 250.0f)
            return 28.0f;
        if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
            return 40.0f;
        return 44.0f;
    }
    if (detector == PL_DETECT_ALGO_MPM) {
        if (minHz >= 250.0f)
            return 24.0f;
        if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
            return 44.0f;
        return 36.0f;
    }
    /* Default: PL_DETECT_ALGO_YIN (Legacy, exakte WP-96b-Werte). */
    if (minHz >= 250.0f)
        return 35.0f;
    if (profile == PL_DETECT_PROFILE_BASS || minHz < (float)PL_F_SHORT_MIN_HZ)
        return 54.0f;
    return 52.0f;
}

struct PL_PitchDetector {
    /* Konfiguration */
    double fs;
    int    decim;          /* Dezimationsfaktor D */
    double fsDec;          /* fs / D */
    PL_ATOMIC_FLOAT a4;
    PL_ATOMIC_FLOAT gate;           /* Konfidenz-Gate */
    PL_ATOMIC_FLOAT threshold;      /* CMNDF-Schwelle */
    /* WP-62-Rest: gueltiger f0-Bereich (C7: atomar gepackt) und Zeitverhalten. */
    PL_ATOMIC_U64   fRangePacked;   /* bits(minHz) | bits(maxHz) << 32 */
    PL_ATOMIC_FLOAT resp;
    PL_ATOMIC_FLOAT rmsGate;        /* WP-95: atomar (Control -> Audio) */
    PL_ATOMIC_INT   profile;        /* WP-95: Vocal/Bass, atomar */
    PL_ATOMIC_INT   detector;       /* WP-97: YIN/YIN Fast/MPM, atomar */

    /* Geometrie */
    int    win;            /* kurzes Analysefenster */
    int    winLong;        /* langes Analysefenster */
    int    winUltra;       /* ultrakurzes Analysefenster (Melisma-Fallback) */
    int    hop;
    int    tauMin;         /* kurzer Pfad */
    int    tauMax;
    int    tauMinLong;     /* langer Pfad */
    int    tauMaxLong;
    int    tauMaxUltra;    /* ultrakurzer Pfad */
    int    bufLen;         /* Ring-/Arbeitspuffer (langer Pfad) */

    /* Anti-Alias-FIR (C3: Laenge mit der Dezimation skaliert) */
    float  firCoef[PL_FIR_MAX_TAPS];
    float  firHist[PL_FIR_MAX_TAPS];
    int    firTaps;
    int    firPos;
    int    decPhase;

    /* Analyse-Vorfilter (ausschliesslich Analysepfad, Hauptaudio unberuehrt):
     * 18 Hz 2.-Ord. Butterworth-HPF gegen Sub-20-Hz-Pickup-Rumpeln/DC und
     * Pitch-Max-gekoppelter 4.-Ord. Butterworth-LPF gegen Bund-/Pick-Klicks. */
    double hpfB0, hpfB1, hpfB2, hpfA1, hpfA2;
    double hpfZ1, hpfZ2;
    double lpfB0[2], lpfB1[2], lpfB2[2], lpfA1[2], lpfA2[2];
    double lpfZ1[2], lpfZ2[2];
    float  lpfLastMaxHz;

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
    void*          fftUltra;
    int            nfftShort;
    int            nfftLong;
    int            nfftUltra;
    float*         fftBufA;
    float*         fftBufB;
    float_complex* fftSpecA;
    float_complex* fftSpecB;
    double*        prefixSq;

    /* WP-86: Hochton-/Pfeif-Pfad (~44,1..48 kHz). Getrennt vom 12-kHz-Pfad
     * gefuettert und nur ausgewertet, wenn fMaxHz > PL_F_MAX_HZ. Bei
     * fMaxHz <= 1200 Hz laufen weder Analyse noch Auswahl, damit alle
     * bestehenden Pfade bit-identisch bleiben. */
    int    decimHigh;
    double fsHigh;
    double highDecAcc;
    int    highDecPhase;
    int    winHigh;
    int    tauMinHigh;
    int    tauMaxHigh;
    int    highBufLen;
    int    nfftHigh;
    double hpfHighB0, hpfHighB1, hpfHighB2, hpfHighA1, hpfHighA2;
    double hpfHighZ1, hpfHighZ2;
    float* highRing;
    float* highWork;
    long long highCount;
    /* C3: Anti-Aliasing-FIR fuer die Hochton-Dezimation (decimHigh > 1). */
    float  highFirCoef[PL_HIGH_FIR_MAX_TAPS];
    float  highFirHist[PL_HIGH_FIR_MAX_TAPS];
    int    highFirTaps;
    int    highFirPos;
    void*  fftHigh;
    double* highDiff;
    double* highCmndf;
    double* highPowSpec;

    /* Glaettung */
    double smLog;          /* 1-Pol Zustand (Noten-/Pitch-Pfad) */
    double fastLog;        /* 1-Pol Zustand (Bend-Pfad) */
    double stableF0;       /* letzter geglaetteter Wert (Oktavschutz) */
    int    stableValid;
    double rmsSlow;        /* 60-ms-RMS-Huellkurve fuer Legato-Pluck-Onset */

    double medHist[5];
    int    medPos;
    int    medCount;

    int    octPending;
    int    highPending;    /* WP-86: 2-Frame-Bestaetigung nach tiefem Gesang */
    int    prevVoiced;     /* Voiced-Zustand des VORHERIGEN Analyse-Frames */
    int    unvoicedRun;    /* WP-93: Anzahl zusammenhaengender unvoiced-Frames */

    /* WP-115: lightweight full-rate sibilant/fricative guard (4 flops/sample). */
    float  sibHpB0, sibHpA1, sibHpX1, sibHpY1;
    float  sibLpA, sibLpY1, sibPrevX;
    double sibSumFull, sibSumHf, sibSumLf;
    int    sibCross, sibCount;
    float  sibHfRatio, sibLfRatio, sibZcr;
    int    sibValid;

    /* Diagnose-Zaehler des Analysepfads (allokationsfrei, atomar). */
    PL_ATOMIC_ULL framesTotal;
    PL_ATOMIC_ULL framesSkippedSilence;
    PL_ATOMIC_ULL framesExpensive;

    PL_PitchResult last;
};

/* -------------------------------------------------------------------------- */
/* C7: atomar gepackte f0-Bereichsgrenzen                                     */
/* -------------------------------------------------------------------------- */

static uint64_t pl_pd_pack_range(float lo, float hi)
{
    uint32_t loBits, hiBits;
    memcpy(&loBits, &lo, sizeof(loBits));
    memcpy(&hiBits, &hi, sizeof(hiBits));
    return (uint64_t)loBits | ((uint64_t)hiBits << 32);
}

static void pl_pd_unpack_range(uint64_t packed, float* loOut, float* hiOut)
{
    uint32_t loBits = (uint32_t)(packed & 0xffffffffu);
    uint32_t hiBits = (uint32_t)(packed >> 32);
    float lo, hi;
    memcpy(&lo, &loBits, sizeof(lo));
    memcpy(&hi, &hiBits, sizeof(hi));
    if (loOut != NULL) *loOut = lo;
    if (hiOut != NULL) *hiOut = hi;
}

static uint64_t pl_pd_load_u64(const PL_ATOMIC_U64* p)
{
#if PL_PD_HAS_ATOMICS
    return atomic_load_explicit(p, memory_order_acquire);
#else
    return *p;
#endif
}

static void pl_pd_store_u64(PL_ATOMIC_U64* p, uint64_t v)
{
#if PL_PD_HAS_ATOMICS
    atomic_store_explicit(p, v, memory_order_release);
#else
    *p = v;
#endif
}

static int pl_pd_cas_u64(PL_ATOMIC_U64* p, uint64_t* expected, uint64_t desired)
{
#if PL_PD_HAS_ATOMICS
    return atomic_compare_exchange_strong_explicit(p, expected, desired,
                                                   memory_order_acq_rel,
                                                   memory_order_acquire) ? 1 : 0;
#else
    if (*p == *expected) {
        *p = desired;
        return 1;
    }
    *expected = *p;
    return 0;
#endif
}

/* Liest min/max mit einer einzigen atomaren Ladung; verteidigt min < max. */
static void pl_pd_load_range(const PL_PitchDetector* d, float* loOut, float* hiOut)
{
    uint64_t packed;
    float lo, hi;
    if (d == NULL) {
        if (loOut != NULL) *loOut = 25.0f;
        if (hiOut != NULL) *hiOut = 1200.0f;
        return;
    }
    packed = pl_pd_load_u64(&d->fRangePacked);
    pl_pd_unpack_range(packed, &lo, &hi);
    if (hi <= lo)
        hi = lo + 1.0f;
    if (loOut != NULL) *loOut = lo;
    if (hiOut != NULL) *hiOut = hi;
}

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
    const int n = d->firTaps;
    const double m = (double)(n - 1) * 0.5;
    const double fc = cutoffHz / d->fs;   /* normiert auf 0..0.5 */
    double sum = 0.0;
    int k;

    if (n < 2)
        return;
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

/* C3: Anti-Aliasing-FIR fuer die Hochton-Dezimation (Cutoff 0.42 * fsHigh). */
static void pl_design_high_fir(PL_PitchDetector* d)
{
    const int n = d->highFirTaps;
    const double m = (double)(n - 1) * 0.5;
    const double cutoffHz = 0.42 * d->fsHigh;
    const double fc = cutoffHz / d->fs;
    double sum = 0.0;
    int k;

    if (n < 2 || !(d->fs > 0.0))
        return;
    for (k = 0; k < n; k++) {
        double x = (double)k - m;
        double sinc = (fabs(x) < 1e-9) ? (2.0 * fc)
                                       : (sin(2.0 * M_PI * fc * x) / (M_PI * x));
        double wn = 0.42
                  - 0.5  * cos(2.0 * M_PI * (double)k / (double)(n - 1))
                  + 0.08 * cos(4.0 * M_PI * (double)k / (double)(n - 1));
        d->highFirCoef[k] = (float)(sinc * wn);
        sum += (double)d->highFirCoef[k];
    }
    if (fabs(sum) > 1e-12) {
        for (k = 0; k < n; k++)
            d->highFirCoef[k] = (float)((double)d->highFirCoef[k] / sum);
    }
}

/* 4.-Ordnung Butterworth-Tiefpass fuer die Analyse (2 kaskadierte Biquads,
 * Direct Form II Transposed), gekoppelt an Pitch Max
 * (fc = 2.2 * maxHz, geklemmt auf [100 Hz, 0.42*fsDec]). */
static void pl_update_analysis_lpf(PL_PitchDetector* d, float maxHz)
{
    static const double qStages[2] = { 0.541196100146197, 1.3065629648763766 };
    double fc, w0, cs, sn;
    int s;

    if (d == NULL || !(d->fsDec > 0.0))
        return;
    if (!isfinite(maxHz) || maxHz <= 0.0f)
        maxHz = (float)PL_F_MAX_HZ;
    fc = 2.2 * (double)maxHz;
    if (fc < 100.0)
        fc = 100.0;
    if (fc > 0.42 * d->fsDec)
        fc = 0.42 * d->fsDec;

    w0 = 2.0 * M_PI * fc / d->fsDec;
    cs = cos(w0);
    sn = sin(w0);

    for (s = 0; s < 2; s++) {
        double alpha = sn / (2.0 * qStages[s]);
        double a0 = 1.0 + alpha;
        d->lpfB0[s] = ((1.0 - cs) * 0.5) / a0;
        d->lpfB1[s] = (1.0 - cs) / a0;
        d->lpfB2[s] = ((1.0 - cs) * 0.5) / a0;
        d->lpfA1[s] = (-2.0 * cs) / a0;
        d->lpfA2[s] = (1.0 - alpha) / a0;
    }
    d->lpfLastMaxHz = maxHz;
}

/* 2.-Ordnung Butterworth-Hochpass bei 18 Hz auf fsDec (DC-/Pickup-Thump-Blocker). */
static void pl_design_analysis_hpf(PL_PitchDetector* d)
{
    double fc, w0, cs, sn, alpha, a0;

    if (d == NULL || !(d->fsDec > 0.0))
        return;
    fc = 18.0;
    if (fc > 0.40 * d->fsDec)
        fc = 0.40 * d->fsDec;

    w0 = 2.0 * M_PI * fc / d->fsDec;
    cs = cos(w0);
    sn = sin(w0);
    alpha = sn / sqrt(2.0);
    a0 = 1.0 + alpha;

    d->hpfB0 = ((1.0 + cs) * 0.5) / a0;
    d->hpfB1 = (-(1.0 + cs)) / a0;
    d->hpfB2 = ((1.0 + cs) * 0.5) / a0;
    d->hpfA1 = (-2.0 * cs) / a0;
    d->hpfA2 = (1.0 - alpha) / a0;
}

/* Ein Anti-Alias-FIR-Schritt um einen Host-Sample. */
static float pl_fir_step(PL_PitchDetector* d, float x)
{
    float y = 0.0f;
    int k;
    const int taps = (d->firTaps > 1) ? d->firTaps : 64;

    d->firHist[d->firPos] = x;
    for (k = 0; k < taps; k++) {
        int idx = d->firPos - k;
        if (idx < 0)
            idx += taps;
        y += d->firCoef[k] * d->firHist[idx];
    }
    d->firPos = (d->firPos + 1) % taps;
    return y;
}

static void pl_pitch_update_sib_filters(PL_PitchDetector* d)
{
    const double sr = (d->fs > 0.0) ? d->fs : 48000.0;
    const double kHp = tan(M_PI * 2200.0 / sr);
    d->sibHpB0 = (float)(1.0 / (1.0 + kHp));
    d->sibHpA1 = (float)((1.0 - kHp) / (1.0 + kHp));
    d->sibLpA  = (float)(1.0 - exp(-2.0 * M_PI * 850.0 / sr));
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
    pl_pitch_update_sib_filters(d);
    PL_ATOMIC_STORE_RLX(&d->a4, 440.0f);
    PL_ATOMIC_STORE_RLX(&d->gate, 0.7f);
    PL_ATOMIC_STORE_RLX(&d->threshold, 0.15f);
    pl_pd_store_u64(&d->fRangePacked, pl_pd_pack_range(25.0f, 1200.0f));
    PL_ATOMIC_STORE_RLX(&d->resp, 1.0f);
    PL_ATOMIC_STORE_RLX(&d->rmsGate, 0.0005f);   /* ~ -66 dBFS */
    PL_ATOMIC_STORE_INT(&d->profile, PL_DETECT_PROFILE_VOCAL);
    PL_ATOMIC_STORE_INT(&d->detector, PL_DETECT_ALGO_YIN);
    d->win       = PL_ANALYSIS_WIN;
    d->winLong   = PL_ANALYSIS_WIN_LONG;
    d->winUltra  = PL_ANALYSIS_WIN_ULTRA;
    d->hop       = PL_ANALYSIS_HOP;
    d->tauMin    = 10;
    d->tauMax    = 219;
    d->tauMinLong = 10;
    d->tauMaxLong = 480;
    d->tauMaxUltra = 100;
    d->bufLen    = PL_ANALYSIS_WIN_LONG + d->tauMaxLong + 2;
    d->firTaps   = 64;

    pl_pitch_detect_reset(d);
    return d;
}

void pl_pitch_detect_destroy(PL_PitchDetector** d)
{
    if (d == NULL || *d == NULL)
        return;
    pl_rfft_destroy(&(*d)->fftShort);
    pl_rfft_destroy(&(*d)->fftLong);
    pl_rfft_destroy(&(*d)->fftUltra);
    pl_rfft_destroy(&(*d)->fftHigh);
    free((*d)->fftBufA);
    free((*d)->fftBufB);
    free((*d)->fftSpecA);
    free((*d)->fftSpecB);
    free((*d)->prefixSq);
    free((*d)->ring);
    free((*d)->work);
    free((*d)->diff);
    free((*d)->cmndf);
    free((*d)->highRing);
    free((*d)->highWork);
    free((*d)->highDiff);
    free((*d)->highCmndf);
    free((*d)->highPowSpec);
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
    pl_pitch_update_sib_filters(d);

    /* Dezimationsfaktor: Ziel ~12 kHz (4 @48k, 8 @96k). */
    d2 = (int)floor(sampleRate / 12000.0 + 0.5);
    if (d2 < 1)
        d2 = 1;
    d->decim = d2;
    fsDec = sampleRate / (double)d2;
    d->fsDec = fsDec;

    /* C3: Anti-Alias-FIR-Laenge skaliert mit der Dezimation (64 @48k,
     * 128 @96k, 256 @192k); bei 44,1/48 kHz exakt 64 = bit-identisch. */
    d->firTaps = 16 * d->decim;
    if (d->firTaps < 64)
        d->firTaps = 64;
    if (d->firTaps > PL_FIR_MAX_TAPS)
        d->firTaps = PL_FIR_MAX_TAPS;

    d->win      = PL_ANALYSIS_WIN;
    d->winLong  = PL_ANALYSIS_WIN_LONG;
    d->winUltra = PL_ANALYSIS_WIN_ULTRA;
    d->hop      = PL_ANALYSIS_HOP;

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

    /* Ultrakurzer Pfad: 120..1200 Hz (vorallokiert, kein Audio-Alloc). */
    d->tauMaxUltra = (int)ceil(fsDec / PL_F_ULTRA_MIN_HZ);
    if (d->tauMaxUltra <= d->tauMin)
        d->tauMaxUltra = d->tauMin + 1;

    /* Ring muss das lange Fenster + groessten tau aufnehmen. */
    d->bufLen = d->winLong + d->tauMaxLong + 2;

    /* WP-86: Geometrie des Hochton-Pfads (~44,1..48 kHz). Bei 88,2/96/192 kHz
     * wird auf ~48 kHz heruntergemittelt (decimHigh = 2..4). */
    {
        int dH = (int)floor(sampleRate / 48000.0 + 0.5);
        if (dH < 1)
            dH = 1;
        d->decimHigh = dH;
        d->fsHigh = sampleRate / (double)dH;
    }
    d->winHigh = PL_ANALYSIS_WIN_HIGH;
    d->tauMinHigh = (int)floor(d->fsHigh / PL_F_HIGH_ABS_MAX_HZ);
    if (d->tauMinHigh < 2)
        d->tauMinHigh = 2;
    d->tauMaxHigh = (int)ceil(d->fsHigh / PL_F_HIGH_MIN_HZ);
    if (d->tauMaxHigh <= d->tauMinHigh)
        d->tauMaxHigh = d->tauMinHigh + 1;
    d->highBufLen = d->winHigh + d->tauMaxHigh + 2;
    d->nfftHigh = pl_next_pow2(d->winHigh + d->tauMaxHigh);

    /* Puffer (neu) allokieren - ausschliesslich hier, nie im Audio-Pfad. */
    pl_rfft_destroy(&d->fftShort);
    pl_rfft_destroy(&d->fftLong);
    pl_rfft_destroy(&d->fftUltra);
    pl_rfft_destroy(&d->fftHigh);
    free(d->fftBufA);
    free(d->fftBufB);
    free(d->fftSpecA);
    free(d->fftSpecB);
    free(d->prefixSq);
    free(d->ring);
    free(d->work);
    free(d->diff);
    free(d->cmndf);
    free(d->highRing);
    free(d->highWork);
    free(d->highDiff);
    free(d->highCmndf);
    free(d->highPowSpec);
    d->fftBufA = NULL;
    d->fftBufB = NULL;
    d->fftSpecA = NULL;
    d->fftSpecB = NULL;
    d->prefixSq = NULL;
    d->ring = NULL;
    d->work = NULL;
    d->diff = NULL;
    d->cmndf = NULL;
    d->highRing = NULL;
    d->highWork = NULL;
    d->highDiff = NULL;
    d->highCmndf = NULL;
    d->highPowSpec = NULL;
    d->nfftShort = pl_next_pow2(d->win + d->tauMax);
    d->nfftLong  = pl_next_pow2(d->winLong + d->tauMaxLong);
    d->nfftUltra = pl_next_pow2(d->winUltra + d->tauMaxUltra);
    /* WP-97: MPM braucht fuer das schnelle 256-Sample-Fenster mindestens
     * 2 * 256 = 512 Punkte (eine Real-FFT pro Fenster, keine Zusatz-Allok). */
    if (d->nfftUltra < 512)
        d->nfftUltra = 512;
    {
        const int maxNfftCore = (d->nfftLong > d->nfftShort)
                              ? d->nfftLong : d->nfftShort;
        const int maxNfft = (maxNfftCore > d->nfftHigh)
                          ? maxNfftCore : d->nfftHigh;
        pl_rfft_create(&d->fftShort, d->nfftShort);
        pl_rfft_create(&d->fftLong, d->nfftLong);
        pl_rfft_create(&d->fftUltra, d->nfftUltra);
        pl_rfft_create(&d->fftHigh, d->nfftHigh);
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
    d->highRing  = (float*)calloc((size_t)d->highBufLen, sizeof(float));
    d->highWork  = (float*)calloc((size_t)d->highBufLen, sizeof(float));
    d->highDiff  = (double*)calloc((size_t)(d->tauMaxHigh + 3), sizeof(double));
    d->highCmndf = (double*)calloc((size_t)(d->tauMaxHigh + 3), sizeof(double));
    d->highPowSpec = (double*)calloc((size_t)(d->nfftHigh / 2 + 1),
                                     sizeof(double));

    {
        double cutoff = 5000.0;
        double nyq = 0.45 * fsDec;
        if (nyq < cutoff)
            cutoff = nyq;
        pl_design_fir(d, cutoff);
    }
    pl_design_analysis_hpf(d);
    {
        float loTmp, hiTmp;
        pl_pd_load_range(d, &loTmp, &hiTmp);
        (void)loTmp;
        pl_update_analysis_lpf(d, hiTmp);
    }

    /* WP-86: 120-Hz-2.-Ord.-Butterworth-Hochpass auf fsHigh (Atem-/DC-Thump). */
    {
        double fc = 120.0;
        double w0, cs, sn, alpha, a0;
        if (fc > 0.40 * d->fsHigh)
            fc = 0.40 * d->fsHigh;
        w0 = 2.0 * M_PI * fc / d->fsHigh;
        cs = cos(w0);
        sn = sin(w0);
        alpha = sn / sqrt(2.0);
        a0 = 1.0 + alpha;
        d->hpfHighB0 = ((1.0 + cs) * 0.5) / a0;
        d->hpfHighB1 = (-(1.0 + cs)) / a0;
        d->hpfHighB2 = ((1.0 + cs) * 0.5) / a0;
        d->hpfHighA1 = (-2.0 * cs) / a0;
        d->hpfHighA2 = (1.0 - alpha) / a0;
    }

    /* C3: Anti-Aliasing-FIR fuer die Hochton-Dezimation (> 48 kHz). */
    d->highFirTaps = 0;
    d->highFirPos = 0;
    if (d->decimHigh > 1) {
        int taps = 16 * d->decimHigh;
        if (taps < 32) taps = 32;
        if (taps > PL_HIGH_FIR_MAX_TAPS) taps = PL_HIGH_FIR_MAX_TAPS;
        d->highFirTaps = taps;
        pl_design_high_fir(d);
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
    d->hpfZ1 = 0.0;
    d->hpfZ2 = 0.0;
    d->lpfZ1[0] = 0.0;
    d->lpfZ1[1] = 0.0;
    d->lpfZ2[0] = 0.0;
    d->lpfZ2[1] = 0.0;
    d->decCount = 0;
    d->lastAnalysis = 0;

    if (d->ring != NULL)
        memset(d->ring, 0, (size_t)d->bufLen * sizeof(float));
    if (d->work != NULL)
        memset(d->work, 0, (size_t)d->bufLen * sizeof(float));

    d->highDecAcc = 0.0;
    d->highDecPhase = 0;
    memset(d->highFirHist, 0, sizeof(d->highFirHist));
    d->highFirPos = 0;
    d->hpfHighZ1 = 0.0;
    d->hpfHighZ2 = 0.0;
    d->highCount = 0;
    if (d->highRing != NULL)
        memset(d->highRing, 0, (size_t)d->highBufLen * sizeof(float));
    if (d->highWork != NULL)
        memset(d->highWork, 0, (size_t)d->highBufLen * sizeof(float));

    pl_pitch_detect_reset_stats(d);

    d->smLog = 0.0;
    d->fastLog = 0.0;
    d->stableF0 = 0.0;
    d->stableValid = 0;
    d->rmsSlow = 0.0;
    d->medPos = 0;
    d->medCount = 0;
    d->octPending = 0;
    d->highPending = 0;
    d->prevVoiced = 0;
    d->unvoicedRun = 0;
    d->sibHpX1 = 0.0f; d->sibHpY1 = 0.0f; d->sibLpY1 = 0.0f; d->sibPrevX = 0.0f;
    d->sibSumFull = 0.0; d->sibSumHf = 0.0; d->sibSumLf = 0.0;
    d->sibCross = 0; d->sibCount = 0;
    d->sibHfRatio = 0.0f; d->sibLfRatio = 1.0f; d->sibZcr = 0.0f; d->sibValid = 0;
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
    PL_ATOMIC_STORE_RLX(&d->rmsGate, rmsGate);
}

/* WP-95: Arbeitsbereich in dBFS. <= -66 dBFS bildet exakt das fruehere
 * lineare Gate 0.0005 ab (Bit-Identitaet der Audio-Referenzdateien). */
void pl_pitch_detect_setRmsGateDb(PL_PitchDetector* d, float gateDb)
{
    if (d == NULL)
        return;
    if (!isfinite(gateDb) || gateDb <= -66.0f + 1.0e-4f) {
        PL_ATOMIC_STORE_RLX(&d->rmsGate, 0.0005f);
    } else {
        float lin;
        if (gateDb < -66.0f)
            gateDb = -66.0f;
        if (gateDb > 0.0f)
            gateDb = 0.0f;
        lin = powf(10.0f, gateDb / 20.0f);
        PL_ATOMIC_STORE_RLX(&d->rmsGate, lin);
    }
}

void pl_pitch_detect_setProfile(PL_PitchDetector* d, int profile)
{
    if (d == NULL)
        return;
    if (profile != PL_DETECT_PROFILE_BASS)
        profile = PL_DETECT_PROFILE_VOCAL;
    PL_ATOMIC_STORE_INT(&d->profile, profile);
}

int pl_pitch_detect_getProfile(const PL_PitchDetector* d)
{
    if (d == NULL)
        return PL_DETECT_PROFILE_VOCAL;
    /* Cast auf nicht-const: atomares Lesen verlangt einen nicht-qualifizierten
     * Zeiger; der Wert wird ausschliesslich gelesen. */
    return PL_ATOMIC_LOAD_INT((PL_ATOMIC_INT*)(void*)&d->profile);
}

/* WP-97: Verfahren umschalten (YIN/MPM). Jederzeit thread-safe; der Audio-
 * Thread liest den Wert einmal pro Analyseframe. */
void pl_pitch_detect_setDetector(PL_PitchDetector* d, int detector)
{
    if (d == NULL)
        return;
    if (detector != PL_DETECT_ALGO_YIN_FAST && detector != PL_DETECT_ALGO_MPM)
        detector = PL_DETECT_ALGO_YIN;
    PL_ATOMIC_STORE_INT(&d->detector, detector);
}

int pl_pitch_detect_getDetector(const PL_PitchDetector* d)
{
    if (d == NULL)
        return PL_DETECT_ALGO_YIN;
    return PL_ATOMIC_LOAD_INT((PL_ATOMIC_INT*)(void*)&d->detector);
}

/* WP-62-Rest: Untergrenze des Suchbereichs. Hebt eine zu grosse Grenze auf
 * (Obergrenze - 1 Hz) an, damit stets min < max gilt. */
void pl_pitch_detect_setMinHz(PL_PitchDetector* d, float minHz)
{
    uint64_t cur;
    if (d == NULL)
        return;
    if (!isfinite(minHz) || minHz < 1.0f)
        minHz = 1.0f;
    cur = pl_pd_load_u64(&d->fRangePacked);
    for (;;) {
        float lo, hi;
        uint64_t next;
        pl_pd_unpack_range(cur, &lo, &hi);
        (void)lo;
        if (!isfinite(hi) || hi <= minHz)
            hi = minHz + 1.0f;
        next = pl_pd_pack_range(minHz, hi);
        if (pl_pd_cas_u64(&d->fRangePacked, &cur, next))
            break;
    }
}

/* WP-62-Rest: Obergrenze des Suchbereichs. Senkt eine zu kleine Grenze auf
 * (Untergrenze + 1 Hz) ab, damit stets min < max gilt. */
void pl_pitch_detect_setMaxHz(PL_PitchDetector* d, float maxHz)
{
    uint64_t cur;
    if (d == NULL)
        return;
    if (!isfinite(maxHz) || maxHz < 2.0f)
        maxHz = 2.0f;
    cur = pl_pd_load_u64(&d->fRangePacked);
    for (;;) {
        float lo, hi;
        uint64_t next;
        pl_pd_unpack_range(cur, &lo, &hi);
        (void)hi;
        if (!isfinite(lo) || lo < 1.0f)
            lo = 1.0f;
        if (lo >= maxHz)
            lo = maxHz - 1.0f;
        if (lo < 1.0f)
            lo = 1.0f;
        if (lo >= maxHz)
            maxHz = lo + 1.0f;
        next = pl_pd_pack_range(lo, maxHz);
        if (pl_pd_cas_u64(&d->fRangePacked, &cur, next))
            break;
    }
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

/* Parabolisch interpolierter Talwert der CMNDF um ein lokales Minimum tau,
 * damit Diskretisierungsfehler bei kleinen Lags (z. B. 880 Hz -> tau=13,64)
 * keinen scheinbar hohen Talwert gegenueber m*tau vortaeuschen. */
static double pl_cmndf_interp_min(const double* cmndf, int tau,
                                  int tauMin, int tauMax)
{
    double b = cmndf[tau];
    if (tau > tauMin && tau < tauMax) {
        double a = cmndf[tau - 1];
        double c = cmndf[tau + 1];
        double denom = a - 2.0 * b + c;
        if (denom > 1e-12) {
            double v = b - ((a - c) * (a - c)) / (8.0 * denom);
            if (isfinite(v))
                return (v < 0.0) ? 0.0 : v;
        }
    }
    return b;
}

/* Allokationsfreie Goertzel-Magnitude mit Hann-Fenster (Rekursion) bei Hz. */
static double pl_goertzel_mag(const float* x, int n, double fs, double hz)
{
    double w, cosW, coeff, s0 = 0.0, s1 = 0.0, s2 = 0.0;
    double cH = 1.0, sH = 0.0, dphi, cStep, sStep;
    double wSum = 0.0;
    int i;

    if (x == NULL || hz <= 0.0 || hz >= 0.48 * fs || n < 16)
        return 0.0;

    w = 2.0 * M_PI * hz / fs;
    cosW = cos(w);
    coeff = 2.0 * cosW;

    dphi = 2.0 * M_PI / (double)(n - 1);
    cStep = cos(dphi);
    sStep = sin(dphi);

    for (i = 0; i < n; i++) {
        double win = 0.5 * (1.0 - cH);
        double nextC;
        wSum += win;
        s0 = (double)x[i] * win + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
        nextC = cH * cStep - sH * sStep;
        sH = sH * cStep + cH * sStep;
        cH = nextC;
    }
    {
        double re = s1 - s2 * cosW;
        double im = s2 * sin(w);
        double mag = sqrt(re * re + im * im);
        return (wSum > 0.0) ? (2.0 * mag / wSum) : 0.0;
    }
}

/* -------------------------------------------------------------------------- */
/* Rohe YIN/CMNDF-Analyse eines Fensters (ohne Glaettung/Zustand)             */
/* -------------------------------------------------------------------------- */
/* WP-97: Rueckwaerts verankertes YIN. w[0..W+tauMax-1] muss gueltig sein;
 * das Referenzfenster ist die NEUESTE W-Sample-Folge w[tauMax .. W+tauMax-1],
 * der Vergleichsbereich w[0 .. W+tauMax-1]. Das senkt die reale Latenz um
 * tauMax Samples (~16 ms bei 25 Hz Bass) ohne zusaetzliche FFT oder Speicher. */
static void pl_analyse_window(PL_PitchDetector* d,
                              const float* w, int W,
                              int tauMin, int tauMax,
                              double prevF0, double loHz,
                              double* outF0, double* outConf, double* outRms,
                              int isBass, int backward)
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
    void* fft;
    int nfft;
    int half;
    double E0;

    if (d->fftUltra != NULL && total <= d->nfftUltra) {
        fft = d->fftUltra;
        nfft = d->nfftUltra;
    } else if (total <= d->nfftShort) {
        fft = d->fftShort;
        nfft = d->nfftShort;
    } else {
        fft = d->fftLong;
        nfft = d->nfftLong;
    }
    half = nfft / 2;

    /* Prefix-Summe der Quadrate ueber [0 .. W + tauMax - 1] und RMS (VAD). */
    d->prefixSq[0] = 0.0;
    for (i = 0; i < total; i++) {
        const double wi = (double)w[i];
        d->prefixSq[i + 1] = d->prefixSq[i] + wi * wi;
    }

    /* WP-97 Option A: backward == 0 ist der unveraenderte Legacy-YIN-Pfad
     * (bit-identisch zu `main`); backward == 1 ist YIN Fast (neueste W Samples
     * als Referenz, r bei fftBufA[tauMax - tau]). */
    if (backward) {
        E0 = d->prefixSq[total] - d->prefixSq[tauMax];
        rms = sqrt(E0 / (double)W);
        memcpy(d->fftBufA, w + tauMax, (size_t)W * sizeof(float));
    } else {
        E0 = d->prefixSq[W];
        rms = sqrt(E0 / (double)W);
        memcpy(d->fftBufA, w, (size_t)W * sizeof(float));
    }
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
        const double Etau = backward
            ? (d->prefixSq[total - tau] - d->prefixSq[tauMax - tau])
            : (d->prefixSq[W + tau] - d->prefixSq[tau]);
        const double r = backward ? (double)d->fftBufA[tauMax - tau]
                                  : (double)d->fftBufA[tau];
        double val = E0 + Etau - 2.0 * r;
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
    {
        const double thr = (double)PL_ATOMIC_LOAD_RLX(&d->threshold);
        int foundBelowThr = 0;

        tau = tauMin;
        while (tau <= tauMax && d->cmndf[tau] >= thr)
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
            foundBelowThr = 1;
        }

        /* Subharmonische Verifikation fuer Signale mit schwachem Grundton
         * (z. B. E-Bass): nur wenn der parabolisch interpolierte Talwert von
         * tau0 deutlich unrein ist (cm0 > 0.04), 2*tau0 / 3*tau0 ein sowohl
         * relativ deutlich tieferes (< 55 % von cm0) als auch absolut tiefes
         * Tal (cmM < 0.08) unterhalb der Schwelle besitzt, UND das Signal per
         * Goertzel echte Energie auf nicht durch m teilbaren Teiltoenen
         * (H1/H3 bei m=2 bzw. H1/H2 bei m=3) traegt. Das verhindert falsche
         * Oktav-/Duodezim-Halbierungen durch halbzahlige Perioden-Rasterfehler
         * bei hohem Pitch Max (z. B. E4 = 330 Hz -> 36.4 Samples @ 12 kHz vs.
         * 2*tau = 73 Samples mit oddRatio ~ 0.001). */
        {
            const double cm0 = pl_cmndf_interp_min(d->cmndf, tau0, tauMin, tauMax);
            if (foundBelowThr && cm0 > 0.04) {
                int bestTau = tau0;
                double bestSubVal = cm0;
                int bestM = 1;
                int m;
                for (m = 2; m <= 3; m++) {
                    int center = m * tau0;
                    int loM, hiM, tauM, idxM;
                    double minVal, cmM;
                    int isLocalMin;
                    if (center > tauMax)
                        break;
                    loM = (int)floor(0.94 * (double)center);
                    hiM = (int)ceil(1.06 * (double)center);
                    if (loM < tauMin) loM = tauMin;
                    if (hiM > tauMax) hiM = tauMax;
                    tauM = loM;
                    minVal = d->cmndf[loM];
                    for (idxM = loM + 1; idxM <= hiM; idxM++) {
                        if (d->cmndf[idxM] < minVal) {
                            minVal = d->cmndf[idxM];
                            tauM = idxM;
                        }
                    }
                    isLocalMin = (tauM == tauMin || d->cmndf[tauM] <= d->cmndf[tauM - 1])
                              && (tauM == tauMax || d->cmndf[tauM] <= d->cmndf[tauM + 1]);
                    cmM = pl_cmndf_interp_min(d->cmndf, tauM, tauMin, tauMax);
                    if (isLocalMin && minVal < thr && cmM < 0.08 && cmM < 0.55 * cm0) {
                        const double fSub = d->fsDec / (double)tauM;
                        const double fCand = d->fsDec / (double)tau0;
                        const int aboveMin = !(loHz > 0.0 && fSub < loHz);
                        if (aboveMin) {
                            const int nearPrev = (prevF0 > 0.0)
                                              && (fabs(12.0 * pl_log2(fSub / prevF0)) < 4.5);
                            const float* wG = backward ? (w + tauMax) : w;
                            const double magA = pl_goertzel_mag(wG, W,
                                                               d->fsDec, fSub);
                            const double magB = pl_goertzel_mag(wG, W,
                                                               d->fsDec,
                                                               (m == 2 ? 3.0 : 2.0) * fSub);
                            const double magC = pl_goertzel_mag(wG, W,
                                                               d->fsDec, fCand);
                            const double subRatio = hypot(magA, magB) / (magC + 1.0e-12);
                            const double minRatio = nearPrev ? 0.055 : 0.15;
                            if (subRatio >= minRatio
                                && (bestM == 1 || cmM < 0.85 * bestSubVal)) {
                                bestTau = tauM;
                                bestSubVal = cmM;
                                bestM = m;
                            }
                        }
                    }
                }
                tau0 = bestTau;
            }
        }

        /* Physik-basierte Pruefung auf ungerade Harmonische (H1/H3) bei m = 2:
         * Ein echter Ton bei fCand hat nahe 0 Energie bei fCand/2 und 1.5*fCand.
         * Ein Vokal-/Nasaluebergang mit starkem 2. Oberton (2*f0 auf F1) hat
         * hingegen klare H1/H3-Energie und ein lokales CMNDF-Tal bei ~2*tau0. */
        if (2 * tau0 <= tauMax) {
            const double cm0Cur = pl_cmndf_interp_min(d->cmndf, tau0, tauMin, tauMax);
            if (cm0Cur < 0.30) {
                int center = 2 * tau0;
                int lo2 = (int)floor(0.94 * (double)center);
                int hi2 = (int)ceil(1.06 * (double)center);
                int tau2, idx2, isLocalMin2;
                double cm2;
                if (lo2 < tauMin) lo2 = tauMin;
                if (hi2 > tauMax) hi2 = tauMax;
                if (lo2 <= hi2) {
                    double minVal2 = d->cmndf[lo2];
                    tau2 = lo2;
                    for (idx2 = lo2 + 1; idx2 <= hi2; idx2++) {
                        if (d->cmndf[idx2] < minVal2) {
                            minVal2 = d->cmndf[idx2];
                            tau2 = idx2;
                        }
                    }
                    isLocalMin2 = (tau2 == tauMin || d->cmndf[tau2] <= d->cmndf[tau2 - 1])
                               && (tau2 == tauMax || d->cmndf[tau2] <= d->cmndf[tau2 + 1]);
                    if (isLocalMin2) {
                        const double fHalf = d->fsDec / (double)tau2;
                        const double fCand = d->fsDec / (double)tau0;
                        const int aboveMin = !(loHz > 0.0 && fHalf < loHz);
                        const int nearPrev = (prevF0 > 0.0)
                                          && (fabs(12.0 * pl_log2(fHalf / prevF0)) < 4.5);
                        cm2 = pl_cmndf_interp_min(d->cmndf, tau2, tauMin, tauMax);
                        if (aboveMin
                            && (cm2 < 0.08 || cm2 < (nearPrev ? 0.24 : thr))) {
                            const float* wG = backward ? (w + tauMax) : w;
                            const double magH1 = pl_goertzel_mag(wG, W,
                                                                d->fsDec, fHalf);
                            const double magH2 = pl_goertzel_mag(wG, W,
                                                                d->fsDec, fCand);
                            const double magH3 = pl_goertzel_mag(wG, W,
                                                                d->fsDec, 3.0 * fHalf);
                            const double oddRatio = hypot(magH1, magH3) / (magH2 + 1.0e-12);
                            int takeHalfPeriod = 0;
                            /* WP-93: Ist das 2*tau0-Tal deutlich sauberer als
                             * das tau0-Tal und traegt der tiefere Kandidat
                             * echte Energie auf f/2 (oddRatio weit ueber dem
                             * Raster-Rauschboden ~0.001), dann ist tau0 die
                             * halbe Periode eines H2-dominanten Vokals
                             * (z. B. F1 auf 2*f0). Erst ab 60 Hz, damit der
                             * E-Bass (B0/E1/A1 = 30,9/41,2/55 Hz), dessen
                             * Obertoene ebenfalls bei 2*tau0 ein sauberes Tal
                             * bilden, unangetastet bleibt. */
                            if (fHalf >= 60.0
                                && cm2 < 0.5 * cm0Cur && cm2 < 0.08
                                && oddRatio >= 0.025)
                                takeHalfPeriod = 1;
                            else if (cm2 < (nearPrev ? 0.24 : thr)
                                     && cm2 < cm0Cur * (nearPrev ? 1.6 : 1.15)
                                     && ((nearPrev && oddRatio >= 0.055)
                                         || (!nearPrev && cm2 < thr
                                             && cm2 <= cm0Cur * 1.10
                                             && oddRatio >= 0.25)))
                                takeHalfPeriod = 1;
                            if (takeHalfPeriod)
                                tau0 = tau2;
                        }
                    }
                }
            }
        }

        /* Umgekehrter Schutz gegen falsche Bass-Subharmonik: bei
         * abklingenden Bass-Tails (55 Hz -> 27,5 Hz) und bei einem
         * f0/2-/f0/3-Pluck-Thump auf einem hohen Bass-Attack (z. B.
         * E3 164,8 Hz -> 54,9 Hz). Im Vocal-Profil bleibt ausschliesslich
         * die bestehende m = 2-Pruefung (< 100 Hz, cmH < thr * 1.5 und
         * cmH < 0.25) aktiv - bit-identisch. Im Bass-Profil wird zusaetzlich
         * m = 3 und m = 4 geprueft (Kandidaten bis 300 Hz) und der Zweig
         * ueber die neuesten W Samples per Goertzel verifiziert: tau0 ist nur
         * dann zu tief, wenn der Kandidat selbst schwach ist und die
         * Vielfachen m*fSub tragen (WP-96c). */
        if (tau0 >= 2 * tauMin
            && (d->fsDec / (double)tau0) < (isBass ? 300.0 : 100.0)) {
            const double cm0Cur = pl_cmndf_interp_min(d->cmndf, tau0, tauMin,
                                                      tauMax);
            int corrected = 0;
            int m;
            /* Absteigend, damit die kuerzeste physikalisch gueltige Periode
             * (der echte Grundton) gewinnt. */
            for (m = isBass ? 4 : 2; m >= 2 && !corrected; m--) {
                int center = isBass
                                 ? (int)floor(0.5 + (double)tau0 / (double)m)
                                 : tau0 / 2;
                int loH = (int)floor(0.94 * (double)center);
                int hiH = (int)ceil(1.06 * (double)center);
                int tauH, idxH, isLocalMinH;
                double minValH, cmH;
                if (tau0 < m * tauMin)
                    continue;
                if (loH < tauMin) loH = tauMin;
                if (hiH > tauMax) hiH = tauMax;
                if (loH > hiH)
                    continue;
                tauH = loH;
                minValH = d->cmndf[loH];
                for (idxH = loH + 1; idxH <= hiH; idxH++) {
                    if (d->cmndf[idxH] < minValH) {
                        minValH = d->cmndf[idxH];
                        tauH = idxH;
                    }
                }
                isLocalMinH = (tauH == tauMin || d->cmndf[tauH] <= d->cmndf[tauH - 1])
                           && (tauH == tauMax || d->cmndf[tauH] <= d->cmndf[tauH + 1]);
                if (!isLocalMinH)
                    continue;
                cmH = pl_cmndf_interp_min(d->cmndf, tauH, tauMin, tauMax);
                if (m == 2 && cmH < thr * 1.5 && cmH < 0.25
                    && !(cm0Cur < 0.08 && cm0Cur < 0.55 * cmH)
                    && cmH <= cm0Cur * 2.5) {
                    /* Sauberes Tal bei tau0/2: Halbperiode. */
                    tau0 = tauH;
                    corrected = 1;
                } else if (isBass
                           && ((!foundBelowThr && cmH < 0.48)
                               || (m == 2 && cmH < 0.38))
                           && cmH <= cm0Cur * 2.5) {
                    /* Goertzel-Verifikation auf den neuesten W Samples: nur
                     * uebernehmen, wenn m*fSub die Energie traegt und die
                     * nicht durch m teilbaren Teiltoene schwach sind. */
                    const double fSub = d->fsDec / (double)tau0;
                    const float* wNew = w + tauMax;
                    const double gMain = pl_goertzel_mag(wNew, W, d->fsDec,
                                                         (double)m * fSub);
                    if (gMain > 1.0e-12) {
                        const double g1 = pl_goertzel_mag(wNew, W, d->fsDec,
                                                          fSub);
                        int accept = 0;
                        if (m == 2) {
                            const double g3 = pl_goertzel_mag(wNew, W,
                                                              d->fsDec,
                                                              3.0 * fSub);
                            accept = ((g1 / gMain) < 0.45)
                                  && ((g3 / gMain) < 0.15);
                        } else if (m == 3) {
                            const double g2 = pl_goertzel_mag(wNew, W,
                                                              d->fsDec,
                                                              2.0 * fSub);
                            accept = ((g1 / gMain) < 0.45)
                                  && ((g2 / gMain) < 0.15);
                        } else {
                            const double g2 = pl_goertzel_mag(wNew, W,
                                                              d->fsDec,
                                                              2.0 * fSub);
                            const double g3 = pl_goertzel_mag(wNew, W,
                                                              d->fsDec,
                                                              3.0 * fSub);
                            accept = ((g1 / gMain) < 0.45)
                                  && ((g2 / gMain) < 0.25)
                                  && ((g3 / gMain) < 0.15);
                        }
                        if (accept) {
                            tau0 = tauH;
                            corrected = 1;
                        }
                    }
                }
            }
        }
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
/* WP-97: MPM / Type-II NSDF (McLeod Pitch Method), genau eine Real-FFT       */
/* -------------------------------------------------------------------------- */
/* x[0..N-1] sind die NEUESTEN N Samples (N in {256, 512, 1024}). Es wird
 * ausschliesslich vorallokierter Speicher benutzt: fftUltra/fftShort/fftLong,
 * fftBufA, fftSpecA, prefixSq und cmndf (als NSDF-Puffer). Keine Allokation,
 * kein Lock, kein Log im Audio-Thread. */
static void pl_analyse_window_mpm(PL_PitchDetector* d,
                                  const float* x, int N,
                                  int tauMin, int tauMax,
                                  double* outF0, double* outConf, double* outRms)
{
    int i, tau, k, half;
    void* fft;
    int nfft;
    double Etotal, rms;
    double nMax = 0.0;
    int    peakTau[128];
    double peakVal[128];
    int    nPeaks = 0;
    double* nsdf;
    double kCutoff, thrParam;
    int    chosen = -1;
    int    chosenTau = 0;
    double chosenVal = 0.0;
    double tauRef;
    double f0raw = 0.0;
    double confidence = 0.0;

    if (outF0 != NULL) *outF0 = 0.0;
    if (outConf != NULL) *outConf = 0.0;
    if (outRms != NULL) *outRms = 0.0;
    if (d == NULL || x == NULL || N < 16)
        return;

    if (tauMax > N - 2)
        tauMax = N - 2;
    if (tauMin < 2)
        tauMin = 2;
    if (tauMax <= tauMin)
        return;

    /* FFT-Auswahl: nur 1 Vorwaerts- + 1 Rueckwaerts-Real-FFT pro Fenster. */
    if (d->fftUltra != NULL && 2 * N <= d->nfftUltra) {
        fft = d->fftUltra;
        nfft = d->nfftUltra;
    } else if (d->fftShort != NULL && 2 * N <= d->nfftShort) {
        fft = d->fftShort;
        nfft = d->nfftShort;
    } else {
        fft = d->fftLong;
        nfft = d->nfftLong;
    }
    if (fft == NULL)
        return;
    half = nfft / 2;

    /* Energie und RMS (VAD) ueber die neuesten N Samples. */
    d->prefixSq[0] = 0.0;
    for (i = 0; i < N; i++) {
        const double xi = (double)x[i];
        d->prefixSq[i + 1] = d->prefixSq[i] + xi * xi;
    }
    Etotal = d->prefixSq[N];
    rms = sqrt(Etotal / (double)N);
    if (outRms != NULL) *outRms = rms;
    if (Etotal <= 1e-18)
        return;

    /* Type-II-Autokorrelation via Leistungsspektrum (1 FFT-Paar). */
    memcpy(d->fftBufA, x, (size_t)N * sizeof(float));
    if (N < nfft)
        memset(d->fftBufA + N, 0, (size_t)(nfft - N) * sizeof(float));
    pl_rfft_forward(fft, d->fftBufA, d->fftSpecA);
    for (k = 0; k <= half; k++) {
        const float ar = crealf(d->fftSpecA[k]);
        const float ai = cimagf(d->fftSpecA[k]);
        d->fftSpecA[k] = cmplxf(ar * ar + ai * ai, 0.0f);
    }
    pl_rfft_backward(fft, d->fftSpecA, d->fftBufA);

    /* NSDF in den vorallokierten cmndf-Puffer (Laenge >= tauMaxLong + 3). */
    nsdf = d->cmndf;
    nsdf[0] = 1.0;
    for (tau = 1; tau <= tauMax; tau++) {
        const double m = d->prefixSq[N - tau] + (Etotal - d->prefixSq[tau]);
        double v = (m > 1e-18) ? (2.0 * (double)d->fftBufA[tau] / m) : 0.0;
        if (v > 1.0) v = 1.0;
        if (v < -1.0) v = -1.0;
        nsdf[tau] = v;
    }

    /* Key-Maxima (Positive Lobes), stack-allokiert, 0 Heap. */
    tau = 1;
    while (tau <= tauMax && nsdf[tau] > 0.0)
        tau++;
    while (tau <= tauMax) {
        int bestT = -1;
        double bestV = 0.0;
        while (tau <= tauMax && nsdf[tau] <= 0.0)
            tau++;
        if (tau > tauMax)
            break;
        while (tau <= tauMax && nsdf[tau] > 0.0) {
            if (bestT < 0 || nsdf[tau] > bestV) {
                bestV = nsdf[tau];
                bestT = tau;
            }
            tau++;
        }
        if (bestT >= tauMin && bestT <= tauMax && nPeaks < 128) {
            double vRef = bestV;
            if (bestT > 1 && bestT < tauMax) {
                const double a = nsdf[bestT - 1];
                const double b = nsdf[bestT];
                const double c = nsdf[bestT + 1];
                const double denom = a - 2.0 * b + c;
                if (denom < -1e-12) {
                    const double delta = 0.5 * (a - c) / denom;
                    if (isfinite(delta) && fabs(delta) <= 1.0) {
                        const double v = b - (a - c) * (a - c) / (8.0 * denom);
                        if (isfinite(v))
                            vRef = v;
                    }
                }
            }
            peakTau[nPeaks] = bestT;
            peakVal[nPeaks] = vRef;
            nPeaks++;
            if (vRef > nMax)
                nMax = vRef;
        }
    }

    if (nPeaks == 0 || nMax <= 0.0)
        return;

    /* Monotone Abbildung des YIN-artigen Threshold (0.05..0.50, Default 0.15)
     * auf den MPM-Key-Maximum-Cutoff (0.15 -> 0.900 exakt). */
    thrParam = (double)PL_ATOMIC_LOAD_RLX(&d->threshold);
    kCutoff = 1.0 - (2.0 / 3.0) * thrParam;
    if (kCutoff < 0.70) kCutoff = 0.70;
    if (kCutoff > 0.98) kCutoff = 0.98;

    /* Erster Key-Maximum oberhalb des Cutoffs (kleinstes tau). */
    for (i = 0; i < nPeaks; i++) {
        if (peakVal[i] >= kCutoff * nMax) {
            chosen = i;
            chosenTau = peakTau[i];
            chosenVal = peakVal[i];
            break;
        }
    }
    if (chosen < 0)
        return;

    /* Parabolische Verfeinerung der Periode auf der NSDF. */
    tauRef = (double)chosenTau;
    if (chosenTau > tauMin && chosenTau < tauMax) {
        const double a = nsdf[chosenTau - 1];
        const double b = nsdf[chosenTau];
        const double c = nsdf[chosenTau + 1];
        const double denom = a - 2.0 * b + c;
        if (fabs(denom) > 1e-12) {
            const double delta = 0.5 * (a - c) / denom;
            if (isfinite(delta) && fabs(delta) <= 1.0)
                tauRef = (double)chosenTau + delta;
        }
    }

    if (tauRef > 0.0 && isfinite(tauRef))
        f0raw = d->fsDec / tauRef;

    confidence = chosenVal;
    if (!isfinite(confidence))
        confidence = 0.0;
    if (confidence < 0.0) confidence = 0.0;
    if (confidence > 1.0) confidence = 1.0;

    if (outF0 != NULL) *outF0 = f0raw;
    if (outConf != NULL) *outConf = confidence;
}

/* Hochton-/Pfeif-Analyse (WP-86): YIN/CMNDF auf dem hochabgetasteten Signal.
 * w[0..W-1] ist das Referenzfenster; w[W-1+tauMax] muss gueltig sein.
 * Neben der Tonhoehe wird aus dem vor der Kreuzkorrelation gesicherten
 * Leistungsspektrum der Anteil der Energie unterhalb 0.72*f0 (bezogen auf
 * 60 Hz .. min(6000 Hz, 0.45*fsHigh)) berechnet. Ein echter Pfeifton hat dort
 * praktisch keine Energie; ein oktavtief gelockter Vokal hat dort sehr viel,
 * wodurch der Pfad Vokal-/Bass-Fehlsprünge zuverlaessig verwirft. */
static void pl_analyse_high(PL_PitchDetector* d,
                            const float* w, int W,
                            int tauMin, int tauMax,
                            double* outF0, double* outConf, double* outRms,
                            double* outSubRatio)
{
    int i, tau, k;
    double running = 0.0;
    double bestVal;
    int    tau0;
    double tauRef;
    double confidence;
    double rms;
    double f0raw = 0.0;
    const int total = W + tauMax;
    const int nfft = d->nfftHigh;
    const int half = nfft / 2;
    double E0;
    double eSub = 0.0, eTot = 1e-18;

    if (tauMin < 1)
        tauMin = 1;
    if (tauMin >= tauMax)
        tauMin = (tauMax > 1) ? (tauMax - 1) : 1;

    /* Prefix-Summe der Quadrate und RMS (VAD). */
    d->prefixSq[0] = 0.0;
    for (i = 0; i < total; i++) {
        const double wi = (double)w[i];
        d->prefixSq[i + 1] = d->prefixSq[i] + wi * wi;
    }
    E0 = d->prefixSq[W];
    rms = sqrt(E0 / (double)W);

    /* Kreuzkorrelation r[tau] = sum w[j] * w[j + tau] via rfft. */
    memcpy(d->fftBufA, w, (size_t)W * sizeof(float));
    if (W < nfft)
        memset(d->fftBufA + W, 0, (size_t)(nfft - W) * sizeof(float));
    memcpy(d->fftBufB, w, (size_t)total * sizeof(float));
    if (total < nfft)
        memset(d->fftBufB + total, 0, (size_t)(nfft - total) * sizeof(float));

    pl_rfft_forward(d->fftHigh, d->fftBufA, d->fftSpecA);
    pl_rfft_forward(d->fftHigh, d->fftBufB, d->fftSpecB);

    /* Leistungsspektrum von bufA VOR der In-Place-Kreuzkorrelation sichern. */
    for (k = 0; k <= half; k++) {
        const float ar = crealf(d->fftSpecA[k]);
        const float ai = cimagf(d->fftSpecA[k]);
        const float br = crealf(d->fftSpecB[k]);
        const float bi = cimagf(d->fftSpecB[k]);
        d->highPowSpec[k] = (double)ar * ar + (double)ai * ai;
        d->fftSpecA[k] = cmplxf(ar * br + ai * bi, ar * bi - ai * br);
    }
    pl_rfft_backward(d->fftHigh, d->fftSpecA, d->fftBufA);

    /* Differenzfunktion d(tau) = E0 + Etau - 2 * r[tau]. */
    d->highDiff[0] = 0.0;
    for (tau = 1; tau <= tauMax; tau++) {
        const double Etau = d->prefixSq[W + tau] - d->prefixSq[tau];
        double val = E0 + Etau - 2.0 * (double)d->fftBufA[tau];
        if (val < 0.0)
            val = 0.0;
        d->highDiff[tau] = val;
    }

    /* CMNDF. */
    d->highCmndf[0] = 1.0;
    for (tau = 1; tau <= tauMax; tau++) {
        running += d->highDiff[tau];
        d->highCmndf[tau] = (running > 1e-12)
            ? (d->highDiff[tau] * (double)tau / running) : 1.0;
    }

    /* Erster lokales Minimum unterhalb der Schwelle (sonst globales Minimum). */
    {
        const double thr = (double)PL_ATOMIC_LOAD_RLX(&d->threshold);

        tau = tauMin;
        while (tau <= tauMax && d->highCmndf[tau] >= thr)
            tau++;
        if (tau > tauMax) {
            tau0 = tauMin;
            bestVal = d->highCmndf[tauMin];
            for (tau = tauMin + 1; tau <= tauMax; tau++) {
                if (d->highCmndf[tau] < bestVal) {
                    bestVal = d->highCmndf[tau];
                    tau0 = tau;
                }
            }
        } else {
            while (tau + 1 <= tauMax && d->highCmndf[tau + 1] < d->highCmndf[tau])
                tau++;
            tau0 = tau;
        }
    }

    /* Parabolische Interpolation auf der unnormalisierten Differenzfunktion. */
    tauRef = (double)tau0;
    if (tau0 > tauMin && tau0 < tauMax) {
        double a = d->highDiff[tau0 - 1];
        double b = d->highDiff[tau0];
        double c = d->highDiff[tau0 + 1];
        double denom = (a - 2.0 * b + c);
        if (fabs(denom) > 1e-12) {
            double delta = 0.5 * (a - c) / denom;
            if (isfinite(delta) && fabs(delta) <= 1.0)
                tauRef = (double)tau0 + delta;
        }
    }

    confidence = 1.0 - d->highCmndf[tau0];
    if (!isfinite(confidence))
        confidence = 0.0;
    if (confidence < 0.0) confidence = 0.0;
    if (confidence > 1.0) confidence = 1.0;

    if (tauRef > 0.0 && isfinite(tauRef))
        f0raw = d->fsHigh / tauRef;

    /* Neben-Energie-Verhaeltnis E(60 Hz .. 0.72*f0) / E(60 Hz .. 6000 Hz). */
    {
        int bLo = (int)ceil(60.0 * (double)nfft / d->fsHigh);
        int bSub = (int)floor(0.72 * f0raw * (double)nfft / d->fsHigh);
        int bHi = (int)floor(6000.0 * (double)nfft / d->fsHigh);
        if (bLo < 1) bLo = 1;
        if (bHi > half) bHi = half;
        if (bSub > bHi) bSub = bHi;
        for (k = bLo; k <= bHi; k++) {
            eTot += d->highPowSpec[k];
            if (k <= bSub)
                eSub += d->highPowSpec[k];
        }
    }
    *outSubRatio = (E0 > 0.0 && eTot > 1e-18) ? (eSub / eTot) : 1.0;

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
    int shortOK, longOK = 0, haveLong = 0, fromShortOnly = 0;
    double cand = 0.0, confidence, rms;
    int voiced;
    const float* ws;
    double eShort = 0.0, eLong = 0.0;
    double rmsShort, rmsLong;
    /* WP-95: Parameter einmal pro Frame atomar laden (kein Float-Race). */
    const double rmsGate = (double)PL_ATOMIC_LOAD_RLX(&d->rmsGate);
    const int profile = PL_ATOMIC_LOAD_INT(&d->profile);
    const int isBass = (profile == PL_DETECT_PROFILE_BASS);
    /* WP-97: Verfahren einmal pro Frame atomar lesen. */
    const int algo = PL_ATOMIC_LOAD_INT(&d->detector);
    const int backward = (algo == PL_DETECT_ALGO_YIN_FAST) ? 1 : 0;
    float rangeLo = 25.0f, rangeHi = 1200.0f;
    pl_pd_load_range(d, &rangeLo, &rangeHi);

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
    /* WP-97: Legacy-YIN behaelt beide vorwaerts verankerten RMS-Fenster
     * (Bit-Identitaet); YIN Fast und MPM lesen die NEUESTEN Samples, damit
     * der Pluck-Onset so frueh wie im Phase-0-Prototyp erkannt wird. */
    if (algo == PL_DETECT_ALGO_YIN) {
        for (i = 0; i < d->win; i++)
            eShort += (double)ws[i] * (double)ws[i];
        for (i = 0; i < d->winLong; i++)
            eLong += (double)d->work[i] * (double)d->work[i];
    } else {
        for (i = d->bufLen - d->win; i < d->bufLen; i++)
            eShort += (double)d->work[i] * (double)d->work[i];
        for (i = d->bufLen - d->winLong; i < d->bufLen; i++)
            eLong += (double)d->work[i] * (double)d->work[i];
    }
    rmsShort = sqrt(eShort / (double)d->win);
    rmsLong  = sqrt(eLong / (double)d->winLong);

    PL_ATOMIC_ADD_ULL(&d->framesTotal, 1ull);

    if (rmsShort < rmsGate && rmsLong < rmsGate) {
        int highPathActive = 0;
        double rmsHigh = 0.0;
        /* C7: Bei Pitch Max > 1200 Hz auch den ungefilterten Hochton-Pfad
         * pruefen, bevor leise Pfeiftöne als Stille verworfen werden. Bei
         * hi <= 1200 Hz bleibt highPathActive == 0 (bit-identisch). */
        if (rangeHi > (float)PL_F_MAX_HZ && d->highRing != NULL
            && d->highWork != NULL && d->winHigh > 0
            && d->highBufLen >= d->winHigh) {
            double eHigh = 0.0;
            int iH;
            long long startH = d->highCount - (long long)d->winHigh;
            for (iH = 0; iH < d->winHigh; ++iH) {
                long long idx = (startH + (long long)iH)
                              % (long long)d->highBufLen;
                float vh;
                if (idx < 0)
                    idx += d->highBufLen;
                vh = d->highRing[(int)idx];
                eHigh += (double)vh * (double)vh;
            }
            rmsHigh = sqrt(eHigh / (double)d->winHigh);
            highPathActive = 1;
        }
        if (!highPathActive || rmsHigh < rmsGate) {
            double dt = (double)d->hop / d->fsDec;
            double alphaRms = 1.0 - exp(-dt / 0.060);
            PL_ATOMIC_ADD_ULL(&d->framesSkippedSilence, 1ull);
            d->rmsSlow += alphaRms * (rmsShort - d->rmsSlow);
            if (d->rmsSlow < 1e-20)
                d->rmsSlow = 0.0;
            d->last.confidence = 0.0f;
            d->last.rms        = (float)rmsShort;
            d->last.f0         = 0.0f;
            d->last.f0Fast     = 0.0f;
            d->last.voiced     = 0;
            d->last.midiNote   = -1;
            d->last.cents      = 0.0f;
            d->last.onset      = 0;
            /* Glaettungszustand bleibt erhalten (wie im regulaeren unvoiced-Zweig). */
            d->highPending = 0;
            d->prevVoiced = 0;
            if (d->unvoicedRun < 1000000)
                d->unvoicedRun++;
            return;
        }
    }

    PL_ATOMIC_ADD_ULL(&d->framesExpensive, 1ull);

    {
        const double lo = (double)rangeLo;
        const double hi = (double)rangeHi;
        int tauMinShortEff = d->tauMin;
        int tauMinLongEff  = d->tauMinLong;
        int mayBeBassHarmonic;

        const double prevF0Hint = (d->stableValid && d->prevVoiced) ? d->stableF0 : 0.0;

        if (hi > 0.0 && hi < PL_F_MAX_HZ) {
            int tHi = (int)floor(d->fsDec / (hi * 1.15));
            if (tHi > tauMinShortEff && tHi < d->tauMax)
                tauMinShortEff = tHi;
            if (tHi > tauMinLongEff && tHi < d->tauMaxLong)
                tauMinLongEff = tHi;
        }

        const double gateVal = (double)PL_ATOMIC_LOAD_RLX(&d->gate);

        if (algo == PL_DETECT_ALGO_MPM) {
            int usedFast = 0;
            int tauMax256 = (int)ceil(d->fsDec / 110.0);
            if (tauMax256 > 254)
                tauMax256 = 254;

            /* 1. Schnelle 256-Sample-Stufe (>= 115 Hz). */
            if (tauMax256 > tauMinShortEff && 256 <= d->bufLen) {
                double f0U = 0.0, cU = 0.0, rU = 0.0;
                pl_analyse_window_mpm(d, d->work + (d->bufLen - 256), 256,
                                      tauMinShortEff, tauMax256,
                                      &f0U, &cU, &rU);
                if (cU >= gateVal && cU >= 0.82 && rU >= rmsGate
                    && isfinite(f0U) && f0U >= 115.0
                    && f0U <= PL_F_MAX_HZ * 1.1) {
                    f0S = f0U;
                    cS  = cU;
                    rS  = rU;
                    shortOK = 1;
                    usedFast = 1;
                }
            }

            /* 2. Kurze 512-Sample-Stufe, falls die 256er-Stufe nicht griff. */
            if (!usedFast) {
                pl_analyse_window_mpm(d, d->work + (d->bufLen - d->win),
                                      d->win, tauMinShortEff, d->tauMax,
                                      &f0S, &cS, &rS);
                shortOK = (cS >= gateVal) && (rS >= rmsGate) && isfinite(f0S)
                       && (f0S >= PL_F_SHORT_MIN_HZ * 0.9)
                       && (f0S <= PL_F_MAX_HZ * 1.1);

                /* 3. Melisma-Fallback: 256-Sample-MPM in hoher Lage, wenn der
                 * kurze Pfad leer bleibt. */
                if (!shortOK
                    && ((d->prevVoiced && d->stableValid
                         && d->stableF0 >= 140.0)
                        || lo >= 140.0)
                    && tauMax256 > tauMinShortEff) {
                    double f0U = 0.0, cU = 0.0, rU = 0.0;
                    pl_analyse_window_mpm(d, d->work + (d->bufLen - 256), 256,
                                          tauMinShortEff, tauMax256,
                                          &f0U, &cU, &rU);
                    if (cU >= gateVal && rU >= rmsGate && isfinite(f0U)
                        && f0U >= PL_F_ULTRA_MIN_HZ * 0.9
                        && f0U <= PL_F_MAX_HZ * 1.1) {
                        f0S = f0U;
                        cS  = cU;
                        rS  = rU;
                        shortOK = 1;
                    }
                }
            }

            mayBeBassHarmonic = (lo < PL_LOW_SPLIT_HZ)
                             && shortOK
                             && (f0S >= PL_LOW_SPLIT_HZ)
                             && (f0S <= 3.1 * PL_LOW_SPLIT_HZ)
                             && (cS < 0.975);
            /* Schnelle 256er-Stufe erzwingt bei tiefen Lagen die lange
             * Bass-Subharmonik-Pruefung. */
            if (usedFast && lo < PL_LOW_SPLIT_HZ
                && f0S <= 3.1 * PL_LOW_SPLIT_HZ)
                mayBeBassHarmonic = 1;
        } else {
            /* PL_DETECT_ALGO_YIN (backward = 0) / YIN_FAST (backward = 1). */
            pl_analyse_window(d, ws, d->win, tauMinShortEff, d->tauMax,
                              prevF0Hint, lo, &f0S, &cS, &rS, isBass, backward);

            shortOK = (cS >= gateVal)
                   && (rS >= rmsGate)
                   && isfinite(f0S)
                   && (f0S >= PL_F_SHORT_MIN_HZ * 0.9)
                   && (f0S <= PL_F_MAX_HZ * 1.1);

            /* Adaptives Ultrakurz-Fenster (16.0 ms @ 12 kHz) fuer schnelles,
             * weites Melisma-Vibrato oder unsaubere Oktav-Spruenge bei schnellen
             * Tonhoehen-Glides: laeuft wenn der 42.7-ms-Pfad unter das Gate faellt
             * ODER bei einem unsauberen (cS < 0.85) Oktavsprung (> 8.5 st) aus
             * bereits getracktem Gesang (>= 140 Hz). */
            {
                const int uncleanOctJump = shortOK
                                        && d->prevVoiced && d->stableValid
                                        && d->stableF0 >= 140.0
                                        && cS < 0.85
                                        && fabs(12.0 * pl_log2(f0S / d->stableF0)) > 8.5;
                const int coldHighCheck = !isBass && shortOK && !d->prevVoiced
                                       && cS < 0.85 && f0S > 400.0
                                       && rmsShort >= 4.0 * rmsGate && rmsShort >= 0.04;
                const int coldAttackRescue = !isBass && !shortOK && !d->prevVoiced
                                          && rmsShort >= 4.0 * rmsGate && rmsShort >= 0.08;
                if ((!shortOK || uncleanOctJump || coldHighCheck)
                    && rmsShort >= 2.0 * rmsGate
                    && ((d->prevVoiced && d->stableValid && d->stableF0 >= 140.0)
                        || lo >= 140.0 || coldAttackRescue || coldHighCheck)) {
                    const int uLen = d->winUltra + d->tauMaxUltra + 2;
                    if (uLen <= d->bufLen && d->tauMaxUltra > tauMinShortEff) {
                        const float* wu = d->work + (d->bufLen - uLen);
                        double f0U = 0.0, cU = 0.0, rU = 0.0;
                        const int contLoud = d->prevVoiced && d->rmsSlow > 0.0
                                          && rmsShort >= 0.4 * d->rmsSlow;
                        const double coldGate = (gateVal > 0.85) ? gateVal : 0.85;
                        const double gateEff = coldAttackRescue ? coldGate
                            : (contLoud
                                ? ((gateVal > 0.12) ? (gateVal - 0.12) : 0.0)
                                : gateVal);
                        pl_analyse_window(d, wu, d->winUltra, tauMinShortEff,
                                          d->tauMaxUltra, prevF0Hint, lo, &f0U, &cU, &rU,
                                          isBass, backward);
                        if (cU >= gateEff
                            && rU >= rmsGate
                            && isfinite(f0U)
                            && f0U >= PL_F_ULTRA_MIN_HZ * 0.9
                            && f0U <= PL_F_MAX_HZ * 1.1) {
                            if (!shortOK
                                || (uncleanOctJump
                                    && fabs(12.0 * pl_log2(f0U / d->stableF0)) < 4.5
                                    && cU > cS + 0.03)
                                || (coldHighCheck
                                    && fabs(12.0 * pl_log2(f0S / f0U) - 12.0) < 2.5
                                    && cU > cS + 0.08)) {
                                f0S = f0U;
                                cS  = cU;
                                rS  = rU;
                                shortOK = 1;
                            }
                        }
                    }
                }
            }

            mayBeBassHarmonic = (lo < PL_LOW_SPLIT_HZ)
                             && shortOK
                             && (f0S >= PL_LOW_SPLIT_HZ)
                             && (f0S <= 3.1 * PL_LOW_SPLIT_HZ)
                             && (cS < 0.975);
        }

        /* 4. Langer 1024-Sample-Pfad (alle Verfahren) nur bei fMinHz < 100 Hz
         * und Bedarf oder moeglichem Bass-Oberton. */
        if ((lo < PL_LOW_SPLIT_HZ)
            && (!(shortOK && f0S >= PL_LOW_SPLIT_HZ) || mayBeBassHarmonic)) {
            if (algo == PL_DETECT_ALGO_MPM) {
                pl_analyse_window_mpm(d, d->work + (d->bufLen - d->winLong),
                                      d->winLong, tauMinLongEff,
                                      d->tauMaxLong, &f0L, &cL, &rL);
            } else {
                pl_analyse_window(d, d->work, d->winLong,
                                  tauMinLongEff, d->tauMaxLong, prevF0Hint, lo,
                                  &f0L, &cL, &rL, isBass, backward);
            }
            haveLong = 1;
        }

        longOK = haveLong
              && (cL >= (double)PL_ATOMIC_LOAD_RLX(&d->gate))
              && (rL >= rmsGate)
              && isfinite(f0L)
              && (f0L >= PL_F_MIN_HZ * 0.9)
              && (f0L <= PL_F_MAX_HZ * 1.1);

        /* WP-95 Part A: Kam der Kandidat ausschliesslich aus dem kurzen
         * Fenster (langer Pfad nicht voiced)? Dann muessen die
         * Vocal-Fry-Goertzel-Pruefungen das frische kurze Fenster lesen,
         * nicht das 40,2 ms alte d->work[0..1023]. */
        fromShortOnly = (!longOK && shortOK);

        /* Auswahl: kurzer Pfad fuer geringe Latenz, aber Bass-Subharmonik-Pruefung
         * gegen Oktav-/Duodezim-Lock beim Anschlag. */
        if (shortOK && f0S >= PL_LOW_SPLIT_HZ) {
            if (longOK && f0L < PL_LOW_SPLIT_HZ) {
                double ratio = f0S / f0L;
                if ((fabs(ratio - 2.0) < 0.16 || fabs(ratio - 3.0) < 0.22)
                    && cL > cS + 0.035) {
                    cand = f0L;
                    confidence = cL;
                    rms = rL;
                    voiced = 1;
                } else {
                    cand = f0S;
                    confidence = cS;
                    rms = rS;
                    voiced = 1;
                }
            } else {
                cand = f0S;
                confidence = cS;
                rms = rS;
                voiced = 1;
            }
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

        /* WP-86: Hochton-/Pfeif-Pfad, ausschliesslich bei Pitch Max > 1200 Hz.
         * Bei fMaxHz <= 1200 Hz laeuft hier kein Code; der 12-kHz-Pfad bleibt
         * bit-identisch. Die Auswahl wirkt auf den rohen Kandidaten VOR dem
         * Nutzer-Gate und vor Oktav-/Median-/Glaettungsstufe. */
        if (hi > PL_F_MAX_HZ
            && d->highRing != NULL && d->highWork != NULL
            && d->fftHigh != NULL && d->highDiff != NULL
            && d->highCmndf != NULL && d->highPowSpec != NULL
            && d->highCount >= (long long)d->highBufLen)
        {
            int iH;
            const long long startH = d->highCount - (long long)d->highBufLen;
            int tauMinHighEff = d->tauMinHigh;
            double f0H = 0.0, cH = 0.0, rH = 0.0, subRatio = 1.0;
            const double gateVal = (double)PL_ATOMIC_LOAD_RLX(&d->gate);

            /* Ring linearisieren: highWork[0] = aeltestes, [...] = neuestes. */
            for (iH = 0; iH < d->highBufLen; iH++) {
                int idxH = (int)((startH + (long long)iH)
                                 % (long long)d->highBufLen);
                float vH = d->highRing[idxH];
                if (fabsf(vH) < 1e-20f)
                    vH = 0.0f;
                d->highWork[iH] = vH;
            }

            {
                int tHiH = (int)floor(d->fsHigh / (hi * 1.15));
                if (tHiH > tauMinHighEff)
                    tauMinHighEff = tHiH;
            }
            if (tauMinHighEff >= d->tauMaxHigh)
                tauMinHighEff = d->tauMaxHigh - 1;
            if (tauMinHighEff < 1)
                tauMinHighEff = 1;

            pl_analyse_high(d, d->highWork, d->winHigh,
                            tauMinHighEff, d->tauMaxHigh,
                            &f0H, &cH, &rH, &subRatio);

            if ((cH >= gateVal)
                && (rH >= rmsGate)
                && isfinite(f0H)
                && (f0H >= PL_F_HIGH_MIN_HZ)
                && (f0H <= hi * 1.1)
                && (f0H <= 0.45 * d->fsHigh)
                && (subRatio < 0.15))
            {
                int takeHigh = 0;
                if (!voiced) {
                    int candHigh = 0;
                    /* Strenge Pfeif-Reinheit: echte Pfeiftoene liegen bei
                     * cH 0,95..0,99 und praktisch ohne Neben-Energie. */
                    if ((f0H > PL_F_MAX_HZ && subRatio < 0.10 && cH >= 0.88)
                        || (subRatio < 0.08 && cH >= 0.90))
                        candHigh = 1;
                    /* Leise Atem-/Mundraum-Resonanz direkt nach lauterem
                     * Gesang ist kein neuer Pfeifton. */
                    if (candHigh && d->rmsSlow > 0.0
                        && rH < 0.08 * d->rmsSlow)
                        candHigh = 0;
                    if (candHigh) {
                        const int fromLowVoice = d->stableValid
                                               && d->stableF0 < 450.0
                                               && f0H > d->stableF0 * 2.5;
                        if (fromLowVoice) {
                            /* 2 Frames (~10,7 ms) bestaetigen, damit ein
                             * leiser Atem-Tail nicht sofort 3,5 Oktaven hoch
                             * schiesst; auf Frame 1 bleibt takeHigh = 0 und
                             * highPending bleibt fuer den naechsten Frame
                             * stehen. */
                            if (++d->highPending >= 2)
                                takeHigh = 1;
                        } else {
                            d->highPending = 0;
                            takeHigh = 1;
                        }
                    } else {
                        d->highPending = 0;
                    }
                } else if (f0H > PL_F_MAX_HZ * 0.95) {
                    d->highPending = 0;
                    if (subRatio < 0.08 && cH >= 0.88)
                        takeHigh = 1;
                } else if (f0H > cand * 1.80) {
                    d->highPending = 0;
                    /* Der tiefere 12-kHz-Kandidat ist bei < 6 % Energie
                     * unterhalb 0,72*f0H physikalisch eine falsche
                     * Subharmonische (C6 -> C5 bei halbzahliger Periode).
                     * WP-93: Ein bereits sicher getroffener 12-kHz-Vokal
                     * (Konfidenz 0,95..0,998) darf dafuer nicht durch einen
                     * hoeheren Kandidaten ersetzt werden; echte Aliase haben
                     * praktisch keine Energie unter 0,72*f0H (< 2,5 %). */
                    {
                        const int genuineAlias =
                            (subRatio < 0.025 && cH >= 0.90)
                            || (confidence < 0.90 && subRatio < 0.06
                                && cH >= 0.88);
                        /* Pfeif-Ausklang: der Hochton-Pfad haelt den bereits
                         * getrackten Ton, waehrend der 12-kHz-Pfad noch die
                         * f0/2-Alias meldet. */
                        const int whistleTail = d->stableValid
                            && d->stableF0 > PL_F_MAX_HZ * 0.95
                            && fabs(12.0 * pl_log2(f0H / d->stableF0)) < 3.0
                            && cH >= 0.78 && subRatio < 0.18;
                        if (genuineAlias || whistleTail)
                            takeHigh = 1;
                    }
                } else {
                    d->highPending = 0;
                }
                /* Leise Atem-/Mundraum-Resonanz direkt nach lauterem Gesang
                 * auch dann verwerfen, wenn der 12-kHz-Pfad noch kurz voiced
                 * ist (Fix 1 kann sonst im voiced-Zweig zuschlagen). */
                if (takeHigh && d->rmsSlow > 0.0
                    && rH < 0.08 * d->rmsSlow) {
                    takeHigh = 0;
                    d->highPending = 0;
                }
                if (takeHigh) {
                    cand = f0H;
                    confidence = cH;
                    rms = rH;
                    voiced = 1;
                    d->highPending = 0;
                }
            } else {
                d->highPending = 0;
            }
        }

        /* WP-62-Rest: Nutzer-Suchbereich. Ein Kandidat ausserhalb [minHz, maxHz]
         * gilt als unvoiced (letzter gueltiger Wert wird gehalten), statt auf die
         * Grenze geklemmt zu werden. */
        if (voiced) {
            /* WP-93b: Fry-Subharmonik unter Pitch Min ist kein unvoiced.
             * Traegt der m-fache Wert die Energie (Fry) oder liegt er auf der
             * stabilen Tonhoehe, wird der Kandidat angehoben. Ein echter
             * 50-Hz-Ton/Saegezahn (H1/H2 ~ 1..2) bleibt unvoiced. */
            if (!isBass && lo > 0.0 && cand < lo) {
                const int gNMin = fromShortOnly ? d->win : d->winLong;
                const float* wG = fromShortOnly
                    ? (d->work + (d->bufLen - d->win))
                    : ((algo == PL_DETECT_ALGO_YIN)
                           ? d->work
                           : (d->work + (d->bufLen - d->winLong)));
                int m, rescued = 0;
                for (m = 2; m <= 4 && !rescued; m++) {
                    const double fUp = cand * (double)m;
                    if (fUp < lo || (hi > 0.0 && fUp > hi))
                        continue;
                    {
                        const double magF1 = pl_goertzel_mag(wG, gNMin,
                                                             d->fsDec, cand);
                        const double magFm = pl_goertzel_mag(wG, gNMin,
                                                             d->fsDec, fUp);
                        int take = (magF1 < PL_FRY_MAG_RATIO
                                            * (magFm + 1.0e-12));
                        if (!take && d->stableValid && haveLong) {
                            const int tauUp = (int)(d->fsDec / fUp + 0.5);
                            if (tauUp >= d->tauMin && tauUp <= d->tauMaxLong
                                && fabs(12.0 * pl_log2(fUp / d->stableF0)) < 4.5
                                && d->cmndf[tauUp] < 0.40)
                                take = 1;
                        }
                        if (take) {
                            cand = fUp;
                            d->octPending = 0;
                            rescued = 1;
                        }
                    }
                }
            }
            if ((lo > 0.0 && cand < lo) || (hi > 0.0 && cand > hi))
                voiced = 0;
        }

        /* WP-93b: zustandslose Fry-Rettung bei tiefen Attack-/Halte-
         * Kandidaten (< 105 Hz). Ein echter Bass/Vokal traegt seinen Grundton
         * (H1/H2 > 0.41, oddR > 0.82); Fry hat fast nur den Oberton. */
        if (!isBass && voiced && cand < 105.0) {
            const int gN = fromShortOnly ? d->win : d->winLong;
            const float* wG = fromShortOnly
                ? (d->work + (d->bufLen - d->win))
                : ((algo == PL_DETECT_ALGO_YIN)
                       ? d->work
                       : (d->work + (d->bufLen - d->winLong)));
            const double H1 = pl_goertzel_mag(wG, gN, d->fsDec, cand);
            const double H2 = pl_goertzel_mag(wG, gN, d->fsDec,
                                              2.0 * cand);
            const double H3 = pl_goertzel_mag(wG, gN, d->fsDec,
                                              3.0 * cand);
            const double h1h2 = H1 / (H2 + 1.0e-12);
            const double oddR = hypot(H1, H3) / (H2 + 1.0e-12);
            if (h1h2 < 0.35 && oddR < 0.72) {
                double fUp = 0.0;
                if (cand < 65.0 && H3 > H2 && 3.0 * cand <= hi
                    && (lo <= 0.0 || 3.0 * cand >= lo))
                    fUp = 3.0 * cand;
                else if (2.0 * cand <= hi && (lo <= 0.0 || 2.0 * cand >= lo))
                    fUp = 2.0 * cand;
                if (fUp > 0.0) {
                    cand = fUp;
                    d->octPending = 0;
                }
            }
        }

        /* WP-115: Fast unvoiced sibilant cutoff. If the newest full-rate hop is
         * overwhelmingly high-frequency unvoiced fricative noise, drop voiced
         * immediately instead of waiting 80-117 ms for the stale vowel to scroll
         * out of the decimated window. Thresholds (0.88 / 0.38 / 0.30) stay
         * strictly above narrowband 5-kHz UB1 test noise (zcr ~ 0.264) and well
         * above bright sung vowels (hfR <= 0.78, zcr <= 0.17); disabled for Bass
         * profile and whistle range (hi > PL_F_MAX_HZ). */
        if (voiced && !isBass && hi <= PL_F_MAX_HZ && d->sibValid) {
            const float srScale = 48000.0f
                                / (float)((d->fs > 0.0) ? d->fs : 48000.0);
            if (d->sibHfRatio > 0.88f && d->sibLfRatio < 0.38f
                && d->sibZcr > 0.30f * srScale) {
                voiced = 0;
                confidence = 0.0;
            }
        }
    }

    d->last.confidence = (float)confidence;
    d->last.rms = (float)rms;

    if (voiced) {
        double dt = (double)d->hop / d->fsDec;
        double alphaRms = 1.0 - exp(-dt / 0.060);
        double alpha, alphaFast;
        double medianLog;
        /* Fast-Attack: erster stimmhafter Frame nach einer unvoiced-Phase oder
         * ein echter Pluck-Onset im Legato (RMS-Sprung >= 1.85x + Tonhoehensprung).
         * Median- und Oktav-Historie werden zurueckgesetzt und der Wert ohne
         * Kontinuitaets-/Glaettungsverzoegerung uebernommen. */
        int rising = !d->prevVoiced;
        int pluckOnset = 0;

        /* WP-93: Kurze unvoiced-Luecken (1..6 Frames, ~32 ms durch Atem oder
         * einen Konsonanten) sind kein Phrasenende. Der Zustand (stabile f0,
         * Median-Historie) bleibt lebendig, und es wird kein Onset gesetzt,
         * damit die Oktav-Sicherung der Engine nicht umgangen wird. */
        if (rising && d->stableValid && d->unvoicedRun < 6)
            rising = 0;

        if (!rising && d->stableValid && d->rmsSlow > 0.0) {
            double rmsRatio = rmsShort / d->rmsSlow;
            double jumpSemis = fabs(12.0 * pl_log2(cand / d->stableF0));
            if (rmsRatio >= 1.85
                && rmsShort >= 4.0 * rmsGate
                && jumpSemis >= 0.8
                && confidence >= 0.80) {
                pluckOnset = 1;
            }
        }

        if (d->rmsSlow <= 0.0 || rising || pluckOnset)
            d->rmsSlow = rmsShort;
        else
            d->rmsSlow += alphaRms * (rmsShort - d->rmsSlow);

        if (rising || pluckOnset) {
            d->octPending = 0;
            d->medPos = 0;
            d->medCount = 0;
            d->stableValid = 0;
        }
        d->last.onset = (rising || pluckOnset) ? 1 : 0;

        /* WP-93: Kuenstlerischer Vocal Fry (Periodenverdopplung) auf einem
         * gehaltenen Ton. Der scheinbar eine Oktave tiefere Kandidat hat kaum
         * Energie auf seiner eigenen Grundfrequenz (H1/H2 < 0.42), waehrend
         * ein echter Oktavschritt oder eine tiefe Bass-Note den Grundton
         * deutlich traegt (H1/H2 > 1.5). Der Fry wird daher auf der
         * gesungenen Tonhoehe gehalten statt als Notenwechsel verbucht.
         * WP-93b: gilt fuer 25..120 Hz und -1/-2/-3 Oktaven (Vocal Fry kann
         * die Periode verdoppeln, verdreifachen oder vervierfachen); unter
         * 100 Hz wird das lange Fenster fuer saubere Bins benutzt. */
        if (!isBass && d->stableValid) {
            const double rmsRatioFry = (d->rmsSlow > 0.0)
                                     ? (rmsShort / d->rmsSlow) : 0.0;
            if (cand >= PL_F_MIN_HZ * 0.9 && rmsRatioFry < 1.5) {
                const double jumpCents = 1200.0 * pl_log2(cand / d->stableF0);
                int fryM = 0;
                if (jumpCents > -1450.0 && jumpCents < -950.0)
                    fryM = 2;
                else if (jumpCents > -2100.0 && jumpCents < -1700.0)
                    fryM = 3;
                else if (jumpCents > -2600.0 && jumpCents < -2200.0)
                    fryM = 4;
                if (fryM != 0) {
                    /* WP-95 Part A: frisches kurzes Fenster, wenn der
                     * Kandidat nur aus dem kurzen Pfad stammt; sonst wie
                     * WP-93b das tiefe lange Fenster. */
                    const int useShortH = fromShortOnly || (cand >= 100.0);
                    const int gn = useShortH ? d->win : d->winLong;
                    const float* gx = useShortH
                        ? (d->work + (d->bufLen - d->win))
                        : ((algo == PL_DETECT_ALGO_YIN)
                               ? d->work
                               : (d->work + (d->bufLen - d->winLong)));
                    const double magF1 = pl_goertzel_mag(gx, gn, d->fsDec, cand);
                    const double magFm = pl_goertzel_mag(gx, gn, d->fsDec,
                                                         cand * (double)fryM);
                    if (magF1 < PL_FRY_MAG_RATIO * (magFm + 1.0e-12)) {
                        cand *= (double)fryM;
                        d->octPending = 0;
                    }
                }
            }
        }

        /* WP-95 Bass: Saitendaempfung. Bricht der Pegel ohne frischen Pluck
         * scharf ein (< 0.55x der 60-ms-Huellkurve), duerfen weder
         * Flageolett-Obertoene (+12/+19/+24 st) noch ausduennende Tails
         * (-12 st) die Tonhoehe uebernehmen. Echte Oktavwechsel bei vollem
         * Pegel (rmsShort/rmsSlow ~ 0.9..1.1) laufen ungehindert durch. */
        if (isBass && d->stableValid && !pluckOnset && d->rmsSlow > 0.0
            && rmsShort < 0.55 * d->rmsSlow) {
            const double rJump = cand / d->stableF0;
            if (rJump > 1.85 || rJump < 0.55) {
                cand = d->stableF0;
                d->octPending = 0;
            }
        }

        /* Oktav-Kontinuitaetspruefung (WP-93 erweitert): ein Sprung auf das
         * Zwei-, Drei- oder Vierfache (bzw. den Kehrwert) wird 4 bzw. 5 Frames
         * (~21..27 ms) gehalten, sofern er nicht als Legato-Plick bestaetigt ist.
         * Das faengt Oktav- und Duodezim-Fehllocks auf Konsonanten und
         * Ausklang-Tails ab; ein echter Notenwechsel setzt sich danach durch
         * und uebernimmt den Glaettungszustand (keine Oszillation). */
        if (d->stableValid) {
            const double ratio = cand / d->stableF0;
            const double inv   = (ratio > 1.0e-9) ? (1.0 / ratio) : 0.0;
            int mult = 0;
            if (ratio > 1.9 && ratio < 2.1)         mult = 2;
            else if (ratio > 2.7 && ratio < 3.3)    mult = 3;
            else if (ratio > 3.6 && ratio < 4.4)    mult = 4;
            else if (inv > 1.9 && inv < 2.1)        mult = -2;
            else if (inv > 2.7 && inv < 3.3)        mult = -3;
            else if (inv > 3.6 && inv < 4.4)        mult = -4;

            if (mult != 0 && !pluckOnset) {
                /* Reine Oktaven brauchen 4 Frames (~21 ms); Duodezim- und
                 * Doppeloktav-Spruenge 5 Frames, damit ein echter Oktav-
                 * wechsel (220 -> 440 Hz) unter 80 ms bleibt. */
                const int needFrames = (mult == 2 || mult == -2) ? 4 : 5;
                if (++d->octPending < needFrames) {
                    if (mult > 0) cand /= (double)mult;
                    else          cand *= (double)(-mult);
                } else {
                    /* Neuer Tonhoehenbereich nach 4 bzw. 5 Frames bestaetigt. */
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
        double dt = (double)d->hop / d->fsDec;
        double alphaRms = 1.0 - exp(-dt / 0.060);
        d->rmsSlow += alphaRms * (rmsShort - d->rmsSlow);
        if (d->rmsSlow < 1e-20)
            d->rmsSlow = 0.0;
        d->last.onset = 0;
        d->last.f0 = 0.0f;
        d->last.f0Fast = 0.0f;
        d->last.voiced = 0;
        d->last.midiNote = -1;
        d->last.cents = 0.0f;
        /* Glaettungszustand bleibt erhalten (fuer Kontinuitaet nach Pause). */
    }

    /* Voiced-Zustand fuer die Fast-Attack-Erkennung im naechsten Frame. */
    d->prevVoiced = voiced;
    if (voiced)
        d->unvoicedRun = 0;
    else if (d->unvoicedRun < 1000000)
        d->unvoicedRun++;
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
        || d->fftUltra == NULL
        || d->fftBufA == NULL || d->fftBufB == NULL || d->fftSpecA == NULL
        || d->fftSpecB == NULL || d->prefixSq == NULL)
        return 0;

    /* Pitch-Max-gekoppelten Analyse-Tiefpass pro Block aktualisieren.
     * WP-93: Der 12-kHz-Pfad erkennt nie oberhalb PL_F_MAX_HZ. Ein weiter
     * geoeffneter Tiefpass liesse nur 2,6..5-kHz-Obertoene durch und
     * verstaerkt Halbsample-Rasterfehler (z.B. 330 Hz -> 164 Hz). Bei
     * maxHz <= 1200 ist die Kappung bit-identisch zum Bestand. */
    {
        float loTmp, curMax;
        pl_pd_load_range(d, &loTmp, &curMax);
        (void)loTmp;
        if (curMax > (float)PL_F_MAX_HZ)
            curMax = (float)PL_F_MAX_HZ;
        if (fabsf(curMax - d->lpfLastMaxHz) > 0.5f)
            pl_update_analysis_lpf(d, curMax);
    }

    for (i = 0; i < nSamples; i++) {
        float x = mono[i];
        float y;

        if (!isfinite(x))
            x = 0.0f;

        y = pl_fir_step(d, x);

        {
            const float yhSib = d->sibHpB0 * (x - d->sibHpX1) + d->sibHpA1 * d->sibHpY1;
            d->sibHpX1 = x;
            d->sibHpY1 = (fabsf(yhSib) < 1.0e-20f) ? 0.0f : yhSib;
            d->sibLpY1 += d->sibLpA * (x - d->sibLpY1);
            if (fabsf(d->sibLpY1) < 1.0e-20f)
                d->sibLpY1 = 0.0f;
            d->sibSumFull += (double)x * (double)x;
            d->sibSumHf   += (double)d->sibHpY1 * (double)d->sibHpY1;
            d->sibSumLf   += (double)d->sibLpY1 * (double)d->sibLpY1;
            if ((x >= 0.0f) != (d->sibPrevX >= 0.0f))
                d->sibCross++;
            d->sibPrevX = x;
            d->sibCount++;
        }

        /* WP-86: hochabgetasteten Hochton-Pfad (~44,1..48 kHz) kontinuierlich
         * fuettern, damit ein Live-Anheben von 1200 auf 4000 Hz sofort greift.
         * Der 12-kHz-Pfad oben bleibt unberuehrt (eigene Puffer/Zustaende). */
        if (d->highRing != NULL) {
            double xh = (double)x;
            int storeHigh = 0;
            if (d->decimHigh <= 1) {
                storeHigh = 1;
            } else if (d->highFirTaps > 1) {
                /* C3: Anti-Aliasing-FIR statt roher Boxcar-Mittelung. */
                const int hTaps = d->highFirTaps;
                float yf = 0.0f;
                int k;
                d->highFirHist[d->highFirPos] = x;
                for (k = 0; k < hTaps; ++k) {
                    int idx = d->highFirPos - k;
                    if (idx < 0)
                        idx += hTaps;
                    yf += d->highFirCoef[k] * d->highFirHist[idx];
                }
                d->highFirPos = (d->highFirPos + 1) % hTaps;
                if (++d->highDecPhase >= d->decimHigh) {
                    xh = (double)yf;
                    d->highDecPhase = 0;
                    storeHigh = 1;
                }
            } else {
                d->highDecAcc += xh;
                if (++d->highDecPhase >= d->decimHigh) {
                    xh = d->highDecAcc / (double)d->decimHigh;
                    d->highDecAcc = 0.0;
                    d->highDecPhase = 0;
                    storeHigh = 1;
                }
            }
            if (storeHigh) {
                double yh = d->hpfHighB0 * xh + d->hpfHighZ1;
                d->hpfHighZ1 = d->hpfHighB1 * xh - d->hpfHighA1 * yh
                             + d->hpfHighZ2;
                d->hpfHighZ2 = d->hpfHighB2 * xh - d->hpfHighA2 * yh;
                if (fabs(d->hpfHighZ1) < 1e-20) d->hpfHighZ1 = 0.0;
                if (fabs(d->hpfHighZ2) < 1e-20) d->hpfHighZ2 = 0.0;
                {
                    float vh = (float)yh;
                    if (!isfinite(vh) || fabsf(vh) < 1e-20f)
                        vh = 0.0f;
                    d->highRing[(int)(d->highCount
                                      % (long long)d->highBufLen)] = vh;
                    d->highCount++;
                }
            }
        }

        if (++d->decPhase >= d->decim) {
            double xd, yh, yl;
            int s;
            d->decPhase = 0;

            /* 18 Hz HPF + 4.-Ord. Pitch-Max-LPF nur auf der dezimierten Analysekopie. */
            xd = (double)y;
            yh = d->hpfB0 * xd + d->hpfZ1;
            d->hpfZ1 = d->hpfB1 * xd - d->hpfA1 * yh + d->hpfZ2;
            d->hpfZ2 = d->hpfB2 * xd - d->hpfA2 * yh;
            if (fabs(d->hpfZ1) < 1e-20) d->hpfZ1 = 0.0;
            if (fabs(d->hpfZ2) < 1e-20) d->hpfZ2 = 0.0;

            yl = yh;
            for (s = 0; s < 2; s++) {
                double ys = d->lpfB0[s] * yl + d->lpfZ1[s];
                d->lpfZ1[s] = d->lpfB1[s] * yl - d->lpfA1[s] * ys + d->lpfZ2[s];
                d->lpfZ2[s] = d->lpfB2[s] * yl - d->lpfA2[s] * ys;
                if (fabs(d->lpfZ1[s]) < 1e-20) d->lpfZ1[s] = 0.0;
                if (fabs(d->lpfZ2[s]) < 1e-20) d->lpfZ2[s] = 0.0;
                yl = ys;
            }

            y = (float)yl;
            if (!isfinite(y) || fabsf(y) < 1e-20f)
                y = 0.0f;

            d->ring[(int)(d->decCount % (long long)d->bufLen)] = y;
            d->decCount++;

            if (d->decCount >= (long long)d->bufLen
                && (d->decCount - d->lastAnalysis) >= (long long)d->hop) {
                if (d->sibCount > 0) {
                    const double fullR = sqrt(d->sibSumFull / (double)d->sibCount);
                    d->sibHfRatio = (float)(sqrt(d->sibSumHf / (double)d->sibCount) / (fullR + 1.0e-9));
                    d->sibLfRatio = (float)(sqrt(d->sibSumLf / (double)d->sibCount) / (fullR + 1.0e-9));
                    d->sibZcr     = (float)d->sibCross / (float)d->sibCount;
                    d->sibValid   = (fullR > 0.002);
                    d->sibSumFull = 0.0;
                    d->sibSumHf   = 0.0;
                    d->sibSumLf   = 0.0;
                    d->sibCross   = 0;
                    d->sibCount   = 0;
                }
                d->lastAnalysis = d->decCount;
                pl_analyse_frame(d);
                produced++;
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
