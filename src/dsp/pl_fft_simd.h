/*
 * PitchLab - WP-88b: Portable Pure-C11 SIMD Real-FFT (Stockham Radix-4/2)
 *
 * Reines C11 plus Architektur-Intrinsics (x86: SSE2 / AVX2+FMA, ARM64: NEON).
 * KEINE Fremdbibliothek, KEIN `-march=native`, KEIN `-ffast-math`. Die ISA
 * wird zur Laufzeit gewaehlt (auf x86: AVX2+FMA, sonst SSE2; auf ARM64: NEON;
 * sonst portabler Skalar-Pfad).
 *
 * Die Plaene werden ausschliesslich in `pl_rfft_create()` erzeugt: alle
 * Zwischenpuffer (32-Byte-aligned, Split-Complex/SoA) und Twiddle-Tabellen
 * liegen vorab im Plan. `pl_fft_simd_forward`/`pl_fft_simd_backward`
 * allokieren, sperren und loggen nicht und sind damit im Audio-Thread
 * verwendbar.
 *
 * Skalierung exakt wie `pl_rfft_*`:
 *   forward:  unnormierte reelle DFT, fd[0..N/2]
 *   backward: inverse DFT, skaliert mit 1/N, td[0..N-1]
 */

#ifndef PL_FFT_SIMD_H_INCLUDED
#define PL_FFT_SIMD_H_INCLUDED

#include "pl_compat.h"   /* float_complex */

#if defined(__aarch64__) || defined(_M_ARM64)
#if !defined(PL_FFT_SIMD_HAVE_NEON)
#define PL_FFT_SIMD_HAVE_NEON 1
#endif
#include <arm_neon.h>
#elif !defined(PL_FFT_SIMD_HAVE_NEON)
#define PL_FFT_SIMD_HAVE_NEON 0
#endif

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

typedef enum {
    PL_FFT_SIMD_ISA_SCALAR = 0, /* portabler C11-Pfad (nur zum Testen) */
    PL_FFT_SIMD_ISA_SSE2   = 1, /* 4-wide, x86-64-Baseline */
    PL_FFT_SIMD_ISA_AVX2 = 2, /* 8-wide, Laufzeit-Dispatch (avx2+fma) */
    PL_FFT_SIMD_ISA_NEON = 3 /* 4-wide, ARM64-Baseline */
} PL_FftSimdIsa;

/** Ein FFT-Plan (Twiddles + Arbeitspuffer + Stufenliste). */
typedef struct PL_FftSimdPlan PL_FftSimdPlan;

/** 1, wenn dieses Build einen SIMD-RFFT-Plan anbieten kann (x86 SSE2 oder
 *  ARM64 NEON). */
int pl_fft_simd_available(void);

/** Meldet die tatsaechlich aktive ISA (einmalig gecacht, atomar). */
PL_FftSimdIsa pl_fft_simd_active_isa(void);

/** Nur fuer Tests/Diagnose: erzwingt eine ISA, sofern die CPU sie beherrscht.
 * 0 bzw. eine nicht verfuegbare ISA schaltet zurueck auf automatisch.
 * Rueckgabe ist die danach aktive ISA. Keine Allokation, kein Lock. */
PL_FftSimdIsa pl_fft_simd_force_isa_for_test(int isa);

/** Erzeugt einen Plan fuer eine Zweierpotenz 64..16384. NULL bei Fehler
 *  (Nicht-Zweierpotenz, ausserhalb des Bereichs, Allokationsfehler). */
PL_FftSimdPlan* pl_fft_simd_plan_create(int N);

/** Gibt einen Plan frei (setzt *plan auf NULL). */
void pl_fft_simd_plan_destroy(PL_FftSimdPlan** plan);

/** Reelle Vorwaerts-FFT: N reelle td -> N/2 + 1 komplexe fd, unnormiert. */
void pl_fft_simd_forward(PL_FftSimdPlan* plan, const float* td,
                         float_complex* fd);

/** Reelle Rueckwaerts-FFT: N/2 + 1 komplexe fd -> N reelle td, 1/N-skaliert. */
void pl_fft_simd_backward(PL_FftSimdPlan* plan, const float_complex* fd,
                          float* td);

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* PL_FFT_SIMD_H_INCLUDED */
