/*
 * PitchLab - WP-97: Switchable Pitch Detectors (YIN / YIN Fast / MPM).
 *
 * Reines C11, headless, deterministisch. KEINE datasets/-Abhaengigkeit.
 *
 *   PD1  YIN Fast (backward-anchored): Genauigkeit < 15 ct, 0 Oktavfehler und
 *        schneller Onset-Lock auf synthetischen Plucks (B0/E1/B2/B3).
 *   PD2  MPM (Type-II NSDF): Genauigkeit, 0 Oktavfehler, 220->440-Step < 45 ms
 *        und monotone Threshold-Reaktion (0.05..0.50).
 *   PD3  Live-Umschaltung YIN <-> YIN Fast <-> MPM unter PL_RT_CHECK:
 *        0 Allokationen/Locks, 0 NaN/Inf, kontinuierlich gueltige Tonhoehe.
 *   PD4  Getrennte Input-1-/Input-2-Erkennung in PL_Instance (Sidechain):
 *        Input 1 (Vocal, YIN 60..1200) singt 220 Hz, Input 2 (Bass, MPM
 *        25..600, -36 dBFS) spielt 41.2 Hz; Aenderungen an Input 2 duerfen
 *        Input 1 nicht beeinflussen.
 *   PD5  Hochton-/Pfeifpfad (> 1200 Hz) auf allen drei Detektoren (< 20 ct).
 *   PD6  pl_pitch_detect_nominal_sync_ms(detector, profile, minHz) und die
 *        Sidechain-max-Regel (2112 Samples @ 48 kHz WSOLA).
 *
 * ctest-Name `pitch_detectors`, Label `core`.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_pitch_detect.h"
#include "pl_poly_swap.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#define PD_SR      ( 48000 )
#define PD_BLOCK   ( 128 )
#define PD_PI      ( 3.14159265358979323846 )
#define PD_MAX_FRM ( 8192 )

static int g_fail = 0;
static int g_rtViol = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static double pd_cents(double f, double ref)
{
    if (f <= 0.0 || ref <= 0.0)
        return 1e9;
    return 1200.0 * (log(f / ref) / log(2.0));
}

typedef struct {
    int   voiced;
    float f0;
    int   onset;
    long long pos;   /* absoluter Host-Sample-Index */
} PdFrame;

/* Deterministischer Ton mit harmonischem Spektrum. `fund` gewichtet H1
 * (klein = schwacher Grundton, echte Bass-/Vocal-Falle). */
static void pd_tone(float* buf, int n, double f0, double fund, double amp)
{
    int i, k;
    for (i = 0; i < n; i++) {
        double t = (double)i / (double)PD_SR;
        double v = fund * sin(2.0 * PD_PI * f0 * t);
        for (k = 2; k <= 6; k++)
            v += (1.0 / (double)k) * sin(2.0 * PD_PI * (double)k * f0 * t);
        buf[i] = (float)(amp * v);
    }
}

/* Fuehrt den Detektor blockweise; sammelt alle abgeschlossenen Frames. */
static int pd_run(const float* x, int n, int algo, int profile,
                  float minHz, float maxHz, float gateDb, float threshold,
                  PdFrame* out, int maxOut)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    int pos = 0, count = 0;
    int guard0;

    if (d == NULL)
        return -1;
    pl_pitch_detect_prepare(d, (double)PD_SR);
    pl_pitch_detect_setDetector(d, algo);
    pl_pitch_detect_setProfile(d, profile);
    pl_pitch_detect_setMinHz(d, minHz);
    pl_pitch_detect_setMaxHz(d, maxHz);
    pl_pitch_detect_setRmsGateDb(d, gateDb);
    if (threshold > 0.0f)
        pl_pitch_detect_setThreshold(d, threshold);
    pl_pitch_detect_reset(d);

    pl_rt_guard_reset();
    guard0 = pl_rt_guard_depth();
    (void)guard0;

    while (pos + PD_BLOCK <= n) {
        PL_PitchResult r;
        int fp = 0;
        memset(&r, 0, sizeof(r));
        pl_rt_guard_enter("pitch_detectors process");
        if (pl_pitch_detect_process(d, x + pos, PD_BLOCK, &r, &fp)) {
            if (count < maxOut) {
                out[count].voiced = r.voiced;
                out[count].f0     = r.f0;
                out[count].onset  = r.onset;
                out[count].pos    = (long long)pos + fp;
                count++;
            }
        }
        pl_rt_guard_exit();
        pos += PD_BLOCK;
    }

    g_rtViol += pl_rt_guard_violation_count();
    pl_pitch_detect_destroy(&d);
    return count;
}

