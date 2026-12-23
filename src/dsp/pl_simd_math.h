/*
 * PitchLab - WP-88a: Portable Pure-C11 SIMD-Mathe (atan2f / sincosf / logf /
 * expf)
 *
 * Reines C11 plus Architektur-Intrinsics (x86: SSE2 / AVX2+FMA, ARM64: NEON).
 * KEINE Fremdbibliothek, KEIN `-march=native`, KEIN `-ffast-math`. Die ISA
 * wird zur Laufzeit gewaehlt (auf x86: AVX2+FMA, sonst SSE2; auf ARM64: NEON;
 * sonst portabler Skalar-Pfad).
 *
 * Alle Funktionen sind allokations-, sperr- und logfrei und damit im
 * Audio-Thread verwendbar. Die Genauigkeit liegt durchgaengig bei <= 3e-6
 * (Winkel in rad, Betraege/Logs/Exps skaliert absolut).
 */

#ifndef PL_SIMD_MATH_H_INCLUDED
#define PL_SIMD_MATH_H_INCLUDED

#include <stddef.h>

#if defined(__aarch64__) || defined(_M_ARM64)
#if !defined(PL_SIMD_HAVE_NEON)
#define PL_SIMD_HAVE_NEON 1
#endif
#include <arm_neon.h>
#elif !defined(PL_SIMD_HAVE_NEON)
#define PL_SIMD_HAVE_NEON 0
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PL_SIMD_ISA_SCALAR = 0, /* portables C11 / libm */
    PL_SIMD_ISA_SSE2   = 1, /* 4-wide, x86-64-Baseline */
    PL_SIMD_ISA_AVX2 = 2, /* 8-wide, Laufzeit-Dispatch (avx2+fma) */
    PL_SIMD_ISA_NEON = 3 /* 4-wide f32 / 2-wide f64, ARM64-Baseline */
} PL_SimdIsa;

/* Meldet die tatsaechlich aktive ISA (einmalig gecacht, atomar). */
PL_SimdIsa pl_simd_active_isa(void);

/* Nur fuer Tests/Diagnose: erzwingt eine ISA, sofern die CPU sie beherrscht.
 * 0 bzw. eine nicht verfuegbare ISA schaltet zurueck auf automatisch.
 * Rueckgabe ist die danach aktive ISA. Keine Allokation, kein Lock. */
PL_SimdIsa pl_simd_force_isa_for_test(int isa);

/* Batch kartesisch -> polar fuer N/2+1 komplexe Bins (verschachtelt re, im):
 *   outMag2x[k] = 2.0f * sqrtf(re^2 + im^2)
 *   outPhase[k] = atan2f(im, re) in [-pi, pi]
 * Nicht-endliche Eingaben werden auf mag = 0, phase = 0 gesetzt. */
void pl_simd_cart_to_polar_2x(const float* interleavedReIm, int count,
                              float* outMag2x, float* outPhase);

/* Batch polar -> kartesisch fuer N/2+1 Bins:
 *   outInterleaved[2*k]   = mag[k] * cosf(phase[k])
 *   outInterleaved[2*k+1] = mag[k] * sinf(phase[k])
 * Auch fuer grosse |phase| (bis +-1e5 rad) per Range-Reduktion in double. */
void pl_simd_polar_to_cart(const float* mag, const float* phase, int count,
                           float* outInterleavedReIm);

/* Batch log mit Pre-Emphasis-Neigung fuer das Formant-Cepstrum:
 *   v = (k > 0) ? (mag[k] * (float)k) : mag[k]
 *   outLog[k] = clamp(logf(max(v, 1e-30f)), logMin, logMax)
 * mag[k] <= 0 / NaN / Inf werden sicher geklemmt. */
void pl_simd_formant_log_slope(const float* mag, int count,
                               float logMin, float logMax,
                               float* outLog);

/* Batch exp mit Ruecknahme der Neigung:
 *   e = expf(clamp(logEnv[k], logMin, logMax))
 *   if (k > 0) e /= (float)k
 *   outEnv[k] = max(e, envMin)
 * Rueckgabe: max(outEnv[0..count-1]). */
float pl_simd_formant_exp_unslope(const float* logEnv, int count,
                                  float logMin, float logMax, float envMin,
                                  float* outEnv);

/* WP-88c: dichte Schicht eines Formant-NN.
 *   y[j] = b[j] + sum_{i=0}^{nIn-1} x[i] * w[i*nOut + j]
 * `w` liegt zeilenweise als [nIn][nOut] vor. Bei applyTanh != 0 wird
 * zusaetzlich tanhf() angewendet; NaN liefert dabei 0, +-Inf liefert +-1. */
void pl_simd_dense_f32(const float* x, int nIn, const float* w, const float* b,
                       int nOut, float* y, int applyTanh);

/* WP-88c: Skalarprodukt in voller double-Genauigkeit. n <= 0 liefert 0.0. */
double pl_simd_dot_f64(const double* a, const double* b, int n);

/* WP-88c: Autokorrelation outAcf[k] = sum_{i=k}^{n-1} x[i]*x[i-k]
 * fuer k = 0 .. maxLag, vollstaendig in double. */
void pl_simd_autocorr_f64(const double* x, int n, int maxLag, double* outAcf);

/* WP-88c: Skalarprodukt in float. n <= 0 liefert 0.0f. */
float pl_simd_dot_f32(const float* a, const float* b, int n);

#ifdef __cplusplus
}
#endif

#endif /* PL_SIMD_MATH_H_INCLUDED */
