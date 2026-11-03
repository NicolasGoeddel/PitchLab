/*
 * Headless stability tests for the plugin-local sparta_pitchShifter engine.
 *
 * The harness links directly against the plugin-local engine
 * (`sparta_pitchShift_*`) and the real SAF FFT (`saf_fft_*`). It does not use
 * JUCE, so it runs headless and much faster than the plugin.
 *
 * Enable with:
 *   cmake -B build -DBUILD_PITCHSHIFTER_TESTS=ON
 *   cmake --build build --target sparta_pitchshifter_tests
 *   ./build/tests/sparta_pitchshifter_tests
 *
 * All "long" durations are simulated, i.e. rendered as fast as possible; no
 * wall-clock sleeping is performed.
 *
 * Measurement notes
 * -----------------
 * - The engine latency is 3072 samples (N=4096, osamp=4) and the OLA needs one
 *   full FFT window to settle. All transient/click/frequency measurements
 *   therefore start at sample 8192.
 * - T2 averages many short FFT windows. A single bin of a pink-noise spectrum
 *   is Rayleigh-distributed and fluctuates by several dB; averaging 64 windows
 *   and using 200 Hz / 2 kHz bands yields a stable long-term estimate.
 * - T4 compares the default configuration (smoothing ON, bin-axis
 *   interpolation ON) with the other three combinations and with a
 *   constant-factor baseline, so a click can be attributed to one mechanism.
 * - T5 reports both 1 s and 5 s level windows; the 5 s window is the
 *   long-term level criterion, the 1 s value shows the short-term spread.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <complex.h>

/* P2: keine SAF-Bibliothek mehr; die Kompatibilitaetsschicht stellt die
   benoetigten Typen/Makros und den FFT-Adapter (pl_fft_*) bereit. */
#include "pl_compat.h"
#include "sparta_pitch_shift.h"

#define SR              ( 48000 )
#define FRAME_SIZE      ( 128 )
#define FFT_SIZE        ( 4096 )
#define OSAMP           ( 4 )

/* T2: averaged short windows. */
#define T2_WIN          ( 16384 )
#define T2_AVG          ( 64 )
#define T2_CAP          ( T2_WIN * T2_AVG )

/* T3: one long window per measurement. */
#define T3_WIN          ( 65536 )

/* ========================================================================== */
/*                    Deterministic signal generation                        */
/* ========================================================================== */

typedef struct {
    uint32_t rng;          /* xorshift32 state */
    float    b[7];         /* Voss-McCartney pink noise state */
    uint32_t counter;
    float    pinkAmp;
    float    sineAmp;
    double   sineFreq;
    double   sweepF0;
    double   sweepF1;
    double   sweepPeriod;
    double   sweepPhase;
} GenCtx;

