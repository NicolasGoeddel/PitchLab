/*
 * PitchLab - PSOLA-Motor (WP-48a/48b/48c/48d): Streaming-Voice mit fester
 * Zeitbasis.
 *
 * Reines C11, keine Host-Abhaengigkeit. Details, Grenzen und die API stehen im
 * Dateikopf von pl_psola.h.
 *
 * WARUM DIESE FASSUNG (WP-48d, nach Nutzertest)
 *   Die erste Fassung hat die Analyseposition einfach mit der Eingangsperiode
 *   weitergezaehlt und den Abstand zum Schreibzeiger per "Korn wiederholen"
 *   bzw. "Korn ueberspringen" nachgejagt. Das erzeugte drei Fehlerbilder:
 *     - Bei Faktor < 1 lief der Abstand weg, die Ausgabe verstummte.
 *     - Bei Faktor > 1 stand der Anschlag viel zu frueh (77 statt 738 Samples);
 *       die gemeldete Latenz stimmte nicht mehr (falsche Host-Kompensation).
 *     - Die Korrektur sprang um eine ganze Periode und war als Knacken hoerbar.
 *
 *   Jetzt gilt eine feste Zeitbasis: Zu jeder Syntheseposition gehoert genau
 *   eine Soll-Analyseposition (synthPos - Nominal-Latenz). Diese wird auf das
 *   Periodenraster der Eingabe gelegt (Vielfache der erkannten Periode ab einem
 *   Anker). Damit
 *     - bleibt die Latenz konstant (Abweichung hoechstens eine halbe Periode),
 *     - sind benachbarte Koerner phasengleich (kein Ausloeschen, korrekte
 *       Tonhoehe),
 *     - gibt es keine Drift und damit kein Verstummen,
 *     - entstehen keine Spruenge mehr, die als Knacken hoerbar waeren.
 *
 *   Der Faktor steckt im Korn: gelesen wird ein Fenster von zwei Perioden,
 *   geschrieben wird es auf zwei Syntheseperioden (Periode / Faktor).
 */

#include "pl_psola.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_PSOLA_PI            ( 3.14159265358979323846 )
#define PL_PSOLA_SANITIZE      ( 1.0e-20f )
#define PL_PSOLA_FACTOR_TAU_MS ( 10.0 )
/* WP-48f: 60 ms. Ohne Totband muss die Glaettung das Frame-Rauschen des
 * Detektors daempfen und soll dem Vibrato (4 Hz) noch folgen. */
#define PL_PSOLA_PERIOD_TAU_MS ( 60.0 )
/* Ueberblendung zwischen Korn-Synthese und latenzrichtigem Rohsignal
 * (bei Faktor 1 gibt es nichts zu verschieben). */
#define PL_PSOLA_PASS_TAU_MS   ( 2.0 )
/* Einblender nach einem Voice-Start: verhindert den Startklick, wenn die
 * Stimme waehrend laufenden Materials einsetzt. */
#define PL_PSOLA_FADE_MS       ( 5.0 )
/* WP-48f: Kein Totband mehr. 8 % sind mehr als ein Halbton; eine menschliche
 * Stimme schwankt beim Halten aber nur 1-3 %. Das Totband fror die Periode
 * auf dem Wert aus dem Einschwingen ein (gemessen -50 ct Offset bei Faktor
 * 2.0). Stattdessen glaettet 60 ms plus Median-5 das Frame-Rauschen weg. */
#define PL_PSOLA_PERIOD_HYST   ( 0.0 )
/* |f-1| unter dieser Schwelle: Durchreichen statt Korn. */
#define PL_PSOLA_UNITY_EPS     ( 1.0e-3 )

struct PL_PsolaVoice {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    maxPeriod;
    int    maxGrain;
    int    targetDelay;
    int    inRingLen;
    int    outRingLen;

    float* inRing[2];
    float* outAcc[2];
    float* wsum;

    long long writeAbs;      /* naechste Schreibposition (Eingang)          */
    long long readAbs;       /* naechste Ausgabeposition                    */
    double    analysisPos;   /* Analyse-Marke (Eingangszeit), Periodenraster */
    double    synthPos;      /* Synthese-Marke (Ausgabeposition)            */

