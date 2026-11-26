/*
 * PitchLab - Unit-Tests fuer die reelle FFT-Schnittstelle (pl_rfft_*).
 *
 * Prueft:
 *   R1 Roundtrip rfft_forward -> rfft_backward fuer N = 64..4096 (< 1e-5).
 *   R2 Numerische Uebereinstimmung gegen komplexe pl_fft_forward (Bins 0..N/2,
 *      < 1e-4) auf einem mehrtonigen reellen Signal.
 *   R3 Ungueltige Groessen (ungerade / < 2) liefern 0.
 *   R4 RT-Guard: 0 Allokationen in forward/backward.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "pl_fft.h"
#include "pl_rt_guard.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        ++g_fail;
}

static void make_signal(float* td, int N)
{
    int i;
    for (i = 0; i < N; ++i) {
        const double ph = 2.0 * M_PI * (double)i / (double)N;
        td[i] = (float)(0.45 * sin(3.0 * ph)
                        + 0.30 * cos(7.0 * ph + 0.4)
                        + 0.15 * sin(19.0 * ph - 0.8));
    }
}

int main(void)
{
    static const int sizes[7] = { 64, 128, 256, 512, 1024, 2048, 4096 };
    double worstRoundtrip = 0.0;
    double worstComplexDiff = 0.0;
    int si;

    printf("rfft_test: Start\n");

    /* R3: ungueltige Groessen ablehnen. */
    {
        void* h = (void*)0x1;
        int ok1 = (pl_rfft_create(&h, 0) == 0 && h == NULL);
        int ok2 = (pl_rfft_create(&h, 1) == 0 && h == NULL);
        int ok3 = (pl_rfft_create(&h, 127) == 0 && h == NULL);
        report("R3", ok1 && ok2 && ok3,
               "ungerade / <2 Groessen werden abgelehnt");
    }

    /* R1 & R2: Roundtrip und Abgleich gegen pl_fft_forward. */
    for (si = 0; si < 7; ++si) {
        const int N = sizes[si];
        const int half = N / 2;
        void* rfft = NULL;
        void* cfft = NULL;
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        float_complex* fdR = (float_complex*)calloc((size_t)(half + 1),
                                                    sizeof(float_complex));
        float_complex* tdC = (float_complex*)calloc((size_t)N,
                                                    sizeof(float_complex));
        float_complex* fdC = (float_complex*)calloc((size_t)N,
                                                    sizeof(float_complex));
        int i, k;

        if (!pl_rfft_create(&rfft, N) || !pl_fft_create(&cfft, N)
            || !in || !out || !fdR || !tdC || !fdC) {
            report("MEM", 0, "Setup fehlgeschlagen");
            return 1;
        }

        make_signal(in, N);
        for (i = 0; i < N; ++i)
            tdC[i] = cmplxf(in[i], 0.0f);

        pl_rfft_forward(rfft, in, fdR);
        pl_rfft_backward(rfft, fdR, out);
        pl_fft_forward(cfft, tdC, fdC);

        for (i = 0; i < N; ++i) {
            const double err = fabs((double)out[i] - (double)in[i]);
            if (err > worstRoundtrip)
                worstRoundtrip = err;
        }
        for (k = 0; k <= half; ++k) {
            const double dre = (double)crealf(fdR[k]) - (double)crealf(fdC[k]);
            const double dim = (double)cimagf(fdR[k]) - (double)cimagf(fdC[k]);
            const double err = sqrt(dre * dre + dim * dim);
            if (err > worstComplexDiff)
                worstComplexDiff = err;
        }

        pl_rfft_destroy(&rfft);
        pl_fft_destroy(&cfft);
        free(in);
        free(out);
        free(fdR);
        free(tdC);
        free(fdC);
    }

    {
        char msg[128];
        snprintf(msg, sizeof(msg), "max Roundtrip-Fehler = %.3e (Grenze 1e-5)",
                 worstRoundtrip);
        report("R1", worstRoundtrip < 1.0e-5, msg);

        snprintf(msg, sizeof(msg),
                 "max Abweichung zu pl_fft_forward = %.3e (Grenze 1e-4)",
                 worstComplexDiff);
        report("R2", worstComplexDiff < 1.0e-4, msg);
    }

    /* R4: RT-Guard (0 Allokationen in forward/backward). */
    {
        const int N = 1024;
        void* rfft = NULL;
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1),
                                                   sizeof(float_complex));
        int iter;

        pl_rfft_create(&rfft, N);
        make_signal(in, N);

        pl_rt_guard_reset();
        pl_rt_guard_enter("rfft forward/backward");
        for (iter = 0; iter < 16; ++iter) {
            pl_rfft_forward(rfft, in, fd);
            pl_rfft_backward(rfft, fd, out);
        }
        pl_rt_guard_exit();

        if (pl_rt_guard_mechanism_available()) {
            report("R4", pl_rt_guard_violation_count() == 0,
                   "0 Allokationen/Locks in forward/backward");
        } else {
            report("R4", 1, "RT-Guard auf dieser Plattform nicht aktiv");
        }

        pl_rfft_destroy(&rfft);
        free(in);
        free(out);
        free(fd);
    }

    printf("rfft_test: %s (%d Fehler)\n",
           (g_fail == 0) ? "PASS" : "FAIL", g_fail);
    return (g_fail == 0) ? 0 : 1;
}

