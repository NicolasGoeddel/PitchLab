/*
 * PitchLab - WP-88a: Portable Pure-C11 SIMD-Mathe
 *
 * Siehe pl_simd_math.h fuer die Schnittstelle. Diese Datei enthaelt
 *   - einen portablen Skalar-Pfad (libm, immer vorhanden),
 *   - einen 4-wide-SSE2-Pfad (x86-64-Baseline),
 *   - einen 8-wide-AVX2+FMA-Pfad (nur per Laufzeit-Dispatch),
 *   - einen 4-wide-NEON-Pfad (ARM64-Baseline, f32) bzw. 2-wide (f64).
 *
 * Es wird KEIN `-march=native` und KEIN `-ffast-math` vorausgesetzt. Die
 * AVX2-Funktionen tragen ihr eigenes target-Attribut; die Auswahl erfolgt
 * einmalig ueber `__builtin_cpu_supports`. Alle Funktionen allokieren,
 * sperren und loggen nicht.
 */

#include "pl_simd_math.h"

#include <math.h>

/* ------------------------------------------------------------------------- */
/* Plattform-Auswahl                                                          */
/* ------------------------------------------------------------------------- */

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
# define PL_SIMD_HAVE_X86 1
# include <immintrin.h>
#else
# define PL_SIMD_HAVE_X86 0
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#if !defined(PL_SIMD_HAVE_NEON)
#define PL_SIMD_HAVE_NEON 1
#endif
#include <arm_neon.h>
#elif !defined(PL_SIMD_HAVE_NEON)
#define PL_SIMD_HAVE_NEON 0
#endif

#if PL_SIMD_HAVE_X86 && (defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__))
# define PL_SIMD_HAVE_SSE2 1
#else
# define PL_SIMD_HAVE_SSE2 0
#endif

#if PL_SIMD_HAVE_X86 && (defined(__GNUC__) || defined(__clang__))
# define PL_SIMD_HAVE_CPU_DISPATCH 1
#elif PL_SIMD_HAVE_X86
# define PL_SIMD_HAVE_CPU_DISPATCH 0
#else
# define PL_SIMD_HAVE_CPU_DISPATCH 0
#endif

#if defined(__GNUC__) || defined(__clang__)
# define PL_SIMD_SSE2_FN  __attribute__((target("sse2")))
# define PL_SIMD_AVX2_FN  __attribute__((target("avx2,fma")))
#else
# define PL_SIMD_SSE2_FN
# define PL_SIMD_AVX2_FN
#endif

/* ------------------------------------------------------------------------- */
/* Konstanten                                                                 */
/* ------------------------------------------------------------------------- */

#define PL_SIMD_MINPOS_F   (1.0e-30f)
#define PL_SIMD_LN2_F      (0.69314718055994530942f)
#define PL_SIMD_LOG2E_F    (1.44269504088896340736f)
#define PL_SIMD_LN2_HI_F   (0.693359375f)          /* exakt in float */
#define PL_SIMD_LN2_LO_F   (-2.12194440e-4f)

/* ------------------------------------------------------------------------- */
/* Portabler Skalar-Pfad (libm)                                               */
/* ------------------------------------------------------------------------- */

static void pl_simd_cart_one(float re, float im, float* outMag, float* outPhase)
{
    float m = 2.0f * sqrtf(re * re + im * im);
    float p = atan2f(im, re);

    if (!isfinite(m) || !isfinite(p)) {
        m = 0.0f;
        p = 0.0f;
    }
    *outMag = m;
    *outPhase = p;
}

static void pl_simd_polar_one(float mag, float phase, float* outRe, float* outIm)
{
    if (!isfinite(mag))
        mag = 0.0f;
    if (!isfinite(phase))
        phase = 0.0f;
    *outRe = mag * cosf(phase);
    *outIm = mag * sinf(phase);
}

static float pl_simd_log_one(float v, int idx, float logMin, float logMax)
{
    float l;

    /* max(v, 1e-30) inkl. NaN -> 1e-30: `!(v > minpos)` faengt NaN mit ab. */
    if (!(v > PL_SIMD_MINPOS_F))
        v = PL_SIMD_MINPOS_F;
    if (idx > 0)
        v *= (float)idx;
    l = logf(v);
    if (!(l > logMin))
        l = logMin;
    if (l > logMax)
        l = logMax;
    return l;
}

static float pl_simd_exp_one(float l, int idx, float logMin, float logMax,
                             float envMin)
{
    float e;

    if (!(l > logMin))
        l = logMin;   /* NaN und -Inf -> logMin */
    if (l > logMax)
        l = logMax;   /* +Inf -> logMax */
    e = expf(l);
    if (idx > 0)
        e /= (float)idx;
    if (!(e > envMin))
        e = envMin;
    return e;
}

/* WP-88c: tanh mit definierten Randwerten (NaN -> 0, +-Inf -> +-1). */
static float pl_simd_tanh_one(float x)
{
    if (isnan(x))
        return 0.0f;
    if (isinf(x))
        return (x > 0.0f) ? 1.0f : -1.0f;
    return tanhf(x);
}

static void pl_simd_dense_scalar(const float* x, int nIn, const float* w,
                                 const float* b, int nOut, float* y,
                                 int applyTanh)
{
    int i, j;

    for (j = 0; j < nOut; ++j)
        y[j] = b[j];
    for (i = 0; i < nIn; ++i) {
        const float xi = x[i];
        const float* wRow = w + (size_t)i * (size_t)nOut;

        for (j = 0; j < nOut; ++j)
            y[j] += xi * wRow[j];
    }
    if (applyTanh) {
        for (j = 0; j < nOut; ++j)
            y[j] = pl_simd_tanh_one(y[j]);
    }
}

static double pl_simd_dot_f64_scalar(const double* a, const double* b, int n)
{
    double s = 0.0;
    int i;

    for (i = 0; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

static void pl_simd_autocorr_scalar(const double* x, int n, int maxLag,
                                    double* outAcf)
{
    int i, k;

    for (k = 0; k <= maxLag; ++k) {
        double s = 0.0;

        for (i = k; i < n; ++i)
            s += x[i] * x[i - k];
        outAcf[k] = s;
    }
}

static float pl_simd_dot_f32_scalar(const float* a, const float* b, int n)
{
    float s = 0.0f;
    int i;

    for (i = 0; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

static void pl_simd_cart_scalar(const float* in, int count,
                                float* outMag, float* outPhase)
{
    int i;

    for (i = 0; i < count; i++)
        pl_simd_cart_one(in[2 * i], in[2 * i + 1], &outMag[i], &outPhase[i]);
}

static void pl_simd_polar_scalar(const float* mag, const float* phase,
                                 int count, float* out)
{
    int i;

    for (i = 0; i < count; i++)
        pl_simd_polar_one(mag[i], phase[i], &out[2 * i], &out[2 * i + 1]);
}

static void pl_simd_log_slope_scalar(const float* mag, int count,
                                     float logMin, float logMax, float* out)
{
    int i;

    for (i = 0; i < count; i++)
        out[i] = pl_simd_log_one(mag[i], i, logMin, logMax);
}

static float pl_simd_exp_unslope_scalar(const float* logEnv, int count,
                                        float logMin, float logMax,
                                        float envMin, float* out)
{
    float mx = 0.0f;
    int i;

    for (i = 0; i < count; i++) {
        float e = pl_simd_exp_one(logEnv[i], i, logMin, logMax, envMin);

        out[i] = e;
        if (e > mx)
            mx = e;
    }
    return mx;
}

/* ------------------------------------------------------------------------- */
/* SSE2-Pfad (4-wide)                                                         */
/* ------------------------------------------------------------------------- */

#if PL_SIMD_HAVE_SSE2

static __m128 pl_simd_sse2_select(__m128 mask, __m128 a, __m128 b)
{
    return _mm_or_ps(_mm_and_ps(mask, a), _mm_andnot_ps(mask, b));
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_atan_poly(__m128 x)
{
    const __m128 x2 = _mm_mul_ps(x, x);
    __m128 p = _mm_set1_ps(-0.09090909090909091f); /* -1/11 */

    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(0.1111111111111111f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-0.14285714285714285f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(0.2f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-0.33333333333333333f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(1.0f));
    return _mm_mul_ps(x, p);
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_atan2(__m128 x, __m128 y, __m128 bad)
{
    const __m128 sign = _mm_set1_ps(-0.0f);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 pi = _mm_set1_ps(3.14159265358979323846f);
    const __m128 pio2 = _mm_set1_ps(1.57079632679489661923f);
    const __m128 pio4 = _mm_set1_ps(0.78539816339744830962f);
    const __m128 thr = _mm_set1_ps(0.41421356237309504880f);
    const __m128 zero = _mm_setzero_ps();
    const __m128 ax = _mm_andnot_ps(sign, x);
    const __m128 ay = _mm_andnot_ps(sign, y);
    const __m128 a = _mm_min_ps(ax, ay);
    const __m128 b = _mm_max_ps(ax, ay);
    __m128 z, res;

    /* b == 0 kann nur bei 0/0 auftreten; dann r = 0 statt 0/0 = NaN.
       Sonst bleibt der Quotient unverfaelscht (kein additives Epsilon). */
    {
        const __m128 r = pl_simd_sse2_select(_mm_cmpeq_ps(b, zero), zero,
                                             _mm_div_ps(a, b));
        const __m128 t = _mm_div_ps(_mm_sub_ps(r, one), _mm_add_ps(r, one));

        z = pl_simd_sse2_select(_mm_cmpgt_ps(r, thr),
                                _mm_add_ps(pio4,
                                           pl_simd_sse2_atan_poly(t)),
                                pl_simd_sse2_atan_poly(r));
    }

    z = pl_simd_sse2_select(_mm_cmpgt_ps(ay, ax), _mm_sub_ps(pio2, z), z);
    res = pl_simd_sse2_select(_mm_cmplt_ps(x, zero), _mm_sub_ps(pi, z), z);
    res = pl_simd_sse2_select(_mm_cmplt_ps(y, zero), _mm_sub_ps(zero, res), res);
    return pl_simd_sse2_select(bad, zero, res);
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_sin_poly(__m128 x)
{
    const __m128 x2 = _mm_mul_ps(x, x);
    __m128 p = _mm_set1_ps(-2.5052108385441720e-8f); /* -1/39916800 */

    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(2.7557319223985893e-6f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-1.9841269841269841e-4f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(8.3333333333333333e-3f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-1.6666666666666667e-1f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(1.0f));
    return _mm_mul_ps(x, p);
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_cos_poly(__m128 x)
{
    const __m128 x2 = _mm_mul_ps(x, x);
    __m128 p = _mm_set1_ps(-2.7557319223985891e-7f); /* -1/3628800 */

    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(2.4801587301587302e-5f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-1.3888888888888889e-3f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(4.1666666666666667e-2f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-0.5f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(1.0f));
    return p;
}

/* Reduce 2 Zustaende in double: r = x - n*pi/2 mit n = round(x*2/pi). */
static PL_SIMD_SSE2_FN void pl_simd_sse2_reduce2(__m128d x, __m128d* rOut,
                                                 __m128i* nOut)
{
    const __m128d twoOverPi = _mm_set1_pd(0.63661977236758134308);
    const __m128d pio2 = _mm_set1_pd(1.57079632679489661923);
    const __m128d q = _mm_mul_pd(x, twoOverPi);
    const __m128i n = _mm_cvtpd_epi32(q);          /* MXCSR: round-to-nearest */
    const __m128d nd = _mm_cvtepi32_pd(n);

    *rOut = _mm_sub_pd(x, _mm_mul_pd(nd, pio2));
    *nOut = n;
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_log(__m128 v)
{
    const __m128i bits = _mm_castps_si128(v);
    __m128i e = _mm_sub_epi32(_mm_srli_epi32(bits, 23), _mm_set1_epi32(127));
    __m128i mb = _mm_or_si128(_mm_and_si128(bits, _mm_set1_epi32(0x007FFFFF)),
                              _mm_set1_epi32(0x3F800000));
    __m128 m = _mm_castsi128_ps(mb);
    const __m128 mask = _mm_cmpgt_ps(m, _mm_set1_ps(1.4142135623730951f));
    __m128 t, t2, p, l;

    m = pl_simd_sse2_select(mask, _mm_mul_ps(m, _mm_set1_ps(0.5f)), m);
    e = _mm_add_epi32(e, _mm_and_si128(_mm_castps_si128(mask), _mm_set1_epi32(1)));

    t = _mm_div_ps(_mm_sub_ps(m, _mm_set1_ps(1.0f)),
                   _mm_add_ps(m, _mm_set1_ps(1.0f)));
    t2 = _mm_mul_ps(t, t);
    p = _mm_set1_ps(0.09090909090909091f);
    p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.1111111111111111f));
    p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.14285714285714285f));
    p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.2f));
    p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(0.3333333333333333f));
    p = _mm_add_ps(_mm_mul_ps(p, t2), _mm_set1_ps(1.0f));
    p = _mm_mul_ps(_mm_mul_ps(t, p), _mm_set1_ps(2.0f));
    l = _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(e), _mm_set1_ps(PL_SIMD_LN2_F)), p);
    return l;
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_exp_poly(__m128 r)
{
    __m128 p = _mm_set1_ps(1.3888888888888889e-3f); /* 1/720 */

    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(8.3333333333333333e-3f));
    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(4.1666666666666667e-2f));
    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(1.6666666666666667e-1f));
    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(0.5f));
    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(1.0f));
    p = _mm_add_ps(_mm_mul_ps(p, r), _mm_set1_ps(1.0f));
    return p;
}

