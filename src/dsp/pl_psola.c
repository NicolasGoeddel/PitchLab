/*
 * PitchLab - PSOLA-Motor, Stufe WP-48a: Streaming-Voice mit Grain-Scheduler.
 *
 * Reines C11, keine Host-Abhaengigkeit. Details, Grenzen und die API stehen im
 * Dateikopf von pl_psola.h.
 *
 * Scheduler in einfachen Worten: Ein Korn wird an einer Analyse-Marke
 * geschnitten und an einer Synthese-Marke wieder eingesetzt. Der Abstand
 * zwischen beiden Marken bestimmt den Faktor. Damit die Eingabe nicht "in die
 * Zukunft" laeuft, wird der Abstand zwischen Schreibzeiger und Analyse-Marke
 * begrenzt: faellt er zu klein aus, wird ein Korn wiederholt; wird er zu gross,
 * wird eines uebersprungen. Das ist die Zeitdehnungs-Korrektur, die den
 * Prototyp aus WP-47 echtzeitfaehig macht.
 */

#include "pl_psola.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_PSOLA_PI        ( 3.14159265358979323846 )
#define PL_PSOLA_SANITIZE  ( 1.0e-20f )
#define PL_PSOLA_FACTOR_TAU_MS ( 10.0 )
#define PL_PSOLA_PERIOD_TAU_MS ( 20.0 )
/* WP-48c: Ueberblendung zwischen Korn-Synthese und latenzrichtigem Rohsignal.
 * Bei Faktor 1 (oder waehrend eines Transienten) gibt es nichts zu verschieben,
 * also wird das Rohsignal ausgegeben; die Rampe verhindert eine Naht. */
#define PL_PSOLA_PASS_TAU_MS   ( 2.0 )
/* Frischer Start: In diesem Fenster gilt der Zielfaktor auch ohne Voicing,
 * damit am Tonanfang kein unbearbeitetes Signal durchkommt (die Detektion
 * braucht einige Bloecke, bis sie "voiced" meldet). */
#define PL_PSOLA_STARTUP_MS    ( 100.0 )
/* Totband der Periodenglaettung: kleinere Spruenge gelten als Zittern
 * (Knarrstimme) und werden nicht nachgefuehrt. */
#define PL_PSOLA_PERIOD_HYST   ( 0.08 )
/* |f-1| unter dieser Schwelle: Durchreichen statt Korn. */
#define PL_PSOLA_UNITY_EPS     ( 1.0e-3 )
/* Unter dieser Faktordistanz keine Repeat-/Skip-Korrektur (nichts zu dehnen). */
#define PL_PSOLA_SKIP_EPS      ( 0.02 )
/* Transienten-Erkennung: schnelle Huellkurve (5 ms Abfall), langsame Huellkurve
 * (100 ms), Ausloeser bei 3x langsamer Huelle und absoluter Schwelle 0,02.
 *
 * WP-48c - zwei getrennte Aufgaben, die vorher vermischt waren:
 *   1. "Nicht wiederholen": Waehrend der Haltezeit (40 ms) setzt der Scheduler
 *      weder ein Korn zurueck noch vor. Sonst wird ein Anschlag durch die
 *      Repeat-Korrektur ein zweites Mal hoerbar (Duplikat bei 2x Latenz).
 *   2. "Tonhoehe halten": Der Anschlag wird NICHT als Rohsignal durchgereicht.
 *      Frueher lief die Voice 30 ms mit Faktor 1; das hoerte man als "das
 *      Original kommt kurz durch, bevor der gepitchte Ton einsetzt"
 *      (Nutzerbefund). Jetzt gilt der Zielfaktor ab dem ersten Sample. */
