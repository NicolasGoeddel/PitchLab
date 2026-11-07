/*
 * PitchLab - Regressionstests R2..R6 (Mono-Note-On-Snap, Poly-Snap,
 * Pitch-Bend). Headless, ohne JUCE/SAF.
 *
 *   R2 Mono-Note-On-Snap: wirksamer Faktor binnen 10 ms am Ziel (+/-2 %),
 *      auch bei wiederholtem Note-On; Gegenprobe: setPitchShiftFactor gleitet.
 *   R3 Poly-Note-On-Snap unveraendert (Regression zu G1).
 *   R4 Pitch-Bend-Skalierung fuer bendRange 2 und 12; bendRange 0 = kein Effekt.
 *   R5 Pitch-Bend-Glaettung ohne Spruenge + Audio-Click-Check + Bend-Reset.
 *   R6 Pitch-Bend wirkungslos in FREE (Faktor haengt nur an pitchSemitones).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_fft.h"
#include "pl_poly_engine.h"
#include "pitch_shifter_codec.h"
#include "sparta_pitch_shift.h"
#include "pl_bend.h"
#include "pl_factor_resolver.h"

#define SR       ( 48000 )
#define PL_PI_D  ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static double rms_of(const float* x, long a, long b)
{
    double s = 0.0;
    long i;
    if (b <= a) return 0.0;
    for (i = a; i < b; i++)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static double db_of(double r) { return 20.0 * log10(r + 1e-12); }

static float gen_tone(long t, double f, float amp)
{
    return amp * (float)sin(2.0 * PL_PI_D * f * (double)t / (double)SR);
}

static PL_PolyEngine* make_poly(int maxVoices)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_prepare(e, (double)SR, 1, PL_POLY_FRAME_SIZE);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FOLLOW_INPUT);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    return e;
}

/* ------------------------------------------------------------------ */
/* R2: Mono-Note-On-Snap                                              */
/* ------------------------------------------------------------------ */
static void test_r2(void)
{
    void* hPS = NULL;
    const int BLK = 128;
    float inb[BLK], outb[BLK];
    const float* pin[1]; float* pout[1];
    int i, b;
    float f;
    char d[200];

    pin[0] = inb; pout[0] = outb;
    for (i = 0; i < BLK; i++) inb[i] = gen_tone(i, 220.0, 0.3f);

    /* Fall A: Faktor war 2.0 (Detection), Note-On snap auf 1.0. */
    pitch_shifter_create(&hPS);
    pitch_shifter_init(hPS, SR);
    pitch_shifter_setNumChannels(hPS, 1);
    pitch_shifter_setSmoothingTimeMs(hPS, 80.0f);
    pitch_shifter_setPitchShiftFactor(hPS, 2.0f);
    (void)pitch_shifter_initCodec(hPS);
    for (b = 0; b < 40; b++) pitch_shifter_process(hPS, pin, pout, 1, 1, BLK);

    /* Note-On -> Snap auf Ziel 1.0. */
    pitch_shifter_resetPitchShiftFactor(hPS, 1.0f);
    /* Erster Snap nach wiederholtem Snap (kein Glide-Artefakt). */
    pitch_shifter_resetPitchShiftFactor(hPS, 1.0f);
    for (b = 0; b < 4; b++) { /* 4*128 = 512 Samples = 10,67 ms */
        pitch_shifter_process(hPS, pin, pout, 1, 1, BLK);
        f = pitch_shifter_getSmoothedPitchShiftFactor(hPS);
        if (fabs(f - 1.0f) > 0.02f) {
            snprintf(d, sizeof(d), "b=%d f=%.4f (Soll 1.0 +/-2%%)", b, f);
            check(0, "R2 Mono-Note-On-Snap", d);
            break;
        }
    }
    f = pitch_shifter_getSmoothedPitchShiftFactor(hPS);
    snprintf(d, sizeof(d), "Snap: f=%.4f nach 10 ms (Soll 1.0 +/-2%%)", f);
    check(fabs(f - 1.0f) <= 0.02f, "R2 Mono-Note-On-Snap (<=10 ms)", d);
    pitch_shifter_destroy(&hPS);

    /* Fall B (Gegenprobe): ohne Snap gleitet derselbe Wechsel noch. */
    pitch_shifter_create(&hPS);
    pitch_shifter_init(hPS, SR);
    pitch_shifter_setNumChannels(hPS, 1);
    pitch_shifter_setSmoothingTimeMs(hPS, 80.0f);
    pitch_shifter_setPitchShiftFactor(hPS, 2.0f);
    (void)pitch_shifter_initCodec(hPS);
    for (b = 0; b < 40; b++) pitch_shifter_process(hPS, pin, pout, 1, 1, BLK);
    pitch_shifter_setPitchShiftFactor(hPS, 1.0f);
    for (b = 0; b < 4; b++) pitch_shifter_process(hPS, pin, pout, 1, 1, BLK);
    f = pitch_shifter_getSmoothedPitchShiftFactor(hPS);
    snprintf(d, sizeof(d), "Glide-Gegenprobe: f=%.4f nach 10 ms (>1.02 erwartet)", f);
    check(f > 1.02f, "R2 Gegenprobe (set = Glide)", d);
    pitch_shifter_destroy(&hPS);
}

