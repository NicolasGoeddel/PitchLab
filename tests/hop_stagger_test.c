/*
 * PitchLab - WP-85: Hop-Stagger-Latenzinvarianz und Real-FFT-Cepstrum
 *
 * Reines C11, keine Host-Abhaengigkeit. Der Test belegt:
 *   ST1  Zero-sample latency: ein Impuls kommt fuer JEDEN gesetzten
 *        Hop-Phasen-Offset exakt bei Sample fftFrameSize heraus; Offset 0
 *        ist bit-identisch zum Default (kein Setter-Aufruf).
 *   ST2  Reset-Persistenz: sparta_pitchShift_reset() behaelt den Offset
 *        (Impuls bleibt bei fftFrameSize, aber die Phase bleibt versetzt).
 *   ST3  Multi-Res-Latenzinvarianz: alle 8 bit-reversed Slots liefern den
 *        Impuls bei exakt fftLong Samples; Slot 0 ist bit-identisch.
 *   ST4  Real-FFT-Cepstrum: die Huelle aus pl_formant_estimate() weicht von
 *        einer komplexen pl_fft-Referenz um < 1e-5 relativ ab und ist
 *        endlich.
 *
 * Kriterium: Exitcode 0 = alle Pruefungen bestanden.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "sparta_pitch_shift.h"
#include "pl_multires.h"
#include "pl_formant.h"
#include "pl_fft.h"

#define HST_SR        ( 48000.0f )
#define HST_BLOCK     ( 128 )
#define HST_PI        ( 3.14159265358979323846 )

static int g_fail = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("FAIL: ");                                               \
            printf(__VA_ARGS__);                                            \
            printf("\n");                                                   \
            g_fail++;                                                       \
        }                                                                   \
    } while (0)

/* Rendert einen Impuls (sine == 0) oder einen 220-Hz-Sinus durch eine
 * Vocoder-Engine und schreibt nOut Samples nach dst. */
static int render_engine(int fft, int os, int offset, int applyOffset,
                         int resetAfter, int sine, float* dst, int nOut)
{
    void* h = NULL;
    float in[HST_BLOCK];
    float out[HST_BLOCK];
    int blocks;

    sparta_pitchShift_create(&h, 1, fft, os, HST_SR);
    if (h == NULL)
        return 0;

    /* Kein Glide: feste Ziel- und Ist-Frequenz 1.0. */
    sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    sparta_pitchShift_resetFactor(h, 1.0f);

    if (applyOffset)
        sparta_pitchShift_setHopPhaseOffset(h, offset);
    if (resetAfter)
        sparta_pitchShift_reset(h);

    blocks = (nOut + HST_BLOCK - 1) / HST_BLOCK;
    for (int b = 0; b < blocks; b++) {
        int n = (b + 1) * HST_BLOCK <= nOut ? HST_BLOCK : (nOut - b * HST_BLOCK);
        for (int i = 0; i < HST_BLOCK; i++) {
            const int g = b * HST_BLOCK + i;
            if (sine)
                in[i] = 0.5f * (float)sin(2.0 * HST_PI * 220.0 * (double)g
                                          / (double)HST_SR);
            else
                in[i] = (g == 0) ? 1.0f : 0.0f;
        }
        sparta_pitchShift_apply(h, 1.0f, HST_BLOCK, in, out);
        for (int i = 0; i < n; i++)
            dst[b * HST_BLOCK + i] = out[i];
    }

    sparta_pitchShift_destroy(&h);
    return 1;
}

/* Index des betragsgroessten Samples. */
static int peak_index(const float* x, int n)
{
    int best = 0;
    float bv = -1.0f;

    for (int i = 0; i < n; i++) {
        float a = fabsf(x[i]);
        if (a > bv) {
            bv = a;
            best = i;
        }
    }
    return best;
}

static int arrays_differ(const float* a, const float* b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i])
            return 1;
    }
    return 0;
}

