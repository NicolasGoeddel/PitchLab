/*
 * PitchLab — KissFFT-Adapter (Meilenstein P2)
 *
 * Bildet exakt die von SAF genutzte Semantik von
 * `saf_fft_create/destroy/forward/backward` nach:
 *   - forward:  unnormierte komplexe FFT (KissFFT inverse=0)
 *   - backward: inverse FFT (KissFFT inverse=1) mit anschliessender
 *               1/N-Skalierung (ersetzt `cblas_sscal` durch eine float-Schleife)
 *
 * Begründung: SAF nutzt auf Linux bereits KissFFT als Default-Backend; der
 * Adapter reproduziert dessen Aufrufreihenfolge und Skalierung, sodass der
 * FFT-Austausch bit-identisch bzw. weit unter -140 dBFS bleibt.
 */

#ifndef PL_FFT_H_INCLUDED
#define PL_FFT_H_INCLUDED

#include "pl_compat.h"   /* float_complex, cmplxf */

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/** Erzeugt einen FFT-Adapter für N (Zweierpotenz, N >= 2). 1 = OK, 0 = Fehler. */
int pl_fft_create(void** h, int N);

/** Gibt den Adapter frei (setzt *h auf NULL). */
void pl_fft_destroy(void** h);

/** Vorwärts-FFT: td -> fd, unnormiert. */
void pl_fft_forward(void* h, float_complex* td, float_complex* fd);

/** Rückwärts-FFT: fd -> td, mit 1/N-Skalierung. */
void pl_fft_backward(void* h, float_complex* fd, float_complex* td);

/** Erzeugt einen reellen FFT-Adapter für gerades N >= 2. 1 = OK, 0 = Fehler. */
int pl_rfft_create(void** h, int N);

/** Gibt den reellen FFT-Adapter frei (setzt *h auf NULL). */
void pl_rfft_destroy(void** h);

/** Reelle Vorwärts-FFT: N reelle td -> N/2 + 1 komplexe fd, unnormiert. */
void pl_rfft_forward(void* h, const float* td, float_complex* fd);

/** Reelle Rückwärts-FFT: N/2 + 1 komplexe fd -> N reelle td, 1/N-skaliert. */
void pl_rfft_backward(void* h, const float_complex* fd, float* td);

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* PL_FFT_H_INCLUDED */
