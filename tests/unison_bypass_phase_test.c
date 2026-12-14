/*
 * PitchLab - WP-112: Multi-Voice Transient-Bypass Level Coupling &
 * WSOLA Unison Phase Resync tests (UB1..UB5).
 *
 * Self-contained synthetic signals, deterministic, no datasets/ dependency.
 *
 * UB1  16-voice Fixed-Stack Unison, +9 st, 1/N, Formant Preserve/Cepstrum:
 *      sibilant excess vs voiced output <= +3.5 dB on Multi-Res, Pitch-Sync
 *      and WSOLA (+15 ms Timing).
 * UB2  1-voice Free mode: transient bypass passes sibilant at ~0 dB, finite.
 * UB3  WSOLA 16-voice Unison live Pitch Drift 0 -> 15 -> 0 ct: voices
 *      re-lock (|dbC - dbA| < 1.5 dB) with a click-free 2.0..2.3 s transition.
 * UB4  Active drift stays decorrelated; a 3-voice chord is deterministic.
 * UB5  UB1 + UB3 under RT-Guard: 0 allocations, 0 NaN/Inf, bit-identical.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_voice_pool.h"
#include "sparta_pitch_shift.h"
#include "support/pl_rt_guard.h"

#define UB_PI      ( 3.14159265358979323846 )
#define UB_SR      ( 48000.0 )
#define UB_BLK     ( 128 )

/* UB1 synthetic alternating vowel/sibilant signal (1.2 s). */
#define UB_N       ( 57600 )
#define UB_V0_END  ( 16800 ) /* 0.35 s voiced                       */
#define UB_S0_END  ( 28800 ) /* 0.25 s sibilant                     */
#define UB_V1_END  ( 45600 ) /* 0.35 s voiced                       */
#define UB_S1_END  ( 57600 ) /* 0.25 s sibilant                     */
/* Measurement windows (safe for all motor latencies < 100 ms). */
#define UB_WV_A    ( 34560 ) /* 0.72..0.85 s (inside voiced V1)     */
#define UB_WV_B    ( 40800 )
#define UB_WS_A    ( 51360 ) /* 1.07..1.17 s (inside sibilant S1)   */
#define UB_WS_B    ( 56160 )

/* UB3: 3.6 s WSOLA 16-voice unison phase-resync run. */
#define UB3_N      ( 172800 )
#define UB3_P2     ( 48000 )  /* 1.0 s: drift 0 -> 15 ct             */
#define UB3_P3     ( 96000 )  /* 2.0 s: drift 15 -> 0 ct             */
#define UB3_A0     ( 19200 )  /* pass 1 measure 0.4..0.9 s           */
#define UB3_A1     ( 43200 )
#define UB3_B0     ( 62400 )  /* pass 2 measure 1.3..1.95 s          */
#define UB3_B1     ( 93600 )
#define UB3_C0     ( 120000 ) /* pass 3 measure 2.5..3.5 s           */
#define UB3_C1     ( 168000 )
#define UB3_CLK0   ( 96000 )  /* 2.0 s                               */
#define UB3_CLK1   ( 110400 ) /* 2.3 s                               */

#define UB4_N      ( 48000 )  /* 1.0 s                               */
#define UB4_M0     ( 24000 )  /* measure 0.5..0.95 s                 */
#define UB4_M1     ( 45600 )

static int g_fail = 0;

static void check(const char* tag, int ok, const char* detail)
{
    printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", tag,
           detail != NULL ? " : " : "", detail != NULL ? detail : "");
    if (!ok)
        g_fail++;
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

static double rms_range(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (x == NULL || b <= a)
        return 0.0;
    for (i = a; i < b; ++i) {
        const double v = (double)x[i];
        s += v * v;
    }
    return sqrt(s / (double)(b - a));
}

static double db20(double r)
{
    return 20.0 * log10(r + 1.0e-30);
}

static int count_nonfinite(const float* x, int n)
{
    int i, bad = 0;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            bad++;
    return bad;
}

/* ------------------------------------------------------------------------- */
/*                         Synthetic signal helpers                          */
/* ------------------------------------------------------------------------- */

