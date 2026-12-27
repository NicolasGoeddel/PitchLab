/*
 * PitchLab - Carbon Audit Package 2: Mix Coherence, Sidechain Tracking &
 * Stereo Peak Limiter Tests (P1..P3)
 *
 * Pure C11, deterministic, synthetic, RT-Guard verified at 128 and 256 host
 * block sizes (48 kHz):
 *
 *   P1 (T2-2) Voice-0 decorrelation allpass bypass in mono modes
 *             (voiceCeiling == 1): 50% Dry/Wet coherence across Vocoder,
 *             PSOLA, WSOLA at 8/12/16/20 kHz; click-free MIDI Mono live
 *             Voice Unison OFF -> 2x -> OFF toggle; polyphonic MIDI Poly
 *             keeps the legacy a = 0.22 allpass active.
 *   P2 (T2-4) Sidechain (PL_SRC_REFERENCE) decoupled Glide + 4000 Hz ceiling:
 *             5.5 Hz +-50 ct singer vibrato against steady 330 Hz guide is
 *             suppressed (not amplified); +5 st singer step settles within
 *             100 ms (was 320 ms); guide step glides at 80 ms and snaps at
 *             0 ms; 2000 Hz guide tracks accurately; leaving Sidechain -> Free
 *             restores PL_PARAM_GLIDE_MS.
 *   P3 (T3-1) Stereo-linked peak limiter with 5 ms peak-hold: asymmetric
 *             stereo preserves L/R balance in both pl_mix_process_block() and
 *             live PL_PolyEngine stereo path; hot 100 Hz sine THD(H3+H5)
 *             stays < 0.05%; post-spike recovery returns smoothly within
 *             250 ms.
 */

#include "pl_instance.h"
#include "pl_mix.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_reference_track.h"
#include "pl_rt_guard.h"
#include "pl_voice_pool.h"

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
    printf("  [%s] %-16s %s\n", cond ? "PASS" : "FAIL", id, msg ? msg : "");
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

static double peak_range(const float* x, int a, int b)
{
    double p = 0.0;
    int i;
    for (i = a; i < b; ++i) {
        const double v = fabs((double)x[i]);
        if (v > p) p = v;
    }
    return p;
}

static double goertzel_hann(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * PI * hz / (double)SR;
    const double coeff = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, wsum = 0.0;
    int i;
    if (len <= 1) return 0.0;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PI * (double)i / (double)(len - 1));
        wsum += win;
        s0 = (double)x[from + i] * win + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    {
        const double mag2 = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        return (mag2 > 0.0 && wsum > 0.0) ? (2.0 * sqrt(mag2) / wsum) : 0.0;
    }
}

static double cents_between(double a, double b)
{
    if (a <= 0.0 || b <= 0.0) return 9999.0;
    return 1200.0 * log(a / b) / log(2.0);
}

static void init_default_params(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static void apply_params_to_instance(PL_Instance* inst, const PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i)
        pl_instance_set_param(inst, (PL_ParamId)i, (double)b->value[i]);
}

/* Measure 50% Dry/Wet magnitude at frequency hz with wet gain `wetGain`
 * against the analytic 1st-order allpass H(z) = (a + z^-1) / (1 + a z^-1). */
static double allpass_50pct_comb_db(double hz, double a, double wetGain)
{
    const double w = 2.0 * PI * hz / (double)SR;
    const double cw = cos(w), sw = sin(w);
    const double nr = a + cw, ni = -sw;
    const double dr = 1.0 + a * cw, di = -a * sw;
    const double den = dr * dr + di * di;
    const double hr = (nr * dr + ni * di) / den;
    const double hi = (ni * dr - nr * di) / den;
    const double mr = 0.5 * (1.0 + wetGain * hr);
    const double mi = 0.5 * (wetGain * hi);
    const double mag = sqrt(mr * mr + mi * mi);
    return 20.0 * log10(mag > 1.0e-12 ? mag : 1.0e-12);
}

