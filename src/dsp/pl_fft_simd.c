/*
 * PitchLab - WP-88b: Portable Pure-C11 SIMD Real-FFT
 *
 * Siehe pl_fft_simd.h. Aufbau:
 *   - reelle N-Punkt-FFT reduziert auf eine komplexe FFT der Laenge M = N/2
 *     (Split-Complex: x[2m] + i*x[2m+1]).
 *   - Stockham-Autosort-Radix-4/2, Ping-Pong zwischen zwei SoA-Puffern
 *     (re[], im[]) -> keine Bit-Reversal-Permutation.
 *   - Twiddles je Stufe sowie die Unpack-/Prepack-Twiddles werden in
 *     pl_fft_simd_plan_create() mit double-Praezision vorberechnet.
 *   - Innere Buttern: 8-wide AVX2+FMA, 4-wide SSE2, sonst Skalar.
 *
 * Kein `-march=native`, kein `-ffast-math`. Die AVX2-Funktionen tragen ihr
 * eigenes target-Attribut; die Auswahl erfolgt ueber __builtin_cpu_supports.
 */

#include "pl_fft_simd.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Plattform-Auswahl                                                          */
/* ------------------------------------------------------------------------- */

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
# define PL_FFT_SIMD_HAVE_X86 1
# include <immintrin.h>
#else
# define PL_FFT_SIMD_HAVE_X86 0
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#if !defined(PL_FFT_SIMD_HAVE_NEON)
#define PL_FFT_SIMD_HAVE_NEON 1
#endif
#include <arm_neon.h>
#elif !defined(PL_FFT_SIMD_HAVE_NEON)
#define PL_FFT_SIMD_HAVE_NEON 0
#endif

#if PL_FFT_SIMD_HAVE_X86 && (defined(__x86_64__) || defined(_M_X64) \
    || defined(__SSE2__) || (defined(_M_IX86_FP) && (_M_IX86_FP >= 2)))
# define PL_FFT_SIMD_HAVE_SSE2 1
#else
# define PL_FFT_SIMD_HAVE_SSE2 0
#endif

#if PL_FFT_SIMD_HAVE_X86 && (defined(__GNUC__) || defined(__clang__))
# define PL_FFT_SIMD_HAVE_CPU_DISPATCH 1
#else
# define PL_FFT_SIMD_HAVE_CPU_DISPATCH 0
#endif

/* AVX2-Intrinsics sind nur mit target-Attribut (GCC/Clang) sinnvoll. */
#define PL_FFT_SIMD_HAVE_AVX2_CODE PL_FFT_SIMD_HAVE_CPU_DISPATCH

#if defined(__GNUC__) || defined(__clang__)
# define PL_FFT_SIMD_SSE2_FN __attribute__((target("sse2")))
# define PL_FFT_SIMD_AVX2_FN __attribute__((target("avx2,fma")))
#else
# define PL_FFT_SIMD_SSE2_FN
# define PL_FFT_SIMD_AVX2_FN
#endif

/* ------------------------------------------------------------------------- */
/* ISA-Erkennung (atomar gecacht, Force-Hook nur fuer Tests)                  */
/* ------------------------------------------------------------------------- */

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) \
    && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_FFT_SIMD_ATOMIC_INT _Atomic int
# define PL_FFT_SIMD_LOAD(p)    atomic_load_explicit((p), memory_order_acquire)
# define PL_FFT_SIMD_STORE(p,v) atomic_store_explicit((p), (v), memory_order_release)
# define PL_FFT_SIMD_CAS(p,e,v) atomic_compare_exchange_strong_explicit( \
                                    (p), (e), (v), memory_order_release, \
                                    memory_order_acquire)
#else
# define PL_FFT_SIMD_ATOMIC_INT int
# define PL_FFT_SIMD_LOAD(p)    (*(p))
# define PL_FFT_SIMD_STORE(p,v) (*(p) = (v))
# define PL_FFT_SIMD_CAS(p,e,v) ( (*(e) == *(p)) ? (*(p) = (v), 1) : (*(e) = *(p), 0) )
#endif

/* Interne Kodierung: 0 = Skalar, 1 = SSE2, 2 = AVX2, 3 = NEON.
 * Cache-Variable: 0 = uninitialisiert, sonst Internwert + 1.
 * Force-Variable: 0 = automatisch, sonst Internwert + 1. */
static PL_FFT_SIMD_ATOMIC_INT g_pl_fft_cached = 0;
static PL_FFT_SIMD_ATOMIC_INT g_pl_fft_forced = 0;

static int pl_fft_detect_best(void)
{
#if PL_FFT_SIMD_HAVE_NEON
    return 3;
#elif PL_FFT_SIMD_HAVE_CPU_DISPATCH
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"))
        return 2;
#if PL_FFT_SIMD_HAVE_SSE2
    return 1;
#else
    return 0;
#endif
#elif PL_FFT_SIMD_HAVE_SSE2
    return 1;
#else
    return 0;
#endif
}

static int pl_fft_current_isa(void)
{
    int forced = PL_FFT_SIMD_LOAD(&g_pl_fft_forced);

    if (forced != 0)
        return forced - 1;

    {
        int cached = PL_FFT_SIMD_LOAD(&g_pl_fft_cached);

        if (cached == 0) {
            int expected = 0;
            int value = pl_fft_detect_best() + 1;

            if (!PL_FFT_SIMD_CAS(&g_pl_fft_cached, &expected, value))
                cached = expected;
            else
                cached = value;
        }
        return cached - 1;
    }
}

int pl_fft_simd_available(void)
{
#if PL_FFT_SIMD_HAVE_NEON || PL_FFT_SIMD_HAVE_SSE2
    return 1;
#else
    return 0;
#endif
}

PL_FftSimdIsa pl_fft_simd_active_isa(void)
{
    return (PL_FftSimdIsa)pl_fft_current_isa();
}

PL_FftSimdIsa pl_fft_simd_force_isa_for_test(int isa)
{
    int want = -1; /* -1 = automatisch */

#if PL_FFT_SIMD_HAVE_NEON
    if (isa == (int)PL_FFT_SIMD_ISA_SCALAR)
        want = 0;
    else if (isa == (int)PL_FFT_SIMD_ISA_NEON)
        want = 3;
#else
    const int best = pl_fft_detect_best();

    if (isa == (int)PL_FFT_SIMD_ISA_SCALAR)
        want = 0;
#if PL_FFT_SIMD_HAVE_SSE2
    else if (isa == (int)PL_FFT_SIMD_ISA_SSE2 && best >= 1)
        want = 1;
#endif
#if PL_FFT_SIMD_HAVE_CPU_DISPATCH
    else if (isa == (int)PL_FFT_SIMD_ISA_AVX2 && best >= 2)
        want = 2;
#endif
    (void)best;
#endif

    PL_FFT_SIMD_STORE(&g_pl_fft_forced, want + 1);
    return (PL_FftSimdIsa)pl_fft_current_isa();
}

/* ------------------------------------------------------------------------- */
/* 32-Byte-aligned Allokation (portables C11, kein POSIX-Feature-Makro)      */
/* ------------------------------------------------------------------------- */

static void* pl_fft_aligned_alloc(size_t bytes)
{
    void* raw = malloc(bytes + 32u + sizeof(void*));
    uintptr_t p;

    if (raw == NULL)
        return NULL;
    p = (uintptr_t)raw + sizeof(void*);
    p = (p + 31u) & ~(uintptr_t)31u;
    ((void**)p)[-1] = raw;
    return (void*)p;
}

static void pl_fft_aligned_free(void* p)
{
    if (p != NULL)
        free(((void**)p)[-1]);
}

