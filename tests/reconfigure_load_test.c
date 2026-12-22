/*
 * PitchLab - WP-28: Last-/Callback-Zeit-Harness fuer Rekonfiguration
 *
 * Reproduziert die Diagnose-Messung (8 klingende Noten, Zyklus 4096<->1024)
 * headless gegen den Swap-Layer und berichtet die Callback-Zeit (Mittel/p99/Max)
 * je Blockgroesse 64/128/256.
 *
 * WICHTIG: Dies ist ein MESS-Harness mit WEICHEN Report-Schwellen (nur Ausgabe).
 * Hart fehlgeschlagen wird ausschliesslich bei einem STRUKTURELLEN Verstoss:
 *   - das Catch-Up-Priming fuehrt in einem Callback mehr als `2 * block`
 *     Samples in die neue Engine ein
 *     (pl_poly_swap_last_prime_samples() > 2 * block),
 *   - prime_remaining wird negativ.
 *
 * Erwartung gemaess Diagnose: der Priming-Peak liegt jetzt im Bereich der
 * Steady-State-Kosten (deutlich unter Budget), statt eines einzelnen
 * 12-13-ms-Ausreissers. Die tatsaechlichen Zahlen werden ausgegeben; es wird
 * nichts beschoenigt.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "pl_poly_swap.h"
#include "pl_latency.h"

#define SR    ( 48000 )
#define FRAME ( PL_POLY_FRAME_SIZE )
#define NOTES ( 8 )
#define MAXT  ( 200000 )

static double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec * 1e-3;
}

static int cmp_double(const void* a, const void* b)
{
    double x = *(const double*)a;
    double y = *(const double*)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

static float gen_sine(long t)
{
    return 0.3f * (float)sin(2.0 * 3.14159265358979323846 * 220.0
                             * (double)t / (double)SR);
}

static void setup_musical(PL_PolySwap* s)
{
    pl_poly_swap_set_reference(s, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_swap_set_pitch_snap(s, 0.0f);
    pl_poly_swap_set_a4(s, 440.0f);
    pl_poly_swap_set_detected_f0(s, 220.0f, 1);
    pl_poly_swap_set_dry_wet(s, 1.0f);
    pl_poly_swap_set_mix_mode(s, PL_MIX_SUM_1_OVER_N);
    pl_poly_swap_set_spread(s, 0.0f);
    pl_poly_swap_set_max_voices(s, NOTES);
}

/* Ein Callback. Rueckgabe 0 bei strukturellem Verstoss. */
static int process_call(PL_PolySwap* s, long* phase, int block,
                        float* outb, double* t_us)
{
    float inb[512];
    const float* pin[1];
    float* pout[1];
    double t0, t1;
    int i, lp, rem;

    for (i = 0; i < block; i++)
        inb[i] = gen_sine(*phase + i);
    *phase += block;

    pin[0]  = inb;
    pout[0] = outb;

    t0 = now_us();
    pl_poly_swap_process(s, (const float* const*)pin, pout, 1, block);
    t1 = now_us();

    if (t_us != NULL)
        *t_us = t1 - t0;

    lp  = pl_poly_swap_last_prime_samples(s);
    rem = pl_poly_swap_prime_remaining(s);
    /* Catch-Up-Priming (B3): bis zu 2x Block-Budget je Callback. */
    if (lp > 2 * block || rem < 0)
        return 0;
    return 1;
}

