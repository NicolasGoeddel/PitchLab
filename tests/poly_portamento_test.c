/*
 * PitchLab - Tests fuer WP-92 Teil B: polyphones Portamento.
 *
 * Faelle PP1-PP5:
 *
 *   PP1  Off ist bit-identisch zum Bestand: ein Note-On startet sofort auf dem
 *        Ziel-Faktor (kein Glide).
 *   PP2  Legato-Akkordwechsel C-E-G -> C-F-A (Vocoder UND WSOLA): C bleibt
 *        stehen, F startet auf E und gleitet nach oben, A startet auf G und
 *        gleitet nach oben.
 *   PP3  Legato-Fenster vs. Always: nach 300 ms Pause snappt Legato, Always
 *        gleitet aus der zuletzt gespielten Note - sowohl im Poly- als auch im
 *        Mono-/Takeover-Pfad.
 *   PP4  FREE-Audit: Pitch-Offset-Wechsel gleitet mit glideMs = 80 ms und
 *        steht mit glideMs = 0 ms sofort.
 *   PP5  RT-Guard (keine Allokation im Audio-Pfad) und Determinismus
 *        (zwei Laeufe byte-identisch).
 *
 * Die Faktoren werden ueber die Engine-Telemetrie gemessen
 * (pl_poly_engine_voice_smoothed_factor), nicht ueber Audio-Analyse. Das ist
 * der direkteste Beleg fuer den Startpunkt des Glides.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_poly_engine.h"
#include "pl_rt_guard.h"

#define PP_SR          ( 48000 )
#define PP_BLOCK       ( 128 )
#define PP_MAX_BLOCK   ( 512 )
#define PP_PI          ( 3.14159265358979323846 )
#define PP_NOTE_A4     ( 69 )

static int   g_failures;
static float g_phase;
static float g_inL[PP_BLOCK], g_inR[PP_BLOCK];
static float g_outL[PP_BLOCK], g_outR[PP_BLOCK];

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

static float note_factor(int note)
{
    return (float)exp2(((double)note - (double)PP_NOTE_A4) / 12.0);
}

/* Engine mit fester A4-Referenz (Faktor = 2^((note-69)/12)), damit Noten einen
 * eindeutigen, pruefbaren Ziel-Faktor haben. */
static PL_PolyEngine* make_engine(int motor, int portamento, float glideMs)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, PP_NOTE_A4);
    pl_poly_engine_set_max_voices(e, 8);
    pl_poly_engine_set_glide_ms(e, glideMs);
    pl_poly_engine_set_portamento_mode(e, portamento);
    pl_poly_engine_prepare(e, (double)PP_SR, 2, PP_MAX_BLOCK);
    return e;
}

static void process_blocks(PL_PolyEngine* e, int nBlocks,
                           float* capture, int capMax, int* capPos)
{
    int b, i;
    for (b = 0; b < nBlocks; ++b) {
        for (i = 0; i < PP_BLOCK; ++i) {
            g_phase += 2.0f * (float)PP_PI * 220.0f / (float)PP_SR;
            if (g_phase > 2.0f * (float)PP_PI)
                g_phase -= 2.0f * (float)PP_PI;
            g_inL[i] = 0.1f * (float)sin((double)g_phase);
            g_inR[i] = g_inL[i];
            g_outL[i] = 0.0f;
            g_outR[i] = 0.0f;
        }
        {
            const float* in[2];
            float* out[2];
            in[0] = g_inL;
            in[1] = g_inR;
            out[0] = g_outL;
            out[1] = g_outR;
            pl_poly_engine_process(e, in, out, 2, PP_BLOCK);
        }
        if (capture != NULL && capPos != NULL && capMax > 0
            && *capPos + PP_BLOCK <= capMax) {
            memcpy(capture + *capPos, g_outL,
                   (size_t)PP_BLOCK * sizeof(float));
            *capPos += PP_BLOCK;
        }
    }
}