/* ------------------------------------------------------------------------- */
/* Plan-Struktur                                                              */
/* ------------------------------------------------------------------------- */

#define PL_FFT_SIMD_MAX_STAGES 10
#define PL_FFT_SIMD_TWO_PI (6.283185307179586476925286766559005768)

typedef struct {
    int n;      /* Problemgroesse dieser Stufe */
    int s;      /* Stride (Abstand benachbarter q-Werte) */
    int radix;  /* 4 oder 2 */
    int tw_off; /* Index in den Twiddle-Array (in 6-float-Einheiten) */
} pl_fft_simd_stage;

struct PL_FftSimdPlan {
    int N;
    int M;
    int nstages;
    pl_fft_simd_stage stage[PL_FFT_SIMD_MAX_STAGES];
    float* tw;  /* 6 floats je p: cos/sin(theta), 2theta, 3theta */
    float* ur;  /* cos(2*pi*k/N), k = 0..M-1 */
    float* ui;  /* sin(2*pi*k/N), k = 0..M-1 */
    float* reA;
    float* imA;
    float* reB;
    float* imB;
};

static void pl_fft_simd_plan_free(PL_FftSimdPlan* plan)
{
    if (plan == NULL)
        return;
    pl_fft_aligned_free(plan->tw);
    pl_fft_aligned_free(plan->ur);
    pl_fft_aligned_free(plan->ui);
    pl_fft_aligned_free(plan->reA);
    pl_fft_aligned_free(plan->imA);
    pl_fft_aligned_free(plan->reB);
    pl_fft_aligned_free(plan->imB);
    free(plan);
}

/* ------------------------------------------------------------------------- */
/* Skalare Stufen-Kerne                                                       */
/* ------------------------------------------------------------------------- */

static void pl_stage4_scalar(const float* xr, const float* xi,
                             float* yr, float* yi,
                             int n, int s, const float* tw, int inverse)
{
    const int nq = n >> 2;
    const int step = s * nq;
    const float sgn = inverse ? 1.0f : -1.0f;
    const float dir = inverse ? 1.0f : -1.0f;
    int p, q;

    for (p = 0; p < nq; ++p) {
        const float* tp = tw + 6 * p;
        const float w1r = tp[0], w1i = sgn * tp[1];
        const float w2r = tp[2], w2i = sgn * tp[3];
        const float w3r = tp[4], w3i = sgn * tp[5];
        const int b0 = s * p;
        const int b1 = b0 + step;
        const int b2 = b1 + step;
        const int b3 = b2 + step;
        const int o = b0 << 2;

        for (q = 0; q < s; ++q) {
            const float a0r = xr[b0 + q], a0i = xi[b0 + q];
            const float a1r = xr[b1 + q], a1i = xi[b1 + q];
            const float a2r = xr[b2 + q], a2i = xi[b2 + q];
            const float a3r = xr[b3 + q], a3i = xi[b3 + q];
            const float Ar = a0r + a2r, Ai = a0i + a2i;
            const float Br = a0r - a2r, Bi = a0i - a2i;
            const float Cr = a1r + a3r, Ci = a1i + a3i;
            const float Dr = a1r - a3r, Di = a1i - a3i;
            const float z0r = Ar + Cr, z0i = Ai + Ci;
            const float tr = Ar - Cr, ti = Ai - Ci;
            const float Pr = Br - dir * Di, Pi = Bi + dir * Dr;
            const float Qr = Br + dir * Di, Qi = Bi - dir * Dr;
            const float z1r = tr * w2r - ti * w2i;
            const float z1i = tr * w2i + ti * w2r;
            const float z2r = Pr * w1r - Pi * w1i;
            const float z2i = Pr * w1i + Pi * w1r;
            const float z3r = Qr * w3r - Qi * w3i;
            const float z3i = Qr * w3i + Qi * w3r;

            yr[o + q]         = z0r; yi[o + q]         = z0i;
            yr[o + s + q]     = z2r; yi[o + s + q]     = z2i;
            yr[o + 2 * s + q] = z1r; yi[o + 2 * s + q] = z1i;
            yr[o + 3 * s + q] = z3r; yi[o + 3 * s + q] = z3i;
        }
    }
}

static void pl_stage2_scalar(const float* xr, const float* xi,
                             float* yr, float* yi,
                             int n, int s, int inverse)
{
    int q;

    (void)n;       /* immer 2: Twiddle W_2^0 = 1 */
    (void)inverse;
    for (q = 0; q < s; ++q) {
        const float ar = xr[q], ai = xi[q];
        const float br = xr[q + s], bi = xi[q + s];

        yr[q]     = ar + br; yi[q]     = ai + bi;
        yr[q + s] = ar - br; yi[q + s] = ai - bi;
    }
}

/* ------------------------------------------------------------------------- */
/* SSE2-Stufen-Kerne                                                          */
/* ------------------------------------------------------------------------- */

#if PL_FFT_SIMD_HAVE_SSE2
PL_FFT_SIMD_SSE2_FN
static void pl_stage4_sse2(const float* xr, const float* xi,
                           float* yr, float* yi,
                           int n, int s, const float* tw, int inverse)
{
    const int nq = n >> 2;
    const int step = s * nq;
    const __m128 sgn = _mm_set1_ps(inverse ? 1.0f : -1.0f);
    const __m128 dir = sgn;
    int p, q;

    for (p = 0; p < nq; ++p) {
        const float* tp = tw + 6 * p;
        const __m128 w1r = _mm_set1_ps(tp[0]);
        const __m128 w1i = _mm_mul_ps(sgn, _mm_set1_ps(tp[1]));
        const __m128 w2r = _mm_set1_ps(tp[2]);
        const __m128 w2i = _mm_mul_ps(sgn, _mm_set1_ps(tp[3]));
        const __m128 w3r = _mm_set1_ps(tp[4]);
        const __m128 w3i = _mm_mul_ps(sgn, _mm_set1_ps(tp[5]));
        const int b0 = s * p;
        const int b1 = b0 + step;
        const int b2 = b1 + step;
        const int b3 = b2 + step;
        const int o = b0 << 2;

        for (q = 0; q < s; q += 4) {
            const __m128 a0r = _mm_loadu_ps(xr + b0 + q);
            const __m128 a0i = _mm_loadu_ps(xi + b0 + q);
            const __m128 a1r = _mm_loadu_ps(xr + b1 + q);
            const __m128 a1i = _mm_loadu_ps(xi + b1 + q);
            const __m128 a2r = _mm_loadu_ps(xr + b2 + q);
            const __m128 a2i = _mm_loadu_ps(xi + b2 + q);
            const __m128 a3r = _mm_loadu_ps(xr + b3 + q);
            const __m128 a3i = _mm_loadu_ps(xi + b3 + q);
            const __m128 Ar = _mm_add_ps(a0r, a2r), Ai = _mm_add_ps(a0i, a2i);
            const __m128 Br = _mm_sub_ps(a0r, a2r), Bi = _mm_sub_ps(a0i, a2i);
            const __m128 Cr = _mm_add_ps(a1r, a3r), Ci = _mm_add_ps(a1i, a3i);
            const __m128 Dr = _mm_sub_ps(a1r, a3r), Di = _mm_sub_ps(a1i, a3i);
            const __m128 z0r = _mm_add_ps(Ar, Cr), z0i = _mm_add_ps(Ai, Ci);
            const __m128 tr = _mm_sub_ps(Ar, Cr), ti = _mm_sub_ps(Ai, Ci);
            const __m128 Pr = _mm_sub_ps(Br, _mm_mul_ps(dir, Di));
            const __m128 Pi = _mm_add_ps(Bi, _mm_mul_ps(dir, Dr));
            const __m128 Qr = _mm_add_ps(Br, _mm_mul_ps(dir, Di));
            const __m128 Qi = _mm_sub_ps(Bi, _mm_mul_ps(dir, Dr));
            const __m128 z1r = _mm_sub_ps(_mm_mul_ps(tr, w2r), _mm_mul_ps(ti, w2i));
            const __m128 z1i = _mm_add_ps(_mm_mul_ps(tr, w2i), _mm_mul_ps(ti, w2r));
            const __m128 z2r = _mm_sub_ps(_mm_mul_ps(Pr, w1r), _mm_mul_ps(Pi, w1i));
            const __m128 z2i = _mm_add_ps(_mm_mul_ps(Pr, w1i), _mm_mul_ps(Pi, w1r));
            const __m128 z3r = _mm_sub_ps(_mm_mul_ps(Qr, w3r), _mm_mul_ps(Qi, w3i));
            const __m128 z3i = _mm_add_ps(_mm_mul_ps(Qr, w3i), _mm_mul_ps(Qi, w3r));

            _mm_storeu_ps(yr + o + q, z0r);
            _mm_storeu_ps(yi + o + q, z0i);
            _mm_storeu_ps(yr + o + s + q, z2r);
            _mm_storeu_ps(yi + o + s + q, z2i);
            _mm_storeu_ps(yr + o + 2 * s + q, z1r);
            _mm_storeu_ps(yi + o + 2 * s + q, z1i);
            _mm_storeu_ps(yr + o + 3 * s + q, z3r);
            _mm_storeu_ps(yi + o + 3 * s + q, z3i);
        }
    }
}

