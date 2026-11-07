/*
 * PitchLab - Zentrale Latenzquelle (WP-23, S2)
 *
 * Siehe pl_latency.h fuer die Herleitung. Diese Datei ist die EINZIGE
 * Stelle, an der die Latenzformel steht.
 */

#include "pl_latency.h"

int pl_latency_samples(int fftSize)
{
    if (fftSize < 0)
        fftSize = 0;
    return PL_LATENCY_FRAME + fftSize;
}
