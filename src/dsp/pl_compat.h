/*
 * PitchLab — Mini-SAF-Kompatibilitätsschicht (Meilenstein P2)
 *
 * Stellt ausschliesslich die Symbole/Typen/Makros bereit, die die
 * plugin-lokale Engine (`sparta_pitch_shift.*`) und der Codec
 * (`pitch_shifter_codec.*`) tatsächlich benötigen. Dadurch baut der DSP-Kern
 * ohne die Spatial-Audio-Framework-Bibliothek (kein `saf`, kein
 * `openblas`/`lapacke`).
 *
 * Die Definitionen sind bewusst 1:1 aus den SAF-Headern übernommen
 * (ISC-Lizenz, Leo McCormack), damit sich das numerische Verhalten nicht
 * ändert:
 *   - Komplextypen:        saf_utility_complex.h
 *   - SAF_PI/SAF_PId/...:  saf_utilities.h
 *   - SAF_SLEEP/Atomics:   saf_utility_misc.h
 *   - CODEC_STATUS/...:    examples/include/_common.h
 *   - malloc1d/calloc2d:   resources/md_malloc/md_malloc.h (vendored)
 */

#ifndef PL_COMPAT_H_INCLUDED
#define PL_COMPAT_H_INCLUDED

/* Die üblichen Verdächtigen (wie in saf_utilities.h) */
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <string.h>
#include <float.h>
#include <assert.h>
#include <limits.h>

/* ========================================================================== */
/*                  Komplextypen (aus saf_utility_complex.h)                  */
/* ========================================================================== */

#if defined(__cplusplus)
# include <complex>
  typedef std::complex<float> float_complex;
  /* 1:1 wie SAF: re + im*I */
  inline float_complex cmplxf(float re, float im) { return float_complex(re, im); }
#elif defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 199901L)
# include <complex.h>
  typedef float _Complex float_complex;
  /* 1:1 wie SAF (saf_utility_complex.c): re + im*I */
  static inline float_complex cmplxf(float re, float im) { return re + im * I; }
#else
# error "PitchLab benötigt C99-Komplexzahlen oder C++"
#endif

/* ========================================================================== */
/*                  Makros/Konstanten (aus saf_utilities.h)                   */
/* ========================================================================== */

#define SAF_MIN(a,b)          (( (a) < (b) ) ? (a) : (b))
#define SAF_MAX(a,b)          (( (a) > (b) ) ? (a) : (b))
#define SAF_CLAMP(a,min,max)  (SAF_MAX(min, SAF_MIN(max, a)))
#define SAF_PI                ( 3.14159265358979323846264338327950288f )
#define SAF_PId               ( 3.14159265358979323846264338327950288 )

/* ========================================================================== */
/*      Kanal-Limit (P2-Vorgabe): Plugin ist mono/stereo, mehr nicht         */
/* ========================================================================== */

/* MAX_NUM_CHANNELS wird vom unveränderten Codec verwendet; auf 2 gesetzt,
   damit die internen Puffer nicht mehr 128 Kanäle dimensioniert werden. */
#define MAX_NUM_CHANNELS      ( 2 )
#define PL_MAX_CHANNELS       ( 2 )

/* ========================================================================== */
/*         Status-Enums + Progress-Text (aus _common.h)                       */
/* ========================================================================== */

typedef enum {
    CODEC_STATUS_INITIALISED = 0,
    CODEC_STATUS_NOT_INITIALISED,
    CODEC_STATUS_INITIALISING
} CODEC_STATUS;

typedef enum {
    PROC_STATUS_ONGOING = 0,
    PROC_STATUS_NOT_ONGOING
} PROC_STATUS;

#define PROGRESSBARTEXT_CHAR_LENGTH ( 256 )

/* ========================================================================== */
/*              Atomics (aus saf_utility_misc.h / _common.h)                  */
/* ========================================================================== */

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
  typedef _Atomic int          _Atomic_INT32;
  typedef _Atomic float        _Atomic_FLOAT32;
  typedef _Atomic CODEC_STATUS _Atomic_CODEC_STATUS;
  typedef _Atomic PROC_STATUS  _Atomic_PROC_STATUS;
#else
  typedef int          _Atomic_INT32;
  typedef float        _Atomic_FLOAT32;
  typedef CODEC_STATUS _Atomic_CODEC_STATUS;
  typedef PROC_STATUS  _Atomic_PROC_STATUS;
#endif

/* ========================================================================== */
/*                  SAF_SLEEP (aus saf_utility_misc.h)                        */
/* ========================================================================== */

#ifdef _WIN32
# include <windows.h>
# define SAF_SLEEP(msecs) Sleep(msecs)
#elif defined(__unix) || defined(__APPLE__) || defined(__linux__)
# ifndef _POSIX_C_SOURCE
#  define _POSIX_C_SOURCE 199309L /* oder höher */
# endif
# include <time.h>
# define SAF_SLEEP(msecs) do {     \
    struct timespec pl_ts;         \
    pl_ts.tv_sec  = (msecs)/1000;  \
    pl_ts.tv_nsec = (msecs)%1000*1000; \
    nanosleep(&pl_ts, NULL);       \
} while (0)
#else
# error "Unknown system"
#endif

/* ========================================================================== */
/*            Allokatoren (vendored md_malloc, ISC)                           */
/* ========================================================================== */

#include "md_malloc.h"   /* malloc1d, calloc2d, FLATTEN2D ... */

/* ========================================================================== */
/*                       FFT-Adapter (KissFFT)                                */
/* ========================================================================== */

#include "pl_fft.h"

#endif /* PL_COMPAT_H_INCLUDED */
