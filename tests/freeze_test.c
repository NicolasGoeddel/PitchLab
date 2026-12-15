/*
 * PitchLab - WP-114 Audio Freeze / Playable Vocal Synth & Voice ADSR tests.
 *
 * Pure C11, host-neutral. Covers:
 *   F1  Bit-identical bypass at default settings.
 *   F2  Tone Ping-Pong continuity, level stability, f0 and zero NaN/Inf.
 *   F3  Tone Phase Loop phase-aligned seam continuity and f0.
 *   F4  Phrase Hold Rec / Retro, quick-tap cancel and 8 s auto-commit.
 *   F5  Auto Level normalisation (quiet, loud, silence floor).
 *   F6  pl_instance integration: Wet frozen, Dry live at exact PDC latency.
 *   F7  Sustain CC64 routing and dedicated Freeze MIDI CC.
 *   F8  Per-voice ADSR timing, default bypass and held-voice isolation.
 *   F9  Multi-SR / block-size stress, rapid toggles, MIDI storm, RT guard.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_freeze.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_factor_resolver.h"
#include "pl_voice_pool.h"
#include "pl_rt_guard.h"

#define FT_SR       ( 48000.0 )
#define FT_SR_I     ( 48000 )
#define FT_PI       ( 3.14159265358979323846 )
#define FT_BLOCK    ( 128 )

static int g_failures = 0;

static void check(int cond, const char* tag, const char* detail)
{
    printf("  [%s] %-3s %s\n", cond ? "PASS" : "FAIL", tag,
           (detail != NULL) ? detail : "");
    if (!cond)
        g_failures++;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 1;
}

static void gen_sine(float* buf, int n, double sr, double hz, float amp,
                     double* phase)
{
    int i;
    double ph = (phase != NULL) ? *phase : 0.0;
    const double inc = 2.0 * FT_PI * hz / sr;
    for (i = 0; i < n; ++i) {
        buf[i] = amp * (float)sin(ph);
        ph += inc;
        if (ph >= 2.0 * FT_PI)
            ph -= 2.0 * FT_PI;
    }
    if (phase != NULL)
        *phase = ph;
}

static double rms_of(const float* x, int n)
{
    double s = 0.0;
    int i;
    if (x == NULL || n <= 0)
        return 0.0;
    for (i = 0; i < n; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)n);
}

static double peak_of(const float* x, int n)
{
    double p = 0.0;
    int i;
    for (i = 0; i < n; ++i) {
        const double a = fabs((double)x[i]);
        if (a > p)
            p = a;
    }
    return p;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i) {
        if (!isfinite(x[i]))
            return 0;
    }
    return 1;
}

static double max_jump(const float* x, int start, int n)
{
    double m = 0.0;
    int i;
    if (start < 1)
        start = 1;
    for (i = start; i < n; ++i) {
        const double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > m)
            m = d;
    }
    return m;
}

/* Minimum / mean RMS over non-overlapping windows (seconds of start). */
static double min_window_rms_ratio(const float* x, int n, int start, int win)
{
    double sum = 0.0, minR = 1.0e9;
    int count = 0, pos;
    for (pos = start; pos + win <= n; pos += win) {
        const double r = rms_of(x + pos, win);
        sum += r;
        if (r < minR)
            minR = r;
        count++;
    }
    if (count <= 0 || sum <= 0.0)
        return 0.0;
    return minR / (sum / (double)count);
}

static double detect_freq_zc(const float* x, int n, double sr)
{
    int i, count = 0;
    double prev = 0.0, firstT = -1.0, lastT = -1.0;
    for (i = 0; i < n; ++i) {
        const double cur = (double)x[i];
        if (prev < 0.0 && cur >= 0.0) {
            const double frac = (-prev) / (cur - prev + 1.0e-30);
            const double tt = ((double)(i - 1) + frac) / sr;
            if (firstT < 0.0)
                firstT = tt;
            lastT = tt;
            count++;
        }
        prev = cur;
    }
    if (count > 2 && lastT > firstT)
        return (double)(count - 1) / (lastT - firstT);
    return 0.0;
}

static double cents_off(double f, double ref)
{
    if (f <= 0.0 || ref <= 0.0)
        return 1.0e9;
    return 1200.0 * log2(f / ref);
}