    double periodTarget;     /* Wunsch-Periode des Blocks (0 = unvoiced)    */
    double periodCur;        /* geglaettete Periode                         */
    double lastPeriod;       /* letzte gueltige Periode                     */
    /* WP-48f: Median-5 ueber die letzten Blockwerte - unterdrueckt einzelne
     * Ausreisser des Detektors, laesst Trends (Glissando, Vibrato) stehen. */
    double perHist[5];
    int    perPos;
    int    perCount;
    double periodAnchor;     /* Anker des Periodenrasters (bleibt stehen)   */
    int    anchorValid;      /* 0 = Anker noch nicht gesetzt                */

    double factorTarget;
    double factorCur;

    double factorCoef;
    double periodCoef;
    int    prepared;

    double passMix;          /* 0 = Korn, 1 = Rohsignal                     */
    double passCoef;         /* Rampen-Koeffizient pro Sample               */
    double fadeGain;         /* Einblender nach Reset                       */
    double fadeCoef;
    int    fresh;            /* 1 = erster Block nach Reset                 */
};

int pl_psola_nominal_latency(double sampleRate)
{
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    return 2 * (int)(sampleRate / PL_PSOLA_REF_HZ + 0.5);
}

static int psola_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int psola_ring_index(long long pos, int len)
{
    long long m;
    if (len <= 0)
        return 0;
    m = pos % (long long)len;
    if (m < 0)
        m += (long long)len;
    return (int)m;
}

static float psola_sanitize(float x)
{
    if (!isfinite(x))
        return 0.0f;
    if (fabsf(x) < PL_PSOLA_SANITIZE)
        return 0.0f;
    return x;
}

/* Puffer fuer die aktuellen Dimensionen freigeben und neu belegen. Nur
 * Control-Thread (create/prepare); im Audio-Pfad wird nie allokiert. */
static int psola_alloc(PL_PsolaVoice* v, int nChannels, double sampleRate,
                       int maxBlock)
{
    int ch;
    int totalIn, totalOut;

    if (v == NULL)
        return -1;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    nChannels = psola_clamp_int(nChannels, 1, 2);
    maxBlock  = (maxBlock > 0) ? maxBlock : 128;

    for (ch = 0; ch < 2; ++ch) {
        free(v->inRing[ch]);
        free(v->outAcc[ch]);
        v->inRing[ch] = NULL;
        v->outAcc[ch] = NULL;
    }
    free(v->wsum);
    v->wsum = NULL;

    v->sampleRate = sampleRate;
    v->nChannels  = nChannels;
    v->maxBlock   = maxBlock;
    v->maxPeriod  = (int)(sampleRate / PL_PSOLA_MIN_HZ + 0.5);
    if (v->maxPeriod < 4)
        v->maxPeriod = 4;
    /* Groesstes Korn: 2 * (Periode / min. Faktor) = 8 Perioden. */
    v->maxGrain   = 8 * v->maxPeriod + 8;
    v->targetDelay = pl_psola_nominal_latency(sampleRate);
    if (v->targetDelay < v->maxBlock + 2)
        v->targetDelay = v->maxBlock + 2;

    v->inRingLen  = v->targetDelay + v->maxGrain + 2 * v->maxBlock + 8;
    v->outRingLen = v->maxGrain + 2 * v->maxBlock + 8;

    totalIn  = v->inRingLen;
    totalOut = v->outRingLen;

    for (ch = 0; ch < nChannels; ++ch) {
        v->inRing[ch] = (float*)calloc((size_t)totalIn, sizeof(float));
        v->outAcc[ch] = (float*)calloc((size_t)totalOut, sizeof(float));
        if (v->inRing[ch] == NULL || v->outAcc[ch] == NULL) {
            for (ch = 0; ch < 2; ++ch) {
                free(v->inRing[ch]);
                free(v->outAcc[ch]);
                v->inRing[ch] = NULL;
                v->outAcc[ch] = NULL;
            }
            free(v->wsum);
            v->wsum = NULL;
            v->prepared = 0;
            return -1;
        }
    }
    v->wsum = (float*)calloc((size_t)totalOut, sizeof(float));
    if (v->wsum == NULL) {
        for (ch = 0; ch < 2; ++ch) {
            free(v->inRing[ch]);
            free(v->outAcc[ch]);
            v->inRing[ch] = NULL;
            v->outAcc[ch] = NULL;
        }
        v->prepared = 0;
        return -1;
    }

    v->factorCoef = 1.0 - exp(-1.0 / (PL_PSOLA_FACTOR_TAU_MS * 0.001
                                      * sampleRate));
    v->periodCoef = 1.0 - exp(-1.0 / (PL_PSOLA_PERIOD_TAU_MS * 0.001
                                      * sampleRate));
    v->passCoef = 1.0 - exp(-1.0 / (PL_PSOLA_PASS_TAU_MS * 0.001 * sampleRate));
    v->fadeCoef = 1.0 - exp(-1.0 / (PL_PSOLA_FADE_MS * 0.001 * sampleRate));
    v->prepared = 1;
    pl_psola_voice_reset(v);
    return 0;
}

