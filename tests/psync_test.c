/*
 * PitchLab - Test der pitch-synchronen FFT-Engine (dritter Motor).
 *
 * Reines C11, gegen pl_dsp. Prueft:
 *   P1  Grundfunktion: Verschiebung um Faktor 2 ergibt die doppelte Tonhoehe,
 *       Faktor 1 die gleiche (jeweils ueber Nulldurchgaenge gemessen).
 *   P2  Stetigkeit: kein NaN/Inf, keine Allokation im Audio-Pfad (RT-Guard).
 *   P3  Latenz: gemeldete Latenz ist ueber verschiedene Tonhoehen KONSTANT und
 *       der gemessene Impuls-Einsatz liegt genau auf diesem Wert (130 vs 440 Hz).
 *   P4  Fensterbegrenzung: eine hohe Obergrenze erlaubt ein laengeres Fenster
 *       als eine niedrige (Parameter wirkt).
 *   P5  Stille: Ausgang bleibt endlich und (bis auf Rundung) null.
 */
#include "pl_psync.h"
#include "pl_poly_engine.h"
#include "support/pl_rt_guard.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PL_SR      ( 48000.0 )
#define PL_BLOCK   ( 128 )
#define PL_N       ( 96000 )

static int g_fail = 0;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            ++g_fail;                                                  \
        }                                                              \
    } while (0)

/* Frequenzschaetzung ueber Nulldurchgaenge (aufsteigend). */
static double estimate_freq(const float* x, int n, double sr)
{
    int i, cross = 0;
    double first = -1.0, last = -1.0;
    for (i = 1; i < n; ++i) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f) {
            double t = (double)(i - 1)
                     + (-(double)x[i - 1]) / ((double)x[i] - (double)x[i - 1]);
            if (first < 0.0) first = t;
            last = t;
            cross++;
        }
    }
    if (cross < 2) return 0.0;
    return (double)(cross - 1) * sr / (last - first);
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!(isfinite(x[i])))
            return 0;
    return 1;
}

/* Rendert eine Sinus-Eingabe durch die Engine. Rueckgabe: gemeldete Latenz. */
static int render_sine(double f0, float factor, int windowMs,
                       float* out, int n)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, windowMs);
    float inbuf[PL_BLOCK];
    const float* pin[1];
    float* pout[1];
    int pos, i, lat;

    if (p == NULL) { printf("create failed\n"); return -1; }
    pl_psync_set_factor(p, factor);
    pl_psync_set_period(p, (float)(PL_SR / f0));
    lat = pl_psync_latency(p);

    for (pos = 0; pos < n; pos += PL_BLOCK) {
        int len = (PL_BLOCK < n - pos) ? PL_BLOCK : (n - pos);
        for (i = 0; i < len; ++i)
            inbuf[i] = 0.3f * (float)sin(2.0 * M_PI * (f0 / PL_SR)
                                         * (double)(pos + i));
        pin[0] = inbuf;
        pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
    }
    pl_psync_destroy(&p);
    return lat;
}

/* Erster Ausgangs-Index mit |x| ueber der Schwelle (Impuls-Antwort). */
static int first_onset(const float* x, int n, float thr)
{
    int i;
    for (i = 0; i < n; ++i)
        if (fabsf(x[i]) > thr)
            return i;
    return -1;
}

static int impulse_latency(double f0, float factor, int windowMs)
{
    PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, windowMs);
    float* out = (float*)calloc(PL_N, sizeof(float));
    float inbuf[PL_BLOCK];
    const float* pin[1];
    float* pout[1];
    int pos, i, onset = -1;

    if (p == NULL || out == NULL) { free(out); pl_psync_destroy(&p); return -1; }
    pl_psync_set_factor(p, factor);
    pl_psync_set_period(p, (float)(PL_SR / f0));

    for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
        int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
        for (i = 0; i < len; ++i)
            inbuf[i] = ((pos + i) == 0) ? 1.0f : 0.0f;
        pin[0] = inbuf;
        pout[0] = out + pos;
        pl_psync_process(p, pin, pout, 1, len);
    }
    onset = first_onset(out, PL_N, 1.0e-3f);
    pl_psync_destroy(&p);
    free(out);
    return onset;
}

