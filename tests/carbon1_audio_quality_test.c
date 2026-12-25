/*
 * PitchLab - Carbon Audit Package 1: Audio Quality Tests (Q1..Q4)
 *
 * Pure C11, deterministic, synthetic, RT-Guard verified. Covers the four
 * audio-quality fixes at 128/256 host block sizes (48 kHz):
 *
 *   Q1 (T1-2) WSOLA up-pitch transient-bypass alignment: effective delay
 *             (836 @ +12 st) is applied, TB-injected sibilant burst arrives
 *             aligned with WSOLA's onset (flam < 3.5 ms), no regression at
 *             0 st / -7 st, zero RT violations.
 *   Q2 (T2-3) PL_Humanize 4-point Catmull-Rom fractional delay: at 12.5
 *             samples, 8 kHz loss >= -0.4 dB and 12 kHz loss >= -1.3 dB
 *             (the old 2-point linear read lost -3.01 dB @ 12 kHz),
 *             amount=0 stays bit-identical, zero NaN/Inf/RT violations.
 *   Q3 (T2-1) PSOLA/WSOLA anti-aliasing transition at factor 1.05: worst
 *             gain across 14..17 kHz >= -3.0 dB (old parallel BW4 notched),
 *             factor 2.0 (3k->6k) SNR > 100 dB, factor 1.0 transparent.
 *   Q4 (T1-1) Pitch-Sync FFT zero-phase centering + rigid peak phase
 *             locking: harmonic vowel RMS within +-1.5 dB and mean H1..H6
 *             error <= 1.5 dB for 137/220/330 Hz x 0.75/1.0/1.25/1.5/2.0;
 *             impulse latency exact with peak > 0.95; dynamic glide finite
 *             with envMod < 3.5 dB.
 */
#include "pl_poly_engine.h"
#include "pl_wsola.h"
#include "pl_psola.h"
#include "pl_psync.h"
#include "pl_humanize.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SR 48000
#define PI 3.14159265358979323846

static const int kBlk[2] = {128, 256};
static int g_fail = 0;

static void check(int cond, const char* id, const char* msg)
{
    printf("  [%s] %-4s %s\n", cond ? "PASS" : "FAIL", id, msg ? msg : "");
    if (!cond) ++g_fail;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i])) return 0;
    return 1;
}