static void build_harmonic(float* dst, int n, double f0, double peakTarget)
{
    const int nH = 16;
    int i, h;
    double peak = 0.0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h <= nH; ++h) {
        const double w = 2.0 * UB_PI * f0 * (double)h / UB_SR;
        const double incS = sin(w);
        const double incC = cos(w);
        const double ph0 = 0.17 * (double)h;
        double sn = sin(ph0);
        double cs = cos(ph0);
        const double g = 1.0 / (double)h;
        for (i = 0; i < n; ++i) {
            const double ns = sn * incC + cs * incS;
            const double nc = cs * incC - sn * incS;
            dst[i] = (float)((double)dst[i] + g * sn);
            sn = ns;
            cs = nc;
        }
    }
    for (i = 0; i < n; ++i) {
        if (fabs((double)dst[i]) > peak)
            peak = fabs((double)dst[i]);
    }
    if (peak > 1.0e-12) {
        const double g = peakTarget / peak;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static void copy_with_fade(float* dst, int start, int len, const float* src,
                           double gain, int fade)
{
    int i;
    for (i = 0; i < len; ++i) {
        double w = 1.0;
        if (i < fade)
            w = 0.5 - 0.5 * cos(UB_PI * (double)i / (double)fade);
        else if (i >= len - fade)
            w = 0.5 - 0.5 * cos(UB_PI * (double)(len - 1 - i) / (double)fade);
        dst[start + i] = (float)((double)src[start + i] * gain * w);
    }
}

static void build_ub1_signal(float* sig)
{
    static float vow[UB_N];
    static float noi[UB_N];
    double vowRms, noiRms, sibGain;
    double w0, cs, sn, alpha, a0, b0, b1, b2, a1, a2;
    double z1 = 0.0, z2 = 0.0;
    unsigned int seed = 0x9e3779b9u;
    int i;

    build_harmonic(vow, UB_N, 140.0, 0.28);
    vowRms = rms_range(vow, 4800, 15000);

    /* Deterministic 5-kHz bandpass noise (biquad, Q = 2). */
    w0 = 2.0 * UB_PI * 5000.0 / UB_SR;
    cs = cos(w0);
    sn = sin(w0);
    alpha = sn / 4.0;
    a0 = 1.0 + alpha;
    b0 = alpha / a0;
    b1 = 0.0;
    b2 = -alpha / a0;
    a1 = (-2.0 * cs) / a0;
    a2 = (1.0 - alpha) / a0;
    for (i = 0; i < UB_N; ++i) {
        double x, y;
        seed = seed * 1664525u + 1013904223u;
        x = (double)(seed >> 8) / 8388608.0 - 1.0;
        y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        noi[i] = (float)y;
    }
    noiRms = rms_range(noi, 0, UB_N);
    sibGain = (noiRms > 1.0e-12)
        ? (vowRms / noiRms) * pow(10.0, -5.0 / 20.0) : 0.0;

    memset(sig, 0, (size_t)UB_N * sizeof(float));
    copy_with_fade(sig, 0, UB_V0_END, vow, 1.0, 240);
    copy_with_fade(sig, UB_V0_END, UB_S0_END - UB_V0_END, noi, sibGain, 240);
    copy_with_fade(sig, UB_S0_END, UB_V1_END - UB_S0_END, vow, 1.0, 240);
    copy_with_fade(sig, UB_V1_END, UB_S1_END - UB_V1_END, noi, sibGain, 240);
}

/* ------------------------------------------------------------------------- */
/*                            Instance helpers                               */
/* ------------------------------------------------------------------------- */

static PL_Instance* make_instance(const PL_ParamBlock* pb, int maxBlock)
{
    PL_Instance* inst = pl_instance_create();
    int i;
    if (inst == NULL)
        return NULL;
    if (pl_instance_prepare(inst, UB_SR, maxBlock, 1, 1, pb) != 0) {
        pl_instance_destroy(&inst);
        return NULL;
    }
    pl_instance_set_param(inst, PL_PARAM_MAX_VOICES,
                          (double)pb->value[PL_PARAM_MAX_VOICES]);
    for (i = 0; i < 8; ++i)
        pl_instance_service(inst);
    return inst;
}

static void process_buffer(PL_Instance* inst, PL_ParamBlock* pb,
                           const float* in, float* out, int n, int guard)
{
    int pos = 0;
    if (guard) {
        pl_rt_guard_reset();
        pl_rt_guard_enter("wp112_unison_bypass_phase");
    }
    while (pos < n) {
        float inL[UB_BLK];
        float outL[UB_BLK];
        const float* ip[1];
        float* op[1];
        int nb = n - pos;
        int i;
        if (nb > UB_BLK)
            nb = UB_BLK;
        for (i = 0; i < nb; ++i)
            inL[i] = in[pos + i];
        ip[0] = inL;
        op[0] = outL;
        pb->generation++;
        pl_instance_begin_block(inst, pb);
        pl_instance_process(inst, ip, op, 1, 1, nb,
                            NULL, 0, NULL, 0, NULL);
        for (i = 0; i < nb; ++i)
            out[pos + i] = outL[i];
        pos += nb;
    }
    if (guard)
        pl_rt_guard_exit();
}

static void configure_fixed_unison(PL_ParamBlock* pb, int motor,
                                   int nVoices, float semis,
                                   int formantMode, int formantModel,
                                   float humAmount, float humTiming)
{
    int i;
    block_defaults(pb);
    pb->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK;
    pb->value[PL_PARAM_FFT_SIZE] = 0.0f;      /* 1024 */
    pb->value[PL_PARAM_OVERSAMPLING] = 0.0f;  /* 4x */
    pb->value[PL_PARAM_GLIDE_MS] = 0.0f;
    pb->value[PL_PARAM_DRY_WET] = 100.0f;
    pb->value[PL_PARAM_SPREAD] = 0.0f;
    pb->value[PL_PARAM_PITCH_SEMITONES] = semis;
    pb->value[PL_PARAM_MAX_VOICES] = (float)nVoices;
    pb->value[PL_PARAM_VOICE_MIX] = 0.0f;     /* 1/N */
    pb->value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    pb->value[PL_PARAM_FORMANT_MODE] = (float)formantMode;
    pb->value[PL_PARAM_FORMANT_MODEL] = (float)formantModel;
    pb->value[PL_PARAM_FORMANT_LOOKAHEAD] = 0.0f;
    pb->value[PL_PARAM_STACK_FILL] = 1.0f;
    pb->value[PL_PARAM_STACK_SLOT_1] = 0.0f;
    for (i = 1; i < PL_STACK_MAX_SLOTS; ++i)
        pb->value[PL_PARAM_STACK_SLOT_1 + i] = (float)PL_STACK_SLOT_OFF;
    pb->value[PL_PARAM_HUMANIZE_AMOUNT] = humAmount;
    pb->value[PL_PARAM_HUMANIZE_TIMING_MS] = humTiming;
    pb->value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_SCOOP] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_DYNAMICS] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = 0.0f;
    pb->value[PL_PARAM_HUMANIZE_RETRIGGER_MS] = 0.0f;
    pb->value[PL_PARAM_VOICE_CHARACTER] = 0.0f;
}