static int f0_valid(float f0);

/* Erste korrekte stimmhafte Frame ab `fromPos`; liefert Latenz in ms. */
static double pd_onset_ms(const PdFrame* fr, int n, long long fromPos,
                          double targetHz, double tolCt, int* found)
{
    int i;
    for (i = 0; i < n; i++) {
        if (fr[i].pos < fromPos)
            continue;
        if (fr[i].voiced && f0_valid(fr[i].f0)
            && fabs(pd_cents((double)fr[i].f0, targetHz)) <= tolCt) {
            *found = 1;
            return 1000.0 * (double)(fr[i].pos - fromPos) / (double)PD_SR;
        }
    }
    *found = 0;
    return 1e9;
}

static int f0_valid(float f0)
{
    return isfinite(f0) && f0 > 0.0f;
}

/* PD1: YIN Fast auf synthetischen Plucks (B0/E1/B2/B3). */
static void test_pd1(void)
{
    static const struct {
        double hz;
        float  minHz;
        int    profile;
        double maxOnsetMs;
        const char* name;
    } cases[] = {
        { 30.87,  20.0f, PL_DETECT_PROFILE_BASS,  72.0, "B0" },
        { 41.20,  20.0f, PL_DETECT_PROFILE_BASS,  58.0, "E1" },
        { 123.47, 60.0f, PL_DETECT_PROFILE_VOCAL, 25.0, "B2" },
        { 246.94, 60.0f, PL_DETECT_PROFILE_VOCAL, 15.0, "B3" }
    };
    int c;

    printf("\n-- PD1 YIN Fast Genauigkeit & Onset --\n");
    for (c = 0; c < 4; c++) {
        const int prime = (int)(0.20 * (double)PD_SR);
        const int note  = (int)(0.60 * (double)PD_SR);
        const int n     = prime + note;
        float* buf = (float*)calloc((size_t)n, sizeof(float));
        PdFrame* fr = (PdFrame*)malloc(sizeof(PdFrame) * PD_MAX_FRM);
        int nf, i, found = 0, wrongOct = 0, steady = 0, badAcc = 0;
        double latency, worstCt = 0.0;
        char det[220];

        if (buf == NULL || fr == NULL) {
            free(buf); free(fr);
            check(0, "PD1 Speicher", NULL);
            return;
        }
        pd_tone(buf + prime, note, cases[c].hz,
                (cases[c].hz < 100.0) ? 0.12 : 1.0, 0.30);
        nf = pd_run(buf, n, PL_DETECT_ALGO_YIN_FAST, cases[c].profile,
                    cases[c].minHz, 1200.0f, -66.0f, 0.15f, fr, PD_MAX_FRM);
        if (nf < 0) {
            free(buf); free(fr);
            check(0, "PD1 Detektor", NULL);
            return;
        }

        latency = pd_onset_ms(fr, nf, (long long)prime, cases[c].hz, 15.0,
                              &found);

        for (i = 0; i < nf; i++) {
            double ct;
            if (fr[i].pos < (long long)prime || !fr[i].voiced)
                continue;
            ct = pd_cents((double)fr[i].f0, cases[c].hz);
            if (fabs(ct) > 50.0)
                wrongOct++;
            if (fr[i].pos >= (long long)prime + (long long)(0.30 * PD_SR)) {
                steady++;
                if (fabs(ct) > 15.0)
                    badAcc++;
                if (fabs(ct) > worstCt)
                    worstCt = fabs(ct);
            }
        }

        snprintf(det, sizeof det,
                 "%s %.2f Hz: onset=%.1f ms (<=%.0f) steady=%d badAcc=%d "
                 "worstCt=%.2f wrongOct=%d",
                 cases[c].name, cases[c].hz, latency, cases[c].maxOnsetMs,
                 steady, badAcc, worstCt, wrongOct);
        check(found && latency <= cases[c].maxOnsetMs
              && steady > 0 && badAcc == 0 && wrongOct == 0,
              "PD1 YIN Fast sauber und schnell", det);

        free(buf);
        free(fr);
    }
}

