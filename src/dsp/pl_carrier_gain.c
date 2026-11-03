/*
 * PitchLab - Carrier-Level Pegel-Hilfe, Implementierung. Siehe pl_carrier_gain.h.
 */

#include "pl_carrier_gain.h"

#include <stddef.h>
#include <math.h>

float pl_carrier_gain_db_to_linear(float db)
{
    if (!isfinite(db))
        return 1.0f;
    if (db <= PL_CARRIER_LEVEL_MIN_DB)
        return 0.0f;                 /* stumm, kein -inf-Float */
    if (db > PL_CARRIER_LEVEL_MAX_DB)
        db = PL_CARRIER_LEVEL_MAX_DB;
    return powf(10.0f, db / 20.0f);
}

void pl_apply_carrier_gain(float* const* out, int nCh, int n, float gain)
{
    int ch, i;

    if (out == NULL || n <= 0)
        return;
    /* 1.0 = unveraendert: gar nichts schreiben -> bit-identisch. */
    if (gain == 1.0f)
        return;
    if (!isfinite(gain))
        gain = 1.0f;

    for (ch = 0; ch < nCh; ch++) {
        float* p = (out != NULL) ? out[ch] : NULL;
        if (p == NULL)
            continue;
        for (i = 0; i < n; i++)
            p[i] = p[i] * gain;
    }
}