static void run_instance_mono(PL_Instance* inst, PL_ParamBlock* pb, const float* in0,
                              const float* in1, float* out0, float* out1, int n, int blk,
                              const PL_MidiInEvent* evs, int nEvs, float* factorTrace,
                              PL_UiState* lastUi, int* rtViolOut)
{
    int pos = 0;
    int viol = 0;
    while (pos < n) {
        const int len = (n - pos < blk) ? (n - pos) : blk;
        const float* in[2] = {in0 + pos, in1 ? (in1 + pos) : NULL};
        float* out[2] = {out0 + pos, out1 ? (out1 + pos) : NULL};
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOev = 0;
        PL_MidiInEvent bev[16] = {0};

        int nBev = 0;
        int e;
        PL_UiState ui;

        for (e = 0; e < nEvs && nBev < 16; ++e) {
            if (evs[e].sampleOffset >= pos && evs[e].sampleOffset < pos + len) {
                bev[nBev] = evs[e];
                bev[nBev].sampleOffset -= pos;
                ++nBev;
            }
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("carbon2_instance");
        pl_instance_begin_block(inst, pb);
        pl_instance_process(inst, in, out, 2, 2, len, bev, nBev, oev, PL_INSTANCE_MAX_OUT_EVENTS,
                            &nOev);
        pl_rt_guard_exit();
        viol += pl_rt_guard_violation_count();

        pl_instance_get_ui(inst, &ui);
        if (factorTrace != NULL) {
            int k;
            for (k = 0; k < len; ++k)
                factorTrace[pos + k] = ui.effectiveFactor;
        }
        if (lastUi != NULL) *lastUi = ui;
        pos += len;
    }
    if (rtViolOut != NULL) *rtViolOut += viol;
}

/* ========================================================================= */
/*                 P1 (T2-2): Voice-0 Allpass Bypass (Mono)                  */
/* ========================================================================= */

static void test_p1_free_hf_coherence(void)
{
    static const int kMotors[3] = {PL_VOICE_MOTOR_VOCODER, PL_VOICE_MOTOR_PSOLA,
                                   PL_VOICE_MOTOR_WSOLA};
    static const char* kMotorNames[3] = {"Vocoder", "PSOLA", "WSOLA"};
    static const double kProbes[4] = {8000.0, 12000.0, 16000.0, 20000.0};
    const int n = SR; /* 1.0 s */
    float* in0 = (float*)calloc((size_t)n, sizeof(float));
    float* out0 = (float*)calloc((size_t)n, sizeof(float));
    float* out1 = (float*)calloc((size_t)n, sizeof(float));
    int i, bi, mi, pi;

    /* Voiced 220 Hz carrier + 4 low-level HF probes (avoiding limiter). */
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)SR;
        double s = 0.25 * sin(2.0 * PI * 220.0 * t);
        for (pi = 0; pi < 4; ++pi)
            s += 0.04 * sin(2.0 * PI * kProbes[pi] * t);
        in0[i] = (float)s;
    }

    for (bi = 0; bi < 2; ++bi) {
        const int blk = kBlk[bi];
        for (mi = 0; mi < 3; ++mi) {
            PL_ParamBlock pb;
            PL_Instance* inst = pl_instance_create();
            double maxErr = 0.0;
            int viol = 0;
            char msg[220];

            init_default_params(&pb);
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
            pb.value[PL_PARAM_ENGINE_MOTOR] = (float)kMotors[mi];
            pb.value[PL_PARAM_DRY_WET] = 50.0f;
            pb.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
            pb.value[PL_PARAM_FORMANT_MODE] = 0.0f; /* Ignore */
            pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
            pb.generation = 1;

            pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
            apply_params_to_instance(inst, &pb);
            pl_instance_service(inst);

            /* Render once for dry reference at 0% wet, once at 50% wet. */
            pb.value[PL_PARAM_DRY_WET] = 0.0f;
            pb.generation = 2;
            run_instance_mono(inst, &pb, in0, NULL, out0, out1, n, blk, NULL, 0, NULL, NULL, &viol);
            {
                double refMag[4];
                const int from = SR / 2;
                const int len = 16384;
                for (pi = 0; pi < 4; ++pi)
                    refMag[pi] = goertzel_hann(out0, from, len, kProbes[pi]);

                pb.value[PL_PARAM_DRY_WET] = 50.0f;
                pb.generation = 3;
                run_instance_mono(inst, &pb, in0, NULL, out0, out1, n, blk, NULL, 0, NULL, NULL,
                                  &viol);

                for (pi = 0; pi < 4; ++pi) {
                    const double m = goertzel_hann(out0, from, len, kProbes[pi]);
                    const double db = 20.0 * log10((m + 1.0e-12) / (refMag[pi] + 1.0e-12));
                    if (fabs(db) > maxErr) maxErr = fabs(db);
                }

                snprintf(msg, sizeof(msg), "%s blk=%d max|comb|=%.3f dB (target <= 0.25) rt=%d",
                         kMotorNames[mi], blk, maxErr, viol);
                check(maxErr <= 0.25 && viol == 0 && all_finite(out0, n), "P1-FreeComb", msg);
            }
            pl_instance_destroy(&inst);
        }
    }

    free(in0);
    free(out0);
    free(out1);
}

