/*
 * PitchLab - WP-76: Phase-Vocoder Transient Sharpening (VT1..VT6)
 *
 * 100 % synthetic, deterministisch, headless, reines C11.
 *
 *   VT1  Impuls-Delay-Invarianz (diff == 0 fuer FFT/OS/Hop-Offset)
 *   VT2  3-ms-Burst Schaerfe, Pre-/Post-Echo (FFT=4096, +12/-7 st,
 *        Formant Preserve, PL=FULL & PL=REGION)
 *   VT3  Nicht-Oktav Burst+Tone (+7/-5 st): Burst-Peak-Erhalt & F0-Treue
 *   VT4  Keine Fehltrigger auf Vibrato & sanftem Fade-In
 *   VT5  LowGuard-Transienten-Bypass im Phase Vocoder (1v & 8v Unison),
 *        Phase-Lock=OFF Direkt-Bit-Identitaet & 0 Resets
 *   VT6  RT-Guard (0 Allokationen/Locks), NaN/Inf-Sicherheit, nCH=2-Lifecycle
 */
#define _POSIX_C_SOURCE 200809L

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sparta_pitch_shift.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_voice_pool.h"
#include "pl_pitch_detect.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"

#define VT_SR   ( 48000 )
#define VT_BLK  ( 128 )
#define VT_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-8s %s\n", cond ? "PASS" : "FAIL", id,
           detail != NULL ? detail : "");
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

static double db10(double p)
{
    return 10.0 * log10(p + 1.0e-30);
}

/* ------------------------------------------------------------------------- */
/*                         Direct sparta helpers                             */
/* ------------------------------------------------------------------------- */

static void* make_shifter(int nCh, int fft, int osamp, int mode,
                          int formant, float factor)
{
    void* h = NULL;
    sparta_pitchShift_create(&h, nCh, fft, osamp, (float)VT_SR);
    if (h == NULL)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setPhaseLockMode(h, mode);
    sparta_pitchShift_setFormantMode(h, formant);
    sparta_pitchShift_resetFactor(h, factor);
    return h;
}

static void render_const(void* h, const float* in, float* out, int n,
                         float factor)
{
    int pos = 0;
    while (pos < n) {
        int m = n - pos;
        if (m > VT_BLK)
            m = VT_BLK;
        sparta_pitchShift_apply(h, factor, m, (float*)(in + pos), out + pos);
        pos += m;
    }
}

static double energy_db_window(const float* x, int a, int b)
{
    double e = 0.0;
    int i;
    if (b <= a)
        return -120.0;
    for (i = a; i < b; ++i)
        e += (double)x[i] * (double)x[i];
    return db10(e / (double)(b - a));
}

static double peak_abs_window(const float* x, int n, int a, int b)
{
    double pk = 0.0;
    int i;
    if (a < 0) a = 0;
    if (b > n) b = n;
    for (i = a; i < b; ++i) {
        const double v = fabs((double)x[i]);
        if (v > pk)
            pk = v;
    }
    return pk;
}

/* ------------------------------------------------------------------------- */
/*                           Signal generators                               */
/* ------------------------------------------------------------------------- */

/* 3-ms-Burst aus der WP-76-Phase-0-Messung (20 Harmonische x 220 Hz, exp). */
static void synth_wp76_burst(float* dst, int n, int t0)
{
    int i, h;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < 144; ++i) {
        const double t = (double)i / (double)VT_SR;
        const double env = exp(-t / 0.0008);
        double s = 0.0;
        for (h = 1; h <= 20; ++h)
            s += cos(2.0 * VT_PI * (double)(h * 220) * t);
        dst[t0 + i] = (float)(0.04 * env * s);
    }
}

/* 3-ms-Burst + unmittelbar folgender 220-Hz-Ton (VT3). */
static void synth_wp76_burst_tone(float* dst, int n, int t0)
{
    int i, h;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < 144; ++i) {
        const double t = (double)i / (double)VT_SR;
        const double env = exp(-t / 0.0008);
        double s = 0.0;
        for (h = 1; h <= 20; ++h)
            s += cos(2.0 * VT_PI * (double)(h * 220) * t);
        dst[t0 + i] += (float)(0.04 * env * s);
    }
    for (i = 144; i < VT_SR / 2 && t0 + i < n; ++i) {
        const double t = (double)(i - 144) / (double)VT_SR;
        const double env = (i - 144 < 240) ? ((double)(i - 144) / 240.0) : 1.0;
        double s = 0.0;
        for (h = 1; h <= 8; ++h)
            s += (1.0 / (double)h) * sin(2.0 * VT_PI * (double)(h * 220) * t);
        dst[t0 + i] += (float)(0.20 * env * s);
    }
}