static double rms_range(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (b <= a) return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

/* Cached Hann window so repeated Goertzel evaluations stay cheap. */
static double* g_win = NULL;
static int g_winLen = 0;

static const double* hann_window(int len)
{
    int i;
    if (len <= 1) return NULL;
    if (g_win != NULL && g_winLen == len) return g_win;
    free(g_win);
    g_win = (double*)malloc((size_t)len * sizeof(double));
    g_winLen = 0;
    if (g_win == NULL) return NULL;
    for (i = 0; i < len; ++i)
        g_win[i] = 0.5 - 0.5 * cos(2.0 * PI * (double)i / (double)(len - 1));
    g_winLen = len;
    return g_win;
}

static double goertzel_hann(const float* x, int from, int len, double hz)
{
    const double* win = hann_window(len);
    const double w = 2.0 * PI * hz / (double)SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    if (win == NULL) return 0.0;
    for (i = 0; i < len; ++i) {
        s0 = (double)x[from + i] * win[i] + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static int cmp_double(const void* a, const void* b)
{
    const double da = *(const double*)a;
    const double db = *(const double*)b;
    return (da < db) ? -1 : ((da > db) ? 1 : 0);
}

/* ========================================================================= */
/* Q1: WSOLA up-pitch transient-bypass alignment                             */
/* ========================================================================= */

#define Q1_N (SR)
#define Q1_BURST_START (4800)
#define Q1_BURST_LEN (480)
#define Q1_VOWEL_END (19200)
#define Q1_ENV_W (144)

static void q1_signal(float* in, int n)
{
    int i;
    memset(in, 0, (size_t)n * sizeof(float));
    for (i = Q1_BURST_START; i < Q1_BURST_START + Q1_BURST_LEN; ++i)
        in[i] = (float)(0.5 * sin(2.0 * PI * 8000.0 * (double)i / (double)SR));
    for (i = Q1_BURST_START + Q1_BURST_LEN; i < Q1_VOWEL_END; ++i)
        in[i] = (float)(0.4 * sin(2.0 * PI * 200.0 * (double)i / (double)SR));
}

static int q1_render(const float* in, float* out, int n, int blk, int semis, int tbOn)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    const float* pin[1];
    float* pout[1];
    int pos, lat;
    const int note = 69 + semis;

    memset(out, 0, (size_t)n * sizeof(float));
    if (eng == NULL) return -1;
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_set_transient_bypass(eng, tbOn);
    pl_poly_engine_prepare(eng, (double)SR, 1, blk);
    pl_poly_engine_hold_note(eng, note);
    lat = pl_poly_engine_get_latency(eng);

    for (pos = 0; pos + blk <= n; pos += blk) {
        const int voiced = (pos >= Q1_BURST_START + Q1_BURST_LEN) ? 1 : 0;
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_rt_guard_enter("carbon1 Q1");
        pl_poly_engine_set_detected_f0(eng, 200.0f, voiced);
        pl_poly_engine_process(eng, pin, pout, 1, blk);
        pl_rt_guard_exit();
    }
    pl_poly_engine_destroy(&eng);
    return lat;
}

static int q1_find_onset(const float* x, int n, int from, double hz, double thr)
{
    double ck[Q1_ENV_W], sk[Q1_ENV_W];
    int i, t;
    for (i = 0; i < Q1_ENV_W; ++i) {
        ck[i] = cos(2.0 * PI * hz * (double)i / (double)SR);
        sk[i] = sin(2.0 * PI * hz * (double)i / (double)SR);
    }
    for (t = from; t + Q1_ENV_W <= n; ++t) {
        double sc = 0.0, ss = 0.0;
        for (i = 0; i < Q1_ENV_W; ++i) {
            const double v = (double)x[t + i];
            sc += v * ck[i];
            ss += v * sk[i];
        }
        if (2.0 * sqrt(sc * sc + ss * ss) / (double)Q1_ENV_W > thr) return t + Q1_ENV_W / 2;
    }
    return -1;
}

static void test_q1_wsola_tb_alignment(void)
{
    const int nom = pl_wsola_effective_delay((double)SR, 1.0);
    const int eff2 = pl_wsola_effective_delay((double)SR, 2.0);
    const double facM7 = pow(2.0, -7.0 / 12.0);
    const int effM7 = pl_wsola_effective_delay((double)SR, facM7);
    float* in = (float*)calloc((size_t)Q1_N, sizeof(float));
    float* on = (float*)calloc((size_t)Q1_N, sizeof(float));
    float* off = (float*)calloc((size_t)Q1_N, sizeof(float));
    float* on0 = (float*)calloc((size_t)Q1_N, sizeof(float));
    float* off0 = (float*)calloc((size_t)Q1_N, sizeof(float));
    float* onM7 = (float*)calloc((size_t)Q1_N, sizeof(float));
    int bi;
    char msg[224];

    printf("Q1  WSOLA up-pitch transient-bypass alignment\n");
    check(in != NULL && on != NULL && off != NULL && on0 != NULL && off0 != NULL && onM7 != NULL,
          "Q1a", "allocation");
    if (in == NULL || on == NULL || off == NULL || on0 == NULL || off0 == NULL || onM7 == NULL) {
        free(in);
        free(on);
        free(off);
        free(on0);
        free(off0);
        free(onM7);
        return;
    }
    q1_signal(in, Q1_N);

    snprintf(msg, sizeof(msg), "eff(2.0)=%d eff(1.0)=%d eff(2^-7/12)=%d nom=%d", eff2, nom, effM7,
             pl_wsola_nominal_latency((double)SR));
    check(eff2 == 836 && nom == pl_wsola_nominal_latency((double)SR) && effM7 == nom, "Q1b", msg);

    pl_rt_guard_reset();
    for (bi = 0; bi < 2; ++bi) {
        const int blk = kBlk[bi];
        int t8, tw, t8_0, tw_0, t8_m7, lat12;
        double flam, flam0;

        lat12 = q1_render(in, on, Q1_N, blk, 12, 1);
        q1_render(in, off, Q1_N, blk, 12, 0);
        q1_render(in, on0, Q1_N, blk, 0, 1);
        q1_render(in, off0, Q1_N, blk, 0, 0);
        q1_render(in, onM7, Q1_N, blk, -7, 1);
        (void)lat12;

        t8 = q1_find_onset(on, Q1_N, Q1_BURST_START, 8000.0, 0.2);
        tw = q1_find_onset(off, Q1_N, Q1_BURST_START, 16000.0, 0.2);
        flam = (double)(t8 - tw) * 1000.0 / (double)SR;
        snprintf(msg, sizeof(msg), "blk=%d +12 st: TB8k=%d WSOLA16k=%d flam=%+.2f ms (<3.5)", blk,
                 t8, tw, flam);
        check(t8 >= 0 && tw >= 0 && fabs(flam) < 3.5, "Q1c", msg);

        t8_0 = q1_find_onset(on0, Q1_N, Q1_BURST_START, 8000.0, 0.2);
        tw_0 = q1_find_onset(off0, Q1_N, Q1_BURST_START, 8000.0, 0.2);
        flam0 = (double)(t8_0 - tw_0) * 1000.0 / (double)SR;
        snprintf(msg, sizeof(msg), "blk=%d 0 st: TB8k=%d WSOLA8k=%d flam=%+.2f ms (<3.5)", blk,
                 t8_0, tw_0, flam0);
        check(t8_0 >= 0 && tw_0 >= 0 && fabs(flam0) < 3.5, "Q1d", msg);

        snprintf(msg, sizeof(msg), "blk=%d TB delay shift %+d samp (effective delta %+d, tol 16)",
                 blk, t8 - t8_0, eff2 - nom);
        check(abs((t8 - t8_0) - (eff2 - nom)) <= 16, "Q1e", msg);

        t8_m7 = q1_find_onset(onM7, Q1_N, Q1_BURST_START, 8000.0, 0.2);
        snprintf(msg, sizeof(msg), "blk=%d -7 st: TB8k=%d (0 st %d, no-regression tol 1)", blk,
                 t8_m7, t8_0);
        check(t8_m7 >= 0 && abs(t8_m7 - t8_0) <= 1, "Q1f", msg);

        snprintf(msg, sizeof(msg), "blk=%d outputs finite=%d/%d/%d/%d/%d", blk,
                 all_finite(on, Q1_N), all_finite(off, Q1_N), all_finite(on0, Q1_N),
                 all_finite(off0, Q1_N), all_finite(onM7, Q1_N));
        check(all_finite(on, Q1_N) && all_finite(off, Q1_N) && all_finite(on0, Q1_N) &&
                  all_finite(off0, Q1_N) && all_finite(onM7, Q1_N),
              "Q1g", msg);
    }
    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT violations=%d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "Q1h", msg);
    }

    free(in);
    free(on);
    free(off);
    free(on0);
    free(off0);
    free(onM7);
}