static void test_p1_midi_mono_unison_toggle(void)
{
    const int n = (SR * 3) / 2; /* 1.5 s */
    const int blk = 128;
    float* in0 = (float*)calloc((size_t)n, sizeof(float));
    float* out0 = (float*)calloc((size_t)n, sizeof(float));
    float* out1 = (float*)calloc((size_t)n, sizeof(float));
    PL_ParamBlock pb;
    PL_Instance* inst = pl_instance_create();
    int i, pos = 0, viol = 0;
    double maxDelta = 0.0;
    double rms = 0.0;
    char msg[220];

    for (i = 0; i < n; ++i)
        in0[i] = 0.3f * (float)sin(2.0 * PI * 220.0 * (double)i / (double)SR);

    init_default_params(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_MONO;
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_WSOLA;
    pb.value[PL_PARAM_DRY_WET] = 50.0f;
    pb.value[PL_PARAM_VOICE_UNISON] = (float)PL_UNISON_OFF;
    pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
    pb.generation = 1;

    pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
    apply_params_to_instance(inst, &pb);
    pl_instance_service(inst);

    while (pos < n) {
        const int len = (n - pos < blk) ? (n - pos) : blk;
        const float* in[2] = {in0 + pos, NULL};
        float* out[2] = {out0 + pos, out1 + pos};
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOev = 0;
        PL_MidiInEvent ev = {0};

        int nEv = 0;

        memset(&ev, 0, sizeof(ev));
        if (pos == 0) {
            ev.type = PL_MIDIIN_NOTE_ON;
            ev.channel = 1;
            ev.note = 57; /* A3 = 220 Hz */
            ev.velocity = 110;
            ev.sampleOffset = 0;
            nEv = 1;
        }
        /* Live toggle OFF -> 2x at 0.5 s, 2x -> OFF at 1.0 s. */
        if (pos >= SR / 2 && pos < SR) {
            if (pb.value[PL_PARAM_VOICE_UNISON] != (float)PL_UNISON_2X) {
                pb.value[PL_PARAM_VOICE_UNISON] = (float)PL_UNISON_2X;
                pb.generation++;
                pl_instance_set_param(inst, PL_PARAM_VOICE_UNISON, (double)PL_UNISON_2X);
            }
        } else if (pos >= SR) {
            if (pb.value[PL_PARAM_VOICE_UNISON] != (float)PL_UNISON_OFF) {
                pb.value[PL_PARAM_VOICE_UNISON] = (float)PL_UNISON_OFF;
                pb.generation++;
                pl_instance_set_param(inst, PL_PARAM_VOICE_UNISON, (double)PL_UNISON_OFF);
            }
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("carbon2_unison");
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, in, out, 2, 2, len, &ev, nEv, oev, PL_INSTANCE_MAX_OUT_EVENTS,
                            &nOev);
        pl_rt_guard_exit();
        viol += pl_rt_guard_violation_count();
        pos += len;
    }

    /* Inspect windows around both toggles (0.45..1.25 s). */
    {
        const int a = (int)(0.45 * SR);
        const int b = (int)(1.25 * SR);
        rms = rms_range(out0, a, b);
        for (i = a + 1; i < b; ++i) {
            const double d = fabs((double)out0[i] - (double)out0[i - 1]);
            if (d > maxDelta) maxDelta = d;
        }
    }
    snprintf(msg, sizeof(msg), "maxDelta/rms=%.4f (target < 0.25) rms=%.4f rt=%d",
             (rms > 0.0) ? (maxDelta / rms) : 99.0, rms, viol);
    check(all_finite(out0, n) && all_finite(out1, n) && rms > 0.05 && (maxDelta / rms) < 0.25 &&
              viol == 0,
          "P1-UnisonTgl", msg);

    pl_instance_destroy(&inst);
    free(in0);
    free(out0);
    free(out1);
}

static void test_p1_poly_preserves_allpass(void)
{
    const int n = SR;
    const int blk = 128;
    float* in0 = (float*)calloc((size_t)n, sizeof(float));
    float* out0 = (float*)calloc((size_t)n, sizeof(float));
    int i, pi, viol = 0;
    double mags[3] = {0.0, 0.0, 0.0}; /* 0%, 100%, 50% */
    const float dw[3] = {0.0f, 100.0f, 50.0f};
    double gotDb, expectDb;
    char msg[220];

    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)SR;
        in0[i] = (float)(0.25 * sin(2.0 * PI * 220.0 * t) + 0.05 * sin(2.0 * PI * 16000.0 * t));
    }

    for (pi = 0; pi < 3; ++pi) {
        PL_ParamBlock pb;
        PL_Instance* inst = pl_instance_create();
        PL_MidiInEvent ev = {0};

        int pos = 0;

        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
        pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_POLY_REF_FIXED_A4;
        pb.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 57.0f; /* A3 = 220 Hz */
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_VOCODER;
        pb.value[PL_PARAM_DRY_WET] = dw[pi];
        pb.value[PL_PARAM_SPREAD] = 0.0f;
        pb.value[PL_PARAM_VOICE_MIX] = 0.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
        pb.generation = 1;

        memset(&ev, 0, sizeof(ev));
        ev.type = PL_MIDIIN_NOTE_ON;
        ev.channel = 1;
        ev.note = 57;
        ev.velocity = 127;
        ev.sampleOffset = 0;

        pl_instance_prepare(inst, (double)SR, blk, 1, 1, &pb);
        apply_params_to_instance(inst, &pb);
        pl_instance_service(inst);

        while (pos < n) {
            const int len = (n - pos < blk) ? (n - pos) : blk;
            const float* in[1] = {in0 + pos};
            float* out[1] = {out0 + pos};
            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            int nOev = 0;
            pl_rt_guard_reset();
            pl_rt_guard_enter("carbon2_poly_ap");
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, in, out, 1, 1, len, (pos == 0) ? &ev : NULL,
                                (pos == 0) ? 1 : 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOev);
            pl_rt_guard_exit();
            viol += pl_rt_guard_violation_count();
            pos += len;
        }
        mags[pi] = goertzel_hann(out0, SR / 2, 16384, 16000.0);
        pl_instance_destroy(&inst);
    }

    expectDb = allpass_50pct_comb_db(16000.0, 0.22, (mags[0] > 0.0) ? (mags[1] / mags[0]) : 1.0);
    gotDb = 20.0 * log10((mags[2] + 1.0e-12) / (mags[0] + 1.0e-12));

    snprintf(msg, sizeof(msg),
             "16kHz comb=%.3f dB vs analytic a=0.22 (%.3f dB, wet/dry=%.3f) rt=%d", gotDb, expectDb,
             (mags[0] > 0.0) ? (mags[1] / mags[0]) : 0.0, viol);
    check(fabs(gotDb - expectDb) <= 0.30 && viol == 0, "P1-PolyAllpass", msg);

    free(in0);
    free(out0);
}