/* ------------------------------------------------------------------ */
/* F1: bit-identical bypass                                            */
/* ------------------------------------------------------------------ */
static void test_f1_bypass(void)
{
    static const int sizes[] = { 1, 64, 128, 512, 1024 };
    PL_Freeze* f = pl_freeze_create();
    int ok = (f != NULL);
    int si, k;

    if (f == NULL) {
        check(0, "F1", "pl_freeze_create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
    for (si = 0; si < (int)(sizeof(sizes) / sizeof(sizes[0])); ++si) {
        const int n = sizes[si];
        float in[1024], out[1024];
        int blocks = 2048 / n;
        if (blocks < 1)
            blocks = 1;
        for (k = 0; k < blocks; ++k) {
            int i, ret;
            for (i = 0; i < n; ++i) {
                const int idx = k * n + i;
                in[i] = 0.4f * sinf((float)idx * 0.031f)
                      + 0.15f * (float)((idx % 17) - 8) / 8.0f;
                out[i] = 1234.5f;
            }
            ret = pl_freeze_process(f, in, out, n);
            if (ret != 0 || memcmp(in, out, (size_t)n * sizeof(float)) != 0)
                ok = 0;
        }
    }
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_LIVE);
    check(ok, "F1", "Freeze Off: wetOut == liveIn bit-exact, return 0");
    pl_freeze_destroy(&f);
}

/* ------------------------------------------------------------------ */
/* F2/F3: tone modes                                                   */
/* ------------------------------------------------------------------ */
static void run_tone_mode_check(int mode, const char* tag, double phase0)
{
    static float out[3 * FT_SR_I];
    PL_Freeze* f = pl_freeze_create();
    float in[FT_BLOCK], scratch[FT_BLOCK];
    double phase = phase0;
    int ok = (f != NULL);
    int total, pos, i;
    double ratio, jump, freq, cents;
    const double hz = 220.0;

    if (f == NULL) {
        check(0, tag, "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
    pl_freeze_set_mode(f, mode);
    pl_freeze_set_auto_level(f, 0);
    pl_freeze_set_xfade_ms(f, 40.0f);

    /* Warm the live ring for 0.5 s, then freeze the last 250 ms. */
    for (pos = 0; pos < (int)(0.5 * FT_SR); pos += FT_BLOCK) {
        gen_sine(in, FT_BLOCK, FT_SR, hz, 0.5f, &phase);
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
    }
    pl_freeze_capture_retro(f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);

    memset(in, 0, sizeof(in));
    total = 3 * (int)FT_SR;
    for (pos = 0; pos < total; pos += FT_BLOCK) {
        int len = FT_BLOCK;
        if (len > total - pos)
            len = total - pos;
        (void)pl_freeze_process(f, in, scratch, len);
        memcpy(out + pos, scratch, (size_t)len * sizeof(float));
    }

    ok = ok && all_finite(out, total);
    jump = max_jump(out, (int)(0.05 * FT_SR), total);
    ratio = min_window_rms_ratio(out, total, (int)(0.05 * FT_SR),
                                 (int)(0.020 * FT_SR));
    freq = detect_freq_zc(out + (int)(0.5 * FT_SR),
                          (int)(2.0 * FT_SR), FT_SR);
    cents = cents_off(freq, hz);
    ok = ok && (jump < 0.08);
    ok = ok && (ratio >= 0.84);   /* no dip > 1.5 dB */
    ok = ok && (fabs(cents) <= 10.0);

    {
        char detail[200];
        snprintf(detail, sizeof(detail),
                 "maxJump=%.4f, RMS min/mean=%.3f, f0=%.2f Hz (%+.1f ct)",
                 jump, ratio, freq, cents);
        check(ok, tag, detail);
    }

    (void)i;
    pl_freeze_destroy(&f);
}

static void test_f2_pingpong(void)
{
    run_tone_mode_check(PL_FREEZE_MODE_TONE_PINGPONG, "F2", 0.37);
}

static void test_f3_phase_loop(void)
{
    run_tone_mode_check(PL_FREEZE_MODE_TONE_PHASE, "F3", 0.91);
}

/* ------------------------------------------------------------------ */
/* F4: phrase record / retro / quick tap / max 8 s                     */
/* ------------------------------------------------------------------ */
static void test_f4_phrase(void)
{
    PL_Freeze* f = pl_freeze_create();
    float in[1024], scratch[1024];
    static float out[FT_SR_I];
    double phase = 0.0;
    int ok = (f != NULL);
    int pos;

    if (f == NULL) {
        check(0, "F4", "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
    pl_freeze_set_auto_level(f, 0);
    pl_freeze_set_xfade_ms(f, 20.0f);

    /* Hold Rec: record 1.5 s at 330 Hz, then verify seamless loop. */
    pl_freeze_set_mode(f, PL_FREEZE_MODE_PHRASE_REC);
    pl_freeze_record_start(f);
    for (pos = 0; pos < (int)(1.5 * FT_SR); pos += FT_BLOCK) {
        gen_sine(in, FT_BLOCK, FT_SR, 330.0, 0.5f, &phase);
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
    }
    pl_freeze_record_stop(f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
    ok = ok && (fabs((double)pl_freeze_get_loop_sec(f) - 1.5) < 0.01);

    memset(in, 0, sizeof(in));
    for (pos = 0; pos < (int)FT_SR; pos += FT_BLOCK) {
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
        memcpy(out + pos, scratch, (size_t)FT_BLOCK * sizeof(float));
    }
    ok = ok && all_finite(out, (int)FT_SR);
    ok = ok && (max_jump(out, (int)(0.05 * FT_SR), (int)FT_SR) < 0.08);
    ok = ok && (min_window_rms_ratio(out, (int)FT_SR,
                                     (int)(0.05 * FT_SR),
                                     (int)(0.020 * FT_SR)) >= 0.84);

    /* Quick tap (< 100 ms) cancels back to LIVE. */
    pl_freeze_reset(f);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_PHRASE_REC);
    pl_freeze_record_start(f);
    for (pos = 0; pos < (int)(0.05 * FT_SR); pos += FT_BLOCK) {
        gen_sine(in, FT_BLOCK, FT_SR, 330.0, 0.5f, &phase);
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
    }
    pl_freeze_record_stop(f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_LIVE);
    ok = ok && (pl_freeze_get_loop_sec(f) <= 1.0e-6f);

    /* Retro: capture last 0.75 s after 1.0 s of live audio. */
    pl_freeze_reset(f);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_PHRASE_RETRO);
    pl_freeze_set_phrase_sec(f, 0.75f);
    phase = 0.0;
    for (pos = 0; pos < (int)(1.0 * FT_SR); pos += FT_BLOCK) {
        gen_sine(in, FT_BLOCK, FT_SR, 330.0, 0.5f, &phase);
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
    }
    pl_freeze_capture_retro(f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
    ok = ok && (fabs((double)pl_freeze_get_loop_sec(f) - 0.75) < 0.01);

    memset(in, 0, sizeof(in));
    for (pos = 0; pos < (int)FT_SR; pos += FT_BLOCK) {
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
        memcpy(out + pos, scratch, (size_t)FT_BLOCK * sizeof(float));
    }
    ok = ok && all_finite(out, (int)FT_SR);
    ok = ok && (max_jump(out, (int)(0.05 * FT_SR), (int)FT_SR) < 0.08);

    /* Max phrase: recording auto-commits at 8 s without overflow. */
    pl_freeze_reset(f);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_PHRASE_REC);
    phase = 0.0;
    pl_freeze_record_start(f);
    for (pos = 0; pos < (int)(8.5 * FT_SR); pos += 1024) {
        gen_sine(in, 1024, FT_SR, 220.0, 0.4f, &phase);
        (void)pl_freeze_process(f, in, scratch, 1024);
    }
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
    ok = ok && (pl_freeze_get_loop_sec(f) <= (float)PL_FREEZE_MAX_SEC + 1.0e-4f);
    ok = ok && (pl_freeze_get_loop_sec(f) > (float)PL_FREEZE_MAX_SEC - 0.02f);
    ok = ok && all_finite(scratch, 1024);

    check(ok, "F4",
          "Hold Rec 1.5 s, quick tap cancels, Retro 0.75 s, 8 s auto-commit");
    pl_freeze_destroy(&f);
}

/* ------------------------------------------------------------------ */
/* F5: Auto Level                                                      */
/* ------------------------------------------------------------------ */
static void auto_level_case(PL_Freeze* f, float amp, float gmin, float gmax,
                            int check_target, int check_peak,
                            int* okPtr, char* detail, size_t detailN)
{
    float in[FT_BLOCK], scratch[FT_BLOCK];
    static float out[14400];
    double phase = 0.0;
    int pos, n, okay = 1;
    float g, p;
    double rms;

    pl_freeze_reset(f);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_TONE_PINGPONG);
    pl_freeze_set_auto_level(f, 1);
    for (pos = 0; pos < (int)(0.5 * FT_SR); pos += FT_BLOCK) {
        gen_sine(in, FT_BLOCK, FT_SR, 220.0, amp, &phase);
        (void)pl_freeze_process(f, in, scratch, FT_BLOCK);
    }
    pl_freeze_capture_retro(f);
    g = pl_freeze_get_norm_gain(f);
    okay = okay && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
    okay = okay && (g >= gmin && g <= gmax);

    memset(in, 0, sizeof(in));
    n = (int)(0.3 * FT_SR);
    for (pos = 0; pos < n; pos += FT_BLOCK) {
        int len = FT_BLOCK;
        if (len > n - pos)
            len = n - pos;
        (void)pl_freeze_process(f, in, scratch, len);
        memcpy(out + pos, scratch, (size_t)len * sizeof(float));
    }
    p = (float)peak_of(out, n);
    rms = rms_of(out + (int)(0.05 * FT_SR), (int)(0.20 * FT_SR));
    okay = okay && all_finite(out, n);
    if (check_target)
        okay = okay && (fabs(20.0 * log10((rms + 1e-12)
                                          / PL_FREEZE_AUTO_TARGET_RMS)) <= 1.5);
    if (check_peak)
        okay = okay && (p <= PL_FREEZE_AUTO_PEAK_CEIL + 1.0e-3f);
    if (!okay)
        *okPtr = 0;
    if (detail != NULL && detailN > 0)
        snprintf(detail, detailN, "gain=%.3f peak=%.3f rms=%.4f",
                 g, p, rms);
}

static void test_f5_auto_level(void)
{
    PL_Freeze* f = pl_freeze_create();
    int ok = (f != NULL);
    char dq[96], dl[96], ds[96];

    if (f == NULL) {
        check(0, "F5", "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);

    /* Quiet: approx -34 dBFS RMS -> gain ~6.3. */
    auto_level_case(f, 0.0282f, 5.8f, 6.8f, 1, 1, &ok, dq, sizeof(dq));
    /* Loud: peak -3 dBFS -> attenuated, no clipping. */
    auto_level_case(f, 0.7079f, 0.24f, 0.27f, 1, 1, &ok, dl, sizeof(dl));
    /* Silence floor: -70 dBFS stays at gain 1.0. */
    auto_level_case(f, 0.000447f, 0.999f, 1.001f, 0, 0, &ok, ds, sizeof(ds));

    check(ok, "F5", "quiet/loud/silence auto-level within bounds");
    printf("          quiet: %s\n          loud : %s\n          floor: %s\n",
           dq, dl, ds);
    pl_freeze_destroy(&f);
}

/* ------------------------------------------------------------------ */
/* Instance helpers                                                    */
/* ------------------------------------------------------------------ */
static void inst_block(PL_Instance* s, const PL_ParamBlock* b,
                       const float* in, float* out, int n,
                       const PL_MidiInEvent* ev, int nev)
{
    const float* ins[2];
    float* outs[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0;
    ins[0] = in;
    ins[1] = in;
    outs[0] = out;
    outs[1] = out;
    pl_instance_begin_block(s, b);
    pl_instance_process(s, ins, outs, 2, 2, n, ev, nev, oev,
                        PL_INSTANCE_MAX_OUT_EVENTS, &no);
}

static void inst_run_tone(PL_Instance* s, PL_ParamBlock* b, int blocks,
                          int block, double hz, float amp, double* phase,
                          const PL_MidiInEvent* evFirst, int nevFirst,
                          float* outStore)
{
    float inbuf[1024], outbuf[1024];
    int bi;
    for (bi = 0; bi < blocks; ++bi) {
        gen_sine(inbuf, block, FT_SR, hz, amp, phase);
        inst_block(s, b, inbuf, outbuf, block,
                   (bi == 0) ? evFirst : NULL,
                   (bi == 0) ? nevFirst : 0);
        if (outStore != NULL)
            memcpy(outStore + bi * block, outbuf,
                   (size_t)block * sizeof(float));
    }
}

static PL_MidiInEvent mk_midi(int type, int note, int vel, int value)
{
    PL_MidiInEvent e;
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = vel;
    e.value = value;
    return e;
}

/* ------------------------------------------------------------------ */
/* F6: instance integration - Wet frozen, Dry live at PDC              */
/* ------------------------------------------------------------------ */
static void test_f6_instance(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    double phase = 0.0;
    int lat0, lat1, lat2, ok = 1;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_TONE_PINGPONG;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;

    s = pl_instance_create();
    if (s == NULL) {
        check(0, "F6", "instance create failed");
        return;
    }
    ok = ok && (pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) == 0);
    lat0 = pl_instance_latency(s);

    /* Fill live ring with 220 Hz, then trigger Freeze via parameter edge. */
    inst_run_tone(s, &b, 100, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
    inst_run_tone(s, &b, 8, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    lat1 = pl_instance_latency(s);
    ok = ok && (lat0 == lat1);

    /* Wet only: live input silent, MIDI note C4 plays the frozen 220 Hz. */
    {
        static float wetOut[120 * 256];
        PL_MidiInEvent on = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
        double rms, freq, cents;
        inst_run_tone(s, &b, 120, 256, 220.0, 0.0f, &phase, &on, 1,
                      wetOut);
        ok = ok && all_finite(wetOut, 120 * 256);
        rms = rms_of(wetOut + 80 * 256, 40 * 256);
        freq = detect_freq_zc(wetOut + 80 * 256, 40 * 256, FT_SR);
        cents = cents_off(freq, 261.6256);
        ok = ok && (rms > 0.002);
        ok = ok && (fabs(cents) <= 50.0);
        if (rms <= 0.002 || fabs(cents) > 50.0) {
            printf("          wet rms=%.5f f0=%.2f (%+.1f ct)\n",
                   rms, freq, cents);
        }
    }

    /* Dry only: switch live input to silence, flush, then impulse test. */
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    {
        PL_MidiInEvent off = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
        int len, pos, peakIdx = -1;
        double peakVal = 0.0;
        static float impIn[12000], impOut[12000];
        int lat = pl_instance_latency(s);

        inst_run_tone(s, &b, 4, 256, 220.0, 0.0f, &phase, &off, 1, NULL);
        inst_run_tone(s, &b, 80, 256, 220.0, 0.0f, &phase, NULL, 0, NULL);

        len = lat + 1024;
        if (len > 12000)
            len = 12000;
        memset(impIn, 0, (size_t)len * sizeof(float));
        memset(impOut, 0, (size_t)len * sizeof(float));
        impIn[0] = 0.5f;
        for (pos = 0; pos < len; pos += 256) {
            int n = 256;
            if (n > len - pos)
                n = len - pos;
            inst_block(s, &b, impIn + pos, impOut + pos, n, NULL, 0);
        }
        {
            int i;
            for (i = 0; i < len; ++i) {
                const double a = fabs((double)impOut[i]);
                if (a > peakVal) {
                    peakVal = a;
                    peakIdx = i;
                }
            }
        }
        ok = ok && (peakVal > 0.05);
        ok = ok && (peakIdx >= lat - 1 && peakIdx <= lat + 1);
        if (!(peakVal > 0.05 && peakIdx >= lat - 1
              && peakIdx <= lat + 1)) {
            printf("          dry impulse peak=%.4f at %d (lat=%d)\n",
                   peakVal, peakIdx, lat);
        }
    }
    lat2 = pl_instance_latency(s);
    ok = ok && (lat2 == lat0);

    {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "Wet frozen while live silent; Dry impulse at PDC; latency %d -> %d -> %d",
                 lat0, lat1, lat2);
        check(ok, "F6", detail);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* F7: CC64 routing and dedicated Freeze MIDI CC                       */
/* ------------------------------------------------------------------ */
static PL_Instance* setup_poly_instance(PL_ParamBlock* b, int sustainMode,
                                        int freezeCc)
{
    PL_Instance* s;
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b->value[PL_PARAM_MAX_VOICES] = 4.0f;
    b->value[PL_PARAM_DRY_WET] = 100.0f;
    b->value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_TONE_PINGPONG;
    b->value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
    b->value[PL_PARAM_SUSTAIN_MODE] = (float)sustainMode;
    b->value[PL_PARAM_FREEZE_MIDI_CC] = (float)freezeCc;
    b->value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, FT_SR, 256, 2, 2, b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    return s;
}

static void get_ui_state(PL_Instance* s, PL_UiState* ui)
{
    memset(ui, 0, sizeof(*ui));
    pl_instance_get_ui(s, ui);
}

static void test_f7_midi_routing(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    double phase = 0.0;
    int ok = 1;

    /* A: sustainMode 0 (Hold Notes). */
    s = setup_poly_instance(&b, 0, 0);
    if (s == NULL) {
        check(0, "F7", "setup A failed");
        return;
    }
    inst_run_tone(s, &b, 80, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    {
        PL_MidiInEvent dn = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
        PL_MidiInEvent on = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
        PL_MidiInEvent off = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
        PL_MidiInEvent up = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 0);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &dn, 1, NULL);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &on, 1, NULL);
        inst_run_tone(s, &b, 8, 256, 220.0, 0.5f, &phase, &off, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.activeVoices > 0);
        inst_run_tone(s, &b, 20, 256, 220.0, 0.5f, &phase, &up, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.activeVoices == 0);
    }
    pl_instance_destroy(&s);

    /* B: sustainMode 1 (Freeze Hold) must consume CC64 and not hold notes. */
    s = setup_poly_instance(&b, 1, 0);
    if (s == NULL) {
        check(0, "F7", "setup B failed");
        return;
    }
    inst_run_tone(s, &b, 80, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    {
        PL_MidiInEvent dn = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
        PL_MidiInEvent on = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
        PL_MidiInEvent off = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);
        PL_MidiInEvent up = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 0);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &dn, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &on, 1, NULL);
        inst_run_tone(s, &b, 30, 256, 220.0, 0.5f, &phase, &off, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.activeVoices == 0);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &up, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);
    }
    pl_instance_destroy(&s);

    /* C: sustainMode 2 (Freeze Latch) toggles on each press. */
    s = setup_poly_instance(&b, 2, 0);
    if (s == NULL) {
        check(0, "F7", "setup C failed");
        return;
    }
    inst_run_tone(s, &b, 80, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    {
        PL_MidiInEvent dn = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
        PL_MidiInEvent up = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 0);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &dn, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &up, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &dn, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);
    }
    pl_instance_destroy(&s);

    /* D: dedicated CC66 controls Freeze while CC64 still holds MIDI notes. */
    s = setup_poly_instance(&b, 0, 66);
    if (s == NULL) {
        check(0, "F7", "setup D failed");
        return;
    }
    inst_run_tone(s, &b, 80, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    {
        PL_MidiInEvent cc64dn = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 127);
        PL_MidiInEvent cc64up = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0, 0);
        PL_MidiInEvent cc66dn = mk_midi(PL_MIDIIN_CC, 66, 0, 127);
        PL_MidiInEvent cc66up = mk_midi(PL_MIDIIN_CC, 66, 0, 0);
        PL_MidiInEvent on = mk_midi(PL_MIDIIN_NOTE_ON, 60, 100, 0);
        PL_MidiInEvent off = mk_midi(PL_MIDIIN_NOTE_OFF, 60, 0, 0);

        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &cc64dn, 1, NULL);
        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &on, 1, NULL);
        inst_run_tone(s, &b, 8, 256, 220.0, 0.5f, &phase, &off, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.activeVoices > 0);

        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &cc66dn, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        ok = ok && (ui.activeVoices > 0);

        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &cc66up, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);

        inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, &cc66dn, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);

        inst_run_tone(s, &b, 20, 256, 220.0, 0.5f, &phase, &cc64up, 1, NULL);
        get_ui_state(s, &ui);
        ok = ok && (ui.activeVoices == 0);
    }
    pl_instance_destroy(&s);

    check(ok, "F7",
          "CC64 Hold Notes unaffected; Freeze Hold/Latch consumed; CC66 dedicated");
}