PL_FFT_SIMD_SSE2_FN
static void pl_stage2_sse2(const float* xr, const float* xi,
                           float* yr, float* yi,
                           int n, int s, int inverse)
{
    int q;

    (void)n;
    (void)inverse;
    for (q = 0; q < s; q += 4) {
        const __m128 ar = _mm_loadu_ps(xr + q);
        const __m128 ai = _mm_loadu_ps(xi + q);
        const __m128 br = _mm_loadu_ps(xr + q + s);
        const __m128 bi = _mm_loadu_ps(xi + q + s);

        _mm_storeu_ps(yr + q, _mm_add_ps(ar, br));
        _mm_storeu_ps(yi + q, _mm_add_ps(ai, bi));
        _mm_storeu_ps(yr + q + s, _mm_sub_ps(ar, br));
        _mm_storeu_ps(yi + q + s, _mm_sub_ps(ai, bi));
    }
}
#endif /* PL_FFT_SIMD_HAVE_SSE2 */

/* ------------------------------------------------------------------------- */
/* ARM64-NEON-Stufen-Kerne und Hilfsfunktionen (4-wide)                       */
/* ------------------------------------------------------------------------- */

#if PL_FFT_SIMD_HAVE_NEON

static float32x4_t pl_fft_neon_rev4(float32x4_t v)
{
    const float32x4_t r = vrev64q_f32(v);

    return vextq_f32(r, r, 2);
}

static void pl_stage4_neon(const float* xr, const float* xi, float* yr, float* yi, int n, int s,
                           const float* tw, int inverse)
{
    const int nq = n >> 2;
    const int step = s * nq;
    const float32x4_t sgn = vdupq_n_f32(inverse ? 1.0f : -1.0f);
    const float32x4_t dir = sgn;
    int p, q;

    for (p = 0; p < nq; ++p) {
        const float* tp = tw + 6 * p;
        const float32x4_t w1r = vdupq_n_f32(tp[0]);
        const float32x4_t w1i = vmulq_f32(sgn, vdupq_n_f32(tp[1]));
        const float32x4_t w2r = vdupq_n_f32(tp[2]);
        const float32x4_t w2i = vmulq_f32(sgn, vdupq_n_f32(tp[3]));
        const float32x4_t w3r = vdupq_n_f32(tp[4]);
        const float32x4_t w3i = vmulq_f32(sgn, vdupq_n_f32(tp[5]));
        const int b0 = s * p;
        const int b1 = b0 + step;
        const int b2 = b1 + step;
        const int b3 = b2 + step;
        const int o = b0 << 2;

        for (q = 0; q < s; q += 4) {
            const float32x4_t a0r = vld1q_f32(xr + b0 + q);
            const float32x4_t a0i = vld1q_f32(xi + b0 + q);
            const float32x4_t a1r = vld1q_f32(xr + b1 + q);
            const float32x4_t a1i = vld1q_f32(xi + b1 + q);
            const float32x4_t a2r = vld1q_f32(xr + b2 + q);
            const float32x4_t a2i = vld1q_f32(xi + b2 + q);
            const float32x4_t a3r = vld1q_f32(xr + b3 + q);
            const float32x4_t a3i = vld1q_f32(xi + b3 + q);
            const float32x4_t Ar = vaddq_f32(a0r, a2r);
            const float32x4_t Ai = vaddq_f32(a0i, a2i);
            const float32x4_t Br = vsubq_f32(a0r, a2r);
            const float32x4_t Bi = vsubq_f32(a0i, a2i);
            const float32x4_t Cr = vaddq_f32(a1r, a3r);
            const float32x4_t Ci = vaddq_f32(a1i, a3i);
            const float32x4_t Dr = vsubq_f32(a1r, a3r);
            const float32x4_t Di = vsubq_f32(a1i, a3i);
            const float32x4_t z0r = vaddq_f32(Ar, Cr);
            const float32x4_t z0i = vaddq_f32(Ai, Ci);
            const float32x4_t tr = vsubq_f32(Ar, Cr);
            const float32x4_t ti = vsubq_f32(Ai, Ci);
            const float32x4_t Pr = vfmsq_f32(Br, dir, Di);
            const float32x4_t Pi = vfmaq_f32(Bi, dir, Dr);
            const float32x4_t Qr = vfmaq_f32(Br, dir, Di);
            const float32x4_t Qi = vfmsq_f32(Bi, dir, Dr);
            const float32x4_t z1r = vfmsq_f32(vmulq_f32(tr, w2r), ti, w2i);
            const float32x4_t z1i = vfmaq_f32(vmulq_f32(ti, w2r), tr, w2i);
            const float32x4_t z2r = vfmsq_f32(vmulq_f32(Pr, w1r), Pi, w1i);
            const float32x4_t z2i = vfmaq_f32(vmulq_f32(Pi, w1r), Pr, w1i);
            const float32x4_t z3r = vfmsq_f32(vmulq_f32(Qr, w3r), Qi, w3i);
            const float32x4_t z3i = vfmaq_f32(vmulq_f32(Qi, w3r), Qr, w3i);

            vst1q_f32(yr + o + q, z0r);
            vst1q_f32(yi + o + q, z0i);
            vst1q_f32(yr + o + s + q, z2r);
            vst1q_f32(yi + o + s + q, z2i);
            vst1q_f32(yr + o + 2 * s + q, z1r);
            vst1q_f32(yi + o + 2 * s + q, z1i);
            vst1q_f32(yr + o + 3 * s + q, z3r);
            vst1q_f32(yi + o + 3 * s + q, z3i);
        }
    }
}

static void pl_stage2_neon(const float* xr, const float* xi, float* yr, float* yi, int n, int s,
                           int inverse)
{
    int q;

    (void)n;
    (void)inverse;
    for (q = 0; q < s; q += 4) {
        const float32x4_t ar = vld1q_f32(xr + q);
        const float32x4_t ai = vld1q_f32(xi + q);
        const float32x4_t br = vld1q_f32(xr + q + s);
        const float32x4_t bi = vld1q_f32(xi + q + s);

        vst1q_f32(yr + q, vaddq_f32(ar, br));
        vst1q_f32(yi + q, vaddq_f32(ai, bi));
        vst1q_f32(yr + q + s, vsubq_f32(ar, br));
        vst1q_f32(yi + q + s, vsubq_f32(ai, bi));
    }
}

