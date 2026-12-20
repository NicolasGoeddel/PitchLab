/*
 * PitchLab - WP-103: Cepstrum LPC unit & integration tests (CL1..CL6).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_lpc.h"
#include "pl_fft.h"
#include "pl_voice_pool.h"
#include "support/pl_rt_guard.h"

#define PI 3.14159265358979323846
#define SR 48000.0
#define BLK 256

static int g_fails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        g_fails++; \
    } \
} while (0)

typedef struct {
    double b0, b1, b2, a1, a2, z1, z2;
} Bq;

static void bq_bandpass(Bq* b, double sr, double f0, double bwHz)
{
    double r = exp(-PI * bwHz / sr);
    double w0 = 2.0 * PI * f0 / sr;
    memset(b, 0, sizeof(*b));
    b->b0 = (1.0 - r * r) * 0.5;
    b->b1 = 0.0;
    b->b2 = -b->b0;
    b->a1 = -2.0 * r * cos(w0);
    b->a2 = r * r;
}

static double bq_tick(Bq* b, double x)
{
    double y = b->b0 * x + b->z1;
    b->z1 = b->b1 * x - b->a1 * y + b->z2;
    b->z2 = b->b2 * x - b->a2 * y;
    return y;
}

/* Synthesize a realistic 330 Hz vocal tone with strong F1 (450 Hz) + F2 (2300 Hz)
 * and a deep natural valley around 3.2-4.2 kHz (like sustained chest/head E4). */
static void synth_vowel_e4(float* buf, int n, double f0Start, double f0End)
{
    Bq f1, f2, f3;
    double ph = 0.0;
    int i;
    bq_bandpass(&f1, SR, 450.0, 90.0);
    bq_bandpass(&f2, SR, 2250.0, 140.0);
    bq_bandpass(&f3, SR, 5200.0, 260.0);

    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)(n > 1 ? n - 1 : 1);
        const double f0 = f0Start + (f0End - f0Start) * t;
        double src = 0.0;
        int h;
        ph += 2.0 * PI * f0 / SR;
        if (ph > 2.0 * PI) ph -= 2.0 * PI;
        for (h = 1; h <= 24; ++h) {
            if ((double)h * f0 > 0.42 * SR)
                break;
            src += sin((double)h * ph) / ((double)h * (double)h * 0.35 + 1.0);
        }
        {
            const double y1 = bq_tick(&f1, src) * 1.4;
            const double y2 = bq_tick(&f2, src) * 0.65;
            const double y3 = bq_tick(&f3, src) * 0.25;
            double env = 1.0;
            if (i < 480) env = (double)i / 480.0;
            buf[i] = (float)((y1 + y2 + y3) * 0.16 * env);
        }
    }
}

static double band_rel_db(const float* x, int s0, int s1, double fLo, double fHi)
{
    const int N = 4096, N2 = N / 2;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N2 + 1), sizeof(float_complex));
    double* psd = (double*)calloc((size_t)(N2 + 1), sizeof(double));
    double df = SR / (double)N;
    double tot = 1e-30, band = 1e-30;
    int pos, i, nFr = 0;

    pl_rfft_create(&fft, N);
    for (pos = s0; pos + N <= s1; pos += 1024) {
        for (i = 0; i < N; ++i)
            td[i] = (float)((double)x[pos + i] * 0.5 * (1.0 - cos(2.0 * PI * (double)i / (double)N)));
        pl_rfft_forward(fft, td, fd);
        for (i = 0; i <= N2; ++i) {
            double re = crealf(fd[i]), im = cimagf(fd[i]);
            psd[i] += re * re + im * im;
        }
        nFr++;
    }
    for (i = 1; i <= N2; ++i) {
        double f = (double)i * df;
        psd[i] /= (double)(nFr > 0 ? nFr : 1);
        tot += psd[i];
        if (f >= fLo && f < fHi)
            band += psd[i];
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    free(psd);
    return 10.0 * log10(band / tot);
}