PL_PsolaVoice* pl_psola_voice_create(int nChannels, double sampleRate,
                                     int maxBlock)
{
    PL_PsolaVoice* v = (PL_PsolaVoice*)calloc(1, sizeof(*v));
    if (v == NULL)
        return NULL;
    if (psola_alloc(v, nChannels, sampleRate, maxBlock) != 0) {
        free(v);
        return NULL;
    }
    return v;
}

void pl_psola_voice_destroy(PL_PsolaVoice** v)
{
    int ch;
    if (v == NULL || *v == NULL)
        return;
    for (ch = 0; ch < 2; ++ch) {
        free((*v)->inRing[ch]);
        free((*v)->outAcc[ch]);
    }
    free((*v)->wsum);
    free(*v);
    *v = NULL;
}

void pl_psola_voice_reset(PL_PsolaVoice* v)
{
    int ch;
    if (v == NULL || !v->prepared)
        return;
    for (ch = 0; ch < v->nChannels; ++ch) {
        memset(v->inRing[ch], 0, (size_t)v->inRingLen * sizeof(float));
        memset(v->outAcc[ch], 0, (size_t)v->outRingLen * sizeof(float));
    }
    memset(v->wsum, 0, (size_t)v->outRingLen * sizeof(float));

    v->writeAbs     = 0;
    v->readAbs      = 0;
    v->analysisPos  = 0.0;
    /* Die erste Ausgabeprobe ist Ausgabeindex 0; ihre Analyseposition liegt
     * genau eine Nominal-Latenz davor (noch vor dem Puffer, also Stille).
     * Frueher stand hier targetDelay - dadurch war das erste Korn nicht
     * zentriert und der Anschlag kam zu frueh. */
    v->synthPos     = 0.0;
    v->periodTarget = 0.0;
    v->periodCur    = 0.0;
    v->lastPeriod   = 0.0;
    v->perPos       = 0;
    v->perCount     = 0;
    v->periodAnchor = 0.0;
    v->anchorValid  = 0;
    v->factorTarget = 1.0;
    v->factorCur    = 1.0;
    v->passMix      = 0.0;
    v->fadeGain     = 0.0;
    v->fresh        = 1;
}

void pl_psola_voice_prepare(PL_PsolaVoice* v, double sampleRate,
                            int nChannels, int maxBlock)
{
    if (v == NULL)
        return;
    if (!v->prepared
        || v->nChannels != psola_clamp_int(nChannels, 1, 2)
        || v->maxBlock != ((maxBlock > 0) ? maxBlock : 128)
        || v->sampleRate != ((sampleRate > 0.0) ? sampleRate : 48000.0)) {
        (void)psola_alloc(v, nChannels, sampleRate, maxBlock);
    } else {
        pl_psola_voice_reset(v);
    }
}

int pl_psola_voice_latency(const PL_PsolaVoice* v)
{
    return (v != NULL) ? v->targetDelay : 0;
}

void pl_psola_voice_set_period(PL_PsolaVoice* v, float periodSamples)
{
    double p;
    if (v == NULL)
        return;
    if (!isfinite((double)periodSamples) || periodSamples <= 0.0f) {
        v->periodTarget = 0.0;
        return;
    }
    p = (double)periodSamples;
    if (p < v->sampleRate / PL_PSOLA_MAX_HZ)
        p = v->sampleRate / PL_PSOLA_MAX_HZ;
    if (p > (double)v->maxPeriod)
        p = (double)v->maxPeriod;
    v->periodTarget = p;
}

void pl_psola_voice_set_factor(PL_PsolaVoice* v, float factor)
{
    double f;
    if (v == NULL)
        return;
    f = isfinite((double)factor) ? (double)factor : 1.0;
    if (f < (double)PL_PSOLA_MIN_FACTOR)
        f = (double)PL_PSOLA_MIN_FACTOR;
    if (f > (double)PL_PSOLA_MAX_FACTOR)
        f = (double)PL_PSOLA_MAX_FACTOR;
    v->factorTarget = f;
}

