/*
 * PitchLab - WP-88b: Unit-Test der portablen SIMD-Real-FFT (pl_fft_simd).
 *
 *   FS1  Vorwaerts-Genauigkeit gegen KissFFT (Impuls, Mehrton, Rauschen)
 *        fuer N = 64..16384, jeweils SSE2-/AVX2- bzw. NEON-Pfad:
 *        max |SIMD - Kiss| / peak < 2e-5.
 *   FS2  Rueckwaerts-Genauigkeit gegen KissFFT (Hermitesches Spektrum)
 *        < 2e-5 relativ; Roundtrip backward(forward(x)) == x < 2e-6.
 *   FS3  Randfaelle: Nullsignal, DC, Nyquist, Nicht-Zweierpotenz (N=300,
 *        KissFFT-Fallback), unausgerichtete Puffer (td + 1).
 *   FS4  RT-Guard: 0 Allokationen in forward/backward (auch im Fallback).
 *
 * Reines C11, keine Host-Abhaengigkeit. Label "core".
 */

#define _POSIX_C_SOURCE 200809L

#include "pl_fft.h"
#include "pl_fft_simd.h"
#include "pl_rt_guard.h"

#include "kiss_fftr.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FS_MAX_N      16384
#define FS_MAX_HALF   (FS_MAX_N / 2 + 1)
#define FS_TOL_ACC    2.0e-5
#define FS_TOL_ROUND  2.0e-6

/* Statische Puffer: kein Stack-Risiko bei N = 16384. */
static float g_td[FS_MAX_N + 4];
static float g_out[FS_MAX_N + 4];
static float g_ref[FS_MAX_N + 4];
static float g_tdU[FS_MAX_N + 8];
static float_complex g_fd[FS_MAX_HALF + 2];
static float_complex g_fdRef[FS_MAX_HALF + 2];
static float g_fdU[2 * FS_MAX_HALF + 8];

static int g_fail;
static unsigned int g_seed;

static float fs_rand(void)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return (float)((g_seed >> 8) & 0xFFFFFFu) / 8388608.0f - 1.0f; /* -1..1 */
}

static void fs_report(const char* id, int ok, const char* fmt, ...)
{
    va_list ap;

    printf("  [%s] %-4s ", ok ? "PASS" : "FAIL", id);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    if (!ok)
        ++g_fail;
}

static double fs_max_complex_diff(const float_complex* a,
                                  const float_complex* b, int count,
                                  double* outPeak)
{
    double peak = 0.0, maxDiff = 0.0;
    int i;

    for (i = 0; i < count; ++i) {
        const double ar = (double)crealf(a[i]);
        const double ai = (double)cimagf(a[i]);
        const double br = (double)crealf(b[i]);
        const double bi = (double)cimagf(b[i]);
        const double d = hypot(ar - br, ai - bi);
        const double p = hypot(br, bi);

        if (p > peak)
            peak = p;
        if (d > maxDiff)
            maxDiff = d;
    }
    if (outPeak != NULL)
        *outPeak = peak;
    return maxDiff;
}

static double fs_max_real_diff(const float* a, const float* b, int count,
                               double* outPeak)
{
    double peak = 0.0, maxDiff = 0.0;
    int i;

    for (i = 0; i < count; ++i) {
        const double d = fabs((double)a[i] - (double)b[i]);
        const double p = fabs((double)b[i]);

        if (p > peak)
            peak = p;
        if (d > maxDiff)
            maxDiff = d;
    }
    if (outPeak != NULL)
        *outPeak = peak;
    return maxDiff;
}

static double fs_rel(double diff, double peak)
{
    return (peak > 0.0) ? diff / peak : diff;
}