static int run_ub1_motor(const float* sig, int motor, int timing,
                         float* out, int guard)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    int nonFinite;
    const int ceps = pl_voice_pool_formant_cepstrum_index();
    configure_fixed_unison(&pb, motor, 16, 9.0f,
                           SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, ceps,
                           timing ? 100.0f : 0.0f,
                           timing ? 15.0f : 0.0f);
    inst = make_instance(&pb, UB_BLK);
    if (inst == NULL)
        return 1;
    process_buffer(inst, &pb, sig, out, UB_N, guard);
    nonFinite = count_nonfinite(out, UB_N);
    pl_instance_destroy(&inst);
    return nonFinite;
}

/* ------------------------------------------------------------------------- */
/*                       UB1: Multi-voice TB level balance                   */
/* ------------------------------------------------------------------------- */

static float g_sig[UB_N];
static float g_ub1_ref[3][UB_N];
static float g_ub3_sig[UB3_N];
static float g_ub3_ref[UB3_N];

static void test_ub1(void)
{
    static const int motors[3] = {
        PL_VOICE_MOTOR_MULTIRES, PL_VOICE_MOTOR_PSYNC, PL_VOICE_MOTOR_WSOLA
    };
    static const int timing[3] = { 0, 0, 1 };
    static const char* const names[3] = {
        "UB1a Multi-Res", "UB1b Pitch-Sync", "UB1c WSOLA +15ms"
    };
    const double dv = rms_range(g_sig, UB_WV_A, UB_WV_B);
    const double ds = rms_range(g_sig, UB_WS_A, UB_WS_B);
    int k;

    printf("\n-- UB1 Multi-Voice Transient-Bypass Level Balance --\n");
    for (k = 0; k < 3; ++k) {
        float* out = g_ub1_ref[k];
        char det[220];
        int nonFinite = run_ub1_motor(g_sig, motors[k], timing[k], out, 0);
        double wv = rms_range(out, UB_WV_A, UB_WV_B);
        double ws = rms_range(out, UB_WS_A, UB_WS_B);
        double excess = (db20(ws) - db20(wv)) - (db20(ds) - db20(dv));
        int ok = nonFinite == 0 && wv > 1.0e-7 && ws > 1.0e-7
                 && isfinite(excess) && excess <= 3.5;
        snprintf(det, sizeof(det),
                 "dry V=%.1f S=%.1f dB, wet V=%.1f S=%.1f dB, "
                 "excess=%+.2f dB, nan=%d",
                 db20(dv), db20(ds), db20(wv), db20(ws), excess, nonFinite);
        check(names[k], ok, det);
    }
}

