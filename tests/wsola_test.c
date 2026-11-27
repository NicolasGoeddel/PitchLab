/*
 * PitchLab - Standalone Unit Tests for WSOLA (W1..W6)
 *
 * Pure C11, synthetic, deterministic, RT-Guard verified.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_wsola.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"

#define W_PI ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-4s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
    if (!cond)
        g_fail++;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static void synth_harmonic(float* dst, int n, double sr, double f0,
                           double amp, int maxHarm)
{
    int i, h;
    double pk = 0.0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h <= maxHarm && h * f0 < 0.40 * sr; ++h) {
        const double fh = (double)h * f0;
        const double w = 1.0 / pow((double)h, 0.70);
        const double ph = 0.31 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * W_PI * fh * (double)i / sr + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk) pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static double dominant_freq_hz(const float* x, int start, int len, double sr,
                               double fLo, double fHi)
{
    const int N = 65536;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    double binHz = sr / (double)N;
    double bestP = -1.0, bestF = 0.0;
    int i, k, cnt = (len < N) ? len : N;

    for (i = 0; i < cnt; ++i) {
        double w = 0.5 - 0.5 * cos(2.0 * W_PI * (double)i / (double)(cnt - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        double hz = (double)k * binHz;
        if (hz >= fLo && hz <= fHi) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            double p = re * re + im * im;
            if (p > bestP) { bestP = p; bestF = hz; }
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return bestF;
}

static double peak_near_hz_db(const float* x, int start, int len, double sr,
                              double targetHz, double tolHz)
{
    const int N = 32768;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    double binHz = sr / (double)N;
    double bestP = 0.0;
    int i, k, cnt = (len < N) ? len : N;

    for (i = 0; i < cnt; ++i) {
        double w = 0.5 - 0.5 * cos(2.0 * W_PI * (double)i / (double)(cnt - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        double hz = (double)k * binHz;
        if (fabs(hz - targetHz) <= tolHz) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            double p = re * re + im * im;
            if (p > bestP) bestP = p;
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return 10.0 * log10(bestP + 1e-30);
}

static double rms_slice(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (b <= a) return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

/* W1: Factor 1.0 transparency & exact nominal latency across 44.1/48/96 kHz */
static void test_w1_transparency_and_latency(void)
{
    const double srs[3] = { 44100.0, 48000.0, 96000.0 };
    int r;

    for (r = 0; r < 3; ++r) {
        const double sr = srs[r];
        const int blk = 128;
        const int N = (int)sr;
        const int impAt = (int)(0.10 * sr);
        int nomLat = pl_wsola_nominal_latency(sr);
        PL_WsolaVoice* v = pl_wsola_voice_create(1, sr, blk);
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        int pos, i, bestIdx = -1;
        double bestVal = -1.0;
        char msg[160];

        /* 1. Impulse latency check */
        in[impAt] = 0.8f;
        pl_wsola_voice_reset_factor(v, 1.0f);
        for (pos = 0; pos + blk <= N; pos += blk) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_wsola_voice_process(v, pin, pout, 1, blk);
        }
        for (i = impAt; i < N; ++i) {
            double a = fabs((double)out[i]);
            if (a > bestVal) { bestVal = a; bestIdx = i; }
        }
        snprintf(msg, sizeof(msg), "sr=%.0f impulse delta=%d (nomLat=%d)",
                 sr, bestIdx - impAt, nomLat);
        check(abs((bestIdx - impAt) - nomLat) <= 1 && bestVal > 0.7, "W1a", msg);

        /* 2. Factor 1.0 transparency on harmonic tone */
        pl_wsola_voice_reset(v);
        pl_wsola_voice_reset_factor(v, 1.0f);
        synth_harmonic(in, N, sr, 220.0, 0.5, 16);
        memset(out, 0, (size_t)N * sizeof(float));
        for (pos = 0; pos + blk <= N; pos += blk) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_wsola_voice_process(v, pin, pout, 1, blk);
        }
        {
            double diffSq = 0.0, refSq = 0.0;
            int start = (int)(0.25 * sr);
            for (i = start; i + blk < N; ++i) {
                double d = (double)out[i] - (double)in[i - nomLat];
                diffSq += d * d;
                refSq  += (double)in[i - nomLat] * (double)in[i - nomLat];
            }
            double diffDb = 10.0 * log10((diffSq + 1e-30) / (refSq + 1e-30));
            snprintf(msg, sizeof(msg), "sr=%.0f factor=1.0 diff=%.1f dB (<= -50 dB)",
                     sr, diffDb);
            check(diffDb <= -50.0, "W1b", msg);
        }

        pl_wsola_voice_destroy(&v);
        free(in);
        free(out);
    }
}