static void synth_vibrato(float* dst, int n, double f0, int nHarm,
                          double vibHz, double vibSt, int fadeInSamples)
{
    double ph = 0.0;
    int i, h;
    for (i = 0; i < n; ++i) {
        const double semi = vibSt
            * sin(2.0 * VT_PI * vibHz * (double)i / (double)VT_SR);
        const double f = f0 * pow(2.0, semi / 12.0);
        double s = 0.0;
        double env = 1.0;
        for (h = 1; h <= nHarm; ++h)
            s += (1.0 / (double)h) * sin((double)h * ph);
        if (fadeInSamples > 0 && i < fadeInSamples)
            env = (double)i / (double)fadeInSamples;
        dst[i] = (float)(0.25 * env * s);
        ph += 2.0 * VT_PI * f / (double)VT_SR;
        if (ph > 2.0 * VT_PI)
            ph -= 2.0 * VT_PI;
    }
}

static void synth_harmonic(float* dst, int n, double f0, int nHarm,
                           double peakTarget)
{
    int i, h;
    double pk = 0.0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h <= nHarm; ++h) {
        const double w = 2.0 * VT_PI * f0 * (double)h / (double)VT_SR;
        const double incS = sin(w), incC = cos(w);
        const double ph0 = 0.17 * (double)h;
        double sn = sin(ph0), cs = cos(ph0);
        const double g = 1.0 / (double)h;
        for (i = 0; i < n; ++i) {
            const double ns = sn * incC + cs * incS;
            const double nc = cs * incC - sn * incS;
            dst[i] = (float)((double)dst[i] + g * sn);
            sn = ns;
            cs = nc;
        }
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk)
            pk = fabs((double)dst[i]);
    if (pk > 1.0e-12) {
        const double g = peakTarget / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static double rms_range(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (b <= a)
        return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static void copy_with_fade(float* dst, int start, int len, const float* src,
                           double gain, int fade)
{
    int i;
    for (i = 0; i < len; ++i) {
        double w = 1.0;
        if (i < fade)
            w = 0.5 - 0.5 * cos(VT_PI * (double)i / (double)fade);
        else if (i >= len - fade)
            w = 0.5 - 0.5 * cos(VT_PI * (double)(len - 1 - i) / (double)fade);
        dst[start + i] = (float)((double)src[start + i] * gain * w);
    }
}

#define VT_SIG_N    ( 57600 )
#define VT_V0_END   ( 16800 )
#define VT_S0_END   ( 28800 )
#define VT_V1_END   ( 45600 )
#define VT_WV_A     ( 34560 )
#define VT_WV_B     ( 40800 )
#define VT_WS_A     ( 51360 )
#define VT_WS_B     ( 56160 )

static void build_vowel_sibilant(float* sig)
{
    static float vow[VT_SIG_N];
    static float noi[VT_SIG_N];
    double vowRms, noiRms, sibGain;
    double z1 = 0.0, z2 = 0.0;
    unsigned int seed = 0x9e3779b9u;
    int i;

    synth_harmonic(vow, VT_SIG_N, 220.0, 16, 0.28);
    vowRms = rms_range(vow, 4800, 15000);

    /* Deterministisches Bandpass-Rauschen um 4,5/6,0 kHz (3-8 kHz). */
    {
        double fc[2] = { 4500.0, 6000.0 };
        double b0s[2], b2s[2], a1s[2], a2s[2];
        int sec;
        for (sec = 0; sec < 2; ++sec) {
            const double w0 = 2.0 * VT_PI * fc[sec] / (double)VT_SR;
            const double cs = cos(w0);
            const double sn = sin(w0);
            const double alpha = sn / 2.0; /* Q = 1 */
            const double a0 = 1.0 + alpha;
            b0s[sec] = alpha / a0;
            b2s[sec] = -alpha / a0;
            a1s[sec] = (-2.0 * cs) / a0;
            a2s[sec] = (1.0 - alpha) / a0;
        }
        memset(noi, 0, sizeof(noi));
        for (sec = 0; sec < 2; ++sec) {
            z1 = z2 = 0.0;
            {
                const double bb0 = b0s[sec];
                const double bb2 = b2s[sec];
                const double aa1 = a1s[sec];
                const double aa2 = a2s[sec];
                for (i = 0; i < VT_SIG_N; ++i) {
                    double x, y;
                    if (sec == 0) {
                        seed = seed * 1664525u + 1013904223u;
                        x = (double)(seed >> 8) / 8388608.0 - 1.0;
                    } else {
                        x = (double)noi[i];
                    }
                    y = bb0 * x + z1;
                    z1 = -aa1 * y + z2;
                    z2 = bb2 * x - aa2 * y;
                    if (sec == 0)
                        noi[i] = (float)y;
                    else
                        noi[i] = (float)y;
                }
            }
        }
    }
    noiRms = rms_range(noi, 0, VT_SIG_N);
    sibGain = (noiRms > 1.0e-12)
        ? (vowRms / noiRms) * pow(10.0, -5.0 / 20.0) : 0.0;

    memset(sig, 0, (size_t)VT_SIG_N * sizeof(float));
    copy_with_fade(sig, 0, VT_V0_END, vow, 1.0, 240);
    copy_with_fade(sig, VT_V0_END, VT_S0_END - VT_V0_END, noi, sibGain, 240);
    copy_with_fade(sig, VT_S0_END, VT_V1_END - VT_S0_END, vow, 1.0, 240);
    copy_with_fade(sig, VT_V1_END, VT_SIG_N - VT_V1_END, noi, sibGain, 240);
}

/* ------------------------------------------------------------------------- */
/*                          Instance helpers                                 */
/* ------------------------------------------------------------------------- */

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static PL_Instance* make_instance(const PL_ParamBlock* pb, int maxBlock)
{
    PL_Instance* inst = pl_instance_create();
    int i;
    if (inst == NULL)
        return NULL;
    if (pl_instance_prepare(inst, (double)VT_SR, maxBlock, 1, 1, pb) != 0) {
        pl_instance_destroy(&inst);
        return NULL;
    }
    pl_instance_set_param(inst, PL_PARAM_MAX_VOICES,
                          (double)pb->value[PL_PARAM_MAX_VOICES]);
    for (i = 0; i < 8; ++i)
        pl_instance_service(inst);
    return inst;
}

typedef struct {
    float maxEnvVowel;
    float maxEnvSibilant;
    int   nonFinite;
} VtRunInfo;

static void process_tracked(PL_Instance* inst, PL_ParamBlock* pb,
                            const float* in, float* out, int n,
                            int guard, VtRunInfo* info)
{
    int pos = 0;
    if (info != NULL) {
        info->maxEnvVowel = 0.0f;
        info->maxEnvSibilant = 0.0f;
        info->nonFinite = 0;
    }
    if (guard) {
        pl_rt_guard_reset();
        pl_rt_guard_enter("wp76_vocoder_transients");
    }
    while (pos < n) {
        int nb = n - pos;
        const float* ip[1];
        float* op[1];
        if (nb > VT_BLK)
            nb = VT_BLK;
        ip[0] = in + pos;
        op[0] = out + pos;
        pb->generation++;
        pl_instance_begin_block(inst, pb);
        pl_instance_process(inst, ip, op, 1, 1, nb,
                            NULL, 0, NULL, 0, NULL);
        if (info != NULL) {
            PL_UiState ui;
            memset(&ui, 0, sizeof(ui));
            pl_instance_get_ui(inst, &ui);
            if (pos >= VT_WV_A && pos < VT_WV_B
                && ui.transientBypassEnv > info->maxEnvVowel)
                info->maxEnvVowel = ui.transientBypassEnv;
            if (pos >= VT_WS_A && pos < VT_WS_B
                && ui.transientBypassEnv > info->maxEnvSibilant)
                info->maxEnvSibilant = ui.transientBypassEnv;
        }
        if (info != NULL) {
            int i;
            for (i = 0; i < nb; ++i)
                if (!isfinite(out[pos + i]))
                    info->nonFinite++;
        }
        pos += nb;
    }
    if (guard)
        pl_rt_guard_exit();
}

static void configure_vocoder_free(PL_ParamBlock* pb, int maxVoices,
                                   float semis)
{
    block_defaults(pb);
    pb->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
    pb->value[PL_PARAM_FFT_SIZE] = 0.0f;          /* 1024 */
    pb->value[PL_PARAM_OVERSAMPLING] = 0.0f;      /* 4x */
    pb->value[PL_PARAM_GLIDE_MS] = 0.0f;
    pb->value[PL_PARAM_DRY_WET] = 100.0f;
    pb->value[PL_PARAM_SPREAD] = 0.0f;
    pb->value[PL_PARAM_PITCH_SEMITONES] = semis;
    pb->value[PL_PARAM_MAX_VOICES] = (float)maxVoices;
    pb->value[PL_PARAM_VOICE_MIX] = 0.0f;         /* 1/N */
    pb->value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_VOCODER;
    pb->value[PL_PARAM_FORMANT_MODE] =
        (float)SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    pb->value[PL_PARAM_FORMANT_LOOKAHEAD] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
    pb->value[PL_PARAM_VOICE_CHARACTER] = 0.0f;
}

static void configure_vocoder_unison(PL_ParamBlock* pb, int maxVoices,
                                     float semis)
{
    int i;
    block_defaults(pb);
    pb->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK;
    pb->value[PL_PARAM_FFT_SIZE] = 0.0f;
    pb->value[PL_PARAM_OVERSAMPLING] = 0.0f;
    pb->value[PL_PARAM_GLIDE_MS] = 0.0f;
    pb->value[PL_PARAM_DRY_WET] = 100.0f;
    pb->value[PL_PARAM_SPREAD] = 0.0f;
    pb->value[PL_PARAM_PITCH_SEMITONES] = semis;
    pb->value[PL_PARAM_MAX_VOICES] = (float)maxVoices;
    pb->value[PL_PARAM_VOICE_MIX] = 0.0f;         /* 1/N */
    pb->value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_VOCODER;
    pb->value[PL_PARAM_FORMANT_MODE] =
        (float)SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    pb->value[PL_PARAM_FORMANT_MODEL] = 0.0f;
    pb->value[PL_PARAM_FORMANT_LOOKAHEAD] = 0.0f;
    pb->value[PL_PARAM_STACK_FILL] = 1.0f;
    pb->value[PL_PARAM_STACK_SLOT_1] = 0.0f;
    for (i = 1; i < PL_STACK_MAX_SLOTS; ++i)
        pb->value[PL_PARAM_STACK_SLOT_1 + i] = (float)PL_STACK_SLOT_OFF;
    pb->value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_TIMING_MS] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_SCOOP] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_DYNAMICS] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_RETRIGGER_MS] = 0.0f;
    pb->value[PL_PARAM_VOICE_CHARACTER] = 0.0f;
}