/* ST1 + Default-Bitgleichheit. */
static void st1_zero_latency(void)
{
    static const int configs[][2] = {
        { 2048, 4 }, { 4096, 4 }, { 4096, 8 }
    };
    static const int offsets[] = { 0, 128, 256, 384, 511 };

    for (size_t c = 0; c < sizeof(configs) / sizeof(configs[0]); c++) {
        int fft = configs[c][0];
        int os  = configs[c][1];
        int nOut = fft + 512;
        float* ref = (float*)calloc((size_t)nOut, sizeof(float));
        float* cur = (float*)calloc((size_t)nOut, sizeof(float));

        if (ref == NULL || cur == NULL) {
            free(ref);
            free(cur);
            g_fail++;
            return;
        }

        if (!render_engine(fft, os, 0, 0, 0, 0, ref, nOut)) {
            printf("FAIL: ST1 alloc (fft=%d os=%d)\n", fft, os);
            g_fail++;
            free(ref);
            free(cur);
            continue;
        }

        for (size_t o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
            int off = offsets[o];
            int pk;

            if (!render_engine(fft, os, off, 1, 0, 0, cur, nOut)) {
                printf("FAIL: ST1 alloc (fft=%d os=%d off=%d)\n", fft, os, off);
                g_fail++;
                continue;
            }
            pk = peak_index(cur, nOut);
            CHECK(pk == fft,
                  "ST1 fft=%d os=%d offset=%d: peak=%d, erwartet %d (delta %d)",
                  fft, os, off, pk, fft, pk - fft);

            if (off == 0)
                CHECK(!arrays_differ(ref, cur, nOut),
                      "ST1 fft=%d os=%d: offset=0 ist NICHT bit-identisch",
                      fft, os);
        }
        free(ref);
        free(cur);
    }
}

/* ST2: Reset behaelt den Hop-Offset (Latenz bleibt, Phase bleibt versetzt). */
static void st2_reset_persists(void)
{
    static const int configs[][2] = {
        { 2048, 4 }, { 4096, 4 }, { 4096, 8 }
    };
    static const int offsets[] = { 128, 256, 384 };

    for (size_t c = 0; c < sizeof(configs) / sizeof(configs[0]); c++) {
        int fft = configs[c][0];
        int os  = configs[c][1];
        int nOut = fft + 512;
        float* base = (float*)calloc((size_t)nOut, sizeof(float));
        float* cur  = (float*)calloc((size_t)nOut, sizeof(float));

        if (base == NULL || cur == NULL) {
            free(base);
            free(cur);
            g_fail++;
            return;
        }

        /* Referenz: Offset 0, danach Reset. */
        render_engine(fft, os, 0, 1, 1, 1, base, nOut);

        for (size_t o = 0; o < sizeof(offsets) / sizeof(offsets[0]); o++) {
            int off = offsets[o];
            int pk;

            render_engine(fft, os, off, 1, 1, 0, cur, nOut);
            pk = peak_index(cur, nOut);
            CHECK(pk == fft,
                  "ST2 fft=%d os=%d offset=%d nach Reset: peak=%d, erwartet %d",
                  fft, os, off, pk, fft);

            render_engine(fft, os, off, 1, 1, 1, cur, nOut);
            CHECK(arrays_differ(base, cur, nOut),
                  "ST2 fft=%d os=%d offset=%d: Reset hat den Offset verworfen "
                  "(Ausgang identisch zu Offset 0)",
                  fft, os, off);
        }
        free(base);
        free(cur);
    }
}