/* kind: 0 = Impuls, 1 = Mehrton, 2 = deterministisches Rauschen */
static void fs_make_signal(float* td, int N, int kind)
{
    int i;

    if (kind == 0) {
        memset(td, 0, (size_t)N * sizeof(float));
        td[0] = 1.0f;
        return;
    }
    if (kind == 1) {
        for (i = 0; i < N; ++i) {
            const double ph = 2.0 * 3.14159265358979323846 * (double)i
                              / (double)N;

            td[i] = (float)(0.45 * sin(3.0 * ph)
                            + 0.30 * cos(7.0 * ph + 0.4)
                            + 0.15 * sin(19.0 * ph - 0.8));
        }
        return;
    }
    g_seed = 0x12345678u + (unsigned)N;
    for (i = 0; i < N; ++i)
        td[i] = fs_rand();
}

static int fs_force(PL_FftSimdIsa want)
{
    return (int)pl_fft_simd_force_isa_for_test((int)want) == (int)want;
}

/* ------------------------------------------------------------------------- */
/* FS1: Vorwaerts-Genauigkeit gegen KissFFT                                   */
/* ------------------------------------------------------------------------- */

static double fs_forward_suite(PL_FftSimdIsa isa)
{
    static const int sizes[9] = { 64, 128, 256, 512, 1024,
                                  2048, 4096, 8192, 16384 };
    double worst = 0.0;
    int si, kind;

    for (si = 0; si < 9; ++si) {
        const int N = sizes[si];
        const int half = N / 2;
        kiss_fftr_cfg ref = kiss_fftr_alloc(N, 0, NULL, NULL);
        void* h = NULL;

        if (!fs_force(isa) || ref == NULL || !pl_rfft_create(&h, N)) {
            printf("  [FAIL] FS1  Setup N=%d isa=%d\n", N, (int)isa);
            ++g_fail;
            if (ref != NULL)
                kiss_fftr_free(ref);
            if (h != NULL)
                pl_rfft_destroy(&h);
            continue;
        }

        for (kind = 0; kind < 3; ++kind) {
            double peak = 0.0, diff, rel;

            fs_make_signal(g_td, N, kind);
            memset(g_fd, 0, sizeof(g_fd));
            memset(g_fdRef, 0, sizeof(g_fdRef));
            pl_rfft_forward(h, g_td, g_fd);
            kiss_fftr(ref, g_td, (kiss_fft_cpx*)g_fdRef);

            diff = fs_max_complex_diff(g_fd, g_fdRef, half + 1, &peak);
            rel = fs_rel(diff, peak);
            if (rel > worst)
                worst = rel;

            if (cimagf(g_fd[0]) != 0.0f || cimagf(g_fd[half]) != 0.0f) {
                printf("  [FAIL] FS1  N=%d kind=%d: DC/Nyquist nicht reell\n",
                       N, kind);
                ++g_fail;
            }
        }

        pl_rfft_destroy(&h);
        kiss_fftr_free(ref);
    }

    fs_report("FS1", worst < FS_TOL_ACC,
              "forward vs KissFFT (isa=%d): worst rel = %.3e (Grenze %.1e)",
              (int)isa, worst, FS_TOL_ACC);
    return worst;
}

/* ------------------------------------------------------------------------- */
/* FS2: Rueckwaerts-Genauigkeit + Roundtrip                                   */
/* ------------------------------------------------------------------------- */