/* PD2: MPM Genauigkeit, Step-Lock und monotone Threshold-Reaktion. */
static void test_pd2(void)
{
    static const struct { double hz; float minHz; int profile; const char* name; }
    cases[] = {
        { 30.87,  20.0f, PL_DETECT_PROFILE_BASS,  "B0" },
        { 41.20,  20.0f, PL_DETECT_PROFILE_BASS,  "E1" },
        { 123.47, 60.0f, PL_DETECT_PROFILE_VOCAL, "B2" },
        { 246.94, 60.0f, PL_DETECT_PROFILE_VOCAL, "B3" }
    };
    int c;

    printf("\n-- PD2 MPM Genauigkeit, Step & Threshold --\n");
    for (c = 0; c < 4; c++) {
        const int prime = (int)(0.20 * (double)PD_SR);
        const int note  = (int)(0.60 * (double)PD_SR);
        const int n     = prime + note;
        float* buf = (float*)calloc((size_t)n, sizeof(float));
        PdFrame* fr = (PdFrame*)malloc(sizeof(PdFrame) * PD_MAX_FRM);
        int nf, i, wrongOct = 0, steady = 0, badAcc = 0;
        double worstCt = 0.0;
        char det[220];

        if (buf == NULL || fr == NULL) {
            free(buf); free(fr);
            check(0, "PD2 Speicher", NULL);
            return;
        }
        pd_tone(buf + prime, note, cases[c].hz,
                (cases[c].hz < 100.0) ? 0.12 : 1.0, 0.30);
        nf = pd_run(buf, n, PL_DETECT_ALGO_MPM, cases[c].profile,
                    cases[c].minHz, 1200.0f, -66.0f, 0.15f, fr, PD_MAX_FRM);
        if (nf < 0) {
            free(buf); free(fr);
            check(0, "PD2 Detektor", NULL);
            return;
        }
        for (i = 0; i < nf; i++) {
            double ct;
            if (fr[i].pos < (long long)prime || !fr[i].voiced)
                continue;
            ct = pd_cents((double)fr[i].f0, cases[c].hz);
            if (fabs(ct) > 50.0)
                wrongOct++;
            if (fr[i].pos >= (long long)prime + (long long)(0.30 * PD_SR)) {
                steady++;
                if (fabs(ct) > 15.0)
                    badAcc++;
                if (fabs(ct) > worstCt)
                    worstCt = fabs(ct);
            }
        }
        snprintf(det, sizeof det,
                 "%s %.2f Hz: steady=%d badAcc=%d worstCt=%.2f wrongOct=%d",
                 cases[c].name, cases[c].hz, steady, badAcc, worstCt, wrongOct);
        check(steady > 0 && badAcc == 0 && wrongOct == 0,
              "PD2 MPM korrekt", det);
        free(buf);
        free(fr);
    }

    /* 220 -> 440 Hz Step: Lock < 45 ms. */
    {
        const int prime = (int)(0.40 * (double)PD_SR);
        const int seg   = (int)(0.50 * (double)PD_SR);
        const int n     = prime + seg;
        float* buf = (float*)calloc((size_t)n, sizeof(float));
        PdFrame* fr = (PdFrame*)malloc(sizeof(PdFrame) * PD_MAX_FRM);
        int nf, found = 0;
        double latency;

        if (buf != NULL && fr != NULL) {
            pd_tone(buf, prime, 220.0, 1.0, 0.30);
            pd_tone(buf + prime, seg, 440.0, 1.0, 0.30);
            nf = pd_run(buf, n, PL_DETECT_ALGO_MPM, PL_DETECT_PROFILE_VOCAL,
                        60.0f, 1200.0f, -66.0f, 0.15f, fr, PD_MAX_FRM);
            latency = (nf < 0) ? 1e9
                : pd_onset_ms(fr, nf, (long long)prime, 440.0, 15.0, &found);
            check(found && latency < 45.0,
                  "PD2 MPM 220->440 Step < 45 ms", NULL);
        } else {
            check(0, "PD2 Step Speicher", NULL);
        }
        free(buf);
        free(fr);
    }

    /* Monotone Threshold-Reaktion: hoehere Schwelle ist permissiver. */
    {
        const int n = (int)(1.0 * (double)PD_SR);
        float* buf = (float*)malloc(sizeof(float) * (size_t)n);
        PdFrame* fr = (PdFrame*)malloc(sizeof(PdFrame) * PD_MAX_FRM);
        static const float thrs[4] = { 0.05f, 0.15f, 0.30f, 0.50f };
        double frac[4];
        int t, i;

        if (buf != NULL && fr != NULL) {
            unsigned int rng = 0x1234ABCDu;
            for (i = 0; i < n; i++) {
                unsigned int x = rng;
                double noise;
                double tSec = (double)i / (double)PD_SR;
                x ^= x << 13; x ^= x >> 17; x ^= x << 5;
                rng = x;
                noise = (((double)(x & 0x00FFFFFFu) / (double)0x01000000u)
                         * 2.0 - 1.0) * 0.35;
                buf[i] = (float)(0.20 * sin(2.0 * PD_PI * 220.0 * tSec)
                                 + noise);
            }
            for (t = 0; t < 4; t++) {
                int nf = pd_run(buf, n, PL_DETECT_ALGO_MPM,
                                PL_DETECT_PROFILE_VOCAL, 60.0f, 1200.0f,
                                -66.0f, thrs[t], fr, PD_MAX_FRM);
                int v = 0, k;
                if (nf < 0) { frac[t] = -1.0; continue; }
                for (k = 0; k < nf; k++)
                    if (fr[k].voiced)
                        v++;
                frac[t] = (nf > 0) ? (double)v / (double)nf : 0.0;
            }
            {
                int mono = frac[1] >= frac[0] - 0.02
                        && frac[2] >= frac[1] - 0.02
                        && frac[3] >= frac[2] - 0.02;
                char det[220];
                snprintf(det, sizeof det, "voiced %.2f/%.2f/%.2f/%.2f",
                         frac[0], frac[1], frac[2], frac[3]);
                check(mono, "PD2 MPM Threshold monoton", det);
            }
        } else {
            check(0, "PD2 Thresh Speicher", NULL);
        }
        free(buf);
        free(fr);
    }
}

