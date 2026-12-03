/*
 * PitchLab — KissFFT-Adapter (Meilenstein P2)
 *
 * Siehe pl_fft.h. Numerisch identisch zu saf_fft_*:
 *   saf_fft_forward  -> kiss_fft(fwd)                  (unnormiert)
 *   saf_fft_backward -> kiss_fft(bwd) + 1/N-Skalierung
 *
 * Für die Skalierung nutzt SAF `cblas_sscal(2*N, 1/N, out, 1)`; hier wird
 * dieselbe elementweise Multiplikation in einer float-Schleife ausgeführt.
 */

#include "pl_fft.h"
#include "pl_fft_simd.h"
#include "kiss_fft.h"
#include "kiss_fftr.h"

#include <stdlib.h>

_Static_assert(sizeof(kiss_fft_cpx) == sizeof(float_complex),
               "kiss_fft_cpx und float_complex muessen groessengleich sein");
_Static_assert(sizeof(kiss_fft_scalar) == sizeof(float),
               "kiss_fft_scalar muss float sein");

/** Interner Adapterzustand: N plus je ein KissFFT-Konfigurationsobjekt. */
typedef struct {
    int          N;
    kiss_fft_cfg fwd;
    kiss_fft_cfg bwd;
} pl_fft_data;

int pl_fft_create(void** h, int N)
{
    pl_fft_data* d;

    if (h == NULL)
        return 0;
    *h = NULL;
    if (N < 2)
        return 0;

    d = (pl_fft_data*)malloc(sizeof(pl_fft_data));
    if (d == NULL)
        return 0;

    d->N   = N;
    d->fwd = kiss_fft_alloc(N, 0, NULL, NULL);
    d->bwd = kiss_fft_alloc(N, 1, NULL, NULL);
    if (d->fwd == NULL || d->bwd == NULL) {
        if (d->fwd != NULL)
            kiss_fft_free(d->fwd);
        if (d->bwd != NULL)
            kiss_fft_free(d->bwd);
        free(d);
        return 0;
    }

    *h = (void*)d;
    return 1;
}

void pl_fft_destroy(void** h)
{
    pl_fft_data* d;

    if (h == NULL || *h == NULL)
        return;

    d = (pl_fft_data*)(*h);
    if (d->fwd != NULL)
        kiss_fft_free(d->fwd);
    if (d->bwd != NULL)
        kiss_fft_free(d->bwd);
    free(d);
    *h = NULL;
}

void pl_fft_forward(void* h, float_complex* td, float_complex* fd)
{
    pl_fft_data* d = (pl_fft_data*)h;

    if (d == NULL)
        return;
    kiss_fft(d->fwd, (const kiss_fft_cpx*)td, (kiss_fft_cpx*)fd);
}

void pl_fft_backward(void* h, float_complex* fd, float_complex* td)
{
    pl_fft_data* d = (pl_fft_data*)h;
    float scale;
    float* out;
    int i, n2;

    if (d == NULL)
        return;

    kiss_fft(d->bwd, (const kiss_fft_cpx*)fd, (kiss_fft_cpx*)td);

    /* 1/N-Skalierung (Ersatz für cblas_sscal über 2*N Floats). */
    scale = 1.0f / (float)d->N;
    out = (float*)td;
    n2 = 2 * d->N;
    for (i = 0; i < n2; i++)
        out[i] *= scale;
}

typedef struct {
    int              N;
    kiss_fftr_cfg    fwd;
    kiss_fftr_cfg    bwd;
    PL_FftSimdPlan*  simd;  /* WP-88b: gesetzt -> KissFFT entfaellt */
} pl_rfft_data;

int pl_rfft_create(void** h, int N)
{
    pl_rfft_data* d;

    if (h == NULL)
        return 0;
    *h = NULL;
    if (N < 2 || (N & 1) != 0)
        return 0;

    d = (pl_rfft_data*)malloc(sizeof(pl_rfft_data));
    if (d == NULL)
        return 0;

    d->N    = N;
    d->fwd  = NULL;
    d->bwd  = NULL;
    d->simd = NULL;

    /* WP-88b: Zweierpotenzen 64..16384 laufen ueber die eigene SIMD-RFFT.
     * Alles andere (nicht-Zweierpotenz, zu klein/gross, Nicht-x86) bleibt
     * transparent bei KissFFT. */
    if (pl_fft_simd_available())
        d->simd = pl_fft_simd_plan_create(N);

    if (d->simd == NULL) {
        d->fwd = kiss_fftr_alloc(N, 0, NULL, NULL);
        d->bwd = kiss_fftr_alloc(N, 1, NULL, NULL);
        if (d->fwd == NULL || d->bwd == NULL) {
            if (d->fwd != NULL)
                kiss_fftr_free(d->fwd);
            if (d->bwd != NULL)
                kiss_fftr_free(d->bwd);
            free(d);
            return 0;
        }
    }

    *h = (void*)d;
    return 1;
}

void pl_rfft_destroy(void** h)
{
    pl_rfft_data* d;

    if (h == NULL || *h == NULL)
        return;

    d = (pl_rfft_data*)(*h);
    if (d->simd != NULL)
        pl_fft_simd_plan_destroy(&d->simd);
    if (d->fwd != NULL)
        kiss_fftr_free(d->fwd);
    if (d->bwd != NULL)
        kiss_fftr_free(d->bwd);
    free(d);
    *h = NULL;
}

void pl_rfft_forward(void* h, const float* td, float_complex* fd)
{
    pl_rfft_data* d = (pl_rfft_data*)h;

    if (d == NULL || td == NULL || fd == NULL)
        return;
    if (d->simd != NULL) {
        pl_fft_simd_forward(d->simd, td, fd);
        return;
    }
    kiss_fftr(d->fwd, (const kiss_fft_scalar*)td, (kiss_fft_cpx*)fd);
}

void pl_rfft_backward(void* h, const float_complex* fd, float* td)
{
    pl_rfft_data* d = (pl_rfft_data*)h;
    float scale;
    int i, n;

    if (d == NULL || fd == NULL || td == NULL)
        return;

    if (d->simd != NULL) {
        /* Die SIMD-RFFT skaliert selbst mit 1/N. */
        pl_fft_simd_backward(d->simd, fd, td);
        return;
    }

    kiss_fftri(d->bwd, (const kiss_fft_cpx*)fd, (kiss_fft_scalar*)td);

    scale = 1.0f / (float)d->N;
    n = d->N;
    for (i = 0; i < n; i++)
        td[i] *= scale;
}