static double fs_backward_suite(PL_FftSimdIsa isa)
{
    static const int sizes[9] = { 64, 128, 256, 512, 1024,
                                  2048, 4096, 8192, 16384 };
    double worstBwd = 0.0, worstRound = 0.0;
    int si;

    for (si = 0; si < 9; ++si) {
        const int N = sizes[si];
        const int M = N / 2;
        kiss_fftr_cfg refBwd = kiss_fftr_alloc(N, 1, NULL, NULL);
        void* h = NULL;
        int k;

        if (!fs_force(isa) || refBwd == NULL || !pl_rfft_create(&h, N)) {
            printf("  [FAIL] FS2  Setup N=%d isa=%d\n", N, (int)isa);
            ++g_fail;
            if (refBwd != NULL)
                kiss_fftr_free(refBwd);
            if (h != NULL)
                pl_rfft_destroy(&h);
            continue;
        }

        /* Hermitesches, deterministisches Spektrum. */
        g_seed = 0x9E3779B9u + (unsigned)N;
        g_fd[0] = cmplxf(fs_rand(), 0.0f);
        g_fd[M] = cmplxf(fs_rand(), 0.0f);
        for (k = 1; k < M; ++k) {
            const float ar = fs_rand();
            const float ai = fs_rand();

            g_fd[k] = cmplxf(ar, ai);
        }
        for (k = 1; k < M / 2; ++k)
            g_fd[M - k] = cmplxf(crealf(g_fd[k]), -cimagf(g_fd[k]));
        g_fd[M / 2] = cmplxf(crealf(g_fd[M / 2]), 0.0f);

        memset(g_out, 0, sizeof(g_out));
        memset(g_ref, 0, sizeof(g_ref));
        pl_rfft_backward(h, g_fd, g_out);

        kiss_fftri(refBwd, (const kiss_fft_cpx*)g_fd, g_ref);
        for (k = 0; k < N; ++k)
            g_ref[k] *= 1.0f / (float)N;

        {
            double peak = 0.0;
            const double diff = fs_max_real_diff(g_out, g_ref, N, &peak);
            const double rel = fs_rel(diff, peak);

            if (rel > worstBwd)
                worstBwd = rel;
        }

        /* Roundtrip: forward -> backward == Eingang. */
        fs_make_signal(g_td, N, 2);
        memset(g_fd, 0, sizeof(g_fd));
        memset(g_out, 0, sizeof(g_out));
        pl_rfft_forward(h, g_td, g_fd);
        pl_rfft_backward(h, g_fd, g_out);
        {
            double peak = 0.0;
            const double diff = fs_max_real_diff(g_out, g_td, N, &peak);
            const double rel = fs_rel(diff, peak);

            if (rel > worstRound)
                worstRound = rel;
        }

        pl_rfft_destroy(&h);
        kiss_fftr_free(refBwd);
    }

    fs_report("FS2a", worstBwd < FS_TOL_ACC,
              "backward vs KissFFT (isa=%d): worst rel = %.3e (Grenze %.1e)",
              (int)isa, worstBwd, FS_TOL_ACC);
    fs_report("FS2b", worstRound < FS_TOL_ROUND,
              "roundtrip 1/N (isa=%d): worst rel = %.3e (Grenze %.1e)",
              (int)isa, worstRound, FS_TOL_ROUND);
    return (worstBwd > worstRound) ? worstBwd : worstRound;
}

/* ------------------------------------------------------------------------- */
/* FS3: Randfaelle                                                            */
/* ------------------------------------------------------------------------- */