/* W2: Pitch accuracy across 0.5x..16.0x on 150 Hz vocal and 30.9 Hz (B0) bass */
static void test_w2_pitch_accuracy(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    const int N = 48000 * 2;
    const float factors[5] = { 0.5f, 1.5f, 2.0f, 4.0f, 16.0f };
    const double baseF0s[2] = { 150.0, 30.868 };
    int b, fi;

    for (b = 0; b < 2; ++b) {
        double f0 = baseF0s[b];
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        synth_harmonic(in, N, sr, f0, 0.4, 20);

        for (fi = 0; fi < 5; ++fi) {
            float fac = factors[fi];
            double tgt = f0 * (double)fac;
            PL_WsolaVoice* v = pl_wsola_voice_create(1, sr, blk);
            int pos, lat = pl_wsola_voice_latency(v);
            double det, errPct;
            char msg[160];

            pl_wsola_voice_reset_factor(v, fac);
            pl_wsola_voice_set_factor(v, fac);
            for (pos = 0; pos + blk <= N; pos += blk) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                pl_wsola_voice_process(v, pin, pout, 1, blk);
            }
            det = dominant_freq_hz(out, 24000 + lat, N - 24000 - lat, sr,
                                   tgt * 0.7, tgt * 1.4);
            errPct = 100.0 * fabs(det - tgt) / tgt;
            snprintf(msg, sizeof(msg), "f0=%.1f x%.2f -> tgt=%.1f det=%.1f (err=%.2f%%)",
                     f0, (double)fac, tgt, det, errPct);
            check(all_finite(out, N) && errPct <= 1.5, "W2", msg);
            pl_wsola_voice_destroy(&v);
        }
        free(in);
        free(out);
    }
}

/* W3: Inter-harmonic noise floor on +12 st vocal (150 Hz -> 300 Hz) */
static void test_w3_interharmonic_floor(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    const int N = 48000 * 2;
    const int fftN = 32768;
    const int half = fftN / 2;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_WsolaVoice* v = pl_wsola_voice_create(1, sr, blk);
    int pos, i, k, lat = pl_wsola_voice_latency(v);

    synth_harmonic(in, N, sr, 150.0, 0.4, 20);
    pl_wsola_voice_reset_factor(v, 2.0f);
    pl_wsola_voice_set_factor(v, 2.0f);
    for (pos = 0; pos + blk <= N; pos += blk) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_wsola_voice_process(v, pin, pout, 1, blk);
    }

    {
        void* fft = NULL;
        float* td = (float*)calloc((size_t)fftN, sizeof(float));
        float_complex* fd = (float_complex*)calloc((size_t)(half + 1), sizeof(float_complex));
        double* powBin = (double*)calloc((size_t)(half + 1), sizeof(double));
        double binHz = sr / (double)fftN;
        double harmSum = 0.0, interSum = 0.0;
        int nH = 0, nI = 0;
        int start = 24000 + lat;

        for (i = 0; i < fftN && start + i < N; ++i) {
            double w = 0.5 - 0.5 * cos(2.0 * W_PI * (double)i / (double)(fftN - 1));
            td[i] = (float)((double)out[start + i] * w);
        }
        pl_rfft_create(&fft, fftN);
        pl_rfft_forward(fft, td, fd);
        for (k = 0; k <= half; ++k) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            powBin[k] = re * re + im * im;
        }
        for (k = 1; k <= 10; ++k) {
            int ch = (int)(k * 300.0 / binHz + 0.5);
            int ci = (int)((k + 0.5) * 300.0 / binHz + 0.5);
            double pk = 0.0, isum = 0.0;
            int j, ni = 0;
            for (j = ch - 3; j <= ch + 3; ++j)
                if (j >= 1 && j <= half && powBin[j] > pk) pk = powBin[j];
            harmSum += pk;
            nH++;
            for (j = ci - 4; j <= ci + 4; ++j)
                if (j >= 1 && j <= half) { isum += powBin[j]; ni++; }
            if (ni > 0) { interSum += isum / ni; nI++; }
        }
        if (nH > 0) harmSum /= nH;
        if (nI > 0) interSum /= nI;
        {
            double floorDb = 10.0 * log10((interSum + 1e-30) / (harmSum + 1e-30));
            char msg[128];
            snprintf(msg, sizeof(msg), "150Hz +12st inter-harmonic floor=%.1f dB (<= -35 dB)", floorDb);
            check(all_finite(out, N) && floorDb <= -35.0, "W3", msg);
        }
        pl_rfft_destroy(&fft);
        free(td); free(fd); free(powBin);
    }

    pl_wsola_voice_destroy(&v);
    free(in);
    free(out);
}