/* ========================================================================= */
/* Q2: PL_Humanize 4-point Catmull-Rom fractional delay                      */
/* ========================================================================= */

static double q2_measure(double hz, int blk, double timingMs, int voice, double* delaySamplesOut,
                         int* finiteOut)
{
    const int n = SR;
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int pos, i, finite = 1;

    if (h == NULL || in == NULL || out == NULL) {
        free(in);
        free(out);
        pl_humanize_destroy(&h);
        *delaySamplesOut = 0.0;
        *finiteOut = 0;
        return -999.0;
    }
    memset(&p, 0, sizeof(p));
    p.amount = 1.0f;
    p.timingMs = (float)timingMs;
    pl_humanize_prepare(h, (double)SR);
    pl_humanize_set_params(h, &p);

    for (pos = 0; pos < n; pos += blk) {
        const int len = (n - pos < blk) ? (n - pos) : blk;
        pl_rt_guard_enter("carbon1 Q2");
        pl_humanize_tick_frame(h, len, (uint16_t)(1u << voice));
        for (i = 0; i < len; ++i) {
            const float raw = (float)(0.5 * sin(2.0 * PI * hz * (double)(pos + i) / (double)SR));
            in[pos + i] = raw;
            out[pos + i] = pl_humanize_process_sample(h, voice, raw);
            if (!isfinite(out[pos + i])) finite = 0;
        }
        pl_rt_guard_exit();
    }
    {
        float cents[PL_HUMANIZE_MAX_VOICES];
        float delayMs[PL_HUMANIZE_MAX_VOICES];
        float fp[PL_HUMANIZE_MAX_VOICES];
        float gain[PL_HUMANIZE_MAX_VOICES];
        pl_humanize_get_telemetry(h, cents, delayMs, fp, gain);
        *delaySamplesOut = (double)delayMs[voice] * 0.001 * (double)SR;
    }
    pl_rt_guard_enter("carbon1 Q2 nan");
    if (!isfinite(pl_humanize_process_sample(h, 0, NAN))) finite = 0;
    if (!isfinite(pl_humanize_process_sample(h, 0, INFINITY))) finite = 0;
    if (!isfinite(pl_humanize_process_sample(h, 0, -INFINITY))) finite = 0;
    pl_rt_guard_exit();
    *finiteOut = finite;

    {
        const double ampIn = goertzel_hann(in, SR / 2, SR / 2, hz);
        const double ampOut = goertzel_hann(out, SR / 2, SR / 2, hz);
        const double gainDb = 20.0 * log10((ampOut + 1e-30) / (ampIn + 1e-30));
        pl_humanize_destroy(&h);
        free(in);
        free(out);
        return gainDb;
    }
}

