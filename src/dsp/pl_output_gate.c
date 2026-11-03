/*
 * PitchLab - Output-Gate, Implementierung. Siehe pl_output_gate.h.
 */

#include "pl_output_gate.h"

#include <stdlib.h>
#include <math.h>

struct PL_OutputGate {
    double sampleRate;
    float  gain;       /* aktueller Gain 0..1 */
    float  target;     /* Ziel-Gain 0..1 */
    float  step;       /* Inkrement pro Sample (linear) */
    int    open;
};

PL_OutputGate* pl_output_gate_create(void)
{
    PL_OutputGate* g = (PL_OutputGate*)calloc(1, sizeof(PL_OutputGate));
    if (g == NULL)
        return NULL;
    g->sampleRate = 48000.0;
    g->gain = 1.0f;
    g->target = 1.0f;
    g->open = 1;
    g->step = 1.0f / (PL_GATE_FADE_MS * 0.001f * 48000.0f);
    return g;
}

void pl_output_gate_destroy(PL_OutputGate** g)
{
    if (g == NULL || *g == NULL)
        return;
    free(*g);
    *g = NULL;
}

void pl_output_gate_prepare(PL_OutputGate* g, double sampleRate)
{
    if (g == NULL)
        return;
    g->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    g->step = 1.0f / (PL_GATE_FADE_MS * 0.001f * (float)g->sampleRate);
    if (g->step <= 0.0f || !isfinite(g->step))
        g->step = 1.0f;
}

void pl_output_gate_reset(PL_OutputGate* g, int open)
{
    if (g == NULL)
        return;
    g->open = open ? 1 : 0;
    g->gain = g->open ? 1.0f : 0.0f;
    g->target = g->gain;
}

void pl_output_gate_set_open(PL_OutputGate* g, int open)
{
    if (g == NULL)
        return;
    g->open = open ? 1 : 0;
    g->target = g->open ? 1.0f : 0.0f;
}

float pl_output_gate_next(PL_OutputGate* g)
{
    if (g == NULL)
        return 1.0f;

    if (g->gain < g->target) {
        g->gain += g->step;
        if (g->gain > g->target)
            g->gain = g->target;
    } else if (g->gain > g->target) {
        g->gain -= g->step;
        if (g->gain < g->target)
            g->gain = g->target;
    }
    if (!isfinite(g->gain))
        g->gain = g->target;
    return g->gain;
}

float pl_output_gate_current(const PL_OutputGate* g)
{
    return (g != NULL) ? g->gain : 1.0f;
}