static PL_SIMD_SSE2_FN void pl_simd_cart_sse2(const float* in, int count,
                                              float* outMag, float* outPhase)
{
    const __m128 sign = _mm_set1_ps(-0.0f);
    const __m128 inf = _mm_set1_ps(INFINITY);
    const __m128 two = _mm_set1_ps(2.0f);
    const __m128 zero = _mm_setzero_ps();
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        const __m128 a = _mm_loadu_ps(in + 2 * i);
        const __m128 b = _mm_loadu_ps(in + 2 * i + 4);
        const __m128 re = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
        const __m128 im = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
        const __m128 are = _mm_andnot_ps(sign, re);
        const __m128 aim = _mm_andnot_ps(sign, im);
        const __m128 sq = _mm_add_ps(_mm_mul_ps(re, re), _mm_mul_ps(im, im));
        __m128 mag = _mm_mul_ps(two, _mm_sqrt_ps(sq));
        const __m128 bad = _mm_or_ps(
            _mm_or_ps(_mm_cmpunord_ps(re, re), _mm_cmpeq_ps(are, inf)),
            _mm_or_ps(_mm_cmpunord_ps(im, im), _mm_cmpeq_ps(aim, inf)));
        __m128 phase;

        mag = pl_simd_sse2_select(bad, zero, mag);
        phase = pl_simd_sse2_atan2(re, im, bad);
        _mm_storeu_ps(outMag + i, mag);
        _mm_storeu_ps(outPhase + i, phase);
    }
    for (; i < count; i++)
        pl_simd_cart_one(in[2 * i], in[2 * i + 1], &outMag[i], &outPhase[i]);
}

static PL_SIMD_SSE2_FN void pl_simd_polar_sse2(const float* mag,
                                               const float* phase, int count,
                                               float* out)
{
    const __m128 sign = _mm_set1_ps(-0.0f);
    const __m128 inf = _mm_set1_ps(INFINITY);
    const __m128 zero = _mm_setzero_ps();
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        __m128 ph = _mm_loadu_ps(phase + i);
        __m128 mg = _mm_loadu_ps(mag + i);
        const __m128 bad = _mm_or_ps(
            _mm_or_ps(_mm_cmpunord_ps(ph, ph),
                      _mm_cmpeq_ps(_mm_andnot_ps(sign, ph), inf)),
            _mm_or_ps(_mm_cmpunord_ps(mg, mg),
                      _mm_cmpeq_ps(_mm_andnot_ps(sign, mg), inf)));
        __m128d rl, rh;
        __m128i nl, nh, n4;
        __m128 r, s, c, sinb, cosb, so, co, re, im;
        __m128i q, onei, um, vm;

        ph = pl_simd_sse2_select(bad, zero, ph);
        mg = pl_simd_sse2_select(bad, zero, mg);

        pl_simd_sse2_reduce2(_mm_cvtps_pd(ph), &rl, &nl);
        pl_simd_sse2_reduce2(_mm_cvtps_pd(_mm_movehl_ps(ph, ph)), &rh, &nh);
        r = _mm_movelh_ps(_mm_cvtpd_ps(rl), _mm_cvtpd_ps(rh));
        n4 = _mm_unpacklo_epi64(nl, nh);

        s = pl_simd_sse2_sin_poly(r);
        c = pl_simd_sse2_cos_poly(r);

        q = _mm_and_si128(n4, _mm_set1_epi32(3));
        onei = _mm_set1_epi32(1);
        um = _mm_cmpeq_epi32(_mm_and_si128(q, onei), onei);
        vm = _mm_cmpeq_epi32(_mm_srli_epi32(q, 1), onei);

        sinb = pl_simd_sse2_select(_mm_castsi128_ps(um), c, s);
        cosb = pl_simd_sse2_select(_mm_castsi128_ps(um), s, c);
        so = _mm_xor_ps(sinb, _mm_and_ps(_mm_castsi128_ps(vm), sign));
        co = _mm_xor_ps(cosb,
                        _mm_and_ps(_mm_castsi128_ps(_mm_xor_si128(um, vm)), sign));

        re = _mm_mul_ps(mg, co);
        im = _mm_mul_ps(mg, so);
        _mm_storeu_ps(out + 2 * i, _mm_unpacklo_ps(re, im));
        _mm_storeu_ps(out + 2 * i + 4, _mm_unpackhi_ps(re, im));
    }
    for (; i < count; i++)
        pl_simd_polar_one(mag[i], phase[i], &out[2 * i], &out[2 * i + 1]);
}

static PL_SIMD_SSE2_FN void pl_simd_log_slope_sse2(const float* mag, int count,
                                                   float logMin, float logMax,
                                                   float* out)
{
    const __m128 minpos = _mm_set1_ps(PL_SIMD_MINPOS_F);
    const __m128 lmin = _mm_set1_ps(logMin);
    const __m128 lmax = _mm_set1_ps(logMax);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128i lane = _mm_setr_epi32(0, 1, 2, 3);
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        const __m128 kv = _mm_cvtepi32_ps(_mm_add_epi32(lane, _mm_set1_epi32(i)));
        const __m128 mult = _mm_max_ps(kv, one);
        __m128 v = _mm_mul_ps(_mm_loadu_ps(mag + i), mult);
        __m128 l;

        v = _mm_max_ps(v, minpos);        /* NaN -> minpos */
        l = pl_simd_sse2_log(v);
        l = _mm_max_ps(l, lmin);
        l = _mm_min_ps(l, lmax);
        _mm_storeu_ps(out + i, l);
    }
    for (; i < count; i++)
        out[i] = pl_simd_log_one(mag[i], i, logMin, logMax);
}

static PL_SIMD_SSE2_FN float pl_simd_exp_unslope_sse2(const float* logEnv,
                                                      int count, float logMin,
                                                      float logMax, float envMin,
                                                      float* out)
{
    const __m128 lmin = _mm_set1_ps(logMin);
    const __m128 lmax = _mm_set1_ps(logMax);
    const __m128 log2e = _mm_set1_ps(PL_SIMD_LOG2E_F);
    const __m128 ln2hi = _mm_set1_ps(PL_SIMD_LN2_HI_F);
    const __m128 ln2lo = _mm_set1_ps(PL_SIMD_LN2_LO_F);
    const __m128 emin = _mm_set1_ps(envMin);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128i lane = _mm_setr_epi32(0, 1, 2, 3);
    float mx = 0.0f;
    int i = 0, j;

    for (; i + 4 <= count; i += 4) {
        __m128 l = _mm_loadu_ps(logEnv + i);
        __m128 kf, r, e, div;
        __m128i ki, eb;

        l = _mm_max_ps(l, lmin);
        l = _mm_min_ps(l, lmax);
        kf = _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_mul_ps(l, log2e)));
        r = _mm_sub_ps(l, _mm_mul_ps(kf, ln2hi));
        r = _mm_sub_ps(r, _mm_mul_ps(kf, ln2lo));
        e = pl_simd_sse2_exp_poly(r);
        ki = _mm_cvttps_epi32(kf);
        eb = _mm_slli_epi32(_mm_add_epi32(ki, _mm_set1_epi32(127)), 23);
        e = _mm_mul_ps(e, _mm_castsi128_ps(eb));
        div = _mm_max_ps(_mm_cvtepi32_ps(_mm_add_epi32(lane,
                                                        _mm_set1_epi32(i))),
                         one);
        e = _mm_div_ps(e, div);
        e = _mm_max_ps(e, emin);
        _mm_storeu_ps(out + i, e);
    }
    for (j = i; j < count; j++)
        out[j] = pl_simd_exp_one(logEnv[j], j, logMin, logMax, envMin);
    for (j = 0; j < count; j++)
        if (out[j] > mx)
            mx = out[j];
    return mx;
}

