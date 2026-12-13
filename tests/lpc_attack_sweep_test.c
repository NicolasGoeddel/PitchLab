/*
 * PitchLab - WP-108: Formant-Attack-Sweep & Glottal-Bypass-Click (AS1..AS5)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * No datasets/ dependency, no files, no clock.
 *
 * AS1: WSOLA (Classic & Cepstrum LPC) +12 st, -58 dBFS noise pause ->
 *      hard 110 Hz "Ah" attack. Latency-aligned HF/LF sweep must stay
 *      bounded (ex30_120 <= +2.5 dB, sweepPk <= +4.0 dB, peak < 0.90).
 * AS2: Same attack through PSOLA & Pitch-Sync FFT (Classic LPC, +12 st):
 *      ex30_120 <= +3.0 dB, all finite.
 * AS3: Deep 110 Hz glottal swell with hfRatio ~ 0.40..0.42 and detVoiced=0
 *      must NOT trigger Cue B (activeBlocks == 0, maxEnv == 0.0f).
 * AS4: Consonant preservation: "T" plosive burst and 4..9 kHz "S" sibilant
 *      trigger the bypass (maxEnv > 0.9f); WSOLA Classic +12 st keeps the
 *      "S" 3..10 kHz energy within +-2.0 dB of the input.
 * AS5: Quiet -53 dBFS vowel (rmsInPeak < 0.006) is NOT frozen by the
 *      -46 dBFS pause gate (last_active == 1), output finite/non-zero and
 *      0 RT-Guard violations.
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
#include "pl_transient_bypass.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#define AS_SR   ( 48000 )
#define AS_BLK  ( 128 )
#define AS_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-22s %s\n", cond ? "PASS" : "FAIL", id,
           detail ? detail : "");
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

static double rms_slice(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (b <= a)
        return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static double peak_slice(const float* x, int a, int b)
{
    double pk = 0.0;
    int i;
    if (b > a) {
        for (i = a; i < b; ++i) {
            const double v = fabs((double)x[i]);
            if (v > pk)
                pk = v;
        }
    }
    return pk;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* ------------------------------------------------------------------ */
/*                Synthetische Signale (deterministisch)              */
/* ------------------------------------------------------------------ */

/* Rich "Ah" vowel with exact target RMS (same construction as the
 * staccato/package tests: formant-weighted harmonics + breath). */