static void init_params(PL_ParamBlock* pb, int motor, int formantModel, float semis)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        pb->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    pb->value[PL_PARAM_ENGINE_MOTOR]    = (float)motor;
    pb->value[PL_PARAM_PITCH_SOURCE]    = 0.0f; /* Free */
    pb->value[PL_PARAM_PITCH_SEMITONES] = semis;
    pb->value[PL_PARAM_FORMANT_MODE]    = 1.0f; /* Preserve */
    pb->value[PL_PARAM_FORMANT_MODEL]   = (float)formantModel;
    pb->value[PL_PARAM_DRY_WET]         = 100.0f;
}

static void run_instance_sr(const float* in, float* out, int n,
                            const PL_ParamBlock* pbIn, int* latOut,
                            int guardRt, double sr, const char* tag)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb = *pbIn;
    int pos, i;

    pl_instance_prepare(inst, sr, BLK, 2, 2, &pb);
    for (i = 0; i < 16; ++i)
        pl_instance_service(inst);
    if (latOut != NULL)
        *latOut = pl_instance_latency(inst);

    if (guardRt) {
        pl_rt_guard_reset();
        pl_rt_guard_enter(tag);
    }
    for (pos = 0; pos + BLK <= n; pos += BLK) {
        float inL[BLK], inR[BLK], outL[BLK], outR[BLK];
        const float* ip[2] = { inL, inR };
        float* op[2] = { outL, outR };
        for (i = 0; i < BLK; ++i) {
            inL[i] = in[pos + i];
            inR[i] = in[pos + i];
        }
        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, ip, op, 2, 2, BLK, NULL, 0, NULL, 0, NULL);
        if (!guardRt)
            pl_instance_service(inst);
        for (i = 0; i < BLK; ++i)
            out[pos + i] = outL[i];
    }
    if (guardRt)
        pl_rt_guard_exit();

    pl_instance_destroy(&inst);
}

static void run_instance(const float* in, float* out, int n,
                         const PL_ParamBlock* pbIn, int* latOut, int guardRt)
{
    run_instance_sr(in, out, n, pbIn, latOut, guardRt, SR,
                    "wp103_cepstrum_lpc");
}

/* Task 5: clean harmonic vocal vowel (F1=730, F2=1090, F3=2440 Hz),
 * band-limited to 6 kHz (LPC order-64 modeling range). */
static void synth_clean_vowel(float* dst, int n, double sr, double f0)
{
    int i, h;
    double pk = 0.0;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 6000.0 && h * f0 < 0.45 * sr; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt((fh - 730.0) * (fh - 730.0) + 3600.0);
        const double e2 = 0.85
            / sqrt((fh - 1090.0) * (fh - 1090.0) + 6400.0);
        const double e3 = 0.55
            / sqrt((fh - 2440.0) * (fh - 2440.0) + 14400.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.70);
        const double ph = 0.37 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PI * fh * (double)i / sr + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk)
            pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = 0.35 / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
    for (i = 0; i < n && (double)i < 0.005 * sr; ++i)
        dst[i] = (float)((double)dst[i]
                         * ((double)i / (0.005 * sr)));
}

/* Task 5: clean additive vowel for CL8/CL9 (F1=450, F2=2250, F3=5200 Hz),
 * band-limited to 6 kHz. */
static void synth_clean_vowel_wide(float* dst, int n, double sr, double f0)
{
    int i, h;
    double pk = 0.0;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 6000.0 && h * f0 < 0.45 * sr; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt((fh - 450.0) * (fh - 450.0) + 2025.0);
        const double e2 = 0.65
            / sqrt((fh - 2250.0) * (fh - 2250.0) + 4900.0);
        const double e3 = 0.25
            / sqrt((fh - 5200.0) * (fh - 5200.0) + 16900.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.70);
        const double ph = 0.37 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PI * fh * (double)i / sr + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk)
            pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = 0.35 / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
    for (i = 0; i < n && (double)i < 0.005 * sr; ++i)
        dst[i] = (float)((double)dst[i]
                         * ((double)i / (0.005 * sr)));
}