/* WP-88c: exp ohne Clamp/Division, fuer den SSE2-tanh. */
static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_exp(__m128 l)
{
    const __m128 log2e = _mm_set1_ps(PL_SIMD_LOG2E_F);
    const __m128 ln2hi = _mm_set1_ps(PL_SIMD_LN2_HI_F);
    const __m128 ln2lo = _mm_set1_ps(PL_SIMD_LN2_LO_F);
    const __m128 kf = _mm_cvtepi32_ps(_mm_cvtps_epi32(_mm_mul_ps(l, log2e)));
    __m128 r = _mm_sub_ps(l, _mm_mul_ps(kf, ln2hi));
    __m128 e;
    __m128i eb;

    r = _mm_sub_ps(r, _mm_mul_ps(kf, ln2lo));
    e = pl_simd_sse2_exp_poly(r);
    eb = _mm_slli_epi32(_mm_add_epi32(_mm_cvttps_epi32(kf),
                                      _mm_set1_epi32(127)), 23);
    return _mm_mul_ps(e, _mm_castsi128_ps(eb));
}

static PL_SIMD_SSE2_FN __m128 pl_simd_sse2_tanh(__m128 x)
{
    const __m128 sign = _mm_set1_ps(-0.0f);
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 zero = _mm_setzero_ps();
    const __m128 ax = _mm_andnot_ps(sign, x);
    const __m128 a = _mm_min_ps(ax, _mm_set1_ps(9.0f));
    const __m128 x2 = _mm_mul_ps(x, x);
    __m128 p = _mm_set1_ps(-1382.0f / 155925.0f);
    __m128 small, e, large, r;

    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(62.0f / 2835.0f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-17.0f / 315.0f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(2.0f / 15.0f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), _mm_set1_ps(-1.0f / 3.0f));
    p = _mm_add_ps(_mm_mul_ps(p, x2), one);
    small = _mm_mul_ps(x, p);

    e = pl_simd_sse2_exp(_mm_mul_ps(_mm_set1_ps(-2.0f), a));
    large = _mm_div_ps(_mm_sub_ps(one, e), _mm_add_ps(one, e));
    large = _mm_xor_ps(large, _mm_and_ps(x, sign));

    r = pl_simd_sse2_select(_mm_cmplt_ps(a, _mm_set1_ps(0.5f)), small, large);
    return pl_simd_sse2_select(_mm_cmpunord_ps(x, x), zero, r);
}

static PL_SIMD_SSE2_FN double pl_simd_sse2_hsum_pd(__m128d v)
{
    v = _mm_add_pd(v, _mm_unpackhi_pd(v, v));
    return _mm_cvtsd_f64(v);
}

static PL_SIMD_SSE2_FN float pl_simd_sse2_hsum_ps(__m128 v)
{
    v = _mm_add_ps(v, _mm_movehl_ps(v, v));
    v = _mm_add_ss(v, _mm_shuffle_ps(v, v, 1));
    return _mm_cvtss_f32(v);
}

