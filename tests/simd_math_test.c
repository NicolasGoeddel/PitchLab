/*
 * PitchLab - WP-88a: Unit-Test des portablen SIMD-Mathe-Moduls.
 *
 *   SM1  kartesisch -> polar: Vergleich gegen libm (2*sqrtf, atan2f) ueber
 *        alle vier Quadranten, Achsen, 0/0, winzig (1e-30), riesig (1e10),
 *        NaN/Inf.
 *   SM2  polar -> kartesisch: Vergleich gegen libm (cosf/sinf) fuer Phasen
 *        bis +-1e5 rad (Range-Reduktion).
 *   SM3  log/exp mit Neigung gegen libm inkl. Rand-/Clamp-Faellen.
 *   SM4  ISA-Paritaet (Skalar vs. SSE2/AVX2 bzw. NEON) und
 *        Rueckstandslaengen (count = 1,3,5,7,9,17,1025,2049).
 *   SM5  RT-Guard: keine Allokation in den Batch-Aufrufen.
 *   SM6  WP-88c: dichte Formant-NN-Schicht inkl. tanh fuer alle ISAs.
 *   SM7  WP-88c: double-Skalarprodukt inkl. Randlaengen.
 *   SM8  WP-88c: double-Autokorrelation (maxLag 1,3,5,17,64).
 *   SM9  WP-88c: float-Skalarprodukt (WSOLA-Korrelation).
 *
 * Reines C11, keine Host-Abhaengigkeit. Label "core".
 */

#include "pl_simd_math.h"
#include "pl_rt_guard.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define SM_N 4096
#define SM_DENSE_MAX_IN  128
#define SM_DENSE_MAX_OUT 128
#define SM_D64_N         300
#define SM_ACF_N         2048

#if defined(__aarch64__) || defined(_M_ARM64)
#define SM_HAVE_NEON 1
#else
#define SM_HAVE_NEON 0
#endif

static float g_denseX[SM_DENSE_MAX_IN];
static float g_denseW[SM_DENSE_MAX_IN * SM_DENSE_MAX_OUT];
static float g_denseB[SM_DENSE_MAX_OUT];
static float g_denseY[SM_DENSE_MAX_OUT];
static float g_denseRef[SM_DENSE_MAX_OUT];
static double g_d64a[SM_D64_N];
static double g_d64b[SM_D64_N];
static float g_f32a[SM_D64_N];
static float g_f32b[SM_D64_N];
static double g_acfX[SM_ACF_N];
static double g_acfRef[65];
static double g_acfOut[65];

static float g_in[2 * SM_N];
static float g_mag[SM_N];
static float g_phase[SM_N];
static float g_outMag[SM_N];
static float g_outPhase[SM_N];
static float g_outI[2 * SM_N];
static float g_ref[2 * SM_N];

static int g_fail;

static unsigned int g_seed = 123456789u;

static float sm_rand(void)
{
    g_seed = g_seed * 1664525u + 1013904223u;
    return (float)((g_seed >> 8) & 0xFFFFFFu) / 16777216.0f;
}

static void sm_check(int ok, const char* what, int isa, int idx,
                     double got, double ref)
{
    if (ok)
        return;
    if (g_fail < 20)
        printf("FAIL %-28s isa=%d idx=%d got=%.9g ref=%.9g\n",
               what, isa, idx, got, ref);
    g_fail++;
}

static int sm_isa(PL_SimdIsa want)
{
    return (int)pl_simd_force_isa_for_test((int)want) == (int)want;
}

/* ------------------------------------------------------------------------- */
/* Referenzen (libm, gleiche Semantik wie der Skalar-Pfad)                    */
/* ------------------------------------------------------------------------- */

static void sm_ref_cart_one(float re, float im, float* m, float* p)
{
    float mm = 2.0f * sqrtf(re * re + im * im);
    float pp = atan2f(im, re);

    if (!isfinite(mm) || !isfinite(pp)) {
        mm = 0.0f;
        pp = 0.0f;
    }
    *m = mm;
    *p = pp;
}

static float sm_ref_log_one(float v, int idx)
{
    if (!(v > 1.0e-30f))
        v = 1.0e-30f;
    if (idx > 0)
        v *= (float)idx;
    {
        float l = logf(v);

        if (!(l > -27.631021115928547f))
            l = -27.631021115928547f;
        if (l > 27.631021115928547f)
            l = 27.631021115928547f;
        return l;
    }
}

