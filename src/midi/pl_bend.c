/*
 * PitchLab - Pitch-Bend-Offset mit eigener Glaettung, Implementierung.
 * Siehe pl_bend.h.
 */

#include "pl_bend.h"

#include <stddef.h>
#include <math.h>

/* Ziel-Offset (Halbtoene) aus dem aktuellen Bend und Bereich. */
static float bend_target_semis(const PL_Bend* b)
{
    int range = PL_BEND_LOAD_RLX(&b->bendRange);
    if (range <= 0)
        return 0.0f; /* aus: kein Effekt, keine Division */
    return (float)(((double)b->target14 - (double)PL_BEND_CENTER_14)
                   / 8192.0 * (double)range);
}

void pl_bend_init(PL_Bend* b, double sampleRate)
{
    if (b == NULL)
        return;
    b->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    PL_BEND_STORE_RLX(&b->bendRange, 2);
    b->target14   = PL_BEND_CENTER_14;
    b->curSemis   = 0.0f;
    /* 1-Pol pro Sample: coeff = 1 - exp(-1/(tau*fs)) */
    b->coef = (float)(1.0 - exp(-1.0 /
                    ((double)PL_BEND_SMOOTH_MS * 0.001 * b->sampleRate)));
    if (!isfinite(b->coef) || b->coef <= 0.0f)
        b->coef = 1.0f;
}

void pl_bend_set_range(PL_Bend* b, int semitones)
{
    if (b == NULL)
        return;
    if (semitones < 0)  semitones = 0;
    if (semitones > 24) semitones = 24;
    PL_BEND_STORE_RLX(&b->bendRange, semitones);
    /* Der Reset von curSemis passiert ausschliesslich im Audio-Thread in
     * pl_bend_advance(); hier wird nur der atomare Bereich gesetzt. */
}

void pl_bend_set_bend14(PL_Bend* b, int value14)
{
    if (b == NULL)
        return;
    if (value14 < 0)     value14 = 0;
    if (value14 > 16383) value14 = 16383;
    b->target14 = value14;
}

void pl_bend_reset(PL_Bend* b)
{
    if (b == NULL)
        return;
    b->target14 = PL_BEND_CENTER_14;
}

void pl_bend_advance(PL_Bend* b, int nSamples)
{
    float tgt;
    int i;

    if (b == NULL || nSamples <= 0)
        return;
    if (PL_BEND_LOAD_RLX(&b->bendRange) <= 0) {
        b->curSemis = 0.0f;
        return;
    }
    tgt = bend_target_semis(b);
    for (i = 0; i < nSamples; i++)
        b->curSemis += b->coef * (tgt - b->curSemis);
}

float pl_bend_get_semis(const PL_Bend* b)
{
    if (b == NULL)
        return 0.0f;
    if (PL_BEND_LOAD_RLX(&b->bendRange) <= 0)
        return 0.0f;
    return b->curSemis;
}

int pl_bend_is_active(const PL_Bend* b)
{
    if (b == NULL)
        return 0;
    if (PL_BEND_LOAD_RLX(&b->bendRange) <= 0)
        return 0;
    if (b->target14 != PL_BEND_CENTER_14)
        return 1;
    return (fabsf(b->curSemis) > 1e-4f) ? 1 : 0;
}
