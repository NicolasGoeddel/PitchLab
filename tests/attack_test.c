/*
 * PitchLab - Attack-Tests (Problem 1), A1-A5
 *
 * Headless, ohne JUCE/SAF. Prueft:
 *   A1 Attack Snap to Note (MIDI_POLY): "Bah"-Attack (unvoiced -> voiced)
 *      auf gehaltene Note -> wirksamer Faktor bleibt um 1.0 (nie < 0.9).
 *   A2 Attack Snap to Note (MIDI_MONO): derselbe Ablauf im Resolver-Pfad.
 *   A3 Kein Clamp-Artefakt: Faktor erreicht nie den unteren Clamp 0.25.
 *   A4 Oktavfehler-Toleranz: ein einzelner f0×2-Frame aendert den Faktor
 *      nicht (Oktav-/Ausreisser-Schutz).
 *   A5 Regression: Follow Input / Fixed A4 unveraendert.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_factor_resolver.h"
#include "pl_poly_engine.h"

#define SR               ( 48000 )
#define C3_HZ            ( 130.81278265 )   /* MIDI 48 */
#define A4_HZ            ( 440.0 )
#define FACTOR_LOW       ( 0.9f )
#define FACTOR_HIGH      ( 1.1f )
#define CLAMP_LOW        ( 0.25f )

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

/* ------------------------------------------------------------------ */
/* A2: Attack Snap to Note im Mono-Pfad (Resolver)                   */
/* ------------------------------------------------------------------ */
static PL_MidiInEvent mk(int type, int note, int velocity, int value)
{
    PL_MidiInEvent e;
    e.sampleOffset = 0;
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = velocity;
    e.value = value;
    return e;
}