static void run_case(int block)
{
    PL_PolySwap* s = pl_poly_swap_create();
    static double times[MAXT];
    int nTimes = 0, structural = 1;
    long phase = 0;
    float outb[512];
    int cycle, k;
    double budget = (double)block * 1e6 / (double)SR;
    const double warmSec = 0.3;
    const double measSec = 0.20;

    pl_poly_swap_prepare(s, SR, 1, block, 4096, 4, NOTES);
    setup_musical(s);
    pl_poly_swap_set_enabled(s, 1);
    for (k = 0; k < NOTES; k++)
        pl_poly_swap_note_on(s, 57 + k, 100);

    while (phase < (long)(warmSec * SR))
        structural &= process_call(s, &phase, block, outb, NULL);

    /* Steady-State-Referenz OHNE Rekonfiguration (isoliert die Grundlast der
     * Engine von Priming/Fade). */
    {
        long stop = phase + (long)(measSec * SR);
        int i;
        double sum = 0.0, mean, p99, mx;
        nTimes = 0;
        while (phase < stop && nTimes < MAXT) {
            double dt = 0.0;
            structural &= process_call(s, &phase, block, outb, &dt);
            times[nTimes++] = dt;
        }
        if (nTimes > 1)
            qsort(times, (size_t)nTimes, sizeof(double), cmp_double);
        for (i = 0; i < nTimes; i++)
            sum += times[i];
        mean = (nTimes > 0) ? sum / (double)nTimes : 0.0;
        p99  = (nTimes > 0)
             ? times[(int)(0.99 * (double)(nTimes - 1))] : 0.0;
        mx   = (nTimes > 0) ? times[nTimes - 1] : 0.0;
        printf("  block=%3d  steady (ohne Reconf): mean=%8.1f us  "
               "p99=%8.1f us  max=%8.1f us\n", block, mean, p99, mx);
    }

    nTimes = 0;
    for (cycle = 0; cycle < 8; cycle++) {
        int target = (cycle & 1) ? 4096 : 1024;
        long stop;

        pl_poly_swap_reconfigure(s, target, 4);
        pl_poly_swap_collect_garbage(s);     /* Message-Thread-Ersatz (Build) */

        stop = phase + (long)(measSec * SR);
        while (phase < stop && nTimes < MAXT) {
            double dt = 0.0;
            structural &= process_call(s, &phase, block, outb, &dt);
            times[nTimes++] = dt;
        }
        pl_poly_swap_collect_garbage(s);     /* ausgemusterte Instanz freigeben */
    }

    if (nTimes > 1)
        qsort(times, (size_t)nTimes, sizeof(double), cmp_double);

    {
        double sum = 0.0, mean, p99, mx;
        int i;
        for (i = 0; i < nTimes; i++)
            sum += times[i];
        mean = (nTimes > 0) ? sum / (double)nTimes : 0.0;
        p99  = (nTimes > 0)
             ? times[(int)(0.99 * (double)(nTimes - 1))] : 0.0;
        mx   = (nTimes > 0) ? times[nTimes - 1] : 0.0;

        printf("  block=%3d  calls=%5d  mean=%8.1f us  p99=%8.1f us  "
               "max=%8.1f us  budget=%6.0f us (max %5.1f%%)\n",
               block, nTimes, mean, p99, mx, budget, 100.0 * mx / budget);
    }

    printf("  block=%3d  strukturell: %s\n",
           block, structural ? "OK (nie > 2*block geprimt)" : "VERSTOSS");

    if (!structural) {
        printf("FEHLER: struktureller Priming-Verstoss bei block=%d\n", block);
        pl_poly_swap_destroy(&s);
        exit(1);
    }

    pl_poly_swap_destroy(&s);
}

int main(void)
{
    printf("WP-28 Reconfigure-Last (8 Noten, 4096<->1024, SR=%d, Frame=%d)\n",
           SR, FRAME);
    printf("Messung: Callback-Zeit inkl. Priming/Fade (weiche Schwellen; "
           "harter Fail nur bei strukturellem Verstoss)\n");

    run_case(64);
    run_case(128);
    run_case(256);

    printf("Referenz Diagnose (vor WP-28, Priming am Stueck):\n"
           "  block 256: 4241 us (4096->1024) / 12935 us (1024->4096)\n"
           "  block 128: 6367 us / 12899 us\n"
           "  block  64: 3462 us / 12899 us\n");
    printf("ALLE PASS\n");
    return 0;
}
