/*
 * PitchLab - Attack-Tests (Problem 1), A1
 *
 * Headless, ohne JUCE/SAF. Prueft:
 *   A1 Attack Snap to Note (MIDI_POLY): "Bah"-Attack (unvoiced -> voiced)
 *      auf gehaltene Note -> wirksamer Faktor bleibt um 1.0 (nie < 0.9).
 *
 * Die frueher zusaetzlichen Resolver-Tests A2-A5 entfielen mit der
 * Entfernung des nicht mehr produktiv genutzten PL_FactorResolver (P3.1).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_poly_engine.h"

#define SR               ( 48000 )
#define C3_HZ            ( 130.81278265 )   /* MIDI 48 */
#define A4_HZ            ( 440.0 )
#define FACTOR_LOW       ( 0.9f )
#define FACTOR_HIGH      ( 1.1f )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/* Rendert silence-Blöcke und liefert den aktuell geglaetteten Faktor */
/* ------------------------------------------------------------------ */
static float poly_render_factor(PL_PolyEngine* e, int v, int nBlocks,
                                float* minF, float* maxF)
{
    float inb[PL_POLY_FRAME_SIZE];
    float outb[PL_POLY_FRAME_SIZE];
    const float* pin[1];
    float* pout[1];
    float f = 1.0f;
    int b, i;

    for (i = 0; i < PL_POLY_FRAME_SIZE; i++)
        inb[i] = 0.0f;
    pin[0]  = inb;
    pout[0] = outb;

    for (b = 0; b < nBlocks; b++) {
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1,
                               PL_POLY_FRAME_SIZE);
        f = pl_poly_engine_voice_smoothed_factor(e, v);
        if (f < *minF) *minF = f;
        if (f > *maxF) *maxF = f;
    }
    return f;
}

/* ------------------------------------------------------------------ */
/* A1: Attack Snap to Note im Poly-Pfad                              */
/* ------------------------------------------------------------------ */
static void test_a1(void)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    int v, i;
    float minF = 1e9f, maxF = -1e9f;
    float fStart, fAttack;
    char d[220];

    pl_poly_engine_prepare(e, (double)SR, 1, PL_POLY_FRAME_SIZE);
    pl_poly_engine_set_max_voices(e, 2);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_a4(e, (float)A4_HZ);

    /* Vor dem Attack: keine Detection. Note C3 wird gehalten. */
    pl_poly_engine_set_detected_f0(e, 0.0f, 0);
    v = pl_poly_engine_note_on(e, 48, 100);

    /* 50 ms "Attack-Rauschen" (unvoiced): Faktor bleibt neutral/gehalten. */
    for (i = 0; i < 19; i++) {
        float dummyMin = 1e9f, dummyMax = -1e9f;
        (void)poly_render_factor(e, v, 1, &dummyMin, &dummyMax);
        if (dummyMin < minF) minF = dummyMin;
        if (dummyMax > maxF) maxF = dummyMax;
    }
    fStart = pl_poly_engine_voice_smoothed_factor(e, v);

    /* Attack: erster stimmhafter Frame (C3) -> sofortiger Snap. */
    pl_poly_engine_set_detected_f0(e, (float)C3_HZ, 1);
    fAttack = poly_render_factor(e, v, 19, &minF, &maxF);  /* 50 ms */

    snprintf(d, sizeof(d),
             "f_start=%.4f f_attack=%.4f min=%.4f max=%.4f (Soll 0.9..1.1)",
             fStart, fAttack, minF, maxF);
    check(minF >= FACTOR_LOW && maxF <= FACTOR_HIGH
          && fabsf(fAttack - 1.0f) < 0.02f,
          "A1 Attack Snap to Note (MIDI_POLY)", d);

    pl_poly_engine_destroy(&e);
}

int main(void)
{
    printf("PitchLab Attack-Tests (A1), SR=%d\n", SR);
    fflush(stdout);
    test_a1();

    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