static void test_q2_humanize_hermite(void)
{
    /* Default deterministic timing fraction of voice 1 is 0.28. Pick the
     * timing spread so voice 1 lands on exactly 12.5 samples @ 48 kHz. */
    const double timingMs = 12.5 / (0.28 * (double)SR * 0.001);
    int bi;
    char msg[224];

    printf("Q2  PL_Humanize 4-point Catmull-Rom delay (d=12.5 samples)\n");
    pl_rt_guard_reset();
    for (bi = 0; bi < 2; ++bi) {
        const int blk = kBlk[bi];
        double d8 = 0.0, d12 = 0.0;
        int fin8 = 0, fin12 = 0;
        double g8, g12;

        g8 = q2_measure(8000.0, blk, timingMs, 1, &d8, &fin8);
        g12 = q2_measure(12000.0, blk, timingMs, 1, &d12, &fin12);

        snprintf(msg, sizeof(msg), "blk=%d delay=%.3f / %.3f samp (want 12.5)", blk, d8, d12);
        check(fabs(d8 - 12.5) < 0.1 && fabs(d12 - 12.5) < 0.1, "Q2a", msg);

        snprintf(msg, sizeof(msg), "blk=%d 8 kHz gain=%+.3f dB (>=-0.4)", blk, g8);
        check(g8 >= -0.4, "Q2b", msg);

        snprintf(msg, sizeof(msg), "blk=%d 12 kHz gain=%+.3f dB (>=-1.3)", blk, g12);
        check(g12 >= -1.3, "Q2c", msg);

        snprintf(msg, sizeof(msg), "blk=%d finite8=%d finite12=%d", blk, fin8, fin12);
        check(fin8 && fin12, "Q2d", msg);
    }

    /* amount = 0 is a bit-identical bypass. */
    {
        PL_Humanize* h = pl_humanize_create();
        PL_HumanizeParams p;
        static const float vals[6] = {0.0f, 0.25f, -0.75f, 1.0f, 1e-9f, -3.5f};
        int i, ok = 1;
        memset(&p, 0, sizeof(p));
        p.amount = 0.0f;
        p.timingMs = 20.0f;
        pl_humanize_prepare(h, (double)SR);
        pl_humanize_set_params(h, &p);
        for (i = 0; i < 6; ++i) {
            const float y = pl_humanize_process_sample(h, i % PL_HUMANIZE_MAX_VOICES, vals[i]);
            if (memcmp(&y, &vals[i], sizeof(float)) != 0) ok = 0;
        }
        pl_humanize_destroy(&h);
        check(ok, "Q2e", "amount=0 bit-identical bypass");
    }
    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT violations=%d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "Q2f", msg);
    }
}

