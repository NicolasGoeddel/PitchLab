/*
 * PitchLab - Package G Beatbox Separation Tests (BB1..BB5)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * Covers:
 *   BB1 Perfect reconstruction (harm + perc == delayed input, < -110 dBFS)
 *   BB2 Exact delay & latency alignment (beatboxBypass=An across Vocoder, MultiRes, WSOLA)
 *   BB3 Separation quality guard (sustained harmonic >= 85% harm, sharp broadband impulse >= 75% perc)
 *   BB4 Real-time safety (PL_RT_GUARD) & CPU budget (< 120 us/block in Release)
 *   BB5 Bit-identity when beatboxBypass=Aus + click-free Aus <-> An hot-swap via PL_PolySwap
 */

#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "pl_beatbox_sep.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_rt_guard.h"

#define BB_SR  ( 48000 )
#define BB_BLK ( 128 )
#define BB_PI  ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-12s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
    if (!cond)
        g_fail++;
}

static double now_sec(void)
{
    struct timespec ts;
#ifdef CLOCK_THREAD_CPUTIME_ID
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec + 1.0e-9 * (double)ts.tv_nsec;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

/* BB1: Perfect Reconstruction (harm + perc == input delayed by N_sep) */
static void test_bb1_perfect_reconstruction(void)
{
    const int N = 24576; /* exact multiple of BB_BLK (128) */
    const int lat48 = pl_beatbox_sep_nominal_latency(48000.0);
    const int lat96 = pl_beatbox_sep_nominal_latency(96000.0);
    PL_BeatboxSep* sep = pl_beatbox_sep_create(48000.0, BB_BLK);
    float* in   = (float*)calloc((size_t)N, sizeof(float));
    float* harm = (float*)calloc((size_t)N, sizeof(float));
    float* perc = (float*)calloc((size_t)N, sizeof(float));
    unsigned rng = 1234567u;
    double errSq = 0.0, refSq = 0.0;
    int pos, i;
    char msg[160];

    printf("\n[BB1] Perfect Reconstruction (NN=%d)\n", pl_beatbox_sep_uses_nn());
    check(lat48 == 1024 && lat96 == 2048, "BB1-lat",
          "nominal latency 1024@48k / 2048@96k");

    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)BB_SR;
        double s = 0.25 * sin(2.0 * BB_PI * 196.0 * t)
                 + 0.15 * sin(2.0 * BB_PI * 588.0 * t);
        if (i == 4000 || i == 9000 || i == 15000)
            s += 0.45;
        rng = rng * 1664525u + 1013904223u;
        s += 0.03 * ((double)(int)(rng >> 16) / 32768.0 - 1.0);
        in[i] = (float)s;
    }

    for (pos = 0; pos + BB_BLK <= N; pos += BB_BLK)
        pl_beatbox_sep_process(sep, in + pos, harm + pos, perc + pos, BB_BLK);

    for (i = 2048; i < N; ++i) {
        double rec = (double)harm[i] + (double)perc[i];
        double ref = (double)in[i - lat48];
        double d = rec - ref;
        errSq += d * d;
        refSq += ref * ref;
    }
    double errRmsDb = 10.0 * log10((errSq + 1e-24) / (double)(N - 2048));
    snprintf(msg, sizeof(msg), "errRms=%.2f dBFS (limit < -110 dBFS) finite=%d",
             errRmsDb, all_finite(harm, N) && all_finite(perc, N));
    check(all_finite(harm, N) && all_finite(perc, N) && errRmsDb < -110.0 && refSq > 1.0,
          "BB1-recon", msg);

    pl_beatbox_sep_destroy(&sep);
    free(in);
    free(harm);
    free(perc);
}