#define PL_PSOLA_TR_FAST_MS    ( 5.0 )
#define PL_PSOLA_TR_SLOW_MS    ( 100.0 )
#define PL_PSOLA_TR_HOLD_MS    ( 40.0 )
#define PL_PSOLA_TR_RATIO      ( 3.0 )
#define PL_PSOLA_TR_FLOOR      ( 0.02 )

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
    double    analysisPos;   /* Analyse-Marke (Eingangszeit)                */
    double    synthPos;      /* Synthese-Marke (Ausgangszeit)               */

    double periodTarget;     /* Wunsch-Periode des Blocks (0 = unvoiced)    */
    double periodCur;        /* geglaettete Periode                         */
    double lastPeriod;       /* letzte gueltige Periode                     */
    double factorTarget;
    double factorCur;

    double factorCoef;
    double periodCoef;
    int    prepared;

    /* WP-48c: Durchreichen (Rohsignal) und Startverhalten. */
    double passMix;          /* 0 = Korn, 1 = Rohsignal                     */
    double passCoef;         /* Rampen-Koeffizient pro Sample               */
    int    startupLeft;      /* Samples nach Reset, in denen f ohne Voicing gilt */
    int    fresh;            /* 1 = erster Block nach Reset                 */

    /* WP-48b Teil 2: Transienten-Bypass. */
    double envFast;
    double envSlow;
    double envFastDecay;
    double envSlowCoef;
    int    transientHold;
    int    transientRefractory;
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

    v->inRingLen  = v->targetDelay + v->maxGrain + v->maxBlock + 8;
    v->outRingLen = v->maxGrain + v->maxBlock + 8;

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
    v->envFastDecay = exp(-1.0 / (PL_PSOLA_TR_FAST_MS * 0.001 * sampleRate));
    v->envSlowCoef  = 1.0 - exp(-1.0 / (PL_PSOLA_TR_SLOW_MS * 0.001
                                        * sampleRate));
    v->transientRefractory = (int)(PL_PSOLA_TR_HOLD_MS * 0.001 * sampleRate);
    if (v->transientRefractory < 1)
        v->transientRefractory = 1;
    v->passCoef = 1.0 - exp(-1.0 / (PL_PSOLA_PASS_TAU_MS * 0.001 * sampleRate));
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

    v->writeAbs    = 0;
    v->readAbs     = 0;
    v->analysisPos = 0.0;
    v->synthPos    = (double)v->targetDelay;
    v->periodTarget = 0.0;
    v->periodCur    = 0.0;
    v->lastPeriod   = 0.0;
    v->factorTarget = 1.0;
    v->factorCur    = 1.0;
    v->envFast      = 0.0;
    v->envSlow      = 0.0;
    v->transientHold = 0;
    /* WP-48c: Nach einem Reset frisch anfangen - der Zielfaktor gilt sofort
     * (kein Einlaufen von 1.0, das hoerte man als kurzes Original), und fuer
     * 100 ms wirkt er auch ohne Voicing. */
    v->passMix     = 0.0;
    v->startupLeft = (int)(PL_PSOLA_STARTUP_MS * 0.001 * v->sampleRate);
    if (v->startupLeft < 0)
        v->startupLeft = 0;
    v->fresh       = 1;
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

/* Linear interpolierter Eingangswert aus dem Ring; Werte ausserhalb des
 * bereits geschriebenen Bereichs liefern 0 (Start-Lookahead). */
static float psola_read_in(const PL_PsolaVoice* v, int ch, double a)
{
    long long lo, i0, i1;
    double fr;
    float s0, s1;

    if (v == NULL || ch < 0 || ch >= v->nChannels)
        return 0.0f;
    lo = v->writeAbs - (long long)v->inRingLen + 2;
    if (a < (double)lo)
        return 0.0f;
    if (a > (double)(v->writeAbs - 1))
        return 0.0f;

    i0 = (long long)floor(a);
    fr = a - (double)i0;
    i1 = i0 + 1;
    if (i1 > v->writeAbs - 1)
        i1 = v->writeAbs - 1;

    s0 = v->inRing[ch][psola_ring_index(i0, v->inRingLen)];
    s1 = v->inRing[ch][psola_ring_index(i1, v->inRingLen)];
    return (float)((1.0 - fr) * (double)s0 + fr * (double)s1);
}

