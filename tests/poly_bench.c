/*
 * PitchLab - CPU-Benchmark Polyphonie (Meilenstein P6)
 *
 * Misst die Offline-Render-Zeit pro Audio-Sekunde (=Anteil eines Kerns) fuer
 * 1, 4 und 8 Stimmen, mono und stereo, bei 48 kHz und 96 kHz.
 *
 * WP-46: Die 1-Stimmen-Messung ist die Vergleichsbasis fuer die geplante
 * Vereinheitlichung (Mono ueber die Poly-Engine mit maxVoices = 1). Sie
 * klingt mit genau einer Note.
 *
 * Methode: 3 Audio-Sekunden Sinus durch die Poly-Engine rendern, Wanduhr
 * messen (CLOCK_MONOTONIC). Ergebnis = Renderzeit / Audiosekunden * 100 %.
 *
 * Kein harter Pass/Fail (Timing ist hostabhaengig); gibt nur die Messwerte aus.
 */

#define _POSIX_C_SOURCE 199309L

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

#include "pl_compat.h"
#include "pl_poly_engine.h"

static double now_sec(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static double bench(double sr, int nch, int voices, double seconds)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    long total = (long)(sr * seconds);
    long t = 0;
    static float inb[PL_POLY_FRAME_SIZE * 2];
    static float outb[PL_POLY_FRAME_SIZE * 2];
    const float* pin[2];
    float* pout[2];
    int harm[7] = { 64, 69, 71, 72, 74, 76, 77 };
    int i, v;
    double t0, t1;

    pl_poly_engine_prepare(e, sr, nch, 128);
    pl_poly_engine_set_max_voices(e, voices);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    /* 4/8 Stimmen: bisherige Szene (voices - 1 Noten). 1 Stimme: genau eine
     * klingende Note (sonst waere es nur eine Leerlauf-Messung). */
    {
        const int nNotes = (voices > 1) ? (voices - 1) : 1;
        for (v = 0; v < nNotes && v < 7; v++)
            pl_poly_engine_note_on(e, harm[v], 100);
    }

    pin[0] = inb; pin[1] = inb + PL_POLY_FRAME_SIZE;
    pout[0] = outb; pout[1] = outb + PL_POLY_FRAME_SIZE;

    t0 = now_sec();
    while (t < total) {
        long nb = total - t;
        if (nb > PL_POLY_FRAME_SIZE) nb = PL_POLY_FRAME_SIZE;
        for (i = 0; i < (int)nb; i++) {
            float x = 0.5f * (float)sin(2.0 * SAF_PId * 220.0 * (double)(t + i) / sr);
            inb[i] = x;
            if (nch > 1) inb[PL_POLY_FRAME_SIZE + i] = x;
        }
        pl_poly_engine_process(e, pin, pout, nch, (int)nb);
        t += nb;
    }
    t1 = now_sec();

    pl_poly_engine_destroy(&e);
    return (t1 - t0) / seconds * 100.0; /* % eines Kerns */
}

int main(void)
{
    double srs[2] = { 48000.0, 96000.0 };
    int chs[2] = { 1, 2 };
    int vcs[3] = { 1, 4, 8 };
    int si, ci, vi;

    printf("PitchLab Poly-CPU (Renderzeit / Audiozeit [%% eines Kerns])\n");
    printf("%-8s %-7s %-7s %s\n", "SR", "Kanaele", "Stimmen", "CPU%");
    for (si = 0; si < 2; si++) {
        for (ci = 0; ci < 2; ci++) {
            for (vi = 0; vi < 3; vi++) {
                double pct = bench(srs[si], chs[ci], vcs[vi], 3.0);
                printf("%-8.0f %-7d %-7d %.2f\n",
                       srs[si], chs[ci], vcs[vi], pct);
            }
        }
    }
    return 0;
}