/* BB2: Exact Delay & Latency Alignment across Vocoder, Multi-Res FFT, WSOLA */
static void test_bb2_latency_alignment(void)
{
    const int motors[3] = {
        PL_VOICE_MOTOR_VOCODER,
        PL_VOICE_MOTOR_MULTIRES,
        PL_VOICE_MOTOR_WSOLA
    };
    const char* mnames[3] = { "Vocoder", "MultiRes", "WSOLA" };
    const int N = 24000;
    const int kImp = 4096;
    int mi;

    printf("\n[BB2] Exact Delay & Latency Alignment (beatboxBypass=An)\n");
    for (mi = 0; mi < 3; ++mi) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float* in  = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        int lat, pos, i, kPeak = -1;
        double peakVal = -1.0;
        char id[32], msg[160];

        pl_poly_engine_set_motor(eng, motors[mi]);
        pl_poly_engine_set_fft_size(eng, 2048, 4);
        pl_poly_engine_set_beatbox_bypass(eng, 1);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_prepare(eng, (double)BB_SR, 1, BB_BLK);
        pl_poly_engine_hold_note(eng, 69); /* factor = 1.0 */
        pl_poly_engine_set_detected_f0(eng, 440.0f, 1);

        lat = pl_poly_engine_get_latency(eng);
        in[kImp] = 0.5f;

        for (pos = 0; pos + BB_BLK <= N; pos += BB_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_poly_engine_process(eng, pin, pout, 1, BB_BLK);
        }

        for (i = kImp; i < N; ++i) {
            double a = fabs((double)out[i]);
            if (a > peakVal) {
                peakVal = a;
                kPeak = i;
            }
        }
        int delta = (kPeak >= 0) ? abs(kPeak - (kImp + lat)) : 99999;
        snprintf(id, sizeof(id), "BB2-%s", mnames[mi]);
        snprintf(msg, sizeof(msg), "lat=%d expected=%d kPeak=%d delta=%d peak=%.3f",
                 lat, kImp + lat, kPeak, delta, peakVal);
        check(all_finite(out, N) && peakVal > 0.15 && delta <= 1, id, msg);

        pl_poly_engine_destroy(&eng);
        free(in);
        free(out);
    }
}

/* BB3: Separation Quality Guard (Harmonic retention & Percussive isolation) */
static void test_bb3_separation_quality(void)
{
    const int N = 72000; /* 1.5 s */
    const int usesNn = pl_beatbox_sep_uses_nn();
    PL_BeatboxSep* sep = pl_beatbox_sep_create((double)BB_SR, BB_BLK);
    float* in   = (float*)calloc((size_t)N, sizeof(float));
    float* harm = (float*)calloc((size_t)N, sizeof(float));
    float* perc = (float*)calloc((size_t)N, sizeof(float));
    int pos, i;
    double eH = 0.0, eP = 0.0;
    char msg[160];

    printf("\n[BB3] Separation Quality Guard (NN=%d)\n", usesNn);

    /* Case A: Sustained harmonic vocal-like chord (180 + 360 + 540 + 720 Hz) */
    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)BB_SR;
        in[i] = (float)(0.20 * sin(2.0 * BB_PI * 180.0 * t)
                      + 0.15 * sin(2.0 * BB_PI * 360.0 * t)
                      + 0.10 * sin(2.0 * BB_PI * 540.0 * t)
                      + 0.06 * sin(2.0 * BB_PI * 720.0 * t));
    }
    for (pos = 0; pos + BB_BLK <= N; pos += BB_BLK)
        pl_beatbox_sep_process(sep, in + pos, harm + pos, perc + pos, BB_BLK);

    for (i = BB_SR / 3; i < N; ++i) {
        eH += (double)harm[i] * (double)harm[i];
        eP += (double)perc[i] * (double)perc[i];
    }
    double hRatio = eH / (eH + eP + 1e-18);
    double hMin = usesNn ? 0.90 : 0.85;
    snprintf(msg, sizeof(msg), "harmRetention=%.1f%% (min %.0f%%)",
             100.0 * hRatio, 100.0 * hMin);
    check(hRatio >= hMin, "BB3-harm", msg);

    /* Case B: Sharp broadband kick + hihat bursts after silence */
    pl_beatbox_sep_reset(sep);
    memset(in, 0, (size_t)N * sizeof(float));
    memset(harm, 0, (size_t)N * sizeof(float));
    memset(perc, 0, (size_t)N * sizeof(float));
    {
        unsigned rng = 9876543u;
        int burst;
        for (burst = 0; burst < 4; ++burst) {
            int start = 12000 + burst * 14400;
            for (i = 0; i < 1200; ++i) {
                double env = exp(-(double)i / 300.0);
                double t = (double)i / (double)BB_SR;
                /* Punchy kick sweep 160->55 Hz + HF noise burst */
                double fInst = 55.0 + 105.0 * exp(-(double)i / 180.0);
                rng = rng * 1664525u + 1013904223u;
                double nz = ((double)(int)(rng >> 16) / 32768.0 - 1.0);
                in[start + i] = (float)(env * (0.45 * sin(2.0 * BB_PI * fInst * t)
                                             + 0.30 * nz));
            }
        }
    }
    for (pos = 0; pos + BB_BLK <= N; pos += BB_BLK)
        pl_beatbox_sep_process(sep, in + pos, harm + pos, perc + pos, BB_BLK);

    eH = 0.0;
    eP = 0.0;
    for (i = 0; i < N; ++i) {
        eH += (double)harm[i] * (double)harm[i];
        eP += (double)perc[i] * (double)perc[i];
    }
    double pRatio = eP / (eH + eP + 1e-18);
    double pMin = usesNn ? 0.80 : 0.75;
    snprintf(msg, sizeof(msg), "percIsolation=%.1f%% (min %.0f%%)",
             100.0 * pRatio, 100.0 * pMin);
    check(pRatio >= pMin, "BB3-perc", msg);

    pl_beatbox_sep_destroy(&sep);
    free(in);
    free(harm);
    free(perc);
}