static float sm_ref_exp_one(float l, int idx)
{
    float e;

    if (!(l > -27.631021115928547f))
        l = -27.631021115928547f;
    if (l > 27.631021115928547f)
        l = 27.631021115928547f;
    e = expf(l);
    if (idx > 0)
        e /= (float)idx;
    if (!(e > 1.0e-9f))
        e = 1.0e-9f;
    return e;
}

/* ------------------------------------------------------------------------- */
/* SM1                                                                       */
/* ------------------------------------------------------------------------- */

static void sm1_cart(PL_SimdIsa isa)
{
    static const float specials[][2] = {
        { 0.0f, 0.0f }, { 1.0f, 0.0f }, { -1.0f, 0.0f },
        { 0.0f, 1.0f }, { 0.0f, -1.0f }, { 1.0f, 1.0f },
        { -1.0f, 1.0f }, { -1.0f, -1.0f }, { 1.0f, -1.0f },
        { 1.0e-30f, 1.0e-30f }, { 1.0e10f, -1.0e10f },
        { INFINITY, 1.0f }, { -INFINITY, 1.0f },
        { NAN, 1.0f }, { 1.0f, NAN }, { NAN, NAN }
    };
    const int nspecial = (int)(sizeof(specials) / sizeof(specials[0]));
    int i, k;

    for (i = 0; i < nspecial; i++) {
        g_in[2 * i] = specials[i][0];
        g_in[2 * i + 1] = specials[i][1];
    }
    for (i = nspecial; i < SM_N; i++) {
        const float ang = 6.28318530717958647692f
                        * (float)i / (float)SM_N;
        const float rad = 1.0e-4f + 9999.0f * sm_rand();

        g_in[2 * i] = rad * cosf(ang) + 0.001f * (sm_rand() - 0.5f);
        g_in[2 * i + 1] = rad * sinf(ang) + 0.001f * (sm_rand() - 0.5f);
    }

    if (!sm_isa(isa))
        return;

    pl_simd_cart_to_polar_2x(g_in, SM_N, g_outMag, g_outPhase);

    for (k = 0; k < SM_N; k++) {
        float rm, rp;

        sm_ref_cart_one(g_in[2 * k], g_in[2 * k + 1], &rm, &rp);
        sm_check(fabsf(g_outMag[k] - rm) <= 2.0e-6f * (rm > 1.0f ? rm : 1.0f),
                 "SM1 mag", (int)isa, k, g_outMag[k], rm);
        sm_check(fabsf(g_outPhase[k] - rp) <= 3.0e-6f,
                 "SM1 phase", (int)isa, k, g_outPhase[k], rp);
        sm_check(isfinite(g_outMag[k]) && isfinite(g_outPhase[k]),
                 "SM1 finite", (int)isa, k, g_outMag[k], 0.0);
    }
}

/* ------------------------------------------------------------------------- */
/* SM2                                                                       */
/* ------------------------------------------------------------------------- */

static void sm2_polar(PL_SimdIsa isa)
{
    static const float phaseSpecial[] = {
        0.0f, 1.0e-6f, -1.0e-6f, 1.57079632679f, -1.57079632679f,
        3.14159265359f, -3.14159265359f, 10000.0f, -10000.0f,
        99999.5f, -99999.5f, 1.0e5f, -1.0e5f
    };
    const int nspecial = (int)(sizeof(phaseSpecial) / sizeof(phaseSpecial[0]));
    int i, k;

    for (i = 0; i < SM_N; i++) {
        if (i < nspecial) {
            g_phase[i] = phaseSpecial[i];
            g_mag[i] = 1.0f;
        } else {
            g_phase[i] = (sm_rand() * 2.0f - 1.0f) * 1.0e5f;
            g_mag[i] = 0.5f + 2.0f * sm_rand();
        }
    }

    if (!sm_isa(isa))
        return;

    pl_simd_polar_to_cart(g_mag, g_phase, SM_N, g_outI);

    for (k = 0; k < SM_N; k++) {
        const float rr = g_mag[k] * cosf(g_phase[k]);
        const float ri = g_mag[k] * sinf(g_phase[k]);
        const float tol = 3.0e-6f * (g_mag[k] > 1.0f ? g_mag[k] : 1.0f);

        sm_check(fabsf(g_outI[2 * k] - rr) <= tol, "SM2 re",
                 (int)isa, k, g_outI[2 * k], rr);
        sm_check(fabsf(g_outI[2 * k + 1] - ri) <= tol, "SM2 im",
                 (int)isa, k, g_outI[2 * k + 1], ri);
        sm_check(isfinite(g_outI[2 * k]) && isfinite(g_outI[2 * k + 1]),
                 "SM2 finite", (int)isa, k, g_outI[2 * k], 0.0);
    }
}