/* ========================================================================= */
/*          P2 (T2-4): Sidechain Decoupled Glide & 4000 Hz Range             */
/* ========================================================================= */

static double estimate_zero_cross_hz(const float* x, int a, int b)
{
    int i, crossings = 0, first = -1, last = -1;
    for (i = a + 1; i < b; ++i) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f) {
            if (first < 0) first = i;
            last = i;
            ++crossings;
        }
    }
    if (crossings < 3 || last <= first) return 0.0;
    return (double)(crossings - 1) * (double)SR / (double)(last - first);
}

static void test_p2_sidechain_vibrato_and_step(void)
{
    int bi;
    for (bi = 0; bi < 2; ++bi) {
        const int blk = kBlk[bi];
        const int n = (SR * 3) / 2; /* 1.5 s */
        float* in0 = (float*)calloc((size_t)n, sizeof(float));
        float* in1 = (float*)calloc((size_t)n, sizeof(float));
        float* out0 = (float*)calloc((size_t)n, sizeof(float));
        float* out1 = (float*)calloc((size_t)n, sizeof(float));
        float* ftrace = (float*)calloc((size_t)n, sizeof(float));
        int i, viol = 0;
        double ph0 = 0.0, ph1 = 0.0;
        char msg[220];

        /* 1) Vibrato suppression: 220 Hz +-50 ct @ 5.5 Hz vs steady 330 Hz guide. */
        for (i = 0; i < n; ++i) {
            const double t = (double)i / (double)SR;
            const double f0 = 220.0 * pow(2.0, (50.0 / 1200.0) * sin(2.0 * PI * 5.5 * t));
            ph0 += 2.0 * PI * f0 / (double)SR;
            ph1 += 2.0 * PI * 330.0 / (double)SR;
            in0[i] = 0.35f * (float)sin(ph0);
            in1[i] = 0.35f * (float)sin(ph1);
        }
        {
            PL_ParamBlock pb;
            PL_Instance* inst = pl_instance_create();
            double sumC2 = 0.0;
            int cnt = 0;
            const int winLen = SR / 20; /* 50 ms windows -> instant f0 */
            const int step = SR / 100; /* 10 ms hop */
            const int start = (int)(0.5 * SR);
            const int end = n - winLen;
            double rmsCt;

            init_default_params(&pb);
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
            pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_WSOLA;
            pb.value[PL_PARAM_DRY_WET] = 100.0f;
            pb.value[PL_PARAM_GLIDE_MS] = 80.0f;
            pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
            pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
            pb.generation = 1;

            pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
            apply_params_to_instance(inst, &pb);
            pl_instance_service(inst);

            run_instance_mono(inst, &pb, in0, in1, out0, out1, n, blk, NULL, 0, ftrace, NULL,
                              &viol);

            for (i = start; i < end; i += step) {
                const double f = estimate_zero_cross_hz(out0, i, i + winLen);
                if (f > 100.0) {
                    const double ct = cents_between(f, 330.0);
                    sumC2 += ct * ct;
                    ++cnt;
                }
            }
            rmsCt = (cnt > 0) ? sqrt(sumC2 / (double)cnt) : 999.0;
            snprintf(msg, sizeof(msg),
                     "WSOLA blk=%d vibrato out_rms=%.2f ct (in=35.4, target < 28.0) rt=%d", blk,
                     rmsCt, viol);
            check(rmsCt < 28.0 && viol == 0 && all_finite(out0, n), "P2-Vibrato", msg);
            pl_instance_destroy(&inst);
        }

        /* 2) Singer +5 st step (220 -> 293.66 Hz) vs steady 330 Hz guide. */
        ph0 = 0.0;
        ph1 = 0.0;
        for (i = 0; i < n; ++i) {
            const double f0 = (i < SR / 2) ? 220.0 : 293.664768;
            ph0 += 2.0 * PI * f0 / (double)SR;
            ph1 += 2.0 * PI * 330.0 / (double)SR;
            in0[i] = 0.35f * (float)sin(ph0);
            in1[i] = 0.35f * (float)sin(ph1);
        }
        {
            PL_ParamBlock pb;
            PL_Instance* inst = pl_instance_create();
            const double wantEnd = 330.0 / 293.664768;
            const int stepAt = SR / 2;
            int settleSample = -1;
            double settleMs;

            init_default_params(&pb);
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
            pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_PSOLA;
            pb.value[PL_PARAM_DRY_WET] = 100.0f;
            pb.value[PL_PARAM_GLIDE_MS] = 80.0f;
            pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
            pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
            pb.generation = 1;

            pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
            apply_params_to_instance(inst, &pb);
            pl_instance_service(inst);

            run_instance_mono(inst, &pb, in0, in1, out0, out1, n, blk, NULL, 0, ftrace, NULL,
                              &viol);

            /* Find last sample > 15 ct away from wantEnd after stepAt. */
            {
                int lastBad = stepAt;
                for (i = stepAt; i < n; ++i) {
                    if (fabs(cents_between((double)ftrace[i], wantEnd)) > 15.0) lastBad = i;
                }
                settleSample = lastBad - stepAt;
            }
            settleMs = 1000.0 * (double)settleSample / (double)SR;
            snprintf(msg, sizeof(msg),
                     "PSOLA blk=%d +5st singer settle=%.1f ms (target <= 100.0) rt=%d", blk,
                     settleMs, viol);
            check(settleMs <= 100.0 && viol == 0, "P2-SingerStep", msg);
            pl_instance_destroy(&inst);
        }

        free(in0);
        free(in1);
        free(out0);
        free(out1);
        free(ftrace);
    }
}