static void fs_edge_suite(void)
{
    /* Nullsignal. */
    {
        const int N = 256, M = N / 2;
        void* h = NULL;
        int k, ok = 1;

        pl_rfft_create(&h, N);
        memset(g_td, 0, sizeof(g_td));
        memset(g_fd, 0, sizeof(g_fd));
        memset(g_out, 0, sizeof(g_out));
        pl_rfft_forward(h, g_td, g_fd);
        pl_rfft_backward(h, g_fd, g_out);
        for (k = 0; k <= M; ++k)
            if (crealf(g_fd[k]) != 0.0f || cimagf(g_fd[k]) != 0.0f)
                ok = 0;
        for (k = 0; k < N; ++k)
            if (g_out[k] != 0.0f)
                ok = 0;
        fs_report("FS3a", ok, "Nullsignal: Spektrum und Zeitdaten exakt 0");
        pl_rfft_destroy(&h);
    }

    /* DC und Nyquist exakt. */
    {
        const int N = 256, M = N / 2;
        void* h = NULL;
        int i, ok = 1;

        pl_rfft_create(&h, N);
        for (i = 0; i < N; ++i)
            g_td[i] = 1.0f;
        memset(g_fd, 0, sizeof(g_fd));
        pl_rfft_forward(h, g_td, g_fd);
        if (fabsf(crealf(g_fd[0]) - (float)N) > 1.0e-3f)
            ok = 0;
        for (i = 1; i < M; ++i)
            if (hypotf(crealf(g_fd[i]), cimagf(g_fd[i])) > 2.0e-3f)
                ok = 0;
        if (fabsf(crealf(g_fd[M])) > 2.0e-3f)
            ok = 0;

        for (i = 0; i < N; ++i)
            g_td[i] = (i & 1) ? -1.0f : 1.0f;
        memset(g_fd, 0, sizeof(g_fd));
        pl_rfft_forward(h, g_td, g_fd);
        if (fabsf(crealf(g_fd[M]) - (float)N) > 1.0e-3f)
            ok = 0;
        if (fabsf(crealf(g_fd[0])) > 2.0e-3f)
            ok = 0;
        fs_report("FS3b", ok, "DC-only / Nyquist-only korrekt");
        pl_rfft_destroy(&h);
    }

    /* Nicht-Zweierpotenz -> KissFFT-Fallback (N = 300). */
    {
        const int N = 300, M = N / 2;
        kiss_fftr_cfg refFwd = kiss_fftr_alloc(N, 0, NULL, NULL);
        kiss_fftr_cfg refBwd = kiss_fftr_alloc(N, 1, NULL, NULL);
        void* h = NULL;
        double peakF = 0.0, peakB = 0.0;
        double relF, relB;
        int i;

        pl_rfft_create(&h, N);
        fs_make_signal(g_td, N, 1);
        memset(g_fd, 0, sizeof(g_fd));
        memset(g_fdRef, 0, sizeof(g_fdRef));
        pl_rfft_forward(h, g_td, g_fd);
        kiss_fftr(refFwd, g_td, (kiss_fft_cpx*)g_fdRef);
        {
            const double diffF = fs_max_complex_diff(g_fd, g_fdRef, M + 1,
                                                     &peakF);

            relF = fs_rel(diffF, peakF);
        }

        memset(g_out, 0, sizeof(g_out));
        memset(g_ref, 0, sizeof(g_ref));
        pl_rfft_backward(h, g_fdRef, g_out);
        kiss_fftri(refBwd, (const kiss_fft_cpx*)g_fdRef, g_ref);
        for (i = 0; i < N; ++i)
            g_ref[i] *= 1.0f / (float)N;
        {
            const double diffB = fs_max_real_diff(g_out, g_ref, N, &peakB);

            relB = fs_rel(diffB, peakB);
        }

        fs_report("FS3c", relF < FS_TOL_ACC && relB < FS_TOL_ACC,
                  "N=300 Fallback: forward %.3e / backward %.3e", relF, relB);
        pl_rfft_destroy(&h);
        kiss_fftr_free(refFwd);
        kiss_fftr_free(refBwd);
    }

    /* Unausgerichtete Puffer: td + 1 und fd auf float-Offset 1. */
    {
        const int N = 512, M = N / 2;
        kiss_fftr_cfg refFwd = kiss_fftr_alloc(N, 0, NULL, NULL);
        kiss_fftr_cfg refBwd = kiss_fftr_alloc(N, 1, NULL, NULL);
        void* h = NULL;
        float* tdU = g_tdU + 1;
        float_complex* fdU = (float_complex*)(g_fdU + 1);
        double peakF = 0.0, peakB = 0.0, relF, relB;
        int i;

        pl_rfft_create(&h, N);
        fs_make_signal(tdU, N, 1);
        memset(g_fdRef, 0, sizeof(g_fdRef));
        pl_rfft_forward(h, tdU, fdU);
        kiss_fftr(refFwd, tdU, (kiss_fft_cpx*)g_fdRef);
        {
            const double diffF = fs_max_complex_diff(fdU, g_fdRef, M + 1,
                                                     &peakF);

            relF = fs_rel(diffF, peakF);
        }

        memset(tdU, 0, (size_t)N * sizeof(float));
        memset(g_ref, 0, sizeof(g_ref));
        pl_rfft_backward(h, fdU, tdU);
        kiss_fftri(refBwd, (const kiss_fft_cpx*)fdU, g_ref);
        for (i = 0; i < N; ++i)
            g_ref[i] *= 1.0f / (float)N;
        {
            const double diffB = fs_max_real_diff(tdU, g_ref, N, &peakB);

            relB = fs_rel(diffB, peakB);
        }

        fs_report("FS3d", relF < FS_TOL_ACC && relB < FS_TOL_ACC,
                  "unaligned td+1/fd: forward %.3e / backward %.3e",
                  relF, relB);
        pl_rfft_destroy(&h);
        kiss_fftr_free(refFwd);
        kiss_fftr_free(refBwd);
    }
}