static void pl_deinterleave_neon(const float* td, float* re, float* im, int M)
{
    int m;

    for (m = 0; m + 4 <= M; m += 4) {
        const float32x4x2_t pair = vld2q_f32(td + 2 * m);

        vst1q_f32(re + m, pair.val[0]);
        vst1q_f32(im + m, pair.val[1]);
    }
    for (; m < M; ++m) {
        re[m] = td[2 * m];
        im[m] = td[2 * m + 1];
    }
}

static void pl_interleave_neon(const float* re, const float* im, int M, float scale, float* td)
{
    const float32x4_t sc = vdupq_n_f32(scale);
    int m;

    for (m = 0; m + 4 <= M; m += 4) {
        float32x4x2_t pair;

        pair.val[0] = vmulq_f32(vld1q_f32(re + m), sc);
        pair.val[1] = vmulq_f32(vld1q_f32(im + m), sc);
        vst2q_f32(td + 2 * m, pair);
    }
    for (; m < M; ++m) {
        td[2 * m] = re[m] * scale;
        td[2 * m + 1] = im[m] * scale;
    }
}

static void pl_unpack_neon(const float* zr, const float* zi, const float* ur, const float* ui,
                           int M, float* f)
{
    const float32x4_t half = vdupq_n_f32(0.5f);
    int k = 1;

    f[0] = zr[0] + zi[0];
    f[1] = 0.0f;
    f[2 * M] = zr[0] - zi[0];
    f[2 * M + 1] = 0.0f;

    for (; k + 4 <= M; k += 4) {
        const float32x4_t cr = vld1q_f32(zr + k);
        const float32x4_t ci = vld1q_f32(zi + k);
        const int m0 = M - k - 3;
        const float32x4_t br = pl_fft_neon_rev4(vld1q_f32(zr + m0));
        const float32x4_t bi = pl_fft_neon_rev4(vld1q_f32(zi + m0));
        const float32x4_t er = vmulq_f32(half, vaddq_f32(cr, br));
        const float32x4_t ei = vmulq_f32(half, vsubq_f32(ci, bi));
        const float32x4_t dr = vmulq_f32(half, vaddq_f32(ci, bi));
        const float32x4_t di = vmulq_f32(half, vsubq_f32(br, cr));
        const float32x4_t c = vld1q_f32(ur + k);
        const float32x4_t sn = vld1q_f32(ui + k);
        const float32x4_t xr = vfmaq_f32(vfmaq_f32(er, c, dr), sn, di);
        const float32x4_t xi = vfmsq_f32(vfmaq_f32(ei, c, di), sn, dr);
        float32x4x2_t pair;

        pair.val[0] = xr;
        pair.val[1] = xi;
        vst2q_f32(f + 2 * k, pair);
    }
    for (; k < M; ++k) {
        const float cr = zr[k], ci = zi[k];
        const float br = zr[M - k], bi = zi[M - k];
        const float er = 0.5f * (cr + br);
        const float ei = 0.5f * (ci - bi);
        const float dr = 0.5f * (ci + bi);
        const float di = 0.5f * (br - cr);
        const float c = ur[k], sn = ui[k];

        f[2 * k] = er + c * dr + sn * di;
        f[2 * k + 1] = ei + c * di - sn * dr;
    }
}

static void pl_prepack_neon(const float* f, const float* ur, const float* ui, int M, float* zr,
                            float* zi)
{
    int k = 1;

    zr[0] = f[0] + f[2 * M];
    zi[0] = f[0] - f[2 * M];

    for (; k + 4 <= M; k += 4) {
        const float32x4x2_t x = vld2q_f32(f + 2 * k);
        const int m0 = 2 * (M - k - 3);
        const float32x4x2_t y0 = vld2q_f32(f + m0);
        const float32x4_t xr = x.val[0];
        const float32x4_t xi = x.val[1];
        const float32x4_t yr = pl_fft_neon_rev4(y0.val[0]);
        const float32x4_t yi = pl_fft_neon_rev4(y0.val[1]);
        const float32x4_t tr = vsubq_f32(xr, yr);
        const float32x4_t ti = vaddq_f32(xi, yi);
        const float32x4_t c = vld1q_f32(ur + k);
        const float32x4_t sn = vld1q_f32(ui + k);
        const float32x4_t zr0 = vsubq_f32(vaddq_f32(xr, yr), vfmaq_f32(vmulq_f32(tr, sn), ti, c));
        const float32x4_t zi0 = vfmsq_f32(vfmaq_f32(vsubq_f32(xi, yi), tr, c), ti, sn);

        vst1q_f32(zr + k, zr0);
        vst1q_f32(zi + k, zi0);
    }
    for (; k < M; ++k) {
        const float xr = f[2 * k], xi = f[2 * k + 1];
        const float yr = f[2 * (M - k)], yi = f[2 * (M - k) + 1];
        const float tr = xr - yr, ti = xi + yi;
        const float c = ur[k], sn = ui[k];

        zr[k] = (xr + yr) - tr * sn - ti * c;
        zi[k] = (xi - yi) + tr * c - ti * sn;
    }
}

#endif /* PL_FFT_SIMD_HAVE_NEON */

/* ------------------------------------------------------------------------- */
/* AVX2-FMA-Stufen-Kerne                                                      */
/* ------------------------------------------------------------------------- */