static void test_p2_guide_glide_and_4khz_and_exit(void)
{
    const int n = (SR * 3) / 2;
    const int blk = 128;
    float* in0 = (float*)calloc((size_t)n, sizeof(float));
    float* in1 = (float*)calloc((size_t)n, sizeof(float));
    float* out0 = (float*)calloc((size_t)n, sizeof(float));
    float* out1 = (float*)calloc((size_t)n, sizeof(float));
    float* f80 = (float*)calloc((size_t)n, sizeof(float));
    float* f0 = (float*)calloc((size_t)n, sizeof(float));
    double ph0 = 0.0, ph1 = 0.0;
    int i, viol = 0;
    char msg[220];

    /* 1) Guide step 220 -> 440 Hz with steady 220 Hz singer: 80 ms vs 0 ms. */
    for (i = 0; i < n; ++i) {
        const double fRef = (i < SR / 2) ? 220.0 : 440.0;
        ph0 += 2.0 * PI * 220.0 / (double)SR;
        ph1 += 2.0 * PI * fRef / (double)SR;
        in0[i] = 0.35f * (float)sin(ph0);
        in1[i] = 0.35f * (float)sin(ph1);
    }
    {
        PL_ParamBlock pb;
        PL_Instance* inst = pl_instance_create();
        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_PSOLA;
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_GLIDE_MS] = 80.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
        pb.generation = 1;
        pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
        apply_params_to_instance(inst, &pb);
        pl_instance_service(inst);
        run_instance_mono(inst, &pb, in0, in1, out0, out1, n, blk, NULL, 0, f80, NULL, &viol);
        pl_instance_destroy(&inst);
    }
    {
        PL_ParamBlock pb;
        PL_Instance* inst = pl_instance_create();
        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_PSOLA;
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
        pb.generation = 1;
        pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
        apply_params_to_instance(inst, &pb);
        pl_instance_service(inst);
        run_instance_mono(inst, &pb, in0, in1, out0, out1, n, blk, NULL, 0, f0, NULL, &viol);
        pl_instance_destroy(&inst);
    }
    {
        /* Measure 40 ms after the glide=0 trace detects the step (> 1.05) so
         * the assertion tests glide behavior independent of detector latency. */
        int onset = -1;
        int probe;
        double v80, v0;
        for (i = SR / 2; i < n; ++i) {
            if (f0[i] > 1.05f) {
                onset = i;
                break;
            }
        }
        probe = (onset >= 0 && onset + (int)(0.040 * SR) < n) ? (onset + (int)(0.040 * SR))
                                                              : (SR / 2 + (int)(0.100 * SR));
        v80 = (double)f80[probe];
        v0 = (double)f0[probe];
        snprintf(msg, sizeof(msg),
                 "onset+%dms factor: glide80=%.3f (1.1..1.85), glide0=%.3f (> %.3f) rt=%d",
                 (onset >= 0) ? 40 : 100, v80, v0, v80 + 0.08, viol);
        check(onset >= 0 && v80 > 1.1 && v80 < 1.85 && v0 > v80 + 0.08 && viol == 0,
              "P2-GuideGlide", msg);
    }

    /* 2) High guide 2000 Hz (refPitchMaxHz = 4000 Hz, main = 220 Hz). */
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)SR;
        in0[i] = 0.35f * (float)sin(2.0 * PI * 220.0 * t);
        in1[i] = 0.35f * (float)sin(2.0 * PI * 2000.0 * t);
    }
    {
        PL_ParamBlock pb;
        PL_Instance* inst = pl_instance_create();
        PL_UiState ui;
        const double want = 2000.0 / 220.0;
        double errCt;

        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
        pb.value[PL_PARAM_REF_PITCH_MAX_HZ] = 4000.0f;
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_PSOLA;
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
        pb.generation = 1;
        pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
        apply_params_to_instance(inst, &pb);
        pl_instance_service(inst);
        run_instance_mono(inst, &pb, in0, in1, out0, out1, n, blk, NULL, 0, NULL, &ui, &viol);
        errCt = fabs(cents_between((double)ui.effectiveFactor, want));
        snprintf(msg, sizeof(msg), "refValid=%d refEver=%d eff=%.4f (want=%.4f err=%.2f ct) rt=%d",
                 ui.refValid, ui.refEver, ui.effectiveFactor, want, errCt, viol);
        check(ui.refValid == 1 && ui.refEver == 1 && errCt <= 15.0 && viol == 0, "P2-HighGuide4k",
              msg);
        pl_instance_destroy(&inst);
    }

    /* 3) Mode exit Sidechain -> Free restores PL_PARAM_GLIDE_MS (80 ms). */
    {
        PL_ParamBlock pb;
        PL_Instance* inst = pl_instance_create();
        const int half = SR / 2;

        for (i = 0; i < n; ++i) {
            const double t = (double)i / (double)SR;
            in0[i] = 0.35f * (float)sin(2.0 * PI * 220.0 * t);
            in1[i] = 0.35f * (float)sin(2.0 * PI * 330.0 * t);
        }
        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_REFERENCE;
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_PSOLA;
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_GLIDE_MS] = 80.0f;
        pb.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
        pb.value[PL_PARAM_HUMANIZE_AMOUNT] = 0.0f;
        pb.generation = 1;
        pl_instance_prepare(inst, (double)SR, blk, 2, 2, &pb);
        apply_params_to_instance(inst, &pb);
        pl_instance_service(inst);

        /* Visit Sidechain for 0.5 s. */
        run_instance_mono(inst, &pb, in0, in1, out0, out1, half, blk, NULL, 0, NULL, NULL, &viol);

        /* Switch to Free at 0 st, settle 0.2 s, then jump to +12 st. */
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        pb.generation = 2;
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_FREE);
        run_instance_mono(inst, &pb, in0, in1, out0, out1, SR / 5, blk, NULL, 0, NULL, NULL, &viol);

        pb.value[PL_PARAM_PITCH_SEMITONES] = 12.0f;
        pb.generation = 3;
        pl_instance_set_param(inst, PL_PARAM_PITCH_SEMITONES, 12.0f);
        run_instance_mono(inst, &pb, in0, in1, out0, out1, SR / 4, blk, NULL, 0, f80, NULL, &viol);

        {
            const int probe = (int)(0.040 * SR); /* +40 ms after +12 st step */
            const double fMid = (double)f80[probe];
            snprintf(msg, sizeof(msg),
                     "Free post-Sidechain +40ms factor=%.3f (target 1.15..1.90) rt=%d", fMid, viol);
            check(fMid > 1.15 && fMid < 1.90 && viol == 0, "P2-ExitRestore", msg);
        }
        pl_instance_destroy(&inst);
    }

    free(in0);
    free(in1);
    free(out0);
    free(out1);
    free(f80);
    free(f0);
}