static uint32_t xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static float white(GenCtx* g)
{
    uint32_t x = xorshift32(&g->rng);
    /* 24-bit value mapped to [-1, 1) */
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static float pink(GenCtx* g)
{
    float w = white(g);
    uint32_t c;
    unsigned k = 0;

    g->counter++;
    c = g->counter;
    while ((c & 1u) == 0u && k < 7) {
        k++;
        c >>= 1;
    }
    if (k < 7)
        g->b[k] = w;

    {
        float s = 0.0f;
        int i;
        for (i = 0; i < 7; i++)
            s += g->b[i];
        return (s + w) / 8.0f;
    }
}

static GenCtx gen_default(void)
{
    GenCtx g;
    memset(&g, 0, sizeof(g));
    g.rng = 0x12345678u;
    g.pinkAmp = 0.5f;
    return g;
}

static float gen_pink(void* ctx, long t)
{
    GenCtx* g = (GenCtx*)ctx;
    (void)t;
    return g->pinkAmp * pink(g);
}

static float gen_pink_sine(void* ctx, long t)
{
    GenCtx* g = (GenCtx*)ctx;
    double s = sin(2.0 * SAF_PId * g->sineFreq * (double)t / (double)SR);
    return g->pinkAmp * pink(g) + (float)(g->sineAmp * s);
}

static float gen_sine(void* ctx, long t)
{
    GenCtx* g = (GenCtx*)ctx;
    double s = sin(2.0 * SAF_PId * g->sineFreq * (double)t / (double)SR);
    return (float)(g->sineAmp * s);
}

static float gen_sweep(void* ctx, long t)
{
    GenCtx* g = (GenCtx*)ctx;
    double pos = fmod((double)t, g->sweepPeriod) / g->sweepPeriod;
    double f = g->sweepF0 * pow(g->sweepF1 / g->sweepF0, pos);
    double v = sin(g->sweepPhase);

    g->sweepPhase += 2.0 * SAF_PId * f / (double)SR;
    if (g->sweepPhase > 2.0 * SAF_PId)
        g->sweepPhase -= 2.0 * SAF_PId;
    return (float)v;
}

/* ========================================================================== */
/*                    Factor trajectories (target values)                    */
/* ========================================================================== */

typedef struct {
    float f0, f1;
    long  n;
} RampCtx;

typedef struct {
    float base, delta;
    long  period;
} OscCtx;

static float factor_const(long t, void* ctx)
{
    (void)t;
    return *(const float*)ctx;
}

static float factor_ramp(long t, void* ctx)
{
    RampCtx* r = (RampCtx*)ctx;
    if (r->n <= 1)
        return r->f1;
    return r->f0 + (r->f1 - r->f0) * (float)t / (float)(r->n - 1);
}

static float factor_osc(long t, void* ctx)
{
    OscCtx* o = (OscCtx*)ctx;
    return o->base + (((t / o->period) % 2) ? o->delta : -o->delta);
}

/* ========================================================================== */
/*                              Engine wrapper                               */
/* ========================================================================== */

typedef struct {
    void* h;
    float in[FRAME_SIZE];
    float out[FRAME_SIZE];
} Engine;

static int engine_open(Engine* e, float factor, double tauSec, int binInterp)
{
    e->h = NULL;
    sparta_pitchShift_create(&e->h, 1, FFT_SIZE, OSAMP, (float)SR);
    if (e->h == NULL)
        return 0;
    sparta_pitchShift_setSmoothingTimeSec(e->h, tauSec);
    sparta_pitchShift_setBinAxisInterpolation(e->h, binInterp);
    sparta_pitchShift_resetFactor(e->h, factor);
    return 1;
}

static void engine_close(Engine* e)
{
    sparta_pitchShift_destroy(&e->h);
}

typedef struct {
    float* bufA;
    long   startA;
    long   lenA;
    float* bufB;
    long   startB;
    long   lenB;
    float* bufC;
    long   startC;
    long   lenC;
} Capture;

static void render(Engine* e,
                   long nSamples,
                   float (*factorFn)(long, void*),
                   void* factorCtx,
                   float (*genFn)(void*, long),
                   void* genCtx,
                   Capture* cap)
{
    long t = 0;

    while (t < nSamples) {
        long remain = nSamples - t;
        int n = (remain < FRAME_SIZE) ? (int)remain : FRAME_SIZE;
        float f = factorFn(t, factorCtx);
        int i;

        for (i = 0; i < n; i++)
            e->in[i] = genFn(genCtx, t + i);

        sparta_pitchShift_apply(e->h, f, n, e->in, e->out);

        for (i = 0; i < n; i++) {
            long p = t + i;
            if (cap != NULL) {
                if (cap->bufA != NULL && p >= cap->startA
                        && p < cap->startA + cap->lenA)
                    cap->bufA[p - cap->startA] = e->out[i];
                if (cap->bufB != NULL && p >= cap->startB
                        && p < cap->startB + cap->lenB)
                    cap->bufB[p - cap->startB] = e->out[i];
                if (cap->bufC != NULL && p >= cap->startC
                        && p < cap->startC + cap->lenC)
                    cap->bufC[p - cap->startC] = e->out[i];
            }
        }
        t += n;
    }
}

/* ========================================================================== */
/*                          Spectral analysis helpers                        */
/* ========================================================================== */

typedef struct {
    void*          hFFT;
    float_complex* td;
    float_complex* fd;
    float*         mag;
    int            n;
} Analyser;

static int analyser_init(Analyser* a, int n)
{
    a->hFFT = NULL;
    a->n = n;
    pl_fft_create(&a->hFFT, n);
    a->td = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->fd = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->mag = (float*)calloc((size_t)(n / 2 + 1), sizeof(float));
    return a->hFFT != NULL && a->td != NULL && a->fd != NULL && a->mag != NULL;
}

static void analyser_free(Analyser* a)
{
    pl_fft_destroy(&a->hFFT);
    free(a->td);
    free(a->fd);
    free(a->mag);
}

static void analyser_run(Analyser* a, const float* x)
{
    int n = a->n;
    int i, k;

    for (i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2.0 * SAF_PId * (double)i / (double)(n - 1));
        a->td[i] = cmplxf((float)((double)x[i] * w), 0.0f);
    }
    pl_fft_forward(a->hFFT, a->td, a->fd);

    for (k = 0; k <= n / 2; k++) {
        float re = crealf(a->fd[k]);
        float im = cimagf(a->fd[k]);
        a->mag[k] = sqrtf(re * re + im * im);
    }
}