#if PL_FFT_SIMD_HAVE_AVX2_CODE
PL_FFT_SIMD_AVX2_FN
static void pl_stage4_avx2(const float* xr, const float* xi,
                           float* yr, float* yi,
                           int n, int s, const float* tw, int inverse)
{
    const int nq = n >> 2;
    const int step = s * nq;
    const __m256 sgn = _mm256_set1_ps(inverse ? 1.0f : -1.0f);
    const __m256 dir = sgn;
    int p, q;

    for (p = 0; p < nq; ++p) {
        const float* tp = tw + 6 * p;
        const __m256 w1r = _mm256_set1_ps(tp[0]);
        const __m256 w1i = _mm256_mul_ps(sgn, _mm256_set1_ps(tp[1]));
        const __m256 w2r = _mm256_set1_ps(tp[2]);
        const __m256 w2i = _mm256_mul_ps(sgn, _mm256_set1_ps(tp[3]));
        const __m256 w3r = _mm256_set1_ps(tp[4]);
        const __m256 w3i = _mm256_mul_ps(sgn, _mm256_set1_ps(tp[5]));
        const int b0 = s * p;
        const int b1 = b0 + step;
        const int b2 = b1 + step;
        const int b3 = b2 + step;
        const int o = b0 << 2;

        for (q = 0; q < s; q += 8) {
            const __m256 a0r = _mm256_loadu_ps(xr + b0 + q);
            const __m256 a0i = _mm256_loadu_ps(xi + b0 + q);
            const __m256 a1r = _mm256_loadu_ps(xr + b1 + q);
            const __m256 a1i = _mm256_loadu_ps(xi + b1 + q);
            const __m256 a2r = _mm256_loadu_ps(xr + b2 + q);
            const __m256 a2i = _mm256_loadu_ps(xi + b2 + q);
            const __m256 a3r = _mm256_loadu_ps(xr + b3 + q);
            const __m256 a3i = _mm256_loadu_ps(xi + b3 + q);
            const __m256 Ar = _mm256_add_ps(a0r, a2r);
            const __m256 Ai = _mm256_add_ps(a0i, a2i);
            const __m256 Br = _mm256_sub_ps(a0r, a2r);
            const __m256 Bi = _mm256_sub_ps(a0i, a2i);
            const __m256 Cr = _mm256_add_ps(a1r, a3r);
            const __m256 Ci = _mm256_add_ps(a1i, a3i);
            const __m256 Dr = _mm256_sub_ps(a1r, a3r);
            const __m256 Di = _mm256_sub_ps(a1i, a3i);
            const __m256 z0r = _mm256_add_ps(Ar, Cr);
            const __m256 z0i = _mm256_add_ps(Ai, Ci);
            const __m256 tr = _mm256_sub_ps(Ar, Cr);
            const __m256 ti = _mm256_sub_ps(Ai, Ci);
            const __m256 Pr = _mm256_sub_ps(Br, _mm256_mul_ps(dir, Di));
            const __m256 Pi = _mm256_add_ps(Bi, _mm256_mul_ps(dir, Dr));
            const __m256 Qr = _mm256_add_ps(Br, _mm256_mul_ps(dir, Di));
            const __m256 Qi = _mm256_sub_ps(Bi, _mm256_mul_ps(dir, Dr));
            const __m256 z1r = _mm256_fmsub_ps(tr, w2r, _mm256_mul_ps(ti, w2i));
            const __m256 z1i = _mm256_fmadd_ps(tr, w2i, _mm256_mul_ps(ti, w2r));
            const __m256 z2r = _mm256_fmsub_ps(Pr, w1r, _mm256_mul_ps(Pi, w1i));
            const __m256 z2i = _mm256_fmadd_ps(Pr, w1i, _mm256_mul_ps(Pi, w1r));
            const __m256 z3r = _mm256_fmsub_ps(Qr, w3r, _mm256_mul_ps(Qi, w3i));
            const __m256 z3i = _mm256_fmadd_ps(Qr, w3i, _mm256_mul_ps(Qi, w3r));

            _mm256_storeu_ps(yr + o + q, z0r);
            _mm256_storeu_ps(yi + o + q, z0i);
            _mm256_storeu_ps(yr + o + s + q, z2r);
            _mm256_storeu_ps(yi + o + s + q, z2i);
            _mm256_storeu_ps(yr + o + 2 * s + q, z1r);
            _mm256_storeu_ps(yi + o + 2 * s + q, z1i);
            _mm256_storeu_ps(yr + o + 3 * s + q, z3r);
            _mm256_storeu_ps(yi + o + 3 * s + q, z3i);
        }
    }
}

PL_FFT_SIMD_AVX2_FN
static void pl_stage2_avx2(const float* xr, const float* xi,
                           float* yr, float* yi,
                           int n, int s, int inverse)
{
    int q;

    (void)n;
    (void)inverse;
    for (q = 0; q < s; q += 8) {
        const __m256 ar = _mm256_loadu_ps(xr + q);
        const __m256 ai = _mm256_loadu_ps(xi + q);
        const __m256 br = _mm256_loadu_ps(xr + q + s);
        const __m256 bi = _mm256_loadu_ps(xi + q + s);

        _mm256_storeu_ps(yr + q, _mm256_add_ps(ar, br));
        _mm256_storeu_ps(yi + q, _mm256_add_ps(ai, bi));
        _mm256_storeu_ps(yr + q + s, _mm256_sub_ps(ar, br));
        _mm256_storeu_ps(yi + q + s, _mm256_sub_ps(ai, bi));
    }
}
#endif /* PL_FFT_SIMD_HAVE_AVX2_CODE */

/* ------------------------------------------------------------------------- */
/* Komplexe FFT (Stockham, Ping-Pong)                                         */
/* ------------------------------------------------------------------------- */

static void pl_run_complex(PL_FftSimdPlan* plan, int inverse, int isa,
                           const float** out_re, const float** out_im)
{
    float* xr = plan->reA;
    float* xi = plan->imA;
    float* yr = plan->reB;
    float* yi = plan->imB;
    int i;

    /* isa is only referenced by the x86 SIMD dispatch paths below. */
    (void)isa;

    for (i = 0; i < plan->nstages; ++i) {
        const pl_fft_simd_stage* st = &plan->stage[i];
        float* t;

        if (st->radix == 4) {
            const float* tw = plan->tw + 6 * st->tw_off;
            int done = 0;
#if PL_FFT_SIMD_HAVE_NEON
            if (!done && isa >= 3 && (st->s & 3) == 0) {
                pl_stage4_neon(xr, xi, yr, yi, st->n, st->s, tw, inverse);
                done = 1;
            }
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
            if (!done && isa >= 2 && (st->s & 7) == 0) {
                pl_stage4_avx2(xr, xi, yr, yi, st->n, st->s, tw, inverse);
                done = 1;
            }
#endif
#if PL_FFT_SIMD_HAVE_SSE2
            if (!done && isa >= 1 && (st->s & 3) == 0) {
                pl_stage4_sse2(xr, xi, yr, yi, st->n, st->s, tw, inverse);
                done = 1;
            }
#endif
            if (!done)
                pl_stage4_scalar(xr, xi, yr, yi, st->n, st->s, tw, inverse);
        } else {
            int done = 0;
#if PL_FFT_SIMD_HAVE_NEON
            if (!done && isa >= 3 && (st->s & 3) == 0) {
                pl_stage2_neon(xr, xi, yr, yi, st->n, st->s, inverse);
                done = 1;
            }
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
            if (!done && isa >= 2 && (st->s & 7) == 0) {
                pl_stage2_avx2(xr, xi, yr, yi, st->n, st->s, inverse);
                done = 1;
            }
#endif
#if PL_FFT_SIMD_HAVE_SSE2
            if (!done && isa >= 1 && (st->s & 3) == 0) {
                pl_stage2_sse2(xr, xi, yr, yi, st->n, st->s, inverse);
                done = 1;
            }
#endif
            if (!done)
                pl_stage2_scalar(xr, xi, yr, yi, st->n, st->s, inverse);
        }

        t = xr; xr = yr; yr = t;
        t = xi; xi = yi; yi = t;
    }

    *out_re = xr;
    *out_im = xi;
}

/* ------------------------------------------------------------------------- */
/* Deinterleave: reelle Zeitdaten -> Split-Complex (SoA)                      */
/* ------------------------------------------------------------------------- */

static void pl_deinterleave_scalar(const float* td, float* re, float* im, int M)
{
    int m;

    for (m = 0; m < M; ++m) {
        re[m] = td[2 * m];
        im[m] = td[2 * m + 1];
    }
}

#if PL_FFT_SIMD_HAVE_SSE2
PL_FFT_SIMD_SSE2_FN
static void pl_deinterleave_sse2(const float* td, float* re, float* im, int M)
{
    int m;

    for (m = 0; m + 4 <= M; m += 4) {
        const __m128 a = _mm_loadu_ps(td + 2 * m);
        const __m128 b = _mm_loadu_ps(td + 2 * m + 4);
        const __m128 r = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 i = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));

        _mm_storeu_ps(re + m, r);
        _mm_storeu_ps(im + m, i);
    }
    for (; m < M; ++m) {
        re[m] = td[2 * m];
        im[m] = td[2 * m + 1];
    }
}
#endif

#if PL_FFT_SIMD_HAVE_AVX2_CODE
PL_FFT_SIMD_AVX2_FN
static void pl_deinterleave_avx2(const float* td, float* re, float* im, int M)
{
    int m;

    for (m = 0; m + 8 <= M; m += 8) {
        const __m256 a = _mm256_loadu_ps(td + 2 * m);
        const __m256 b = _mm256_loadu_ps(td + 2 * m + 8);
        __m256 r = _mm256_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
        __m256 i = _mm256_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));

        r = _mm256_castsi256_ps(
            _mm256_permute4x64_epi64(_mm256_castps_si256(r), 0xD8));
        i = _mm256_castsi256_ps(
            _mm256_permute4x64_epi64(_mm256_castps_si256(i), 0xD8));
        _mm256_storeu_ps(re + m, r);
        _mm256_storeu_ps(im + m, i);
    }
    for (; m < M; ++m) {
        re[m] = td[2 * m];
        im[m] = td[2 * m + 1];
    }
}
#endif