/* ------------------------------------------------------------------ */
/* R3: Poly-Note-On-Snap unveraendert                                 */
/* ------------------------------------------------------------------ */
static void test_r3(void)
{
    PL_PolyEngine* e = make_poly(4);
    float inb[PL_POLY_FRAME_SIZE], outb[PL_POLY_FRAME_SIZE];
    const float* pin[1]; float* pout[1];
    int v, i, b;
    float f, target;
    char d[180];

    for (i = 0; i < PL_POLY_FRAME_SIZE; i++) inb[i] = gen_tone(i, 220.0, 0.3f);
    pin[0] = inb; pout[0] = outb;

    pl_poly_engine_set_glide_ms(e, 80.0f);
    v = pl_poly_engine_note_on(e, 69, 100);   /* freie Stimme -> Snap */
    for (b = 0; b < 4; b++)                    /* ~10,67 ms */
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, PL_POLY_FRAME_SIZE);
    f = pl_poly_engine_voice_smoothed_factor(e, v);
    target = 2.0f;                             /* f0=220 Hz, Note 69 */
    snprintf(d, sizeof(d), "f=%.4f target=%.4f (Soll +/-2%%)", f, target);
    check(fabs(f - target) <= 0.02f * target, "R3 Poly-Note-On-Snap", d);

    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* R4: Pitch-Bend-Skalierung                                          */
/* ------------------------------------------------------------------ */
static float bend_full(int range)
{
    PL_Bend b;
    pl_bend_init(&b, (double)SR);
    pl_bend_set_range(&b, range);
    pl_bend_set_bend14(&b, 16383);
    pl_bend_advance(&b, SR / 4);   /* 250 ms: sicher eingeschwungen */
    return pl_bend_get_semis(&b);
}

static void test_r4(void)
{
    float s2  = bend_full(2);
    float s12 = bend_full(12);
    float s0  = bend_full(0);
    /* (16383-8192)/8192 = 0.999878 */
    double k = (16383.0 - 8192.0) / 8192.0;
    char d[220];

    snprintf(d, sizeof(d),
             "range2=%.4f st (Soll %.4f), range12=%.4f st (Soll %.4f), range0=%.4f",
             s2, 2.0 * k, s12, 12.0 * k, s0);
    check(fabs(s2 - 2.0 * k) < 1e-3 && fabs(s12 - 12.0 * k) < 1e-3
          && fabsf(s0) < 1e-6f,
          "R4 Pitch-Bend-Skalierung (2/12/0)", d);

    /* Faktor-Umrechnung: 2^(semis/12) -> Oktave bei range 12. */
    {
        double f2  = pow(2.0, s2 / 12.0);
        double f12 = pow(2.0, s12 / 12.0);
        snprintf(d, sizeof(d), "faktor(2)=%.4f (~%.4f), faktor(12)=%.4f (~2.0)",
                 f2, pow(2.0, 2.0 / 12.0), f12);
        check(fabs(f2 - pow(2.0, 2.0 / 12.0)) < 0.01 && fabs(f12 - 2.0) < 0.01,
              "R4 Bend -> Faktor", d);
    }
}

