/*
 * PitchLab - WP-114 / WP-114b / WP-114c Audio Freeze & Playback ADSR tests.
 *
 * Pure C11, host-neutral. Covers:
 *   F1  Bit-identical bypass at default settings.
 *   F2  Smooth Pad loop: RMS flatness, click-freedom, f0 stability, dual cursor.
 *   F3  Phase Loop: center-aligned seam + energy-preserving crossfade.
 *   F4  Ping-Pong: center-aligned turnarounds + energy-preserving crossfade.
 *   F5  Unified Hold-to-Sample via DAW param, UI hold, CC64 and Freeze CC.
 *   F6  Auto Level normalisation and % crossfade scaling (short/long captures).
 *   F7  Instance integration: Wet frozen, Dry live at exact PDC latency.
 *   F8  Pitch Follow = Live Input in Scale mode.
 *   F9  Per-voice ADSR timing, default bypass and held-voice isolation.
 *   F10 Waveform 128-bin preview + multi-SR / block-size RT stress.
 *   F11 Live-In silence fallback in MIDI Chord + Wet Attack Swell.
 *   F12 Click-free live Loop Crossfade sweep and Freeze Mode switching.
 *   F13 MIDI Chord ADSR attack/release, Scale isolation, default bypass.
 *   F14 MIDI Chord legato C -> F/C retrigger (held bass, Sustain = 0 %).
 *   F15 Live-In note-change retrigger (Attack 300 ms, Sustain 100 %) +
 *       per-voice 15-ms dip timing, skip-dip path, default bit-identity.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_freeze.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_midi_types.h"
#include "pl_pitch_detect.h"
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

static void gen_vowel(float* buf, int n, double sr, double hz, float amp,
                      double* phase)
{
    int i;
    double ph = (phase != NULL) ? *phase : 0.0;
    const double inc = 2.0 * FT_PI * hz / sr;
    for (i = 0; i < n; ++i) {
        const float v = 0.50f * (float)sin(ph)
                      + 0.25f * (float)sin(2.0 * ph + 0.4)
                      + 0.14f * (float)sin(3.0 * ph + 1.1)
                      + 0.08f * (float)sin(4.0 * ph + 2.0);
        buf[i] = amp * v;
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

/* Loop metrics matching the WP-114b Step 0 evaluation. */
typedef struct {
    double rmsSpanDb;
    double maxD2Rms;
    double f0StdCt;
    int    voicedFrames;
} LoopMetrics;

static void eval_loop(const float* y, int len, double sr, double startSec,
                      LoopMetrics* out)
{
    const int start = (int)(startSec * sr);
    const int win = (int)(0.020 * sr);
    const int hop = (int)(0.005 * sr);
    double minDb = 1.0e9, maxDb = -1.0e9;
    double rmsAll = 0.0, maxD2 = 0.0;
    int i;

    memset(out, 0, sizeof(*out));
    for (i = start; i + win <= len; i += hop) {
        double s2 = 0.0;
        int k;
        for (k = 0; k < win; ++k)
            s2 += (double)y[i + k] * (double)y[i + k];
        {
            const double db = 20.0 * log10(sqrt(s2 / (double)win + 1.0e-12));
            if (db < minDb) minDb = db;
            if (db > maxDb) maxDb = db;
        }
    }
    out->rmsSpanDb = (maxDb >= minDb) ? (maxDb - minDb) : 0.0;
    for (i = start; i < len; ++i)
        rmsAll += (double)y[i] * (double)y[i];
    rmsAll = sqrt(rmsAll / (double)((len > start) ? (len - start) : 1)
                  + 1.0e-12);
    for (i = start + 2; i < len; ++i) {
        const double d2 = fabs((double)y[i] - 2.0 * (double)y[i - 1]
                               + (double)y[i - 2]);
        if (d2 > maxD2)
            maxD2 = d2;
    }
    out->maxD2Rms = maxD2 / rmsAll;

    {
        PL_PitchDetector* det = pl_pitch_detect_create();
        double sumMidi = 0.0, sumMidiSq = 0.0;
        int voiced = 0;
        if (det != NULL) {
            pl_pitch_detect_prepare(det, sr);
            for (i = 0; i + 256 <= len; i += 256) {
                PL_PitchResult res;
                int fpos = 0;
                if (pl_pitch_detect_process(det, y + i, 256, &res, &fpos)) {
                    if (i >= start && res.voiced && res.f0 > 20.0f) {
                        const double m = 69.0 + 12.0 * log2((double)res.f0
                                                            / 440.0);
                        sumMidi += m;
                        sumMidiSq += m * m;
                        voiced++;
                    }
                }
            }
            pl_pitch_detect_destroy(&det);
        }
        if (voiced > 1) {
            const double mu = sumMidi / (double)voiced;
            const double var = sumMidiSq / (double)voiced - mu * mu;
            out->f0StdCt = 100.0 * sqrt((var > 0.0) ? var : 0.0);
        }
        out->voicedFrames = voiced;
    }
}