static double psola_effective_period(const PL_PsolaVoice* v, int* unvoiced)
{
    double p;
    if (v->periodTarget > 0.0) {
        p = (v->periodCur > 0.0) ? v->periodCur : v->periodTarget;
        if (unvoiced != NULL) *unvoiced = 0;
    } else {
        p = (v->lastPeriod > 0.0) ? v->lastPeriod
                                  : 0.5 * (double)v->targetDelay;
        if (unvoiced != NULL) *unvoiced = 1;
    }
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
    const int maxGrains = (nSamples > 0) ? (nSamples + 32) : 32;

    if (v == NULL || !v->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > v->maxBlock)
        nSamples = v->maxBlock;
    if (nChannels > v->nChannels)
        nChannels = v->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* 1. Eingang einschreiben (gesaeubert) und Transienten-Huelle pflegen. */
    for (i = 0; i < nSamples; ++i) {
        /* Transient = schneller Pegelanstieg gegen die langsame Huelle. Waehrend
         * der Haltezeit laeuft die Voice mit Faktor 1; ein Anschlag wird so
         * einmal durchgereicht statt durch Kornwiederholung dupliziert. */
        {
            const float raw0 = (in != NULL && in[0] != NULL) ? in[0][i] : 0.0f;
            const double a = fabs((double)raw0);
            v->envFast = (a > v->envFast)
                             ? a : v->envFast * v->envFastDecay;
            v->envSlow += (v->envFast - v->envSlow) * v->envSlowCoef;
            if (v->transientHold > 0)
                v->transientHold--;
            else if (v->envFast > (double)PL_PSOLA_TR_FLOOR
                     && v->envFast > (double)PL_PSOLA_TR_RATIO * v->envSlow)
                v->transientHold = v->transientRefractory;
        }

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

    /* 2. Periode/Faktor glaetten (einmal je Block, Koeffizient auf die
     *    Blocklaenge umgerechnet - nicht pro Sample). */
    {
        const double fCoef = 1.0 - exp(-(double)nSamples
            / (PL_PSOLA_FACTOR_TAU_MS * 0.001 * v->sampleRate));
        const double pCoef = 1.0 - exp(-(double)nSamples
            / (PL_PSOLA_PERIOD_TAU_MS * 0.001 * v->sampleRate));

        /* WP-48c: erster Block nach Reset - Zielfaktor sofort, nicht von 1.0
         * einlaufen (das war als kurzes Original hoerbar). */
        if (v->fresh) {
            v->factorCur = v->factorTarget;
            if (v->periodTarget > 0.0)
                v->periodCur = v->periodTarget;
            v->fresh = 0;
        }

        if (v->periodTarget > 0.0) {
            if (v->periodCur <= 0.0) {
                v->periodCur = v->periodTarget;
            } else if (fabs(v->periodTarget - v->periodCur)
                       > PL_PSOLA_PERIOD_HYST * v->periodCur) {
                /* WP-48c: Totband gegen Periodenzittern (Knarrstimme). Kleine
                 * Spruenge wuerden sonst ueber Repeat/Skip als Knacken hoerbar. */
                v->periodCur += (v->periodTarget - v->periodCur) * pCoef;
            }
            v->lastPeriod = v->periodCur;
        } else if (v->lastPeriod > 0.0) {
            v->periodCur = v->lastPeriod;
        }

        /* WP-48c: Faktorziel je Block. Unvoiced (Zischlaut, Rauschen) geht
         * weich auf 1 zurueck, damit das Material unbearbeitet bleibt; der
         * Uebergang ist geglaettet und damit kein Sprung (= Klick). Direkt
         * nach einem Start wirkt der Zielfaktor (kein Original am Tonanfang). */
        {
            const double fGoal =
                (v->periodTarget <= 0.0 && v->startupLeft <= 0)
                    ? 1.0 : v->factorTarget;
            v->factorCur += (fGoal - v->factorCur) * fCoef;
        }

        if (v->startupLeft > 0) {
            v->startupLeft -= nSamples;
            if (v->startupLeft < 0)
                v->startupLeft = 0;
        }
    }

    /* 3. Grain-Scheduler: hoechstens ein Korn Vorlauf, damit der Abgleich
     *    von Schreib- und Analysezeiger den aktuellen Block sieht. */
    needOut = v->readAbs + nSamples;
    for (;;) {
        int unvoiced = 0;
        int bypass = (v->transientHold > 0);
        double p = psola_effective_period(v, &unvoiced);
        double f;
        double ps;
        int k0, k1, k;

        /* WP-48c: Der Faktor kommt ausschliesslich aus der Glaettung oben
         * (Zielfaktor bei voiced, weich nach 1 bei unvoiced, Zielfaktor in der
         * Startphase). Ein Transient schuetzt nur vor der Repeat-Korrektur. */
        f = v->factorCur;

        if (f < (double)PL_PSOLA_MIN_FACTOR) f = (double)PL_PSOLA_MIN_FACTOR;
        if (f > (double)PL_PSOLA_MAX_FACTOR) f = (double)PL_PSOLA_MAX_FACTOR;
        ps = p / f;
        if (ps < 1.0)
            ps = 1.0;

        if (v->synthPos > (double)needOut + ps)
            break;                         /* genug Ausgabe vorbereitet     */
        if (v->analysisPos + p + 2.0 > (double)v->writeAbs)
            break;                         /* auf Eingabe warten            */
        if (guard++ > maxGrains)
            break;

        k0 = (int)floor(-ps);
        k1 = (int)ceil(ps);
        for (k = k0; k <= k1; ++k) {
            double vv = (double)k / ps;
            double w;
            double o;
            long long oi;
            int idx;

            if (vv < -1.0) vv = -1.0;
            if (vv > 1.0) vv = 1.0;
            w = 0.5 * (1.0 + cos(PL_PSOLA_PI * vv));

            o = v->synthPos + (double)k;
            oi = (long long)floor(o + 0.5);
            if (oi < v->readAbs)
                continue;                  /* schon ausgegeben              */
            if (oi >= v->readAbs + (long long)v->outRingLen)
                continue;                  /* Sicherheitsgrenze             */
            idx = psola_ring_index(oi, v->outRingLen);

            for (ch = 0; ch < v->nChannels; ++ch) {
                const double a = v->analysisPos + vv * p;
                const float s = psola_read_in(v, ch, a);
                v->outAcc[ch][idx] += (float)(w * (double)s);
            }
            v->wsum[idx] += (float)w;
        }

        v->synthPos += ps;
        v->analysisPos += p;

        /* Zeitdehnungs-Korrektur: Abstand Schreibzeiger <-> Analyse-Marke.
         * Ohne Dehnung (Faktor 1) gibt es nichts zu korrigieren - eine
         * Korrektur waere nur ein Sprung und damit ein Knacken. Bei einem
         * Transienten ebenfalls nicht (sonst 2x hoerbar). */
        if (!unvoiced && !bypass
            && fabs(f - 1.0) > (double)PL_PSOLA_SKIP_EPS) {
            const double delay = (double)v->writeAbs - v->analysisPos;
            /* Enges Fenster: die tatsaechliche Latenz soll nahe am
             * Nominalwert bleiben (nicht bis 1,5 D anwachsen). */
            if (delay < 0.75 * (double)v->targetDelay)
                v->analysisPos -= p;       /* Korn wiederholen              */
            else if (delay > 1.25 * (double)v->targetDelay)
                v->analysisPos += p;       /* Korn ueberspringen            */
        }
        v->lastPeriod = p;
    }

    /* 4. Ausgabe lesen und Slots fuer die naechste Runde leeren.
     *
     * WP-48c: Bei Faktor 1 und waehrend eines Transienten wird das
     * latenzrichtige Rohsignal ausgegeben (passMix = 1); die Rampe
     * (PL_PSOLA_PASS_TAU_MS) blendet zwischen Korn und Rohsignal. Beides ist
     * auf dieselbe Latenz bezogen, der Uebergang ist deshalb nur ein
     * Pegelwechsel, kein Zeitsprung. */
    {
        /* Rohsignal nur bei Faktor 1 (nichts zu verschieben). Ein Transient
         * fuehrt NICHT mehr hierher - sonst waere der Tonanfang original. */
        const double wantPass =
            (fabs(v->factorCur - 1.0) < (double)PL_PSOLA_UNITY_EPS)
                ? 1.0 : 0.0;

        for (i = 0; i < nSamples; ++i) {
            const long long oi = v->readAbs + i;
            const int idx = psola_ring_index(oi, v->outRingLen);
            const float w = v->wsum[idx];
            float grain[2];

            if (v->passMix < wantPass)
                v->passMix += (wantPass - v->passMix) * v->passCoef;
            else if (v->passMix > wantPass)
                v->passMix -= (v->passMix - wantPass) * v->passCoef;
            if (v->passMix < 1.0e-6)
                v->passMix = 0.0;

            for (ch = 0; ch < v->nChannels; ++ch)
                grain[ch] = (w > 1.0e-6f) ? (v->outAcc[ch][idx] / w) : 0.0f;

            for (ch = 0; ch < v->nChannels; ++ch) {
                const double dry = (double)psola_read_in(
                    v, ch, (double)oi - (double)v->targetDelay);
                double val = (1.0 - v->passMix) * (double)grain[ch]
                           + v->passMix * dry;
                if (!isfinite(val))
                    val = 0.0;
                if (out[ch] != NULL)
                    out[ch][i] = (float)val;
                v->outAcc[ch][idx] = 0.0f;
            }
            v->wsum[idx] = 0.0f;
        }
    }
    v->readAbs += nSamples;
}