/* ========================================================================= */
/* Q3: PSOLA & WSOLA anti-aliasing transition                                */
/* ========================================================================= */

static int q3_render(int motor, const float* in, float* out, int n, int blk, float factor,
                     float period, int* latOut)
{
    int pos;
    memset(out, 0, (size_t)n * sizeof(float));
    if (motor == 0) {
        PL_PsolaVoice* v = pl_psola_voice_create(1, (double)SR, blk);
        if (v == NULL) return 0;
        pl_psola_voice_prepare(v, (double)SR, 1, blk);
        pl_psola_voice_set_period(v, period);
        pl_psola_voice_set_factor(v, factor);
        if (latOut != NULL) *latOut = pl_psola_voice_latency(v);
        for (pos = 0; pos < n; pos += blk) {
            const int len = (n - pos < blk) ? (n - pos) : blk;
            const float* pin[1] = {in + pos};
            float* pout[1] = {out + pos};
            pl_rt_guard_enter("carbon1 Q3 psola");
            pl_psola_voice_process(v, pin, pout, 1, len);
            pl_rt_guard_exit();
        }
        pl_psola_voice_destroy(&v);
    } else {
        PL_WsolaVoice* v = pl_wsola_voice_create(1, (double)SR, blk);
        if (v == NULL) return 0;
        pl_wsola_voice_prepare(v, (double)SR, 1, blk);
        pl_wsola_voice_reset_factor(v, factor);
        pl_wsola_voice_set_factor(v, factor);
        if (latOut != NULL) *latOut = pl_wsola_voice_latency(v);
        for (pos = 0; pos < n; pos += blk) {
            const int len = (n - pos < blk) ? (n - pos) : blk;
            const float* pin[1] = {in + pos};
            float* pout[1] = {out + pos};
            pl_rt_guard_enter("carbon1 Q3 wsola");
            pl_wsola_voice_process(v, pin, pout, 1, len);
            pl_rt_guard_exit();
        }
        pl_wsola_voice_destroy(&v);
    }
    return 1;
}

static double q3_gain_db(int motor, int blk, double fin, float factor)
{
    const int n = SR;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int i;
    double ri, ro;
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return -999.0;
    }
    for (i = 0; i < n; ++i)
        in[i] = (float)(0.3 * sin(2.0 * PI * fin * (double)i / (double)SR));
    q3_render(motor, in, out, n, blk, factor, 320.0f, NULL);
    ri = rms_range(in, SR / 2, SR);
    ro = rms_range(out, SR / 2, SR);
    free(in);
    free(out);
    return 20.0 * log10((ro + 1e-30) / (ri + 1e-30));
}

static double q3_snr_db(int motor, int blk)
{
    const int n = 2 * SR;
    const double fOut = 6000.0;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    double nutz, muell = 0.0, hz;
    int i;
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return -999.0;
    }
    for (i = 0; i < n; ++i)
        in[i] = (float)(0.3 * sin(2.0 * PI * 3000.0 * (double)i / (double)SR));
    q3_render(motor, in, out, n, blk, 2.0f, 400.0f, NULL);
    nutz = goertzel_hann(out, SR, SR, fOut);
    for (hz = 200.0; hz <= 20000.0; hz += 25.0) {
        double a;
        if (fabs(hz - fOut) < 40.0) continue;
        a = goertzel_hann(out, SR, SR, hz);
        muell += a * a;
    }
    free(in);
    free(out);
    return 10.0 * log10((nutz * nutz) / (muell + 1e-30));
}