float pl_psola_voice_smoothed_factor(const PL_PsolaVoice* v)
{
    return (v != NULL) ? (float)v->factorCur : 1.0f;
}

/* Ringwert an einer absoluten Position (0 ausserhalb des gueltigen Bereichs). */
static float psola_ring_at(const PL_PsolaVoice* v, int ch, long long pos)
{
    if (pos < v->writeAbs - (long long)v->inRingLen + 2)
        return 0.0f;
    if (pos > v->writeAbs - 1)
        return 0.0f;
    return v->inRing[ch][psola_ring_index(pos, v->inRingLen)];
}

/* Eingangswert an einer gebrochenen Position.
 *
 * WP-65: 4-Punkt-Catmull-Rom statt linearer Interpolation. Beim Up-Pitching
 * liest das Korn mit Schrittweite > 1; lineare Interpolation wirkt dabei als
 * schlechter Tiefpass, und die Obertoene falten sich als rauschartiges
 * Aliasing ins Band ("Wind durch eine Roehre"), das das Formantfilter
 * anschliessend in den Resonanzen verstaerkt. Catmull-Rom daempft das mit
 * vier Stuetzstellen (rund 10 Multiplikationen).
 *
 * Overshoot-Schutz: Catmull-Rom kann zwischen Stuetzstellen ueberschwingen.
 * Der Wert wird deshalb auf den Bereich der vier Stuetzstellen begrenzt.
 *
 * Ausserhalb des verfuegbaren Bereichs liefert die Funktion 0. */
static float psola_read_in(const PL_PsolaVoice* v, int ch, double a)
{
    long long lo, i0;
    double fr;
    float y0, y1, y2, y3;
    double a0, a1, a2, a3, val, mn, mx;

    if (v == NULL || ch < 0 || ch >= v->nChannels)
        return 0.0f;
    lo = v->writeAbs - (long long)v->inRingLen + 2;
    if (a < (double)lo)
        return 0.0f;
    if (a > (double)(v->writeAbs - 1))
        return 0.0f;

    i0 = (long long)floor(a);
    fr = a - (double)i0;

    y1 = psola_ring_at(v, ch, i0);
    y2 = psola_ring_at(v, ch, i0 + 1);
    y0 = psola_ring_at(v, ch, i0 - 1);
    y3 = psola_ring_at(v, ch, i0 + 2);

    a0 = -0.5 * (double)y0 + 1.5 * (double)y1 - 1.5 * (double)y2
       + 0.5 * (double)y3;
    a1 =        (double)y0 - 2.5 * (double)y1 + 2.0 * (double)y2
       - 0.5 * (double)y3;
    a2 = -0.5 * (double)y0 + 0.5 * (double)y2;
    a3 =        (double)y1;
    val = ((a0 * fr + a1) * fr + a2) * fr + a3;

    mn = mx = (double)y0;
    if ((double)y1 < mn) mn = (double)y1;
    if ((double)y1 > mx) mx = (double)y1;
    if ((double)y2 < mn) mn = (double)y2;
    if ((double)y2 > mx) mx = (double)y2;
    if ((double)y3 < mn) mn = (double)y3;
    if ((double)y3 > mx) mx = (double)y3;
    if (val < mn) val = mn;
    if (val > mx) val = mx;

    if (!isfinite(val))
        return 0.0f;
    return (float)val;
}

/* Periode fuer den aktuellen Schritt. Bei unvoiced wird die letzte gueltige
 * Periode fortgefuehrt, damit das Korn-Raster zusammenhaelt. */
static double psola_effective_period(const PL_PsolaVoice* v)
{
    double p;
    if (v->periodTarget > 0.0)
        p = (v->periodCur > 0.0) ? v->periodCur : v->periodTarget;
    else
        p = (v->lastPeriod > 0.0) ? v->lastPeriod
                                  : 0.5 * (double)v->targetDelay;
    if (p < v->sampleRate / PL_PSOLA_MAX_HZ)
        p = v->sampleRate / PL_PSOLA_MAX_HZ;
    if (p > (double)v->maxPeriod)
        p = (double)v->maxPeriod;
    return p;
}

