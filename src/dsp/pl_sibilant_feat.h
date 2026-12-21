/*
 * PitchLab - gemeinsamer Vollraten-Zischlaut-Merker (P3.1)
 *
 * Reines C11, header-only. Kapselt die identische 1-Pol-Hochpass-/
 * 1-Pol-Tiefpass-Kette, Nulldurchgangszaehlung und Doppel-Energie-
 * akkumulation, die sowohl pl_transient_bypass.c als auch
 * pl_pitch_detect.c fuer ihren Zischlaut-Schutz verwenden.
 *
 * Bit-Identitaet: Koeffizienten, Operationsreihenfolge, Denormal-Klemme
 * (1.0e-20f) und die double-Energiesummen sind exakt wie zuvor. Die
 * Auswertung (Wurzel, Verhaeltnisse, 1.0e-9-Denominator) bleibt bewusst
 * beim Aufrufer, damit float-/double-Rundung jedes Pfads unveraendert bleibt.
 */

#ifndef PL_SIBILANT_FEAT_H_INCLUDED
#define PL_SIBILANT_FEAT_H_INCLUDED

#include <math.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    /* 1-Pol-Hochpass- und Tiefpass-Zustand (persistent ueber Bloecke). */
    float hpB0;
    float hpA1;
    float hpX1;
    float hpY1;
    float lpA;
    float lpY1;
    float prevX;

    /* Akkumulatoren (Grenzen setzt der Aufrufer). */
    double sumFull;
    double sumHf;
    double sumLf;
    int crossings;
    int count;
} PL_SibilantFeat;

/* Setzt nur die Filterkoeffizienten fuer die gegebene Samplerate. */
static inline void pl_sibilant_feat_prepare(PL_SibilantFeat* f,
                                            double sampleRate,
                                            double hpHz,
                                            double lpHz)
{
    const double sr = (sampleRate > 0.0) ? sampleRate : 48000.0;
    const double kHp =
        tan(3.14159265358979323846 * hpHz / sr);
    f->hpB0 = (float)(1.0 / (1.0 + kHp));
    f->hpA1 = (float)((1.0 - kHp) / (1.0 + kHp));
    f->lpA  = (float)(1.0 - exp(-2.0 * 3.14159265358979323846 * lpHz / sr));
}

/* Setzt Filter- und Akkumulatorzustand zurueck (Koeffizienten bleiben). */
static inline void pl_sibilant_feat_reset(PL_SibilantFeat* f)
{
    f->hpX1 = 0.0f;
    f->hpY1 = 0.0f;
    f->lpY1 = 0.0f;
    f->prevX = 0.0f;
    f->sumFull = 0.0;
    f->sumHf = 0.0;
    f->sumLf = 0.0;
    f->crossings = 0;
    f->count = 0;
}

/* Setzt nur die Akkumulatoren zurueck; Filterzustand bleibt stehen. */
static inline void pl_sibilant_feat_reset_accum(PL_SibilantFeat* f)
{
    f->sumFull = 0.0;
    f->sumHf = 0.0;
    f->sumLf = 0.0;
    f->crossings = 0;
    f->count = 0;
}

/* Verarbeitet ein Sample: HP, LP, Denormal-Klemme, Energien, ZCR. */
static inline void pl_sibilant_feat_push(PL_SibilantFeat* f, float x)
{
    const float yh = f->hpB0 * (x - f->hpX1) + f->hpA1 * f->hpY1;
    f->hpX1 = x;
    f->hpY1 = (fabsf(yh) < 1.0e-20f) ? 0.0f : yh;
    f->lpY1 += f->lpA * (x - f->lpY1);
    if (fabsf(f->lpY1) < 1.0e-20f)
        f->lpY1 = 0.0f;
    f->sumFull += (double)x * (double)x;
    f->sumHf   += (double)f->hpY1 * (double)f->hpY1;
    f->sumLf   += (double)f->lpY1 * (double)f->lpY1;
    if ((x >= 0.0f) != (f->prevX >= 0.0f))
        f->crossings++;
    f->prevX = x;
    f->count++;
}

#ifdef __cplusplus
}
#endif

#endif /* PL_SIBILANT_FEAT_H_INCLUDED */