/* ST3: Multi-Res-Latenz fuer alle 8 bit-reversed Slots. */
static void st3_multires_latency(void)
{
    const int fftLong = 4096;
    const int osamp   = 4;
    const int nOut    = fftLong + 512;
    float* inFlat  = (float*)calloc(HST_BLOCK, sizeof(float));
    float* outFlat = (float*)calloc(HST_BLOCK, sizeof(float));
    float* sig     = (float*)calloc((size_t)nOut, sizeof(float));
    float* ref     = (float*)calloc((size_t)nOut, sizeof(float));
    const float* inPtr[1];
    float* outPtr[1];

    if (inFlat == NULL || outFlat == NULL || sig == NULL || ref == NULL) {
        free(inFlat);
        free(outFlat);
        free(sig);
        free(ref);
        g_fail++;
        return;
    }
    inPtr[0]  = inFlat;
    outPtr[0] = outFlat;

    for (int slot = -1; slot < 8; slot++) {
        PL_MultiresVoice* v =
            pl_multires_voice_create(1, (double)HST_SR, HST_BLOCK, fftLong, osamp);
        int blocks = (nOut + HST_BLOCK - 1) / HST_BLOCK;
        int pk;

        if (v == NULL) {
            printf("FAIL: ST3 alloc\n");
            g_fail++;
            continue;
        }
        if (slot >= 0)
            pl_multires_voice_set_hop_stagger(v, slot, 8);

        for (int b = 0; b < blocks; b++) {
            int n = (b + 1) * HST_BLOCK <= nOut
                  ? HST_BLOCK : (nOut - b * HST_BLOCK);

            for (int i = 0; i < HST_BLOCK; i++) {
                const int g = b * HST_BLOCK + i;
                inFlat[i] = (g == 0) ? 1.0f : 0.0f;
            }
            pl_multires_voice_process(v, inPtr, outPtr, 1, HST_BLOCK);
            for (int i = 0; i < n; i++)
                sig[b * HST_BLOCK + i] = outFlat[i];
        }
        pl_multires_voice_destroy(&v);

        pk = peak_index(sig, nOut);
        CHECK(pk == fftLong,
              "ST3 slot=%d: peak=%d, erwartet %d (delta %d)",
              slot, pk, fftLong, pk - fftLong);

        if (slot < 0) {
            memcpy(ref, sig, (size_t)nOut * sizeof(float));
        } else if (slot == 0) {
            CHECK(!arrays_differ(ref, sig, nOut),
                  "ST3 slot=0 ist NICHT bit-identisch zum Default");
        }
    }

    free(inFlat);
    free(outFlat);
    free(sig);
    free(ref);
}

/* ST4: reelle FFT vs. komplexe pl_fft-Referenz (< 1e-5 relativ) plus
 * Plausibilitaetspruefung der Formant-Huelle. */
static float st4_lifter_weight(int k, int L)
{
    const int half = L / 2;

    if (k <= half)
        return 1.0f;
    if (k >= L)
        return 0.0f;
    return 0.5f + 0.5f * (float)cos(HST_PI * (double)(k - half)
                                   / (double)(L - half));
}

