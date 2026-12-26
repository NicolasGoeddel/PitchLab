/*
 * PitchLab - Referenz-Eingang (Dual-Input), Implementierung.
 *
 * Siehe pl_reference_track.h. Keine Allokation im Audio-Pfad: der
 * RMS-Ringpuffer wird ausschliesslich in prepare() angelegt.
 */

#include "pl_reference_track.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* Zeitfenster der Belegt-Erkennung (RMS). */
#define PL_REF_WIN_SEC        ( 0.100 )
/* Hysterese-Schwellen in dBFS (linear umgerechnet). */
#define PL_REF_ON_DBFS        ( -70.0 )
#define PL_REF_HYST_DB        ( 3.0 )    /* Aus-Schwelle = Ein - 3 dB */
/* Fallback-dt, falls ohne Aktivitaetsaufruf gearbeitet wird (~5.3 ms). */
#define PL_REF_DEFAULT_DT     ( 0.00533 )

struct PL_ReferenceTrack {
    double fs;
    int    winLen;      /* Puffergroesse in Samples (ceil(0.1*fs)) */
    float* win;         /* RMS-Fenster (Rohwerte) */
    int    pos;
    int    filled;
    double sumSq;

    double onThresh;    /* linear */
    double offThresh;   /* linear */

    int    active;

    double logF;        /* aktueller Faktor-Zustand: log2(Faktor) */
    int    logValid;    /* 1 = logF enthaelt eine gueltige Referenz */
    double glideMs;     /* Ziel-Glide (ms) nur fuer log2(f0_ref), Default 0 */
    double logRef;      /* geglaettetes log2(f0_ref) */
    int    logRefValid; /* 1 = logRef initialisiert */
    int    factorValid; /* 1 = aktuelle Referenz gueltig */
    int    factorEver;  /* 1 = seit reset mind. einmal gueltig */
    double rawRatio;

    long long samplesSinceF0;
};

static double pl_ref_db_to_lin(double db)
{
    return pow(10.0, db / 20.0);
}

PL_ReferenceTrack* pl_reference_track_create(void)
{
    PL_ReferenceTrack* t = (PL_ReferenceTrack*)calloc(1, sizeof(PL_ReferenceTrack));
    if (t == NULL)
        return NULL;

    t->fs = 48000.0;
    t->winLen = (int)(PL_REF_WIN_SEC * t->fs + 0.5);
    if (t->winLen < 1)
        t->winLen = 1;
    t->onThresh = pl_ref_db_to_lin(PL_REF_ON_DBFS);
    t->offThresh = pl_ref_db_to_lin(PL_REF_ON_DBFS - PL_REF_HYST_DB);
    t->logF = 0.0;
    t->glideMs = 0.0;
    t->rawRatio = 1.0;

    pl_reference_track_reset(t);
    return t;
}

void pl_reference_track_destroy(PL_ReferenceTrack** t)
{
    if (t == NULL || *t == NULL)
        return;
    free((*t)->win);
    free(*t);
    *t = NULL;
}