/* Task 5: <2 kHz inter-harmonic HNR (4096-pt Hann, +-35 Hz mask) and
 * <220 Hz sub-fundamental noise ratio. */
static void measure_hnr_sub(const float* x, int n, double sr, double f0Out,
                            int s0, int s1, double* hnrDbOut,
                            double* subDbOut)
{
    /* 4096-pt Hann FFT at 48 kHz; 8192 at 96 kHz keeps the same ~11.7 Hz
     * bin width so the +-35 Hz harmonic mask has identical selectivity. */
    const int N = (sr > 72000.0) ? 8192 : 4096;
    const int N2 = N / 2;
    void* fft = NULL;
    float* td;
    float_complex* fd;
    double* psd;
    double df = sr / (double)N;
    double harm = 1e-30, inter = 1e-30, sub = 1e-30, tot = 1e-30;
    int i, k, pos, nFr = 0;

    *hnrDbOut = -300.0;
    *subDbOut = -300.0;
    if (x == NULL || n <= 0 || s0 < 0 || s1 > n || s1 - s0 < N
        || !(f0Out > 0.0))
        return;

    td = (float*)calloc((size_t)N, sizeof(float));
    fd = (float_complex*)calloc((size_t)(N2 + 1), sizeof(float_complex));
    psd = (double*)calloc((size_t)(N2 + 1), sizeof(double));
    if (td == NULL || fd == NULL || psd == NULL
        || !pl_rfft_create(&fft, N)) {
        if (fft != NULL)
            pl_rfft_destroy(&fft);
        free(td);
        free(fd);
        free(psd);
        return;
    }

    for (pos = s0; pos + N <= s1; pos += 1024) {
        for (i = 0; i < N; ++i) {
            td[i] = (float)((double)x[pos + i] * 0.5
                    * (1.0 - cos(2.0 * PI * (double)i / (double)N)));
        }
        pl_rfft_forward(fft, td, fd);
        for (k = 1; k <= N2; ++k) {
            const double re = crealf(fd[k]);
            const double im = cimagf(fd[k]);
            psd[k] += re * re + im * im;
        }
        nFr++;
    }
    if (nFr < 1)
        nFr = 1;
    for (k = 1; k <= N2; ++k) {
        const double f = (double)k * df;
        const double m = floor(f / f0Out + 0.5);
        int isHarm = 0;
        if (f >= 20.0 && f <= 2000.0 && m >= 1.0
            && fabs(f - m * f0Out) <= 35.0)
            isHarm = 1;
        if (f >= 20.0 && f <= 2000.0) {
            if (isHarm)
                harm += psd[k];
            else
                inter += psd[k];
        }
        if (f >= 20.0)
            tot += psd[k];
        if (f >= 20.0 && f <= 220.0 && !isHarm)
            sub += psd[k];
    }

    *hnrDbOut = 10.0 * log10(harm / inter);
    *subDbOut = 10.0 * log10(sub / tot);
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    free(psd);
}

static int finite_peak(const float* x, int n, float* peakOut)
{
    int i, bad = 0;
    float pk = 0.0f;
    for (i = 0; i < n; ++i) {
        if (!isfinite(x[i]))
            bad++;
        else if (fabsf(x[i]) > pk)
            pk = fabsf(x[i]);
    }
    if (peakOut != NULL)
        *peakOut = pk;
    return bad;
}