static void process_ms(PL_PolyEngine* e, float ms)
{
    int n = (int)((ms * 0.001f * (float)PP_SR) / (float)PP_BLOCK + 0.5f);
    if (n < 1)
        n = 1;
    process_blocks(e, n, NULL, 0, NULL);
}

static float factor_of(PL_PolyEngine* e, int note)
{
    int v;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (pl_poly_engine_voice_note(e, v) == note)
            return pl_poly_engine_voice_smoothed_factor(e, v);
    }
    return -1.0f;
}

/* ------------------------------------------------------------------ */
/* PP1: Off = sofort auf dem Ziel (kein Glide)                        */
/* ------------------------------------------------------------------ */

static int test_pp1(void)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                   PL_PORTAMENTO_OFF, 80.0f);
    float f;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    f = factor_of(e, 60);
    ok = (f > 0.0f) && (fabsf(f - note_factor(60)) < 1.0e-4f);

    /* Auch nach etwas Audio bleibt der Faktor exakt am Ziel. */
    process_ms(e, 30.0f);
    {
        float f2 = factor_of(e, 60);
        ok = ok && (fabsf(f2 - note_factor(60)) < 1.0e-4f);
    }
    pl_poly_engine_destroy(&e);

    {
        char buf[180];
        snprintf(buf, sizeof(buf),
                 "Off: Startfaktor %.6f, Ziel %.6f (kein Glide)",
                 (double)f, (double)note_factor(60));
        return report("PP1", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/* PP2: Legato-Akkordwechsel C-E-G -> C-F-A                           */
/* ------------------------------------------------------------------ */

static int test_pp2_motor(int motor, const char* name)
{
    PL_PolyEngine* e = make_engine(motor, PL_PORTAMENTO_LEGATO, 80.0f);
    const float target60 = note_factor(60);
    const float target65 = note_factor(65);
    const float target69 = note_factor(69);
    const float start65 = note_factor(64);
    const float start69 = note_factor(67);
    float f60, f65, f69, f65b, f69b, f65end, f69end;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    /* Lange genug, dass der LEGATO-Glide des ersten Akkords (aus der jeweils
     * vorigen Note) eingeschwungen ist; glideMs ist eine Zeitkonstante. */
    process_ms(e, 1000.0f);

    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);
    process_ms(e, 30.0f);

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 69, 100);

    f60  = factor_of(e, 60);
    f65  = factor_of(e, 65);
    f69  = factor_of(e, 69);

    process_ms(e, 20.0f);
    f65b = factor_of(e, 65);
    f69b = factor_of(e, 69);

    process_ms(e, 400.0f);
    f65end = factor_of(e, 65);
    f69end = factor_of(e, 69);
    pl_poly_engine_destroy(&e);

    ok = (f60 > 0.0f && fabsf(f60 - target60) < 2.0e-3f)
      && (f65 > 0.0f && fabsf(f65 - start65) < 2.0e-3f)
      && (f69 > 0.0f && fabsf(f69 - start69) < 2.0e-3f)
      && (f65b > f65 + 2.0e-3f)
      && (f65b < target65 - 2.0e-3f)
      && (f69b > f69 + 2.0e-3f)
      && (f69b < target69 - 2.0e-3f)
      && (fabsf(f65end - target65) < 1.0e-2f)
      && (fabsf(f69end - target69) < 1.0e-2f);

    {
        char buf[300];
        snprintf(buf, sizeof(buf),
                 "%s: C=%.4f (Ziel %.4f), F=%.4f->%.4f->%.4f "
                 "(Start %.4f, Ziel %.4f), A=%.4f->%.4f->%.4f "
                 "(Start %.4f, Ziel %.4f)",
                 name, (double)f60, (double)target60,
                 (double)f65, (double)f65b, (double)f65end,
                 (double)start65, (double)target65,
                 (double)f69, (double)f69b, (double)f69end,
                 (double)start69, (double)target69);
        return report("PP2", ok, buf);
    }
}