/* ========================================================================= */
/*          P3 (T3-1): Stereo-Linked Peak Limiter & 5 ms Peak-Hold           */
/* ========================================================================= */

static void test_p3_mix_limiter(void)
{
    const double ceilLin = pow(10.0, (double)PL_MIX_LIMIT_DB / 20.0);
    int bi;
    for (bi = 0; bi < 2; ++bi) {
        const int blk = kBlk[bi];
        const int n = SR; /* 1.0 s */
        float* l = (float*)calloc((size_t)n, sizeof(float));
        float* r = (float*)calloc((size_t)n, sizeof(float));
        float* dry = (float*)calloc((size_t)n, sizeof(float));
        int i, pos, viol = 0;
        char msg[220];

        /* 1) Asymmetric stereo: L = 1.8 @ 120 Hz, R = 0.6 @ 440 Hz (+9.54 dB). */
        for (i = 0; i < n; ++i) {
            const double t = (double)i / (double)SR;
            l[i] = 1.8f * (float)sin(2.0 * PI * 120.0 * t);
            r[i] = 0.6f * (float)sin(2.0 * PI * 440.0 * t);
        }
        {
            PL_Mix* m = pl_mix_create();
            double inDb, outDb, rmsL, rmsR, pk;
            pl_mix_prepare(m, (double)SR, 2, blk, 0);
            pl_mix_set_dry_wet(m, 1.0f);
            pl_mix_reset(m);
            inDb = 20.0 * log10(rms_range(l, SR / 4, n) / rms_range(r, SR / 4, n));

            pl_rt_guard_reset();
            for (pos = 0; pos < n; pos += blk) {
                const int len = (n - pos < blk) ? (n - pos) : blk;
                float* io[2] = {l + pos, r + pos};
                pl_rt_guard_enter("carbon2_mix");
                pl_mix_process_block(m, dry + pos, io, 2, len, 1);
                pl_rt_guard_exit();
                viol += pl_rt_guard_violation_count();
            }
            rmsL = rms_range(l, SR / 4, n);
            rmsR = rms_range(r, SR / 4, n);
            pk = fmax(peak_range(l, 0, n), peak_range(r, 0, n));
            outDb = 20.0 * log10(rmsL / rmsR);
            snprintf(msg, sizeof(msg),
                     "PL_Mix blk=%d L/R=%.3f dB (in=%.3f diff=%.3f) pk=%.5f rt=%d", blk, outDb,
                     inDb, fabs(outDb - inDb), pk, viol);
            check(fabs(outDb - inDb) <= 0.05 && pk <= ceilLin + 1.0e-6 && viol == 0,
                  "P3-StereoLink", msg);
            pl_mix_destroy(&m);
        }

        /* 2) Hot 100 Hz sine THD(H3+H5) < 0.05% (H3 < -70 dB). */
        for (i = 0; i < n; ++i) {
            const double t = (double)i / (double)SR;
            l[i] = 1.8f * (float)sin(2.0 * PI * 100.0 * t);
            r[i] = l[i];
        }
        {
            PL_Mix* m = pl_mix_create();
            double h1, h3, h5, h3Db, thdPct, pk;
            pl_mix_prepare(m, (double)SR, 2, blk, 0);
            pl_mix_set_dry_wet(m, 1.0f);
            pl_mix_reset(m);
            for (pos = 0; pos < n; pos += blk) {
                const int len = (n - pos < blk) ? (n - pos) : blk;
                float* io[2] = {l + pos, r + pos};
                pl_mix_process_block(m, dry + pos, io, 2, len, 1);
            }
            h1 = goertzel_hann(l, SR / 2, 16384, 100.0);
            h3 = goertzel_hann(l, SR / 2, 16384, 300.0);
            h5 = goertzel_hann(l, SR / 2, 16384, 500.0);
            h3Db = 20.0 * log10((h3 + 1.0e-12) / (h1 + 1.0e-12));
            thdPct = 100.0 * sqrt(h3 * h3 + h5 * h5) / (h1 + 1.0e-12);
            pk = peak_range(l, 0, n);
            snprintf(msg, sizeof(msg), "100Hz blk=%d H3=%.1f dB THD(3+5)=%.4f%% pk=%.5f", blk, h3Db,
                     thdPct, pk);
            check(thdPct < 0.05 && h3Db < -70.0 && pk <= ceilLin + 1.0e-6, "P3-100HzTHD", msg);
            pl_mix_destroy(&m);
        }

        /* 3) Post-spike recovery: 10 ms amp=10.0 burst then amp=0.5 sine. */
        for (i = 0; i < n; ++i) {
            const double t = (double)i / (double)SR;
            const float a = (i < SR / 100) ? 10.0f : 0.5f;
            l[i] = a * (float)sin(2.0 * PI * 440.0 * t);
            r[i] = l[i];
        }
        {
            PL_Mix* m = pl_mix_create();
            const double wantRms = 0.5 / sqrt(2.0);
            double gotRms, errDb;
            pl_mix_prepare(m, (double)SR, 2, blk, 0);
            pl_mix_set_dry_wet(m, 1.0f);
            pl_mix_reset(m);
            for (pos = 0; pos < n; pos += blk) {
                const int len = (n - pos < blk) ? (n - pos) : blk;
                float* io[2] = {l + pos, r + pos};
                pl_mix_process_block(m, dry + pos, io, 2, len, 1);
            }
            /* Check 250..350 ms window (after 10 ms burst + 240 ms recovery). */
            gotRms = rms_range(l, (int)(0.26 * SR), (int)(0.36 * SR));
            errDb = 20.0 * log10((gotRms + 1.0e-12) / wantRms);
            snprintf(msg, sizeof(msg),
                     "Recovery blk=%d @260-360ms rms=%.4f (want=%.4f err=%.2f dB)", blk, gotRms,
                     wantRms, errDb);
            check(fabs(errDb) <= 0.5, "P3-Recovery", msg);
            pl_mix_destroy(&m);
        }

        free(l);
        free(r);
        free(dry);
    }
}

