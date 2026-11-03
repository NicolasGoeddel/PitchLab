/*
 * PitchLab - CPU-Benchmark der Zweipfad-Detektion (kein Pass/Fail).
 *
 * Methode: Offline-Render-Zeit pro Audio-Sekunde. Es wird gemessen, wie viel
 * Wanduhrzeit der Detektor benoetigt, um eine Sekunde Audiosignal zu
 * verarbeiten. Vergleich kurzer Pfad (440 Hz, nur kurzes Fenster) gegen
 * tiefen Ton (30 Hz, zusaetzlich langer Pfad) und Rauschen (beide Pfade).
 */

#define _POSIX_C_SOURCE 199309L

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

#include "pl_pitch_detect.h"

#define SR    ( 48000 )
#define BLK   ( 256 )
#define PI_   ( 3.14159265358979323846 )
#define SECS  ( 20 )   /* viele Wiederholungen fuer stabile Messung */

static unsigned int g_rng = 0x1234567u;

static float noise(void)
{
    unsigned int x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

/* mode: 0 = Sinus f, 1 = Rauschen */
static double bench(double f, int mode)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long total = (long long)SECS * SR;
    long long s = 0;
    float buf[BLK];
    double t0, t1;
    int n, i;

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);

    t0 = now_sec();
    while (s < total) {
        n = (total - s < BLK) ? (int)(total - s) : BLK;
        for (i = 0; i < n; i++) {
            if (mode == 1) {
                buf[i] = 0.3f * noise();
            } else {
                double t = (double)(s + i) / (double)SR;
                buf[i] = (float)(0.6 * sin(2.0 * PI_ * f * t));
            }
        }
        pl_pitch_detect_process(d, buf, n, NULL, NULL);
        s += n;
    }
    t1 = now_sec();
    pl_pitch_detect_destroy(&d);

    /* Millisekunden Wanduhrzeit pro Audio-Sekunde. */
    return (t1 - t0) * 1000.0 / (double)SECS;
}

int main(void)
{
    double hi, lo, nz;
    printf("PitchLab Detection-CPU-Benchmark (%d s Audio je Messung)\n", SECS);
    hi = bench(440.0, 0);   /* kurzer Pfad dominiert */
    lo = bench(30.0, 0);    /* langer Pfad zusaetzlich */
    nz = bench(0.0, 1);     /* Rauschen: beide Pfade, unvoiced */

    printf("  440 Hz (kurzer Pfad)      : %8.4f ms / Audio-Sekunde  (%.3f %% RT)\n",
           hi, hi / 10.0);
    printf("   30 Hz (kurz + lang)      : %8.4f ms / Audio-Sekunde  (%.3f %% RT)\n",
           lo, lo / 10.0);
    printf("  Rauschen (beide Pfade)    : %8.4f ms / Audio-Sekunde  (%.3f %% RT)\n",
           nz, nz / 10.0);
    printf("  Zusatzlast langer Pfad    : %8.4f ms / Audio-Sekunde  (%+.1f %%)\n",
           lo - hi, (hi > 0.0) ? ((lo - hi) / hi * 100.0) : 0.0);
    return 0;
}