/* ------------------------------------------------------------------------- */
/*                                 VT1                                       */
/* ------------------------------------------------------------------------- */

static void test_vt1_delay_invariance(void)
{
    static const int ffts[3] = { 1024, 2048, 4096 };
    static const int osamps[2] = { 4, 8 };
    int fi, oi, hi;
    int allOk = 1;
    char det[220];

    printf("\n[VT1] Impuls-Delay-Invarianz (diff == 0)\n");
    for (fi = 0; fi < 3; ++fi) {
        for (oi = 0; oi < 2; ++oi) {
            const int fft = ffts[fi];
            const int os = osamps[oi];
            const int step = fft / os;
            const int offs[3] = { 0, step / 2, (step * 7) / 8 };
            for (hi = 0; hi < 3; ++hi) {
                const int n = fft * 4 + 4096;
                const int burstLen = 16;
                const int impPos = fft + 1024;
                float* in = (float*)calloc((size_t)n, sizeof(float));
                float* out = (float*)calloc((size_t)n, sizeof(float));
                void* h = NULL;
                int pos, bestK = 0;
                float bestV = 0.0f;
                int delay;

                for (pos = 0; pos < burstLen; ++pos) {
                    const float w = 0.5f
                        - 0.5f * cosf(2.0f * (float)VT_PI * (float)pos
                                      / (float)burstLen);
                    in[impPos + pos] = w;
                }
                h = make_shifter(1, fft, os,
                                 SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
                                 SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 1.0f);
                if (h == NULL) {
                    allOk = 0;
                    free(in);
                    free(out);
                    continue;
                }
                sparta_pitchShift_setHopPhaseOffset(h, offs[hi]);
                sparta_pitchShift_reset(h);
                for (pos = 0; pos < n; pos += VT_BLK) {
                    int m = (pos + VT_BLK <= n) ? VT_BLK : (n - pos);
                    sparta_pitchShift_apply(h, 1.0f, m,
                                            in + pos, out + pos);
                }
                for (pos = 0; pos < n; ++pos) {
                    if (fabsf(out[pos]) > bestV) {
                        bestV = fabsf(out[pos]);
                        bestK = pos;
                    }
                }
                delay = bestK - (impPos + burstLen / 2);
                if (delay - fft != 0) {
                    allOk = 0;
                    snprintf(det, sizeof(det),
                             "FFT=%d OS=%d hopOff=%d delay=%d diff=%+d",
                             fft, os, offs[hi], delay, delay - fft);
                    check(0, "VT1", det);
                }
                sparta_pitchShift_destroy(&h);
                free(in);
                free(out);
            }
        }
    }
    if (allOk) {
        snprintf(det, sizeof(det),
                 "FFT={1024,2048,4096} OS={4,8} hopOff={0,step/2,7step/8}: diff=0");
        check(1, "VT1", det);
    }
}