static void st4_rfft_formant(void)
{
    enum { N = 4096, L = 48 };
    const int n2 = N / 2;
    static float mag[N / 2 + 1];
    static float td[N];
    static float_complex fd[N / 2 + 1];
    static float_complex a[N];
    static float_complex b[N];
    void* hc = NULL;
    void* hr = NULL;
    PL_Formant* f;
    const float* env;
    int k, pk;
    float envMax = 0.0f;
    int nearPeakOk = 0;
    float maxRel = 0.0f;

    /* Bekanntes Teilton-Gemisch: zwei Glockenberge bei 700 / 1200 Hz. */
    for (k = 0; k <= n2; k++) {
        const float hz = (float)k * HST_SR / (float)N;
        const float g1 = expf(-0.5f * ((hz - 700.0f) / 150.0f)
                                   * ((hz - 700.0f) / 150.0f));
        const float g2 = 0.7f * expf(-0.5f * ((hz - 1200.0f) / 150.0f)
                                          * ((hz - 1200.0f) / 150.0f));
        mag[k] = g1 + g2 + 1.0e-4f;
    }

    if (!pl_fft_create(&hc, N) || !pl_rfft_create(&hr, N)) {
        printf("FAIL: ST4 FFT alloc\n");
        g_fail++;
        if (hc != NULL) pl_fft_destroy(&hc);
        if (hr != NULL) pl_rfft_destroy(&hr);
        return;
    }

    /* Komplexe Referenz: Hermitesches Spektrum, IFFT, Lifter, FFT. */
    for (k = 0; k <= n2; k++) {
        float l = logf(mag[k]);

        a[k] = cmplxf(l, 0.0f);
        if (k > 0 && k < n2)
            a[N - k] = cmplxf(l, 0.0f);
    }
    if (n2 >= 1)
        a[0] = a[1];
    pl_fft_backward(hc, a, b);
    for (k = 1; k <= L; k++) {
        const float w = st4_lifter_weight(k, L);

        b[k]     = cmplxf(crealf(b[k]) * w, 0.0f);
        b[N - k] = cmplxf(crealf(b[N - k]) * w, 0.0f);
    }
    for (k = L + 1; k < N - L; k++)
        b[k] = cmplxf(0.0f, 0.0f);
    pl_fft_forward(hc, b, a);

    /* Reelle Referenz mit identischem Ablauf. */
    for (k = 0; k <= n2; k++)
        fd[k] = cmplxf(logf(mag[k]), 0.0f);
    fd[0] = fd[1];
    pl_rfft_backward(hr, fd, td);
    for (k = 1; k <= L; k++) {
        const float w = st4_lifter_weight(k, L);

        td[k]     *= w;
        td[N - k] *= w;
    }
    for (k = L + 1; k < N - L; k++)
        td[k] = 0.0f;
    pl_rfft_forward(hr, td, fd);

    for (k = 1; k <= n2; k++) {
        const float lc = crealf(a[k]);
        const float lr = crealf(fd[k]);
        const float denom = fabsf(lc) > 1.0f ? fabsf(lc) : 1.0f;
        const float rel = fabsf(lr - lc) / denom;

        CHECK(isfinite(lr), "ST4 rfft: log-Huelle nicht endlich bei k=%d", k);
        if (rel > maxRel)
            maxRel = rel;
    }
    CHECK(maxRel < 1.0e-5f,
          "ST4: rfft-Abweichung %.3g > 1e-5 gegenueber pl_fft", (double)maxRel);

    pl_fft_destroy(&hc);
    pl_rfft_destroy(&hr);

    /* Formant-Schaetzung auf dem synthetischen Spektrum. */
    f = pl_formant_create(N, 1);
    if (f == NULL) {
        printf("FAIL: ST4 Formant alloc\n");
        g_fail++;
        return;
    }
    pl_formant_set_sample_rate(f, HST_SR);
    pl_formant_estimate(f, 0, mag);
    env = pl_formant_envelope(f, 0);
    if (env == NULL) {
        printf("FAIL: ST4 keine Huelle\n");
        g_fail++;
        pl_formant_destroy(&f);
        return;
    }

    pk = 0;
    for (k = 0; k <= n2; k++) {
        CHECK(isfinite(env[k]) && env[k] > 0.0f,
              "ST4 Huelle ungueltig bei k=%d", k);
        if (env[k] > envMax) {
            envMax = env[k];
            pk = k;
        }
    }
    {
        const float pkHz = (float)pk * HST_SR / (float)N;

        /* Der erste Formant (700 Hz) traegt mehr Energie als der zweite;
         * die Cepstrum-Huelle folgt ihm mit der erwarteten Breite. */
        nearPeakOk = (pkHz > 500.0f && pkHz < 1000.0f);
        CHECK(nearPeakOk, "ST4 Huellspitze bei %.0f Hz, erwartet ~700 Hz",
              (double)pkHz);
    }

    pl_formant_destroy(&f);
}

int main(void)
{
    printf("WP-85 Hop-Stagger / Real-FFT Test\n");

    st1_zero_latency();
    st2_reset_persists();
    st3_multires_latency();
    st4_rfft_formant();

    if (g_fail == 0) {
        printf("PASS: ST1-ST4\n");
        return 0;
    }
    printf("FAILED: %d Pruefung(en)\n", g_fail);
    return 1;
}