static void test_a2(void)
{
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float fIdle, fAttack;
    float minF = 1e9f, maxF = -1e9f;
    int i;
    char d[220];

    pl_factor_resolver_setA4(r, (float)A4_HZ);
    pl_factor_resolver_setReference(r, PL_REF_SNAP_TO_NOTE);
    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_reset(r);

    /* C3 halten, (noch) keine Detection. */
    pl_factor_resolver_setDetectedF0(r, 0.0f, 0);
    e = mk(PL_MIDIIN_NOTE_ON, 48, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    fIdle = pl_factor_resolver_getTargetFactor(r);

    /* 50 ms unvoiced (10 Frames). */
    for (i = 0; i < 10; i++) {
        float f;
        pl_factor_resolver_setDetectedF0(r, 0.0f, 0);
        f = pl_factor_resolver_getTargetFactor(r);
        if (f < minF) minF = f;
        if (f > maxF) maxF = f;
    }

    /* Attack: erster stimmhafter C3-Frame. */
    pl_factor_resolver_setDetectedF0(r, (float)C3_HZ, 1);
    fAttack = pl_factor_resolver_getTargetFactor(r);
    if (fAttack < minF) minF = fAttack;
    if (fAttack > maxF) maxF = fAttack;

    snprintf(d, sizeof(d),
             "f_idle=%.4f f_attack=%.4f min=%.4f max=%.4f (Soll 0.9..1.1)",
             fIdle, fAttack, minF, maxF);
    check(minF >= FACTOR_LOW && maxF <= FACTOR_HIGH
          && fabsf(fAttack - 1.0f) < 0.02f,
          "A2 Attack Snap to Note (MIDI_MONO)", d);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* A3: kein Clamp-Artefakt (Faktor erreicht nie 0.25)                */
/* ------------------------------------------------------------------ */
static void test_a3(void)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    PL_FactorResolver* r = pl_factor_resolver_create();
    int v;
    float minF = 1e9f, maxF = -1e9f, fRes;
    char d[200];
    int ok;

    pl_poly_engine_prepare(e, (double)SR, 1, PL_POLY_FRAME_SIZE);
    pl_poly_engine_set_max_voices(e, 2);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_detected_f0(e, 0.0f, 0);
    v = pl_poly_engine_note_on(e, 48, 100);
    (void)poly_render_factor(e, v, 3, &minF, &maxF);
    pl_poly_engine_set_detected_f0(e, (float)C3_HZ, 1);
    (void)poly_render_factor(e, v, 10, &minF, &maxF);

    pl_factor_resolver_setReference(r, PL_REF_SNAP_TO_NOTE);
    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_reset(r);
    {
        PL_MidiInEvent ev = mk(PL_MIDIIN_NOTE_ON, 48, 100, 0);
        pl_factor_resolver_setDetectedF0(r, 0.0f, 0);
        pl_factor_resolver_handleEvent(r, &ev);
        fRes = pl_factor_resolver_getTargetFactor(r);
        if (fRes < minF) minF = fRes;
        if (fRes > maxF) maxF = fRes;
    }

    ok = (minF > CLAMP_LOW + 1e-4f) && (minF >= FACTOR_LOW) && (maxF <= FACTOR_HIGH);
    snprintf(d, sizeof(d), "min=%.4f max=%.4f (Clamp 0.25 nie erreicht)",
             minF, maxF);
    check(ok, "A3 Kein Clamp-Artefakt", d);

    pl_factor_resolver_destroy(&r);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* A4: Oktavfehler-Toleranz (einzelner f0 x2-Frame)                  */
/* ------------------------------------------------------------------ */
static void test_a4(void)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    int v;
    float minF = 1e9f, maxF = -1e9f, afterErr, recovered;
    char d[220];

    pl_poly_engine_prepare(e, (double)SR, 1, PL_POLY_FRAME_SIZE);
    pl_poly_engine_set_max_voices(e, 2);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_a4(e, (float)A4_HZ);
    pl_poly_engine_set_detected_f0(e, 0.0f, 0);
    v = pl_poly_engine_note_on(e, 48, 100);
    pl_poly_engine_set_detected_f0(e, (float)C3_HZ, 1);
    (void)poly_render_factor(e, v, 20, &minF, &maxF);   /* stabil ~1.0 */

    /* Ein einzelner Oktavfehler-Frame (f0 x2) -> muss verworfen werden. */
    pl_poly_engine_set_detected_f0(e, (float)(2.0 * C3_HZ), 1);
    afterErr = poly_render_factor(e, v, 5, &minF, &maxF);  /* ~13 ms */

    /* Zurueck zum korrekten Wert -> unveraendert. */
    pl_poly_engine_set_detected_f0(e, (float)C3_HZ, 1);
    recovered = poly_render_factor(e, v, 5, &minF, &maxF);

    snprintf(d, sizeof(d),
             "nachFehler=%.4f erholt=%.4f min=%.4f max=%.4f (Abw. <10%%)",
             afterErr, recovered, minF, maxF);
    check(fabsf(afterErr - 1.0f) <= 0.10f
          && fabsf(recovered - 1.0f) <= 0.10f
          && minF >= FACTOR_LOW && maxF <= FACTOR_HIGH,
          "A4 Oktavfehler-Toleranz", d);

    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* A5: Follow Input / Fixed A4 unveraendert (Regression)             */
/* ------------------------------------------------------------------ */
static void test_a5(void)
{
    PL_FactorResolver* rf = pl_factor_resolver_create();
    PL_FactorResolver* rx = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float f57, f69, x69, x81;
    char d[220];

    pl_factor_resolver_setSource(rf, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(rf, PL_REF_FOLLOW_INPUT);
    pl_factor_resolver_setDetectedF0(rf, 220.0f, 1);
    e = mk(PL_MIDIIN_NOTE_ON, 57, 100, 0);
    pl_factor_resolver_handleEvent(rf, &e);
    f57 = pl_factor_resolver_getTargetFactor(rf);
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(rf, &e);
    f69 = pl_factor_resolver_getTargetFactor(rf);

    pl_factor_resolver_setSource(rx, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(rx, PL_REF_FIXED_A4);
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(rx, &e);
    x69 = pl_factor_resolver_getTargetFactor(rx);
    e = mk(PL_MIDIIN_NOTE_ON, 81, 100, 0);
    pl_factor_resolver_handleEvent(rx, &e);
    x81 = pl_factor_resolver_getTargetFactor(rx);

    snprintf(d, sizeof(d),
             "Follow 57->%.4f 69->%.4f; Fixed 69->%.4f 81->%.4f",
             f57, f69, x69, x81);
    check(fabsf(f57 - 1.0f) < 1e-4f && fabsf(f69 - 2.0f) < 1e-4f
          && fabsf(x69 - 1.0f) < 1e-4f && fabsf(x81 - 2.0f) < 1e-4f,
          "A5 Follow Input / Fixed A4 unveraendert", d);

    pl_factor_resolver_destroy(&rf);
    pl_factor_resolver_destroy(&rx);
}

int main(void)
{
    printf("PitchLab Attack-Tests (A1-A5), SR=%d\n", SR);
    fflush(stdout);
    test_a1();
    test_a2();
    test_a3();
    test_a4();
    test_a5();

    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