/* ------------------------------------------------------------------------- */
/*                                 VT2                                       */
/* ------------------------------------------------------------------------- */

static void test_vt2_burst_sharpness(void)
{
    static const float semis[2] = { 12.0f, -7.0f };
    static const int modes[2] = {
        SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION
    };
    static const char* mNames[2] = { "FULL", "REGION" };
    const int fft = 4096;
    const int n = fft * 6;
    const int t0 = fft * 2 + 370;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int si, mi;

    printf("\n[VT2] 3-ms-Burst Schaerfe & Pre-/Post-Echo (FFT=4096)\n");
    synth_wp76_burst(in, n, t0);

    for (si = 0; si < 2; ++si) {
        const float factor = powf(2.0f, semis[si] / 12.0f);
        const double dryPk = peak_abs_window(in, n, t0 - 144, t0 + 240);
        for (mi = 0; mi < 2; ++mi) {
            void* h = make_shifter(1, fft, 4, modes[mi],
                                   SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                                   factor);
            double outPk, pkRet, centerDb, preDb, postDb;
            char id[16], det[240];
            if (h == NULL) {
                check(0, "VT2", "create");
                continue;
            }
            memset(out, 0, (size_t)n * sizeof(float));
            render_const(h, in, out, n, factor);
            outPk = peak_abs_window(out, n, t0 + fft - 144, t0 + fft + 240);
            pkRet = 20.0 * log10((outPk + 1.0e-9) / (dryPk + 1.0e-9));

            {
                const int ms = VT_SR / 1000;
                const int cA = t0 + fft - 3 * ms;
                const int cB = t0 + fft + 5 * ms;
                const int preA = t0 + fft - 10 * ms;
                const int postB = t0 + fft + 15 * ms;
                centerDb = energy_db_window(out, cA, cB);
                preDb = energy_db_window(out, preA, cA);
                postDb = energy_db_window(out, cB, cB + (postB - cB));
            }
            snprintf(id, sizeof(id), "VT2-%c%c", 'a' + si, 'a' + mi);
            snprintf(det, sizeof(det),
                     "%+0.f st %-6s PkRet=%.2f dB center=%.1f pre=%.1f "
                     "(rel=%.1f) post=%.1f (rel=%.1f)",
                     (double)semis[si], mNames[mi], pkRet, centerDb,
                     preDb, preDb - centerDb, postDb, postDb - centerDb);
            check(all_finite(out, n) && pkRet >= -4.5
                  && preDb <= centerDb - 25.0
                  && postDb <= centerDb - 25.0, id, det);
            sparta_pitchShift_destroy(&h);
        }
    }
    free(in);
    free(out);
}