/* ------------------------------------------------------------------------- */
/* FS4: RT-Guard                                                              */
/* ------------------------------------------------------------------------- */

static void fs_rt_suite(void)
{
    static const int sizes[2] = { 1024, 300 };
    int s;

    if (!pl_rt_guard_mechanism_available()) {
        printf("  [SKIP] FS4  RT-Guard nicht einkompiliert\n");
        return;
    }

    for (s = 0; s < 2; ++s) {
        const int N = sizes[s];
        const int M = N / 2;
        void* h = NULL;
        int iter;

        pl_rfft_create(&h, N);
        fs_make_signal(g_td, N, 1);

        pl_rt_guard_reset();
        pl_rt_guard_enter("fft_simd FS4");
        for (iter = 0; iter < 32; ++iter) {
            pl_rfft_forward(h, g_td, g_fd);
            pl_rfft_backward(h, g_fd, g_out);
        }
        pl_rt_guard_exit();

        fs_report("FS4", pl_rt_guard_violation_count() == 0,
                  "N=%d: 0 Allokationen/Locks in forward/backward (%s)",
                  N, pl_rt_guard_mechanism_name());
        (void)M;
        pl_rfft_destroy(&h);
    }
}

/* ------------------------------------------------------------------------- */

int main(void)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    const int haveNeon = fs_force(PL_FFT_SIMD_ISA_NEON);

    printf("fft_simd_test: Start (SIMD verfuegbar = %d)\n", pl_fft_simd_available());
    if (!pl_fft_simd_available()) {
        printf("fft_simd_test: SKIP (kein SIMD-Pfad)\n");
        return 0;
    }

    printf("  Pfade: NEON = %d\n", haveNeon);

    if (haveNeon) {
        (void)fs_forward_suite(PL_FFT_SIMD_ISA_NEON);
        (void)fs_backward_suite(PL_FFT_SIMD_ISA_NEON);
    }

    (void)pl_fft_simd_force_isa_for_test(-1); /* zurueck auf automatisch */

    if (pl_fft_simd_active_isa() != PL_FFT_SIMD_ISA_NEON) {
        printf("  [FAIL] FS0  aktive ISA = %d (erwartet NEON)\n", (int)pl_fft_simd_active_isa());
        ++g_fail;
    }
#else
    const int haveSse2 = fs_force(PL_FFT_SIMD_ISA_SSE2);
    const int haveAvx2 = fs_force(PL_FFT_SIMD_ISA_AVX2);

    printf("fft_simd_test: Start (SIMD verfuegbar = %d)\n",
           pl_fft_simd_available());
    if (!pl_fft_simd_available()) {
        printf("fft_simd_test: SKIP (keine x86-SSE2-Basis)\n");
        return 0;
    }

    printf("  Pfade: SSE2 = %d, AVX2 = %d\n", haveSse2, haveAvx2);

    if (haveSse2) {
        (void)fs_forward_suite(PL_FFT_SIMD_ISA_SSE2);
        (void)fs_backward_suite(PL_FFT_SIMD_ISA_SSE2);
    }
    if (haveAvx2) {
        (void)fs_forward_suite(PL_FFT_SIMD_ISA_AVX2);
        (void)fs_backward_suite(PL_FFT_SIMD_ISA_AVX2);
    }

    (void)pl_fft_simd_force_isa_for_test(-1); /* zurueck auf automatisch */
#endif

    fs_edge_suite();
    fs_rt_suite();

    printf("fft_simd_test: %s (%d Fehler)\n",
           (g_fail == 0) ? "PASS" : "FAIL", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