/* ------------------------------------------------------------------------- */
/* Interleave: Split-Complex (SoA) -> reelle Zeitdaten (mit 1/N-Skalierung)   */
/* ------------------------------------------------------------------------- */

static void pl_interleave_scalar(const float* re, const float* im, int M,
                                 float scale, float* td)
{
    int m;

    for (m = 0; m < M; ++m) {
        td[2 * m]     = re[m] * scale;
        td[2 * m + 1] = im[m] * scale;
    }
}

#if PL_FFT_SIMD_HAVE_SSE2
PL_FFT_SIMD_SSE2_FN
static void pl_interleave_sse2(const float* re, const float* im, int M,
                               float scale, float* td)
{
    const __m128 sc = _mm_set1_ps(scale);
    int m;

    for (m = 0; m + 4 <= M; m += 4) {
        const __m128 r = _mm_mul_ps(_mm_loadu_ps(re + m), sc);
        const __m128 i = _mm_mul_ps(_mm_loadu_ps(im + m), sc);
        const __m128 lo = _mm_unpacklo_ps(r, i);
        const __m128 hi = _mm_unpackhi_ps(r, i);

        _mm_storeu_ps(td + 2 * m, lo);
        _mm_storeu_ps(td + 2 * m + 4, hi);
    }
    for (; m < M; ++m) {
        td[2 * m]     = re[m] * scale;
        td[2 * m + 1] = im[m] * scale;
    }
}
#endif

#if PL_FFT_SIMD_HAVE_AVX2_CODE
PL_FFT_SIMD_AVX2_FN
static void pl_interleave_avx2(const float* re, const float* im, int M,
                               float scale, float* td)
{
    const __m256 sc = _mm256_set1_ps(scale);
    int m;

    for (m = 0; m + 8 <= M; m += 8) {
        const __m256 r = _mm256_mul_ps(_mm256_loadu_ps(re + m), sc);
        const __m256 i = _mm256_mul_ps(_mm256_loadu_ps(im + m), sc);
        const __m256 lo = _mm256_unpacklo_ps(r, i);
        const __m256 hi = _mm256_unpackhi_ps(r, i);
        const __m256 o0 = _mm256_permute2f128_ps(lo, hi, 0x20);
        const __m256 o1 = _mm256_permute2f128_ps(lo, hi, 0x31);

        _mm256_storeu_ps(td + 2 * m, o0);
        _mm256_storeu_ps(td + 2 * m + 8, o1);
    }
    for (; m < M; ++m) {
        td[2 * m]     = re[m] * scale;
        td[2 * m + 1] = im[m] * scale;
    }
}
#endif

/* ------------------------------------------------------------------------- */
/* Real-FFT Unpack: Z[0..M-1] -> fd[0..M]                                     */
/* ------------------------------------------------------------------------- */

static void pl_unpack_scalar(const float* zr, const float* zi,
                             const float* ur, const float* ui, int M, float* f)
{
    int k;

    f[0] = zr[0] + zi[0];
    f[1] = 0.0f;
    f[2 * M] = zr[0] - zi[0];
    f[2 * M + 1] = 0.0f;

    for (k = 1; k < M; ++k) {
        const float cr = zr[k], ci = zi[k];
        const float br = zr[M - k], bi = zi[M - k];
        const float er = 0.5f * (cr + br);
        const float ei = 0.5f * (ci - bi);
        const float dr = 0.5f * (ci + bi);
        const float di = 0.5f * (br - cr);
        const float c = ur[k], sn = ui[k];

        f[2 * k]     = er + c * dr + sn * di;
        f[2 * k + 1] = ei + c * di - sn * dr;
    }
}

#if PL_FFT_SIMD_HAVE_SSE2
PL_FFT_SIMD_SSE2_FN
static void pl_unpack_sse2(const float* zr, const float* zi,
                           const float* ur, const float* ui, int M, float* f)
{
    const __m128 half = _mm_set1_ps(0.5f);
    int k = 1;

    f[0] = zr[0] + zi[0];
    f[1] = 0.0f;
    f[2 * M] = zr[0] - zi[0];
    f[2 * M + 1] = 0.0f;

    for (; k + 4 <= M; k += 4) {
        const __m128 cr = _mm_loadu_ps(zr + k);
        const __m128 ci = _mm_loadu_ps(zi + k);
        const int m0 = M - k - 3;
        const __m128 brv = _mm_loadu_ps(zr + m0);
        const __m128 biv = _mm_loadu_ps(zi + m0);
        const __m128 br = _mm_shuffle_ps(brv, brv, _MM_SHUFFLE(0, 1, 2, 3));
        const __m128 bi = _mm_shuffle_ps(biv, biv, _MM_SHUFFLE(0, 1, 2, 3));
        const __m128 er = _mm_mul_ps(half, _mm_add_ps(cr, br));
        const __m128 ei = _mm_mul_ps(half, _mm_sub_ps(ci, bi));
        const __m128 dr = _mm_mul_ps(half, _mm_add_ps(ci, bi));
        const __m128 di = _mm_mul_ps(half, _mm_sub_ps(br, cr));
        const __m128 c = _mm_loadu_ps(ur + k);
        const __m128 sn = _mm_loadu_ps(ui + k);
        const __m128 xr = _mm_add_ps(er, _mm_add_ps(_mm_mul_ps(c, dr),
                                                    _mm_mul_ps(sn, di)));
        const __m128 xi = _mm_sub_ps(ei, _mm_sub_ps(_mm_mul_ps(sn, dr),
                                                    _mm_mul_ps(c, di)));
        const __m128 lo = _mm_unpacklo_ps(xr, xi);
        const __m128 hi = _mm_unpackhi_ps(xr, xi);

        _mm_storeu_ps(f + 2 * k, lo);
        _mm_storeu_ps(f + 2 * k + 4, hi);
    }
    for (; k < M; ++k) {
        const float cr = zr[k], ci = zi[k];
        const float br = zr[M - k], bi = zi[M - k];
        const float er = 0.5f * (cr + br);
        const float ei = 0.5f * (ci - bi);
        const float dr = 0.5f * (ci + bi);
        const float di = 0.5f * (br - cr);
        const float c = ur[k], sn = ui[k];

        f[2 * k]     = er + c * dr + sn * di;
        f[2 * k + 1] = ei + c * di - sn * dr;
    }
}
#endif