/* PD3: Live-Umschaltung unter RT-Guard. */
static void test_pd3(void)
{
    const int n = (int)(2.0 * (double)PD_SR);
    float* buf = (float*)malloc(sizeof(float) * (size_t)n);
    PL_PitchDetector* d = pl_pitch_detect_create();
    int pos = 0, block = 0, voiced = 0, frames = 0, nonFinite = 0;
    int guardStart;

    printf("\n-- PD3 Live-Umschaltung YIN <-> YIN Fast <-> MPM --\n");
    if (buf == NULL || d == NULL) {
        free(buf);
        pl_pitch_detect_destroy(&d);
        check(0, "PD3 Speicher", NULL);
        return;
    }
    pd_tone(buf, n, 220.0, 1.0, 0.30);
    pl_pitch_detect_prepare(d, (double)PD_SR);
    pl_pitch_detect_setProfile(d, PL_DETECT_PROFILE_VOCAL);
    pl_pitch_detect_setMinHz(d, 60.0f);
    pl_pitch_detect_setMaxHz(d, 1200.0f);
    pl_pitch_detect_reset(d);

    pl_rt_guard_reset();
    guardStart = pl_rt_guard_depth();
    (void)guardStart;

    while (pos + PD_BLOCK <= n) {
        PL_PitchResult r;
        int fp = 0;
        if (block % 10 == 0)
            pl_pitch_detect_setDetector(d, (block / 10) % 3);
        memset(&r, 0, sizeof(r));
        pl_rt_guard_enter("pitch_detectors switch");
        if (pl_pitch_detect_process(d, buf + pos, PD_BLOCK, &r, &fp)) {
            frames++;
            if (r.voiced)
                voiced++;
            if (r.voiced && (!isfinite(r.f0) || r.f0 <= 0.0f))
                nonFinite++;
        }
        pl_rt_guard_exit();
        pos += PD_BLOCK;
        block++;
    }
    g_rtViol += pl_rt_guard_violation_count();
    {
        char det[200];
        snprintf(det, sizeof det, "frames=%d voiced=%d nonFinite=%d rtViol=%d",
                 frames, voiced, nonFinite,
                 pl_rt_guard_violation_count());
        check(frames > 0 && voiced > frames / 2 && nonFinite == 0
              && pl_rt_guard_violation_count() == 0,
              "PD3 Umschaltung allokations-/lockfrei und finit", det);
    }
    free(buf);
    pl_pitch_detect_destroy(&d);
}