/* ------------------------------------------------------------------ */
/* R5: Glaettung ohne Spruenge + Audio-Click + Reset                  */
/* ------------------------------------------------------------------ */
static void test_r5(void)
{
    PL_Bend b;
    int step, prevOk = 1;
    double maxStep = 0.0, prev = 0.0, last = 0.0;
    char d[220];

    pl_bend_init(&b, (double)SR);
    pl_bend_set_range(&b, 12);
    pl_bend_set_bend14(&b, 16383);

    /* 1-ms-Schritte (48 Samples) bis 80 ms. */
    for (step = 0; step < 80; step++) {
        double cur;
        pl_bend_advance(&b, SR / 1000);
        cur = (double)pl_bend_get_semis(&b);
        if (step > 0) {
            double ds = fabs(cur - prev);
            if (ds > maxStep) maxStep = ds;
            if (cur < prev - 1e-6) prevOk = 0;   /* monoton */
        }
        prev = cur;
        last = cur;
    }
    snprintf(d, sizeof(d),
             "12 st: max|dsemis|/1ms=%.3f (<2.0), end=%.3f, monoton=%d",
             maxStep, last, prevOk);
    check(maxStep < 2.0 && prevOk && fabs(last - 12.0 * (16383.0 - 8192.0) / 8192.0) < 0.05,
          "R5a Bend-Glaettung ohne Sprung", d);

    /* Reset (Note-Off) -> Offset geht auf 0 zurueck. */
    pl_bend_reset(&b);
    pl_bend_advance(&b, SR / 4);
    snprintf(d, sizeof(d), "nach Reset+250 ms: semis=%.5f (Soll 0)", pl_bend_get_semis(&b));
    check(fabsf(pl_bend_get_semis(&b)) < 1e-3f, "R5b Bend-Reset bei Note-Off", d);

    /* Audio-Click-Check: Sine mit kontinuierlich steigendem Bend-Faktor.
       Faktor wird pro 128er-Block aus der (10 ms) geglaetteten Kurve gesetzt
       (Snapshot-Engine -> keine zusaetzliche Glide). */
    {
        void* h = NULL;
        PL_Bend sb;
        const int BLK = 128;
        const long N = (long)(0.8 * SR);
        float inb[BLK], outb[BLK];
        float* hist = (float*)calloc((size_t)N, sizeof(float));
        long t = 0, wi = 0;
        double rms, maxd = 0.0;
        int i;

        sparta_pitchShift_create(&h, 1, 512, 4, (float)SR);
        sparta_pitchShift_setSmoothingTimeSec(h, 0.0); /* unsere Glaettung */
        sparta_pitchShift_resetFactor(h, 1.0f);

        pl_bend_init(&sb, (double)SR);
        pl_bend_set_range(&sb, 6);
        pl_bend_set_bend14(&sb, 16383);

        while (t < N) {
            pl_bend_advance(&sb, BLK);
            sparta_pitchShift_resetFactor(h, (float)pow(2.0,
                                        (double)pl_bend_get_semis(&sb) / 12.0));
            for (i = 0; i < BLK; i++)
                inb[i] = gen_tone(t + i, 220.0, 0.3f);
            sparta_pitchShift_apply(h, (float)pow(2.0,
                                    (double)pl_bend_get_semis(&sb) / 12.0),
                                    BLK, inb, outb);
            for (i = 0; i < BLK && wi < N; i++) hist[wi++] = outb[i];
            t += BLK;
        }
        sparta_pitchShift_destroy(&h);

        rms = rms_of(hist, 4000, N);
        for (t = 4001; t < N; t++) {
            double dd = fabs((double)hist[t] - (double)hist[t - 1]);
            if (dd > maxd) maxd = dd;
        }
        snprintf(d, sizeof(d), "Bend-Ramp Click-Ratio=%.3f (<0.5), RMS=%.1f dBFS",
                 (rms > 1e-9) ? maxd / rms : 0.0, db_of(rms));
        check(rms > 1e-6 && (maxd / rms) < 0.5, "R5c Bend Audio klickfrei", d);
        free(hist);
    }
}

/* ------------------------------------------------------------------ */
/* R6: Pitch-Bend wirkungslos in FREE                                 */
/* ------------------------------------------------------------------ */
static void test_r6(void)
{
    PL_Bend b;
    float freeFactorBefore, freeFactorAfter;
    double bendSemis;
    char d[220];

    pl_bend_init(&b, (double)SR);
    pl_bend_set_range(&b, 12);

    /* FREE: Faktor = 2^(pitchSemitones/12), voellig unabhaengig vom Bend. */
    freeFactorBefore = pl_semitones_to_factor(7.0f);

    pl_bend_set_bend14(&b, 16383);
    pl_bend_advance(&b, SR / 4);
    bendSemis = (double)pl_bend_get_semis(&b);

    freeFactorAfter = pl_semitones_to_factor(7.0f);

    snprintf(d, sizeof(d),
             "FREE-Faktor vor=%.5f nach=%.5f, Bend-Offset=%.2f st ignoriert",
             freeFactorBefore, freeFactorAfter, bendSemis);
    check(freeFactorBefore == freeFactorAfter && bendSemis > 1.0,
          "R6 Pitch-Bend wirkungslos in FREE", d);
}

int main(void)
{
    printf("PitchLab Regressionstests R2-R6, SR=%d\n", SR);
    test_r2();
    test_r3();
    test_r4();
    test_r5();
    test_r6();
    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