static void synth_vowel_rms(float* dst, int n, double sr, double f0,
                            double f1, double f2, double f3,
                            double targetRms, double breathAmp)
{
    int i, h;
    double sumSq = 0.0, rms, lp = 0.0;
    unsigned int seed = 0x9e3779b9u;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 18000.0; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt(pow(fh - f1, 2.0) + 1800.0);
        const double e2 = 0.7 / sqrt(pow(fh - f2, 2.0) + 2500.0);
        const double e3 = 0.35 / sqrt(pow(fh - f3, 2.0) + 4225.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.45);
        const double ph = 0.37 * (double)h * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * AS_PI * fh * (double)i / sr + ph));
    }
    if (breathAmp > 0.0) {
        for (i = 0; i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            lp = 0.7 * lp + 0.3 * (((double)(seed >> 9) / 8388608.0) - 1.0);
            dst[i] += (float)(breathAmp * lp);
        }
    }
    for (i = 0; i < n; ++i)
        sumSq += (double)dst[i] * (double)dst[i];
    rms = sqrt(sumSq / (double)(n > 0 ? n : 1));
    if (rms > 1e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* -58 dBFS pink-ish pause noise (deterministic LCG + one-pole tilt). */
static void fill_pause_noise(float* dst, int n, double targetRms)
{
    int i;
    double sumSq = 0.0, rms, lp = 0.0;
    unsigned int seed = 0x12345678u;

    for (i = 0; i < n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        lp = 0.85 * lp + 0.15 * (((double)(seed >> 9) / 8388608.0) - 1.0);
        dst[i] = (float)lp;
        sumSq += lp * lp;
    }
    rms = sqrt(sumSq / (double)(n > 0 ? n : 1));
    if (rms > 1e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* ------------------------------------------------------------------ */
/*                     Spektrale Messung (Test only)                  */
/* ------------------------------------------------------------------ */

/* Band power in dB over `len` samples (Hann, zero-padded FFT). Only used
 * outside the RT-guarded region and outside the audio path. */
static double band_power_db(const float* x, int start, int len,
                            double lo, double hi)
{
    int N = 512;
    void* fft = NULL;
    float* td;
    float_complex* fd;
    double binHz, sum = 0.0;
    int i, k;

    if (len <= 0)
        return -300.0;
    while (N < len && N < 16384)
        N <<= 1;
    td = (float*)calloc((size_t)N, sizeof(float));
    fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    if (td == NULL || fd == NULL) {
        free(td);
        free(fd);
        return -300.0;
    }
    for (i = 0; i < len && i < N; ++i) {
        const double w = (len > 1)
            ? (0.5 - 0.5 * cos(2.0 * AS_PI * (double)i / (double)(len - 1)))
            : 1.0;
        td[i] = (float)((double)x[start + i] * w);
    }
    binHz = (double)AS_SR / (double)N;
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        const double hz = (double)k * binHz;
        if (hz >= lo && hz <= hi) {
            const double re = crealf(fd[k]);
            const double im = cimagf(fd[k]);
            sum += re * re + im * im;
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return 10.0 * log10(sum + 1e-30);
}

static double hf_lf_ratio_db(const float* x, int start, int len)
{
    return band_power_db(x, start, len, 2000.0, 10000.0)
         - band_power_db(x, start, len, 120.0, 1200.0);
}

/* Replica of the transient-bypass 2.2 kHz one-pole high-pass, so the test
 * can prove which hfRatio the module actually sees in a given block. */
static float tb_hf_ratio(const float* x, int n, double sr)
{
    const double k = tan(AS_PI * 2200.0 / sr);
    const float b0 = (float)(1.0 / (1.0 + k));
    const float a1 = (float)((1.0 - k) / (1.0 + k));
    float x1 = 0.0f, y1 = 0.0f;
    double sumFull = 0.0, sumHf = 0.0;
    int i;

    for (i = 0; i < n; ++i) {
        const float v = x[i];
        const float y = b0 * (v - x1) + a1 * y1;
        x1 = v;
        y1 = (fabsf(y) < 1.0e-20f) ? 0.0f : y;
        sumFull += (double)v * (double)v;
        sumHf += (double)y1 * (double)y1;
    }
    {
        const float full = (float)sqrt(sumFull / (double)n);
        const float hf = (float)sqrt(sumHf / (double)n);
        return hf / (full + 1.0e-9f);
    }
}

/* Zero-crossing rate per sample. */
static double zcr_of(const float* x, int n)
{
    int i, c = 0;
    for (i = 1; i < n; ++i)
        if ((x[i] >= 0.0f) != (x[i - 1] >= 0.0f))
            c++;
    return (n > 1) ? ((double)c / (double)(n - 1)) : 0.0;
}

/* ------------------------------------------------------------------ */
/*                  Instanz-Render (FREE, fester Faktor)              */
/* ------------------------------------------------------------------ */

static void run_engine(const float* in, int n, int motor, int formantModel,
                       float semis, float* out, int* latOut)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb;
    int pos, i;

    block_defaults(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR]        = (float)motor;
    pb.value[PL_PARAM_PITCH_SOURCE]        = (float)PL_SRC_FREE;
    pb.value[PL_PARAM_PITCH_SEMITONES]     = semis;
    pb.value[PL_PARAM_A4]                  = 440.0f;
    pb.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
    pb.value[PL_PARAM_GLIDE_MS]            = 0.0f;
    pb.value[PL_PARAM_FORMANT_MODE]        =
        (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
    pb.value[PL_PARAM_FORMANT_MODEL]       = (float)formantModel;
    pb.value[PL_PARAM_DRY_WET]             = 100.0f;
    pb.generation = 1;

    pl_instance_prepare(inst, (double)AS_SR, AS_BLK, 1, 1, &pb);
    for (i = 0; i < 16; ++i)
        pl_instance_service(inst);
    if (latOut != NULL)
        *latOut = pl_instance_latency(inst);

    memset(out, 0, (size_t)n * sizeof(float));
    pl_rt_guard_reset();
    pl_rt_guard_enter("wp108 engine render");
    for (pos = 0; pos + AS_BLK <= n; pos += AS_BLK) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, pin, pout, 1, 1, AS_BLK,
                            NULL, 0, NULL, 0, NULL);
    }
    pl_rt_guard_exit();
    pl_instance_destroy(&inst);
}

/* Build 500 ms pause noise + 600 ms hard 110 Hz attack. */
static void build_attack_signal(float* in, int n, int onset,
                                double vowelRms, int attackMs)
{
    const int attackN = (int)((double)attackMs * 0.001 * AS_SR);
    float* vowel = (float*)calloc((size_t)n, sizeof(float));
    int i;

    memset(in, 0, (size_t)n * sizeof(float));
    fill_pause_noise(in, n, 0.001259);       /* -58 dBFS */
    synth_vowel_rms(vowel, n, (double)AS_SR, 110.0,
                    700.0, 1150.0, 2600.0, vowelRms, 0.02);
    for (i = 0; i < n; ++i) {
        double env = 0.0;
        if (i >= onset) {
            const int d = i - onset;
            env = (d < attackN) ? ((double)d / (double)(attackN > 0 ? attackN : 1))
                                : 1.0;
        }
        in[i] += (float)(env * (double)vowel[i]);
    }
    free(vowel);
}

/* Sweep metric: HF/LF excess over the steady-state [250..500 ms] average,
 * measured in 10 ms slices relative to the (latency-aligned) attack. */
static void sweep_metrics(const float* out, int onset, int lat,
                          double* ex30_120, double* sweepPk)
{
    const int slice = (int)(0.010 * AS_SR);
    double steady = 0.0;
    int t, cnt = 0;

    for (t = 250; t < 500; t += 10) {
        steady += hf_lf_ratio_db(out, onset + lat + (t * AS_SR) / 1000,
                                 slice);
        cnt++;
    }
    steady /= (double)(cnt > 0 ? cnt : 1);

    *ex30_120 = -1.0e9;
    *sweepPk  = -1.0e9;
    /* The first 10 ms slice still contains the 3 ms hard-attack step itself
     * (a windowed step has broadband leakage and is not a formant sweep).
     * The sweep peak is therefore measured from 10 ms after the aligned
     * onset; ex30_120 is unchanged. */
    for (t = 10; t <= 250; t += 10) {
        const double ex = hf_lf_ratio_db(out,
                                         onset + lat + (t * AS_SR) / 1000,
                                         slice) - steady;
        if (t >= 30 && t <= 120 && ex > *ex30_120)
            *ex30_120 = ex;
        if (ex > *sweepPk)
            *sweepPk = ex;
    }
}

/* ================================================================== */
/* AS1: WSOLA Classic & Cepstrum LPC +12 st                           */
/* ================================================================== */
static void test_as1(void)
{
    const int onset = (int)(0.500 * AS_SR);
    const int n = onset + (int)(0.600 * AS_SR);
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const int models[2] = { 0, cepsIdx };
    const char* names[2] = { "Classic", "Cepstrum" };
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int mi;

    build_attack_signal(in, n, onset, 0.15, 3);

    for (mi = 0; mi < 2; ++mi) {
        double ex30_120 = 0.0, sweepPk = 0.0, pk;
        char id[64], msg[220];
        int lat = 0;

        run_engine(in, n, (int)PL_VOICE_MOTOR_WSOLA, models[mi], 12.0f,
                   out, &lat);
        sweep_metrics(out, onset, lat, &ex30_120, &sweepPk);
        pk = peak_slice(out, 0, n);

        snprintf(id, sizeof(id), "AS1-WSOLA-%s", names[mi]);
        snprintf(msg, sizeof(msg),
                 "ex30_120=%+.2f dB (<=+2.5) sweepPk=%+.2f dB (<=+4.0) "
                 "pk=%.3f (<0.90) lat=%d",
                 ex30_120, sweepPk, pk, lat);
        check(all_finite(out, n) && ex30_120 <= 2.5 && sweepPk <= 4.0
              && pk < 0.90, id, msg);
    }

    free(in);
    free(out);
}

/* ================================================================== */
/* AS2: Multi-motor parity (PSOLA & Pitch-Sync FFT, Classic LPC)      */
/* ================================================================== */
static void test_as2(void)
{
    const int onset = (int)(0.500 * AS_SR);
    const int n = onset + (int)(0.600 * AS_SR);
    const int motors[2] = { (int)PL_VOICE_MOTOR_PSOLA,
                            (int)PL_VOICE_MOTOR_PSYNC };
    const char* names[2] = { "PSOLA", "PSYNC" };
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int mi;

    build_attack_signal(in, n, onset, 0.15, 3);

    for (mi = 0; mi < 2; ++mi) {
        double ex30_120 = 0.0, sweepPk = 0.0;
        char id[64], msg[200];
        int lat = 0;

        run_engine(in, n, motors[mi], 0, 12.0f, out, &lat);
        sweep_metrics(out, onset, lat, &ex30_120, &sweepPk);

        snprintf(id, sizeof(id), "AS2-%s", names[mi]);
        snprintf(msg, sizeof(msg),
                 "ex30_120=%+.2f dB (<=+3.0) sweepPk=%+.2f dB lat=%d",
                 ex30_120, sweepPk, lat);
        check(all_finite(out, n) && ex30_120 <= 3.0, id, msg);
    }

    free(in);
    free(out);
}

/* ================================================================== */
/* AS3: No Cue-B click on deep glottal swell (detVoiced = 0)          */
/* ================================================================== */
static void test_as3(void)
{
    const int n = (int)(0.300 * AS_SR);
    const int evalOff = n - 2 * AS_BLK;
    float* lf = (float*)calloc((size_t)n, sizeof(float));
    float* hf = (float*)calloc((size_t)n, sizeof(float));
    float* mix = (float*)calloc((size_t)n, sizeof(float));
    float lo = 0.0f, hi = 1.0f;
    float* raw = (float*)calloc(AS_BLK, sizeof(float));
    float* env = (float*)calloc(AS_BLK, sizeof(float));
    PL_TransientBypass* tb = pl_transient_bypass_create((double)AS_SR, AS_BLK);
    double maxEnv = 0.0;
    double ratio;
    int activeBlocks = 0;
    int i, it, pos;

    /* Low glottal "vowel" (110 Hz + harmonics) plus a controlled HF part.
     * Both share the same slow level ramp, so hfRatio is level-invariant. */
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)AS_SR;
        double v = 0.0;
        int h;
        for (h = 1; h <= 5; ++h)
            v += sin(2.0 * AS_PI * 110.0 * (double)h * t) / (double)h;
        lf[i] = (float)v;
        hf[i] = (float)sin(2.0 * AS_PI * 3000.0 * t);
    }

    /* Bisect the HF scale so the evaluation block sees hfRatio ~ 0.41
     * (old Cue-B floor 0.38 would fire, new 0.45 must not). */
    for (it = 0; it < 48; ++it) {
        const float hfScale = 0.5f * (lo + hi);
        for (i = 0; i < n; ++i)
            mix[i] = lf[i] + hfScale * hf[i];
        if (tb_hf_ratio(mix + evalOff, AS_BLK, (double)AS_SR) < 0.41f)
            lo = hfScale;
        else
            hi = hfScale;
    }
    {
        const float hfScale = 0.5f * (lo + hi);
        for (i = 0; i < n; ++i)
            mix[i] = lf[i] + hfScale * hf[i];
    }

    /* Apply the -28 -> -12 dBFS swell on top (block RMS follows the ramp). */
    {
        const double baseRms = rms_slice(mix, 0, n);
        for (i = 0; i < n; ++i) {
            const double db = -28.0 + 16.0 * ((double)i / (double)(n - 1));
            const double amp = pow(10.0, db / 20.0);
            mix[i] = (float)((double)mix[i] * (amp / (baseRms + 1e-12)));
        }
    }

    ratio = (double)tb_hf_ratio(mix + evalOff, AS_BLK, (double)AS_SR);

    for (pos = 0; pos + AS_BLK <= n; pos += AS_BLK) {
        int act = pl_transient_bypass_push(tb, mix + pos, AS_BLK,
                                           0 /* detVoiced */, 480,
                                           raw, env);
        int k;
        if (act)
            activeBlocks++;
        for (k = 0; k < AS_BLK; ++k)
            if ((double)env[k] > maxEnv)
                maxEnv = (double)env[k];
    }
    pl_transient_bypass_destroy(&tb);

    {
        char msg[220];
        snprintf(msg, sizeof(msg),
                 "hfRatio=%.3f (0.40..0.42) blocks=%d (==0) maxEnv=%.5f (==0.0)",
                 ratio, activeBlocks, maxEnv);
        check(ratio >= 0.40 && ratio <= 0.42, "AS3-precondition", msg);
        check(activeBlocks == 0 && maxEnv == 0.0, "AS3-NoCueBClick", msg);
    }

    free(lf);
    free(hf);
    free(mix);
    free(raw);
    free(env);
}