static void test_p3_poly_engine_live_stereo_link(void)
{
    const int n = SR;
    const int blk = 128;
    const double ceilLin = pow(10.0, (double)PL_MIX_LIMIT_DB / 20.0);
    float* in0 = (float*)calloc((size_t)n, sizeof(float));
    float* outL = (float*)calloc((size_t)n, sizeof(float));
    float* outR = (float*)calloc((size_t)n, sizeof(float));
    float* refL = (float*)calloc((size_t)n, sizeof(float));
    float* refR = (float*)calloc((size_t)n, sizeof(float));
    int i, pos, viol = 0;
    double refBalDb, hotBalDb, pk;
    char msg[220];

    /* Render twice: once quiet (below limiter) to measure true pre-limiter
     * stereo balance, once hot (+12 dB -> pushes limiter well past -0.3 dBFS)
     * with spread=100% and 2 different notes panned L/R. */
    {
        const float pans[2] = {-1.0f, 1.0f};
        PL_PolyEngine* e = pl_poly_engine_create();
        pl_poly_engine_set_motor(e, PL_VOICE_MOTOR_WSOLA);
        pl_poly_engine_set_formant_mode(e, 0);
        pl_poly_engine_set_spread(e, 1.0f);
        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_SQRT_N);
        pl_poly_engine_set_velocity_depth(e, 0.8f);
        pl_poly_engine_prepare(e, (double)SR, 2, blk);
        pl_poly_engine_set_harmony_pans(e, 2, pans);
        pl_poly_engine_note_on(e, 48, 127); /* C3, panned L */
        pl_poly_engine_note_on(e, 67, 40); /* G4, panned R (asymmetric velocity) */

        for (i = 0; i < n; ++i)
            in0[i] = 0.1f * (float)sin(2.0 * PI * 220.0 * (double)i / (double)SR);
        for (pos = 0; pos < n; pos += blk) {
            const int len = (n - pos < blk) ? (n - pos) : blk;
            const float* in[2] = {in0 + pos, in0 + pos};
            float* out[2] = {refL + pos, refR + pos};
            pl_poly_engine_process(e, in, out, 2, len);
        }
        pl_poly_engine_destroy(&e);
    }
    {
        const float pans[2] = {-1.0f, 1.0f};
        PL_PolyEngine* e = pl_poly_engine_create();
        pl_poly_engine_set_motor(e, PL_VOICE_MOTOR_WSOLA);
        pl_poly_engine_set_formant_mode(e, 0);
        pl_poly_engine_set_spread(e, 1.0f);
        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_SQRT_N);
        pl_poly_engine_set_velocity_depth(e, 0.8f);
        pl_poly_engine_prepare(e, (double)SR, 2, blk);
        pl_poly_engine_set_harmony_pans(e, 2, pans);
        pl_poly_engine_note_on(e, 48, 127);
        pl_poly_engine_note_on(e, 67, 40);

        for (i = 0; i < n; ++i)
            in0[i] = 2.0f * (float)sin(2.0 * PI * 220.0 * (double)i / (double)SR);
        pl_rt_guard_reset();
        for (pos = 0; pos < n; pos += blk) {
            const int len = (n - pos < blk) ? (n - pos) : blk;
            const float* in[2] = {in0 + pos, in0 + pos};
            float* out[2] = {outL + pos, outR + pos};
            pl_rt_guard_enter("carbon2_poly_stereo");
            pl_poly_engine_process(e, in, out, 2, len);
            pl_rt_guard_exit();
            viol += pl_rt_guard_violation_count();
        }
        pl_poly_engine_destroy(&e);
    }

    refBalDb = 20.0 * log10(rms_range(refL, SR / 2, n) / rms_range(refR, SR / 2, n));
    hotBalDb = 20.0 * log10(rms_range(outL, SR / 2, n) / rms_range(outR, SR / 2, n));
    pk = fmax(peak_range(outL, 0, n), peak_range(outR, 0, n));
    snprintf(msg, sizeof(msg), "PolyEngine L/R=%.3f dB (ref=%.3f diff=%.3f) pk=%.5f rt=%d",
             hotBalDb, refBalDb, fabs(hotBalDb - refBalDb), pk, viol);
    check(fabs(hotBalDb - refBalDb) <= 0.1 && pk <= ceilLin + 1.0e-6 && fabs(refBalDb) > 1.5 &&
              viol == 0,
          "P3-PolyStereo", msg);

    free(in0);
    free(outL);
    free(outR);
    free(refL);
    free(refR);
}

int main(void)
{
    printf("=== Carbon Audit Package 2 Tests ===\n");
    test_p1_free_hf_coherence();
    test_p1_midi_mono_unison_toggle();
    test_p1_poly_preserves_allpass();
    test_p2_sidechain_vibrato_and_step();
    test_p2_guide_glide_and_4khz_and_exit();
    test_p3_mix_limiter();
    test_p3_poly_engine_live_stereo_link();

    printf("=== %s (%d failures) ===\n", g_fail == 0 ? "ALL PASSED" : "FAILED", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