/* ------------------------------------------------------------------------- */
/*                                 VT3                                       */
/* ------------------------------------------------------------------------- */

static void test_vt3_nonoctave_burst_tone(void)
{
    static const float semis[2] = { 7.0f, -5.0f };
    static const int modes[2] = {
        SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION
    };
    static const char* mNames[2] = { "FULL", "REGION" };
    const int fft = 4096;
    const int n = fft * 8;
    const int t0 = fft * 2 + 370;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int si, mi;

    printf("\n[VT3] Nicht-Oktav Burst+Tone (+7/-5 st, FFT=4096)\n");
    synth_wp76_burst_tone(in, n, t0);

    for (si = 0; si < 2; ++si) {
        const float factor = powf(2.0f, semis[si] / 12.0f);
        const double dryPk = peak_abs_window(in, n, t0 - 100, t0 + 240);
        const double tgtF0 = 220.0 * (double)factor;
        for (mi = 0; mi < 2; ++mi) {
            void* h = make_shifter(1, fft, 4, modes[mi],
                                   SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                                   factor);
            double outPk, pkRet, sumCents = 0.0;
            int cntC = 0;
            char id[16], det[260];

            if (h == NULL) {
                check(0, "VT3", "create");
                continue;
            }
            memset(out, 0, (size_t)n * sizeof(float));
            render_const(h, in, out, n, factor);
            outPk = peak_abs_window(out, n, t0 + fft - 100, t0 + fft + 240);
            pkRet = 20.0 * log10((outPk + 1.0e-9) / (dryPk + 1.0e-9));

            {
                PL_PitchDetector* detp = pl_pitch_detect_create();
                int pos, fpos = 0;
                const int startT = t0 + fft + (VT_SR * 60) / 1000;
                const int endT = t0 + fft + (VT_SR * 250) / 1000;
                pl_pitch_detect_prepare(detp, (double)VT_SR);
                for (pos = startT; pos + VT_BLK < endT; pos += VT_BLK) {
                    PL_PitchResult res;
                    if (pl_pitch_detect_process(detp, out + pos, VT_BLK,
                                                &res, &fpos)
                        && res.voiced && res.f0 > 0.0f) {
                        sumCents += fabs(1200.0
                                          * log2((double)res.f0 / tgtF0));
                        cntC++;
                    }
                }
                pl_pitch_detect_destroy(&detp);
            }
            {
                const double meanCents = (cntC > 0)
                    ? (sumCents / (double)cntC) : 999.0;
                snprintf(id, sizeof(id), "VT3-%c%c", 'a' + si, 'a' + mi);
                snprintf(det, sizeof(det),
                         "%+0.f st %-6s PkRet=%.2f dB F0err=%.2f ct (n=%d)",
                         (double)semis[si], mNames[mi], pkRet,
                         meanCents, cntC);
                check(all_finite(out, n) && pkRet >= -5.0
                      && cntC > 0 && meanCents < 5.0, id, det);
            }
            sparta_pitchShift_destroy(&h);
        }
    }
    free(in);
    free(out);
}

/* ------------------------------------------------------------------------- */
/*                                 VT4                                       */
/* ------------------------------------------------------------------------- */