/* ================================================================== */
/* AS4: Consonant preservation ("T" plosive & "S" sibilant)           */
/* ================================================================== */
static void test_as4(void)
{
    int i, pos;
    double maxEnvT = 0.0, maxEnvS = 0.0;
    double ratioT = 0.0, ratioS = 0.0, zcrS = 0.0;
    float* noise = (float*)calloc(AS_BLK * 64, sizeof(float));
    float* sib = (float*)calloc(AS_BLK * 64, sizeof(float));
    float* raw = (float*)calloc(AS_BLK, sizeof(float));
    float* env = (float*)calloc(AS_BLK, sizeof(float));

    /* "T" plosive: high-passed noise burst (first difference emphasises HF
     * so hfRatio > 0.65 like a real plosive), detVoiced = 0. */
    {
        unsigned int seed = 0x0badf00du;
        double prev = 0.0, sumSq = 0.0, rms, gain;
        for (i = 0; i < AS_BLK * 64; ++i) {
            double w;
            seed = seed * 1664525u + 1013904223u;
            w = ((double)(seed >> 9) / 8388608.0) - 1.0;
            noise[i] = (float)(0.5 * (w - prev));
            prev = w;
            sumSq += (double)noise[i] * (double)noise[i];
        }
        rms = sqrt(sumSq / (double)(AS_BLK * 64));
        gain = (rms > 1e-12) ? (0.25 / rms) : 0.0;
        for (i = 0; i < AS_BLK * 64; ++i)
            noise[i] = (float)((double)noise[i] * gain);
        ratioT = (double)tb_hf_ratio(noise + AS_BLK * 10, AS_BLK, (double)AS_SR);
    }

    /* "S" sibilant: 4.5..8.5 kHz tone cluster, detVoiced = 1. */
    for (i = 0; i < AS_BLK * 64; ++i) {
        const double t = (double)i / (double)AS_SR;
        double v = 0.0;
        int h;
        for (h = 0; h < 5; ++h) {
            const double f = 4500.0 + 1000.0 * (double)h;
            v += sin(2.0 * AS_PI * f * t + 0.7 * (double)h);
        }
        sib[i] = (float)(0.08 * v);
    }
    ratioS = (double)tb_hf_ratio(sib + AS_BLK * 10, AS_BLK, (double)AS_SR);
    zcrS = zcr_of(sib + AS_BLK * 10, AS_BLK);

    /* Cue A / Cue B must fire cleanly on both consonants. */
    {
        PL_TransientBypass* tb = pl_transient_bypass_create((double)AS_SR, AS_BLK);
        for (pos = 0; pos + AS_BLK <= AS_BLK * 64; pos += AS_BLK) {
            int k;
            (void)pl_transient_bypass_push(tb, noise + pos, AS_BLK, 0, 480,
                                           raw, env);
            for (k = 0; k < AS_BLK; ++k)
                if ((double)env[k] > maxEnvT)
                    maxEnvT = (double)env[k];
        }
        pl_transient_bypass_destroy(&tb);
    }
    {
        PL_TransientBypass* tb = pl_transient_bypass_create((double)AS_SR, AS_BLK);
        for (pos = 0; pos + AS_BLK <= AS_BLK * 64; pos += AS_BLK) {
            int k;
            (void)pl_transient_bypass_push(tb, sib + pos, AS_BLK, 1, 480,
                                           raw, env);
            for (k = 0; k < AS_BLK; ++k)
                if ((double)env[k] > maxEnvS)
                    maxEnvS = (double)env[k];
        }
        pl_transient_bypass_destroy(&tb);
    }

    {
        char msg[240];
        snprintf(msg, sizeof(msg),
                 "hfRatio=%.3f (>.65) maxEnv=%.3f (>.9)", ratioT, maxEnvT);
        check(ratioT > 0.65 && maxEnvT > 0.9, "AS4-PlosiveT", msg);
        snprintf(msg, sizeof(msg),
                 "hfRatio=%.3f (>.80) zcr=%.3f (>.22) maxEnv=%.3f (>.9)",
                 ratioS, zcrS, maxEnvS);
        check(ratioS > 0.80 && zcrS > 0.22 && maxEnvS > 0.9,
              "AS4-SibilantS", msg);
    }

    /* "S" 3..10 kHz band energy through WSOLA Classic +12 st: the bypass
     * injects the raw consonant, so the input band must survive +-2 dB. */
    {
        const int sStart = (int)(0.100 * AS_SR);
        const int sLen   = (int)(0.200 * AS_SR);
        const int n = (int)(0.600 * AS_SR);
        const int wOff = (int)(0.040 * AS_SR);
        const int wLen = (int)(0.120 * AS_SR);
        float* in  = (float*)calloc((size_t)n, sizeof(float));
        float* out = (float*)calloc((size_t)n, sizeof(float));
        double inDb, outDb, delta;
        int lat = 0;
        char msg[240];

        memset(in, 0, (size_t)n * sizeof(float));
        for (i = 0; i < sLen; ++i) {
            const double t = (double)i / (double)AS_SR;
            double v = 0.0;
            int h;
            for (h = 0; h < 5; ++h) {
                const double f = 4500.0 + 1000.0 * (double)h;
                v += sin(2.0 * AS_PI * f * t + 0.7 * (double)h);
            }
            in[sStart + i] = (float)(0.08 * v);
        }
        run_engine(in, n, (int)PL_VOICE_MOTOR_WSOLA, 0, 12.0f, out, &lat);
        inDb  = band_power_db(in, sStart + wOff, wLen, 3000.0, 10000.0);
        outDb = band_power_db(out, sStart + wOff + lat, wLen, 3000.0, 10000.0);
        delta = outDb - inDb;
        snprintf(msg, sizeof(msg),
                 "S 3..10 kHz out-in=%+.2f dB (+-2.0) lat=%d", delta, lat);
        check(all_finite(out, n) && fabs(delta) <= 2.0, "AS4-SPreserved", msg);

        free(in);
        free(out);
    }

    free(noise);
    free(sib);
    free(raw);
    free(env);
}