/* Directly hold-sample `seconds` of generated signal, then release. */
static void freeze_capture_direct(PL_Freeze* f, double sr, double seconds,
                                  int block, int vowel, double hz,
                                  float amp)
{
    float in[1024], out[1024];
    double phase = 0.0;
    int total = (int)(seconds * sr + 0.5);
    int pos = 0;
    pl_freeze_trigger_edge(f, 1);
    while (pos < total) {
        int n = block;
        if (n > total - pos)
            n = total - pos;
        if (n > 1024)
            n = 1024;
        if (vowel)
            gen_vowel(in, n, sr, hz, amp, &phase);
        else
            gen_sine(in, n, sr, hz, amp, &phase);
        (void)pl_freeze_process(f, in, out, n);
        pos += n;
    }
    pl_freeze_trigger_edge(f, 0);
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
/* F2/F3/F4: the three seamless loop modes                             */
/* ------------------------------------------------------------------ */
static void run_mode_loop_check(int mode, const char* tag, int checkF0)
{
    static float out[2 * FT_SR_I];
    PL_Freeze* f = pl_freeze_create();
    float in[FT_BLOCK];
    int ok = (f != NULL);
    int total, pos;
    LoopMetrics m;
    float p1Min = 1.0f, p1Max = 0.0f;
    float p2Min = 1.0f, p2Max = -1.0f;
    int haveDual = 0;

    if (f == NULL) {
        check(0, tag, "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
    pl_freeze_set_mode(f, mode);
    pl_freeze_set_xfade_pct(f, PL_FREEZE_XFADE_PCT_DEFAULT);
    pl_freeze_set_auto_level(f, 0);

    freeze_capture_direct(f, FT_SR, 0.30, FT_BLOCK, 1, 220.0, 0.30f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
    ok = ok && (fabs((double)pl_freeze_get_loop_sec(f) - 0.30) < 0.01);
    ok = ok && (pl_freeze_get_xfade_eff_ms(f) > 0.0f);

    memset(in, 0, sizeof(in));
    total = 2 * FT_SR_I;
    for (pos = 0; pos < total; pos += FT_BLOCK) {
        int len = FT_BLOCK;
        float p1, p2;
        if (len > total - pos)
            len = total - pos;
        (void)pl_freeze_process(f, in, out + pos, len);
        p1 = pl_freeze_get_play_pos01(f);
        p2 = pl_freeze_get_play_pos2(f);
        ok = ok && (p1 >= 0.0f && p1 <= 1.0f);
        if (p1 < p1Min) p1Min = p1;
        if (p1 > p1Max) p1Max = p1;
        if (mode == PL_FREEZE_MODE_SMOOTH_PAD) {
            if (p2 >= 0.0f) {
                haveDual = 1;
                if (p2 < p2Min) p2Min = p2;
                if (p2 > p2Max) p2Max = p2;
                ok = ok && (p2 <= 1.0f);
            }
        } else {
            ok = ok && (p2 < -0.5f);
        }
    }

    ok = ok && all_finite(out, total);
    eval_loop(out, total, FT_SR, 0.05, &m);
    ok = ok && (m.rmsSpanDb < 1.2);
    ok = ok && (m.maxD2Rms < 0.02);
    if (checkF0) {
        ok = ok && (m.f0StdCt < 5.0);
        ok = ok && (m.voicedFrames > 5);
    }
    if (mode == PL_FREEZE_MODE_SMOOTH_PAD) {
        ok = ok && haveDual;
        ok = ok && (p2Max > p2Min);
        ok = ok && (p1Max > p1Min);
    }

    {
        char detail[220];
        snprintf(detail, sizeof(detail),
                 "RMS span=%.2f dB, maxD2/rms=%.4f, f0 std=%.2f ct "
                 "(voiced=%d), cursors=%s",
                 m.rmsSpanDb, m.maxD2Rms, m.f0StdCt, m.voicedFrames,
                 (mode == PL_FREEZE_MODE_SMOOTH_PAD) ? "dual" : "single");
        check(ok, tag, detail);
    }
    pl_freeze_destroy(&f);
}

static void test_f2_smooth_pad(void)
{
    run_mode_loop_check(PL_FREEZE_MODE_SMOOTH_PAD, "F2", 1);
}

static void test_f3_phase_loop(void)
{
    run_mode_loop_check(PL_FREEZE_MODE_PHASE_LOOP, "F3", 0);
}

static void test_f4_pingpong(void)
{
    run_mode_loop_check(PL_FREEZE_MODE_PING_PONG, "F4", 1);
}

/* ------------------------------------------------------------------ */
/* F5: unified Hold-to-Sample via all four sources                     */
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

static PL_MidiInEvent mk_midi(int type, int note, int vel, int value)
{
    PL_MidiInEvent e = {0};

    memset(&e, 0, sizeof(e));
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = vel;
    e.value = value;
    return e;
}

static void get_ui_state(PL_Instance* s, PL_UiState* ui)
{
    memset(ui, 0, sizeof(*ui));
    pl_instance_get_ui(s, ui);
}

static int ui_wave_nonzero(const PL_UiState* ui)
{
    int i;
    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        if (ui->freezeWaveMin[i] != 0.0f || ui->freezeWaveMax[i] != 0.0f)
            return 1;
    }
    return 0;
}

static int ui_wave_all_zero(const PL_UiState* ui)
{
    int i;
    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        if (ui->freezeWaveMin[i] != 0.0f || ui->freezeWaveMax[i] != 0.0f)
            return 0;
    }
    return 1;
}

/* source: 0 = parameter, 1 = UI hold, 2 = CC64, 3 = Freeze MIDI CC */
static void f5_run(PL_Instance* s, PL_ParamBlock* b, int source, int down,
                   int blocks, int blockN, double hz, float amp,
                   double* phase)
{
    float inbuf[1024], outbuf[1024];
    PL_MidiInEvent ev = {0};

    int hasEv = 0;
    int bi;

    memset(&ev, 0, sizeof(ev));
    ev.channel = 1;
    if (source == 0) {
        b->value[PL_PARAM_FREEZE_ACTIVE] = down ? 1.0f : 0.0f;
    } else if (source == 1) {
        pl_instance_freeze_ui_hold(s, down ? 1 : 0);
    } else if (source == 2) {
        ev.type = PL_MIDIIN_SUSTAIN;
        ev.value = down ? 127 : 0;
        hasEv = 1;
    } else {
        ev.type = PL_MIDIIN_CC;
        ev.note = 66;
        ev.value = down ? 127 : 0;
        hasEv = 1;
    }

    for (bi = 0; bi < blocks; ++bi) {
        gen_sine(inbuf, blockN, FT_SR, hz, amp, phase);
        inst_block(s, b, inbuf, outbuf, blockN,
                   (hasEv && bi == 0) ? &ev : NULL,
                   (hasEv && bi == 0) ? 1 : 0);
    }
}

static void test_f5_hold_sources(void)
{
    int source;
    int okAll = 1;

    for (source = 0; source < 4; ++source) {
        PL_ParamBlock b;
        PL_Instance* s;
        PL_UiState ui;
        double phase = 0.0;
        int ok = 1;

        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
        b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
        b.value[PL_PARAM_SUSTAIN_MODE] = (source == 2) ? 1.0f : 0.0f;
        b.value[PL_PARAM_FREEZE_MIDI_CC] = (source == 3) ? 66.0f : 0.0f;
        b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
        s = pl_instance_create();
        if (s == NULL || pl_instance_prepare(s, FT_SR, 512, 2, 2, &b) != 0) {
            if (s != NULL) pl_instance_destroy(&s);
            check(0, "F5", "instance create failed");
            return;
        }

        /* Short tap while LIVE is a no-op. */
        f5_run(s, &b, source, 1, 2, 512, 220.0, 0.4f, &phase);
        f5_run(s, &b, source, 0, 1, 512, 220.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);
        ok = ok && (ui.freezeLoopSec == 0.0f);

        /* Hold >= 180 ms -> release -> FROZEN + looping. */
        f5_run(s, &b, source, 1, 20, 512, 220.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_RECORDING);
        ok = ok && (ui.freezeLoopSec > 0.18f);
        f5_run(s, &b, source, 0, 1, 512, 220.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        ok = ok && (ui.freezeLoopSec >= 0.18f);
        ok = ok && (ui.freezePlayPos01 >= 0.0f
                    && ui.freezePlayPos01 <= 1.0f);
        ok = ok && (ui.freezePlayPos2 >= 0.0f
                    && ui.freezePlayPos2 <= 1.0f);
        ok = ok && ui_wave_nonzero(&ui);

        /* Short tap while FROZEN clears to LIVE and resets telemetry. */
        f5_run(s, &b, source, 1, 2, 512, 220.0, 0.4f, &phase);
        f5_run(s, &b, source, 0, 1, 512, 220.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);
        ok = ok && (ui.freezeLoopSec == 0.0f);
        ok = ok && (ui.freezePlayPos01 == 0.0f);
        ok = ok && (ui.freezePlayPos2 < -0.5f);
        ok = ok && (ui.freezeNormGain == 1.0f);
        ok = ok && ui_wave_all_zero(&ui);

        /* Hold >= 180 ms while FROZEN replaces the loop. */
        f5_run(s, &b, source, 1, 20, 512, 330.0, 0.4f, &phase);
        f5_run(s, &b, source, 0, 1, 512, 330.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        ok = ok && (ui.freezeLoopSec >= 0.18f);
        ok = ok && (ui.freezeCapturedF0 > 240.0f);

        /* Explicit UI clear (× button) clears immediately. */
        pl_instance_freeze_ui_clear(s);
        f5_run(s, &b, source, 0, 1, 512, 330.0, 0.4f, &phase);
        get_ui_state(s, &ui);
        ok = ok && (ui.freezeState == PL_FREEZE_STATE_LIVE);
        ok = ok && (ui.freezeLoopSec == 0.0f);
        ok = ok && (ui.freezePlayPos01 == 0.0f);
        ok = ok && (ui.freezePlayPos2 < -0.5f);
        ok = ok && (ui.freezeNormGain == 1.0f);
        ok = ok && ui_wave_all_zero(&ui);

        if (!ok)
            okAll = 0;
        {
            char detail[160];
            const char* names[4] = { "DAW param", "UI hold", "CC64",
                                     "Freeze CC" };
            snprintf(detail, sizeof(detail),
                     "%s: short tap no-op, hold/release, clear resets, re-hold",
                     names[source]);
            check(ok, "F5", detail);
        }
        pl_instance_destroy(&s);
    }

    /* 8.0 s auto-commit without overflow (held continuously). */
    {
        PL_ParamBlock b;
        PL_Instance* s;
        PL_UiState ui;
        double phase = 0.0;
        int ok = 1;
        int bi;
        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
        b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
        b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
        s = pl_instance_create();
        ok = ok && (s != NULL);
        if (s != NULL) {
            float in[1024], out[1024];
            ok = ok && (pl_instance_prepare(s, FT_SR, 1024, 2, 2, &b) == 0);
            for (bi = 0; bi < 380; ++bi) {
                gen_sine(in, 1024, FT_SR, 220.0, 0.3f, &phase);
                inst_block(s, &b, in, out, 1024, NULL, 0);
                if (!all_finite(out, 1024))
                    ok = 0;
            }
            get_ui_state(s, &ui);
            ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
            ok = ok && (ui.freezeLoopSec > (float)PL_FREEZE_MAX_SEC - 0.02f);
            ok = ok && (ui.freezeLoopSec <= (float)PL_FREEZE_MAX_SEC + 1.0e-4f);
            b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
            for (bi = 0; bi < 2; ++bi) {
                gen_sine(in, 1024, FT_SR, 220.0, 0.3f, &phase);
                inst_block(s, &b, in, out, 1024, NULL, 0);
            }
            get_ui_state(s, &ui);
            ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
            pl_instance_destroy(&s);
        }
        check(ok && okAll, "F5",
              "all four sources + 8.0 s auto-commit");
    }
}

/* ------------------------------------------------------------------ */
/* F6: Auto Level + % crossfade scaling                                */
/* ------------------------------------------------------------------ */
static void auto_level_case(PL_Freeze* f, float amp, float gmin, float gmax,
                            int check_target, int check_peak,
                            int* okPtr, char* detail, size_t detailN)
{
    float in[FT_BLOCK], scratch[FT_BLOCK];
    static float out[14400];
    int pos, n, okay = 1;
    float g, p;
    double rms;

    pl_freeze_reset(f);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_SMOOTH_PAD);
    pl_freeze_set_auto_level(f, 1);
    freeze_capture_direct(f, FT_SR, 0.30, FT_BLOCK, 0, 220.0, amp);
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

static double expected_xfade_ms(int mode, int len, double sr, float pct)
{
    if (mode == PL_FREEZE_MODE_PHASE_LOOP) {
        int xf = (int)llround((double)(pct * 0.01f) * (double)len);
        int maxXf = (len / 2 > 1) ? len / 2 : 1;
        if (maxXf < 64) {
            if (xf < 1) xf = 1;
            if (xf > maxXf) xf = maxXf;
        } else {
            if (xf < 64) xf = 64;
            if (xf > maxXf) xf = maxXf;
        }
        return (double)xf * 1000.0 / sr;
    }
    if (mode == PL_FREEZE_MODE_PING_PONG) {
        int xf = (int)llround((double)(pct * 0.01f) * (double)len);
        int maxXf = (len / 3 > 1) ? len / 3 : 1;
        if (maxXf < 64) {
            if (xf < 1) xf = 1;
            if (xf > maxXf) xf = maxXf;
        } else {
            if (xf < 64) xf = 64;
            if (xf > maxXf) xf = maxXf;
        }
        return (double)xf * 1000.0 / sr;
    }
    {
        const float hopMs = 25.0f
            + ((pct - PL_FREEZE_XFADE_PCT_MIN) / 48.0f) * 65.0f;
        int H = (int)llround((double)hopMs * 0.001 * sr);
        int maxH = (len / 3 > 1) ? len / 3 : 1;
        if (maxH < 256) {
            if (H > maxH) H = maxH;
            if (H < 1) H = 1;
        } else {
            if (H < 256) H = 256;
            if (H > maxH) H = maxH;
        }
        return (double)H * 1000.0 / sr;
    }
}

static void test_f6_auto_level_and_xfade(void)
{
    PL_Freeze* f = pl_freeze_create();
    int ok = (f != NULL);
    char dq[96], dl[96], ds[96];
    int mode;

    if (f == NULL) {
        check(0, "F6", "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);

    auto_level_case(f, 0.0282f, 5.8f, 6.8f, 1, 1, &ok, dq, sizeof(dq));
    auto_level_case(f, 0.7079f, 0.24f, 0.27f, 1, 1, &ok, dl, sizeof(dl));
    auto_level_case(f, 0.000447f, 0.999f, 1.001f, 0, 0, &ok, ds, sizeof(ds));
    check(ok, "F6", "quiet/loud/silence auto-level within bounds");
    printf("          quiet: %s\n          loud : %s\n          floor: %s\n",
           dq, dl, ds);

    for (mode = 0; mode < PL_FREEZE_MODE_COUNT; ++mode) {
        static const double secs[2] = { 0.25, 2.0 };
        int si;
        for (si = 0; si < 2; ++si) {
            const int len = (int)llround(secs[si] * FT_SR);
            double expMs, gotMs;
            pl_freeze_reset(f);
            pl_freeze_set_mode(f, mode);
            pl_freeze_set_xfade_pct(f, PL_FREEZE_XFADE_PCT_DEFAULT);
            pl_freeze_set_auto_level(f, 0);
            freeze_capture_direct(f, FT_SR, secs[si], 512, 0, 220.0, 0.4f);
            expMs = expected_xfade_ms(mode, len,
                                      FT_SR, PL_FREEZE_XFADE_PCT_DEFAULT);
            gotMs = pl_freeze_get_xfade_eff_ms(f);
            if (fabs(gotMs - expMs) > 0.05) {
                printf("          xfade mismatch mode=%d sec=%.2f got=%.2f exp=%.2f\n",
                       mode, secs[si], gotMs, expMs);
                ok = 0;
            }
        }
    }
    /* Changing % while frozen re-scales the effective ms immediately. */
    {
        const int len = (int)llround(2.0 * FT_SR);
        double exp10, exp50;
        pl_freeze_reset(f);
        pl_freeze_set_mode(f, PL_FREEZE_MODE_PHASE_LOOP);
        pl_freeze_set_xfade_pct(f, 30.0f);
        pl_freeze_set_auto_level(f, 0);
        freeze_capture_direct(f, FT_SR, 2.0, 512, 0, 220.0, 0.4f);
        pl_freeze_set_xfade_pct(f, 10.0f);
        exp10 = expected_xfade_ms(PL_FREEZE_MODE_PHASE_LOOP, len,
                                  FT_SR, 10.0f);
        if (fabs(pl_freeze_get_xfade_eff_ms(f) - exp10) > 0.05)
            ok = 0;
        pl_freeze_set_xfade_pct(f, 50.0f);
        exp50 = expected_xfade_ms(PL_FREEZE_MODE_PHASE_LOOP, len,
                                  FT_SR, 50.0f);
        if (fabs(pl_freeze_get_xfade_eff_ms(f) - exp50) > 0.05)
            ok = 0;
    }
    check(ok, "F6", "auto level + % crossfade scaling (250 ms / 2 s)");
    pl_freeze_destroy(&f);
}

/* ------------------------------------------------------------------ */
/* F7: instance integration - Wet frozen, Dry live at PDC              */
/* ------------------------------------------------------------------ */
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

static void test_f7_instance(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    double phase = 0.0;
    int lat0, lat1, lat2, ok = 1;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;

    s = pl_instance_create();
    if (s == NULL) {
        check(0, "F7", "instance create failed");
        return;
    }
    ok = ok && (pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) == 0);
    lat0 = pl_instance_latency(s);

    /* Warm live ring, then hold the DAW Freeze parameter >= 180 ms. */
    inst_run_tone(s, &b, 100, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
    inst_run_tone(s, &b, 40, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);
    lat1 = pl_instance_latency(s);
    ok = ok && (lat0 == lat1);
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    inst_run_tone(s, &b, 2, 256, 220.0, 0.5f, &phase, NULL, 0, NULL);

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
        check(ok, "F7", detail);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* F8: Pitch Follow = Live Input in Scale mode                         */
/* ------------------------------------------------------------------ */
static void test_f8_pitch_follow(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    double phase = 0.0;
    int ok = 1;
    int bi;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
    b.value[PL_PARAM_HARMONY_KEY] = 0.0f;       /* C */
    b.value[PL_PARAM_HARMONY_SCALE] = 0.0f;     /* Major */
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_THIRD_ABOVE;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
    b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 1.0f; /* Live Input */
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;

    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) != 0) {
        if (s != NULL) pl_instance_destroy(&s);
        check(0, "F8", "instance create failed");
        return;
    }

    /* Record 220 Hz (A3) for 300 ms, release to commit the frozen vowel. */
    {
        float inbuf[256], outbuf[256];
        b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
        for (bi = 0; bi < 60; ++bi) {
            gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
            inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
        }
        b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
        for (bi = 0; bi < 4; ++bi) {
            gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
            inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
        }
    }
    get_ui_state(s, &ui);
    ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
    ok = ok && (ui.freezeCapturedF0 > 180.0f
                && ui.freezeCapturedF0 < 270.0f);

    /* Feed a live 330 Hz (E4) melody while frozen. */
    {
        static float wet[220 * 256];
        float inbuf[256], outbuf[256];
        double freq, cents, expectedHz = 0.0;
        int validNote = -1;
        for (bi = 0; bi < 220; ++bi) {
            gen_sine(inbuf, 256, FT_SR, 330.0, 0.4f, &phase);
            inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            if (bi >= 140)
                memcpy(wet + (bi - 140) * 256, outbuf,
                       (size_t)256 * sizeof(float));
        }
        get_ui_state(s, &ui);
        {
            int v;
            for (v = 0; v < PL_MAX_VOICES; ++v) {
                if (ui.voiceNote[v] >= 0) {
                    validNote = ui.voiceNote[v];
                    break;
                }
            }
        }
        if (validNote >= 0) {
            expectedHz = 440.0 * pow(2.0, ((double)validNote - 69.0) / 12.0);
        }
        freq = detect_freq_zc(wet, 80 * 256, FT_SR);
        cents = (expectedHz > 0.0) ? cents_off(freq, expectedHz) : 0.0;
        ok = ok && all_finite(wet, 80 * 256);
        ok = ok && (validNote >= 0);
        ok = ok && (freq > 250.0);
        ok = ok && (expectedHz > 0.0 && fabs(cents) <= 100.0);
        if (!ok) {
            printf("          live-follow wet f0=%.2f note=%d exp=%.2f "
                   "(%+.1f ct) captured=%.2f\n",
                   freq, validNote, expectedHz, cents, ui.freezeCapturedF0);
        }
    }

    /* Dry path must still carry the live E4 (330 Hz). */
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    {
        static float dry[100 * 256];
        float inbuf[256], outbuf[256];
        double freq, cents;
        for (bi = 0; bi < 100; ++bi) {
            gen_sine(inbuf, 256, FT_SR, 330.0, 0.4f, &phase);
            inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            if (bi >= 40)
                memcpy(dry + (bi - 40) * 256, outbuf,
                       (size_t)256 * sizeof(float));
        }
        freq = detect_freq_zc(dry, 60 * 256, FT_SR);
        cents = cents_off(freq, 330.0);
        ok = ok && all_finite(dry, 60 * 256);
        ok = ok && (fabs(cents) <= 50.0);
        if (fabs(cents) > 50.0)
            printf("          dry f0=%.2f (%+.1f ct)\n", freq, cents);
    }

    check(ok, "F8",
          "Pitch Follow Live Input: frozen A3 follows live E4 in Scale; Dry stays E4");
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* F9: per-voice ADSR                                                  */
/* ------------------------------------------------------------------ */
static void tick_pool(PL_VoicePool* p, int samples)
{
    int i;
    for (i = 0; i < samples; ++i)
        pl_voice_pool_tick(p);
}

static void test_f9_adsr(void)
{
    PL_VoicePool* p = pl_voice_pool_create();
    PL_Voice* vo;
    int v, ok = 1;

    if (p == NULL) {
        check(0, "F9", "voice pool create failed");
        return;
    }

    /* Default 0/0/100/20 ms is bit-identical to the untouched legacy path. */
    {
        PL_VoicePool* p0 = pl_voice_pool_create();
        PL_VoicePool* p1 = pl_voice_pool_create();
        PL_Voice* v0;
        PL_Voice* v1;
        ok = ok && (p0 != NULL && p1 != NULL);
        if (p0 != NULL && p1 != NULL) {
            pl_voice_pool_prepare(p0, FT_SR, 1);
            pl_voice_pool_prepare(p1, FT_SR, 1);
            pl_voice_pool_set_env_adsr(p1, 0.0f, 0.0f, 100.0f, 20.0f);
            v = pl_voice_pool_note_on_vel(p0, 60, 100, 1.0f);
            (void)v;
            v = pl_voice_pool_note_on_vel(p1, 60, 100, 1.0f);
            v0 = pl_voice_pool_get_voice(p0, 0);
            v1 = pl_voice_pool_get_voice(p1, 0);
            ok = ok && (v0 != NULL && v1 != NULL);
            if (v0 != NULL && v1 != NULL) {
                tick_pool(p0, (int)(0.050 * FT_SR));
                tick_pool(p1, (int)(0.050 * FT_SR));
                ok = ok && (v0->state == v1->state);
                ok = ok && (v0->gain == v1->gain);
                pl_voice_pool_note_off(p0, 60);
                pl_voice_pool_note_off(p1, 60);
                tick_pool(p0, (int)(0.030 * FT_SR));
                tick_pool(p1, (int)(0.030 * FT_SR));
                ok = ok && (v0->state == v1->state);
                ok = ok && (v0->gain == v1->gain);
            }
        }
        if (p0 != NULL) pl_voice_pool_destroy(&p0);
        if (p1 != NULL) pl_voice_pool_destroy(&p1);
    }
    pl_voice_pool_destroy(&p);

    /* Custom ADSR timing. */
    p = pl_voice_pool_create();
    if (p == NULL) {
        ok = 0;
    } else {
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
    }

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

    check(ok, "F9",
          "default bypass, custom A->D->S->R, held voices legacy, 20 ms steal");
}

/* ------------------------------------------------------------------ */
/* F10: waveform bins + multi-SR / block-size stress + RT guard        */
/* ------------------------------------------------------------------ */
static int count_nonzero_bins(const float* mn, const float* mx, int n)
{
    int i, cnt = 0;
    for (i = 0; i < n; ++i) {
        if (mn[i] != 0.0f || mx[i] != 0.0f)
            cnt++;
    }
    return cnt;
}

static void test_f10_waveform_and_stress(void)
{
    int ok = 1;
    {
        PL_Freeze* f = pl_freeze_create();
        float in[128], out[128];
        float mn[PL_FREEZE_WAVE_BINS], mx[PL_FREEZE_WAVE_BINS];
        double phase = 0.0;
        int i, n0, nRec, nFrozen, nLive, pos;

        ok = ok && (f != NULL);
        if (f != NULL) {
            ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
            pl_freeze_set_mode(f, PL_FREEZE_MODE_SMOOTH_PAD);
            pl_freeze_set_auto_level(f, 0);
            ok = ok && (pl_freeze_get_waveform(f, mn, mx,
                                               PL_FREEZE_WAVE_BINS) == 0);
            ok = ok && (count_nonzero_bins(mn, mx, PL_FREEZE_WAVE_BINS) == 0);

            pl_freeze_trigger_edge(f, 1);
            for (pos = 0; pos < (int)(0.12 * FT_SR); pos += 128) {
                gen_vowel(in, 128, FT_SR, 220.0, 0.35f, &phase);
                (void)pl_freeze_process(f, in, out, 128);
            }
            n0 = pl_freeze_get_waveform(f, mn, mx, PL_FREEZE_WAVE_BINS);
            ok = ok && (n0 == PL_FREEZE_WAVE_BINS);
            nRec = count_nonzero_bins(mn, mx, PL_FREEZE_WAVE_BINS);
            ok = ok && (nRec > 0 && nRec < 80);

            for (pos = 0; pos < (int)(0.18 * FT_SR); pos += 128) {
                gen_vowel(in, 128, FT_SR, 220.0, 0.35f, &phase);
                (void)pl_freeze_process(f, in, out, 128);
            }
            pl_freeze_trigger_edge(f, 0);
            ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);
            nFrozen = pl_freeze_get_waveform(f, mn, mx,
                                             PL_FREEZE_WAVE_BINS);
            ok = ok && (nFrozen == PL_FREEZE_WAVE_BINS);
            ok = ok && (count_nonzero_bins(mn, mx, PL_FREEZE_WAVE_BINS) > 0);

            pl_freeze_unfreeze(f);
            nLive = pl_freeze_get_waveform(f, mn, mx, PL_FREEZE_WAVE_BINS);
            ok = ok && (nLive == 0);
            ok = ok && (count_nonzero_bins(mn, mx, PL_FREEZE_WAVE_BINS) == 0);
            for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i)
                ok = ok && (mn[i] == 0.0f && mx[i] == 0.0f);
            pl_freeze_destroy(&f);
        }
    }

    {
        static const double rates[] = { 44100.0, 48000.0, 96000.0 };
        static const int blocks[] = { 1, 64, 512, 1024 };
        int ri, bi;
        int freezeOk = 1, instOk = 1;

        for (ri = 0; ri < 3; ++ri) {
            for (bi = 0; bi < 4; ++bi) {
                PL_Freeze* f = pl_freeze_create();
                float in[1024], out[1024];
                double phase = 0.0;
                long long total = (long long)(0.45 * rates[ri]);
                long long pos = 0;
                long long phaseStart = 0;
                int phaseId = 0;
                int held = 0;
                int step = 0;
                int viol;
                if (f == NULL || pl_freeze_prepare(f, rates[ri]) != 0) {
                    if (f != NULL) pl_freeze_destroy(&f);
                    freezeOk = 0;
                    continue;
                }
                pl_freeze_set_mode(f, PL_FREEZE_MODE_SMOOTH_PAD);
                pl_freeze_set_auto_level(f, 1);
                pl_rt_guard_reset();
                pl_rt_guard_enter("freeze stress");
                while (pos < total) {
                    int len = blocks[bi];
                    int i;
                    if (len > (int)(total - pos))
                        len = (int)(total - pos);
                    gen_vowel(in, len, rates[ri], 220.0, 0.35f, &phase);
                    if (len > 0 && (step % 23) == 0) in[0] = NAN;
                    if (len > 1 && (step % 31) == 0) in[1] = INFINITY;

                    if ((step % 11) == 0)
                        pl_freeze_set_mode(f,
                            (step / 11) % PL_FREEZE_MODE_COUNT);
                    if ((step % 17) == 0)
                        pl_freeze_set_xfade_pct(f,
                            (float)(5 + (step / 17) % 40));
                    if ((step % 19) == 0)
                        pl_freeze_set_auto_level(f, (step / 19) % 2);
                    if ((step % 53) == 0)
                        pl_freeze_unfreeze(f);

                    /* Hold ~220 ms, freeze ~60 ms, short-tap ~25 ms, live. */
                    {
                        long long dur = pos - phaseStart;
                        if (phaseId == 0) {
                            if (!held) { pl_freeze_trigger_edge(f, 1); held = 1; }
                            if (dur >= (long long)(0.22 * rates[ri])) {
                                pl_freeze_trigger_edge(f, 0); held = 0;
                                phaseId = 1; phaseStart = pos;
                            }
                        } else if (phaseId == 1) {
                            if (dur >= (long long)(0.06 * rates[ri])) {
                                phaseId = 2; phaseStart = pos;
                            }
                        } else if (phaseId == 2) {
                            if (!held) { pl_freeze_trigger_edge(f, 1); held = 1; }
                            if (dur >= (long long)(0.025 * rates[ri])) {
                                pl_freeze_trigger_edge(f, 0); held = 0;
                                phaseId = 3; phaseStart = pos;
                            }
                        } else {
                            if (dur >= (long long)(0.02 * rates[ri])) {
                                phaseId = 0; phaseStart = pos;
                            }
                        }
                    }

                    (void)pl_freeze_process(f, in, out, len);
                    for (i = 0; i < len; ++i) {
                        if (!isfinite(out[i])) {
                            freezeOk = 0;
                            break;
                        }
                    }
                    if (!freezeOk)
                        break;
                    pos += len;
                    step++;
                }
                pl_freeze_trigger_edge(f, 0);
                pl_rt_guard_exit();
                viol = pl_rt_guard_violation_count();
                if (viol != 0)
                    freezeOk = 0;
                pl_freeze_destroy(&f);
            }
        }

        /* Instance-level stress across SR/block combinations. */
        for (ri = 0; ri < 3; ++ri) {
            double sr = rates[ri];
            int block = (ri == 0) ? 256 : ((ri == 1) ? 128 : 256);
            int nblocks = (sr > 60000.0) ? 140 : 260;
            PL_ParamBlock b;
            PL_Instance* s;
            float in[1024], out[1024];
            double phase = 0.0;
            int bi, viol;
            block_defaults(&b);
            b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
            b.value[PL_PARAM_MAX_VOICES] = 16.0f;
            b.value[PL_PARAM_DRY_WET] = 100.0f;
            b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
            b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 1.0f;
            b.value[PL_PARAM_FREEZE_XFADE_PCT] = 30.0f;
            b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 0.0f;
            b.value[PL_PARAM_SUSTAIN_MODE] = 1.0f;
            b.value[PL_PARAM_FREEZE_MIDI_CC] = 66.0f;
            s = pl_instance_create();
            if (s == NULL || pl_instance_prepare(s, sr, block, 2, 2, &b) != 0) {
                if (s != NULL) pl_instance_destroy(&s);
                instOk = 0;
                continue;
            }
            for (bi = 0; bi < 20; ++bi) {
                gen_sine(in, block, sr, 220.0, 0.4f, &phase);
                inst_block(s, &b, in, out, block, NULL, 0);
            }
            pl_rt_guard_reset();
            pl_rt_guard_enter("instance freeze stress");
            for (bi = 0; bi < nblocks; ++bi) {
                PL_MidiInEvent evs[10] = {0};

                int nev = 0;
                gen_sine(in, block, sr, 220.0, 0.4f, &phase);
                if ((bi % 13) == 0 && block > 0) in[0] = NAN;

                b.value[PL_PARAM_FREEZE_ACTIVE] =
                    ((bi % 100) < 72) ? 1.0f : 0.0f;
                b.value[PL_PARAM_FREEZE_MODE] =
                    (float)((bi / 7) % PL_FREEZE_MODE_COUNT);
                b.value[PL_PARAM_FREEZE_XFADE_PCT] =
                    (float)(10 + (bi % 35));
                b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] =
                    (float)((bi / 5) % 2);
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
                if ((bi % 37) == 0)
                    pl_instance_freeze_ui_clear(s);

                inst_block(s, &b, in, out, block, evs, nev);
                if (!all_finite(out, block)) {
                    instOk = 0;
                    break;
                }
            }
            pl_rt_guard_exit();
            viol = pl_rt_guard_violation_count();
            if (viol != 0)
                instOk = 0;
            pl_instance_destroy(&s);
        }

        ok = ok && freezeOk && instOk;
    }

    check(ok, "F10",
          "128-bin waveform live/record/frozen/unfreeze + 44.1/48/96 kHz, "
          "blocks 1/64/512/1024, RT guard 0");
}

/* ------------------------------------------------------------------ */
/* F11: Live-In silence fallback in MIDI Chord + Wet Attack Swell      */
/* ------------------------------------------------------------------ */
static float mean_active_voice_note(const PL_UiState* ui, int* countOut)
{
    float sum = 0.0f;
    int v, n = 0;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (ui->voiceState[v] != PL_VOICE_IDLE && ui->voiceNote[v] >= 0) {
            sum += (float)ui->voiceNote[v];
            n++;
        }
    }
    if (countOut != NULL)
        *countOut = n;
    return (n > 0) ? (sum / (float)n) : 0.0f;
}

static void test_f11_live_in_silence_fallback(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    PL_MidiInEvent onC[3] = {0};

    double phase = 0.0;
    float inbuf[256], outbuf[256];
    int ok = 1, bi, k;
    int nBefore = 0, nAfter = 0;
    float meanBefore = 0.0f, meanAfter = 0.0f;
    double rmsChord, rmsAfter;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
    b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 1.0f;   /* Live Input */
    b.value[PL_PARAM_WET_ATTACK_SWELL_MS] = 30.0f;
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;

    memset(onC, 0, sizeof(onC));
    for (k = 0; k < 3; ++k) {
        onC[k].type = PL_MIDIIN_NOTE_ON;
        onC[k].channel = 1;
        onC[k].note = (k == 0) ? 60 : ((k == 1) ? 64 : 67);
        onC[k].velocity = 100;
    }

    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) != 0) {
        if (s != NULL) pl_instance_destroy(&s);
        check(0, "F11", "instance create failed");
        return;
    }

    /* Capture 220 Hz vowel (~320 ms), commit, then run with silent live mic. */
    b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
    for (bi = 0; bi < 60; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    for (bi = 0; bi < 6; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    get_ui_state(s, &ui);
    ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
    ok = ok && (ui.freezeCapturedF0 > 180.0f
                && ui.freezeCapturedF0 < 270.0f);

    /* C-major chord with complete silence on input 1: Wet must stay strong. */
    {
        static float chordOut[64 * 256];
        for (bi = 0; bi < 80; ++bi) {
            memset(inbuf, 0, sizeof(inbuf));
            inst_block(s, &b, inbuf, outbuf, 256,
                       (bi == 0) ? onC : NULL, (bi == 0) ? 3 : 0);
            if (bi >= 40)
                memcpy(chordOut + (bi - 40) * 256, outbuf,
                       (size_t)256 * sizeof(float));
        }
        ok = ok && all_finite(chordOut, 40 * 256);
        rmsChord = rms_of(chordOut, 40 * 256);
        ok = ok && (rmsChord > 0.002);
        get_ui_state(s, &ui);
        meanBefore = mean_active_voice_note(&ui, &nBefore);
        ok = ok && (nBefore > 0);
        ok = ok && (ui.chordRootPc == 0);
    }

    /* Live 330 Hz (E4) singing: chord harmonies shift up smoothly. */
    {
        static float followOut[64 * 256];
        for (bi = 0; bi < 160; ++bi) {
            gen_sine(inbuf, 256, FT_SR, 330.0, 0.4f, &phase);
            inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            if (bi >= 96)
                memcpy(followOut + (bi - 96) * 256, outbuf,
                       (size_t)256 * sizeof(float));
        }
        ok = ok && all_finite(followOut, 64 * 256);
        rmsAfter = rms_of(followOut, 64 * 256);
        ok = ok && (rmsAfter > 0.002);
        get_ui_state(s, &ui);
        meanAfter = mean_active_voice_note(&ui, &nAfter);
        ok = ok && (nAfter > 0);
        ok = ok && (meanAfter > meanBefore + 4.0f);
    }

    {
        char detail[220];
        snprintf(detail, sizeof(detail),
                 "silent-chord rms=%.4f (voices=%d mean=%.1f) -> "
                 "live-E4 rms=%.4f (voices=%d mean=%.1f)",
                 rmsChord, nBefore, (double)meanBefore,
                 rmsAfter, nAfter, (double)meanAfter);
        check(ok, "F11", detail);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* F12: click-free live Loop Crossfade sweep + Freeze Mode switch      */
/* ------------------------------------------------------------------ */
static void test_f12_click_free_reconfig(void)
{
    static float out[320 * 128];
    PL_Freeze* f = pl_freeze_create();
    float in[128];
    int ok = (f != NULL);
    int bi, k;
    float prev = 0.0f, maxJump = 0.0f;
    int havePrev = 0;
    double sumSq = 0.0;

    if (f == NULL) {
        check(0, "F12", "create failed");
        return;
    }
    ok = ok && (pl_freeze_prepare(f, FT_SR) == 0);
    pl_freeze_set_mode(f, PL_FREEZE_MODE_SMOOTH_PAD);
    pl_freeze_set_xfade_pct(f, PL_FREEZE_XFADE_PCT_DEFAULT);
    pl_freeze_set_auto_level(f, 0);
    freeze_capture_direct(f, FT_SR, 0.30, 128, 1, 220.0, 0.30f);
    ok = ok && (pl_freeze_get_state(f) == PL_FREEZE_STATE_FROZEN);

    memset(in, 0, sizeof(in));
    for (bi = 0; bi < 320; ++bi) {
        int modeSel = (bi / 80) % 4;
        int mode = (modeSel == 0) ? PL_FREEZE_MODE_SMOOTH_PAD
                 : ((modeSel == 1) ? PL_FREEZE_MODE_PHASE_LOOP
                 : ((modeSel == 2) ? PL_FREEZE_MODE_PING_PONG
                                   : PL_FREEZE_MODE_SMOOTH_PAD));
        static const float pctz[3] = { 5.0f, 45.0f, 10.0f };
        pl_freeze_set_mode(f, mode);
        pl_freeze_set_xfade_pct(f, pctz[bi % 3]);
        (void)pl_freeze_process(f, in, out + bi * 128, 128);
        for (k = 0; k < 128; ++k) {
            const float y = out[bi * 128 + k];
            if (!isfinite(y))
                ok = 0;
            if (havePrev) {
                const float jump = fabsf(y - prev);
                if (jump > maxJump)
                    maxJump = jump;
            }
            prev = y;
            havePrev = 1;
            sumSq += (double)y * (double)y;
        }
    }
    {
        const double rms = sqrt(sumSq / (double)(320 * 128));
        ok = ok && (rms > 0.01);
        ok = ok && (maxJump < 0.15f);
        {
            char detail[160];
            snprintf(detail, sizeof(detail),
                     "xfade 5/45/10%% every block, modes %s, maxJump=%.4f, "
                     "rms=%.4f", "Pad/Phase/PingPong/Pad", (double)maxJump,
                     rms);
            check(ok, "F12", detail);
        }
    }
    pl_freeze_destroy(&f);
}

/* ------------------------------------------------------------------ */
/* F13: MIDI Chord ADSR attack/release, Scale isolation, default bypass*/
/* ------------------------------------------------------------------ */
static void test_f13_chord_adsr(void)
{
    int ok = 1;

    /* Direct voice-pool path used by MIDI Chord slots. */
    {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int v;
        ok = ok && (p != NULL);
        if (p != NULL) {
            pl_voice_pool_prepare(p, FT_SR, 1);
            pl_voice_pool_set_max_voices(p, 4);
            pl_voice_pool_set_env_adsr(p, 300.0f, 0.0f, 100.0f, 400.0f);
            pl_voice_pool_set_harmony_env_enabled(p, 1);
            v = pl_voice_pool_activate_slot(p, 0, 60, 127, 1.0f);
            ok = ok && (v == 0);
            vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
            ok = ok && (vo != NULL);
            if (vo != NULL) {
                ok = ok && (vo->state == PL_VOICE_ACTIVE);
                ok = ok && (vo->envStage == PL_ENV_ATTACK);
                ok = ok && (vo->isHeldVoice == 0);
                ok = ok && (vo->gain == 0.0f);

                tick_pool(p, (int)(0.030 * FT_SR));
                ok = ok && (vo->envStage == PL_ENV_ATTACK);
                ok = ok && (vo->gain > 0.0f && vo->gain < 0.25f);

                tick_pool(p, (int)(0.370 * FT_SR));
                ok = ok && (vo->gain > 0.85f);

                /* Legato chord change: no gain/ADSR reset. */
                {
                    const float gBefore = vo->gain;
                    const int stBefore = vo->envStage;
                    (void)pl_voice_pool_activate_slot(p, 0, 64, 127,
                                                      1.122f);
                    ok = ok && (vo->gain == gBefore);
                    ok = ok && (vo->envStage == stBefore);
                    ok = ok && (vo->isHeldVoice == 0);
                }

                pl_voice_pool_release_slot(p, 0);
                ok = ok && (vo->state == PL_VOICE_RELEASING);
                ok = ok && (vo->envStage == PL_ENV_RELEASE);

                tick_pool(p, (int)(0.150 * FT_SR));
                ok = ok && (vo->state == PL_VOICE_RELEASING);
                ok = ok && (vo->gain > 0.05f);

                tick_pool(p, (int)(0.400 * FT_SR));
                ok = ok && (vo->state == PL_VOICE_IDLE);
                ok = ok && (vo->gain == 0.0f);
            }
            pl_voice_pool_destroy(&p);
        }
    }

    /* Scale / other modes (flag 0) remain on the legacy held-voice path. */
    {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int v;
        ok = ok && (p != NULL);
        if (p != NULL) {
            pl_voice_pool_prepare(p, FT_SR, 1);
            pl_voice_pool_set_env_adsr(p, 300.0f, 0.0f, 100.0f, 400.0f);
            pl_voice_pool_set_harmony_env_enabled(p, 0);
            v = pl_voice_pool_activate_slot(p, 0, 60, 127, 1.0f);
            ok = ok && (v == 0);
            vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
            ok = ok && (vo != NULL);
            if (vo != NULL) {
                ok = ok && (vo->isHeldVoice == 1);
                ok = ok && (vo->envStage == PL_ENV_LEGACY);
                tick_pool(p, (int)(0.030 * FT_SR));
                ok = ok && (vo->gain > 0.25f);
                tick_pool(p, (int)(0.120 * FT_SR));
                ok = ok && (vo->gain == 1.0f);
                pl_voice_pool_release_slot(p, 0);
                ok = ok && (vo->envStage == PL_ENV_LEGACY);
                tick_pool(p, (int)(0.050 * FT_SR));
                ok = ok && (vo->state == PL_VOICE_IDLE);
            }
            pl_voice_pool_destroy(&p);
        }
    }

    /* Default 0/0/100/20 ms stays bit-identical even with the flag set. */
    {
        PL_VoicePool* p0 = pl_voice_pool_create();
        PL_VoicePool* p1 = pl_voice_pool_create();
        PL_Voice* v0;
        PL_Voice* v1;
        ok = ok && (p0 != NULL && p1 != NULL);
        if (p0 != NULL && p1 != NULL) {
            pl_voice_pool_prepare(p0, FT_SR, 1);
            pl_voice_pool_prepare(p1, FT_SR, 1);
            pl_voice_pool_set_harmony_env_enabled(p0, 0);
            pl_voice_pool_set_harmony_env_enabled(p1, 1);
            (void)pl_voice_pool_activate_slot(p0, 0, 60, 127, 1.0f);
            (void)pl_voice_pool_activate_slot(p1, 0, 60, 127, 1.0f);
            v0 = pl_voice_pool_get_voice(p0, 0);
            v1 = pl_voice_pool_get_voice(p1, 0);
            ok = ok && (v0 != NULL && v1 != NULL);
            if (v0 != NULL && v1 != NULL) {
                ok = ok && (v0->envStage == PL_ENV_LEGACY);
                ok = ok && (v1->envStage == PL_ENV_LEGACY);
                ok = ok && (v0->isHeldVoice == v1->isHeldVoice);
                tick_pool(p0, (int)(0.050 * FT_SR));
                tick_pool(p1, (int)(0.050 * FT_SR));
                ok = ok && (v0->state == v1->state);
                ok = ok && (v0->gain == v1->gain);
                pl_voice_pool_release_slot(p0, 0);
                pl_voice_pool_release_slot(p1, 0);
                tick_pool(p0, (int)(0.030 * FT_SR));
                tick_pool(p1, (int)(0.030 * FT_SR));
                ok = ok && (v0->state == v1->state);
                ok = ok && (v0->gain == v1->gain);
            }
        }
        if (p0 != NULL) pl_voice_pool_destroy(&p0);
        if (p1 != NULL) pl_voice_pool_destroy(&p1);
    }

    /* Instance wiring: MIDI Chord with Chord Hold = Off releases over the
     * ADSR release time instead of returning to idle after 20 ms. */
    {
        PL_ParamBlock b;
        PL_Instance* s;
        PL_UiState ui;
        PL_MidiInEvent onC[3] = {0}, offC[3] = {0};

        double phase = 0.0;
        float inbuf[256], outbuf[256];
        int bi, k;
        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
        b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 0.0f;   /* Chord Hold = Off */
        b.value[PL_PARAM_MAX_VOICES] = 4.0f;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        b.value[PL_PARAM_ENV_ATTACK_MS] = 300.0f;
        b.value[PL_PARAM_ENV_DECAY_MS] = 0.0f;
        b.value[PL_PARAM_ENV_SUSTAIN_PCT] = 100.0f;
        b.value[PL_PARAM_ENV_RELEASE_MS] = 400.0f;

        memset(onC, 0, sizeof(onC));
        memset(offC, 0, sizeof(offC));
        for (k = 0; k < 3; ++k) {
            onC[k].type = PL_MIDIIN_NOTE_ON;
            onC[k].channel = 1;
            onC[k].note = (k == 0) ? 60 : ((k == 1) ? 64 : 67);
            onC[k].velocity = 100;
            offC[k].type = PL_MIDIIN_NOTE_OFF;
            offC[k].channel = 1;
            offC[k].note = onC[k].note;
        }

        s = pl_instance_create();
        ok = ok && (s != NULL);
        if (s != NULL) {
            ok = ok && (pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) == 0);
            for (bi = 0; bi < 20; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            }
            for (bi = 0; bi < 90; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256,
                           (bi == 0) ? onC : NULL, (bi == 0) ? 3 : 0);
            }
            get_ui_state(s, &ui);
            ok = ok && (ui.activeVoices > 0);
            for (bi = 0; bi < 30; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256,
                           (bi == 0) ? offC : NULL, (bi == 0) ? 3 : 0);
            }
            get_ui_state(s, &ui);
            ok = ok && (ui.activeVoices > 0);
            for (bi = 0; bi < 90; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            }
            get_ui_state(s, &ui);
            ok = ok && (ui.activeVoices == 0);
            pl_instance_destroy(&s);
        }
    }

    check(ok, "F13",
          "MIDI Chord A~300ms/D~400ms, legato hold, Scale legacy, "
          "default 0/0/100/20 bit-identical");
}

/* ------------------------------------------------------------------ */
/* F14: MIDI Chord per-slot retrigger (changed notes re-attack,        */
/*      unchanged held/rolled notes stay calm)                         */
/* ------------------------------------------------------------------ */
static void test_f14_chord_legato_retrigger(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    PL_MidiInEvent onC[3] = {0}, change[4] = {0};

    double phase = 0.0;
    float inbuf[256], outbuf[256];
    int bi, k, ok = 1;
    int bassBefore = -1, bassAfter = -1;
    int upperBefore = -1, upperAfter = -1;
    double bassRmsBefore = 0.0, bassPeakAfter = 0.0;
    double upperRmsBefore = 0.0, upperPeakAfter = 0.0, upperTail = 0.0;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_CHORD;
    b.value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_ENV_ATTACK_MS] = 100.0f;
    b.value[PL_PARAM_ENV_DECAY_MS] = 100.0f;
    b.value[PL_PARAM_ENV_SUSTAIN_PCT] = 0.0f;
    b.value[PL_PARAM_ENV_RELEASE_MS] = 20.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
    b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 0.0f;
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_CUSTOM_CHOIR;
    for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k)
        b.value[pl_params_harmony_slot_id(k)] = (float)PL_HSLOT_OFF;

    onC[0] = mk_midi(PL_MIDIIN_NOTE_ON, 48, 100, 0);  /* C3 */
    onC[1] = mk_midi(PL_MIDIIN_NOTE_ON, 52, 100, 0);  /* E3 */
    onC[2] = mk_midi(PL_MIDIIN_NOTE_ON, 55, 100, 0);  /* G3 */
    change[0] = mk_midi(PL_MIDIIN_NOTE_OFF, 52, 0, 0); /* E3 off */
    change[1] = mk_midi(PL_MIDIIN_NOTE_OFF, 55, 0, 0); /* G3 off */
    change[2] = mk_midi(PL_MIDIIN_NOTE_ON, 53, 100, 0);/* F3 */
    change[3] = mk_midi(PL_MIDIIN_NOTE_ON, 57, 100, 0);/* A3, C3 held */

    /* Part A: Unchanged held BASS slot in C -> F/C must NOT re-trigger
     * (prevents rolled-chord stuttering). */
    b.value[PL_PARAM_HARMONY_SLOT_1] = (float)PL_HSLOT_BASS;
    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) != 0) {
        if (s != NULL) pl_instance_destroy(&s);
        check(0, "F14", "instance create failed (part A)");
        return;
    }
    b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
    for (bi = 0; bi < 60; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    for (bi = 0; bi < 6; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    for (bi = 0; bi < 130; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256,
                   (bi == 0) ? onC : NULL, (bi == 0) ? 3 : 0);
        if (bi >= 110)
            bassRmsBefore = (bassRmsBefore * (bi - 110)
                             + rms_of(outbuf, 256)) / (bi - 110 + 1);
    }
    get_ui_state(s, &ui);
    for (k = 0; k < PL_MAX_VOICES; ++k) {
        if (ui.voiceState[k] != PL_VOICE_IDLE && ui.voiceNote[k] >= 0) {
            bassBefore = ui.voiceNote[k];
            break;
        }
    }
    for (bi = 0; bi < 60; ++bi) {
        const double br = (memset(inbuf, 0, sizeof(inbuf)),
                           inst_block(s, &b, inbuf, outbuf, 256,
                                      (bi == 0) ? change : NULL,
                                      (bi == 0) ? 4 : 0),
                           rms_of(outbuf, 256));
        if (br > bassPeakAfter)
            bassPeakAfter = br;
    }
    get_ui_state(s, &ui);
    for (k = 0; k < PL_MAX_VOICES; ++k) {
        if (ui.voiceState[k] != PL_VOICE_IDLE && ui.voiceNote[k] >= 0) {
            bassAfter = ui.voiceNote[k];
            break;
        }
    }
    ok = ok && (bassBefore >= 0 && bassAfter == bassBefore);
    ok = ok && (bassRmsBefore < 1e-3 && bassPeakAfter < 1e-3);
    pl_instance_destroy(&s);

    /* Part B: Changed upper harmony slot (+5th: E4->F4 above A3) in C -> F/C
     * DOES re-trigger cleanly even at Sustain = 0 %, then decays to silence. */
    b.value[PL_PARAM_HARMONY_SLOT_1] = (float)PL_HSLOT_FOLLOW_HIGH_5TH;
    phase = 0.0;
    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) != 0) {
        if (s != NULL) pl_instance_destroy(&s);
        check(0, "F14", "instance create failed (part B)");
        return;
    }
    b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
    for (bi = 0; bi < 60; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
    for (bi = 0; bi < 6; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    for (bi = 0; bi < 130; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256,
                   (bi == 0) ? onC : NULL, (bi == 0) ? 3 : 0);
        if (bi >= 110)
            upperRmsBefore = (upperRmsBefore * (bi - 110)
                              + rms_of(outbuf, 256)) / (bi - 110 + 1);
    }
    get_ui_state(s, &ui);
    for (k = 0; k < PL_MAX_VOICES; ++k) {
        if (ui.voiceState[k] != PL_VOICE_IDLE && ui.voiceNote[k] >= 0) {
            upperBefore = ui.voiceNote[k];
            break;
        }
    }
    for (bi = 0; bi < 60; ++bi) {
        double br;
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256,
                   (bi == 0) ? change : NULL, (bi == 0) ? 4 : 0);
        br = rms_of(outbuf, 256);
        if (br > upperPeakAfter)
            upperPeakAfter = br;
    }
    get_ui_state(s, &ui);
    for (k = 0; k < PL_MAX_VOICES; ++k) {
        if (ui.voiceState[k] != PL_VOICE_IDLE && ui.voiceNote[k] >= 0) {
            upperAfter = ui.voiceNote[k];
            break;
        }
    }
    for (bi = 0; bi < 130; ++bi) {
        memset(inbuf, 0, sizeof(inbuf));
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
        if (bi >= 110)
            upperTail = (upperTail * (bi - 110)
                         + rms_of(outbuf, 256)) / (bi - 110 + 1);
    }
    ok = ok && (upperBefore >= 0 && upperAfter >= 0 && upperAfter != upperBefore);
    ok = ok && (upperRmsBefore < 1e-3 && upperPeakAfter > 0.05 && upperTail < 1e-3);

    {
        char detail[240];
        snprintf(detail, sizeof(detail),
                 "C->F/C per-slot: held bass %d->%d peak=%.5f (calm), "
                 "moved slot %d->%d peak=%.3f tail=%.5f",
                 bassBefore, bassAfter, bassPeakAfter,
                 upperBefore, upperAfter, upperPeakAfter, upperTail);
        check(ok, "F14", detail);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* F15: Live-In note-change retrigger (Attack 300 ms, Sustain 100 %)   */
/* ------------------------------------------------------------------ */
static void test_f15_live_note_retrigger(void)
{
    int ok = 1;

    /* Direct pool timing: 15 ms dip to 0.0, then 300 ms attack. */
    {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int v;
        float factorBefore, glideBefore;
        ok = ok && (p != NULL);
        if (p != NULL) {
            pl_voice_pool_prepare(p, FT_SR, 1);
            pl_voice_pool_set_max_voices(p, 4);
            pl_voice_pool_set_env_adsr(p, 300.0f, 0.0f, 100.0f, 20.0f);
            pl_voice_pool_set_harmony_env_enabled(p, 1);
            v = pl_voice_pool_activate_slot(p, 0, 60, 127, 1.0f);
            vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
            ok = ok && (vo != NULL);
            if (vo != NULL) {
                tick_pool(p, (int)(0.360 * FT_SR));
                ok = ok && (vo->gain > 0.99f);
                factorBefore = vo->factor;
                glideBefore = vo->glideCurFactor;
                pl_voice_pool_retrigger_harmony_slots(p, 1u);
                ok = ok && (vo->envStage == PL_ENV_RETRIGGER_DIP);
                ok = ok && (vo->factor == factorBefore);
                ok = ok && (vo->glideCurFactor == glideBefore);

                tick_pool(p, (int)(0.0075 * FT_SR));
                ok = ok && (vo->envStage == PL_ENV_RETRIGGER_DIP);
                ok = ok && (vo->gain > 0.30f && vo->gain < 0.70f);

                tick_pool(p, (int)(0.0085 * FT_SR));
                ok = ok && (vo->envStage == PL_ENV_ATTACK);
                ok = ok && (vo->gain < 0.05f);

                tick_pool(p, (int)(0.050 * FT_SR));
                ok = ok && (vo->gain > 0.05f && vo->gain < 0.40f);

                tick_pool(p, (int)(0.350 * FT_SR));
                ok = ok && (vo->gain > 0.85f);
            }
            pl_voice_pool_destroy(&p);
        }
    }

    /* Already faded out (gain <= 0.05): straight into Attack, no dip. */
    {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int v;
        ok = ok && (p != NULL);
        if (p != NULL) {
            pl_voice_pool_prepare(p, FT_SR, 1);
            pl_voice_pool_set_max_voices(p, 4);
            pl_voice_pool_set_env_adsr(p, 300.0f, 0.0f, 0.0f, 20.0f);
            pl_voice_pool_set_harmony_env_enabled(p, 1);
            v = pl_voice_pool_activate_slot(p, 0, 60, 127, 1.0f);
            vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
            ok = ok && (vo != NULL);
            if (vo != NULL) {
                tick_pool(p, (int)(0.700 * FT_SR));
                ok = ok && (vo->gain <= 0.05f);
                pl_voice_pool_retrigger_harmony_slots(p, 1u);
                ok = ok && (vo->envStage == PL_ENV_ATTACK);
                ok = ok && (vo->gain <= 0.05f);
            }
            pl_voice_pool_destroy(&p);
        }
    }

    /* Very short attack (<= 0.5 ms): 5-ms anti-click ramp, no dip stage. */
    {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int v;
        ok = ok && (p != NULL);
        if (p != NULL) {
            pl_voice_pool_prepare(p, FT_SR, 1);
            pl_voice_pool_set_max_voices(p, 4);
            pl_voice_pool_set_env_adsr(p, 0.0f, 100.0f, 50.0f, 20.0f);
            pl_voice_pool_set_harmony_env_enabled(p, 1);
            v = pl_voice_pool_activate_slot(p, 0, 60, 127, 1.0f);
            vo = (v >= 0) ? pl_voice_pool_get_voice(p, v) : NULL;
            ok = ok && (vo != NULL);
            if (vo != NULL) {
                tick_pool(p, (int)(0.300 * FT_SR));
                pl_voice_pool_retrigger_harmony_slots(p, 1u);
                ok = ok && (vo->envStage == PL_ENV_ATTACK);
                ok = ok && (vo->gainInc > 0.0f);
            }
            pl_voice_pool_destroy(&p);
        }
    }

    /* Default ADSR 0/0/100/20 must stay bit-identical (retrigger no-op). */
    {
        PL_VoicePool* p0 = pl_voice_pool_create();
        PL_VoicePool* p1 = pl_voice_pool_create();
        PL_Voice* v0;
        PL_Voice* v1;
        ok = ok && (p0 != NULL && p1 != NULL);
        if (p0 != NULL && p1 != NULL) {
            pl_voice_pool_prepare(p0, FT_SR, 1);
            pl_voice_pool_prepare(p1, FT_SR, 1);
            pl_voice_pool_set_harmony_env_enabled(p0, 0);
            pl_voice_pool_set_harmony_env_enabled(p1, 1);
            (void)pl_voice_pool_activate_slot(p0, 0, 60, 127, 1.0f);
            (void)pl_voice_pool_activate_slot(p1, 0, 60, 127, 1.0f);
            tick_pool(p0, (int)(0.100 * FT_SR));
            tick_pool(p1, (int)(0.100 * FT_SR));
            pl_voice_pool_retrigger_harmony_slots(p0, 1u);
            pl_voice_pool_retrigger_harmony_slots(p1, 1u);
            tick_pool(p0, (int)(0.050 * FT_SR));
            tick_pool(p1, (int)(0.050 * FT_SR));
            v0 = pl_voice_pool_get_voice(p0, 0);
            v1 = pl_voice_pool_get_voice(p1, 0);
            ok = ok && (v0 != NULL && v1 != NULL);
            if (v0 != NULL && v1 != NULL) {
                ok = ok && (v0->envStage == v1->envStage);
                ok = ok && (v0->gain == v1->gain);
            }
        }
        if (p0 != NULL) pl_voice_pool_destroy(&p0);
        if (p1 != NULL) pl_voice_pool_destroy(&p1);
    }

    /* Instance wiring: Scale + Freeze Live In, live pitch steps 220 -> 330 Hz
     * at Attack = 300 ms / Sustain = 100 %. The changed slot must dip and
     * swell back up. */
    {
        PL_ParamBlock b;
        PL_Instance* s;
        PL_UiState ui;
        double phase = 0.0;
        float inbuf[256], outbuf[256];
        int bi, k;
        int noteBefore = -1, noteAfter = -1;
        double baselineRms = 0.0, minRms = 1.0e9, tailRms = 0.0;

        block_defaults(&b);
        b.value[PL_PARAM_ENGINE_MOTOR] = 0.0f;
        b.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        b.value[PL_PARAM_VOICE_MIX] = 0.0f;
        b.value[PL_PARAM_PITCH_DETECTOR] = 0.0f;
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        b.value[PL_PARAM_HARMONY_KEY] = 0.0f;
        b.value[PL_PARAM_HARMONY_SCALE] = 0.0f;
        b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_THIRD_ABOVE;
        b.value[PL_PARAM_MAX_VOICES] = 4.0f;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        b.value[PL_PARAM_ENV_ATTACK_MS] = 300.0f;
        b.value[PL_PARAM_ENV_DECAY_MS] = 0.0f;
        b.value[PL_PARAM_ENV_SUSTAIN_PCT] = 100.0f;
        b.value[PL_PARAM_ENV_RELEASE_MS] = 20.0f;
        b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
        b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 0.0f;
        b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 1.0f;
        b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;

        s = pl_instance_create();
        ok = ok && (s != NULL);
        if (s != NULL) {
            ok = ok && (pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) == 0);

            b.value[PL_PARAM_FREEZE_ACTIVE] = 1.0f;
            for (bi = 0; bi < 60; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            }
            b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;
            for (bi = 0; bi < 6; ++bi) {
                gen_sine(inbuf, 256, FT_SR, 220.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
            }

            /* Silent live mic: frozen loop holds 220 Hz, voices swell to 1.0. */
            for (bi = 0; bi < 90; ++bi) {
                memset(inbuf, 0, sizeof(inbuf));
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
                if (bi >= 80)
                    baselineRms += rms_of(outbuf, 256) / 10.0;
            }
            get_ui_state(s, &ui);
            for (k = 0; k < PL_MAX_VOICES; ++k) {
                if (ui.voiceState[k] != PL_VOICE_IDLE
                    && ui.voiceNote[k] >= 0) {
                    noteBefore = ui.voiceNote[k];
                    break;
                }
            }
            ok = ok && (baselineRms > 0.01);

            /* Live pitch steps 220 -> 330 Hz: changed slot re-attacks. */
            for (bi = 0; bi < 160; ++bi) {
                double br;
                gen_sine(inbuf, 256, FT_SR, 330.0, 0.4f, &phase);
                inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
                br = rms_of(outbuf, 256);
                if (bi < 110 && br < minRms)
                    minRms = br;
                if (bi >= 140)
                    tailRms += br / 20.0;
            }
            get_ui_state(s, &ui);
            for (k = 0; k < PL_MAX_VOICES; ++k) {
                if (ui.voiceState[k] != PL_VOICE_IDLE
                    && ui.voiceNote[k] >= 0) {
                    noteAfter = ui.voiceNote[k];
                    break;
                }
            }
            ok = ok && (noteAfter >= 0 && noteAfter != noteBefore);
            ok = ok && (minRms < 0.35 * baselineRms);
            ok = ok && (tailRms > 0.60 * baselineRms);

            {
                char detail[220];
                snprintf(detail, sizeof(detail),
                         "Scale Live-In note %d->%d: base=%.4f dip=%.4f "
                         "tail=%.4f",
                         noteBefore, noteAfter, baselineRms, minRms, tailRms);
                check(ok, "F15", detail);
            }
            pl_instance_destroy(&s);
            return;
        }
    }

    check(ok, "F15",
          "Live-In note-change retrigger 15ms dip + 300ms attack, "
          "skip-dip, default ADSR bit-identical");
}

/* ------------------------------------------------------------------ */
/* F16: Audio Freeze + Auto AGC isolation (WP-116 Q1)                  */
/*      Live-input drop must not pull the frozen Wet level down.       */
/* ------------------------------------------------------------------ */
static void test_f16_freeze_auto_agc_isolation(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    double phase = 0.0;
    float inbuf[256], outbuf[256], tmp[256];
    int ok = 1;
    int bi, p, i;
    int finiteOk = 1;
    int rtViol = 0;
    uint32_t rng = 0x12345678u;
    double refSq = 0.0, refN = 0.0, refRms;
    float refGain = 1.0f;
    double phaseRms[3] = { 0.0, 0.0, 0.0 };
    float phaseGainMin[3] = { 9.0f, 9.0f, 9.0f };
    float phaseGainMax[3] = { 0.0f, 0.0f, 0.0f };
    double silentRms = 0.0, loudRms = 0.0, dbDelta[3];
    float silentGain = 1.0f, loudGain = 1.0f;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_HARMONY_VOICING] = (float)PL_HVOICE_SATB_CHOIR;
    b.value[PL_PARAM_MAX_VOICES] = 4.0f;
    b.value[PL_PARAM_ENGINE_MOTOR] = 3.0f; /* WSOLA */
    b.value[PL_PARAM_VOICE_MIX] = 2.0f;    /* Auto AGC */
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
    b.value[PL_PARAM_FREEZE_MODE] = (float)PL_FREEZE_MODE_SMOOTH_PAD;
    b.value[PL_PARAM_FREEZE_AUTO_LEVEL] = 1.0f;
    b.value[PL_PARAM_FREEZE_PITCH_FOLLOW] = 0.0f;
    b.value[PL_PARAM_FREEZE_ACTIVE] = 0.0f;

    s = pl_instance_create();
    if (s == NULL || pl_instance_prepare(s, FT_SR, 256, 2, 2, &b) != 0) {
        if (s != NULL)
            pl_instance_destroy(&s);
        check(0, "F16", "instance create failed");
        return;
    }

    /* 1. Warmup 0.5 s live vowel, hold Freeze 0.6 s, release -> FROZEN. */
    pl_instance_freeze_ui_hold(s, 0);
    for (bi = 0; bi < 94; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.55f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    pl_instance_freeze_ui_hold(s, 1);
    for (bi = 0; bi < 113; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.55f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    pl_instance_freeze_ui_hold(s, 0);
    for (bi = 0; bi < 4; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.55f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
    }
    get_ui_state(s, &ui);
    ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);

    /* 2. Reference: 1.0 s frozen with live vocal; measure 0.5..1.0 s. */
    pl_rt_guard_reset();
    pl_rt_guard_enter("freeze F16 ref");
    for (bi = 0; bi < 188; ++bi) {
        gen_vowel(inbuf, 256, FT_SR, 220.0, 0.55f, &phase);
        inst_block(s, &b, inbuf, outbuf, 256, NULL, 0);
        if (!all_finite(outbuf, 256))
            finiteOk = 0;
        for (i = 0; i < 256; ++i) {
            if (bi * 256 + i >= (int)(0.5 * FT_SR)) {
                refSq += (double)outbuf[i] * (double)outbuf[i];
                refN += 1.0;
            }
        }
    }
    pl_rt_guard_exit();
    rtViol += (int)pl_rt_guard_violation_count();
    get_ui_state(s, &ui);
    refGain = ui.agcGain;
    refRms = sqrt(refSq / ((refN > 0.0) ? refN : 1.0) + 1.0e-12);
    ok = ok && (refRms > 1.0e-3);
    ok = ok && (refGain >= 0.70f && refGain <= 1.65f);

    /* 3. Three 1.5 s live-input disturbance phases while frozen:
     *    A: -42 dBFS deterministic room noise
     *    B: -20 dB quiet vocal (amp 0.055)
     *    C: 0.4 s linear fade to 0 followed by silence */
    for (p = 0; p < 3; ++p) {
        const int total = (int)(1.5 * FT_SR);
        int pos = 0;
        double sq = 0.0, n = 0.0;
        float gmin = 9.0f, gmax = 0.0f;

        pl_rt_guard_reset();
        pl_rt_guard_enter("freeze F16 phase");
        while (pos < total) {
            int nblk = total - pos;
            double tBlock;
            if (nblk > 256)
                nblk = 256;
            tBlock = (double)pos / FT_SR;
            if (p == 1) {
                gen_vowel(tmp, nblk, FT_SR, 220.0, 0.055f, &phase);
            } else if (p == 2) {
                gen_vowel(tmp, nblk, FT_SR, 220.0, 0.55f, &phase);
            }
            for (i = 0; i < nblk; ++i) {
                const double t = tBlock + (double)i / FT_SR;
                float v = 0.0f;
                if (p == 0) {
                    rng = rng * 1664525u + 1013904223u;
                    v = ((float)((int32_t)rng) / 2147483648.0f) * 0.0138f;
                } else if (p == 1) {
                    v = tmp[i];
                } else {
                    if (t < 0.4)
                        v = tmp[i] * (float)(1.0 - t / 0.4);
                    else
                        v = 0.0f;
                }
                inbuf[i] = v;
            }
            inst_block(s, &b, inbuf, outbuf, nblk, NULL, 0);
            if (!all_finite(outbuf, nblk))
                finiteOk = 0;
            for (i = 0; i < nblk; ++i) {
                const double t = tBlock + (double)i / FT_SR;
                if (t >= 0.5) {
                    sq += (double)outbuf[i] * (double)outbuf[i];
                    n += 1.0;
                }
            }
            pos += nblk;
            if (pos >= (int)(0.5 * FT_SR)) {
                get_ui_state(s, &ui);
                if (ui.agcGain < gmin)
                    gmin = ui.agcGain;
                if (ui.agcGain > gmax)
                    gmax = ui.agcGain;
                if (ui.freezeState != PL_FREEZE_STATE_FROZEN)
                    ok = 0;
            }
        }
        pl_rt_guard_exit();
        rtViol += (int)pl_rt_guard_violation_count();

        phaseRms[p] = sqrt(sq / ((n > 0.0) ? n : 1.0) + 1.0e-12);
        phaseGainMin[p] = gmin;
        phaseGainMax[p] = gmax;
        dbDelta[p] = 20.0 * log10(phaseRms[p] / refRms);
        ok = ok && (gmin >= 0.70f && gmax <= 1.65f);
        ok = ok && (fabs(dbDelta[p]) <= 1.5);
    }

    /* 4. Dry/Wet = 50 %: Dry tracks live input (silent -> drops), while
     *    the Wet component stays healthy and does not collapse. */
    b.value[PL_PARAM_DRY_WET] = 50.0f;
    {
        const int total = (int)(1.0 * FT_SR);
        int pos, phaseIdx;
        for (phaseIdx = 0; phaseIdx < 2; ++phaseIdx) {
            double sq = 0.0, n = 0.0, rms;
            pos = 0;
            pl_rt_guard_reset();
            pl_rt_guard_enter("freeze F16 drywet");
            while (pos < total) {
                int nblk = total - pos;
                if (nblk > 256)
                    nblk = 256;
                if (phaseIdx == 0)
                    memset(inbuf, 0, (size_t)nblk * sizeof(float));
                else
                    gen_vowel(inbuf, nblk, FT_SR, 220.0, 0.55f, &phase);
                inst_block(s, &b, inbuf, outbuf, nblk, NULL, 0);
                if (!all_finite(outbuf, nblk))
                    finiteOk = 0;
                for (i = 0; i < nblk; ++i) {
                    if (pos + i >= (int)(0.5 * FT_SR)) {
                        sq += (double)outbuf[i] * (double)outbuf[i];
                        n += 1.0;
                    }
                }
                pos += nblk;
            }
            pl_rt_guard_exit();
            rtViol += (int)pl_rt_guard_violation_count();
            rms = sqrt(sq / ((n > 0.0) ? n : 1.0) + 1.0e-12);
            get_ui_state(s, &ui);
            if (phaseIdx == 0) {
                silentRms = rms;
                silentGain = ui.agcGain;
            } else {
                loudRms = rms;
                loudGain = ui.agcGain;
            }
            ok = ok && (ui.agcGain >= 0.70f && ui.agcGain <= 1.65f);
            ok = ok && (ui.freezeState == PL_FREEZE_STATE_FROZEN);
        }
        ok = ok && (silentRms > 0.20 * refRms);
        ok = ok && (loudRms > silentRms * 1.10);
    }

    ok = ok && finiteOk;
    ok = ok && (rtViol == 0);

    {
        char detail[420];
        snprintf(detail, sizeof(detail),
                 "ref=%.4f(g=%.2f) A=%.2fdB[%.2f..%.2f] "
                 "B=%.2fdB[%.2f..%.2f] C=%.2fdB[%.2f..%.2f] "
                 "dw50 silent=%.4f(g=%.2f) loud=%.4f(g=%.2f) "
                 "rt=%d finite=%d",
                 refRms, refGain,
                 dbDelta[0], phaseGainMin[0], phaseGainMax[0],
                 dbDelta[1], phaseGainMin[1], phaseGainMax[1],
                 dbDelta[2], phaseGainMin[2], phaseGainMax[2],
                 silentRms, silentGain, loudRms, loudGain,
                 rtViol, finiteOk);
        check(ok, "F16", detail);
    }
    pl_instance_destroy(&s);
}

/* ------------------------------------------------------------------ */
int main(void)
{
    printf("freeze_test: Start (WP-114c)\n");
    test_f1_bypass();
    test_f2_smooth_pad();
    test_f3_phase_loop();
    test_f4_pingpong();
    test_f5_hold_sources();
    test_f6_auto_level_and_xfade();
    test_f7_instance();
    test_f8_pitch_follow();
    test_f9_adsr();
    test_f10_waveform_and_stress();
    test_f11_live_in_silence_fallback();
    test_f12_click_free_reconfig();
    test_f13_chord_adsr();
    test_f14_chord_legato_retrigger();
    test_f15_live_note_retrigger();
    test_f16_freeze_auto_agc_isolation();

    if (g_failures == 0) {
        printf("freeze_test: PASS\n");
        return 0;
    }
    printf("freeze_test: FAIL (%d)\n", g_failures);
    return 1;
}