static void test_vt4_zero_false_triggers(void)
{
    static const int ffts[2] = { 2048, 4096 };
    static const int modes[2] = {
        SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION
    };
    static const char* mNames[2] = { "FULL", "REGION" };
    const int n = VT_SR * 2;
    const float factor = (float)pow(2.0, 5.0 / 12.0);
    float* inAbrupt = (float*)calloc((size_t)n, sizeof(float));
    float* inFade = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int fi, mi;

    printf("\n[VT4] Keine Fehltrigger auf Vibrato & sanftem Fade-In\n");
    synth_vibrato(inAbrupt, n, 220.0, 8, 6.0, 1.5, 0);
    synth_vibrato(inFade, n, 220.0, 10, 5.5, 0.5, (VT_SR * 50) / 1000);

    for (fi = 0; fi < 2; ++fi) {
        for (mi = 0; mi < 2; ++mi) {
            void* h = make_shifter(1, ffts[fi], 4, modes[mi],
                                   SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                                   factor);
            int tAbrupt, tFade;
            char id1[32], id2[32], det[220];
            if (h == NULL) {
                check(0, "VT4", "create");
                continue;
            }
            render_const(h, inAbrupt, out, n, factor);
            tAbrupt = sparta_pitchShift_debug_lastTransientCount(h);
            sparta_pitchShift_reset(h);
            render_const(h, inFade, out, n, factor);
            tFade = sparta_pitchShift_debug_lastTransientCount(h);
            sparta_pitchShift_destroy(&h);

            snprintf(id1, sizeof(id1), "VT4-a%d%d", fi, mi);
            snprintf(id2, sizeof(id2), "VT4-b%d%d", fi, mi);
            snprintf(det, sizeof(det),
                     "FFT=%d %-6s abrupt vibrato resets=%d, fade-in resets=%d",
                     ffts[fi], mNames[mi], tAbrupt, tFade);
            check(tAbrupt == 0, id1, det);
            check(tFade == 0, id2, det);
        }
    }
    free(inAbrupt);
    free(inFade);
    free(out);
}

/* ------------------------------------------------------------------------- */
/*                                 VT5                                       */
/* ------------------------------------------------------------------------- */