/* ------------------------------------------------------------------ */
/* F8: per-voice ADSR                                                  */
/* ------------------------------------------------------------------ */
static void tick_pool(PL_VoicePool* p, int samples)
{
    int i;
    for (i = 0; i < samples; ++i)
        pl_voice_pool_tick(p);
}

static void test_f8_adsr(void)
{
    PL_VoicePool* p = pl_voice_pool_create();
    PL_Voice* vo;
    int v, ok = 1;

    if (p == NULL) {
        check(0, "F8", "voice pool create failed");
        return;
    }
    pl_voice_pool_prepare(p, FT_SR, 1);
    pl_voice_pool_set_env_adsr(p, 150.0f, 150.0f, 50.0f, 300.0f);
    v = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
    ok = ok && (v >= 0);
    vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
    ok = ok && (vo != NULL);
    if (vo != NULL) {
        tick_pool(p, (int)(0.075 * FT_SR));
        ok = ok && (vo->envStage == PL_ENV_ATTACK);
        ok = ok && (vo->gain > 0.35f && vo->gain < 0.65f);

        tick_pool(p, (int)(0.085 * FT_SR));
        ok = ok && (vo->envStage == PL_ENV_DECAY
                    || vo->envStage == PL_ENV_SUSTAIN);
        ok = ok && (vo->gain > 0.80f);

        tick_pool(p, (int)(0.600 * FT_SR));
        ok = ok && (vo->envStage == PL_ENV_SUSTAIN);
        ok = ok && (fabsf(vo->gain - 0.50f) < 0.01f);

        pl_voice_pool_note_off(p, 60);
        ok = ok && (vo->state == PL_VOICE_RELEASING);
        ok = ok && (vo->envStage == PL_ENV_RELEASE);

        tick_pool(p, (int)(0.240 * FT_SR));  /* 80 % of release */
        ok = ok && (vo->state == PL_VOICE_RELEASING);
        ok = ok && (vo->gain > 0.0f && vo->gain < 0.05f);

        tick_pool(p, (int)(0.120 * FT_SR));  /* 120 % of release */
        ok = ok && (vo->state == PL_VOICE_IDLE);
        ok = ok && (vo->gain == 0.0f);
    }
    pl_voice_pool_destroy(&p);

    /* Held voices (Free/Scale/Chord/Fixed Stack) ignore ADSR. */
    p = pl_voice_pool_create();
    if (p == NULL) {
        ok = 0;
    } else {
        PL_Voice* hv;
        int hi;
        pl_voice_pool_prepare(p, FT_SR, 1);
        pl_voice_pool_set_env_adsr(p, 500.0f, 500.0f, 20.0f, 1000.0f);
        hi = pl_voice_pool_hold_note(p, 60, 1.0f);
        hv = (hi >= 0) ? pl_voice_pool_get_voice(p, hi) : NULL;
        ok = ok && (hv != NULL);
        if (hv != NULL) {
            tick_pool(p, (int)(0.120 * FT_SR));
            ok = ok && (hv->envStage == PL_ENV_LEGACY);
            ok = ok && (hv->gain > 0.95f);
            pl_voice_pool_release_slot(p, hi);
            tick_pool(p, (int)(0.050 * FT_SR));
            ok = ok && (hv->state == PL_VOICE_IDLE);
        }
        pl_voice_pool_destroy(&p);
    }

    /* Voice stealing always uses the fast 20 ms fade, never ADSR release. */
    p = pl_voice_pool_create();
    if (p == NULL) {
        ok = 0;
    } else {
        PL_Voice* sv;
        int sv1;
        pl_voice_pool_prepare(p, FT_SR, 1);
        pl_voice_pool_set_max_voices(p, 1);
        pl_voice_pool_set_env_adsr(p, 500.0f, 500.0f, 50.0f, 2000.0f);
        sv1 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        ok = ok && (sv1 >= 0);
        if (sv1 >= 0) {
            tick_pool(p, (int)(0.100 * FT_SR));
            (void)pl_voice_pool_note_on_vel(p, 62, 100, 1.1f);
            sv = pl_voice_pool_get_voice(p, sv1);
            ok = ok && (sv != NULL);
            if (sv != NULL) {
                ok = ok && (sv->state == PL_VOICE_STEALING);
                tick_pool(p, (int)(0.040 * FT_SR));
                ok = ok && (sv->note == 62);
                ok = ok && (sv->state == PL_VOICE_ACTIVE);
            }
        }
        pl_voice_pool_destroy(&p);
    }

    check(ok, "F8",
          "ADSR A->D->S->R timing, held voices legacy, 20 ms voice steal");
}