static double q3_transparency_db(int motor, int blk)
{
    const int n = SR;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int i, lat = 0;
    double num = 0.0, den = 0.0;
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return 0.0;
    }
    for (i = 0; i < n; ++i)
        in[i] = (float)(0.3 * sin(2.0 * PI * 1000.0 * (double)i / (double)SR));
    q3_render(motor, in, out, n, blk, 1.0f, 400.0f, &lat);
    for (i = SR / 2; i < n; ++i) {
        const double d = (double)out[i] - (double)in[i - lat];
        num += d * d;
        den += (double)in[i - lat] * (double)in[i - lat];
    }
    free(in);
    free(out);
    return 10.0 * log10((num + 1e-30) / (den + 1e-30));
}

static void test_q3_aa_transition(void)
{
    static const double freqs[4] = {14000.0, 15000.0, 16000.0, 17000.0};
    static const char* mnames[2] = {"PSOLA", "WSOLA"};
    int m, bi, fi;
    char msg[224];

    printf("Q3  PSOLA/WSOLA anti-aliasing transition (factor 1.05)\n");
    pl_rt_guard_reset();
    for (m = 0; m < 2; ++m) {
        for (bi = 0; bi < 2; ++bi) {
            const int blk = kBlk[bi];
            double worst = 0.0;
            for (fi = 0; fi < 4; ++fi) {
                const double g = q3_gain_db(m, blk, freqs[fi], 1.05f);
                if (fi == 0 || g < worst) worst = g;
            }
            snprintf(msg, sizeof(msg), "%s blk=%d 14..17 kHz worst gain=%+.2f dB (>=-3.0)",
                     mnames[m], blk, worst);
            check(worst >= -3.0, "Q3a", msg);
        }
        for (bi = 0; bi < 2; ++bi) {
            const int blk = kBlk[bi];
            const double snr = q3_snr_db(m, blk);
            snprintf(msg, sizeof(msg), "%s blk=%d factor 2.0 SNR=%.1f dB (>100)", mnames[m], blk,
                     snr);
            check(snr > 100.0, "Q3b", msg);
        }
        for (bi = 0; bi < 2; ++bi) {
            const int blk = kBlk[bi];
            const double tr = q3_transparency_db(m, blk);
            snprintf(msg, sizeof(msg), "%s blk=%d factor 1.0 transparency=%.2f dB (<=-60)",
                     mnames[m], blk, tr);
            check(tr <= -60.0, "Q3c", msg);
        }
    }
    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT violations=%d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "Q3d", msg);
    }
}

/* ========================================================================= */
/* Q4: Pitch-Sync FFT zero-phase centering & rigid peak phase-locking        */
/* ========================================================================= */

static void synth_harm6(float* dst, int n, double f0, double amp)
{
    int i, h;
    double pk = 0.0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h <= 6; ++h) {
        const double fh = f0 * (double)h;
        const double e1 = 1.0 / sqrt(pow(fh - 700.0, 2.0) + 1600.0);
        const double e2 = 0.7 / sqrt(pow(fh - 1200.0, 2.0) + 2500.0);
        const double e3 = 0.35 / sqrt(pow(fh - 2600.0, 2.0) + 4225.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.35);
        const double ph = 0.37 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PI * fh * (double)i / (double)SR + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk) pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static int q4_render(const float* in, float* out, int n, int blk, double f0, float factor)
{
    PL_Psync* p = pl_psync_create(1, (double)SR, blk, 40);
    int pos, lat;
    memset(out, 0, (size_t)n * sizeof(float));
    if (p == NULL) return -1;
    lat = pl_psync_latency(p);
    pl_psync_set_factor(p, factor);
    for (pos = 0; pos < n; pos += blk) {
        const int len = (n - pos < blk) ? (n - pos) : blk;
        const float* pin[1] = {in + pos};
        float* pout[1] = {out + pos};
        pl_rt_guard_enter("carbon1 Q4");
        pl_psync_set_period(p, (float)((double)SR / f0));
        pl_psync_process(p, pin, pout, 1, len);
        pl_rt_guard_exit();
    }
    pl_psync_destroy(&p);
    return lat;
}