#if PL_FFT_SIMD_HAVE_AVX2_CODE
PL_FFT_SIMD_AVX2_FN
static void pl_unpack_avx2(const float* zr, const float* zi,
                           const float* ur, const float* ui, int M, float* f)
{
    const __m256 half = _mm256_set1_ps(0.5f);
    const __m256i rev = _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0);
    int k = 1;

    f[0] = zr[0] + zi[0];
    f[1] = 0.0f;
    f[2 * M] = zr[0] - zi[0];
    f[2 * M + 1] = 0.0f;

    for (; k + 8 <= M; k += 8) {
        const __m256 cr = _mm256_loadu_ps(zr + k);
        const __m256 ci = _mm256_loadu_ps(zi + k);
        const int m0 = M - k - 7;
        const __m256 br = _mm256_permutevar8x32_ps(_mm256_loadu_ps(zr + m0),
                                                   rev);
        const __m256 bi = _mm256_permutevar8x32_ps(_mm256_loadu_ps(zi + m0),
                                                   rev);
        const __m256 er = _mm256_mul_ps(half, _mm256_add_ps(cr, br));
        const __m256 ei = _mm256_mul_ps(half, _mm256_sub_ps(ci, bi));
        const __m256 dr = _mm256_mul_ps(half, _mm256_add_ps(ci, bi));
        const __m256 di = _mm256_mul_ps(half, _mm256_sub_ps(br, cr));
        const __m256 c = _mm256_loadu_ps(ur + k);
        const __m256 sn = _mm256_loadu_ps(ui + k);
        const __m256 xr = _mm256_fmadd_ps(sn, di,
                                          _mm256_fmadd_ps(c, dr, er));
        const __m256 t = _mm256_fmadd_ps(c, di, ei);
        const __m256 xi = _mm256_fnmadd_ps(sn, dr, t);
        const __m256 lo = _mm256_unpacklo_ps(xr, xi);
        const __m256 hi = _mm256_unpackhi_ps(xr, xi);
        const __m256 o0 = _mm256_permute2f128_ps(lo, hi, 0x20);
        const __m256 o1 = _mm256_permute2f128_ps(lo, hi, 0x31);

        _mm256_storeu_ps(f + 2 * k, o0);
        _mm256_storeu_ps(f + 2 * k + 8, o1);
    }
    for (; k < M; ++k) {
        const float cr = zr[k], ci = zi[k];
        const float br = zr[M - k], bi = zi[M - k];
        const float er = 0.5f * (cr + br);
        const float ei = 0.5f * (ci - bi);
        const float dr = 0.5f * (ci + bi);
        const float di = 0.5f * (br - cr);
        const float c = ur[k], sn = ui[k];

        f[2 * k]     = er + c * dr + sn * di;
        f[2 * k + 1] = ei + c * di - sn * dr;
    }
}
#endif

/* ------------------------------------------------------------------------- */
/* Real-FFT Prepack: fd[0..M] -> 2*Z[0..M-1]                                  */
/* ------------------------------------------------------------------------- */

static void pl_prepack_scalar(const float* f, const float* ur, const float* ui,
                              int M, float* zr, float* zi)
{
    int k;

    zr[0] = f[0] + f[2 * M];
    zi[0] = f[0] - f[2 * M];

    for (k = 1; k < M; ++k) {
        const float xr = f[2 * k], xi = f[2 * k + 1];
        const float yr = f[2 * (M - k)], yi = f[2 * (M - k) + 1];
        const float tr = xr - yr, ti = xi + yi;
        const float c = ur[k], sn = ui[k];

        zr[k] = (xr + yr) - tr * sn - ti * c;
        zi[k] = (xi - yi) + tr * c - ti * sn;
    }
}

