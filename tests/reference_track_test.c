/*
 * PitchLab - direkter Unit-Test fuer pl_reference_track (P3.1)
 *
 * Deckt die frueher indirekt ueber reference_test/reference_mode_test
 * gepruefte Aktivitaets- und Faktorlogik direkt ab:
 *   RT1 Stille -> inaktiv, neutraler Faktor 1.0
 *   RT2 100-ms-Belegung -> aktiv
 *   RT3 5 s gleichmaessiges Signal -> flackerfreie Hysterese
 *   RT4 Abfall unter die Aus-Schwelle -> inaktiv
 *   RT5 Faktorberechnung + Reset
 *   RT6 P0.10: laute Spitze -> Stille bleibt endlich (kein NaN im sumSq)
 *   RT7 RT-Guard: update_activity/set_f0 allokieren nicht
 *
 * Reines C11, deterministisch, ctest `reference_track` (Label core).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_reference_track.h"
#include "pl_rt_guard.h"

#define PL_RT_SR  ( 48000 )
#define PL_PI_D   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static void fill_sine(float* buf, int n, double freq, double amp)
{
    int i;
    for (i = 0; i < n; ++i)
        buf[i] = (float)(amp * sin(2.0 * PL_PI_D * freq * (double)i
                                     / (double)PL_RT_SR));
}

static void fill_const(float* buf, int n, float value)
{
    int i;
    for (i = 0; i < n; ++i)
        buf[i] = value;
}

int main(void)
{
    PL_ReferenceTrack* t = pl_reference_track_create();
    const int win = (int)(0.100 * (double)PL_RT_SR + 0.5);   /* 4800 */
    static float buf[8192];
    int i, activeAll;

    if (t == NULL) {
        printf("[FAIL] create\n");
        return 1;
    }
    pl_reference_track_prepare(t, (double)PL_RT_SR);

    /* RT1: initiale Stille -> inaktiv, neutral. */
    fill_const(buf, win, 0.0f);
    (void)pl_reference_track_update_activity(t, buf, win);
    {
        char d[180];
        snprintf(d, sizeof(d), "active=%d rms=%.6g factor=%.4f",
                 pl_reference_track_is_active(t),
                 (double)pl_reference_track_get_activity_rms(t),
                 (double)pl_reference_track_get_factor(t));
        check(!pl_reference_track_is_active(t)
              && pl_reference_track_get_factor(t) == 1.0f
              && !pl_reference_track_factor_valid(t)
              && !pl_reference_track_factor_ever_valid(t),
              "RT1 Stille inaktiv", d);
    }

    /* RT2: 100 ms Belegung -> aktiv. */
    fill_sine(buf, win, 440.0, 0.1);
    (void)pl_reference_track_update_activity(t, buf, win);
    check(pl_reference_track_is_active(t) == 1, "RT2 100 ms Belegung aktiv",
          NULL);

    /* RT3: 5 s ruhiges Signal oberhalb der Aus-Schwelle -> kein Flackern. */
    fill_sine(buf, 480, 220.0, 0.001);
    activeAll = 1;
    for (i = 0; i < 500; ++i) {
        if (!pl_reference_track_update_activity(t, buf, 480))
            activeAll = 0;
    }
    {
        char d[180];
        snprintf(d, sizeof(d), "activeAll=%d rms=%.6g",
                 activeAll, (double)pl_reference_track_get_activity_rms(t));
        check(activeAll && pl_reference_track_is_active(t),
              "RT3 5 s Hysterese flackerfrei", d);
    }

    /* RT4: unter die Aus-Schwelle abfallen -> inaktiv. */
    fill_const(buf, win, 0.0f);
    (void)pl_reference_track_update_activity(t, buf, win);
    check(!pl_reference_track_is_active(t)
          && !pl_reference_track_factor_valid(t),
          "RT4 Abfall inaktiv", NULL);

    /* RT5: Faktorberechnung + Reset. */
    fill_sine(buf, win, 440.0, 0.1);
    (void)pl_reference_track_update_activity(t, buf, win);
    pl_reference_track_set_f0(t, 110.0f, 1, 220.0f, 1);
    {
        char d[180];
        snprintf(d, sizeof(d), "factor=%.4f valid=%d ever=%d",
                 (double)pl_reference_track_get_factor(t),
                 pl_reference_track_factor_valid(t),
                 pl_reference_track_factor_ever_valid(t));
        check(fabsf(pl_reference_track_get_factor(t) - 2.0f) < 1e-4f
              && pl_reference_track_factor_valid(t)
              && pl_reference_track_factor_ever_valid(t),
              "RT5 Faktor 220/110 = 2.0", d);
    }
    pl_reference_track_reset(t);
    check(!pl_reference_track_is_active(t)
          && pl_reference_track_get_factor(t) == 1.0f
          && !pl_reference_track_factor_valid(t)
          && !pl_reference_track_factor_ever_valid(t),
          "RT5b Reset", NULL);

    /* RT6: P0.10 - laute Spitze, dann Stille. Die laufende Energiesumme
     * darf weder negativ noch NaN werden, und der Tracker muss sauber
     * deaktivieren. */
    {
        int finiteOk = 1;
        int offOk = 0;
        int k;
        fill_sine(buf, win, 220.0, 1.0e6);
        (void)pl_reference_track_update_activity(t, buf, win);
        if (!pl_reference_track_is_active(t))
            finiteOk = 0;
        fill_const(buf, win, 0.0f);
        for (k = 0; k < 3; ++k) {
            float rms = pl_reference_track_get_activity_rms(t);
            if (!isfinite(rms) || rms < 0.0f)
                finiteOk = 0;
            (void)pl_reference_track_update_activity(t, buf, win);
            rms = pl_reference_track_get_activity_rms(t);
            if (!isfinite(rms) || rms < 0.0f || isnan(rms))
                finiteOk = 0;
        }
        offOk = !pl_reference_track_is_active(t);
        check(finiteOk && offOk,
              "RT6 laute Spitze -> Stille endlich/inaktiv", NULL);
        (void)pl_reference_track_set_f0(t, NAN, 1, 1.0e9f, 1);
        check(isfinite(pl_reference_track_get_factor(t)),
              "RT6b Faktor bleibt endlich", NULL);
    }

    /* RT7: RT-Guard ueber die Audio-Aufrufe. */
    {
        int violations = -1;
        fill_sine(buf, 480, 220.0, 0.05);
        pl_rt_guard_reset();
        pl_rt_guard_enter("reference_track");
        for (i = 0; i < 200; ++i) {
            (void)pl_reference_track_update_activity(t, buf, 480);
            pl_reference_track_set_f0(t, 220.0f, 1, 330.0f, 1);
        }
        pl_rt_guard_exit();
        if (pl_rt_guard_mechanism_available()) {
            violations = pl_rt_guard_violation_count();
            check(violations == 0, "RT7 RT-Guard allokationsfrei", NULL);
        } else {
            check(1, "RT7 RT-Guard inaktiv (PL_RT_CHECK=OFF), Skip", NULL);
        }
    }

    pl_reference_track_destroy(&t);
    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