static int test_pp2(void)
{
    int failures = 0;
    failures += test_pp2_motor(PL_VOICE_MOTOR_VOCODER, "Vocoder");
    failures += test_pp2_motor(PL_VOICE_MOTOR_WSOLA, "WSOLA");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP3: Legato-Fenster (150 ms) vs. Always                            */
/* ------------------------------------------------------------------ */

static void trigger_note(PL_PolyEngine* e, int note, int monoPath)
{
    if (monoPath) {
        if (pl_poly_engine_note_takeover(e, note) < 0)
            pl_poly_engine_note_on(e, note, 100);
    } else {
        pl_poly_engine_note_on(e, note, 100);
    }
}

static int pp3_case(int mode, int monoPath, const char* label)
{
    PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER, mode, 80.0f);
    const float targetG = note_factor(67);
    const float startC  = note_factor(60);
    float f, fEnd;
    int ok = 0;

    if (e == NULL)
        return 1;

    g_phase = 0.0f;
    trigger_note(e, 60, monoPath);
    process_ms(e, 200.0f);
    pl_poly_engine_note_off(e, 60);
    process_ms(e, 300.0f);            /* > 150 ms Pause */

    trigger_note(e, 67, monoPath);
    f = factor_of(e, 67);
    process_ms(e, 400.0f);
    fEnd = factor_of(e, 67);
    pl_poly_engine_destroy(&e);

    if (mode == PL_PORTAMENTO_LEGATO) {
        ok = (f > 0.0f) && (fabsf(f - targetG) < 1.0e-3f);
    } else {
        ok = (f > 0.0f) && (fabsf(f - startC) < 2.0e-3f)
          && (fabsf(fEnd - targetG) < 1.0e-2f);
    }

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "%s (%s): Start %.4f, Ende %.4f (Ziel G4 %.4f, C4 %.4f)",
                 label, monoPath ? "Mono/Takeover" : "Poly/Note-On",
                 (double)f, (double)fEnd, (double)targetG, (double)startC);
        return report("PP3", ok, buf);
    }
}