static PL_SIMD_SSE2_FN void pl_simd_dense_sse2(const float* x, int nIn,
                                               const float* w, const float* b,
                                               int nOut, float* y,
                                               int applyTanh)
{
    int i, j = 0;

    for (; j + 16 <= nOut; j += 16) {
        __m128 acc0 = _mm_loadu_ps(b + j);
        __m128 acc1 = _mm_loadu_ps(b + j + 4);
        __m128 acc2 = _mm_loadu_ps(b + j + 8);
        __m128 acc3 = _mm_loadu_ps(b + j + 12);

        for (i = 0; i < nIn; ++i) {
            const __m128 vx = _mm_set1_ps(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            acc0 = _mm_add_ps(acc0, _mm_mul_ps(vx, _mm_loadu_ps(wRow)));
            acc1 = _mm_add_ps(acc1, _mm_mul_ps(vx, _mm_loadu_ps(wRow + 4)));
            acc2 = _mm_add_ps(acc2, _mm_mul_ps(vx, _mm_loadu_ps(wRow + 8)));
            acc3 = _mm_add_ps(acc3, _mm_mul_ps(vx, _mm_loadu_ps(wRow + 12)));
        }
        if (applyTanh) {
            acc0 = pl_simd_sse2_tanh(acc0);
            acc1 = pl_simd_sse2_tanh(acc1);
            acc2 = pl_simd_sse2_tanh(acc2);
            acc3 = pl_simd_sse2_tanh(acc3);
        }
        _mm_storeu_ps(y + j, acc0);
        _mm_storeu_ps(y + j + 4, acc1);
        _mm_storeu_ps(y + j + 8, acc2);
        _mm_storeu_ps(y + j + 12, acc3);
    }
    for (; j + 4 <= nOut; j += 4) {
        __m128 acc = _mm_loadu_ps(b + j);

        for (i = 0; i < nIn; ++i) {
            const __m128 vx = _mm_set1_ps(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            acc = _mm_add_ps(acc, _mm_mul_ps(vx, _mm_loadu_ps(wRow)));
        }
        if (applyTanh)
            acc = pl_simd_sse2_tanh(acc);
        _mm_storeu_ps(y + j, acc);
    }
    for (; j < nOut; ++j) {
        float acc = b[j];

        for (i = 0; i < nIn; ++i)
            acc += x[i] * w[(size_t)i * (size_t)nOut + (size_t)j];
        y[j] = applyTanh ? pl_simd_tanh_one(acc) : acc;
    }
}

static PL_SIMD_SSE2_FN double pl_simd_dot_f64_sse2(const double* a,
                                                   const double* b, int n)
{
    __m128d acc0 = _mm_setzero_pd();
    __m128d acc1 = _mm_setzero_pd();
    double s;
    int i = 0;

    for (; i + 4 <= n; i += 4) {
        acc0 = _mm_add_pd(acc0, _mm_mul_pd(_mm_loadu_pd(a + i),
                                           _mm_loadu_pd(b + i)));
        acc1 = _mm_add_pd(acc1, _mm_mul_pd(_mm_loadu_pd(a + i + 2),
                                           _mm_loadu_pd(b + i + 2)));
    }
    for (; i + 2 <= n; i += 2)
        acc0 = _mm_add_pd(acc0, _mm_mul_pd(_mm_loadu_pd(a + i),
                                           _mm_loadu_pd(b + i)));

    s = pl_simd_sse2_hsum_pd(_mm_add_pd(acc0, acc1));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

static PL_SIMD_SSE2_FN void pl_simd_autocorr_sse2(const double* x, int n,
                                                  int maxLag, double* outAcf)
{
    int k = 0;

    for (; k + 1 <= maxLag && k + 1 < n; k += 2) {
        double s0 = x[k] * x[0];
        __m128d acc0 = _mm_setzero_pd();
        __m128d acc1 = _mm_setzero_pd();
        double t0, t1;
        int i = k + 1;

        for (; i + 2 <= n; i += 2) {
            const __m128d vx = _mm_loadu_pd(x + i);

            acc0 = _mm_add_pd(acc0, _mm_mul_pd(vx, _mm_loadu_pd(x + i - k)));
            acc1 = _mm_add_pd(acc1,
                              _mm_mul_pd(vx, _mm_loadu_pd(x + i - k - 1)));
        }
        t0 = pl_simd_sse2_hsum_pd(acc0);
        t1 = pl_simd_sse2_hsum_pd(acc1);
        for (; i < n; ++i) {
            t0 += x[i] * x[i - k];
            t1 += x[i] * x[i - k - 1];
        }
        outAcf[k] = s0 + t0;
        outAcf[k + 1] = t1;
    }
    for (; k <= maxLag; ++k)
        outAcf[k] = (k < n) ? pl_simd_dot_f64_sse2(x + k, x, n - k) : 0.0;
}

static PL_SIMD_SSE2_FN float pl_simd_dot_f32_sse2(const float* a,
                                                  const float* b, int n)
{
    __m128 acc0 = _mm_setzero_ps();
    __m128 acc1 = _mm_setzero_ps();
    float s;
    int i = 0;

    for (; i + 8 <= n; i += 8) {
        acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(a + i),
                                           _mm_loadu_ps(b + i)));
        acc1 = _mm_add_ps(acc1, _mm_mul_ps(_mm_loadu_ps(a + i + 4),
                                           _mm_loadu_ps(b + i + 4)));
    }
    for (; i + 4 <= n; i += 4)
        acc0 = _mm_add_ps(acc0, _mm_mul_ps(_mm_loadu_ps(a + i),
                                           _mm_loadu_ps(b + i)));

    s = pl_simd_sse2_hsum_ps(_mm_add_ps(acc0, acc1));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

#endif /* PL_SIMD_HAVE_SSE2 */

/* ------------------------------------------------------------------------- */
/* ARM64-NEON-Pfad (4-wide f32, 2-wide f64)                                   */
/* ------------------------------------------------------------------------- */

#if PL_SIMD_HAVE_NEON

static float32x4_t pl_simd_neon_select(uint32x4_t mask, float32x4_t a, float32x4_t b)
{
    return vbslq_f32(mask, a, b);
}

static uint32x4_t pl_simd_neon_unord(float32x4_t x)
{
    /* x == x ist nur fuer NaN falsch. */
    return vmvnq_u32(vceqq_f32(x, x));
}

static float32x4_t pl_simd_neon_atan_poly(float32x4_t x)
{
    const float32x4_t x2 = vmulq_f32(x, x);
    float32x4_t p = vdupq_n_f32(-0.09090909090909091f); /* -1/11 */

    p = vfmaq_f32(vdupq_n_f32(0.1111111111111111f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-0.14285714285714285f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(0.2f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-0.33333333333333333f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, x2);
    return vmulq_f32(x, p);
}

static float32x4_t pl_simd_neon_atan2(float32x4_t x, float32x4_t y, uint32x4_t bad)
{
    const float32x4_t one = vdupq_n_f32(1.0f);
    const float32x4_t pi = vdupq_n_f32(3.14159265358979323846f);
    const float32x4_t pio2 = vdupq_n_f32(1.57079632679489661923f);
    const float32x4_t pio4 = vdupq_n_f32(0.78539816339744830962f);
    const float32x4_t thr = vdupq_n_f32(0.41421356237309504880f);
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const float32x4_t ax = vabsq_f32(x);
    const float32x4_t ay = vabsq_f32(y);
    const float32x4_t a = vminq_f32(ax, ay);
    const float32x4_t b = vmaxq_f32(ax, ay);
    float32x4_t z, res;

    /* b == 0 kann nur bei 0/0 auftreten; dann r = 0 statt 0/0 = NaN. */
    {
        const float32x4_t r = pl_simd_neon_select(vceqq_f32(b, zero), zero, vdivq_f32(a, b));
        const float32x4_t t = vdivq_f32(vsubq_f32(r, one), vaddq_f32(r, one));

        z = pl_simd_neon_select(vcgtq_f32(r, thr), vaddq_f32(pio4, pl_simd_neon_atan_poly(t)),
                                pl_simd_neon_atan_poly(r));
    }

    z = pl_simd_neon_select(vcgtq_f32(ay, ax), vsubq_f32(pio2, z), z);
    res = pl_simd_neon_select(vcltq_f32(x, zero), vsubq_f32(pi, z), z);
    res = pl_simd_neon_select(vcltq_f32(y, zero), vsubq_f32(zero, res), res);
    return pl_simd_neon_select(bad, zero, res);
}

static float32x4_t pl_simd_neon_sin_poly(float32x4_t x)
{
    const float32x4_t x2 = vmulq_f32(x, x);
    float32x4_t p = vdupq_n_f32(-2.5052108385441720e-8f); /* -1/39916800 */

    p = vfmaq_f32(vdupq_n_f32(2.7557319223985893e-6f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-1.9841269841269841e-4f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(8.3333333333333333e-3f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-1.6666666666666667e-1f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, x2);
    return vmulq_f32(x, p);
}

static float32x4_t pl_simd_neon_cos_poly(float32x4_t x)
{
    const float32x4_t x2 = vmulq_f32(x, x);
    float32x4_t p = vdupq_n_f32(-2.7557319223985891e-7f); /* -1/3628800 */

    p = vfmaq_f32(vdupq_n_f32(2.4801587301587302e-5f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-1.3888888888888889e-3f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(4.1666666666666667e-2f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-0.5f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, x2);
    return p;
}

/* Reduce 2 Zustaende in double: r = x - n*pi/2 mit n = round(x*2/pi). */
static void pl_simd_neon_reduce2(float64x2_t x, float64x2_t* rOut, int32x2_t* nOut)
{
    const float64x2_t twoOverPi = vdupq_n_f64(0.63661977236758134308);
    const float64x2_t pio2 = vdupq_n_f64(1.57079632679489661923);
    const float64x2_t q = vmulq_f64(x, twoOverPi);
    const int64x2_t n = vcvtnq_s64_f64(q); /* round-to-nearest-even */
    const float64x2_t nd = vcvtq_f64_s64(n);

    *rOut = vfmsq_f64(x, nd, pio2);
    *nOut = vqmovn_s64(n);
}

static float32x4_t pl_simd_neon_log(float32x4_t v)
{
    const uint32x4_t bits = vreinterpretq_u32_f32(v);
    int32x4_t e = vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(bits, 23)), vdupq_n_s32(127));
    const uint32x4_t mb =
        vorrq_u32(vandq_u32(bits, vdupq_n_u32(0x007FFFFFu)), vdupq_n_u32(0x3F800000u));
    float32x4_t m = vreinterpretq_f32_u32(mb);
    const uint32x4_t mask = vcgtq_f32(m, vdupq_n_f32(1.4142135623730951f));
    float32x4_t t, t2, p;

    m = pl_simd_neon_select(mask, vmulq_f32(m, vdupq_n_f32(0.5f)), m);
    e = vaddq_s32(e, vreinterpretq_s32_u32(vandq_u32(mask, vdupq_n_u32(1u))));
    t = vdivq_f32(vsubq_f32(m, vdupq_n_f32(1.0f)), vaddq_f32(m, vdupq_n_f32(1.0f)));
    t2 = vmulq_f32(t, t);
    p = vdupq_n_f32(0.09090909090909091f);
    p = vfmaq_f32(vdupq_n_f32(0.1111111111111111f), p, t2);
    p = vfmaq_f32(vdupq_n_f32(0.14285714285714285f), p, t2);
    p = vfmaq_f32(vdupq_n_f32(0.2f), p, t2);
    p = vfmaq_f32(vdupq_n_f32(0.3333333333333333f), p, t2);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, t2);
    p = vmulq_f32(vmulq_f32(t, p), vdupq_n_f32(2.0f));
    return vfmaq_f32(p, vcvtq_f32_s32(e), vdupq_n_f32(PL_SIMD_LN2_F));
}

static float32x4_t pl_simd_neon_exp_poly(float32x4_t r)
{
    float32x4_t p = vdupq_n_f32(1.3888888888888889e-3f); /* 1/720 */

    p = vfmaq_f32(vdupq_n_f32(8.3333333333333333e-3f), p, r);
    p = vfmaq_f32(vdupq_n_f32(4.1666666666666667e-2f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.6666666666666667e-1f), p, r);
    p = vfmaq_f32(vdupq_n_f32(0.5f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
    p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
    return p;
}

/* WP-88c: exp ohne Clamp/Division, fuer den NEON-tanh. */
static float32x4_t pl_simd_neon_exp(float32x4_t l)
{
    const float32x4_t log2e = vdupq_n_f32(PL_SIMD_LOG2E_F);
    const float32x4_t ln2hi = vdupq_n_f32(PL_SIMD_LN2_HI_F);
    const float32x4_t ln2lo = vdupq_n_f32(PL_SIMD_LN2_LO_F);
    const float32x4_t kf = vrndnq_f32(vmulq_f32(l, log2e));
    float32x4_t r = vfmsq_f32(l, kf, ln2hi);
    float32x4_t e;

    r = vfmsq_f32(r, kf, ln2lo);
    e = pl_simd_neon_exp_poly(r);
    return vmulq_f32(
        e, vreinterpretq_f32_s32(vshlq_n_s32(vaddq_s32(vcvtq_s32_f32(kf), vdupq_n_s32(127)), 23)));
}

static float32x4_t pl_simd_neon_tanh(float32x4_t x)
{
    const float32x4_t one = vdupq_n_f32(1.0f);
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const uint32x4_t signbits = vdupq_n_u32(0x80000000u);
    const float32x4_t a = vminnmq_f32(vabsq_f32(x), vdupq_n_f32(9.0f));
    const float32x4_t x2 = vmulq_f32(x, x);
    float32x4_t p = vdupq_n_f32(-1382.0f / 155925.0f);
    float32x4_t small, e, large, r;

    p = vfmaq_f32(vdupq_n_f32(62.0f / 2835.0f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-17.0f / 315.0f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(2.0f / 15.0f), p, x2);
    p = vfmaq_f32(vdupq_n_f32(-1.0f / 3.0f), p, x2);
    p = vfmaq_f32(one, p, x2);
    small = vmulq_f32(x, p);

    e = pl_simd_neon_exp(vmulq_f32(vdupq_n_f32(-2.0f), a));
    large = vdivq_f32(vsubq_f32(one, e), vaddq_f32(one, e));
    large = vreinterpretq_f32_u32(
        veorq_u32(vreinterpretq_u32_f32(large), vandq_u32(vreinterpretq_u32_f32(x), signbits)));

    r = pl_simd_neon_select(vcltq_f32(a, vdupq_n_f32(0.5f)), small, large);
    return pl_simd_neon_select(pl_simd_neon_unord(x), zero, r);
}

static float pl_simd_neon_hsum_ps(float32x4_t v)
{
    return vaddvq_f32(v);
}

static double pl_simd_neon_hsum_pd(float64x2_t v)
{
    return vaddvq_f64(v);
}

static void pl_simd_cart_neon(const float* in, int count, float* outMag, float* outPhase)
{
    const float32x4_t inf = vdupq_n_f32(INFINITY);
    const float32x4_t two = vdupq_n_f32(2.0f);
    const float32x4_t zero = vdupq_n_f32(0.0f);
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        const float32x4x2_t pair = vld2q_f32(in + 2 * i);
        const float32x4_t re = pair.val[0];
        const float32x4_t im = pair.val[1];
        const uint32x4_t bad =
            vorrq_u32(vorrq_u32(pl_simd_neon_unord(re), vceqq_f32(vabsq_f32(re), inf)),
                      vorrq_u32(pl_simd_neon_unord(im), vceqq_f32(vabsq_f32(im), inf)));
        const float32x4_t sq = vaddq_f32(vmulq_f32(re, re), vmulq_f32(im, im));
        float32x4_t mag = vmulq_f32(two, vsqrtq_f32(sq));
        const float32x4_t phase = pl_simd_neon_atan2(re, im, bad);

        mag = pl_simd_neon_select(bad, zero, mag);
        vst1q_f32(outMag + i, mag);
        vst1q_f32(outPhase + i, phase);
    }
    for (; i < count; i++)
        pl_simd_cart_one(in[2 * i], in[2 * i + 1], &outMag[i], &outPhase[i]);
}

static void pl_simd_polar_neon(const float* mag, const float* phase, int count, float* out)
{
    const float32x4_t inf = vdupq_n_f32(INFINITY);
    const float32x4_t zero = vdupq_n_f32(0.0f);
    const uint32x4_t signbits = vdupq_n_u32(0x80000000u);
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        float32x4_t ph = vld1q_f32(phase + i);
        float32x4_t mg = vld1q_f32(mag + i);
        const uint32x4_t bad =
            vorrq_u32(vorrq_u32(pl_simd_neon_unord(ph), vceqq_f32(vabsq_f32(ph), inf)),
                      vorrq_u32(pl_simd_neon_unord(mg), vceqq_f32(vabsq_f32(mg), inf)));
        float64x2_t rl, rh;
        int32x2_t nl, nh;
        float32x4_t r, s, c, sinb, cosb, so, co, re, im;
        int32x4_t n4, q;
        uint32x4_t um, vm;
        float32x4x2_t pair;

        ph = pl_simd_neon_select(bad, zero, ph);
        mg = pl_simd_neon_select(bad, zero, mg);

        pl_simd_neon_reduce2(vcvt_f64_f32(vget_low_f32(ph)), &rl, &nl);
        pl_simd_neon_reduce2(vcvt_f64_f32(vget_high_f32(ph)), &rh, &nh);
        r = vcombine_f32(vcvt_f32_f64(rl), vcvt_f32_f64(rh));
        n4 = vcombine_s32(nl, nh);

        s = pl_simd_neon_sin_poly(r);
        c = pl_simd_neon_cos_poly(r);

        q = vandq_s32(n4, vdupq_n_s32(3));
        um = vceqq_s32(vandq_s32(q, vdupq_n_s32(1)), vdupq_n_s32(1));
        vm = vceqq_s32(vshrq_n_s32(q, 1), vdupq_n_s32(1));

        sinb = pl_simd_neon_select(um, c, s);
        cosb = pl_simd_neon_select(um, s, c);
        so = vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(sinb), vandq_u32(vm, signbits)));
        co = vreinterpretq_f32_u32(
            veorq_u32(vreinterpretq_u32_f32(cosb), vandq_u32(veorq_u32(um, vm), signbits)));

        re = vmulq_f32(mg, co);
        im = vmulq_f32(mg, so);
        pair.val[0] = re;
        pair.val[1] = im;
        vst2q_f32(out + 2 * i, pair);
    }
    for (; i < count; i++)
        pl_simd_polar_one(mag[i], phase[i], &out[2 * i], &out[2 * i + 1]);
}

static void pl_simd_log_slope_neon(const float* mag, int count, float logMin, float logMax,
                                   float* out)
{
    static const int32_t lanes[4] = {0, 1, 2, 3};
    const float32x4_t minpos = vdupq_n_f32(PL_SIMD_MINPOS_F);
    const float32x4_t lmin = vdupq_n_f32(logMin);
    const float32x4_t lmax = vdupq_n_f32(logMax);
    const float32x4_t one = vdupq_n_f32(1.0f);
    const int32x4_t lane = vld1q_s32(lanes);
    int i = 0;

    for (; i + 4 <= count; i += 4) {
        const float32x4_t kv = vcvtq_f32_s32(vaddq_s32(lane, vdupq_n_s32(i)));
        const float32x4_t mult = vmaxq_f32(kv, one);
        float32x4_t v = vmulq_f32(vld1q_f32(mag + i), mult);
        float32x4_t l;

        v = vmaxnmq_f32(v, minpos); /* NaN -> minpos */
        l = pl_simd_neon_log(v);
        l = vmaxnmq_f32(l, lmin);
        l = vminnmq_f32(l, lmax);
        vst1q_f32(out + i, l);
    }
    for (; i < count; i++)
        out[i] = pl_simd_log_one(mag[i], i, logMin, logMax);
}

static float pl_simd_exp_unslope_neon(const float* logEnv, int count, float logMin, float logMax,
                                      float envMin, float* out)
{
    static const int32_t lanes[4] = {0, 1, 2, 3};
    const float32x4_t lmin = vdupq_n_f32(logMin);
    const float32x4_t lmax = vdupq_n_f32(logMax);
    const float32x4_t log2e = vdupq_n_f32(PL_SIMD_LOG2E_F);
    const float32x4_t ln2hi = vdupq_n_f32(PL_SIMD_LN2_HI_F);
    const float32x4_t ln2lo = vdupq_n_f32(PL_SIMD_LN2_LO_F);
    const float32x4_t emin = vdupq_n_f32(envMin);
    const float32x4_t one = vdupq_n_f32(1.0f);
    const int32x4_t lane = vld1q_s32(lanes);
    float mx = 0.0f;
    int i = 0, j;

    for (; i + 4 <= count; i += 4) {
        float32x4_t l = vld1q_f32(logEnv + i);
        float32x4_t kf, r, e, div;
        int32x4_t ki;

        l = vmaxnmq_f32(l, lmin);
        l = vminnmq_f32(l, lmax);
        kf = vrndnq_f32(vmulq_f32(l, log2e));
        r = vfmsq_f32(l, kf, ln2hi);
        r = vfmsq_f32(r, kf, ln2lo);
        e = pl_simd_neon_exp_poly(r);
        ki = vcvtq_s32_f32(kf);
        e = vmulq_f32(e, vreinterpretq_f32_s32(vshlq_n_s32(vaddq_s32(ki, vdupq_n_s32(127)), 23)));
        div = vmaxq_f32(vcvtq_f32_s32(vaddq_s32(lane, vdupq_n_s32(i))), one);
        e = vdivq_f32(e, div);
        e = vmaxnmq_f32(e, emin);
        vst1q_f32(out + i, e);
    }
    for (j = i; j < count; j++)
        out[j] = pl_simd_exp_one(logEnv[j], j, logMin, logMax, envMin);
    for (j = 0; j < count; j++)
        if (out[j] > mx) mx = out[j];
    return mx;
}

static void pl_simd_dense_neon(const float* x, int nIn, const float* w, const float* b, int nOut,
                               float* y, int applyTanh)
{
    int i, j = 0;

    for (; j + 16 <= nOut; j += 16) {
        float32x4_t acc0 = vld1q_f32(b + j);
        float32x4_t acc1 = vld1q_f32(b + j + 4);
        float32x4_t acc2 = vld1q_f32(b + j + 8);
        float32x4_t acc3 = vld1q_f32(b + j + 12);

        for (i = 0; i < nIn; ++i) {
            const float32x4_t vx = vdupq_n_f32(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            acc0 = vfmaq_f32(acc0, vx, vld1q_f32(wRow));
            acc1 = vfmaq_f32(acc1, vx, vld1q_f32(wRow + 4));
            acc2 = vfmaq_f32(acc2, vx, vld1q_f32(wRow + 8));
            acc3 = vfmaq_f32(acc3, vx, vld1q_f32(wRow + 12));
        }
        if (applyTanh) {
            acc0 = pl_simd_neon_tanh(acc0);
            acc1 = pl_simd_neon_tanh(acc1);
            acc2 = pl_simd_neon_tanh(acc2);
            acc3 = pl_simd_neon_tanh(acc3);
        }
        vst1q_f32(y + j, acc0);
        vst1q_f32(y + j + 4, acc1);
        vst1q_f32(y + j + 8, acc2);
        vst1q_f32(y + j + 12, acc3);
    }
    for (; j + 4 <= nOut; j += 4) {
        float32x4_t acc = vld1q_f32(b + j);

        for (i = 0; i < nIn; ++i) {
            const float32x4_t vx = vdupq_n_f32(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            acc = vfmaq_f32(acc, vx, vld1q_f32(wRow));
        }
        if (applyTanh) acc = pl_simd_neon_tanh(acc);
        vst1q_f32(y + j, acc);
    }
    for (; j < nOut; ++j) {
        float acc = b[j];

        for (i = 0; i < nIn; ++i)
            acc += x[i] * w[(size_t)i * (size_t)nOut + (size_t)j];
        y[j] = applyTanh ? pl_simd_tanh_one(acc) : acc;
    }
}

static double pl_simd_dot_f64_neon(const double* a, const double* b, int n)
{
    float64x2_t acc0 = vdupq_n_f64(0.0);
    float64x2_t acc1 = vdupq_n_f64(0.0);
    double s;
    int i = 0;

    for (; i + 4 <= n; i += 4) {
        acc0 = vfmaq_f64(acc0, vld1q_f64(a + i), vld1q_f64(b + i));
        acc1 = vfmaq_f64(acc1, vld1q_f64(a + i + 2), vld1q_f64(b + i + 2));
    }
    for (; i + 2 <= n; i += 2)
        acc0 = vfmaq_f64(acc0, vld1q_f64(a + i), vld1q_f64(b + i));

    s = pl_simd_neon_hsum_pd(vaddq_f64(acc0, acc1));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

static void pl_simd_autocorr_neon(const double* x, int n, int maxLag, double* outAcf)
{
    int k = 0;

    for (; k + 1 <= maxLag && k + 1 < n; k += 2) {
        const double s0 = x[k] * x[0];
        float64x2_t acc0 = vdupq_n_f64(0.0);
        float64x2_t acc1 = vdupq_n_f64(0.0);
        double t0, t1;
        int i = k + 1;

        for (; i + 2 <= n; i += 2) {
            const float64x2_t vx = vld1q_f64(x + i);

            acc0 = vfmaq_f64(acc0, vx, vld1q_f64(x + i - k));
            acc1 = vfmaq_f64(acc1, vx, vld1q_f64(x + i - k - 1));
        }
        t0 = pl_simd_neon_hsum_pd(acc0);
        t1 = pl_simd_neon_hsum_pd(acc1);
        for (; i < n; ++i) {
            t0 += x[i] * x[i - k];
            t1 += x[i] * x[i - k - 1];
        }
        outAcf[k] = s0 + t0;
        outAcf[k + 1] = t1;
    }
    for (; k <= maxLag; ++k)
        outAcf[k] = (k < n) ? pl_simd_dot_f64_neon(x + k, x, n - k) : 0.0;
}

static float pl_simd_dot_f32_neon(const float* a, const float* b, int n)
{
    float32x4_t acc0 = vdupq_n_f32(0.0f);
    float32x4_t acc1 = vdupq_n_f32(0.0f);
    float s;
    int i = 0;

    for (; i + 8 <= n; i += 8) {
        acc0 = vfmaq_f32(acc0, vld1q_f32(a + i), vld1q_f32(b + i));
        acc1 = vfmaq_f32(acc1, vld1q_f32(a + i + 4), vld1q_f32(b + i + 4));
    }
    for (; i + 4 <= n; i += 4)
        acc0 = vfmaq_f32(acc0, vld1q_f32(a + i), vld1q_f32(b + i));

    s = pl_simd_neon_hsum_ps(vaddq_f32(acc0, acc1));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

#endif /* PL_SIMD_HAVE_NEON */

/* ------------------------------------------------------------------------- */
/* AVX2+FMA-Pfad (8-wide)                                                     */
/* ------------------------------------------------------------------------- */

#if PL_SIMD_HAVE_CPU_DISPATCH

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_atan_poly(__m256 x)
{
    const __m256 x2 = _mm256_mul_ps(x, x);
    __m256 p = _mm256_set1_ps(-0.09090909090909091f);

    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(0.1111111111111111f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-0.14285714285714285f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(0.2f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-0.33333333333333333f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(1.0f));
    return _mm256_mul_ps(x, p);
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_atan2(__m256 x, __m256 y, __m256 bad)
{
    const __m256 sign = _mm256_set1_ps(-0.0f);
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 pi = _mm256_set1_ps(3.14159265358979323846f);
    const __m256 pio2 = _mm256_set1_ps(1.57079632679489661923f);
    const __m256 pio4 = _mm256_set1_ps(0.78539816339744830962f);
    const __m256 thr = _mm256_set1_ps(0.41421356237309504880f);
    const __m256 zero = _mm256_setzero_ps();
    const __m256 ax = _mm256_andnot_ps(sign, x);
    const __m256 ay = _mm256_andnot_ps(sign, y);
    const __m256 a = _mm256_min_ps(ax, ay);
    const __m256 b = _mm256_max_ps(ax, ay);
    __m256 z, res;

    /* b == 0 kann nur bei 0/0 auftreten; dann r = 0 statt 0/0 = NaN. */
    {
        const __m256 r = _mm256_blendv_ps(_mm256_div_ps(a, b),
                                          _mm256_setzero_ps(),
                                          _mm256_cmp_ps(b, _mm256_setzero_ps(),
                                                        _CMP_EQ_OQ));
        const __m256 t = _mm256_div_ps(_mm256_sub_ps(r, one),
                                       _mm256_add_ps(r, one));

        z = _mm256_blendv_ps(pl_simd_avx2_atan_poly(r),
                             _mm256_add_ps(pio4, pl_simd_avx2_atan_poly(t)),
                             _mm256_cmp_ps(r, thr, _CMP_GT_OQ));
    }

    z = _mm256_blendv_ps(z, _mm256_sub_ps(pio2, z),
                         _mm256_cmp_ps(ay, ax, _CMP_GT_OQ));
    res = _mm256_blendv_ps(z, _mm256_sub_ps(pi, z),
                           _mm256_cmp_ps(x, zero, _CMP_LT_OQ));
    res = _mm256_blendv_ps(res, _mm256_sub_ps(zero, res),
                           _mm256_cmp_ps(y, zero, _CMP_LT_OQ));
    return _mm256_blendv_ps(res, zero, bad);
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_sin_poly(__m256 x)
{
    const __m256 x2 = _mm256_mul_ps(x, x);
    __m256 p = _mm256_set1_ps(-2.5052108385441720e-8f);

    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(2.7557319223985893e-6f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-1.9841269841269841e-4f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(8.3333333333333333e-3f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-1.6666666666666667e-1f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(1.0f));
    return _mm256_mul_ps(x, p);
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_cos_poly(__m256 x)
{
    const __m256 x2 = _mm256_mul_ps(x, x);
    __m256 p = _mm256_set1_ps(-2.7557319223985891e-7f);

    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(2.4801587301587302e-5f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-1.3888888888888889e-3f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(4.1666666666666667e-2f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-0.5f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(1.0f));
    return p;
}

static PL_SIMD_AVX2_FN void pl_simd_avx2_reduce4(__m256d x, __m256d* rOut,
                                                __m128i* nOut)
{
    const __m256d twoOverPi = _mm256_set1_pd(0.63661977236758134308);
    const __m256d pio2 = _mm256_set1_pd(1.57079632679489661923);
    const __m256d q = _mm256_mul_pd(x, twoOverPi);
    const __m128i n = _mm256_cvtpd_epi32(q);      /* MXCSR: round-to-nearest */
    const __m256d nd = _mm256_cvtepi32_pd(n);

    *rOut = _mm256_fnmadd_pd(nd, pio2, x);
    *nOut = n;
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_log(__m256 v)
{
    const __m256i bits = _mm256_castps_si256(v);
    __m256i e = _mm256_sub_epi32(_mm256_srli_epi32(bits, 23),
                                 _mm256_set1_epi32(127));
    __m256i mb = _mm256_or_si256(
        _mm256_and_si256(bits, _mm256_set1_epi32(0x007FFFFF)),
        _mm256_set1_epi32(0x3F800000));
    __m256 m = _mm256_castsi256_ps(mb);
    const __m256 mask = _mm256_cmp_ps(m, _mm256_set1_ps(1.4142135623730951f),
                                      _CMP_GT_OQ);
    __m256 t, t2, p;

    m = _mm256_blendv_ps(m, _mm256_mul_ps(m, _mm256_set1_ps(0.5f)), mask);
    e = _mm256_add_epi32(e, _mm256_and_si256(_mm256_castps_si256(mask),
                                             _mm256_set1_epi32(1)));

    t = _mm256_div_ps(_mm256_sub_ps(m, _mm256_set1_ps(1.0f)),
                      _mm256_add_ps(m, _mm256_set1_ps(1.0f)));
    t2 = _mm256_mul_ps(t, t);
    p = _mm256_set1_ps(0.09090909090909091f);
    p = _mm256_fmadd_ps(p, t2, _mm256_set1_ps(0.1111111111111111f));
    p = _mm256_fmadd_ps(p, t2, _mm256_set1_ps(0.14285714285714285f));
    p = _mm256_fmadd_ps(p, t2, _mm256_set1_ps(0.2f));
    p = _mm256_fmadd_ps(p, t2, _mm256_set1_ps(0.3333333333333333f));
    p = _mm256_fmadd_ps(p, t2, _mm256_set1_ps(1.0f));
    p = _mm256_mul_ps(_mm256_mul_ps(t, p), _mm256_set1_ps(2.0f));
    return _mm256_fmadd_ps(_mm256_cvtepi32_ps(e),
                           _mm256_set1_ps(PL_SIMD_LN2_F), p);
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_exp_poly(__m256 r)
{
    __m256 p = _mm256_set1_ps(1.3888888888888889e-3f);

    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(8.3333333333333333e-3f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(4.1666666666666667e-2f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.6666666666666667e-1f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(0.5f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.0f));
    p = _mm256_fmadd_ps(p, r, _mm256_set1_ps(1.0f));
    return p;
}

static PL_SIMD_AVX2_FN void pl_simd_cart_avx2(const float* in, int count,
                                              float* outMag, float* outPhase)
{
    const __m256 sign = _mm256_set1_ps(-0.0f);
    const __m256 inf = _mm256_set1_ps(INFINITY);
    const __m256 two = _mm256_set1_ps(2.0f);
    const __m256 zero = _mm256_setzero_ps();
    const __m256i perm = _mm256_setr_epi32(0, 1, 4, 5, 2, 3, 6, 7);
    int i = 0;

    for (; i + 8 <= count; i += 8) {
        const __m256 v01 = _mm256_loadu_ps(in + 2 * i);
        const __m256 v23 = _mm256_loadu_ps(in + 2 * i + 8);
        const __m256 re = _mm256_shuffle_ps(v01, v23, _MM_SHUFFLE(2, 0, 2, 0));
        const __m256 im = _mm256_shuffle_ps(v01, v23, _MM_SHUFFLE(3, 1, 3, 1));
        const __m256 are = _mm256_andnot_ps(sign, re);
        const __m256 aim = _mm256_andnot_ps(sign, im);
        const __m256 sq = _mm256_add_ps(_mm256_mul_ps(re, re),
                                        _mm256_mul_ps(im, im));
        __m256 mag = _mm256_mul_ps(two, _mm256_sqrt_ps(sq));
        const __m256 bad = _mm256_or_ps(
            _mm256_or_ps(_mm256_cmp_ps(re, re, _CMP_UNORD_Q),
                         _mm256_cmp_ps(are, inf, _CMP_EQ_OQ)),
            _mm256_or_ps(_mm256_cmp_ps(im, im, _CMP_UNORD_Q),
                         _mm256_cmp_ps(aim, inf, _CMP_EQ_OQ)));
        __m256 phase;

        mag = _mm256_blendv_ps(mag, zero, bad);
        phase = pl_simd_avx2_atan2(re, im, bad);
        mag = _mm256_permutevar8x32_ps(mag, perm);
        phase = _mm256_permutevar8x32_ps(phase, perm);
        _mm256_storeu_ps(outMag + i, mag);
        _mm256_storeu_ps(outPhase + i, phase);
    }
    for (; i < count; i++)
        pl_simd_cart_one(in[2 * i], in[2 * i + 1], &outMag[i], &outPhase[i]);
}

static PL_SIMD_AVX2_FN void pl_simd_polar_avx2(const float* mag,
                                               const float* phase, int count,
                                               float* out)
{
    const __m256 sign = _mm256_set1_ps(-0.0f);
    const __m256 inf = _mm256_set1_ps(INFINITY);
    const __m256 zero = _mm256_setzero_ps();
    const __m256i onei = _mm256_set1_epi32(1);
    int i = 0;

    for (; i + 8 <= count; i += 8) {
        __m256 ph = _mm256_loadu_ps(phase + i);
        __m256 mg = _mm256_loadu_ps(mag + i);
        const __m256 bad = _mm256_or_ps(
            _mm256_or_ps(_mm256_cmp_ps(ph, ph, _CMP_UNORD_Q),
                         _mm256_cmp_ps(_mm256_andnot_ps(sign, ph), inf,
                                       _CMP_EQ_OQ)),
            _mm256_or_ps(_mm256_cmp_ps(mg, mg, _CMP_UNORD_Q),
                         _mm256_cmp_ps(_mm256_andnot_ps(sign, mg), inf,
                                       _CMP_EQ_OQ)));
        __m256d rl, rh;
        __m128i nl, nh;
        __m256i n8, q, um, vm;
        __m256 r, s, c, sinb, cosb, so, co, re, im, lo, hi;

        ph = _mm256_blendv_ps(ph, zero, bad);
        mg = _mm256_blendv_ps(mg, zero, bad);

        pl_simd_avx2_reduce4(_mm256_cvtps_pd(_mm256_castps256_ps128(ph)),
                             &rl, &nl);
        pl_simd_avx2_reduce4(_mm256_cvtps_pd(_mm256_extractf128_ps(ph, 1)),
                             &rh, &nh);
        r = _mm256_insertf128_ps(
            _mm256_castps128_ps256(_mm256_cvtpd_ps(rl)),
            _mm256_cvtpd_ps(rh), 1);
        n8 = _mm256_inserti128_si256(_mm256_castsi128_si256(nl), nh, 1);

        s = pl_simd_avx2_sin_poly(r);
        c = pl_simd_avx2_cos_poly(r);

        q = _mm256_and_si256(n8, _mm256_set1_epi32(3));
        um = _mm256_cmpeq_epi32(_mm256_and_si256(q, onei), onei);
        vm = _mm256_cmpeq_epi32(_mm256_srli_epi32(q, 1), onei);

        sinb = _mm256_blendv_ps(s, c, _mm256_castsi256_ps(um));
        cosb = _mm256_blendv_ps(c, s, _mm256_castsi256_ps(um));
        so = _mm256_xor_ps(sinb,
                           _mm256_and_ps(_mm256_castsi256_ps(vm), sign));
        co = _mm256_xor_ps(cosb,
                           _mm256_and_ps(_mm256_castsi256_ps(
                                             _mm256_xor_si256(um, vm)), sign));

        re = _mm256_mul_ps(mg, co);
        im = _mm256_mul_ps(mg, so);
        lo = _mm256_unpacklo_ps(re, im);
        hi = _mm256_unpackhi_ps(re, im);
        _mm256_storeu_ps(out + 2 * i,
                         _mm256_permute2f128_ps(lo, hi, 0x20));
        _mm256_storeu_ps(out + 2 * i + 8,
                         _mm256_permute2f128_ps(lo, hi, 0x31));
    }
    for (; i < count; i++)
        pl_simd_polar_one(mag[i], phase[i], &out[2 * i], &out[2 * i + 1]);
}

static PL_SIMD_AVX2_FN void pl_simd_log_slope_avx2(const float* mag, int count,
                                                   float logMin, float logMax,
                                                   float* out)
{
    const __m256 minpos = _mm256_set1_ps(PL_SIMD_MINPOS_F);
    const __m256 lmin = _mm256_set1_ps(logMin);
    const __m256 lmax = _mm256_set1_ps(logMax);
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256i lane = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    int i = 0;

    for (; i + 8 <= count; i += 8) {
        const __m256 kv = _mm256_cvtepi32_ps(
            _mm256_add_epi32(lane, _mm256_set1_epi32(i)));
        const __m256 mult = _mm256_max_ps(kv, one);
        __m256 v = _mm256_mul_ps(_mm256_loadu_ps(mag + i), mult);
        __m256 l;

        v = _mm256_max_ps(v, minpos);
        l = pl_simd_avx2_log(v);
        l = _mm256_max_ps(l, lmin);
        l = _mm256_min_ps(l, lmax);
        _mm256_storeu_ps(out + i, l);
    }
    for (; i < count; i++)
        out[i] = pl_simd_log_one(mag[i], i, logMin, logMax);
}

static PL_SIMD_AVX2_FN float pl_simd_exp_unslope_avx2(const float* logEnv,
                                                      int count, float logMin,
                                                      float logMax,
                                                      float envMin, float* out)
{
    const __m256 lmin = _mm256_set1_ps(logMin);
    const __m256 lmax = _mm256_set1_ps(logMax);
    const __m256 log2e = _mm256_set1_ps(PL_SIMD_LOG2E_F);
    const __m256 ln2hi = _mm256_set1_ps(PL_SIMD_LN2_HI_F);
    const __m256 ln2lo = _mm256_set1_ps(PL_SIMD_LN2_LO_F);
    const __m256 emin = _mm256_set1_ps(envMin);
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256i lane = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const int rmode = _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC;
    float mx = 0.0f;
    int i = 0, j;

    for (; i + 8 <= count; i += 8) {
        __m256 l = _mm256_loadu_ps(logEnv + i);
        __m256 kf, r, e, div;
        __m256i ki, eb;

        l = _mm256_max_ps(l, lmin);
        l = _mm256_min_ps(l, lmax);
        kf = _mm256_round_ps(_mm256_mul_ps(l, log2e), rmode);
        r = _mm256_fnmadd_ps(kf, ln2hi, l);
        r = _mm256_fnmadd_ps(kf, ln2lo, r);
        e = pl_simd_avx2_exp_poly(r);
        ki = _mm256_cvttps_epi32(kf);
        eb = _mm256_slli_epi32(_mm256_add_epi32(ki, _mm256_set1_epi32(127)), 23);
        e = _mm256_mul_ps(e, _mm256_castsi256_ps(eb));
        div = _mm256_max_ps(
            _mm256_cvtepi32_ps(_mm256_add_epi32(lane, _mm256_set1_epi32(i))),
            one);
        e = _mm256_div_ps(e, div);
        e = _mm256_max_ps(e, emin);
        _mm256_storeu_ps(out + i, e);
    }
    for (j = i; j < count; j++)
        out[j] = pl_simd_exp_one(logEnv[j], j, logMin, logMax, envMin);
    for (j = 0; j < count; j++)
        if (out[j] > mx)
            mx = out[j];
    return mx;
}

/* WP-88c: exp ohne Clamp/Division, fuer den AVX2-tanh. */
static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_exp(__m256 l)
{
    const __m256 log2e = _mm256_set1_ps(PL_SIMD_LOG2E_F);
    const __m256 ln2hi = _mm256_set1_ps(PL_SIMD_LN2_HI_F);
    const __m256 ln2lo = _mm256_set1_ps(PL_SIMD_LN2_LO_F);
    const int rmode = _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC;
    const __m256 kf = _mm256_round_ps(_mm256_mul_ps(l, log2e), rmode);
    __m256 r = _mm256_fnmadd_ps(kf, ln2hi, l);
    __m256 e;
    __m256i eb;

    r = _mm256_fnmadd_ps(kf, ln2lo, r);
    e = pl_simd_avx2_exp_poly(r);
    eb = _mm256_slli_epi32(_mm256_add_epi32(_mm256_cvttps_epi32(kf),
                                            _mm256_set1_epi32(127)), 23);
    return _mm256_mul_ps(e, _mm256_castsi256_ps(eb));
}

static PL_SIMD_AVX2_FN __m256 pl_simd_avx2_tanh(__m256 x)
{
    const __m256 sign = _mm256_set1_ps(-0.0f);
    const __m256 one = _mm256_set1_ps(1.0f);
    const __m256 zero = _mm256_setzero_ps();
    const __m256 ax = _mm256_andnot_ps(sign, x);
    const __m256 a = _mm256_min_ps(ax, _mm256_set1_ps(9.0f));
    const __m256 x2 = _mm256_mul_ps(x, x);
    __m256 p = _mm256_set1_ps(-1382.0f / 155925.0f);
    __m256 small, e, large, r;

    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(62.0f / 2835.0f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-17.0f / 315.0f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(2.0f / 15.0f));
    p = _mm256_fmadd_ps(p, x2, _mm256_set1_ps(-1.0f / 3.0f));
    p = _mm256_fmadd_ps(p, x2, one);
    small = _mm256_mul_ps(x, p);

    e = pl_simd_avx2_exp(_mm256_mul_ps(_mm256_set1_ps(-2.0f), a));
    large = _mm256_div_ps(_mm256_sub_ps(one, e), _mm256_add_ps(one, e));
    large = _mm256_xor_ps(large, _mm256_and_ps(x, sign));

    r = _mm256_blendv_ps(large, small,
                         _mm256_cmp_ps(a, _mm256_set1_ps(0.5f),
                                       _CMP_LT_OQ));
    return _mm256_blendv_ps(r, zero,
                            _mm256_cmp_ps(x, x, _CMP_UNORD_Q));
}

static PL_SIMD_AVX2_FN double pl_simd_avx2_hsum_pd(__m256d v)
{
    __m128d s = _mm_add_pd(_mm256_castpd256_pd128(v),
                           _mm256_extractf128_pd(v, 1));

    s = _mm_add_pd(s, _mm_unpackhi_pd(s, s));
    return _mm_cvtsd_f64(s);
}

static PL_SIMD_AVX2_FN float pl_simd_avx2_hsum_ps(__m256 v)
{
    __m128 s = _mm_add_ps(_mm256_castps256_ps128(v),
                          _mm256_extractf128_ps(v, 1));

    s = _mm_add_ps(s, _mm_movehl_ps(s, s));
    s = _mm_add_ss(s, _mm_shuffle_ps(s, s, 1));
    return _mm_cvtss_f32(s);
}

static PL_SIMD_AVX2_FN void pl_simd_dense_avx2(const float* x, int nIn,
                                               const float* w, const float* b,
                                               int nOut, float* y,
                                               int applyTanh)
{
    int i, j = 0, t;

    for (; j + 64 <= nOut; j += 64) {
        __m256 acc[8];

        for (t = 0; t < 8; ++t)
            acc[t] = _mm256_loadu_ps(b + j + 8 * t);
        for (i = 0; i < nIn; ++i) {
            const __m256 vx = _mm256_set1_ps(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            for (t = 0; t < 8; ++t)
                acc[t] = _mm256_fmadd_ps(vx, _mm256_loadu_ps(wRow + 8 * t),
                                         acc[t]);
        }
        if (applyTanh)
            for (t = 0; t < 8; ++t)
                acc[t] = pl_simd_avx2_tanh(acc[t]);
        for (t = 0; t < 8; ++t)
            _mm256_storeu_ps(y + j + 8 * t, acc[t]);
    }
    for (; j + 8 <= nOut; j += 8) {
        __m256 acc = _mm256_loadu_ps(b + j);

        for (i = 0; i < nIn; ++i) {
            const __m256 vx = _mm256_set1_ps(x[i]);
            const float* wRow = w + (size_t)i * (size_t)nOut + j;

            acc = _mm256_fmadd_ps(vx, _mm256_loadu_ps(wRow), acc);
        }
        if (applyTanh)
            acc = pl_simd_avx2_tanh(acc);
        _mm256_storeu_ps(y + j, acc);
    }
    for (; j < nOut; ++j) {
        float acc = b[j];

        for (i = 0; i < nIn; ++i)
            acc += x[i] * w[(size_t)i * (size_t)nOut + (size_t)j];
        y[j] = applyTanh ? pl_simd_tanh_one(acc) : acc;
    }
}

static PL_SIMD_AVX2_FN double pl_simd_dot_f64_avx2(const double* a,
                                                   const double* b, int n)
{
    __m256d acc0 = _mm256_setzero_pd();
    __m256d acc1 = _mm256_setzero_pd();
    __m256d acc2 = _mm256_setzero_pd();
    __m256d acc3 = _mm256_setzero_pd();
    double s;
    int i = 0;

    for (; i + 16 <= n; i += 16) {
        acc0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i),
                               _mm256_loadu_pd(b + i), acc0);
        acc1 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 4),
                               _mm256_loadu_pd(b + i + 4), acc1);
        acc2 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 8),
                               _mm256_loadu_pd(b + i + 8), acc2);
        acc3 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i + 12),
                               _mm256_loadu_pd(b + i + 12), acc3);
    }
    for (; i + 4 <= n; i += 4)
        acc0 = _mm256_fmadd_pd(_mm256_loadu_pd(a + i),
                               _mm256_loadu_pd(b + i), acc0);

    s = pl_simd_avx2_hsum_pd(
        _mm256_add_pd(_mm256_add_pd(acc0, acc1), _mm256_add_pd(acc2, acc3)));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

static PL_SIMD_AVX2_FN void pl_simd_autocorr_avx2(const double* x, int n,
                                                  int maxLag, double* outAcf)
{
    int k = 0;

    for (; k + 3 <= maxLag && k + 3 < n; k += 4) {
        const double s0 = x[k] * x[0] + x[k + 1] * x[1] + x[k + 2] * x[2];
        const double s1 = x[k + 1] * x[0] + x[k + 2] * x[1];
        const double s2 = x[k + 2] * x[0];
        __m256d acc0 = _mm256_setzero_pd();
        __m256d acc1 = _mm256_setzero_pd();
        __m256d acc2 = _mm256_setzero_pd();
        __m256d acc3 = _mm256_setzero_pd();
        double t0, t1, t2, t3;
        int i = k + 3;

        for (; i + 4 <= n; i += 4) {
            const __m256d vx = _mm256_loadu_pd(x + i);

            acc0 = _mm256_fmadd_pd(vx, _mm256_loadu_pd(x + i - k), acc0);
            acc1 = _mm256_fmadd_pd(vx, _mm256_loadu_pd(x + i - k - 1), acc1);
            acc2 = _mm256_fmadd_pd(vx, _mm256_loadu_pd(x + i - k - 2), acc2);
            acc3 = _mm256_fmadd_pd(vx, _mm256_loadu_pd(x + i - k - 3), acc3);
        }
        t0 = pl_simd_avx2_hsum_pd(acc0) + s0;
        t1 = pl_simd_avx2_hsum_pd(acc1) + s1;
        t2 = pl_simd_avx2_hsum_pd(acc2) + s2;
        t3 = pl_simd_avx2_hsum_pd(acc3);
        for (; i < n; ++i) {
            t0 += x[i] * x[i - k];
            t1 += x[i] * x[i - k - 1];
            t2 += x[i] * x[i - k - 2];
            t3 += x[i] * x[i - k - 3];
        }
        outAcf[k] = t0;
        outAcf[k + 1] = t1;
        outAcf[k + 2] = t2;
        outAcf[k + 3] = t3;
    }
    for (; k <= maxLag; ++k)
        outAcf[k] = (k < n) ? pl_simd_dot_f64_avx2(x + k, x, n - k) : 0.0;
}

static PL_SIMD_AVX2_FN float pl_simd_dot_f32_avx2(const float* a,
                                                  const float* b, int n)
{
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    float s;
    int i = 0;

    for (; i + 16 <= n; i += 16) {
        acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i),
                               _mm256_loadu_ps(b + i), acc0);
        acc1 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i + 8),
                               _mm256_loadu_ps(b + i + 8), acc1);
    }
    for (; i + 8 <= n; i += 8)
        acc0 = _mm256_fmadd_ps(_mm256_loadu_ps(a + i),
                               _mm256_loadu_ps(b + i), acc0);

    s = pl_simd_avx2_hsum_ps(_mm256_add_ps(acc0, acc1));
    for (; i < n; ++i)
        s += a[i] * b[i];
    return s;
}

#endif /* PL_SIMD_HAVE_CPU_DISPATCH */

/* ------------------------------------------------------------------------- */
/* Laufzeit-Dispatch (einmalig gecacht, atomar)                               */
/* ------------------------------------------------------------------------- */

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) \
    && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_SIMD_ATOMIC_INT _Atomic int
# define PL_SIMD_LOAD(p)    atomic_load_explicit((p), memory_order_acquire)
# define PL_SIMD_STORE(p,v) atomic_store_explicit((p), (v), memory_order_release)
# define PL_SIMD_CAS(p,e,v) atomic_compare_exchange_strong_explicit( \
                                (p), (e), (v), memory_order_release, \
                                memory_order_acquire)
#else
# define PL_SIMD_ATOMIC_INT int
# define PL_SIMD_LOAD(p)    (*(p))
# define PL_SIMD_STORE(p,v) (*(p) = (v))
# define PL_SIMD_CAS(p,e,v) ( (*(e) == *(p)) ? (*(p) = (v), 1) : (*(e) = *(p), 0) )
#endif

/* Interne Kodierung: 0 = Skalar, 1 = SSE2, 2 = AVX2, 3 = NEON.
 * Cache-Variable: 0 = uninitialisiert, sonst Internwert + 1.
 * Force-Variable: 0 = automatisch, sonst Internwert + 1. */
static PL_SIMD_ATOMIC_INT g_pl_simd_cached = 0;
static PL_SIMD_ATOMIC_INT g_pl_simd_forced = 0;

static int pl_simd_detect_best(void)
{
#if PL_SIMD_HAVE_NEON
    return 3;
#elif PL_SIMD_HAVE_CPU_DISPATCH
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) return 2;
#if PL_SIMD_HAVE_SSE2
    return 1;
#else
    return 0;
#endif
#elif PL_SIMD_HAVE_SSE2
    return 1;
#else
    return 0;
#endif
}

static int pl_simd_current(void)
{
    int forced = PL_SIMD_LOAD(&g_pl_simd_forced);

    if (forced != 0)
        return forced - 1;

    {
        int cached = PL_SIMD_LOAD(&g_pl_simd_cached);

        if (cached == 0) {
            int expected = 0;
            int value = pl_simd_detect_best() + 1;

            if (!PL_SIMD_CAS(&g_pl_simd_cached, &expected, value))
                cached = expected;
            else
                cached = value;
        }
        return cached - 1;
    }
}

PL_SimdIsa pl_simd_active_isa(void)
{
    return (PL_SimdIsa)pl_simd_current();
}

PL_SimdIsa pl_simd_force_isa_for_test(int isa)
{
    int want = -1; /* -1 = automatisch */

#if PL_SIMD_HAVE_NEON
    if (isa == (int)PL_SIMD_ISA_SCALAR)
        want = 0;
    else if (isa == (int)PL_SIMD_ISA_NEON)
        want = 3;
#else
    const int best = pl_simd_detect_best();

    if (isa == (int)PL_SIMD_ISA_SCALAR)
        want = 0;
#if PL_SIMD_HAVE_SSE2
    else if (isa == (int)PL_SIMD_ISA_SSE2 && best >= 1)
        want = 1;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    else if (isa == (int)PL_SIMD_ISA_AVX2 && best >= 2)
        want = 2;
#endif
    (void)best;
#endif

    PL_SIMD_STORE(&g_pl_simd_forced, want + 1);
    return (PL_SimdIsa)pl_simd_current();
}

/* ------------------------------------------------------------------------- */
/* Oeffentliche Batch-Funktionen                                              */
/* ------------------------------------------------------------------------- */

void pl_simd_cart_to_polar_2x(const float* interleavedReIm, int count,
                              float* outMag2x, float* outPhase)
{
    if (interleavedReIm == NULL || outMag2x == NULL || outPhase == NULL
        || count <= 0)
        return;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        pl_simd_cart_neon(interleavedReIm, count, outMag2x, outPhase);
        return;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        pl_simd_cart_avx2(interleavedReIm, count, outMag2x, outPhase);
        return;
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        pl_simd_cart_sse2(interleavedReIm, count, outMag2x, outPhase);
        return;
#endif
    default:
        pl_simd_cart_scalar(interleavedReIm, count, outMag2x, outPhase);
        return;
    }
}

void pl_simd_polar_to_cart(const float* mag, const float* phase, int count,
                           float* outInterleavedReIm)
{
    if (mag == NULL || phase == NULL || outInterleavedReIm == NULL || count <= 0)
        return;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        pl_simd_polar_neon(mag, phase, count, outInterleavedReIm);
        return;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        pl_simd_polar_avx2(mag, phase, count, outInterleavedReIm);
        return;
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        pl_simd_polar_sse2(mag, phase, count, outInterleavedReIm);
        return;
#endif
    default:
        pl_simd_polar_scalar(mag, phase, count, outInterleavedReIm);
        return;
    }
}

void pl_simd_formant_log_slope(const float* mag, int count,
                               float logMin, float logMax, float* outLog)
{
    if (mag == NULL || outLog == NULL || count <= 0)
        return;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        pl_simd_log_slope_neon(mag, count, logMin, logMax, outLog);
        return;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        pl_simd_log_slope_avx2(mag, count, logMin, logMax, outLog);
        return;
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        pl_simd_log_slope_sse2(mag, count, logMin, logMax, outLog);
        return;
#endif
    default:
        pl_simd_log_slope_scalar(mag, count, logMin, logMax, outLog);
        return;
    }
}

float pl_simd_formant_exp_unslope(const float* logEnv, int count,
                                  float logMin, float logMax, float envMin,
                                  float* outEnv)
{
    if (logEnv == NULL || outEnv == NULL || count <= 0)
        return 0.0f;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        return pl_simd_exp_unslope_neon(logEnv, count, logMin, logMax, envMin, outEnv);
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        return pl_simd_exp_unslope_avx2(logEnv, count, logMin, logMax, envMin,
                                        outEnv);
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        return pl_simd_exp_unslope_sse2(logEnv, count, logMin, logMax, envMin,
                                        outEnv);
#endif
    default:
        return pl_simd_exp_unslope_scalar(logEnv, count, logMin, logMax, envMin,
                                          outEnv);
    }
}