/* ------------------------------------------------------------------------- */
/*                  UB2: 1-voice transient-bypass preservation               */
/* ------------------------------------------------------------------------- */

static void test_ub2(void)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    static float out[UB_N];
    int activeVoices = -1;
    int nonFinite;
    double wet, dry, diff;
    char det[220];
    const int ceps = pl_voice_pool_formant_cepstrum_index();

    printf("\n-- UB2 1-Voice Transient-Bypass Preservation --\n");
    block_defaults(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
    pb.value[PL_PARAM_FFT_SIZE] = 0.0f;
    pb.value[PL_PARAM_OVERSAMPLING] = 0.0f;
    pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_SPREAD] = 0.0f;
    pb.value[PL_PARAM_PITCH_SEMITONES] = 9.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 4.0f;
    pb.value[PL_PARAM_VOICE_MIX] = 0.0f; /* 1/N */
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_MULTIRES;
    pb.value[PL_PARAM_FORMANT_MODE] =
        (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
    pb.value[PL_PARAM_FORMANT_MODEL] = (float)ceps;
    pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;

    inst = make_instance(&pb, UB_BLK);
    if (inst == NULL) {
        check("UB2", 0, "instance");
        return;
    }
    process_buffer(inst, &pb, g_sig, out, UB_N, 0);
    {
        PL_UiState ui;
        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(inst, &ui);
        activeVoices = ui.activeVoices;
    }
    pl_instance_destroy(&inst);

    nonFinite = count_nonfinite(out, UB_N);
    wet = rms_range(out, UB_WS_A, UB_WS_B);
    dry = rms_range(g_sig, UB_WS_A, UB_WS_B);
    diff = db20(wet) - db20(dry);
    snprintf(det, sizeof(det),
             "activeVoices=%d wetSib=%.2f dB drySib=%.2f dB diff=%+.2f dB "
             "nan=%d",
             activeVoices, db20(wet), db20(dry), diff, nonFinite);
    check("UB2", activeVoices == 1 && nonFinite == 0 && wet > 1.0e-7
                && fabs(diff) <= 2.0, det);
}

/* ------------------------------------------------------------------------- */
/*                UB3: WSOLA 16-voice unison phase resync                    */
/* ------------------------------------------------------------------------- */

static int render_ub3(float* out, int guard)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    int pos = 0;
    int nonFinite = 0;

    configure_fixed_unison(&pb, PL_VOICE_MOTOR_WSOLA, 16, 9.0f,
                           SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 0,
                           100.0f, 0.0f);
    inst = make_instance(&pb, UB_BLK);
    if (inst == NULL)
        return 1;

    if (guard) {
        pl_rt_guard_reset();
        pl_rt_guard_enter("wp112_ub3");
    }
    while (pos + UB_BLK <= UB3_N) {
        float inL[UB_BLK];
        float outL[UB_BLK];
        const float* ip[1];
        float* op[1];
        int i;
        if (pos == UB3_P2) {
            pl_instance_set_param(inst, PL_PARAM_HUMANIZE_DETUNE_CENTS, 15.0);
            pb.value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 15.0f;
        }
        if (pos == UB3_P3) {
            pl_instance_set_param(inst, PL_PARAM_HUMANIZE_DETUNE_CENTS, 0.0);
            pb.value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 0.0f;
        }
        for (i = 0; i < UB_BLK; ++i)
            inL[i] = g_ub3_sig[pos + i];
        ip[0] = inL;
        op[0] = outL;
        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, ip, op, 1, 1, UB_BLK,
                            NULL, 0, NULL, 0, NULL);
        for (i = 0; i < UB_BLK; ++i) {
            out[pos + i] = outL[i];
            if (!isfinite(out[pos + i]))
                nonFinite++;
        }
        pos += UB_BLK;
    }
    if (guard)
        pl_rt_guard_exit();
    pl_instance_destroy(&inst);
    return nonFinite;
}