static int test_pp3(void)
{
    int failures = 0;
    failures += pp3_case(PL_PORTAMENTO_LEGATO, 0, "Legato");
    failures += pp3_case(PL_PORTAMENTO_LEGATO, 1, "Legato");
    failures += pp3_case(PL_PORTAMENTO_ALWAYS, 0, "Always");
    failures += pp3_case(PL_PORTAMENTO_ALWAYS, 1, "Always");
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP4: FREE-Audit (Pitch-Offset mit und ohne Glide)                  */
/* ------------------------------------------------------------------ */

static int test_pp4(void)
{
    int failures = 0;
    const float offsetSemis = 2.0f;
    const float ratio = (float)exp2((double)offsetSemis / 12.0);

    /* (a) glideMs = 80: weich nachfuehren. */
    {
        PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_OFF, 80.0f);
        float f0 = 0.0f, f1 = 0.0f, f2 = 0.0f, target = 0.0f;
        int ok = 0;
        if (e != NULL) {
            g_phase = 0.0f;
            pl_poly_engine_hold_note(e, 60);
            process_ms(e, 200.0f);
            f0 = factor_of(e, 60);
            target = f0 * ratio;
            pl_poly_engine_set_pitch_offset_semitones(e, offsetSemis);
            process_ms(e, 20.0f);
            f1 = factor_of(e, 60);
            process_ms(e, 400.0f);
            f2 = factor_of(e, 60);
            pl_poly_engine_destroy(&e);
            ok = (f0 > 0.0f)
              && (f1 > f0 + 2.0e-3f)
              && (f1 < target - 2.0e-3f)
              && (fabsf(f2 - target) < 1.0e-2f);
        }
        {
            char buf[240];
            snprintf(buf, sizeof(buf),
                     "FREE glide 80 ms: %.4f -> %.4f -> %.4f (Ziel %.4f)",
                     (double)f0, (double)f1, (double)f2, (double)target);
            failures += report("PP4a", ok, buf);
        }
    }

    /* (b) glideMs = 0: sofort am Ziel. */
    {
        PL_PolyEngine* e = make_engine(PL_VOICE_MOTOR_VOCODER,
                                       PL_PORTAMENTO_OFF, 0.0f);
        float f0 = 0.0f, f1 = 0.0f, target = 0.0f;
        int ok = 0;
        if (e != NULL) {
            g_phase = 0.0f;
            pl_poly_engine_hold_note(e, 60);
            process_ms(e, 200.0f);
            f0 = factor_of(e, 60);
            target = f0 * ratio;
            pl_poly_engine_set_pitch_offset_semitones(e, offsetSemis);
            process_ms(e, 20.0f);
            f1 = factor_of(e, 60);
            pl_poly_engine_destroy(&e);
            ok = (f0 > 0.0f) && (fabsf(f1 - target) < 1.0e-3f);
        }
        {
            char buf[220];
            snprintf(buf, sizeof(buf),
                     "FREE glide 0 ms: %.4f -> %.4f (Ziel %.4f, sofort)",
                     (double)f0, (double)f1, (double)target);
            failures += report("PP4b", ok, buf);
        }
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* PP5: Determinismus + RT-Guard                                      */
/* ------------------------------------------------------------------ */

#define PP_CAP_BLOCKS  ( 120 )
#define PP_CAP_SAMPLES ( PP_CAP_BLOCKS * PP_BLOCK )

static void run_scenario(PL_PolyEngine* e, float* capture)
{
    int pos = 0;

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    process_blocks(e, 20, capture, PP_CAP_SAMPLES, &pos);

    pl_poly_engine_note_off(e, 60);
    pl_poly_engine_note_off(e, 64);
    pl_poly_engine_note_off(e, 67);
    process_blocks(e, 12, capture, PP_CAP_SAMPLES, &pos);

    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 69, 100);
    process_blocks(e, 80, capture, PP_CAP_SAMPLES, &pos);
}

static int test_pp5(void)
{
    static float runA[PP_CAP_SAMPLES];
    static float runB[PP_CAP_SAMPLES];
    PL_PolyEngine* a;
    PL_PolyEngine* b;
    int violations = -1;
    int same;

    memset(runA, 0, sizeof(runA));
    memset(runB, 0, sizeof(runB));

    a = make_engine(PL_VOICE_MOTOR_VOCODER, PL_PORTAMENTO_LEGATO, 80.0f);
    b = make_engine(PL_VOICE_MOTOR_VOCODER, PL_PORTAMENTO_LEGATO, 80.0f);
    if (a == NULL || b == NULL) {
        pl_poly_engine_destroy(&a);
        pl_poly_engine_destroy(&b);
        return 1;
    }

    /* Lauf A: kompletter Audio-Pfad inkl. Noten-Events unter dem RT-Guard. */
    g_phase = 0.0f;
    pl_rt_guard_reset();
    pl_rt_guard_enter("poly portamento scenario");
    run_scenario(a, runA);
    pl_rt_guard_exit();
    violations = pl_rt_guard_violation_count();

    /* Lauf B: identisch, ohne Guard -> byte-identisch. */
    g_phase = 0.0f;
    run_scenario(b, runB);

    same = (memcmp(runA, runB, sizeof(runA)) == 0);
    pl_poly_engine_destroy(&a);
    pl_poly_engine_destroy(&b);

    {
        char buf[220];
        int ok = same && violations == 0;
        snprintf(buf, sizeof(buf),
                 "Determinismus=%s, RT-Verstoesse=%d",
                 same ? "byte-identisch" : "ABWEICHUNG", violations);
        return report("PP5", ok, buf);
    }
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("WP-92 Portamento-Tests (PP1-PP5), SR=%d Hz\n", PP_SR);

    g_failures += test_pp1();
    g_failures += test_pp2();
    g_failures += test_pp3();
    g_failures += test_pp4();
    g_failures += test_pp5();

    if (g_failures == 0)
        printf("poly_portamento: ALLE Tests PASS\n");
    else
        printf("poly_portamento: %d Test(s) FAIL\n", g_failures);

    return (g_failures == 0) ? 0 : 1;
}