/* ------------------------------------------------------------------ */
/* F9: multi-SR / block-size stress + RT guard                         */
/* ------------------------------------------------------------------ */
static int freeze_stress_combo(double sr, int block)
{
    PL_Freeze* f = pl_freeze_create();
    float in[1024], out[1024];
    double phase = 0.0;
    int total, pos, step = 0, ok = 1, viol;

    if (f == NULL || pl_freeze_prepare(f, sr) != 0) {
        if (f != NULL)
            pl_freeze_destroy(&f);
        return 0;
    }
    total = (int)(0.12 * sr);
    pl_rt_guard_reset();
    pl_rt_guard_enter("freeze stress");

    pos = 0;
    while (pos < total) {
        int len = block;
        int i;
        if (len > total - pos)
            len = total - pos;
        gen_sine(in, len, sr, 220.0, 0.4f, &phase);
        if (len > 0 && (step % 23) == 0)
            in[0] = NAN;
        if (len > 1 && (step % 31) == 0)
            in[1] = INFINITY;

        if ((step % 11) == 0)
            pl_freeze_set_mode(f, (step / 11) % PL_FREEZE_MODE_COUNT);
        if ((step % 17) == 0)
            pl_freeze_capture_retro(f);
        if ((step % 29) == 0)
            pl_freeze_record_start(f);
        if ((step % 37) == 0)
            pl_freeze_record_stop(f);
        if ((step % 41) == 0)
            pl_freeze_unfreeze(f);

        (void)pl_freeze_process(f, in, out, len);
        for (i = 0; i < len; ++i) {
            if (!isfinite(out[i])) {
                ok = 0;
                break;
            }
        }
        if (!ok)
            break;
        pos += len;
        step++;
    }

    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();
    if (viol != 0)
        ok = 0;
    pl_freeze_destroy(&f);
    return ok;
}