static void test_ub3(void)
{
    static float out[UB3_N];
    int nonFinite;
    double dbA, dbB, dbC, maxJump = 0.0;
    int i;
    char det[260];

    printf("\n-- UB3 WSOLA 16-Voice Unison Phase Resync --\n");
    nonFinite = render_ub3(out, 0);
    memcpy(g_ub3_ref, out, sizeof(out));

    dbA = db20(rms_range(out, UB3_A0, UB3_A1));
    dbB = db20(rms_range(out, UB3_B0, UB3_B1));
    dbC = db20(rms_range(out, UB3_C0, UB3_C1));
    for (i = UB3_CLK0 + 1; i <= UB3_CLK1 && i < UB3_N; ++i) {
        const double d = fabs((double)out[i] - (double)out[i - 1]);
        if (d > maxJump)
            maxJump = d;
    }

    snprintf(det, sizeof(det),
             "dbA=%.2f dbB=%.2f dbC=%.2f (dB, %.1f ms signal) nan=%d",
             dbA, dbB, dbC, (double)UB3_N * 1000.0 / UB_SR, nonFinite);
    check("UB3a drift decorrelates", nonFinite == 0
          && dbA > -80.0 && dbB < dbA - 6.0, det);

    snprintf(det, sizeof(det),
             "drop=%+.2f dB -> recovery |dbC-dbA|=%.2f dB (limit 1.5)",
             dbB - dbA, fabs(dbC - dbA));
    check("UB3b resync recovers coherence",
          isfinite(dbC) && fabs(dbC - dbA) < 1.5, det);

    snprintf(det, sizeof(det), "max |x[n]-x[n-1]| = %.4f (limit 0.35)",
             maxJump);
    check("UB3c click-free resync transition", maxJump <= 0.35, det);
}

/* ------------------------------------------------------------------------- */
/*               UB4: Active-drift & chord non-interference                  */
/* ------------------------------------------------------------------------- */

static int run_drift_case(float detune, float* out)
{
    PL_ParamBlock pb;
    int nonFinite;
    configure_fixed_unison(&pb, PL_VOICE_MOTOR_WSOLA, 16, 9.0f,
                           SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 0,
                           100.0f, 0.0f);
    pb.value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = detune;
    {
        PL_Instance* inst = make_instance(&pb, UB_BLK);
        if (inst == NULL)
            return 1;
        process_buffer(inst, &pb, g_ub3_sig, out, UB4_N, 0);
        nonFinite = count_nonfinite(out, UB4_N);
        pl_instance_destroy(&inst);
    }
    return nonFinite;
}

static int run_chord_case(float* out, int* activeVoices)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    int nonFinite;
    const int ceps = pl_voice_pool_formant_cepstrum_index();
    block_defaults(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK;
    pb.value[PL_PARAM_FFT_SIZE] = 0.0f;
    pb.value[PL_PARAM_OVERSAMPLING] = 0.0f;
    pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_SPREAD] = 0.0f;
    pb.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 8.0f;
    pb.value[PL_PARAM_VOICE_MIX] = 0.0f;
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_WSOLA;
    pb.value[PL_PARAM_FORMANT_MODE] =
        (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
    pb.value[PL_PARAM_FORMANT_MODEL] = (float)ceps;
    pb.value[PL_PARAM_STACK_FILL] = 0.0f;
    pb.value[PL_PARAM_STACK_SLOT_1] = 0.0f;
    pb.value[PL_PARAM_STACK_SLOT_2] = 4.0f;
    pb.value[PL_PARAM_STACK_SLOT_3] = 7.0f;
    pb.value[PL_PARAM_STACK_SLOT_4] = (float)PL_STACK_SLOT_OFF;
    pb.value[PL_PARAM_STACK_SLOT_5] = (float)PL_STACK_SLOT_OFF;
    pb.value[PL_PARAM_STACK_SLOT_6] = (float)PL_STACK_SLOT_OFF;
    pb.value[PL_PARAM_STACK_SLOT_7] = (float)PL_STACK_SLOT_OFF;
    pb.value[PL_PARAM_STACK_SLOT_8] = (float)PL_STACK_SLOT_OFF;
    pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
    pb.value[PL_PARAM_VOICE_CHARACTER] = 0.0f;

    inst = make_instance(&pb, UB_BLK);
    if (inst == NULL)
        return 1;
    process_buffer(inst, &pb, g_ub3_sig, out, UB4_N, 0);
    if (activeVoices != NULL) {
        PL_UiState ui;
        memset(&ui, 0, sizeof(ui));
        pl_instance_get_ui(inst, &ui);
        *activeVoices = ui.activeVoices;
    }
    nonFinite = count_nonfinite(out, UB4_N);
    pl_instance_destroy(&inst);
    return nonFinite;
}