#if PL_FFT_SIMD_HAVE_SSE2
PL_FFT_SIMD_SSE2_FN
static void pl_prepack_sse2(const float* f, const float* ur, const float* ui,
                            int M, float* zr, float* zi)
{
    int k = 1;

    zr[0] = f[0] + f[2 * M];
    zi[0] = f[0] - f[2 * M];

    for (; k + 4 <= M; k += 4) {
        const __m128 a = _mm_loadu_ps(f + 2 * k);
        const __m128 b = _mm_loadu_ps(f + 2 * k + 4);
        const __m128 xr = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 xi = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
        const int m0 = 2 * (M - k - 3);
        const __m128 a2 = _mm_loadu_ps(f + m0);
        const __m128 b2 = _mm_loadu_ps(f + m0 + 4);
        const __m128 yr0 = _mm_shuffle_ps(a2, b2, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 yi0 = _mm_shuffle_ps(a2, b2, _MM_SHUFFLE(3, 1, 3, 1));
        const __m128 yr = _mm_shuffle_ps(yr0, yr0, _MM_SHUFFLE(0, 1, 2, 3));
        const __m128 yi = _mm_shuffle_ps(yi0, yi0, _MM_SHUFFLE(0, 1, 2, 3));
        const __m128 tr = _mm_sub_ps(xr, yr);
        const __m128 ti = _mm_add_ps(xi, yi);
        const __m128 c = _mm_loadu_ps(ur + k);
        const __m128 sn = _mm_loadu_ps(ui + k);
        const __m128 zr0 = _mm_sub_ps(_mm_add_ps(xr, yr),
                                      _mm_add_ps(_mm_mul_ps(tr, sn),
                                                 _mm_mul_ps(ti, c)));
        const __m128 zi0 = _mm_sub_ps(_mm_add_ps(_mm_sub_ps(xi, yi),
                                                 _mm_mul_ps(tr, c)),
                                      _mm_mul_ps(ti, sn));

        _mm_storeu_ps(zr + k, zr0);
        _mm_storeu_ps(zi + k, zi0);
    }
    for (; k < M; ++k) {
        const float xr = f[2 * k], xi = f[2 * k + 1];
        const float yr = f[2 * (M - k)], yi = f[2 * (M - k) + 1];
        const float tr = xr - yr, ti = xi + yi;
        const float c = ur[k], sn = ui[k];

        zr[k] = (xr + yr) - tr * sn - ti * c;
        zi[k] = (xi - yi) + tr * c - ti * sn;
    }
}
#endif

#if PL_FFT_SIMD_HAVE_AVX2_CODE
PL_FFT_SIMD_AVX2_FN
static void pl_prepack_avx2(const float* f, const float* ur, const float* ui,
                            int M, float* zr, float* zi)
{
    const __m256i rev = _mm256_setr_epi32(7, 6, 5, 4, 3, 2, 1, 0);
    int k = 1;

    zr[0] = f[0] + f[2 * M];
    zi[0] = f[0] - f[2 * M];

    for (; k + 8 <= M; k += 8) {
        const __m256 a = _mm256_loadu_ps(f + 2 * k);
        const __m256 b = _mm256_loadu_ps(f + 2 * k + 8);
        __m256 xr = _mm256_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
        __m256 xi = _mm256_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
        const int m0 = 2 * (M - k - 7);
        const __m256 a2 = _mm256_loadu_ps(f + m0);
        const __m256 b2 = _mm256_loadu_ps(f + m0 + 8);
        __m256 yr = _mm256_shuffle_ps(a2, b2, _MM_SHUFFLE(2, 0, 2, 0));
        __m256 yi = _mm256_shuffle_ps(a2, b2, _MM_SHUFFLE(3, 1, 3, 1));
        const __m256 c = _mm256_loadu_ps(ur + k);
        const __m256 sn = _mm256_loadu_ps(ui + k);
        __m256 tr, ti, zr0, zi0;

        xr = _mm256_castsi256_ps(
            _mm256_permute4x64_epi64(_mm256_castps_si256(xr), 0xD8));
        xi = _mm256_castsi256_ps(
            _mm256_permute4x64_epi64(_mm256_castps_si256(xi), 0xD8));
        yr = _mm256_permutevar8x32_ps(
            _mm256_castsi256_ps(
                _mm256_permute4x64_epi64(_mm256_castps_si256(yr), 0xD8)),
            rev);
        yi = _mm256_permutevar8x32_ps(
            _mm256_castsi256_ps(
                _mm256_permute4x64_epi64(_mm256_castps_si256(yi), 0xD8)),
            rev);

        tr = _mm256_sub_ps(xr, yr);
        ti = _mm256_add_ps(xi, yi);
        zr0 = _mm256_sub_ps(_mm256_add_ps(xr, yr),
                            _mm256_fmadd_ps(ti, c, _mm256_mul_ps(tr, sn)));
        /* zi0 = (xi - yi) + tr*c - ti*sn */
        {
            const __m256 t = _mm256_fmadd_ps(tr, c, _mm256_sub_ps(xi, yi));

            zi0 = _mm256_fnmadd_ps(ti, sn, t);
        }

        _mm256_storeu_ps(zr + k, zr0);
        _mm256_storeu_ps(zi + k, zi0);
    }
    for (; k < M; ++k) {
        const float xr = f[2 * k], xi = f[2 * k + 1];
        const float yr = f[2 * (M - k)], yi = f[2 * (M - k) + 1];
        const float tr = xr - yr, ti = xi + yi;
        const float c = ur[k], sn = ui[k];

        zr[k] = (xr + yr) - tr * sn - ti * c;
        zi[k] = (xi - yi) + tr * c - ti * sn;
    }
}
#endif

/* ------------------------------------------------------------------------- */
/* Plan-Erzeugung (einziger Ort mit Allokationen)                             */
/* ------------------------------------------------------------------------- */

PL_FftSimdPlan* pl_fft_simd_plan_create(int N)
{
    PL_FftSimdPlan* plan;
    int M, n, s, nstages = 0, tw_entries = 0, i;

    if (N < 64 || N > 16384 || (N & (N - 1)) != 0)
        return NULL;
    if (!pl_fft_simd_available())
        return NULL;

    M = N >> 1;
    plan = (PL_FftSimdPlan*)calloc(1, sizeof(*plan));
    if (plan == NULL)
        return NULL;
    plan->N = N;
    plan->M = M;

    n = M;
    s = 1;
    while (n % 4 == 0) {
        if (nstages >= PL_FFT_SIMD_MAX_STAGES) {
            free(plan);
            return NULL;
        }
        plan->stage[nstages].n = n;
        plan->stage[nstages].s = s;
        plan->stage[nstages].radix = 4;
        plan->stage[nstages].tw_off = tw_entries;
        tw_entries += (n >> 2);
        ++nstages;
        n >>= 2;
        s <<= 2;
    }
    if (n == 2) {
        if (nstages >= PL_FFT_SIMD_MAX_STAGES) {
            free(plan);
            return NULL;
        }
        plan->stage[nstages].n = 2;
        plan->stage[nstages].s = s;
        plan->stage[nstages].radix = 2;
        plan->stage[nstages].tw_off = -1;
        ++nstages;
        n = 1;
    }
    if (n != 1) {
        free(plan);
        return NULL;
    }
    plan->nstages = nstages;

    plan->tw = (float*)pl_fft_aligned_alloc((size_t)tw_entries * 6u
                                            * sizeof(float));
    plan->ur = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    plan->ui = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    plan->reA = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    plan->imA = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    plan->reB = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    plan->imB = (float*)pl_fft_aligned_alloc((size_t)M * sizeof(float));
    if (plan->tw == NULL || plan->ur == NULL || plan->ui == NULL
        || plan->reA == NULL || plan->imA == NULL
        || plan->reB == NULL || plan->imB == NULL) {
        pl_fft_simd_plan_free(plan);
        return NULL;
    }

    for (i = 0; i < nstages; ++i) {
        int nq, p;
        float* stage_tw;

        if (plan->stage[i].radix != 4)
            continue;
        nq = plan->stage[i].n >> 2;
        stage_tw = plan->tw + 6 * plan->stage[i].tw_off;
        for (p = 0; p < nq; ++p) {
            const double th = PL_FFT_SIMD_TWO_PI * (double)p
                              / (double)plan->stage[i].n;
            float* tp = stage_tw + 6 * p;

            tp[0] = (float)cos(th);
            tp[1] = (float)sin(th);
            tp[2] = (float)cos(2.0 * th);
            tp[3] = (float)sin(2.0 * th);
            tp[4] = (float)cos(3.0 * th);
            tp[5] = (float)sin(3.0 * th);
        }
    }
    for (i = 0; i < M; ++i) {
        const double th = PL_FFT_SIMD_TWO_PI * (double)i / (double)N;

        plan->ur[i] = (float)cos(th);
        plan->ui[i] = (float)sin(th);
    }

    return plan;
}

void pl_fft_simd_plan_destroy(PL_FftSimdPlan** plan)
{
    if (plan == NULL || *plan == NULL)
        return;
    pl_fft_simd_plan_free(*plan);
    *plan = NULL;
}

/* ------------------------------------------------------------------------- */
/* Oeffentliche Vorwaerts-/Rueckwaerts-FFT                                    */
/* ------------------------------------------------------------------------- */

void pl_fft_simd_forward(PL_FftSimdPlan* plan, const float* td,
                         float_complex* fd)
{
    const float* zr;
    const float* zi;
    int isa;
    float* f;

    if (plan == NULL || td == NULL || fd == NULL)
        return;

    isa = pl_fft_current_isa();
    f = (float*)fd;

#if PL_FFT_SIMD_HAVE_NEON
    if (isa >= 3)
        pl_deinterleave_neon(td, plan->reA, plan->imA, plan->M);
    else
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
        if (isa >= 2)
        pl_deinterleave_avx2(td, plan->reA, plan->imA, plan->M);
    else
#endif
#if PL_FFT_SIMD_HAVE_SSE2
    if (isa >= 1)
        pl_deinterleave_sse2(td, plan->reA, plan->imA, plan->M);
    else
#endif
        pl_deinterleave_scalar(td, plan->reA, plan->imA, plan->M);

    pl_run_complex(plan, 0, isa, &zr, &zi);

#if PL_FFT_SIMD_HAVE_NEON
    if (isa >= 3) {
        pl_unpack_neon(zr, zi, plan->ur, plan->ui, plan->M, f);
        return;
    }
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
    if (isa >= 2) {
        pl_unpack_avx2(zr, zi, plan->ur, plan->ui, plan->M, f);
        return;
    }
#endif
#if PL_FFT_SIMD_HAVE_SSE2
    if (isa >= 1) {
        pl_unpack_sse2(zr, zi, plan->ur, plan->ui, plan->M, f);
        return;
    }
#endif
    pl_unpack_scalar(zr, zi, plan->ur, plan->ui, plan->M, f);
}

void pl_fft_simd_backward(PL_FftSimdPlan* plan, const float_complex* fd,
                          float* td)
{
    const float* zr;
    const float* zi;
    int isa;
    const float* f;
    float scale;

    if (plan == NULL || fd == NULL || td == NULL)
        return;

    isa = pl_fft_current_isa();
    f = (const float*)fd;

#if PL_FFT_SIMD_HAVE_NEON
    if (isa >= 3)
        pl_prepack_neon(f, plan->ur, plan->ui, plan->M, plan->reA, plan->imA);
    else
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
        if (isa >= 2)
        pl_prepack_avx2(f, plan->ur, plan->ui, plan->M, plan->reA, plan->imA);
    else
#endif
#if PL_FFT_SIMD_HAVE_SSE2
    if (isa >= 1)
        pl_prepack_sse2(f, plan->ur, plan->ui, plan->M, plan->reA, plan->imA);
    else
#endif
        pl_prepack_scalar(f, plan->ur, plan->ui, plan->M,
                          plan->reA, plan->imA);

    pl_run_complex(plan, 1, isa, &zr, &zi);

    scale = 1.0f / (float)plan->N;
#if PL_FFT_SIMD_HAVE_NEON
    if (isa >= 3) {
        pl_interleave_neon(zr, zi, plan->M, scale, td);
        return;
    }
#endif
#if PL_FFT_SIMD_HAVE_AVX2_CODE
    if (isa >= 2) {
        pl_interleave_avx2(zr, zi, plan->M, scale, td);
        return;
    }
#endif
#if PL_FFT_SIMD_HAVE_SSE2
    if (isa >= 1) {
        pl_interleave_sse2(zr, zi, plan->M, scale, td);
        return;
    }
#endif
    pl_interleave_scalar(zr, zi, plan->M, scale, td);
}