/* BB4: RT-Guard & CPU Budget (< 120 us/block in Release) */
static void test_bb4_rt_and_cpu(void)
{
    PL_BeatboxSep* sep = pl_beatbox_sep_create((double)BB_SR, BB_BLK);
    PL_PolyEngine* eng = pl_poly_engine_create();
    float inb[BB_BLK], harmb[BB_BLK], percb[BB_BLK], outb[BB_BLK];
    const float* pin[1] = { inb };
    float* pout[1] = { outb };
    const double budgetUs = 1.0e6 * (double)BB_BLK / (double)BB_SR;
    int b, i, violSep, violEng;
    char msg[180];

    printf("\n[BB4] Real-Time Safety & CPU Budget (NN=%d)\n", pl_beatbox_sep_uses_nn());
    for (i = 0; i < BB_BLK; ++i)
        inb[i] = 0.25f * sinf(2.0f * (float)BB_PI * 220.0f * (float)i / (float)BB_SR);

    /* Warmup */
    for (b = 0; b < 64; ++b)
        pl_beatbox_sep_process(sep, inb, harmb, percb, BB_BLK);

    pl_rt_guard_reset();
    pl_rt_guard_enter("beatbox_sep BB4-sep");
    double t0 = now_sec();
    for (b = 0; b < 2000; ++b)
        pl_beatbox_sep_process(sep, inb, harmb, percb, BB_BLK);
    double sepUs = ((now_sec() - t0) * 1.0e6) / 2000.0;
    pl_rt_guard_exit();
    violSep = pl_rt_guard_violation_count();

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    double limitUs = 120.0;
#else
    double limitUs = budgetUs; /* Debug/ASan unoptimized builds */
#endif
    snprintf(msg, sizeof(msg), "sep us/blk=%.2f (%.1f%% of %.0fus, limit %.0fus) rt_viol=%d",
             sepUs, 100.0 * sepUs / budgetUs, budgetUs, limitUs, violSep);
    check(violSep == 0 && sepUs < limitUs && all_finite(harmb, BB_BLK) && all_finite(percb, BB_BLK),
          "BB4-sep-cpu", msg);

    /* Full PolyEngine with beatboxBypass = 1 under RT-Guard */
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_MULTIRES);
    pl_poly_engine_set_fft_size(eng, 2048, 4);
    pl_poly_engine_set_beatbox_bypass(eng, 1);
    pl_poly_engine_prepare(eng, (double)BB_SR, 1, BB_BLK);
    pl_poly_engine_note_on(eng, 64, 100);
    for (b = 0; b < 64; ++b)
        pl_poly_engine_process(eng, pin, pout, 1, BB_BLK);

    pl_rt_guard_reset();
    pl_rt_guard_enter("beatbox_sep BB4-poly");
    for (b = 0; b < 500; ++b)
        pl_poly_engine_process(eng, pin, pout, 1, BB_BLK);
    pl_rt_guard_exit();
    violEng = pl_rt_guard_violation_count();
    snprintf(msg, sizeof(msg), "poly+beatboxBypass rt_viol=%d finite=%d",
             violEng, all_finite(outb, BB_BLK));
    check(violEng == 0 && all_finite(outb, BB_BLK), "BB4-poly-rt", msg);

    pl_poly_engine_destroy(&eng);
    pl_beatbox_sep_destroy(&sep);
}