static void test_q4_psync_zero_phase(void)
{
    static const double tones[3] = {137.0, 220.0, 330.0};
    static const double factors[5] = {0.75, 1.0, 1.25, 1.5, 2.0};
    const int n = SR;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int ti, fi, bi;
    char msg[224];
    double worstRms = 0.0, worstHarm = 0.0;

    printf("Q4  Pitch-Sync FFT zero-phase centering & rigid peak locking\n");
    check(in != NULL && out != NULL, "Q4a", "allocation");
    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        return;
    }
    pl_rt_guard_reset();

    for (ti = 0; ti < 3; ++ti) {
        const double f0 = tones[ti];
        synth_harm6(in, n, f0, 0.3);
        for (fi = 0; fi < 5; ++fi) {
            const double fac = factors[fi];
            for (bi = 0; bi < 2; ++bi) {
                const int blk = kBlk[bi];
                double ri, ro, rmsDb, herr = 0.0;
                int hidx;

                q4_render(in, out, n, blk, f0, (float)fac);
                ri = rms_range(in, SR / 2, SR);
                ro = rms_range(out, SR / 2, SR);
                rmsDb = 20.0 * log10((ro + 1e-30) / (ri + 1e-30));
                for (hidx = 1; hidx <= 6; ++hidx) {
                    const double fin = f0 * (double)hidx;
                    const double fout = fin * fac;
                    const double ai = goertzel_hann(in, SR / 2, 4096, fin);
                    const double ao = goertzel_hann(out, SR / 2, 4096, fout);
                    double d = 20.0 * log10((ao + 1e-30) / (ai + 1e-30));
                    if (d < 0.0) d = -d;
                    herr += d;
                }
                herr /= 6.0;
                if (fabs(rmsDb) > worstRms) worstRms = fabs(rmsDb);
                if (herr > worstHarm) worstHarm = herr;
                snprintf(msg, sizeof(msg), "%3.0f Hz f=%.2f blk=%d rms=%+.2f dB harm=%.2f dB", f0,
                         fac, blk, rmsDb, herr);
                check(fabs(rmsDb) <= 1.5 && herr <= 1.5 && all_finite(out, n), "Q4a", msg);
            }
        }
    }
    printf("    worst |rms|=%.2f dB  worst harmonic error=%.2f dB\n", worstRms, worstHarm);

    /* Impulse latency at 130 Hz and 440 Hz (factor 1.0). */
    {
        static const double ifreq[2] = {130.0, 440.0};
        const int ni = 16000;
        const int impAt = 2000;
        float* iin = (float*)calloc((size_t)ni, sizeof(float));
        float* iout = (float*)calloc((size_t)ni, sizeof(float));
        int q, it;
        check(iin != NULL && iout != NULL, "Q4b", "allocation");
        if (iin == NULL || iout == NULL) {
            free(iin);
            free(iout);
            free(in);
            free(out);
            return;
        }
        iin[impAt] = 1.0f;
        for (q = 0; q < 2; ++q) {
            for (bi = 0; bi < 2; ++bi) {
                const int blk = kBlk[bi];
                int lat, bestI = -1;
                float best = 0.0f;
                lat = q4_render(iin, iout, ni, blk, ifreq[q], 1.0f);
                for (it = impAt; it < ni; ++it) {
                    const float a = fabsf(iout[it]);
                    if (a > best) {
                        best = a;
                        bestI = it;
                    }
                }
                snprintf(msg, sizeof(msg), "f0=%.0f blk=%d lat=%d peakIdx=%d delta=%d peak=%.4f",
                         ifreq[q], blk, lat, bestI, bestI - impAt, (double)best);
                check(bestI >= 0 && abs((bestI - impAt) - lat) <= 1 && best > 0.95, "Q4b", msg);
            }
        }
        free(iin);
        free(iout);
    }

    /* Dynamic glide 150 -> 300 Hz at factor 1.5 crossing FFT levels. */
    {
        const int ng = 2 * SR;
        float* gin = (float*)calloc((size_t)ng, sizeof(float));
        float* gout = (float*)calloc((size_t)ng, sizeof(float));
        check(gin != NULL && gout != NULL, "Q4c", "allocation");
        if (gin == NULL || gout == NULL) {
            free(gin);
            free(gout);
            free(in);
            free(out);
            return;
        }
        for (bi = 0; bi < 2; ++bi) {
            const int blk = kBlk[bi];
            PL_Psync* p = pl_psync_create(1, (double)SR, blk, 40);
            double ph = 0.0;
            int pos, i, sw = 0, lastN = -1, finite = 1;
            double env[4096], tmp[4096];
            int ne = 0;
            const int win = SR / 100;
            const int hop = SR / 1000;

            if (p == NULL) {
                check(0, "Q4c", "psync create failed");
                continue;
            }
            memset(gin, 0, (size_t)ng * sizeof(float));
            memset(gout, 0, (size_t)ng * sizeof(float));
            pl_psync_set_factor(p, 1.5f);
            for (pos = 0; pos < ng; pos += blk) {
                const int len = (ng - pos < blk) ? (ng - pos) : blk;
                const double frac = (double)pos / (double)ng;
                const double fr = 150.0 + (300.0 - 150.0) * frac;
                const float* pin[1] = {gin + pos};
                float* pout[1] = {gout + pos};
                for (i = 0; i < len; ++i) {
                    const double t = (double)(pos + i) / (double)ng;
                    const double f = 150.0 + (300.0 - 150.0) * t;
                    ph += f / (double)SR;
                    gin[pos + i] = (float)(0.3 * sin(2.0 * PI * ph));
                }
                pl_rt_guard_enter("carbon1 Q4 glide");
                pl_psync_set_period(p, (float)((double)SR / fr));
                pl_psync_process(p, pin, pout, 1, len);
                pl_rt_guard_exit();
                {
                    const int curN = pl_psync_fft_size(p);
                    if (lastN >= 0 && curN != lastN) ++sw;
                    lastN = curN;
                }
            }
            for (i = 0; i < ng; ++i)
                if (!isfinite(gout[i])) finite = 0;
            for (i = ng / 2; i + win <= ng && ne < 4096; i += hop)
                env[ne++] = rms_range(gout, i, i + win);
            memcpy(tmp, env, (size_t)ne * sizeof(double));
            qsort(tmp, (size_t)ne, sizeof(double), cmp_double);
            {
                const double p1 = tmp[(int)(0.01 * (double)ne)];
                const double p99 = tmp[(int)(0.99 * (double)ne) - 1];
                const double envMod = 20.0 * log10((p99 + 1e-12) / (p1 + 1e-12));
                snprintf(msg, sizeof(msg),
                         "blk=%d 150->300 Hz f=1.5: finite=%d switches=%d envMod=%.2f dB (<3.5)",
                         blk, finite, sw, envMod);
                check(finite && sw >= 1 && envMod < 3.5, "Q4c", msg);
            }
            pl_psync_destroy(&p);
        }
        free(gin);
        free(gout);
    }
    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT violations=%d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "Q4d", msg);
    }

    free(in);
    free(out);
}

int main(void)
{
    printf("carbon1_audio_quality: Start\n");
    test_q1_wsola_tb_alignment();
    test_q2_humanize_hermite();
    test_q3_aa_transition();
    test_q4_psync_zero_phase();
    free(g_win);
    g_win = NULL;
    g_winLen = 0;

    if (g_fail == 0) {
        printf("carbon1_audio_quality: PASS\n");
        return 0;
    }
    printf("carbon1_audio_quality: FAIL (%d)\n", g_fail);
    return 1;
}