/* PD4: getrennte Input-1-/Input-2-Erkennung in PL_Instance. */
static void pd_block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static void test_pd4(void)
{
    const int block = PD_BLOCK;
    const int blocks = 500;
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_UiState ui;
    float* in0 = (float*)malloc(sizeof(float) * (size_t)block);
    float* in1 = (float*)malloc(sizeof(float) * (size_t)block);
    float out0[PD_BLOCK], out1[PD_BLOCK];
    double ph0 = 0.0, ph1 = 0.0;
    float f0Before;
    int g;

    printf("\n-- PD4 Getrennte Input-1-/Input-2-Erkennung --\n");
    if (inst == NULL || in0 == NULL || in1 == NULL) {
        free(in0); free(in1);
        pl_instance_destroy(&inst);
        check(0, "PD4 Speicher", NULL);
        return;
    }

    pd_block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]       = (float)PL_SRC_REFERENCE;
    b.value[PL_PARAM_ENGINE_MOTOR]       = 3.0f; /* WSOLA */
    b.value[PL_PARAM_MAX_VOICES]         = 1.0f;
    b.value[PL_PARAM_DRY_WET]            = 100.0f;
    b.value[PL_PARAM_PITCH_DETECTOR]     = (float)PL_DETECT_ALGO_YIN;
    b.value[PL_PARAM_DETECTION_PROFILE]  = (float)PL_DETECT_PROFILE_VOCAL;
    b.value[PL_PARAM_PITCH_MIN_HZ]       = 60.0f;
    b.value[PL_PARAM_PITCH_MAX_HZ]       = 1200.0f;
    b.value[PL_PARAM_LEVEL_GATE_DB]      = -66.0f;
    b.value[PL_PARAM_REF_PITCH_DETECTOR] = (float)PL_DETECT_ALGO_MPM;
    b.value[PL_PARAM_REF_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_BASS;
    b.value[PL_PARAM_REF_PITCH_MIN_HZ]   = 25.0f;
    b.value[PL_PARAM_REF_PITCH_MAX_HZ]   = 600.0f;
    b.value[PL_PARAM_REF_LEVEL_GATE_DB]  = -36.0f;

    if (pl_instance_prepare(inst, (double)PD_SR, block, 2, 2, &b) != 0) {
        free(in0); free(in1);
        pl_instance_destroy(&inst);
        check(0, "PD4 prepare", NULL);
        return;
    }

    for (g = 0; g < blocks; g++) {
        const float* pin[2] = { in0, in1 };
        float* pout[2] = { out0, out1 };
        PL_MidiOutEvent oe[PL_INSTANCE_MAX_OUT_EVENTS];
        PL_ParamBlock blk = b;
        int nOut = 0, i;
        for (i = 0; i < block; i++) {
            in0[i] = (float)(0.30 * sin(ph0));
            in1[i] = (float)(0.30
                * (0.12 * sin(ph1)
                   + 0.50 * sin(2.0 * ph1)
                   + 0.33 * sin(3.0 * ph1)
                   + 0.25 * sin(4.0 * ph1)
                   + 0.20 * sin(5.0 * ph1)));
            ph0 += 2.0 * PD_PI * 220.0 / (double)PD_SR;
            ph1 += 2.0 * PD_PI * 41.2 / (double)PD_SR;
        }
        blk.generation = (unsigned)g + 1u;
        pl_instance_begin_block(inst, &blk);
        pl_instance_process(inst, (const float* const*)pin, pout, 2, 2,
                            block, NULL, 0, oe,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        pl_instance_service(inst);
    }

    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(inst, &ui);
    f0Before = ui.f0;
    {
        char det[220];
        snprintf(det, sizeof det,
                 "main f0=%.2f Hz (Soll 220), sidechain refF0=%.2f Hz (Soll 41.2)",
                 (double)ui.f0, (double)ui.refF0);
        check(fabs(pd_cents((double)ui.f0, 220.0)) < 60.0
              && fabs(pd_cents((double)ui.refF0, 41.2)) < 120.0,
              "PD4 Input 1 und Input 2 gleichzeitig korrekt", det);
    }

    /* Input-2-Parameter aendern -> Input 1 unveraendert. */
    pl_instance_set_param(inst, PL_PARAM_REF_PITCH_MIN_HZ, 30.0);
    pl_instance_set_param(inst, PL_PARAM_REF_LEVEL_GATE_DB, -40.0);
    for (g = 0; g < 120; g++) {
        const float* pin[2] = { in0, in1 };
        float* pout[2] = { out0, out1 };
        PL_MidiOutEvent oe[PL_INSTANCE_MAX_OUT_EVENTS];
        PL_ParamBlock blk = b;
        int nOut = 0, i;
        for (i = 0; i < block; i++) {
            in0[i] = (float)(0.30 * sin(ph0));
            in1[i] = (float)(0.30
                * (0.12 * sin(ph1)
                   + 0.50 * sin(2.0 * ph1)
                   + 0.33 * sin(3.0 * ph1)
                   + 0.25 * sin(4.0 * ph1)
                   + 0.20 * sin(5.0 * ph1)));
            ph0 += 2.0 * PD_PI * 220.0 / (double)PD_SR;
            ph1 += 2.0 * PD_PI * 41.2 / (double)PD_SR;
        }
        blk.generation = (unsigned)(blocks + g) + 1u;
        pl_instance_begin_block(inst, &blk);
        pl_instance_process(inst, (const float* const*)pin, pout, 2, 2,
                            block, NULL, 0, oe,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        pl_instance_service(inst);
    }
    memset(&ui, 0, sizeof(ui));
    pl_instance_get_ui(inst, &ui);
    {
        char det[200];
        snprintf(det, sizeof det, "main vorher=%.2f Hz nachher=%.2f Hz",
                 (double)f0Before, (double)ui.f0);
        check(f0Before > 0.0f
              && fabs(pd_cents((double)ui.f0, (double)f0Before)) < 25.0,
              "PD4 Input-2-Aenderung laesst Input 1 unberuehrt", det);
    }

    free(in0);
    free(in1);
    pl_instance_destroy(&inst);
}

/* PD5: Hochton-/Pfeifpfad auf allen drei Detektoren. */
static void test_pd5(void)
{
    static const double hz[2] = { 2000.0, 3200.0 };
    static const int algos[3] = {
        PL_DETECT_ALGO_YIN, PL_DETECT_ALGO_YIN_FAST, PL_DETECT_ALGO_MPM
    };
    static const char* names[3] = { "YIN", "YIN Fast", "MPM" };
    int a, h;

    printf("\n-- PD5 Hochton-Pfad auf allen drei Detektoren --\n");
    for (a = 0; a < 3; a++) {
        for (h = 0; h < 2; h++) {
            const int prime = (int)(0.20 * (double)PD_SR);
            const int note  = (int)(0.50 * (double)PD_SR);
            const int n     = prime + note;
            float* buf = (float*)calloc((size_t)n, sizeof(float));
            PdFrame* fr = (PdFrame*)malloc(sizeof(PdFrame) * PD_MAX_FRM);
            int nf, i, steady = 0, bad = 0;
            double worst = 0.0;
            char det[200];

            if (buf == NULL || fr == NULL) {
                free(buf); free(fr);
                check(0, "PD5 Speicher", NULL);
                continue;
            }
            for (i = 0; i < note; i++) {
                double t = (double)i / (double)PD_SR;
                buf[prime + i] = (float)(0.30 * sin(2.0 * PD_PI * hz[h] * t));
            }
            nf = pd_run(buf, n, algos[a], PL_DETECT_PROFILE_VOCAL,
                        350.0f, 4000.0f, -66.0f, 0.15f, fr, PD_MAX_FRM);
            for (i = 0; i < nf; i++) {
                double ct;
                if (fr[i].pos < (long long)prime + (long long)(0.25 * PD_SR)
                    || !fr[i].voiced)
                    continue;
                ct = pd_cents((double)fr[i].f0, hz[h]);
                steady++;
                if (fabs(ct) > 20.0)
                    bad++;
                if (fabs(ct) > worst)
                    worst = fabs(ct);
            }
            snprintf(det, sizeof det, "%s %.0f Hz: steady=%d bad=%d worstCt=%.2f",
                     names[a], hz[h], steady, bad, worst);
            check(nf >= 0 && steady > 0 && bad == 0,
                  "PD5 Hochton sauber", det);
            free(buf);
            free(fr);
        }
    }
}

/* PD6: nominale Sync-Werte + Sidechain-max-Regel. */
static void test_pd6(void)
{
    printf("\n-- PD6 Nominale Sync-Werte & Sidechain-max --\n");

    check(fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                       PL_DETECT_PROFILE_VOCAL, 350.0f) - 35.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                          PL_DETECT_PROFILE_BASS, 25.0f) - 54.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                          PL_DETECT_PROFILE_VOCAL, 60.0f) - 52.0) < 0.01,
          "PD6a YIN 35/54/52 ms", NULL);
    check(fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                       PL_DETECT_PROFILE_VOCAL, 350.0f) - 28.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                          PL_DETECT_PROFILE_BASS, 25.0f) - 40.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                          PL_DETECT_PROFILE_VOCAL, 60.0f) - 44.0) < 0.01,
          "PD6b YIN Fast 28/40/44 ms", NULL);
    check(fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                       PL_DETECT_PROFILE_VOCAL, 350.0f) - 24.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                          PL_DETECT_PROFILE_BASS, 25.0f) - 44.0) < 0.01
          && fabs((double)pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                          PL_DETECT_PROFILE_VOCAL, 60.0f) - 36.0) < 0.01,
          "PD6c MPM 24/44/36 ms", NULL);

    /* Sidechain: Main = MPM Vocal 60 (36 ms), Ref = MPM Bass 25 (44 ms).
     * max = 44 ms = 2112 Samples bei WSOLA/48 kHz. */
    {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock b;
        float in[1];
        int g, lat = -1;
        float out0[1];
        const float* pin[1];
        float* pout[1];

        if (inst != NULL) {
            pd_block_defaults(&b);
            b.value[PL_PARAM_PITCH_SOURCE]          = (float)PL_SRC_REFERENCE;
            b.value[PL_PARAM_ENGINE_MOTOR]          = 3.0f; /* WSOLA */
            b.value[PL_PARAM_MAX_VOICES]            = 1.0f;
            b.value[PL_PARAM_PITCH_DETECTOR]        = (float)PL_DETECT_ALGO_MPM;
            b.value[PL_PARAM_DETECTION_PROFILE]     = (float)PL_DETECT_PROFILE_VOCAL;
            b.value[PL_PARAM_PITCH_MIN_HZ]          = 60.0f;
            b.value[PL_PARAM_REF_PITCH_DETECTOR]    = (float)PL_DETECT_ALGO_MPM;
            b.value[PL_PARAM_REF_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_BASS;
            b.value[PL_PARAM_REF_PITCH_MIN_HZ]      = 25.0f;
            b.value[PL_PARAM_DETECTOR_SYNC_MODE]    = (float)PL_POLY_SYNC_AUTO;
            if (pl_instance_prepare(inst, (double)PD_SR, 1, 1, 1, &b) == 0) {
                in[0] = 0.0f;
                pin[0] = in; pout[0] = out0;
                for (g = 0; g < 240; g++) {
                    PL_ParamBlock blk = b;
                    PL_MidiOutEvent oe[PL_INSTANCE_MAX_OUT_EVENTS];
                    int nOut = 0;
                    blk.generation = (unsigned)g + 1u;
                    pl_instance_begin_block(inst, &blk);
                    pl_instance_process(inst, (const float* const*)pin, pout,
                                        1, 1, 1, NULL, 0, oe,
                                        PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
                    pl_instance_service(inst);
                }
                lat = pl_instance_latency(inst);
            }
            pl_instance_destroy(&inst);
        }
        check(lat == 2112, "PD6d Sidechain max(MPM 36, MPM 44) -> 2112", NULL);
    }
}

int main(void)
{
    printf("PitchLab WP-97 Switchable Pitch Detectors (PD1..PD6)\n");
    test_pd1();
    test_pd2();
    test_pd3();
    test_pd4();
    test_pd5();
    test_pd6();

    if (g_rtViol != 0) {
        printf("[FAIL] RT-Guard: %d Verstoesse\n", g_rtViol);
        g_fail++;
    } else {
        printf("[PASS] RT-Guard: 0 Allokationen/Locks\n");
    }

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