static void test_ub4(void)
{
    static float outLock[UB4_N];
    static float outDrift[UB4_N];
    static float chordA[UB4_N];
    static float chordB[UB4_N];
    int nfLock, nfDrift, nfChord, activeVoices = -1;
    double dbLock, dbDrift;
    char det[240];

    printf("\n-- UB4 Active-Drift & Chord Non-Interference --\n");
    nfLock = run_drift_case(0.0f, outLock);
    nfDrift = run_drift_case(15.0f, outDrift);
    dbLock = db20(rms_range(outLock, UB4_M0, UB4_M1));
    dbDrift = db20(rms_range(outDrift, UB4_M0, UB4_M1));
    snprintf(det, sizeof(det),
             "lock=%.2f dB drift=%.2f dB diff=%+.2f dB nan=%d/%d",
             dbLock, dbDrift, dbDrift - dbLock, nfLock, nfDrift);
    check("UB4a active drift stays decorrelated",
          nfLock == 0 && nfDrift == 0 && dbDrift < dbLock - 6.0, det);

    nfChord = run_chord_case(chordA, &activeVoices);
    (void)run_chord_case(chordB, NULL);
    {
        const int identical = memcmp(chordA, chordB, sizeof(chordA)) == 0;
        const double rms = rms_range(chordA, 0, UB4_N);
        snprintf(det, sizeof(det),
                 "voices=%d rms=%.4f nan=%d identical=%d",
                 activeVoices, rms, nfChord, identical);
        check("UB4b 3-voice chord deterministic & unaffected",
              activeVoices == 3 && nfChord == 0 && identical
              && rms > 1.0e-4, det);
    }
}

/* ------------------------------------------------------------------------- */
/*                UB5: Determinism, RT-Guard & NaN/Inf safety               */
/* ------------------------------------------------------------------------- */

static void test_ub5(void)
{
    static const int motors[3] = {
        PL_VOICE_MOTOR_MULTIRES, PL_VOICE_MOTOR_PSYNC, PL_VOICE_MOTOR_WSOLA
    };
    static const int timing[3] = { 0, 0, 1 };
    static float tmp[UB_N];
    static float tmp3[UB3_N];
    int k;

    printf("\n-- UB5 Determinism, RT-Guard & NaN/Inf Safety --\n");
    for (k = 0; k < 3; ++k) {
        char tag[32];
        char det[200];
        int nonFinite = run_ub1_motor(g_sig, motors[k], timing[k], tmp, 1);
        const int violations = pl_rt_guard_violation_count();
        const int identical = memcmp(tmp, g_ub1_ref[k], sizeof(tmp)) == 0;
        snprintf(tag, sizeof(tag), "UB5a%c RT-guard UB1", 'a' + k);
        snprintf(det, sizeof(det),
                 "violations=%d nan=%d bit-identical=%d",
                 violations, nonFinite, identical);
        check(tag, violations == 0 && nonFinite == 0 && identical, det);
    }
    {
        int nonFinite = render_ub3(tmp3, 1);
        const int violations = pl_rt_guard_violation_count();
        const int identical = memcmp(tmp3, g_ub3_ref, sizeof(tmp3)) == 0;
        char det[200];
        snprintf(det, sizeof(det),
                 "violations=%d nan=%d bit-identical=%d",
                 violations, nonFinite, identical);
        check("UB5b RT-guard UB3",
              violations == 0 && nonFinite == 0 && identical, det);
    }
}

/* ------------------------------------------------------------------------- */

int main(void)
{
    build_ub1_signal(g_sig);
    build_harmonic(g_ub3_sig, UB3_N, 130.0, 0.25);

    test_ub1();
    test_ub2();
    test_ub3();
    test_ub4();
    test_ub5();

    printf("\nunison_bypass_phase_test: %s (%d failure%s)\n",
           g_fail == 0 ? "PASS" : "FAIL", g_fail, g_fail == 1 ? "" : "s");
    return g_fail == 0 ? 0 : 1;
}