void pl_reference_track_prepare(PL_ReferenceTrack* t, double sampleRate)
{
    int len;

    if (t == NULL)
        return;

    if (!(sampleRate > 8000.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    t->fs = sampleRate;

    len = (int)(PL_REF_WIN_SEC * sampleRate + 0.5);
    if (len < 1)
        len = 1;
    t->winLen = len;

    /* Puffer ausschliesslich hier allokieren. */
    free(t->win);
    t->win = (float*)calloc((size_t)len, sizeof(float));

    t->onThresh = pl_ref_db_to_lin(PL_REF_ON_DBFS);
    t->offThresh = pl_ref_db_to_lin(PL_REF_ON_DBFS - PL_REF_HYST_DB);

    pl_reference_track_reset(t);
}

void pl_reference_track_reset(PL_ReferenceTrack* t)
{
    if (t == NULL)
        return;
    if (t->win != NULL)
        memset(t->win, 0, (size_t)t->winLen * sizeof(float));
    t->pos = 0;
    t->filled = 0;
    t->sumSq = 0.0;
    t->active = 0;
    t->logF = 0.0;
    t->logValid = 0;
    t->logRef = 0.0;
    t->logRefValid = 0;
    t->factorValid = 0;
    t->factorEver = 0;
    t->rawRatio = 1.0;
    t->samplesSinceF0 = 0;
}

int pl_reference_track_update_activity(PL_ReferenceTrack* t,
                                       const float* input2,
                                       int nSamples)
{
    int i;
    int wrapped = 0;

    if (t == NULL)
        return 0;

    if (nSamples < 0)
        nSamples = 0;

    for (i = 0; i < nSamples; i++) {
        float x = (input2 != NULL) ? input2[i] : 0.0f;
        double oldVal;

        if (!isfinite(x))
            x = 0.0f;

        if (t->win != NULL && t->winLen > 0) {
            oldVal = (double)t->win[t->pos];
            t->sumSq -= oldVal * oldVal;
            t->win[t->pos] = x;
            t->sumSq += (double)x * (double)x;
            t->pos++;
            if (t->pos >= t->winLen) {
                t->pos = 0;
                wrapped = 1;
            }
            if (t->filled < t->winLen)
                t->filled++;
        }
    }

    /* Laufende Summe kann durch Subtraktion grosser Peaks negativ oder
     * ungenau werden (z. B. 1e6-Spitze gefolgt von Stille). Nach jedem
     * Fenster-Umlauf sowie bei negativem/nicht-endlichem Stand exakt neu
     * aufsummieren - kein sqrt(negativ), kein haengendes active. */
    if (t->win != NULL
        && (wrapped || !isfinite(t->sumSq) || t->sumSq < 0.0)) {
        double s = 0.0;
        int j;
        for (j = 0; j < t->filled; ++j)
            s += (double)t->win[j] * (double)t->win[j];
        t->sumSq = s;
    }

    t->samplesSinceF0 += (long long)nSamples;

    {
        const double safeSum = (t->sumSq > 0.0 && isfinite(t->sumSq))
                             ? t->sumSq : 0.0;
        double rms = (t->filled > 0)
                   ? sqrt(safeSum / (double)t->filled) : 0.0;

        if (!t->active) {
            /* Erst nach vollem Fenster umschalten -> kein Flackern. */
            if (t->filled >= t->winLen && rms >= t->onThresh)
                t->active = 1;
        } else {
            /* Hysterese: Aus erst unterhalb der Aus-Schwelle. */
            if (rms < t->offThresh) {
                t->active = 0;
                t->factorValid = 0;
            }
        }
    }

    return t->active;
}

int pl_reference_track_is_active(const PL_ReferenceTrack* t)
{
    return (t != NULL) ? t->active : 0;
}

void pl_reference_track_set_glide_ms(PL_ReferenceTrack* t, float glideMs)
{
    if (t == NULL)
        return;
    if (!isfinite(glideMs) || glideMs < 0.0f)
        glideMs = 0.0f;
    if (glideMs > 3000.0f)
        glideMs = 3000.0f;
    t->glideMs = (double)glideMs;
}

void pl_reference_track_set_f0(PL_ReferenceTrack* t,
                               float f0Main, int voicedMain,
                               float f0Ref,  int voicedRef)
{
    double dt;
    int plausible;
    double ratio;

    if (t == NULL)
        return;

    dt = (t->samplesSinceF0 > 0)
       ? (double)t->samplesSinceF0 / (t->fs > 0.0 ? t->fs : 48000.0)
       : PL_REF_DEFAULT_DT;
    t->samplesSinceF0 = 0;

    /* Bei nicht belegtem input_2 gilt die Eigenanalyse (kein Referenzfaktor). */
    if (!t->active) {
        t->factorValid = 0;
        return;
    }

    plausible = voicedMain && voicedRef
             && isfinite(f0Main) && isfinite(f0Ref)
             && f0Main >= PL_REF_F_MIN_HZ && f0Main <= PL_REF_F_MAX_HZ
             && f0Ref  >= PL_REF_F_MIN_HZ && f0Ref  <= PL_REF_F_MAX_HZ;

    if (plausible) {
        ratio = (double)f0Ref / (double)f0Main;
        t->rawRatio = ratio;
        /* Nur offensichtliche Ausreisser sind Detektionsfehler. Verhaeltnisse
         * nahe 1/2, 2/1, 3/2 bleiben bewusst unangetastet. */
        if (!isfinite(ratio) || ratio < PL_REF_RATIO_MIN || ratio > PL_REF_RATIO_MAX)
            plausible = 0;
    }

    if (!plausible) {
        /* Faktor HALTEN: logF bleibt stehen (kein Sprung auf 1.0). */
        t->factorValid = 0;
        return;
    }

    {
        const double targetLogRef  = log((double)f0Ref) / log(2.0);
        const double targetLogMain = log((double)f0Main) / log(2.0);

        if (!t->logRefValid || t->glideMs <= 0.0) {
            t->logRef      = targetLogRef;
            t->logRefValid = 1;
        } else {
            const double tauSec = t->glideMs * 0.001;
            const double alpha  = 1.0 - exp(-dt / tauSec);
            t->logRef += alpha * (targetLogRef - t->logRef);
        }

        t->logF     = t->logRef - targetLogMain;
        t->logValid = 1;
    }

    t->factorValid = 1;
    t->factorEver = 1;
}

float pl_reference_track_get_factor(const PL_ReferenceTrack* t)
{
    double f;

    if (t == NULL)
        return 1.0f;

    f = t->logValid ? pow(2.0, t->logF) : 1.0;
    if (!isfinite(f) || f <= 0.0)
        f = 1.0;
    if (f < (double)PL_REF_RATIO_MIN) f = (double)PL_REF_RATIO_MIN;
    if (f > (double)PL_REF_RATIO_MAX) f = (double)PL_REF_RATIO_MAX;
    return (float)f;
}

int pl_reference_track_factor_valid(const PL_ReferenceTrack* t)
{
    return (t != NULL) ? t->factorValid : 0;
}

int pl_reference_track_factor_ever_valid(const PL_ReferenceTrack* t)
{
    return (t != NULL) ? t->factorEver : 0;
}

float pl_reference_track_get_activity_rms(const PL_ReferenceTrack* t)
{
    double rms;
    if (t == NULL)
        return 0.0f;
    {
        const double safeSum = (t->sumSq > 0.0 && isfinite(t->sumSq))
                             ? t->sumSq : 0.0;
        rms = (t->filled > 0) ? sqrt(safeSum / (double)t->filled) : 0.0;
    }
    return (float)rms;
}

float pl_reference_track_get_raw_ratio(const PL_ReferenceTrack* t)
{
    return (t != NULL) ? (float)t->rawRatio : 1.0f;
}