/* ------------------------------------------------------------------------- */
/* SM3                                                                       */
/* ------------------------------------------------------------------------- */

static void sm3_log(PL_SimdIsa isa)
{
    static const float specials[] = {
        0.0f, -1.0f, NAN, INFINITY, 1.0e-30f, 1.0e4f
    };
    const int nspecial = (int)(sizeof(specials) / sizeof(specials[0]));
    int i, k;

    for (i = 0; i < SM_N; i++) {
        if (i < nspecial)
            g_mag[i] = specials[i];
        else
            g_mag[i] = 1.0e4f * sm_rand() * sm_rand();
    }

    if (!sm_isa(isa))
        return;

    pl_simd_formant_log_slope(g_mag, SM_N, -27.631021115928547f,
                              27.631021115928547f, g_ref);

    for (k = 0; k < SM_N; k++) {
        const float ref = sm_ref_log_one(g_mag[k], k);
        const float tol = 3.0e-6f * (fabsf(ref) > 1.0f ? fabsf(ref) : 1.0f);

        sm_check(fabsf(g_ref[k] - ref) <= tol, "SM3 log",
                 (int)isa, k, g_ref[k], ref);
        sm_check(isfinite(g_ref[k]), "SM3 log finite", (int)isa, k,
                 g_ref[k], 0.0);
    }
}

static void sm3_exp(PL_SimdIsa isa)
{
    static const float specials[] = {
        -23.0f, 23.0f, 0.0f, -1.0f, NAN, INFINITY, -INFINITY,
        -27.631021115928547f, 27.631021115928547f
    };
    const int nspecial = (int)(sizeof(specials) / sizeof(specials[0]));
    float envRef[SM_N];
    float refMax = 0.0f;
    int i, k;

    for (i = 0; i < SM_N; i++) {
        if (i < nspecial)
            g_phase[i] = specials[i];
        else
            g_phase[i] = (sm_rand() * 2.0f - 1.0f) * 20.0f;
    }

    if (!sm_isa(isa))
        return;

    {
        const float gotMax = pl_simd_formant_exp_unslope(
            g_phase, SM_N, -27.631021115928547f, 27.631021115928547f,
            1.0e-9f, g_ref);

        for (k = 0; k < SM_N; k++) {
            envRef[k] = sm_ref_exp_one(g_phase[k], k);
            if (envRef[k] > refMax)
                refMax = envRef[k];
        }
        for (k = 0; k < SM_N; k++) {
            const float tol = 3.0e-6f * (envRef[k] > 1.0f ? envRef[k] : 1.0f);

            sm_check(fabsf(g_ref[k] - envRef[k]) <= tol, "SM3 exp",
                     (int)isa, k, g_ref[k], envRef[k]);
            sm_check(isfinite(g_ref[k]), "SM3 exp finite", (int)isa, k,
                     g_ref[k], 0.0);
        }
        sm_check(fabsf(gotMax - refMax) <= 3.0e-6f * (refMax > 1.0f ? refMax : 1.0f),
                 "SM3 exp max", (int)isa, -1, gotMax, refMax);
    }
}

/* ------------------------------------------------------------------------- */
/* SM4: ISA-Paritaet und Rueckstandslaengen                                  */
/* ------------------------------------------------------------------------- */