static double mag_rms_db(const double* mag, int n)
{
    double s = 0.0;
    int k, cnt = 0;

    for (k = 1; k < n / 2; k++) {
        s += mag[k] * mag[k];
        cnt++;
    }
    return 20.0 * log10(sqrt(s / (double)cnt) + 1e-30);
}

static double mag_band_db(const double* mag, int n, double fLo, double fHi)
{
    int k0 = (int)ceil(fLo * (double)n / (double)SR);
    int k1 = (int)floor(fHi * (double)n / (double)SR);
    double s = 0.0;
    int k;

    if (k0 < 1)
        k0 = 1;
    if (k1 > n / 2)
        k1 = n / 2;
    for (k = k0; k <= k1; k++)
        s += mag[k] * mag[k];
    return 10.0 * log10(s + 1e-30);
}

static double centroid_hz(const Analyser* a, double fmin, double fmax)
{
    double num = 0.0, den = 0.0;
    int k;

    for (k = 1; k < a->n / 2; k++) {
        double f = (double)k * (double)SR / (double)a->n;
        if (f < fmin || f > fmax)
            continue;
        num += f * (double)a->mag[k];
        den += (double)a->mag[k];
    }
    return (den > 1e-30) ? num / den : 0.0;
}

static double rms_time(const float* x, long n)
{
    double s = 0.0;
    long i;

    for (i = 0; i < n; i++)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)n);
}

static double click_max_ratio(const float* x, long n, long* argmax)
{
    const int W = 256;
    /* Latency is 3072 samples; one full FFT window (4096) is needed for the
       OLA to settle. Start after 8192 samples so the initial fade-in is not
       mistaken for a click. */
    const long start = 8192;
    double maxRatio = 0.0;
    long i;

    if (argmax != NULL)
        *argmax = -1;

    for (i = start; i < n; i++) {
        long a = (i >= W) ? (i - W) : 0;
        double s = 0.0, rms, d, ratio;
        long j;

        d = fabs((double)x[i] - (double)x[i - 1]);
        for (j = a; j <= i; j++)
            s += (double)x[j] * (double)x[j];
        rms = sqrt(s / (double)(i - a + 1));
        if (rms > 1e-9) {
            ratio = d / rms;
            if (ratio > maxRatio) {
                maxRatio = ratio;
                if (argmax != NULL)
                    *argmax = i;
            }
        }
    }
    return maxRatio;
}

static int instantaneous_freq_violations(const float* x, long n)
{
    /* A 2048-sample window at 440 Hz contains only ~19 crossings; one crossing
       of quantisation is already >2 %, which produces false "violations" even
       for a constant factor. 8192 samples (~75 crossings) make the estimate
       meaningful at a 2 % tolerance. */
    const int W = 8192;
    double prev = -1.0;
    int violations = 0;
    long i;

    for (i = 8192; i + W < n; i += W) {
        int crossings = 0;
        double f;
        long j;

        for (j = i + 1; j < i + W; j++)
            if (x[j - 1] <= 0.0f && x[j] > 0.0f)
                crossings++;

        f = (double)crossings * (double)SR / (double)W;
        if (prev > 0.0 && f < prev * 0.98)
            violations++;
        if (f > 0.0)
            prev = f;
    }
    return violations;
}

/* ========================================================================== */
/*                                   Tests                                   */
/* ========================================================================== */