/* BB5: Bit-identity when Aus + Click-Free Aus<->An hot-swap via PL_PolySwap */
static void test_bb5_bit_identity_and_hotswap(void)
{
    const int motors[3] = {
        PL_VOICE_MOTOR_VOCODER,
        PL_VOICE_MOTOR_MULTIRES,
        PL_VOICE_MOTOR_WSOLA
    };
    const char* mnames[3] = { "Vocoder", "MultiRes", "WSOLA" };
    const int N = 8192;
    int mi;

    printf("\n[BB5] Bit-Identity when Aus & Click-Free Aus<->An Hot-Swap\n");
    for (mi = 0; mi < 3; ++mi) {
        PL_PolyEngine* engA = pl_poly_engine_create();
        PL_PolyEngine* engB = pl_poly_engine_create();
        float* in   = (float*)calloc((size_t)N, sizeof(float));
        float* outA = (float*)calloc((size_t)N, sizeof(float));
        float* outB = (float*)calloc((size_t)N, sizeof(float));
        double maxDiff = 0.0;
        int pos, i;
        char id[32], msg[160];

        pl_poly_engine_set_motor(engA, motors[mi]);
        pl_poly_engine_set_motor(engB, motors[mi]);
        pl_poly_engine_set_beatbox_bypass(engB, 0);
        pl_poly_engine_prepare(engA, (double)BB_SR, 1, BB_BLK);
        pl_poly_engine_prepare(engB, (double)BB_SR, 1, BB_BLK);
        pl_poly_engine_note_on(engA, 67, 100);
        pl_poly_engine_note_on(engB, 67, 100);

        for (i = 0; i < N; ++i)
            in[i] = 0.3f * sinf(2.0f * (float)BB_PI * 220.0f * (float)i / (float)BB_SR);

        for (pos = 0; pos + BB_BLK <= N; pos += BB_BLK) {
            const float* pin[1] = { in + pos };
            float* pa[1] = { outA + pos };
            float* pb[1] = { outB + pos };
            pl_poly_engine_set_detected_f0(engA, 220.0f, 1);
            pl_poly_engine_set_detected_f0(engB, 220.0f, 1);
            pl_poly_engine_process(engA, pin, pa, 1, BB_BLK);
            pl_poly_engine_process(engB, pin, pb, 1, BB_BLK);
        }
        for (i = 0; i < N; ++i) {
            double d = fabs((double)outA[i] - (double)outB[i]);
            if (d > maxDiff) maxDiff = d;
        }
        int latEq = (pl_poly_engine_get_latency(engA) == pl_poly_engine_get_latency(engB));
        snprintf(id, sizeof(id), "BB5-%s", mnames[mi]);
        snprintf(msg, sizeof(msg), "maxDiff=%.2e latEq=%d", maxDiff, latEq);
        check(latEq && maxDiff == 0.0, id, msg);

        pl_poly_engine_destroy(&engA);
        pl_poly_engine_destroy(&engB);
        free(in);
        free(outA);
        free(outB);
    }

    /* Hot-swap Aus -> An -> Aus via PL_PolySwap */
    {
        const int M = 48000;
        PL_PolySwap* sw = pl_poly_swap_create();
        float* in  = (float*)calloc((size_t)M, sizeof(float));
        float* out = (float*)calloc((size_t)M, sizeof(float));
        int pos, i, lat0, lat1, lat2, viol = 0, sawFade1 = 0, sawFade2 = 0;
        double maxFadeJump = 0.0;
        char msg[180];

        pl_poly_swap_set_motor(sw, PL_VOICE_MOTOR_MULTIRES);
        pl_poly_swap_prepare(sw, (double)BB_SR, 1, BB_BLK, 2048, 4, 4);
        pl_poly_swap_set_enabled(sw, 1);
        pl_poly_swap_set_reference(sw, PL_POLY_REF_FIXED_A4);
        pl_poly_swap_set_fixed_reference_note(sw, 69);
        pl_poly_swap_set_dry_wet(sw, 1.0f);
        pl_poly_swap_set_gate_override(sw, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_swap_hold_note(sw, 69);

        lat0 = pl_poly_swap_get_latency(sw);
        lat1 = lat0;
        lat2 = lat0;
        for (i = 0; i < M; ++i)
            in[i] = 0.25f * sinf(2.0f * (float)BB_PI * 220.0f * (float)i / (float)BB_SR);

        for (pos = 0; pos + BB_BLK <= M; pos += BB_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            int fading;
            if (pos == 8192)
                pl_poly_swap_set_beatbox_bypass(sw, 1);
            if (pos == 28672)
                pl_poly_swap_set_beatbox_bypass(sw, 0);
            pl_poly_swap_collect_garbage(sw);

            pl_rt_guard_reset();
            pl_rt_guard_enter("beatbox_sep BB5-swap");
            pl_poly_swap_process(sw, pin, pout, 1, BB_BLK);
            pl_rt_guard_exit();
            viol += pl_rt_guard_violation_count();

            fading = pl_poly_swap_is_fading(sw);
            if (fading) {
                if (pos < 28672) sawFade1 = 1;
                else             sawFade2 = 1;
                for (i = 1; i < BB_BLK; ++i) {
                    double d = fabs((double)out[pos + i] - (double)out[pos + i - 1]);
                    if (d > maxFadeJump) maxFadeJump = d;
                }
            }
            if (pos == 24576)
                lat1 = pl_poly_swap_get_latency(sw);
            if (pos == 46080)
                lat2 = pl_poly_swap_get_latency(sw);
        }

        snprintf(msg, sizeof(msg),
                 "lat=%d->%d->%d fades=%d/%d maxFadeJump=%.4f rt_viol=%d finite=%d",
                 lat0, lat1, lat2, sawFade1, sawFade2, maxFadeJump, viol, all_finite(out, M));
        check(viol == 0 && all_finite(out, M) && sawFade1 && sawFade2
              && lat1 == lat0 + pl_beatbox_sep_nominal_latency((double)BB_SR)
              && lat2 == lat0 && maxFadeJump < 0.08,
              "BB5-hotswap", msg);

        pl_poly_swap_destroy(&sw);
        free(in);
        free(out);
    }
}

int main(void)
{
    printf("=== PitchLab Package G Beatbox Separation Tests ===\n");
    test_bb1_perfect_reconstruction();
    test_bb2_latency_alignment();
    test_bb3_separation_quality();
    test_bb4_rt_and_cpu();
    test_bb5_bit_identity_and_hotswap();
    printf("\nSummary: %s (%d failures)\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