static int instance_stress(double sr, int block)
{
    PL_ParamBlock b;
    PL_Instance* s;
    float in[1024], out[1024];
    double phase = 0.0;
    int bi, ok = 1, viol;
    int nblocks = (sr > 60000.0) ? 30 : 100;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_MAX_VOICES] = 16.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_TONE_PINGPONG;
    b.value[PL_PARAM_SUSTAIN_MODE] = 0.0f;
    b.value[PL_PARAM_FREEZE_MIDI_CC] = 66.0f;

    s = pl_instance_create();
    if (s == NULL)
        return 0;
    if (pl_instance_prepare(s, sr, block, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return 0;
    }

    /* Warm freeze ring and voice pool (outside the guarded stress section). */
    for (bi = 0; bi < 40; ++bi) {
        gen_sine(in, block, sr, 220.0, 0.4f, &phase);
        inst_block(s, &b, in, out, block, NULL, 0);
    }

    pl_rt_guard_reset();
    pl_rt_guard_enter("instance freeze stress");
    for (bi = 0; bi < nblocks; ++bi) {
        PL_MidiInEvent evs[10];
        int nev = 0;
        gen_sine(in, block, sr, 220.0, 0.4f, &phase);
        if ((bi % 13) == 0 && block > 0)
            in[0] = NAN;

        b.value[PL_PARAM_FREEZE_ACTIVE] = (bi % 2 == 0) ? 1.0f : 0.0f;
        b.value[PL_PARAM_FREEZE_MODE] =
            (float)((bi / 4) % PL_FREEZE_MODE_COUNT);
        b.value[PL_PARAM_ENV_ATTACK_MS] = (float)((bi % 5) * 80);
        b.value[PL_PARAM_ENV_DECAY_MS] = (float)((bi % 3) * 60);
        b.value[PL_PARAM_ENV_SUSTAIN_PCT] = (float)(40 + (bi % 6) * 10);
        b.value[PL_PARAM_ENV_RELEASE_MS] = (float)(20 + (bi % 4) * 120);
        b.generation++;

        evs[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 55 + (bi % 12),
                             100, 0);
        evs[nev++] = mk_midi(PL_MIDIIN_NOTE_ON, 67 + (bi % 12),
                             90, 0);
        evs[nev++] = mk_midi(PL_MIDIIN_NOTE_OFF, 55 + ((bi + 3) % 12),
                             0, 0);
        evs[nev++] = mk_midi(PL_MIDIIN_SUSTAIN, 0, 0,
                             (bi % 2 == 0) ? 127 : 0);
        evs[nev++] = mk_midi(PL_MIDIIN_CC, 66, 0,
                             ((bi / 3) % 2 == 0) ? 127 : 0);
        evs[nev++] = mk_midi(PL_MIDIIN_PITCH_BEND, 0, 0,
                             (bi * 137) & 0x3FFF);
        evs[nev++] = mk_midi(PL_MIDIIN_CHANNEL_PRESSURE, 0, 0,
                             bi & 0x7F);
        evs[nev++] = mk_midi(PL_MIDIIN_POLY_AFTERTOUCH, 60, 0,
                             (bi * 3) & 0x7F);

        inst_block(s, &b, in, out, block, evs, nev);
        if (!all_finite(out, block)) {
            ok = 0;
            break;
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();
    if (viol != 0)
        ok = 0;
    pl_instance_destroy(&s);
    return ok;
}

static void test_f9_stress(void)
{
    static const double rates[] = { 44100.0, 48000.0, 96000.0 };
    static const int blocks[] = { 1, 64, 512, 1024 };
    int ri, bi, ok = 1;
    int instOk = 1;

    for (ri = 0; ri < 3; ++ri) {
        for (bi = 0; bi < 4; ++bi) {
            if (!freeze_stress_combo(rates[ri], blocks[bi]))
                ok = 0;
        }
    }
    if (!instance_stress(44100.0, 256))
        instOk = 0;
    if (!instance_stress(48000.0, 128))
        instOk = 0;
    if (!instance_stress(96000.0, 256))
        instOk = 0;

    check(ok && instOk, "F9",
          "44.1/48/96 kHz, blocks 1/64/512/1024, rapid toggles, MIDI storm, RT guard 0");
}

/* ------------------------------------------------------------------ */
int main(void)
{
    printf("freeze_test: Start (WP-114)\n");
    test_f1_bypass();
    test_f2_pingpong();
    test_f3_phase_loop();
    test_f4_phrase();
    test_f5_auto_level();
    test_f6_instance();
    test_f7_midi_routing();
    test_f8_adsr();
    test_f9_stress();

    if (g_failures == 0) {
        printf("freeze_test: PASS\n");
        return 0;
    }
    printf("freeze_test: FAIL (%d)\n", g_failures);
    return 1;
}