/* ================================================================== */
/* AS5: Quiet -53 dBFS vowel must not freeze (RT-Guard)               */
/* ================================================================== */
static void test_as5(void)
{
    const int n = (int)(0.500 * AS_SR);
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    float resid[AS_BLK];
    PL_Lpc* l = pl_lpc_create(1, (double)AS_SR, AS_BLK);
    int pos, lastActive = 0;

    synth_vowel_rms(in, n, (double)AS_SR, 330.0,
                    700.0, 1200.0, 2600.0, 0.0022, 0.0); /* -53 dBFS */

    pl_lpc_set_delay(l, 0);
    pl_lpc_set_formant_shift(l, 1.0);
    pl_lpc_set_formant_scale(l, 1.0);
    pl_lpc_set_tracking_f0(l, 0.0);
    memset(out, 0, (size_t)n * sizeof(float));

    pl_rt_guard_reset();
    pl_rt_guard_enter("wp108 quiet lpc");
    for (pos = 0; pos + AS_BLK <= n; pos += AS_BLK) {
        const float* pin[1] = { in + pos };
        float* pres[1] = { resid };
        float* pout[1] = { out + pos };
        pl_lpc_analyze(l, pin, pres, 1, AS_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, AS_BLK);
        lastActive = pl_lpc_last_active(l);
    }
    pl_rt_guard_exit();

    {
        const double tailRms = rms_slice(out, n / 2, n);
        const int viol = pl_rt_guard_violation_count();
        char msg[240];
        snprintf(msg, sizeof(msg),
                 "lastActive=%d (==1) tailRms=%.5f (>0) finite=%d violations=%d (==0)",
                 lastActive, tailRms, all_finite(out, n), viol);
        check(lastActive == 1 && tailRms > 1.0e-5 && all_finite(out, n)
              && viol == 0, "AS5-QuietNotFrozen", msg);
    }

    pl_lpc_destroy(&l);
    free(in);
    free(out);
}

int main(void)
{
    printf("lpc_attack_sweep_test: Start (WP-108 AS1..AS5)\n");

    test_as1();
    test_as2();
    test_as3();
    test_as4();
    test_as5();

    if (g_fail == 0) {
        printf("  WP-108 Formant-Attack-Sweep: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-108 Formant-Attack-Sweep: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