/* ------------------------------------------------------------------------- */
/* WP-88c: LPC-, Formant-NN- und WSOLA-Primitive                              */
/* ------------------------------------------------------------------------- */

void pl_simd_dense_f32(const float* x, int nIn, const float* w, const float* b,
                       int nOut, float* y, int applyTanh)
{
    if (b == NULL || y == NULL || nOut <= 0)
        return;
    if (nIn < 0)
        nIn = 0;
    if (nIn > 0 && (x == NULL || w == NULL))
        return;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        pl_simd_dense_neon(x, nIn, w, b, nOut, y, applyTanh);
        return;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        pl_simd_dense_avx2(x, nIn, w, b, nOut, y, applyTanh);
        return;
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        pl_simd_dense_sse2(x, nIn, w, b, nOut, y, applyTanh);
        return;
#endif
    default:
        pl_simd_dense_scalar(x, nIn, w, b, nOut, y, applyTanh);
        return;
    }
}

double pl_simd_dot_f64(const double* a, const double* b, int n)
{
    if (a == NULL || b == NULL || n <= 0)
        return 0.0;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        return pl_simd_dot_f64_neon(a, b, n);
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        return pl_simd_dot_f64_avx2(a, b, n);
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        return pl_simd_dot_f64_sse2(a, b, n);
#endif
    default:
        return pl_simd_dot_f64_scalar(a, b, n);
    }
}

void pl_simd_autocorr_f64(const double* x, int n, int maxLag, double* outAcf)
{
    if (x == NULL || outAcf == NULL || n <= 0 || maxLag < 0)
        return;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        pl_simd_autocorr_neon(x, n, maxLag, outAcf);
        return;
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        pl_simd_autocorr_avx2(x, n, maxLag, outAcf);
        return;
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        pl_simd_autocorr_sse2(x, n, maxLag, outAcf);
        return;
#endif
    default:
        pl_simd_autocorr_scalar(x, n, maxLag, outAcf);
        return;
    }
}

float pl_simd_dot_f32(const float* a, const float* b, int n)
{
    if (a == NULL || b == NULL || n <= 0)
        return 0.0f;

    switch (pl_simd_current()) {
#if PL_SIMD_HAVE_NEON
    case 3:
        return pl_simd_dot_f32_neon(a, b, n);
#endif
#if PL_SIMD_HAVE_CPU_DISPATCH
    case 2:
        return pl_simd_dot_f32_avx2(a, b, n);
#endif
#if PL_SIMD_HAVE_SSE2
    case 1:
        return pl_simd_dot_f32_sse2(a, b, n);
#endif
    default:
        return pl_simd_dot_f32_scalar(a, b, n);
    }
}