/* W4: Polyphonic chord (A2 + C#3 + E3 triad, +7 st) */
static void test_w4_polyphonic_chord(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    const int N = 48000 * 2;
    const double notesIn[3] = { 110.0, 138.591, 164.814 };
    const float fac = (float)pow(2.0, 7.0 / 12.0);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_WsolaVoice* v = pl_wsola_voice_create(1, sr, blk);
    int i, n, h, pos, lat = pl_wsola_voice_latency(v);

    for (n = 0; n < 3; ++n) {
        for (h = 1; h <= 6; ++h) {
            double fh = notesIn[n] * (double)h;
            double w = 0.12 / (double)h;
            for (i = 0; i < N; ++i)
                in[i] += (float)(w * sin(2.0 * W_PI * fh * (double)i / sr + 0.2 * n));
        }
    }

    pl_wsola_voice_reset_factor(v, fac);
    pl_wsola_voice_set_factor(v, fac);
    for (pos = 0; pos + blk <= N; pos += blk) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_wsola_voice_process(v, pin, pout, 1, blk);
    }

    {
        double f0 = peak_near_hz_db(out, 24000 + lat, 32768, sr, notesIn[0] * fac, 6.0);
        double f1 = peak_near_hz_db(out, 24000 + lat, 32768, sr, notesIn[1] * fac, 6.0);
        double f2 = peak_near_hz_db(out, 24000 + lat, 32768, sr, notesIn[2] * fac, 6.0);
        double bg = peak_near_hz_db(out, 24000 + lat, 32768, sr, 185.0, 5.0);
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "chord peaks %.1f / %.1f / %.1f dB vs mid-gap %.1f dB",
                 f0, f1, f2, bg);
        check(f0 > bg + 15.0 && f1 > bg + 15.0 && f2 > bg + 15.0, "W4", msg);
    }

    pl_wsola_voice_destroy(&v);
    free(in);
    free(out);
}

/* W5: Anti-aliasing stopband rejection at factor = 4.0 (10 kHz vs 1 kHz) */
static void test_w5_antialiasing(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    const int N = 48000;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_WsolaVoice* v = pl_wsola_voice_create(1, sr, blk);
    int i, pos, lat = pl_wsola_voice_latency(v);
    double rms1k, rms10k, rejDb;
    char msg[128];

    /* 1 kHz passband */
    for (i = 0; i < N; ++i)
        in[i] = 0.4f * (float)sin(2.0 * W_PI * 1000.0 * (double)i / sr);
    pl_wsola_voice_reset_factor(v, 4.0f);
    pl_wsola_voice_set_factor(v, 4.0f);
    for (pos = 0; pos + blk <= N; pos += blk) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_wsola_voice_process(v, pin, pout, 1, blk);
    }
    rms1k = rms_slice(out, 12000 + lat, N);

    /* 10 kHz stopband */
    pl_wsola_voice_reset(v);
    pl_wsola_voice_reset_factor(v, 4.0f);
    pl_wsola_voice_set_factor(v, 4.0f);
    for (i = 0; i < N; ++i)
        in[i] = 0.4f * (float)sin(2.0 * W_PI * 10000.0 * (double)i / sr);
    for (pos = 0; pos + blk <= N; pos += blk) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_wsola_voice_process(v, pin, pout, 1, blk);
    }
    rms10k = rms_slice(out, 12000 + lat, N);

    rejDb = 20.0 * log10((rms1k + 1e-12) / (rms10k + 1e-12));
    snprintf(msg, sizeof(msg), "factor=4.0 AA rejection 10kHz vs 1kHz = %.1f dB (>= 25 dB)", rejDb);
    check(rejDb >= 25.0, "W5", msg);

    pl_wsola_voice_destroy(&v);
    free(in);
    free(out);
}

/* W6: glideMs, reset_factor (snap), and RT-Guard = 0 violations */
static void test_w6_glide_snap_rt(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    PL_WsolaVoice* v = pl_wsola_voice_create(2, sr, blk);
    float inL[128], inR[128], outL[128], outR[128];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    int i;
    float midFac, snapFac;
    int viol;
    char msg[160];

    for (i = 0; i < blk; ++i) {
        inL[i] = 0.25f * (float)sin(2.0 * W_PI * 220.0 * (double)i / sr);
        inR[i] = inL[i];
    }

    pl_wsola_voice_set_glide_ms(v, 80.0f);
    pl_wsola_voice_reset_factor(v, 1.0f);
    pl_wsola_voice_process(v, pin, pout, 2, blk);

    pl_rt_guard_reset();
    pl_rt_guard_enter("wsola W6");

    pl_wsola_voice_set_factor(v, 2.0f);
    for (i = 0; i < 15; ++i) /* ~40 ms */
        pl_wsola_voice_process(v, pin, pout, 2, blk);
    midFac = pl_wsola_voice_smoothed_factor(v);

    pl_wsola_voice_reset_factor(v, 1.5f);
    snapFac = pl_wsola_voice_smoothed_factor(v);
    pl_wsola_voice_process(v, pin, pout, 2, blk);

    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    snprintf(msg, sizeof(msg),
             "glide mid=%.3f (between 1.0..2.0), snap=%.3f, rt_viol=%d",
             midFac, snapFac, viol);
    check(midFac > 1.15f && midFac < 1.85f && fabsf(snapFac - 1.5f) < 1e-4f
          && viol == 0, "W6", msg);

    pl_wsola_voice_destroy(&v);
}

int main(void)
{
    printf("=== WSOLA Unit Tests (W1..W6) ===\n");
    test_w1_transparency_and_latency();
    test_w2_pitch_accuracy();
    test_w3_interharmonic_floor();
    test_w4_polyphonic_chord();
    test_w5_antialiasing();
    test_w6_glide_snap_rt();
    printf("=== Result: %d failures ===\n", g_fail);
    return g_fail ? 1 : 0;
}