static double band_energy_db(const float* x, int start, int len,
                             double fLo, double fHi)
{
    const int NFFT = 16384;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)NFFT, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(NFFT / 2 + 1),
                                               sizeof(float_complex));
    double binHz = (double)VT_SR / (double)NFFT;
    double e = 0.0;
    int i, k;

    for (i = 0; i < len && i < NFFT; ++i) {
        const double w = 0.5 - 0.5 * cos(2.0 * VT_PI * (double)i
                                         / (double)(len - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, NFFT);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= NFFT / 2; ++k) {
        const double hz = (double)k * binHz;
        if (hz >= fLo && hz <= fHi) {
            const double re = crealf(fd[k]), im = cimagf(fd[k]);
            e += re * re + im * im;
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return db10(e);
}

static void test_vt5_vocoder_bypass(void)
{
    static float sig[VT_SIG_N];
    static float out[VT_SIG_N];
    static float out2[VT_SIG_N];
    PL_ParamBlock pb;
    PL_Instance* inst;
    int lat, nonFinite = 0;
    VtRunInfo info;
    double dryHfDb, wetHfDb, hfDelta;
    char det[300];

    printf("\n[VT5] LowGuard-Transienten-Bypass im Phase Vocoder\n");
    build_vowel_sibilant(sig);

    /* 1 Stimme, +12 Halbtoene: Sibilant 1:1, Vokal ohne Bypass. */
    configure_vocoder_free(&pb, 1, 12.0f);
    inst = make_instance(&pb, VT_BLK);
    if (inst == NULL) {
        check(0, "VT5a", "instance create");
        return;
    }
    lat = pl_instance_latency(inst);
    memset(out, 0, sizeof(out));
    process_tracked(inst, &pb, sig, out, VT_SIG_N, 0, &info);
    pl_instance_destroy(&inst);

    {
        const int len = VT_WS_B - VT_WS_A;
        dryHfDb = band_energy_db(sig, VT_WS_A, len, 3000.0, 8000.0);
        wetHfDb = band_energy_db(out, VT_WS_A + lat, len, 3000.0, 8000.0);
        hfDelta = wetHfDb - dryHfDb;
        nonFinite = info.nonFinite;
        snprintf(det, sizeof(det),
                 "1v +12st: HF wet-dry=%+.2f dB (limit +-3.0), "
                 "envVowel=%.4f (limit 0), envSib=%.3f, lat=%d",
                 hfDelta, (double)info.maxEnvVowel,
                 (double)info.maxEnvSibilant, lat);
        check(nonFinite == 0 && fabs(hfDelta) <= 3.0
              && info.maxEnvVowel <= 1.0e-6f
              && info.maxEnvSibilant > 0.5f, "VT5a", det);
    }

    /* 8 Stimmen Unison (1/N, +7 st): kein Sibilant-Pegelsprung. */
    configure_vocoder_unison(&pb, 8, 7.0f);
    inst = make_instance(&pb, VT_BLK);
    if (inst == NULL) {
        check(0, "VT5b", "instance create");
    } else {
        double dryV, dryS, wetV, wetS, dryExcess, wetExcess, excess;
        lat = pl_instance_latency(inst);
        memset(out, 0, sizeof(out));
        process_tracked(inst, &pb, sig, out, VT_SIG_N, 0, NULL);
        pl_instance_destroy(&inst);

        dryV = rms_range(sig, VT_WV_A, VT_WV_B);
        dryS = rms_range(sig, VT_WS_A, VT_WS_B);
        wetV = rms_range(out, VT_WV_A + lat, VT_WV_B + lat);
        wetS = rms_range(out, VT_WS_A + lat, VT_WS_B + lat);
        dryExcess = 20.0 * log10((dryS + 1.0e-12) / (dryV + 1.0e-12));
        wetExcess = 20.0 * log10((wetS + 1.0e-12) / (wetV + 1.0e-12));
        excess = wetExcess - dryExcess;
        snprintf(det, sizeof(det),
                 "8v unison +7st 1/N: dry excess=%+.2f dB, wet=%+.2f dB, "
                 "excess vs dry=%+.2f dB (limit +4.5), lat=%d",
                 dryExcess, wetExcess, excess, lat);
        check(all_finite(out, VT_SIG_N) && wetV > 1.0e-7 && wetS > 1.0e-7
              && excess <= 4.5, "VT5b", det);
    }

    /* Phase-Lock=OFF direkt: finit, deterministisch, 0 Resets. */
    {
        const float factor = (float)pow(2.0, 5.0 / 12.0);
        void* hA = make_shifter(1, 2048, 4,
                                SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                                SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                                factor);
        void* hB = make_shifter(1, 2048, 4,
                                SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                                SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                                factor);
        int tA, tB, same;
        if (hA == NULL || hB == NULL) {
            check(0, "VT5c", "create");
        } else {
            const int n = VT_SIG_N;
            memset(out, 0, (size_t)n * sizeof(float));
            memset(out2, 0, (size_t)n * sizeof(float));
            render_const(hA, sig, out, n, factor);
            render_const(hB, sig, out2, n, factor);
            tA = sparta_pitchShift_debug_lastTransientCount(hA);
            tB = sparta_pitchShift_debug_lastTransientCount(hB);
            same = (memcmp(out, out2, (size_t)n * sizeof(float)) == 0);
            snprintf(det, sizeof(det),
                     "mode=OFF fft=2048: finite=%d deterministic=%d "
                     "resets=%d/%d rms=%.5f",
                     all_finite(out, n), same, tA, tB,
                     rms_range(out, 0, n));
            check(all_finite(out, n) && same && tA == 0 && tB == 0
                  && rms_range(out, 0, n) > 1.0e-4, "VT5c", det);
        }
        sparta_pitchShift_destroy(&hA);
        sparta_pitchShift_destroy(&hB);
    }
}

/* ------------------------------------------------------------------------- */
/*                                 VT6                                       */
/* ------------------------------------------------------------------------- */

#define VT6_N ( 24000 )
#define VT6_CH ( 2 )

static void test_vt6_rt_guard_and_multichannel(void)
{
    static float in2[VT6_N * VT6_CH];
    static float out2[VT6_N * VT6_CH];
    static float out2b[VT6_N * VT6_CH];
    char det[260];

    printf("\n[VT6] RT-Guard & Sanitizer-Sicherheit (nCH=2 Lifecycle)\n");

    /* a) VT2 unter RT-Guard */
    {
        const int fft = 4096;
        const int n = fft * 6;
        const int t0 = fft * 2 + 370;
        static float in[24576];
        static float out[24576];
        const float factor = (float)pow(2.0, 12.0 / 12.0);
        void* h;
        int viol;
        synth_wp76_burst(in, n, t0);
        h = make_shifter(1, fft, 4, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
                         SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, factor);
        if (h == NULL) {
            check(0, "VT6a", "create");
        } else {
            memset(out, 0, (size_t)n * sizeof(float));
            pl_rt_guard_reset();
            pl_rt_guard_enter("wp76_vt6_vt2");
            render_const(h, in, out, n, factor);
            pl_rt_guard_exit();
            viol = pl_rt_guard_violation_count();
            snprintf(det, sizeof(det),
                     "VT2 render: violations=%d locks=%d nan=%d",
                     viol, pl_rt_guard_lock_count(), !all_finite(out, n));
            check(viol == 0 && pl_rt_guard_lock_count() == 0
                  && all_finite(out, n), "VT6a", det);
            sparta_pitchShift_destroy(&h);
        }
    }

    /* b) VT5 (1 Stimme +12 st) unter RT-Guard */
    {
        static float sig[VT_SIG_N];
        static float out[VT_SIG_N];
        PL_ParamBlock pb;
        PL_Instance* inst;
        int viol, locks;
        build_vowel_sibilant(sig);
        configure_vocoder_free(&pb, 1, 12.0f);
        inst = make_instance(&pb, VT_BLK);
        if (inst == NULL) {
            check(0, "VT6b", "instance create");
        } else {
            memset(out, 0, sizeof(out));
            process_tracked(inst, &pb, sig, out, VT_SIG_N, 1, NULL);
            viol = pl_rt_guard_violation_count();
            locks = pl_rt_guard_lock_count();
            pl_instance_destroy(&inst);
            snprintf(det, sizeof(det),
                     "VT5 1v render: violations=%d locks=%d nan=%d",
                     viol, locks, !all_finite(out, VT_SIG_N));
            check(viol == 0 && locks == 0 && all_finite(out, VT_SIG_N),
                  "VT6b", det);
        }
    }

    /* c) nCH=2 Lifecycle: create / apply / reset / apply / destroy */
    {
        const int n = VT6_N;
        void* h = make_shifter(VT6_CH, 1024, 4,
                               SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
                               SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 1.0f);
        int i, pos, viol, locks;
        if (h == NULL) {
            check(0, "VT6c", "create");
        } else {
            for (i = 0; i < n; ++i) {
                const double t = (double)i / (double)VT_SR;
                const double burst = (i >= 4800 && i < 4944)
                    ? exp(-(double)(i - 4800) / 38.4) * sin(2.0 * VT_PI
                                                           * 3000.0 * t)
                    : 0.0;
                in2[i] = (float)(0.25 * sin(2.0 * VT_PI * 220.0 * t)
                                 + 0.5 * burst);
                in2[n + i] = (float)(0.25 * sin(2.0 * VT_PI * 330.0 * t)
                                     + 0.5 * burst);
            }
            {
                float inBlk[VT6_CH * VT_BLK];
                float outBlk[VT6_CH * VT_BLK];
                int pass;
                for (pass = 0; pass < 2; ++pass) {
                    float* dst = (pass == 0) ? out2 : out2b;
                    memset(dst, 0, (size_t)VT6_CH * (size_t)n * sizeof(float));
                    if (pass == 0) {
                        pl_rt_guard_reset();
                        pl_rt_guard_enter("wp76_vt6_multich");
                    }
                    sparta_pitchShift_reset(h);
                    sparta_pitchShift_resetFactor(h, 1.0f);
                    for (pos = 0; pos < n; pos += VT_BLK) {
                        int m = (pos + VT_BLK <= n) ? VT_BLK : (n - pos);
                        int i;
                        for (i = 0; i < m; ++i) {
                            inBlk[i] = in2[pos + i];
                            inBlk[m + i] = in2[n + pos + i];
                        }
                        sparta_pitchShift_apply(h, 1.25f, m, inBlk, outBlk);
                        for (i = 0; i < m; ++i) {
                            dst[pos + i] = outBlk[i];
                            dst[n + pos + i] = outBlk[m + i];
                        }
                    }
                    if (pass == 0)
                        pl_rt_guard_exit();
                }
            }
            viol = pl_rt_guard_violation_count();
            locks = pl_rt_guard_lock_count();
            {
                const int finite = all_finite(out2, VT6_CH * n)
                                && all_finite(out2b, VT6_CH * n);
                const int detSame = (memcmp(out2, out2b,
                                            VT6_CH * (size_t)n
                                            * sizeof(float)) == 0);
                const double r0 = rms_range(out2, 0, n);
                const double r1 = rms_range(out2, n, 2 * n);
                const int nonZero = isfinite(
                    sparta_pitchShift_debug_maxAbsSumPhase(h));
                snprintf(det, sizeof(det),
                         "nCH=2: violations=%d locks=%d finite=%d det=%d "
                         "rmsL=%.4f rmsR=%.4f phaseOk=%d",
                         viol, locks, finite, detSame, r0, r1, nonZero);
                check(viol == 0 && locks == 0 && finite && detSame
                      && r0 > 1.0e-4 && r1 > 1.0e-4, "VT6c", det);
            }
            sparta_pitchShift_destroy(&h);
        }
    }
}

/* ------------------------------------------------------------------------- */

int main(void)
{
    printf("PitchLab WP-76 Vocoder-Transienten-Suite (VT1..VT6)\n");
    test_vt1_delay_invariance();
    test_vt2_burst_sharpness();
    test_vt3_nonoctave_burst_tone();
    test_vt4_zero_false_triggers();
    test_vt5_vocoder_bypass();
    test_vt6_rt_guard_and_multichannel();

    printf("\nvocoder_transients_test: %s (%d failure%s)\n",
           g_fail == 0 ? "PASS" : "FAIL", g_fail,
           g_fail == 1 ? "" : "s");
    return g_fail == 0 ? 0 : 1;
}