/* T1: phase accumulator must stay bounded over one simulated hour. */
static int test_T1_phase_bound(void)
{
    Engine e;
    GenCtx g = gen_default();
    const long total = 3600L * (long)SR;
    float factor = 1.0f;
    double maxPhase = 0.0;
    long done = 0;
    int ok;

    g.pinkAmp = 0.5f;

    if (!engine_open(&e, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        printf("T1 Phasen-Bound: engine alloc failed ... FAIL\n");
        return 0;
    }

    while (done < total) {
        double v;
        render(&e, (long)SR, factor_const, &factor, gen_pink, &g, NULL);
        v = sparta_pitchShift_debug_maxAbsSumPhase(e.h);
        if (v > maxPhase)
            maxPhase = v;
        done += (long)SR;
    }
    engine_close(&e);

    ok = (maxPhase <= 4.0 * SAF_PId);
    printf("T1 Phasen-Bound: max|gSumPhase|=%.6f rad, Grenze=%.6f rad (4*pi) ... %s\n",
           maxPhase, 4.0 * SAF_PId, ok ? "PASS" : "FAIL");
    return ok;
}

/* T2: spectrum at minute 1 vs. minute 60 (pink noise + 1 kHz sine).
   Averages T2_AVG non-overlapping windows and uses band levels, because a
   single FFT bin of a noise spectrum fluctuates by several dB. A short-term
   measurement (minute 1 vs. minute 2) is reported as a diagnostic: if it is
   on the same order as the long-term difference, the residual is measurement
   noise rather than drift. */
static int test_T2_longterm_spectrum(void)
{
    Engine e;
    GenCtx g = gen_default();
    const long total = 3600L * (long)SR;
    float factor = 1.0f;
    float* bufA;
    float* bufB;
    float* bufC;
    double* avgA;
    double* avgB;
    double* avgC;
    Capture cap = {0};
    Analyser an;
    double rmsA, rmsC;
    double b500A, b500B, b500C, b15kA, b15kB, b15kC;
    double dRms, d500_12, d500_160, d15k_12, d15k_160;
    int i, k, ok;

    g.pinkAmp = 0.10f;
    g.sineAmp = 0.50f;
    g.sineFreq = 1000.0;

    bufA = (float*)calloc((size_t)T2_CAP, sizeof(float));
    bufB = (float*)calloc((size_t)T2_CAP, sizeof(float));
    bufC = (float*)calloc((size_t)T2_CAP, sizeof(float));
    avgA = (double*)calloc((size_t)(T2_WIN / 2 + 1), sizeof(double));
    avgB = (double*)calloc((size_t)(T2_WIN / 2 + 1), sizeof(double));
    avgC = (double*)calloc((size_t)(T2_WIN / 2 + 1), sizeof(double));
    if (bufA == NULL || bufB == NULL || bufC == NULL
            || avgA == NULL || avgB == NULL || avgC == NULL
            || !analyser_init(&an, T2_WIN)) {
        printf("T2 Langzeit-Spektral: alloc failed ... FAIL\n");
        free(bufA); free(bufB); free(bufC);
        free(avgA); free(avgB); free(avgC);
        return 0;
    }

    cap.bufA = bufA;
    cap.startA = 60L * (long)SR;              /* minute 1 */
    cap.lenA = T2_CAP;
    cap.bufB = bufB;
    cap.startB = 120L * (long)SR;             /* minute 2 (short-term diagnostic) */
    cap.lenB = T2_CAP;
    cap.bufC = bufC;
    cap.startC = total - T2_CAP;              /* minute 60 */
    cap.lenC = T2_CAP;

    if (!engine_open(&e, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        printf("T2 Langzeit-Spektral: engine alloc failed ... FAIL\n");
        analyser_free(&an);
        free(bufA); free(bufB); free(bufC);
        free(avgA); free(avgB); free(avgC);
        return 0;
    }

    render(&e, total, factor_const, &factor, gen_pink_sine, &g, &cap);
    engine_close(&e);

    for (i = 0; i < T2_AVG; i++) {
        analyser_run(&an, &bufA[i * T2_WIN]);
        for (k = 0; k <= T2_WIN / 2; k++)
            avgA[k] += (double)an.mag[k];
        analyser_run(&an, &bufB[i * T2_WIN]);
        for (k = 0; k <= T2_WIN / 2; k++)
            avgB[k] += (double)an.mag[k];
        analyser_run(&an, &bufC[i * T2_WIN]);
        for (k = 0; k <= T2_WIN / 2; k++)
            avgC[k] += (double)an.mag[k];
    }
    for (k = 0; k <= T2_WIN / 2; k++) {
        avgA[k] /= (double)T2_AVG;
        avgB[k] /= (double)T2_AVG;
        avgC[k] /= (double)T2_AVG;
    }

    rmsA = mag_rms_db(avgA, T2_WIN);
    rmsC = mag_rms_db(avgC, T2_WIN);
    b500A = mag_band_db(avgA, T2_WIN, 400.0, 600.0);
    b500B = mag_band_db(avgB, T2_WIN, 400.0, 600.0);
    b500C = mag_band_db(avgC, T2_WIN, 400.0, 600.0);
    b15kA = mag_band_db(avgA, T2_WIN, 14000.0, 16000.0);
    b15kB = mag_band_db(avgB, T2_WIN, 14000.0, 16000.0);
    b15kC = mag_band_db(avgC, T2_WIN, 14000.0, 16000.0);

    analyser_free(&an);
    free(bufA); free(bufB); free(bufC);
    free(avgA); free(avgB); free(avgC);

    dRms = fabs(rmsA - rmsC);
    d500_12 = fabs(b500A - b500B);
    d500_160 = fabs(b500A - b500C);
    d15k_12 = fabs(b15kA - b15kB);
    d15k_160 = fabs(b15kA - b15kC);
    ok = (dRms < 0.25) && (d500_160 < 1.0) && (d15k_160 < 1.0);

    printf("T2 Langzeit-Spektral (%d x %d gemittelt): RMS-Diff(1m/60m)=%.4f dB (<0.25), "
           "Band 400-600Hz-Diff=%.4f dB (<1.0), Band 14-16kHz-Diff=%.4f dB (<1.0) ... %s\n",
           T2_AVG, T2_WIN, dRms, d500_160, d15k_160, ok ? "PASS" : "FAIL");
    printf("   Diagnose Kurzzeit (1m vs 2m): 400-600Hz=%.4f dB, 14-16kHz=%.4f dB\n",
           d500_12, d15k_12);
    return ok;
}

/* Diagnostic: is the 15 kHz long-term drift also present for a pure tone?
   If a 15 kHz sine is stable, the drift seen with pink noise is a
   phase-coherence effect of the noisy high-frequency bins, not a general
   high-frequency gain drift. */
static void diagnose_T2_tone_15k(void)
{
    Engine e;
    GenCtx g = gen_default();
    const long total = 3600L * (long)SR;
    float factor = 1.0f;
    float* bufA;
    float* bufC;
    double* avgA;
    double* avgC;
    Capture cap = {0};
    Analyser an;
    double bA, bC;
    int i, k;

    g.pinkAmp = 0.0f;
    g.sineAmp = 0.5f;
    g.sineFreq = 15000.0;

    bufA = (float*)calloc((size_t)T2_CAP, sizeof(float));
    bufC = (float*)calloc((size_t)T2_CAP, sizeof(float));
    avgA = (double*)calloc((size_t)(T2_WIN / 2 + 1), sizeof(double));
    avgC = (double*)calloc((size_t)(T2_WIN / 2 + 1), sizeof(double));
    if (bufA == NULL || bufC == NULL || avgA == NULL || avgC == NULL
            || !analyser_init(&an, T2_WIN)) {
        printf("   Diagnose 15-kHz-Sinus: alloc failed\n");
        free(bufA); free(bufC); free(avgA); free(avgC);
        return;
    }

    cap.bufA = bufA;
    cap.startA = 60L * (long)SR;
    cap.lenA = T2_CAP;
    cap.bufC = bufC;
    cap.startC = total - T2_CAP;
    cap.lenC = T2_CAP;

    if (!engine_open(&e, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        printf("   Diagnose 15-kHz-Sinus: engine alloc failed\n");
        analyser_free(&an);
        free(bufA); free(bufC); free(avgA); free(avgC);
        return;
    }

    render(&e, total, factor_const, &factor, gen_sine, &g, &cap);
    engine_close(&e);

    for (i = 0; i < T2_AVG; i++) {
        analyser_run(&an, &bufA[i * T2_WIN]);
        for (k = 0; k <= T2_WIN / 2; k++)
            avgA[k] += (double)an.mag[k];
        analyser_run(&an, &bufC[i * T2_WIN]);
        for (k = 0; k <= T2_WIN / 2; k++)
            avgC[k] += (double)an.mag[k];
    }
    for (k = 0; k <= T2_WIN / 2; k++) {
        avgA[k] /= (double)T2_AVG;
        avgC[k] /= (double)T2_AVG;
    }

    bA = mag_band_db(avgA, T2_WIN, 14000.0, 16000.0);
    bC = mag_band_db(avgC, T2_WIN, 14000.0, 16000.0);

    analyser_free(&an);
    free(bufA); free(bufC); free(avgA); free(avgC);

    printf("   Diagnose 15-kHz-Sinus (1m vs 60m): Band-Diff=%.4f dB\n", fabs(bA - bC));
}

/* T3: periodic sweep, spectral centroid at minute 1 vs. minute 30. */
static int test_T3_sweep_centroid(void)
{
    Engine e;
    GenCtx g = gen_default();
    const long total = 1800L * (long)SR;      /* 30 min */
    const long period = 60L * (long)SR;       /* sweep period = 60 s */
    float factor = 1.0f;
    float* bufA;
    float* bufB;
    Capture cap = {0};
    Analyser an;
    double cA, cB, drift;
    int ok;

    g.pinkAmp = 0.0f;
    g.sineAmp = 0.0f;
    g.sweepF0 = 100.0;
    g.sweepF1 = 10000.0;
    g.sweepPeriod = (double)period / (double)SR;
    g.sweepPhase = 0.0;

    bufA = (float*)calloc((size_t)T3_WIN, sizeof(float));
    bufB = (float*)calloc((size_t)T3_WIN, sizeof(float));
    if (bufA == NULL || bufB == NULL || !analyser_init(&an, T3_WIN)) {
        printf("T3 Sweep-Zentroid: alloc failed ... FAIL\n");
        free(bufA);
        free(bufB);
        return 0;
    }

    cap.bufA = bufA;
    cap.startA = 60L * (long)SR;              /* minute 1: sweep phase 0 */
    cap.lenA = T3_WIN;
    cap.bufB = bufB;
    cap.startB = total - T3_WIN;              /* minute 30: sweep phase 0 (30 periods) */
    cap.lenB = T3_WIN;

    if (!engine_open(&e, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        printf("T3 Sweep-Zentroid: engine alloc failed ... FAIL\n");
        analyser_free(&an);
        free(bufA);
        free(bufB);
        return 0;
    }

    /* Single render call so that gen_sweep sees the absolute sample index. */
    render(&e, total, factor_const, &factor, gen_sweep, &g, &cap);
    engine_close(&e);

    analyser_run(&an, bufA);
    cA = centroid_hz(&an, 50.0, 12000.0);
    analyser_run(&an, bufB);
    cB = centroid_hz(&an, 50.0, 12000.0);
    analyser_free(&an);
    free(bufA);
    free(bufB);

    drift = (cA > 1e-9) ? fabs(cB - cA) / cA * 100.0 : 100.0;
    ok = (drift < 2.0);

    printf("T3 Sweep-Zentroid: Anfang=%.2f Hz, Ende=%.2f Hz, Drift=%.3f %% (<2.0) ... %s\n",
           cA, cB, drift, ok ? "PASS" : "FAIL");
    return ok;
}

static void run_glide(double tauSec, int binInterp, float f0, float f1,
                      float* out, long total)
{
    Engine e;
    GenCtx g = gen_default();
    RampCtx r;
    Capture cap = {0};

    g.pinkAmp = 0.0f;
    g.sineAmp = 0.5f;
    g.sineFreq = 440.0;

    r.f0 = f0;
    r.f1 = f1;
    r.n = total;

    if (!engine_open(&e, f0, tauSec, binInterp)) {
        memset(out, 0, (size_t)total * sizeof(float));
        return;
    }

    cap.bufA = out;
    cap.startA = 0;
    cap.lenA = total;

    render(&e, total, factor_ramp, &r, gen_sine, &g, &cap);
    engine_close(&e);
}

/* T4: 1.0 -> +7 semitones in 2 s; click detector and monotonic frequency.
   The default configuration (smoothing ON, bin-axis interpolation ON) is the
   pass/fail criterion; the other variants isolate the source of any click. */
static int test_T4_glide_click(void)
{
    const long total = 2L * (long)SR;
    const float target = (float)pow(2.0, 7.0 / 12.0);
    float* buf = (float*)calloc((size_t)total, sizeof(float));
    double rDef, rNoInterp, rNoSmooth, rNeither, rBase;
    int vDef, vNoInterp, vNoSmooth, vNeither, vBase;
    long iDef, iNoInterp, iNoSmooth, iNeither, iBase;
    int ok;

    if (buf == NULL) {
        printf("T4 Glide-Click: alloc failed ... FAIL\n");
        return 0;
    }

    /* Default: smoothing ON, bin-axis interpolation ON */
    run_glide(SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1, 1.0f, target, buf, total);
    rDef = click_max_ratio(buf, total, &iDef);
    vDef = instantaneous_freq_violations(buf, total);

    /* Smoothing ON, bin-axis interpolation OFF */
    run_glide(SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 0, 1.0f, target, buf, total);
    rNoInterp = click_max_ratio(buf, total, &iNoInterp);
    vNoInterp = instantaneous_freq_violations(buf, total);

    /* Smoothing OFF, bin-axis interpolation ON */
    run_glide(0.0, 1, 1.0f, target, buf, total);
    rNoSmooth = click_max_ratio(buf, total, &iNoSmooth);
    vNoSmooth = instantaneous_freq_violations(buf, total);

    /* Smoothing OFF, bin-axis interpolation OFF */
    run_glide(0.0, 0, 1.0f, target, buf, total);
    rNeither = click_max_ratio(buf, total, &iNeither);
    vNeither = instantaneous_freq_violations(buf, total);

    /* Baseline: constant factor 1.0, no glide */
    run_glide(SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1, 1.0f, 1.0f, buf, total);
    rBase = click_max_ratio(buf, total, &iBase);
    vBase = instantaneous_freq_violations(buf, total);

    ok = (rDef < 0.5) && (vDef == 0);

    printf("T4 Glide-Click: Default (Smoothing AN, BinInterp AN): maxRatio=%.4f (<0.5) @ %ld, "
           "Verletzungen=%d ... %s\n", rDef, iDef, vDef, ok ? "PASS" : "FAIL");
    printf("   Diagnose Smoothing AN/BinInterp AUS: maxRatio=%.4f @ %ld, Verletzungen=%d\n",
           rNoInterp, iNoInterp, vNoInterp);
    printf("   Diagnose Smoothing AUS/BinInterp AN: maxRatio=%.4f @ %ld, Verletzungen=%d\n",
           rNoSmooth, iNoSmooth, vNoSmooth);
    printf("   Diagnose Smoothing AUS/BinInterp AUS: maxRatio=%.4f @ %ld, Verletzungen=%d\n",
           rNeither, iNeither, vNeither);
    printf("   Diagnose konstanter Faktor 1.0 (Baseline): maxRatio=%.4f @ %ld, Verletzungen=%d\n",
           rBase, iBase, vBase);

    free(buf);
    return ok;
}

/* Accumulates the sum of squares of each 1 s block. */
static int run_t5(float (*factorFn)(long, void*), void* fctx, double* sumSqOut)
{
    const int seconds = 600;
    Engine e;
    GenCtx g = gen_default();
    float* secBuf;
    int s;

    g.pinkAmp = 0.5f;

    secBuf = (float*)malloc((size_t)SR * sizeof(float));
    if (secBuf == NULL || !engine_open(&e, 1.0f, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        free(secBuf);
        return 0;
    }

    for (s = 0; s < seconds; s++) {
        Capture cap = {0};
        double sum = 0.0;
        long i;

        cap.bufA = secBuf;
        cap.startA = 0;
        cap.lenA = (long)SR;

        render(&e, (long)SR, factorFn, fctx, gen_pink, &g, &cap);
        for (i = 0; i < (long)SR; i++)
            sum += (double)secBuf[i] * (double)secBuf[i];
        sumSqOut[s] = sum;
    }
    engine_close(&e);
    free(secBuf);
    return 1;
}

static double max_dev_db(const double* sumSq, int seconds, int win, double* meanOut)
{
    double mean = 0.0, maxDev = 0.0;
    int s, j, cnt = 0;
    const int half = win / 2;

    for (s = 2 + half; s < seconds - half; s++) {
        double sum = 0.0;
        int n = 0;
        for (j = s - half; j <= s + half; j++) {
            sum += sumSq[j];
            n++;
        }
        mean += 10.0 * log10(sum / ((double)n * (double)SR) + 1e-30);
        cnt++;
    }
    mean /= (double)cnt;

    for (s = 2 + half; s < seconds - half; s++) {
        double sum = 0.0;
        int n = 0;
        for (j = s - half; j <= s + half; j++) {
            sum += sumSq[j];
            n++;
        }
        {
            double db = 10.0 * log10(sum / ((double)n * (double)SR) + 1e-30);
            double d = fabs(db - mean);
            if (d > maxDev)
                maxDev = d;
        }
    }
    *meanOut = mean;
    return maxDev;
}

static double rms_at_factor(float factor, long nSamples)
{
    Engine e;
    GenCtx g = gen_default();
    float* buf;
    Capture cap = {0};
    double r;

    g.pinkAmp = 0.5f;
    buf = (float*)malloc((size_t)nSamples * sizeof(float));
    if (buf == NULL || !engine_open(&e, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        free(buf);
        return 0.0;
    }
    cap.bufA = buf;
    cap.startA = 0;
    cap.lenA = nSamples;
    render(&e, nSamples, factor_const, &factor, gen_pink, &g, &cap);
    engine_close(&e);
    r = rms_time(buf + 8192, nSamples - 8192);
    free(buf);
    return r;
}

/* T5: +/-0.01 factor changes every 100 ms for 10 min; output RMS stable.
   The 5 s window is the long-term level criterion; the 1 s window and the
   constant-factor run are diagnostics for the short-term noise spread. */
static int test_T5_automation(void)
{
    OscCtx o;
    float constFactor = 1.0f;
    double sumSqAuto[600], sumSqConst[600];
    double meanAuto1, meanAuto5, meanConst1, meanConst5;
    double devAuto1, devAuto5, devConst1, devConst5;
    double rLo, rHi, factorDeltaDb;
    int ok;

    o.base = 1.0f;
    o.delta = 0.01f;
    o.period = 4800;                          /* 100 ms */

    if (!run_t5(factor_osc, &o, sumSqAuto)
            || !run_t5(factor_const, &constFactor, sumSqConst)) {
        printf("T5 Dauer-Automation: alloc failed ... FAIL\n");
        return 0;
    }

    devAuto1 = max_dev_db(sumSqAuto, 600, 1, &meanAuto1);
    devAuto5 = max_dev_db(sumSqAuto, 600, 5, &meanAuto5);
    devConst1 = max_dev_db(sumSqConst, 600, 1, &meanConst1);
    devConst5 = max_dev_db(sumSqConst, 600, 5, &meanConst5);

    /* Diagnostic: is the level itself dependent on the factor? */
    rLo = rms_at_factor(0.99f, 10L * (long)SR);
    rHi = rms_at_factor(1.01f, 10L * (long)SR);
    factorDeltaDb = (rLo > 1e-30 && rHi > 1e-30)
        ? 20.0 * log10(rHi / rLo) : 0.0;

    ok = (devAuto5 < 0.5);
    printf("T5 Dauer-Automation: max Pegelabweichung (5-s-Fenster)=%.4f dB (<0.5), "
           "Mittel=%.2f dB ... %s\n", devAuto5, meanAuto5, ok ? "PASS" : "FAIL");
    printf("   Diagnose 1-s-Fenster: Automation=%.4f dB, konstanter Faktor=%.4f dB\n",
           devAuto1, devConst1);
    printf("   Diagnose 5-s-Fenster konstanter Faktor=%.4f dB\n", devConst5);
    printf("   Diagnose Pegel(Faktor 1.01) - Pegel(0.99) = %.4f dB\n", factorDeltaDb);
    return ok;
}

/* T7: identical input processed twice must yield bit-identical output. */
static int test_T7_determinism(void)
{
    const long total = 10L * (long)SR;
    float* out1 = (float*)calloc((size_t)total, sizeof(float));
    float* out2 = (float*)calloc((size_t)total, sizeof(float));
    GenCtx g0 = gen_default();
    GenCtx g1, g2;
    Engine e1, e2;
    Capture c1 = {0}, c2 = {0};
    float factor = 1.2f;
    int ok;

    if (out1 == NULL || out2 == NULL) {
        printf("T7 Determinismus: alloc failed ... FAIL\n");
        free(out1);
        free(out2);
        return 0;
    }

    g0.pinkAmp = 0.5f;
    g1 = g0;
    g2 = g0;

    if (!engine_open(&e1, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)
            || !engine_open(&e2, factor, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC, 1)) {
        printf("T7 Determinismus: engine alloc failed ... FAIL\n");
        free(out1);
        free(out2);
        return 0;
    }

    c1.bufA = out1; c1.startA = 0; c1.lenA = total;
    c2.bufA = out2; c2.startA = 0; c2.lenA = total;

    render(&e1, total, factor_const, &factor, gen_pink, &g1, &c1);
    render(&e2, total, factor_const, &factor, gen_pink, &g2, &c2);

    engine_close(&e1);
    engine_close(&e2);

    ok = (memcmp(out1, out2, (size_t)total * sizeof(float)) == 0);
    printf("T7 Determinismus: bit-identische Ausgabe=%s ... %s\n",
           ok ? "ja" : "nein", ok ? "PASS" : "FAIL");

    free(out1);
    free(out2);
    return ok;
}

int main(void)
{
    int failures = 0;

    printf("sparta_pitchShifter stability tests (SR=%d, N=%d, osamp=%d, frame=%d)\n",
           SR, FFT_SIZE, OSAMP, FRAME_SIZE);
    fflush(stdout);

    failures += !test_T1_phase_bound();
    fflush(stdout);
    failures += !test_T2_longterm_spectrum();
    diagnose_T2_tone_15k();
    fflush(stdout);
    failures += !test_T3_sweep_centroid();
    fflush(stdout);
    failures += !test_T4_glide_click();
    fflush(stdout);
    failures += !test_T5_automation();
    fflush(stdout);
    failures += !test_T7_determinism();
    fflush(stdout);

    printf("SUMMARY: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