/* Task 5: deterministic broadband 4-10 kHz sibilant-like noise. */
static void synth_sibilant(float* dst, int n, double sr)
{
    int i, k;
    double sumSq = 0.0, rms;
    unsigned int seed = 0x5b1b1a47u;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (k = 0; k < 48; ++k) {
        double f, ph;
        seed = seed * 1664525u + 1013904223u;
        f = 4000.0 + 6000.0 * (((double)k
                + (double)(seed >> 8) / 16777216.0) / 48.0);
        seed = seed * 1664525u + 1013904223u;
        ph = 2.0 * PI * ((double)(seed >> 8) / 16777216.0);
        for (i = 0; i < n; ++i)
            dst[i] += (float)sin(2.0 * PI * f * (double)i / sr + ph);
    }
    for (i = 0; i < n; ++i)
        sumSq += (double)dst[i] * (double)dst[i];
    rms = sqrt(sumSq / (double)(n > 0 ? n : 1));
    if (rms > 1e-12) {
        const double g = 0.15 / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Task 5: standalone LPC with exact 738-sample residual delay ring. */
static void lpc_delay_alignment(double f0, int useSourceF0,
                                double* snrDbOut, double* maxDaOut,
                                int* finiteBadOut)
{
    const int blk = 128;
    const int delay = 738;
    const int n = (int)(2.4 * SR);
    const int warm = (int)(1.0 * SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* res = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    PL_Lpc* l = pl_lpc_create(1, SR, blk);
    double prevA[PL_LPC_ORDER];
    double maxDa = 0.0, sig = 0.0, err = 0.0;
    int havePrev = 0, pos, i, bad = 0;

    *snrDbOut = -300.0;
    *maxDaOut = 1e9;
    *finiteBadOut = 1;
    if (in == NULL || res == NULL || out == NULL || l == NULL) {
        pl_lpc_destroy(&l);
        free(in);
        free(res);
        free(out);
        return;
    }

    synth_clean_vowel_wide(in, n, SR, f0);
    pl_lpc_set_delay(l, delay);
    pl_lpc_set_cepstrum_enabled(l, 1);
    pl_lpc_set_formant_shift(l, 1.0);
    pl_lpc_set_tracking_f0(l, 0.0);
    if (useSourceF0)
        pl_lpc_set_source_f0(l, f0, 1);

    for (pos = 0; pos + blk <= n; pos += blk) {
        const float* pin[1] = { in + pos };
        float* pres[1] = { res + pos };
        float* pout[1] = { out + pos };
        float delayed[128];
        const float* pd[1] = { delayed };
        double a[PL_LPC_ORDER];
        int na, k;

        pl_lpc_analyze(l, pin, pres, 1, blk);
        for (i = 0; i < blk; ++i) {
            const int idx = pos + i - delay;
            delayed[i] = (idx >= 0) ? res[idx] : 0.0f;
        }
        pl_lpc_synthesize(l, pd, pout, 1, blk);

        na = pl_lpc_debug_coefs(l, a, PL_LPC_ORDER);
        if (havePrev && na > 0) {
            for (k = 0; k < na; ++k) {
                const double d = fabs(a[k] - prevA[k]);
                if (pos >= warm && d > maxDa)
                    maxDa = d;
            }
        }
        if (na > 0) {
            memcpy(prevA, a, (size_t)na * sizeof(double));
            havePrev = 1;
        }
    }

    for (i = 0; i < n; ++i)
        if (!isfinite(out[i]))
            bad++;
    for (i = warm; i < n; ++i) {
        const double ref = (double)in[i - delay];
        const double e = (double)out[i] - ref;
        sig += ref * ref;
        err += e * e;
    }
    *snrDbOut = (sig > 1e-30) ? 10.0 * log10(sig / (err + 1e-30)) : -300.0;
    *maxDaOut = maxDa;
    *finiteBadOut = bad;

    pl_lpc_destroy(&l);
    free(in);
    free(res);
    free(out);
}

/* CL7: high-voice harmonic sweep stability (D4, F#4, G#4, A4, A#4, F#5) */
static void test_cl7(void)
{
    static const double freqs[6] =
        { 293.7, 370.0, 415.3, 440.0, 466.2, 740.0 };
    static const char* names[6] =
        { "D4", "F#4", "G#4", "A4", "A#4", "F#5" };
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const int n = (int)(2.2 * SR);
    const int s0 = (int)(0.8 * SR);
    const int s1 = n - (int)(0.2 * SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int fi;

    for (fi = 0; fi < 6; ++fi) {
        const double f0 = freqs[fi];
        const double f0Wsola = f0 * pow(2.0, 3.0 / 12.0);
        PL_ParamBlock pb;
        double hnr, sub;
        float pk = 0.0f;
        int bad;

        synth_clean_vowel(in, n, SR, f0);

        /* PSOLA 0 st, lookahead off */
        init_params(&pb, 1 /* PSOLA */, cepsIdx, 0.0f);
        pb.value[PL_PARAM_FORMANT_LOOKAHEAD] = 0.0f;
        run_instance_sr(in, out, n, &pb, NULL, 0, SR, "cl7");
        measure_hnr_sub(out, n, SR, f0, s0, s1, &hnr, &sub);
        bad = finite_peak(out, n, &pk);
        printf("  CL7 %-3s PSOLA 0st LA0: HNR=%.1f dB sub=%.1f dB peak=%.3f\n",
               names[fi], hnr, sub, pk);
        CHECK(hnr >= 34.0, "CL7: PSOLA 0st LA0 HNR >= 34.0 dB");
        CHECK(sub <= -38.0, "CL7: PSOLA 0st LA0 sub<220Hz <= -38.0 dB");
        CHECK(bad == 0 && pk < 1.0f,
              "CL7: PSOLA 0st LA0 finite and peak < 1.0");

        /* PSOLA 0 st, lookahead on */
        init_params(&pb, 1 /* PSOLA */, cepsIdx, 0.0f);
        pb.value[PL_PARAM_FORMANT_LOOKAHEAD] = 1.0f;
        run_instance_sr(in, out, n, &pb, NULL, 0, SR, "cl7");
        measure_hnr_sub(out, n, SR, f0, s0, s1, &hnr, &sub);
        bad = finite_peak(out, n, &pk);
        printf("  CL7 %-3s PSOLA 0st LA1: HNR=%.1f dB sub=%.1f dB peak=%.3f\n",
               names[fi], hnr, sub, pk);
        CHECK(hnr >= 34.0, "CL7: PSOLA 0st LA1 HNR >= 34.0 dB");
        CHECK(sub <= -38.0, "CL7: PSOLA 0st LA1 sub<220Hz <= -38.0 dB");
        CHECK(bad == 0 && pk < 1.0f,
              "CL7: PSOLA 0st LA1 finite and peak < 1.0");

        /* WSOLA +3 st */
        init_params(&pb, 3 /* WSOLA */, cepsIdx, 3.0f);
        run_instance_sr(in, out, n, &pb, NULL, 0, SR, "cl7");
        measure_hnr_sub(out, n, SR, f0Wsola, s0, s1, &hnr, &sub);
        bad = finite_peak(out, n, &pk);
        printf("  CL7 %-3s WSOLA +3st:     HNR=%.1f dB sub=%.1f dB peak=%.3f\n",
               names[fi], hnr, sub, pk);
        CHECK(hnr >= 30.0, "CL7: WSOLA +3st HNR >= 30.0 dB");
        CHECK(bad == 0 && pk < 1.0f,
              "CL7: WSOLA +3st finite and peak < 1.0");
    }
    free(in);
    free(out);
}

/* CL8: standalone PL_Lpc delay-aligned inverse cancellation (delay=738) */
static void test_cl8(void)
{
    static const double freqs[2] = { 370.0, 440.0 };
    int i;
    for (i = 0; i < 2; ++i) {
        double snr, maxDa;
        int bad;
        lpc_delay_alignment(freqs[i], 1, &snr, &maxDa, &bad);
        printf("  CL8 %.0f Hz delay=738: SNR=%.1f dB max|da|=%.5f\n",
               freqs[i], snr, maxDa);
        CHECK(snr >= 55.0, "CL8: delay-aligned inverse SNR >= 55.0 dB");
        CHECK(maxDa < 0.005, "CL8: steady-state max|da| < 0.005");
        CHECK(bad == 0, "CL8: all output samples finite");
    }
}

/* CL9: unvoiced safety & hardened standalone fallback (extF0Valid == 0) */
static void test_cl9(void)
{
    static const double freqs[2] = { 370.0, 466.2 };
    int i;
    for (i = 0; i < 2; ++i) {
        double snr, maxDa;
        int bad;
        lpc_delay_alignment(freqs[i], 0, &snr, &maxDa, &bad);
        printf("  CL9 fallback %.1f Hz delay=738: SNR=%.1f dB max|da|=%.5f\n",
               freqs[i], snr, maxDa);
        CHECK(snr >= 50.0, "CL9: fallback SNR >= 50.0 dB");
        CHECK(maxDa < 0.01, "CL9: fallback steady-state max|da| < 0.01");
        CHECK(bad == 0, "CL9: fallback output finite");
    }
    {
        const int n = (int)(1.2 * SR);
        float* in = (float*)calloc((size_t)n, sizeof(float));
        float* out = (float*)calloc((size_t)n, sizeof(float));
        PL_LpcShared* s = pl_lpc_shared_create(1, SR, BLK);
        PL_Lpc* l = pl_lpc_create(1, SR, BLK);
        double k[PL_LPC_ORDER];
        double kmax = 0.0, pk = 0.0;
        int nk, finiteK = 1, bad = 0, pos, j;

        synth_sibilant(in, n, SR);
        pl_lpc_shared_set_cepstrum_enabled(s, 1);
        pl_lpc_shared_set_source_f0(s, 0.0, 0);
        pl_lpc_set_cepstrum_enabled(l, 1);
        pl_lpc_attach_shared(l, s);
        pl_lpc_set_formant_shift(l, 1.0);
        pl_lpc_set_tracking_f0(l, 0.0);

        for (pos = 0; pos + BLK <= n; pos += BLK) {
            const float* pin[1] = { in + pos };
            float res[BLK], ob[BLK];
            float* pres[1] = { res };
            const float* presC[1] = { res };
            float* pout[1] = { ob };

            pl_lpc_shared_process(s, pin, 1, BLK);
            pl_lpc_analyze(l, pin, pres, 1, BLK);
            pl_lpc_synthesize(l, presC, pout, 1, BLK);
            for (j = 0; j < BLK; ++j)
                out[pos + j] = ob[j];
        }
        nk = pl_lpc_shared_debug_k(s, k, PL_LPC_ORDER);
        for (j = 0; j < nk; ++j) {
            if (!isfinite(k[j]))
                finiteK = 0;
            else if (fabs(k[j]) > kmax)
                kmax = fabs(k[j]);
        }
        for (j = 0; j < n; ++j) {
            if (!isfinite(out[j]))
                bad++;
            else if (fabs((double)out[j]) > pk)
                pk = fabs((double)out[j]);
        }
        printf("  CL9 sibilant unvoiced shared: k=%d kmax=%.3f peak=%.3f\n",
               nk, kmax, pk);
        CHECK(nk > 0 && finiteK && kmax < 0.999,
              "CL9: shared unvoiced coefficients finite and bounded");
        CHECK(kmax > 1.0e-4,
              "CL9: shared unvoiced envelope not collapsed");
        CHECK(bad == 0 && pk < 2.0,
              "CL9: shared unvoiced output finite and bounded");

        pl_lpc_destroy(&l);
        pl_lpc_shared_destroy(&s);
        free(in);
        free(out);
    }
}

/* CL10: 96 kHz high-voice Cepstrum stability + RT-Guard + determinism */
static void test_cl10(void)
{
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const double sr = 96000.0;
    const int n = (int)(2.2 * sr);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* o1 = (float*)calloc((size_t)n, sizeof(float));
    float* o2 = (float*)calloc((size_t)n, sizeof(float));
    PL_ParamBlock pb;
    double hnr, sub;
    int v1, v2, det;

    synth_clean_vowel(in, n, sr, 440.0);
    init_params(&pb, 1 /* PSOLA */, cepsIdx, 0.0f);

    run_instance_sr(in, o1, n, &pb, NULL, 1, sr, "cl10_96k");
    v1 = pl_rt_guard_violation_count();
    run_instance_sr(in, o2, n, &pb, NULL, 1, sr, "cl10_96k");
    v2 = pl_rt_guard_violation_count();

    measure_hnr_sub(o1, n, sr, 440.0, (int)(0.8 * sr),
                    n - (int)(0.2 * sr), &hnr, &sub);
    det = (memcmp(o1, o2, (size_t)n * sizeof(float)) == 0) ? 1 : 0;
    printf("  CL10 96k PSOLA 0st A4: HNR=%.1f dB sub=%.1f dB "
           "violations=%d/%d deterministic=%d\n", hnr, sub, v1, v2, det);
    CHECK(v1 == 0 && v2 == 0, "CL10: 0 RT-Guard violations at 96 kHz");
    CHECK(hnr >= 34.0, "CL10: 96 kHz <2 kHz HNR >= 34.0 dB");
    CHECK(det != 0, "CL10: 96 kHz output bit-identical across runs");

    free(in);
    free(o1);
    free(o2);
}

int main(void)
{
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const PL_ParamDesc* fmDesc = pl_params_at(PL_PARAM_FORMANT_MODEL);
    const int n = (int)(1.8 * SR);
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* oClassic = (float*)calloc((size_t)n, sizeof(float));
    float* oCeps1   = (float*)calloc((size_t)n, sizeof(float));
    float* oCeps2   = (float*)calloc((size_t)n, sizeof(float));

    printf("lpc_cepstrum_test: Start (cepsIdx=%d)\n", cepsIdx);

    /* CL1: Descriptor & reset persistence */
    CHECK(fmDesc != NULL && cepsIdx == fmDesc->nChoices - 1,
          "CL1: cepsIdx matches last Formant Model choice");
    CHECK(fmDesc != NULL && strcmp(fmDesc->choices[cepsIdx], "Cepstrum LPC") == 0,
          "CL1: last Formant Model choice is 'Cepstrum LPC'");
    {
        PL_Lpc* l = pl_lpc_create(1, SR, 128);
        CHECK(l != NULL && pl_lpc_get_cepstrum_enabled(l) == 0,
              "CL1: default cepstrumEnabled is 0");
        pl_lpc_set_cepstrum_enabled(l, 1);
        pl_lpc_reset(l);
        CHECK(pl_lpc_get_cepstrum_enabled(l) == 1,
              "CL1: cepstrumEnabled survives pl_lpc_reset");
        pl_lpc_destroy(&l);
    }

    /* CL2 & CL3: 0 ms extra latency + upper-mid spike suppression on WSOLA +7 st */
    synth_vowel_e4(in, n, 330.0, 330.0);
    {
        PL_ParamBlock pbClassic, pbCeps;
        int latClassic = -1, latCeps = -1;
        double dryVal, clVal, ceVal;
        int i, bad = 0;

        init_params(&pbClassic, 3 /* WSOLA */, 0, 7.0f);
        init_params(&pbCeps,    3 /* WSOLA */, cepsIdx, 7.0f);

        run_instance(in, oClassic, n, &pbClassic, &latClassic, 0);
        run_instance(in, oCeps1,   n, &pbCeps,    &latCeps,    1);
        CHECK(pl_rt_guard_violation_count() == 0,
              "CL6: 0 RT-Guard audio-thread violations in Cepstrum LPC");
        CHECK(latClassic > 0 && latClassic == latCeps,
              "CL2: Cepstrum LPC adds 0 ms extra latency");

        for (i = 0; i < n; ++i)
            if (!isfinite(oCeps1[i]) || fabsf(oCeps1[i]) > 1.0f)
                bad++;
        CHECK(bad == 0, "CL3: all Cepstrum LPC output samples finite and <= 1.0");

        dryVal = band_rel_db(in,       (int)(0.4 * SR), n - (int)(0.2 * SR), 2800.0, 4200.0);
        clVal  = band_rel_db(oClassic, (int)(0.4 * SR), n - (int)(0.2 * SR), 2800.0, 4200.0);
        ceVal  = band_rel_db(oCeps1,   (int)(0.4 * SR), n - (int)(0.2 * SR), 2800.0, 4200.0);
        printf("  CL3 (WSOLA +7st, 2.8-4.2kHz valley): dry=%.1f dB | Classic=%.1f dB | Cepstrum=%.1f dB (delta=%+.1f dB)\n",
               dryVal, clVal, ceVal, ceVal - clVal);
        CHECK(ceVal < clVal - 2.0,
              "CL3: Cepstrum LPC suppresses 2.8-4.2 kHz up-shift spike by > 2.0 dB");

        /* CL6: Determinism */
        run_instance(in, oCeps2, n, &pbCeps, NULL, 0);
        CHECK(memcmp(oCeps1, oCeps2, (size_t)n * sizeof(float)) == 0,
              "CL6: Cepstrum LPC is 100 % deterministic");
    }

    /* CL4: High head-voice glide stability (330 -> 750 Hz + Formant Spread 5.5 %) */
    synth_vowel_e4(in, n, 330.0, 750.0);
    {
        PL_ParamBlock pb;
        float pk = 0.0f;
        int i, bad = 0;
        init_params(&pb, 3 /* WSOLA */, cepsIdx, -5.0f);
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 90.0f;
        pb.value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = 5.5f;
        run_instance(in, oCeps1, n, &pb, NULL, 0);
        for (i = 0; i < n; ++i) {
            if (!isfinite(oCeps1[i])) bad++;
            else if (fabsf(oCeps1[i]) > pk) pk = fabsf(oCeps1[i]);
        }
        printf("  CL4 (330->750 Hz glide, -5st + Spread 5.5%%): peak=%.3f\n", pk);
        CHECK(bad == 0 && pk < 0.70f,
              "CL4: high-tone glide remains stable with no clips");
    }

    /* CL5: Click-free live switching Classic LPC <-> Cepstrum LPC mid-tone */
    synth_vowel_e4(in, n, 330.0, 330.0);
    {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        int pos, i, nb = 0, swBlk = 120;
        float prev = 0.0f, maxJumpBefore = 0.0f, maxJumpSwitch = 0.0f;

        init_params(&pb, 3 /* WSOLA */, 0, 7.0f);
        pl_instance_prepare(inst, SR, BLK, 2, 2, &pb);
        for (i = 0; i < 16; ++i) pl_instance_service(inst);

        for (pos = 0; pos + BLK <= n; pos += BLK, ++nb) {
            float inL[BLK], inR[BLK], outL[BLK], outR[BLK];
            const float* ip[2] = { inL, inR };
            float* op[2] = { outL, outR };
            for (i = 0; i < BLK; ++i) { inL[i] = in[pos + i]; inR[i] = in[pos + i]; }
            if (nb == swBlk)
                pb.value[PL_PARAM_FORMANT_MODEL] = (float)cepsIdx;
            else if (nb == swBlk + 80)
                pb.value[PL_PARAM_FORMANT_MODEL] = 0.0f;
            pb.generation++;
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, ip, op, 2, 2, BLK, NULL, 0, NULL, 0, NULL);
            pl_instance_service(inst);
            for (i = 0; i < BLK; ++i) {
                float d = fabsf(outL[i] - prev);
                prev = outL[i];
                if (nb >= 60 && nb < swBlk && d > maxJumpBefore)
                    maxJumpBefore = d;
                if (((nb >= swBlk && nb <= swBlk + 10)
                     || (nb >= swBlk + 80 && nb <= swBlk + 90))
                    && d > maxJumpSwitch)
                    maxJumpSwitch = d;
            }
        }
        printf("  CL5 (live switch Classic <-> Cepstrum): steady max|dy|=%.4f, switch max|dy|=%.4f\n",
               maxJumpBefore, maxJumpSwitch);
        CHECK(maxJumpBefore > 0.0f && maxJumpSwitch < maxJumpBefore * 2.5f + 0.05f,
              "CL5: live Classic <-> Cepstrum switch is click-free");
        pl_instance_destroy(&inst);
    }

    test_cl7();
    test_cl8();
    test_cl9();
    test_cl10();

    free(in);
    free(oClassic);
    free(oCeps1);
    free(oCeps2);

    if (g_fails == 0) {
        printf("lpc_cepstrum_test: PASS\n");
        return 0;
    }
    printf("lpc_cepstrum_test: FAIL (%d)\n", g_fails);
    return 1;
}