void pl_psola_voice_process(PL_PsolaVoice* v,
                            const float* const* in, float* const* out,
                            int nChannels, int nSamples)
{
    int ch, i;
    long long needOut;
    int guard = 0;
    const int maxGrains = (nSamples > 0) ? (3 * nSamples + 32) : 32;

    if (v == NULL || !v->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > v->maxBlock)
        nSamples = v->maxBlock;
    if (nChannels > v->nChannels)
        nChannels = v->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* 1. Eingang einschreiben (gesaeubert). */
    for (i = 0; i < nSamples; ++i) {
        for (ch = 0; ch < v->nChannels; ++ch) {
            const float* src = (in != NULL)
                ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                : NULL;
            const float raw = (src != NULL) ? src[i] : 0.0f;
            v->inRing[ch][psola_ring_index(v->writeAbs + i, v->inRingLen)]
                = psola_sanitize(raw);
        }
    }
    v->writeAbs += nSamples;

    /* 2. Periode und Faktor glaetten (einmal je Block). */
    {
        const double fCoef = 1.0 - exp(-(double)nSamples
            / (PL_PSOLA_FACTOR_TAU_MS * 0.001 * v->sampleRate));
        const double pCoef = 1.0 - exp(-(double)nSamples
            / (PL_PSOLA_PERIOD_TAU_MS * 0.001 * v->sampleRate));

        /* Erster Block nach Reset: Zielfaktor sofort, nicht von 1.0 einlaufen. */
        if (v->fresh) {
            v->factorCur = v->factorTarget;
            if (v->periodTarget > 0.0)
                v->periodCur = v->periodTarget;
            v->fresh = 0;
        }

        if (v->periodTarget > 0.0) {
            /* WP-48f: Median-5 als Ersatz fuer das Totband. */
            double med, sorted[5];
            int i2, j2;
            v->perHist[v->perPos] = v->periodTarget;
            v->perPos = (v->perPos + 1) % 5;
            if (v->perCount < 5)
                v->perCount++;
            for (i2 = 0; i2 < v->perCount; ++i2)
                sorted[i2] = v->perHist[i2];
            for (i2 = 1; i2 < v->perCount; ++i2) {
                const double key = sorted[i2];
                j2 = i2 - 1;
                while (j2 >= 0 && sorted[j2] > key) {
                    sorted[j2 + 1] = sorted[j2];
                    j2--;
                }
                sorted[j2 + 1] = key;
            }
            med = sorted[v->perCount / 2];

            if (v->periodCur <= 0.0) {
                v->periodCur = med;
            } else {
                v->periodCur += (med - v->periodCur) * pCoef;
            }
            v->lastPeriod = v->periodCur;
        } else if (v->lastPeriod > 0.0) {
            v->periodCur = v->lastPeriod;
        }

        /* Der Faktor folgt immer dem Ziel. Frueher ging er bei unvoiced auf 1
         * zurueck; das hoerte man als kurzen Original-Ton am Tonanfang
         * (Nutzerbefund Punkt 3). Ein Pitch-Shifter verschiebt das ganze
         * Signal, auch Zischlaute. */
        v->factorCur += (v->factorTarget - v->factorCur) * fCoef;
    }

    /* 3. Grain-Scheduler auf fester Zeitbasis.
     *
     * Zu jeder Syntheseposition synthPos gehoert die Soll-Analyseposition
     * synthPos - Latenz. Sie wird auf das Periodenraster (Anker + n*Periode)
     * gelegt. Dadurch ist der Abstand konstant, die Koerner sind phasengleich,
     * und es gibt keine Sprung-Korrektur. */
    needOut = v->readAbs + nSamples;
    for (;;) {
        const double p  = psola_effective_period(v);
        const double f  = v->factorCur;
        double ps = p / ((f > 0.0) ? f : 1.0);
        double targetA, aPos;
        int k0, k1, k;

        if (ps < 1.0)
            ps = 1.0;

        if (v->synthPos > (double)needOut + ps)
            break;                         /* genug Ausgabe vorbereitet     */
        if (guard++ > maxGrains)
            break;

        /* WP-48e: Analyseposition INKREMENTELL fuehren statt ueber einen Anker
         * neu auszurechnen. Ein fester Anker plus Neuverankerung bei jeder
         * Periodenaenderung warf die Position bei einem Glissando staendig um
         * und erzeugte Rasseln (gemessen: 5,9 % Huellvarianz, mit Tracker
         * 9,4 %). Jetzt: um genau eine Periode weiter (phasentreu) und dann in
         * GANZEN Perioden zur Sollposition ziehen.
         *
         * WICHTIG: aPos ist eine LOKALE Position. Sie wird erst nach dem
         * tatsaechlichen Schreiben eines Korns uebernommen - sonst wuerde sie
         * bei jedem Blockabbruch (Schleifenende) um eine Periode weiterdriften. */
        targetA = v->synthPos - (double)v->targetDelay;
        if (!v->anchorValid) {
            aPos = targetA;
        } else {
            aPos = v->analysisPos + p;
            aPos += floor((targetA - aPos) / p + 0.5) * p;
        }

        /* Verfügbarkeit: Das Korn braucht Eingang bis analysisPos + p. Bei
         * tiefen Tönen (Periode bis ~800 Samples) reicht die Nominal-Latenz
         * dafür nicht immer - dann wurde frueher abgebrochen und der Slot
         * blieb leer (Ausgabe exakt 0, hoerbar als Knacken, schlimmer je
         * tiefer der Ton). Statt zu warten wird die Analyseposition um ganze
         * Perioden zurueckgelegt: phasengleich, kein Loch; die Latenz waechst
         * in diesem Fall um bis zu eine Periode. */
        if (aPos + p + 2.0 > (double)v->writeAbs) {
            const double maxA = (double)v->writeAbs - p - 2.0;
            /* Nur zurueck (k <= 0), nie vorwaerts. */
            aPos += floor((maxA - aPos) / p) * p;
        }

        if (aPos + 2.0 > (double)v->writeAbs)
            break;                         /* wirklich kein Material da     */

        k0 = (int)floor(-ps);
        k1 = (int)ceil(ps);
        for (k = k0; k <= k1; ++k) {
            double vv = (double)k / ps;
            double w;
            double o;
            long long oi;
            int rIdx;

            if (vv < -1.0) vv = -1.0;
            if (vv > 1.0) vv = 1.0;
            w = 0.5 * (1.0 + cos(PL_PSOLA_PI * vv));

            o = v->synthPos + (double)k;
            oi = (long long)floor(o + 0.5);
            if (oi < v->readAbs)
                continue;                  /* schon ausgegeben              */
            if (oi >= v->readAbs + (long long)v->outRingLen)
                continue;                  /* Sicherheitsgrenze             */
            rIdx = psola_ring_index(oi, v->outRingLen);

            for (ch = 0; ch < v->nChannels; ++ch) {
                const double a = aPos + vv * p;
                const float s = psola_read_in(v, ch, a);
                v->outAcc[ch][rIdx] += (float)(w * (double)s);
            }
            v->wsum[rIdx] += (float)w;
        }

        v->synthPos += ps;
        v->lastPeriod = p;
        /* Position erst jetzt uebernehmen (Korn ist geschrieben). */
        v->analysisPos = aPos;
        v->anchorValid = 1;
    }

    /* 4. Ausgabe lesen, Rohsignal beimischen (Faktor 1), einblenden. */
    {
        const double wantPass =
            (fabs(v->factorCur - 1.0) < (double)PL_PSOLA_UNITY_EPS)
                ? 1.0 : 0.0;

        for (i = 0; i < nSamples; ++i) {
            const long long oi = v->readAbs + i;
            const int rIdx = psola_ring_index(oi, v->outRingLen);
            const float w = v->wsum[rIdx];
            float grain[2];

            if (v->passMix < wantPass)
                v->passMix += (wantPass - v->passMix) * v->passCoef;
            else if (v->passMix > wantPass)
                v->passMix -= (v->passMix - wantPass) * v->passCoef;
            if (v->passMix < 1.0e-6)
                v->passMix = 0.0;

            if (v->fadeGain < 1.0) {
                v->fadeGain += (1.0 - v->fadeGain) * v->fadeCoef;
                if (v->fadeGain > 0.999)
                    v->fadeGain = 1.0;
            }

            for (ch = 0; ch < v->nChannels; ++ch)
                grain[ch] = (w > 1.0e-6f) ? (v->outAcc[ch][rIdx] / w) : 0.0f;

            for (ch = 0; ch < v->nChannels; ++ch) {
                const double dry = (double)psola_read_in(
                    v, ch, (double)oi - (double)v->targetDelay);
                double val = (1.0 - v->passMix) * (double)grain[ch]
                           + v->passMix * dry;
                val *= v->fadeGain;
                if (!isfinite(val))
                    val = 0.0;
                if (out[ch] != NULL)
                    out[ch][i] = (float)val;
                v->outAcc[ch][rIdx] = 0.0f;
            }
            v->wsum[rIdx] = 0.0f;
        }
    }
    v->readAbs += nSamples;
}