int main(void)
{
    float* out = (float*)calloc(PL_N, sizeof(float));
    double f;
    int i;

    if (out == NULL) { printf("calloc failed\n"); return 1; }
    printf("psync: Start\n");

    /* P1: Grundfunktion (Tonhoehe). */
    render_sine(220.0, 2.0f, 40, out, PL_N);
    f = estimate_freq(out + 40000, 40000, PL_SR);
    printf("  P1 220Hz x2 -> %.1f Hz\n", f);
    CHECK(fabs(f - 440.0) < 440.0 * 0.02);

    render_sine(220.0, 1.0f, 40, out, PL_N);
    f = estimate_freq(out + 40000, 40000, PL_SR);
    printf("  P1 220Hz x1 -> %.1f Hz\n", f);
    CHECK(fabs(f - 220.0) < 220.0 * 0.02);

    /* P2: Stetigkeit + keine Allokation im Audio-Pfad. */
    {
        PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        int pos, ok = 1;

        for (i = 0; i < PL_N; ++i)
            out[i] = (float)sin(2.0 * M_PI * 300.0 * (double)i / PL_SR);
        pl_psync_set_factor(p, 1.5f);
        pl_psync_set_period(p, (float)(PL_SR / 300.0));

        pl_rt_guard_reset();
        pl_rt_guard_enter("psync process");
        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
            for (i = 0; i < len; ++i) inbuf[i] = out[pos + i];
            pin[0] = inbuf; pout[0] = out + pos;
            pl_psync_process(p, pin, pout, 1, len);
        }
        pl_rt_guard_exit();
        pl_psync_destroy(&p);

        ok = all_finite(out, PL_N);
        printf("  P2 finite=%d alloc violations=%d (mechanism=%d)\n",
               ok, pl_rt_guard_violation_count(),
               pl_rt_guard_mechanism_available());
        CHECK(ok);
        if (pl_rt_guard_mechanism_available())
            CHECK(pl_rt_guard_violation_count() == 0);
    }

    /* P3: gemeldete und gemessene Latenz, konstant ueber die Tonhoehe. */
    {
        int reported = pl_psync_nominal_latency(40, PL_SR);
        int o130 = impulse_latency(130.0, 1.0f, 40);
        int o440 = impulse_latency(440.0, 1.0f, 40);
        printf("  P3 reported=%d onset130=%d onset440=%d\n",
               reported, o130, o440);
        CHECK(reported > 0);
        CHECK(o130 == reported);
        CHECK(o440 == reported);
        CHECK(o130 == o440);   /* das ist die Kernaussage: gleiche Latenz */
    }

    /* P4: Fensterbegrenzung wirkt (hohe Obergrenze erlaubt laengeres Fenster). */
    {
        PL_Psync* a = pl_psync_create(1, PL_SR, PL_BLOCK, 5);
        PL_Psync* b = pl_psync_create(1, PL_SR, PL_BLOCK, 100);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        float tmp[PL_BLOCK];
        int j;

        for (j = 0; j < PL_BLOCK; ++j) inbuf[j] = 0.1f;
        pin[0] = inbuf; pout[0] = tmp;
        pl_psync_set_period(a, (float)(PL_SR / 80.0));
        pl_psync_set_period(b, (float)(PL_SR / 80.0));
        pl_psync_process(a, pin, pout, 1, PL_BLOCK);
        pl_psync_process(b, pin, pout, 1, PL_BLOCK);
        printf("  P4 window 5ms=%d  100ms=%d\n",
               pl_psync_window_samples(a), pl_psync_window_samples(b));
        CHECK(pl_psync_window_samples(a) > 0);
        CHECK(pl_psync_window_samples(a) < pl_psync_window_samples(b));
        pl_psync_destroy(&a);
        pl_psync_destroy(&b);
    }

    /* P5: Stille bleibt sauber. */
    {
        PL_Psync* p = pl_psync_create(1, PL_SR, PL_BLOCK, 40);
        float inbuf[PL_BLOCK];
        const float* pin[1];
        float* pout[1];
        float tmp[PL_BLOCK];
        int pos, j, ok = 1;

        for (j = 0; j < PL_BLOCK; ++j) inbuf[j] = 0.0f;
        pl_psync_set_factor(p, 2.0f);
        pl_psync_set_period(p, 0.0f);   /* unvoiced */
        pin[0] = inbuf; pout[0] = tmp;
        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            pl_psync_process(p, pin, pout, 1, PL_BLOCK);
            for (j = 0; j < PL_BLOCK; ++j)
                if (!(isfinite(tmp[j])) || fabsf(tmp[j]) > 1.0e-6f) ok = 0;
        }
        printf("  P5 silence clean=%d\n", ok);
        CHECK(ok);
        pl_psync_destroy(&p);
    }

    /* P6: Integration ueber die Poly-Engine - der dritte Motor ist WIRKLICH
     * hoerbar (nicht nur der Direktpfad). Faktor 2 per Note 81 bei A4=440,
     * dryWet = 0 % (reiner Wet-Pfad), gemessene Tonhoehe ~440 Hz bei 220 Hz
     * Eingang. Damit ist belegt: Motor-Auswahl, Voice-Aufbau, Verarbeitung und
     * Latenz-Ausgleich greifen zusammen. */
    {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float* in = (float*)calloc(PL_N, sizeof(float));
        float* po = (float*)calloc(PL_N, sizeof(float));
        const float* pin[1];
        float* pout[1];
        int pos, j;

        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSYNC);
        pl_poly_engine_set_psync_window_ms(eng, 40);
        pl_poly_engine_prepare(eng, PL_SR, 1, PL_BLOCK);
        pl_poly_engine_set_dry_wet(eng, 1.0f);   /* 100 % Wet: reiner Motor */
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_a4(eng, 440.0f);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_note_on(eng, 81, 100);   /* +12 HT -> Faktor 2 */

        for (j = 0; j < PL_N; ++j)
            in[j] = 0.3f * (float)sin(2.0 * M_PI * 220.0 * (double)j / PL_SR);

        for (pos = 0; pos < PL_N; pos += PL_BLOCK) {
            int len = (PL_BLOCK < PL_N - pos) ? PL_BLOCK : (PL_N - pos);
            pin[0] = in + pos;
            pout[0] = po + pos;
            pl_poly_engine_process(eng, pin, pout, 1, len);
        }
        f = estimate_freq(po + 50000, 30000, PL_SR);
        printf("  P6 poly motor=PSYNC 220Hz -> %.1f Hz (want ~440)\n", f);
        CHECK(fabs(f - 440.0) < 440.0 * 0.05);
        pl_poly_engine_destroy(&eng);
        free(in);
        free(po);
    }

    free(out);

    if (g_fail == 0) {
        printf("psync: PASS\n");
        return 0;
    }
    printf("psync: FAIL (%d Befund(e))\n", g_fail);
    return 1;
}