static void sm4_tail(void)
{
    static const int counts[] = { 1, 3, 5, 7, 9, 17, 1025, 2049 };
    const int ncounts = (int)(sizeof(counts) / sizeof(counts[0]));
#if SM_HAVE_NEON
    PL_SimdIsa isas[2] = {PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_NEON};
#else
    PL_SimdIsa isas[3] = { PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_SSE2,
                           PL_SIMD_ISA_AVX2 };
#endif
    const int nisas = (int)(sizeof(isas) / sizeof(isas[0]));
    int ci, ii, k;
    float refCartM[2049], refCartP[2049];
    float refPolar[2 * 2049];
    float refLog[2049];
    float refExp[2049];
    float refExpMax = 0.0f;

    for (ci = 0; ci < ncounts; ci++) {
        const int n = counts[ci];

        for (k = 0; k < n; k++) {
            const float ang = 6.28318530717958647692f * sm_rand();

            g_in[2 * k] = (sm_rand() * 2.0f - 1.0f) * 100.0f;
            g_in[2 * k + 1] = (sm_rand() * 2.0f - 1.0f) * 100.0f;
            g_mag[k] = 0.001f + 100.0f * sm_rand();
            g_phase[k] = (sm_rand() * 2.0f - 1.0f) * 1.0e5f
                       + 0.0001f * sinf(ang);
        }

        /* Referenz = Skalar-Pfad (libm). */
        pl_simd_force_isa_for_test((int)PL_SIMD_ISA_SCALAR);
        pl_simd_cart_to_polar_2x(g_in, n, refCartM, refCartP);
        pl_simd_polar_to_cart(g_mag, g_phase, n, refPolar);
        pl_simd_formant_log_slope(g_mag, n, -27.631021115928547f,
                                  27.631021115928547f, refLog);
        refExpMax = pl_simd_formant_exp_unslope(
            g_phase, n, -27.631021115928547f, 27.631021115928547f,
            1.0e-9f, refExp);

        for (ii = 1; ii < nisas; ii++) {
            const PL_SimdIsa isa = isas[ii];
            float expMax;

            if (!sm_isa(isa))
                continue;

            pl_simd_cart_to_polar_2x(g_in, n, g_outMag, g_outPhase);
            for (k = 0; k < n; k++) {
                sm_check(fabsf(g_outMag[k] - refCartM[k])
                         <= 2.0e-6f * (refCartM[k] > 1.0f ? refCartM[k] : 1.0f),
                         "SM4 cart mag parity", (int)isa, k,
                         g_outMag[k], refCartM[k]);
                sm_check(fabsf(g_outPhase[k] - refCartP[k]) <= 3.0e-6f,
                         "SM4 cart phase parity", (int)isa, k,
                         g_outPhase[k], refCartP[k]);
            }

            pl_simd_polar_to_cart(g_mag, g_phase, n, g_outI);
            for (k = 0; k < n; k++) {
                const float tol = 3.0e-6f * (g_mag[k] > 1.0f ? g_mag[k] : 1.0f);

                sm_check(fabsf(g_outI[2 * k] - refPolar[2 * k]) <= tol,
                         "SM4 polar re parity", (int)isa, k,
                         g_outI[2 * k], refPolar[2 * k]);
                sm_check(fabsf(g_outI[2 * k + 1] - refPolar[2 * k + 1]) <= tol,
                         "SM4 polar im parity", (int)isa, k,
                         g_outI[2 * k + 1], refPolar[2 * k + 1]);
            }

            pl_simd_formant_log_slope(g_mag, n, -27.631021115928547f,
                                      27.631021115928547f, g_ref);
            for (k = 0; k < n; k++) {
                const float tol = 3.0e-6f * (fabsf(refLog[k]) > 1.0f
                                             ? fabsf(refLog[k]) : 1.0f);

                sm_check(fabsf(g_ref[k] - refLog[k]) <= tol,
                         "SM4 log parity", (int)isa, k, g_ref[k], refLog[k]);
            }

            expMax = pl_simd_formant_exp_unslope(
                g_phase, n, -27.631021115928547f, 27.631021115928547f,
                1.0e-9f, g_ref);
            for (k = 0; k < n; k++) {
                const float tol = 3.0e-6f * (refExp[k] > 1.0f ? refExp[k] : 1.0f);

                sm_check(fabsf(g_ref[k] - refExp[k]) <= tol,
                         "SM4 exp parity", (int)isa, k, g_ref[k], refExp[k]);
            }
            sm_check(fabsf(expMax - refExpMax)
                     <= 3.0e-6f * (refExpMax > 1.0f ? refExpMax : 1.0f),
                     "SM4 exp max parity", (int)isa, -1, expMax, refExpMax);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* SM6: dichte Formant-NN-Schicht + tanh                                     */
/* ------------------------------------------------------------------------- */

static void sm6_dense_shape(int nIn, int nOut, int activate, PL_SimdIsa isa)
{
    int i, j;

    for (i = 0; i < nIn; ++i)
        g_denseX[i] = (sm_rand() * 2.0f - 1.0f) * 2.0f;
    for (i = 0; i < nIn * nOut; ++i)
        g_denseW[i] = (sm_rand() * 2.0f - 1.0f) * 0.2f;
    for (j = 0; j < nOut; ++j)
        g_denseB[j] = (sm_rand() * 2.0f - 1.0f) * 0.5f;

    pl_simd_force_isa_for_test((int)PL_SIMD_ISA_SCALAR);
    pl_simd_dense_f32(g_denseX, nIn, g_denseW, g_denseB, nOut,
                      g_denseRef, activate);

    if (!sm_isa(isa))
        return;
    pl_simd_dense_f32(g_denseX, nIn, g_denseW, g_denseB, nOut,
                      g_denseY, activate);
    for (j = 0; j < nOut; ++j) {
        const float tol = activate
            ? 3.0e-6f
            : 2.0e-5f * (1.0f + fabsf(g_denseRef[j]));

        sm_check(fabsf(g_denseY[j] - g_denseRef[j]) <= tol,
                 "SM6 dense parity", (int)isa, j,
                 g_denseY[j], g_denseRef[j]);
        sm_check(isfinite(g_denseY[j]), "SM6 dense finite",
                 (int)isa, j, g_denseY[j], 0.0);
    }
}

static void sm6_dense(PL_SimdIsa isa)
{
    static const int shapes[][2] = {
        { 65, 64 }, { 64, 128 }, { 128, 64 }, { 64, 64 },
        { 13, 19 }, { 1, 1 }, { 7, 65 }, { 0, 64 }
    };
    const int nshapes = (int)(sizeof(shapes) / sizeof(shapes[0]));
    int si;

    for (si = 0; si < nshapes; ++si) {
        sm6_dense_shape(shapes[si][0], shapes[si][1], 0, isa);
        sm6_dense_shape(shapes[si][0], shapes[si][1], 1, isa);
    }
}

static void sm6_tanh_edges(PL_SimdIsa isa)
{
    static const float xvals[8] = {
        20.0f, -20.0f, 0.0f, 1.0e-40f,
        NAN, INFINITY, -INFINITY, 0.5f
    };
    float expect[8] = {
        1.0f, -1.0f, 0.0f, 0.0f, 0.0f, 1.0f, -1.0f, 0.0f
    };
    float w[16], b[16], y[16];
    int j, k;

    for (k = 0; k < 16; ++k) {
        w[k] = 1.0f;
        b[k] = 0.0f;
    }
    for (j = 0; j < 8; ++j)
        expect[j] = (j == 7) ? tanhf(0.5f) : expect[j];
    if (!sm_isa(isa))
        return;

    /* nOut = 16 erzwingt den vektorisierten 4-/8-breiten tanh-Pfad. */
    for (j = 0; j < 8; ++j) {
        g_denseX[0] = xvals[j];
        pl_simd_dense_f32(g_denseX, 1, w, b, 16, y, 1);
        for (k = 0; k < 16; ++k) {
            const float tol = (j == 2 || j == 4) ? 0.0f : 3.0e-6f;

            sm_check(isfinite(y[k]), "SM6 tanh finite",
                     (int)isa, j * 16 + k, y[k], 0.0);
            sm_check(fabsf(y[k] - expect[j]) <= tol, "SM6 tanh edge",
                     (int)isa, j * 16 + k, y[k], expect[j]);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* SM7: double-Skalarprodukt                                                 */
/* ------------------------------------------------------------------------- */

static void sm7_dot_f64(void)
{
    static const int counts[] = { 0, 1, 3, 4, 7, 15, 16, 63, 64, 65, 256, 257 };
    const int ncounts = (int)(sizeof(counts) / sizeof(counts[0]));
#if SM_HAVE_NEON
    PL_SimdIsa isas[2] = {PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_NEON};
#else
    PL_SimdIsa isas[3] = { PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_SSE2,
                           PL_SIMD_ISA_AVX2 };
#endif
    const int nisas = (int)(sizeof(isas) / sizeof(isas[0]));
    int i, ci, ii;

    for (i = 0; i < SM_D64_N; ++i) {
        g_d64a[i] = (double)sm_rand() * 2.0 - 1.0;
        g_d64b[i] = (double)sm_rand() * 2.0 - 1.0;
    }

    for (ci = 0; ci < ncounts; ++ci) {
        const int n = counts[ci];
        double ref;

        pl_simd_force_isa_for_test((int)PL_SIMD_ISA_SCALAR);
        ref = pl_simd_dot_f64(g_d64a, g_d64b, n);
        for (ii = 0; ii < nisas; ++ii) {
            const PL_SimdIsa isa = isas[ii];
            double got;

            if (!sm_isa(isa))
                continue;
            got = pl_simd_dot_f64(g_d64a, g_d64b, n);
            sm_check(fabs(got - ref) <= 1.0e-12, "SM7 dot f64",
                     (int)isa, n, got, ref);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* SM8: double-Autokorrelation                                               */
/* ------------------------------------------------------------------------- */

static void sm8_autocorr_f64(void)
{
    static const int lags[] = { 64, 1, 3, 5, 17 };
    const int nlags = (int)(sizeof(lags) / sizeof(lags[0]));
#if SM_HAVE_NEON
    PL_SimdIsa isas[2] = {PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_NEON};
#else
    PL_SimdIsa isas[3] = { PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_SSE2,
                           PL_SIMD_ISA_AVX2 };
#endif
    const int nisas = (int)(sizeof(isas) / sizeof(isas[0]));
    int i, li, ii, k;

    for (i = 0; i < SM_ACF_N; ++i) {
        const double t = (double)i / (double)SM_ACF_N;
        const double win = 0.5 - 0.5 * cos(6.28318530717958647692 * t);

        g_acfX[i] = win * (0.7 * sin(6.28318530717958647692 * 7.0 * t)
                           + 0.3 * sin(6.28318530717958647692 * 23.0 * t))
                  + 0.01 * ((double)sm_rand() * 2.0 - 1.0);
    }

    for (li = 0; li < nlags; ++li) {
        const int maxLag = lags[li];

        pl_simd_force_isa_for_test((int)PL_SIMD_ISA_SCALAR);
        pl_simd_autocorr_f64(g_acfX, SM_ACF_N, maxLag, g_acfRef);
        for (ii = 0; ii < nisas; ++ii) {
            const PL_SimdIsa isa = isas[ii];
            const double tol = 1.0e-11 * (1.0 + fabs(g_acfRef[0]));

            if (!sm_isa(isa))
                continue;
            pl_simd_autocorr_f64(g_acfX, SM_ACF_N, maxLag, g_acfOut);
            for (k = 0; k <= maxLag; ++k)
                sm_check(fabs(g_acfOut[k] - g_acfRef[k]) <= tol,
                         "SM8 autocorr", (int)isa, k,
                         g_acfOut[k], g_acfRef[k]);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* SM9: float-Skalarprodukt                                                  */
/* ------------------------------------------------------------------------- */

static void sm9_dot_f32(void)
{
    static const int counts[] = { 0, 1, 7, 8, 15, 16, 120, 127, 257 };
    const int ncounts = (int)(sizeof(counts) / sizeof(counts[0]));
#if SM_HAVE_NEON
    PL_SimdIsa isas[2] = {PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_NEON};
#else
    PL_SimdIsa isas[3] = { PL_SIMD_ISA_SCALAR, PL_SIMD_ISA_SSE2,
                           PL_SIMD_ISA_AVX2 };
#endif
    const int nisas = (int)(sizeof(isas) / sizeof(isas[0]));
    int i, ci, ii;

    for (i = 0; i < SM_D64_N; ++i) {
        g_f32a[i] = sm_rand() * 2.0f - 1.0f;
        g_f32b[i] = sm_rand() * 2.0f - 1.0f;
    }

    for (ci = 0; ci < ncounts; ++ci) {
        const int n = counts[ci];
        float ref;

        pl_simd_force_isa_for_test((int)PL_SIMD_ISA_SCALAR);
        ref = pl_simd_dot_f32(g_f32a, g_f32b, n);
        for (ii = 0; ii < nisas; ++ii) {
            const PL_SimdIsa isa = isas[ii];
            const float tol = 5.0e-5f * (1.0f + fabsf(ref));
            float got;

            if (!sm_isa(isa))
                continue;
            got = pl_simd_dot_f32(g_f32a, g_f32b, n);
            sm_check(fabsf(got - ref) <= tol, "SM9 dot f32",
                     (int)isa, n, got, ref);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* SM5: RT-Guard                                                             */
/* ------------------------------------------------------------------------- */

static void sm5_rt_guard(void)
{
    int i;

    if (!pl_rt_guard_mechanism_available()) {
        printf("SM5 RT-Guard: SKIP (Mechanismus nicht einkompiliert)\n");
        return;
    }

    for (i = 0; i < 64; i++) {
        g_in[2 * i] = (float)i;
        g_in[2 * i + 1] = (float)(63 - i);
        g_mag[i] = 1.0f + (float)i;
        g_phase[i] = 0.01f * (float)i;
        g_denseX[i] = 0.01f * (float)i;
        g_denseB[i] = 0.001f * (float)i;
        g_acfX[i] = 0.01 * (double)i;
        g_f32a[i] = 0.01f * (float)i;
        g_f32b[i] = 0.02f * (float)i;
    }

    pl_rt_guard_reset();
    pl_rt_guard_enter("simd_math SM5");
    pl_simd_cart_to_polar_2x(g_in, 64, g_outMag, g_outPhase);
    pl_simd_polar_to_cart(g_mag, g_phase, 64, g_outI);
    pl_simd_formant_log_slope(g_mag, 64, -27.631021115928547f,
                              27.631021115928547f, g_ref);
    (void)pl_simd_formant_exp_unslope(g_phase, 64, -27.631021115928547f,
                                      27.631021115928547f, 1.0e-9f, g_ref);
    pl_simd_dense_f32(g_denseX, 64, g_denseW, g_denseB, 64, g_denseY, 1);
    (void)pl_simd_dot_f64(g_acfX, g_acfX, 64);
    pl_simd_autocorr_f64(g_acfX, 64, 17, g_acfOut);
    (void)pl_simd_dot_f32(g_f32a, g_f32b, 64);
    pl_rt_guard_exit();

    sm_check(pl_rt_guard_violation_count() == 0, "SM5 RT allocation",
             -1, -1, pl_rt_guard_violation_count(), 0);
}

int main(void)
{
    const PL_SimdIsa best = pl_simd_active_isa();

    printf("WP-88a SIMD-Mathe-Test (aktive ISA: %d)\n", (int)best);

    /* Urspruengliche Auto-ISA fuer die SM1..SM3-Laeufe wiederherstellen. */
    pl_simd_force_isa_for_test(-1);

#if SM_HAVE_NEON
    if (pl_simd_active_isa() != PL_SIMD_ISA_NEON) {
        printf("FAIL ARM64 aktive ISA = %d (erwartet NEON)\n", (int)pl_simd_active_isa());
        g_fail++;
    }
#endif

    sm1_cart(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm1_cart(PL_SIMD_ISA_NEON);
#else
    sm1_cart(PL_SIMD_ISA_SSE2);
    sm1_cart(PL_SIMD_ISA_AVX2);
#endif
    sm2_polar(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm2_polar(PL_SIMD_ISA_NEON);
#else
    sm2_polar(PL_SIMD_ISA_SSE2);
    sm2_polar(PL_SIMD_ISA_AVX2);
#endif
    sm3_log(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm3_log(PL_SIMD_ISA_NEON);
#else
    sm3_log(PL_SIMD_ISA_SSE2);
    sm3_log(PL_SIMD_ISA_AVX2);
#endif
    sm3_exp(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm3_exp(PL_SIMD_ISA_NEON);
#else
    sm3_exp(PL_SIMD_ISA_SSE2);
    sm3_exp(PL_SIMD_ISA_AVX2);
#endif

    sm4_tail();
    sm5_rt_guard();

    sm6_dense(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm6_dense(PL_SIMD_ISA_NEON);
#else
    sm6_dense(PL_SIMD_ISA_SSE2);
    sm6_dense(PL_SIMD_ISA_AVX2);
#endif
    sm6_tanh_edges(PL_SIMD_ISA_SCALAR);
#if SM_HAVE_NEON
    sm6_tanh_edges(PL_SIMD_ISA_NEON);
#else
    sm6_tanh_edges(PL_SIMD_ISA_SSE2);
    sm6_tanh_edges(PL_SIMD_ISA_AVX2);
#endif
    sm7_dot_f64();
    sm8_autocorr_f64();
    sm9_dot_f32();

    pl_simd_force_isa_for_test(-1);

    if (g_fail != 0) {
        printf("simd_math: %d Fehler\n", g_fail);
        return 1;
    }
    printf("simd_math: OK\n");
    return 0;
}
