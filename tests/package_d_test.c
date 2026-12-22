/*
 * PitchLab - Package D Integration Tests (D1..D5)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * Covers:
 *   D1 PL_Instance motor switching (0->1->2->3->0), latency & 0-sample Dry/Wet alignment
 *   D2 WSOLA + Formant Preservation (IGNORE, PRESERVE, PRESERVE_NN) & non-clipping
 *   D3 WSOLA +4 octaves (B0 30.9 Hz -> MIDI 71) & MIDI Note-On muted-retrig hygiene
 *   D4 Shared Unvoiced-/Transient-Bypass (PSOLA/WSOLA/PSYNC) + zero false triggers
 *   D5 Real-time CPU check & RT-Guard = 0 violations on 1 and 4 WSOLA voices
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_pitch_detect.h"
#include "pl_wsola.h"
#include "pl_psola.h"
#include "pl_psync.h"
#include "pl_transient_bypass.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#define PD_SR  ( 48000 )
#define PD_BLK ( 128 )
#define PD_PI  ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-4s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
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
    if (b <= a) return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static void synth_vowel(float* dst, int n, double sr, double f0,
                        double f1, double f2, double f3, double amp)
{
    int i, h;
    double pk = 0.0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 8000.0; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt(pow(fh - f1, 2.0) + 1600.0);
        const double e2 = (f2 > 0.0) ? (0.7 / sqrt(pow(fh - f2, 2.0) + 2500.0)) : 0.0;
        const double e3 = (f3 > 0.0) ? (0.35 / sqrt(pow(fh - f3, 2.0) + 4225.0)) : 0.0;
        const double w = (e1 + e2 + e3) / pow((double)h, 0.35);
        const double ph = 0.37 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PD_PI * fh * (double)i / sr + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk) pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static double band_energy_db(const float* x, int start, int len, double sr,
                             double fLo, double fHi)
{
    const int N = 16384;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    double binHz = sr / (double)N;
    double sum = 0.0;
    int i, k, cnt = (len < N) ? len : N;

    for (i = 0; i < cnt; ++i) {
        double w = 0.5 - 0.5 * cos(2.0 * PD_PI * (double)i / (double)(cnt - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        double hz = (double)k * binHz;
        if (hz >= fLo && hz <= fHi) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            sum += re * re + im * im;
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return 10.0 * log10(sum + 1e-30);
}

static double dominant_freq_hz(const float* x, int start, int len, double sr,
                               double fLo, double fHi)
{
    const int N = 32768;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    double binHz = sr / (double)N;
    double bestP = -1.0, bestF = 0.0;
    int i, k, cnt = (len < N) ? len : N;

    for (i = 0; i < cnt; ++i) {
        double w = 0.5 - 0.5 * cos(2.0 * PD_PI * (double)i / (double)(cnt - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        double hz = (double)k * binHz;
        if (hz >= fLo && hz <= fHi) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            double p = re * re + im * im;
            if (p > bestP) { bestP = p; bestF = hz; }
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return bestF;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = d ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* D1: PL_Instance motor switching (0->1->2->3->0), latency & 0-sample Dry/Wet */
static void test_d1_motor_switching_and_alignment(void)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, i, pos;
    float inL[PD_BLK], inR[PD_BLK], outL[PD_BLK], outR[PD_BLK];
    const float* pin[2] = { inL, inR };
    float* pout[2] = { outL, outR };
    const int seq[5] = { 0, 1, 2, 3, 0 };
    int expectedWsolaLat = PD_BLK + pl_wsola_nominal_latency((double)PD_SR);
    double maxSwapJump = 0.0;
    int viol;
    char msg[160];

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
    b.value[PL_PARAM_DRY_WET] = 100.0f;
    b.value[PL_PARAM_GLIDE_MS] = 0.0f;
    pl_instance_prepare(inst, PD_SR, PD_BLK, 2, 2, &b);

    pl_rt_guard_reset();
    for (i = 0; i < 5; ++i) {
        int m = seq[i];
        int step;
        pl_instance_set_param(inst, PL_PARAM_ENGINE_MOTOR, (double)m);
        b.value[PL_PARAM_ENGINE_MOTOR] = (float)m;
        for (step = 0; step < 80; ++step) {
            int j;
            for (j = 0; j < PD_BLK; ++j) {
                float s = 0.25f * (float)sin(2.0 * PD_PI * 220.0 * (double)(step * PD_BLK + j) / PD_SR);
                inL[j] = s;
                inR[j] = s;
            }
            pl_rt_guard_enter("package_d D1");
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 2, 2, PD_BLK, NULL, 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_rt_guard_exit();
            pl_instance_service(inst);
            for (j = 1; j < PD_BLK; ++j) {
                double jmp = fabs((double)outL[j] - (double)outL[j - 1]);
                if (jmp > maxSwapJump) maxSwapJump = jmp;
            }
        }
        if (m == PL_VOICE_MOTOR_WSOLA) {
            snprintf(msg, sizeof(msg), "motor=%d latency=%d (expected=%d)",
                     pl_instance_get_motor(inst), pl_instance_latency(inst),
                     expectedWsolaLat);
            check(pl_instance_get_motor(inst) == PL_VOICE_MOTOR_WSOLA
                  && pl_instance_latency(inst) == expectedWsolaLat, "D1a", msg);
        }
    }
    viol = pl_rt_guard_violation_count();
    snprintf(msg, sizeof(msg), "swap sequence 0->1->2->3->0 maxJump=%.4f rt_viol=%d",
             maxSwapJump, viol);
    check(maxSwapJump < 0.25 && viol == 0
          && pl_instance_get_motor(inst) == PL_VOICE_MOTOR_VOCODER, "D1b", msg);
    pl_instance_destroy(&inst);

    /* Dry/Wet impulse alignment on WSOLA */
    {
        const int N = 16384;
        const int impIdx = 4096;
        int peaks[2] = { -1, -1 };
        int repLat = 0, dw;
        for (dw = 0; dw < 2; ++dw) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            float* impIn = (float*)calloc((size_t)N, sizeof(float));
            float* impOut = (float*)calloc((size_t)N, sizeof(float));
            double bestVal = 0.0;
            pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
            pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, (float)dw);
            pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
            pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
            pl_poly_engine_hold_note(eng, 69);
            repLat = pl_poly_engine_get_latency(eng);
            impIn[impIdx] = 0.8f;
            for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
                const float* ppin[1] = { impIn + pos };
                float* ppout[1] = { impOut + pos };
                pl_poly_engine_process(eng, ppin, ppout, 1, PD_BLK);
            }
            for (i = impIdx; i < N; ++i) {
                double a = fabs((double)impOut[i]);
                if (a > bestVal) { bestVal = a; peaks[dw] = i; }
            }
            pl_poly_engine_destroy(&eng);
            free(impIn);
            free(impOut);
        }
        snprintf(msg, sizeof(msg), "WSOLA dryPeak=%d wetPeak=%d repLat=%d",
                 peaks[0] - impIdx, peaks[1] - impIdx, repLat);
        check(abs(peaks[0] - peaks[1]) <= 1 && abs((peaks[1] - impIdx) - repLat) <= 1,
              "D1c", msg);
    }
}

/* D2: WSOLA + Formant Preservation (IGNORE, PRESERVE, PRESERVE_NN) */
static void test_d2_wsola_formants(void)
{
    const int N = PD_SR * 2;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* outIgn = (float*)calloc((size_t)N, sizeof(float));
    float* outPre = (float*)calloc((size_t)N, sizeof(float));
    int modes[2] = { SPARTA_PITCH_SHIFT_FORMANT_IGNORE, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
    float* dsts[2] = { outIgn, outPre };
    int m, pos, i;
    char msg[160];

    synth_vowel(in, N, PD_SR, 150.0, 730.0, 1090.0, 2440.0, 0.35);

    for (m = 0; m < 2; ++m) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
        pl_poly_engine_set_formant_mode(eng, modes[m]);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
        pl_poly_engine_hold_note(eng, 81); /* +12 st */
        for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { dsts[m] + pos };
            pl_poly_engine_set_detected_f0(eng, 150.0f, 1);
            pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
        }
        pl_poly_engine_destroy(&eng);
    }

    {
        double f1Ign = band_energy_db(outIgn, PD_SR, N - PD_SR, PD_SR, 600.0, 1200.0);
        double f2Ign = band_energy_db(outIgn, PD_SR, N - PD_SR, PD_SR, 1350.0, 2300.0);
        double f1Pre = band_energy_db(outPre, PD_SR, N - PD_SR, PD_SR, 600.0, 1200.0);
        double f2Pre = band_energy_db(outPre, PD_SR, N - PD_SR, PD_SR, 1350.0, 2300.0);
        double rIgn = f1Ign - f2Ign;
        double rPre = f1Pre - f2Pre;
        double pk = 0.0;
        for (i = 0; i < N; ++i) {
            double a = fabs((double)outPre[i]);
            if (a > pk) pk = a;
        }
        snprintf(msg, sizeof(msg),
                 "F1-2F1: IGNORE=%+.1fdB PRESERVE=%+.1fdB (gain=%+.1fdB), peak=%.3f",
                 rIgn, rPre, rPre - rIgn, pk);
        check(all_finite(outPre, N) && rPre > rIgn + 3.0 && pk < 0.965, "D2a", msg);
    }

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    {
        float* outNn = (float*)calloc((size_t)N, sizeof(float));
        PL_PolyEngine* eng = pl_poly_engine_create();
        double diff = 0.0, sig = 0.0;
        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
        pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
        pl_poly_engine_set_formant_model(eng, 1);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
        pl_poly_engine_hold_note(eng, 81);
        for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { outNn + pos };
            pl_poly_engine_set_detected_f0(eng, 150.0f, 1);
            pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
        }
        for (i = PD_SR; i < N; ++i) {
            double d = (double)outNn[i] - (double)outPre[i];
            diff += d * d;
            sig += (double)outPre[i] * (double)outPre[i];
        }
        snprintf(msg, sizeof(msg), "PRESERVE_NN finite=%d diff_vs_PRESERVE=%+.1f dB",
                 all_finite(outNn, N), 10.0 * log10((diff + 1e-30) / (sig + 1e-30)));
        check(all_finite(outNn, N) && diff > 1e-4 * sig, "D2b", msg);
        pl_poly_engine_destroy(&eng);
        free(outNn);
    }
#endif

    free(in);
    free(outIgn);
    free(outPre);
}

/* D3: WSOLA +4 octaves (B0 30.9 Hz -> MIDI 71 493.9 Hz) & muted-retrig hygiene */
static void test_d3_four_octaves_and_retrig(void)
{
    const int N = PD_SR * 2;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eng = pl_poly_engine_create();
    int i, h, pos, lat;
    double det, errPct;
    char msg[160];

    for (h = 1; h <= 16; ++h) {
        for (i = 0; i < N; ++i)
            in[i] += (float)((0.15 / sqrt((double)h))
                             * sin(2.0 * PD_PI * (30.868 * h) * (double)i / PD_SR));
    }

    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(eng, 0.0f);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
    pl_poly_engine_note_on(eng, 71, 100); /* B4 = 493.88 Hz (16.0x from B0) */
    lat = pl_poly_engine_get_latency(eng);

    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_poly_engine_set_detected_f0(eng, 30.868f, 1);
        pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
    }
    det = dominant_freq_hz(out, PD_SR / 2 + lat, N - PD_SR / 2 - lat, PD_SR, 350.0, 700.0);
    errPct = 100.0 * fabs(det - 493.88) / 493.88;
    snprintf(msg, sizeof(msg), "B0->B4 (+4 oct) det=%.1f Hz (err=%.2f%%)", det, errPct);
    check(all_finite(out, N) && errPct <= 1.5, "D3a", msg);
    pl_poly_engine_destroy(&eng);

    /* Muted-retrig leakage check */
    {
        const int M = PD_SR;
        const int muteAt = 14336;
        const int retrigAt = 15872;
        float* rIn = (float*)calloc((size_t)M, sizeof(float));
        float* rOut = (float*)calloc((size_t)M, sizeof(float));
        double leakPk = 0.0;
        synth_vowel(rIn, muteAt, PD_SR, 110.0, 730.0, 1090.0, 2440.0, 0.5);
        eng = pl_poly_engine_create();
        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
        pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
        lat = pl_poly_engine_get_latency(eng);

        for (pos = 0; pos + PD_BLK <= M; pos += PD_BLK) {
            const float* pin[1] = { rIn + pos };
            float* pout[1] = { rOut + pos };
            pl_poly_engine_set_detected_f0(eng, 110.0f, pos < muteAt);
            if (pos == 0) pl_poly_engine_note_on(eng, 81, 100);
            if (pos == muteAt) pl_poly_engine_note_off(eng, 81);
            if (pos == retrigAt) pl_poly_engine_note_on(eng, 76, 100);
            pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
        }
        for (i = retrigAt + lat; i < retrigAt + lat + (int)(0.10 * PD_SR) && i < M; ++i) {
            double a = fabs((double)rOut[i]);
            if (a > leakPk) leakPk = a;
        }
        snprintf(msg, sizeof(msg), "WSOLA muted-retrig staleLeak=%.6g (< 1e-4)", leakPk);
        check(leakPk < 1e-4, "D3b", msg);
        pl_poly_engine_destroy(&eng);
        free(rIn);
        free(rOut);
    }

    free(in);
    free(out);
}

/* D4: Unvoiced-/Transient-Bypass on PSOLA, WSOLA, PSYNC + zero false triggers */
static void test_d4_transient_bypass(void)
{
    /* Signal: 400ms 160Hz vowel (warms LPC!) -> 30ms HF "s/t" consonant -> 300ms 160Hz vowel */
    const int N = PD_SR;
    const int consAt = (int)(0.400 * PD_SR);
    const int consLen = (int)(0.030 * PD_SR);
    const int vowel2At = consAt + consLen;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* tmpV = (float*)calloc((size_t)N, sizeof(float));
    unsigned int lcg = 987654321u;
    double hpPrev = 0.0, hpOut = 0.0;
    int i;
    double inConsRms;

    synth_vowel(tmpV, N, PD_SR, 160.0, 450.0, 950.0, 2200.0, 0.35);
    for (i = 0; i < consAt - 96; ++i)
        in[i] = tmpV[i];
    for (i = consAt - 96; i < consAt; ++i)
        in[i] = tmpV[i] * (float)(consAt - i) / 96.0f;

    for (i = 0; i < consLen; ++i) {
        double n, env;
        lcg = lcg * 1664525u + 1013904223u;
        n = ((double)(lcg >> 8) / 8388608.0) - 1.0;
        hpOut = 0.72 * (hpOut + n - hpPrev);
        hpPrev = n;
        env = sin(PD_PI * (double)i / (double)consLen);
        in[consAt + i] = (float)(0.18 * env * hpOut);
    }
    for (i = vowel2At; i < N; ++i)
        in[i] = tmpV[i - vowel2At];

    inConsRms = rms_slice(in, consAt, consAt + consLen);

    {
        const int motors[3] = { PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_PSYNC };
        const char* mnames[3] = { "PSOLA", "WSOLA", "PSYNC" };
        const float fac = (float)pow(2.0, 7.0 / 12.0);
        int m;

        for (m = 0; m < 3; ++m) {
            int fms[2] = { SPARTA_PITCH_SHIFT_FORMANT_IGNORE, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
            int fm;
            for (fm = 0; fm < 2; ++fm) {
                float* outOn = (float*)calloc((size_t)N, sizeof(float));
                float* outOff = (float*)calloc((size_t)N, sizeof(float));
                int tb;
                for (tb = 0; tb < 2; ++tb) {
                    PL_PolyEngine* eng = pl_poly_engine_create();
                    int pos, lat, total;
                    float* tmp;
                    float* dst = tb ? outOn : outOff;

                    pl_poly_engine_set_motor(eng, motors[m]);
                    pl_poly_engine_set_psync_window_ms(eng, 40);
                    pl_poly_engine_set_formant_mode(eng, fms[fm]);
                    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
                    pl_poly_engine_set_fixed_reference_note(eng, 69);
                    pl_poly_engine_set_pitch_offset_semitones(eng, 7.0f);
                    pl_poly_engine_set_glide_ms(eng, 0.0f);
                    pl_poly_engine_set_dry_wet(eng, 1.0f);
                    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
                    pl_poly_engine_set_transient_bypass(eng, tb);
                    pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
                    pl_poly_engine_hold_note(eng, 69);
                    lat = pl_poly_engine_get_latency(eng);
                    total = N + lat + PD_BLK * 2;
                    tmp = (float*)calloc((size_t)total, sizeof(float));

                    for (pos = 0; pos < total; pos += PD_BLK) {
                        float inb[PD_BLK], outb[PD_BLK];
                        const float* pin[1] = { inb };
                        float* pout[1] = { outb };
                        int voiced = (pos < consAt || pos >= vowel2At);
                        for (i = 0; i < PD_BLK; ++i)
                            inb[i] = (pos + i < N) ? in[pos + i] : 0.0f;
                        pl_poly_engine_set_detected_f0(eng, voiced ? 160.0f : 0.0f, voiced);
                        pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
                        for (i = 0; i < PD_BLK && pos + i < total; ++i)
                            tmp[pos + i] = outb[i];
                    }
                    for (i = 0; i < N; ++i)
                        dst[i] = (i + lat < total) ? tmp[i + lat] : 0.0f;
                    free(tmp);
                    pl_poly_engine_destroy(&eng);
                }

                {
                    double cOn  = 20.0 * log10((rms_slice(outOn, consAt, consAt + consLen) + 1e-12) / (inConsRms + 1e-12));
                    double cOff = 20.0 * log10((rms_slice(outOff, consAt, consAt + consLen) + 1e-12) / (inConsRms + 1e-12));
                    double vF0 = dominant_freq_hz(outOn, vowel2At + 4000, N - vowel2At - 4000,
                                                  PD_SR, 150.0 * fac * 0.7, 150.0 * fac * 1.4);
                    /* Check fundamental or 2nd harmonic if vowel F1=450 boosts 2*239.7=479 */
                    double pFund = dominant_freq_hz(outOn, vowel2At + 4000, N - vowel2At - 4000,
                                                    PD_SR, 200.0, 280.0);
                    double errPct = 100.0 * fabs(pFund - 160.0 * fac) / (160.0 * fac);
                    char msg[160];
                    (void)vF0;
                    snprintf(msg, sizeof(msg),
                             "%s fm=%d consOn=%+.2fdB vs consOff=%+.2fdB | vF0=%.1fHz (err=%.2f%%)",
                             mnames[m], fm, cOn, cOff, pFund, errPct);
                    check(fabs(cOn) <= 4.0 && errPct <= 1.5
                          && (fm == 0 ? (cOn >= cOff - 0.5) : (fabs(cOn) < fabs(cOff))),
                          "D4a", msg);
                }

                free(outOn);
                free(outOff);
            }
        }
    }

    /* Zero false triggers on steady harmonic tone & steady triad chord (detVoiced == 0) */
    {
        PL_TransientBypass* tb = pl_transient_bypass_create((double)PD_SR, PD_BLK);
        float* chord = (float*)calloc((size_t)PD_SR, sizeof(float));
        float raw[PD_BLK], env[PD_BLK];
        const double notes[3] = { 110.0, 138.591, 164.814 };
        int n, h, pos, falseTrig = 0;
        double maxSteadyEnv = 0.0;
        char msg[160];

        for (n = 0; n < 3; ++n) {
            for (h = 1; h <= 6; ++h) {
                for (i = 0; i < PD_SR; ++i) {
                    double ramp = (i < 2400) ? ((double)i / 2400.0) : 1.0;
                    chord[i] += (float)(ramp * (0.12 / h) * sin(2.0 * PD_PI * notes[n] * h * (double)i / PD_SR));
                }
            }
        }
        for (pos = 0; pos + PD_BLK <= PD_SR; pos += PD_BLK) {
            int active = pl_transient_bypass_push(tb, chord + pos, PD_BLK, 0, 1272, raw, env);
            if (pos > PD_SR / 4) {
                for (i = 0; i < PD_BLK; ++i)
                    if (env[i] > maxSteadyEnv) maxSteadyEnv = env[i];
                if (active) falseTrig++;
            }
        }
        snprintf(msg, sizeof(msg), "steady triad (detVoiced=0) maxEnv=%.6f falseBlocks=%d",
                 maxSteadyEnv, falseTrig);
        check(maxSteadyEnv == 0.0 && falseTrig == 0, "D4b", msg);
        pl_transient_bypass_destroy(&tb);
        free(chord);
    }

    free(in);
    free(tmpV);
}

/* D5: Real-time CPU check & RT-Guard = 0 violations on 1 and 4 WSOLA voices */
static void test_d5_cpu_and_rt(void)
{
    const int nBlocks = 1500;
    const int N = nBlocks * PD_BLK;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float outL[PD_BLK], outR[PD_BLK];
    int fms[2] = { SPARTA_PITCH_SHIFT_FORMANT_IGNORE, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
    int voices[2] = { 1, 4 };
    int fm, vi, b, v;
    const int notes[4] = { 69, 73, 76, 81 };

    synth_vowel(in, N, PD_SR, 150.0, 730.0, 1090.0, 2440.0, 0.35);

    pl_rt_guard_reset();
    for (fm = 0; fm < 2; ++fm) {
        for (vi = 0; vi < 2; ++vi) {
            int nv = voices[vi];
            PL_PolyEngine* eng = pl_poly_engine_create();
            struct timespec t0, t1;

            pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
            pl_poly_engine_set_formant_mode(eng, fms[fm]);
            pl_poly_engine_set_max_voices(eng, nv);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, PD_SR, 2, PD_BLK);
            for (v = 0; v < nv; ++v)
                pl_poly_engine_note_on(eng, notes[v], 100);

            for (b = 0; b < 250; ++b) {
                const float* pin[2] = { in + b * PD_BLK, in + b * PD_BLK };
                float* pout[2] = { outL, outR };
                pl_poly_engine_set_detected_f0(eng, 150.0f, 1);
                pl_poly_engine_process(eng, pin, pout, 2, PD_BLK);
            }

#ifdef CLOCK_THREAD_CPUTIME_ID
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
#else
            clock_gettime(CLOCK_MONOTONIC, &t0);
#endif
            pl_rt_guard_enter("package_d D5");
            for (b = 250; b < nBlocks; ++b) {
                const float* pin[2] = { in + b * PD_BLK, in + b * PD_BLK };
                float* pout[2] = { outL, outR };
                pl_poly_engine_set_detected_f0(eng, 150.0f, 1);
                pl_poly_engine_process(eng, pin, pout, 2, PD_BLK);
            }
            pl_rt_guard_exit();
#ifdef CLOCK_THREAD_CPUTIME_ID
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t1);
#else
            clock_gettime(CLOCK_MONOTONIC, &t1);
#endif

            {
                double sec = (double)(t1.tv_sec - t0.tv_sec)
                           + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
                double usPerBlk = (sec * 1e6) / (double)(nBlocks - 250);
                double pct = 100.0 * usPerBlk / (1000000.0 * PD_BLK / PD_SR);
                int viol = pl_rt_guard_violation_count();
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "WSOLA %dv %s | %.1f us/block (%.2f%% of 2.67ms) | rt_viol=%d",
                         nv, fm == 0 ? "IGNORE" : "PRESERVE", usPerBlk, pct, viol);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
                check(viol == 0 && pct < 50.0, "D5", msg);
#else
                check(viol == 0 && pct < 200.0, "D5", msg);
#endif
            }
            pl_poly_engine_destroy(&eng);
        }
    }

    free(in);
}

/* D6: Factor-1.0 & 1.02 Vibrato Crossing Smoothness (WSOLA & PSOLA) */
static void test_d6_factor_crossing_smoothness(void)
{
    const int N = PD_SR * 2;
    const int warmup = PD_SR / 4;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    const int motors[2] = { PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_PSOLA };
    const char* mnames[2] = { "WSOLA", "PSOLA" };
    int m, i, pos;
    char msg[160];

    synth_vowel(in, N, PD_SR, 164.814, 500.0, 1400.0, 2400.0, 0.30);

    for (m = 0; m < 2; ++m) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        double maxJump = 0.0, rms = 0.0;
        int viol;

        pl_poly_engine_set_motor(eng, motors[m]);
        pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 5.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_set_transient_bypass(eng, 1);
        pl_poly_engine_prepare(eng, PD_SR, 1, PD_BLK);
        pl_poly_engine_hold_note(eng, 69);

        pl_rt_guard_reset();
        pl_rt_guard_enter("package_d D6");
        for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
            double t = (double)pos / (double)PD_SR;
            double fac = 1.0 + 0.03 * sin(2.0 * PD_PI * 6.0 * t);
            float st = (float)(12.0 * log(fac) / log(2.0));
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_poly_engine_set_detected_f0(eng, 164.814f, 1);
            pl_poly_engine_set_pitch_offset_semitones(eng, st);
            pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
        }
        pl_rt_guard_exit();
        viol = pl_rt_guard_violation_count();

        for (i = warmup + 1; i < N; ++i) {
            double jmp = fabs((double)out[i] - (double)out[i - 1]);
            if (jmp > maxJump) maxJump = jmp;
        }
        rms = rms_slice(out, warmup, N);

        snprintf(msg, sizeof(msg),
                 "%s factor 1.0+-0.03: maxJump=%.4f (<0.18) rms=%.4f rt_viol=%d",
                 mnames[m], maxJump, rms, viol);
        check(all_finite(out, N) && rms > 0.05 && maxJump < 0.18 && viol == 0,
              m == 0 ? "D6a" : "D6b", msg);
        pl_poly_engine_destroy(&eng);
    }

    free(in);
    free(out);
}

/* D7: Fast Wide Melisma Vibrato Continuity (260 Hz +-2.5 st @ 7 Hz) */
static void test_d7_melisma_vibrato_continuity(void)
{
    const int N = PD_SR * 2;
    /* Detector long-path ring buffer is 1506 decimated samples (125.5 ms @ 48 kHz). */
    const int onsetSkip = (int)(0.150 * PD_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    double phase = 0.0, pk = 0.0;
    int i, h, pos, totalPost = 0, voicedPost = 0, dropouts = 0, seenVoiced = 0, viol;
    char msg[160];

    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double f0 = 260.0 * pow(2.0, (2.5 * sin(2.0 * PD_PI * 7.0 * t)) / 12.0);
        double s = 0.0;
        phase += 2.0 * PD_PI * f0 / (double)PD_SR;
        for (h = 1; h <= 16; ++h) {
            double fh = (double)h * f0;
            double e1 = 1.0 / sqrt(pow(fh - 650.0, 2.0) + 1600.0);
            double e2 = 0.7 / sqrt(pow(fh - 1350.0, 2.0) + 2500.0);
            double w = (e1 + e2) / pow((double)h, 0.35);
            s += w * sin((double)h * phase + 0.37 * (double)h);
        }
        in[i] = (float)s;
        if (fabs(s) > pk) pk = fabs(s);
    }
    if (pk > 1e-12) {
        double g = 0.25 / pk;
        for (i = 0; i < N; ++i) in[i] = (float)((double)in[i] * g);
    }

    pl_pitch_detect_prepare(det, (double)PD_SR);
    pl_pitch_detect_setA4(det, 440.0f);
    pl_pitch_detect_setConfidenceGate(det, 0.70f);
    pl_pitch_detect_setThreshold(det, 0.15f);
    pl_pitch_detect_setMinHz(det, 70.0f);
    pl_pitch_detect_setMaxHz(det, 1200.0f);

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D7");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        PL_PitchResult res;
        int fp = 0;
        pl_pitch_detect_process(det, in + pos, PD_BLK, &res, &fp);
        res = *pl_pitch_detect_last(det);
        if (pos >= onsetSkip) {
            totalPost++;
            if (res.voiced) {
                voicedPost++;
                seenVoiced = 1;
            } else if (seenVoiced) {
                dropouts++;
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        double pct = (totalPost > 0) ? (100.0 * (double)voicedPost / (double)totalPost) : 0.0;
        snprintf(msg, sizeof(msg),
                 "260Hz+-2.5st@7Hz voiced=%.2f%% (>=98%%) dropouts=%d (==0) rt_viol=%d",
                 pct, dropouts, viol);
        check(pct >= 98.0 && dropouts == 0 && viol == 0, "D7", msg);
    }

    pl_pitch_detect_destroy(&det);
    free(in);
}

/* D8: G4 (392 Hz) Shifting Overtones Octave Stability */
static void test_d8_g4_overtone_stability(void)
{
    const int N = PD_SR * 2;
    /* Detector long-path ring buffer is 1506 decimated samples (125.5 ms @ 48 kHz). */
    const int onsetSkip = (int)(0.150 * PD_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    double pk = 0.0;
    int i, pos, totalPost = 0, inBandPost = 0, octUp = 0, octDown = 0, viol;
    const double loBand = 392.0 / pow(2.0, 1.0 / 12.0);
    const double hiBand = 392.0 * pow(2.0, 1.0 / 12.0);
    char msg[160];

    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double u = (double)i / (double)(N - 1);
        double a2 = 0.4 + 1.8 * u; /* 0.4x -> 2.2x fundamental */
        double a3 = 0.2 + 0.8 * u; /* 0.2x -> 1.0x fundamental */
        double s = sin(2.0 * PD_PI * 392.0 * t)
                 + a2 * sin(2.0 * PD_PI * 784.0 * t + 0.37)
                 + a3 * sin(2.0 * PD_PI * 1176.0 * t + 0.74)
                 + 0.25 * sin(2.0 * PD_PI * 1568.0 * t + 1.11);
        in[i] = (float)s;
        if (fabs(s) > pk) pk = fabs(s);
    }
    if (pk > 1e-12) {
        double g = 0.30 / pk;
        for (i = 0; i < N; ++i) in[i] = (float)((double)in[i] * g);
    }

    pl_pitch_detect_prepare(det, (double)PD_SR);
    pl_pitch_detect_setA4(det, 440.0f);
    pl_pitch_detect_setConfidenceGate(det, 0.70f);
    pl_pitch_detect_setThreshold(det, 0.15f);
    pl_pitch_detect_setMinHz(det, 70.0f);
    pl_pitch_detect_setMaxHz(det, 1200.0f);

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D8");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        PL_PitchResult res;
        int fp = 0;
        pl_pitch_detect_process(det, in + pos, PD_BLK, &res, &fp);
        res = *pl_pitch_detect_last(det);
        if (pos >= onsetSkip) {
            totalPost++;
            if (res.voiced && res.f0 > 0.0f) {
                if ((double)res.f0 >= loBand && (double)res.f0 <= hiBand)
                    inBandPost++;
                if (res.f0 > 550.0f) octUp++;
                if (res.f0 < 270.0f) octDown++;
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        double pct = (totalPost > 0) ? (100.0 * (double)inBandPost / (double)totalPost) : 0.0;
        snprintf(msg, sizeof(msg),
                 "G4 overtones inBand=%.2f%% (>=98%%) octUp=%d octDown=%d rt_viol=%d",
                 pct, octUp, octDown, viol);
        check(pct >= 98.0 && octUp == 0 && octDown == 0 && viol == 0, "D8", msg);
    }

    pl_pitch_detect_destroy(&det);
    free(in);
}

/* D9 (Package D.2): LPC Tracking-HPF & Formant-Shift Smoothness Around Factor 1.0 */
static void test_d9_lpc_factor_one_smoothness(void)
{
    const int N = (int)(1.8 * (double)PD_SR);
    const int motors[3] = { PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_PSYNC, PL_VOICE_MOTOR_PSOLA };
    const char* mnames[3] = { "WSOLA", "PSYNC", "PSOLA" };
    const double shifts[2] = { 1.0, 0.5 };
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    double phase = 0.0, lpNoise = 0.0;
    unsigned int seed = 0x13579bdfu;
    int i, m, si;

    /* Sung G4 (392 Hz) +-55 cents 6 Hz vibrato + low-end breath (< 250 Hz) */
    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double f0 = 392.0 * exp2(0.55 * sin(2.0 * PD_PI * 6.0 * t) / 12.0);
        double v = 0.0;
        int h;
        phase += 2.0 * PD_PI * f0 / (double)PD_SR;
        v += 1.0 * sin(phase);
        for (h = 2; h <= 10; ++h) {
            double fh = f0 * (double)h;
            double a = 0.5 / (1.0 + pow((fh - 750.0) / 180.0, 2.0));
            a += 0.3 / (1.0 + pow((fh - 1300.0) / 240.0, 2.0));
            v += (a / sqrt((double)h)) * sin(phase * (double)h);
        }
        seed = seed * 1664525u + 1013904223u;
        lpNoise += 0.02 * (((double)(seed >> 9) / 8388608.0 - 1.0) - lpNoise);
        v += 0.25 * lpNoise + 0.08 * sin(2.0 * PD_PI * 95.0 * t);
        in[i] = (float)(0.25 * v);
    }

    for (m = 0; m < 3; ++m) {
        for (si = 0; si < 2; ++si) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            int pos, lat, a, b, viol;
            double maxJ = 0.0, maxD2 = 0.0, sumD2 = 0.0, maxStep = 0.0, prevE = -1.0;

            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_psync_window_ms(eng, 40);
            pl_poly_engine_set_formant_mode(eng, 1); /* PRESERVE */
            pl_poly_engine_set_formant_shift(eng, shifts[si]);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
            pl_poly_engine_set_glide_ms(eng, 15.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, (double)PD_SR, 1, PD_BLK);
            pl_poly_engine_note_on(eng, 67, 100); /* MIDI G4 = 392 Hz */
            lat = pl_poly_engine_get_latency(eng);

            pl_rt_guard_reset();
            pl_rt_guard_enter("package_d D9");
            for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                double tMid = (double)(pos + PD_BLK / 2) / (double)PD_SR;
                double f0 = 392.0 * exp2(0.55 * sin(2.0 * PD_PI * 6.0 * tMid) / 12.0);
                pl_poly_engine_set_detected_f0(eng, (float)f0, 1);
                pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
            }
            pl_rt_guard_exit();
            viol = pl_rt_guard_violation_count();

            a = (int)(0.5 * (double)PD_SR) + lat;
            b = (int)(1.6 * (double)PD_SR);
            for (i = a; i < b; ++i) {
                double y0 = out[i], y1 = out[i - 1], y2 = out[i - 2];
                double j = fabs(y0 - y1);
                double d2 = fabs(y0 - 2.0 * y1 + y2);
                if (j > maxJ) maxJ = j;
                if (d2 > maxD2) maxD2 = d2;
                sumD2 += d2 * d2;
            }
            for (i = a; i + 192 < b; i += 192) {
                double s = 0.0;
                int k;
                for (k = 0; k < 192; ++k) s += (double)out[i + k] * (double)out[i + k];
                double e = sqrt(s / 192.0);
                if (prevE > 0.0) {
                    double d = fabs(20.0 * log10((e + 1e-9) / (prevE + 1e-9)));
                    if (d > maxStep) maxStep = d;
                }
                prevE = e;
            }
            {
                double rmsD2 = sqrt(sumD2 / (double)(b - a));
                double crest2 = (rmsD2 > 1e-12) ? (maxD2 / rmsD2) : 0.0;
                char id[32], msg[160];
                snprintf(id, sizeof(id), "D9-%s-s%d", mnames[m], (int)(shifts[si] * 100.0 + 0.5));
                snprintf(msg, sizeof(msg),
                         "maxJump=%.4f (<0.12) crest2=%.1fx (<12) max4msStep=%.2fdB (<2.6) rt=%d",
                         maxJ, crest2, maxStep, viol);
                check(all_finite(out, N) && maxJ < 0.12 && crest2 < 12.0
                      && maxStep < 2.6 && viol == 0, id, msg);
            }
            pl_poly_engine_destroy(&eng);
        }
    }

    free(in);
    free(out);
}

/* D10 (Package D.3): NN Formant Mapping Returns Smoothly to Source on Unvoiced/HiHat */
static void test_d10_nn_unvoiced_gate(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    const int N = (int)(1.2 * (double)PD_SR);
    const int humEnd = (int)(0.45 * (double)PD_SR);
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eng = pl_poly_engine_create();
    unsigned int seed = 0x2468ace1u;
    double prev = 0.0;
    int i, pos, viol;
    float srcK[64], nnK[64], fac = 1.0f;
    double voicedDiff = 0.0, unvoicedDiff = 0.0;

    /* 0..0.45s: voiced 392 Hz hum (with MIDI G2 = 98 Hz -> factor = 0.25);
     * 0.45..1.2s: unvoiced high-passed HiHat noise. */
    for (i = 0; i < humEnd; ++i) {
        double t = (double)i / (double)PD_SR;
        in[i] = (float)(0.20 * (sin(2.0 * PD_PI * 392.0 * t)
                                + 0.5 * sin(2.0 * PD_PI * 784.0 * t)
                                + 0.3 * sin(2.0 * PD_PI * 1176.0 * t)));
    }
    for (i = humEnd; i < N; ++i) {
        seed = seed * 1664525u + 1013904223u;
        double rnd = (double)(seed >> 9) / 8388608.0 - 1.0;
        double hp = rnd - 0.85 * prev;
        prev = rnd;
        in[i] = (float)(0.08 * hp);
    }

    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    pl_poly_engine_set_formant_model(eng, 1);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_prepare(eng, (double)PD_SR, 1, PD_BLK);
    pl_poly_engine_note_on(eng, 43, 100); /* MIDI G2 = 98 Hz -> factor 0.25 vs G4 */

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D10");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        int voiced = (pos < humEnd) ? 1 : 0;
        pl_poly_engine_set_detected_f0(eng, voiced ? 392.0f : 0.0f, voiced);
        pl_poly_engine_process(eng, pin, pout, 1, PD_BLK);
        if (pos == (int)(0.35 * (double)PD_SR) - ((int)(0.35 * (double)PD_SR) % PD_BLK)) {
            int n = pl_poly_engine_get_formant_diag(eng, srcK, nnK, 64, &fac);
            if (n == 64) {
                double s = 0.0;
                for (i = 0; i < 64; ++i) {
                    double d = (double)nnK[i] - (double)srcK[i];
                    s += d * d;
                }
                voicedDiff = sqrt(s / 64.0);
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        int n = pl_poly_engine_get_formant_diag(eng, srcK, nnK, 64, &fac);
        if (n == 64) {
            double s = 0.0;
            for (i = 0; i < 64; ++i) {
                double d = (double)nnK[i] - (double)srcK[i];
                s += d * d;
            }
            unvoicedDiff = sqrt(s / 64.0);
        }
    }

    {
        char msg[160];
        snprintf(msg, sizeof(msg),
                 "voiced kDiff=%.4f (>0.01) unvoiced kDiff=%.5f (<0.005) fac=%.3f rt=%d",
                 voicedDiff, unvoicedDiff, fac, viol);
        check(all_finite(out, N) && voicedDiff > 0.01 && unvoicedDiff < 0.005 && viol == 0,
              "D10-NN-Unvoiced", msg);
    }

    pl_poly_engine_destroy(&eng);
    free(in);
    free(out);
#else
    printf("  [SKIP] D10-NN-Unvoiced (PL_ENABLE_FORMANT_NN=OFF)\n");
#endif
}

/* D11a (Package D.4): Strong-H2 Vocal Syllable Transitions (False Octave Jump Rejection) */
static void test_d11a_strong_h2_octave_rejection(void)
{
    const int N = PD_SR * 2;
    const int onsetSkip = (int)(0.150 * (double)PD_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    double phase = 0.0, maxF0 = 0.0;
    int i, pos, totalPost = 0, voicedPost = 0, highFrames = 0, viol;
    char msg[160];

    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double f0;
        double swell = 0.5 - 0.5 * cos(2.0 * PD_PI * 2.0 * t);
        double a2 = 0.25 + 0.95 * swell; /* H2 swells up to 12x H1 (F1 resonance) */
        double s;
        if (t < 0.5)      f0 = 250.0;
        else if (t < 1.0) f0 = 250.0 + 40.0 * (t - 0.5) / 0.5;
        else if (t < 1.5) f0 = 290.0 - 70.0 * (t - 1.0) / 0.5;
        else              f0 = 220.0 + 40.0 * (t - 1.5) / 0.5;
        phase += 2.0 * PD_PI * f0 / (double)PD_SR;
        s = 0.10 * sin(phase)
          + a2 * sin(2.0 * phase + 0.3)
          + 0.06 * sin(3.0 * phase + 0.7)
          + 0.04 * sin(4.0 * phase + 1.1);
        in[i] = (float)(0.20 * s);
    }

    pl_pitch_detect_prepare(det, (double)PD_SR);
    pl_pitch_detect_setA4(det, 440.0f);
    pl_pitch_detect_setConfidenceGate(det, 0.70f);
    pl_pitch_detect_setThreshold(det, 0.15f);
    pl_pitch_detect_setMinHz(det, 70.0f);
    pl_pitch_detect_setMaxHz(det, 1200.0f);

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D11a");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        PL_PitchResult res;
        int fp = 0;
        pl_pitch_detect_process(det, in + pos, PD_BLK, &res, &fp);
        res = *pl_pitch_detect_last(det);
        if (pos >= onsetSkip) {
            totalPost++;
            if (res.voiced && res.f0 > 0.0f) {
                voicedPost++;
                if ((double)res.f0 > 400.0) highFrames++;
                if ((double)res.f0 > maxF0) maxF0 = (double)res.f0;
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        double pct = (totalPost > 0) ? (100.0 * (double)voicedPost / (double)totalPost) : 0.0;
        snprintf(msg, sizeof(msg),
                 "voiced=%.2f%% (>=98%%) falseHigh(>400Hz)=%d (==0) maxF0=%.1fHz rt=%d",
                 pct, highFrames, maxF0, viol);
        check(pct >= 98.0 && highFrames == 0 && viol == 0, "D11a", msg);
    }

    pl_pitch_detect_destroy(&det);
    free(in);
}

/* D11b (Package D.4): Rapid True +1 Octave Instrument Leap (No Speed Limit) */
static void test_d11b_true_octave_leap_latency(void)
{
    const int N = PD_SR * 2;
    const int stepSample = PD_SR;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    const double lo440 = 440.0 / pow(2.0, 0.5 / 12.0);
    const double hi440 = 440.0 * pow(2.0, 0.5 / 12.0);
    double lockMs = -1.0;
    int i, h, pos, postTotal = 0, postInBand = 0, viol;
    char msg[160];

    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double f0 = (i < stepSample) ? 220.0 : 440.0;
        double s = 0.0;
        for (h = 1; h <= 8; ++h)
            s += (1.0 / (double)h) * sin(2.0 * PD_PI * (double)h * f0 * t);
        in[i] = (float)(0.15 * s);
    }

    pl_pitch_detect_prepare(det, (double)PD_SR);
    pl_pitch_detect_setA4(det, 440.0f);
    pl_pitch_detect_setConfidenceGate(det, 0.70f);
    pl_pitch_detect_setThreshold(det, 0.15f);
    pl_pitch_detect_setMinHz(det, 70.0f);
    pl_pitch_detect_setMaxHz(det, 1200.0f);

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D11b");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        PL_PitchResult res;
        int fp = 0;
        pl_pitch_detect_process(det, in + pos, PD_BLK, &res, &fp);
        res = *pl_pitch_detect_last(det);
        if (pos >= stepSample) {
            double ms = 1000.0 * (double)(pos + PD_BLK - stepSample) / (double)PD_SR;
            if (res.voiced && (double)res.f0 >= lo440 && (double)res.f0 <= hi440) {
                if (lockMs < 0.0) lockMs = ms;
            }
            if (ms >= 80.0) {
                postTotal++;
                if (res.voiced && (double)res.f0 >= lo440 && (double)res.f0 <= hi440)
                    postInBand++;
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        double postPct = (postTotal > 0) ? (100.0 * (double)postInBand / (double)postTotal) : 0.0;
        snprintf(msg, sizeof(msg),
                 "220->440Hz lockMs=%.1fms (<=80ms) postLock=%.2f%% (>=99%%) rt=%d",
                 lockMs, postPct, viol);
        check(lockMs >= 0.0 && lockMs <= 80.0 && postPct >= 99.0 && viol == 0, "D11b", msg);
    }

    pl_pitch_detect_destroy(&det);
    free(in);
}

/* D12 (Package D.4b): High Pitch-Max Fractional-Lag Downward-Octave Guard (E4 @ 2000 Hz) */
static void test_d12_high_maxhz_fractional_lag_guard(void)
{
    const int N = PD_SR * 2;
    const int onsetSkip = (int)(0.150 * (double)PD_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    double phase = 0.0, minF0 = 1e9, maxF0 = 0.0;
    int i, pos, totalPost = 0, voicedPost = 0, falseLow = 0, viol;
    char msg[160];

    /* Bright vocal E4 (~329.0 Hz, period ~36.5 samples @ 12 kHz, where
     * 2*tau = 73.0 is an exact integer) with F4 harmonic H13 (~4.28 kHz)
     * matching real vocal spectra. At maxHz = 2000 Hz (LPF ~4.4 kHz),
     * fractional-lag error at tau=36/37 previously caused the m=2/3
     * subharmonic verifier to falsely pull E4 down to E3/A2 (618/693 frames)
     * despite zero odd-subharmonic energy. */
    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PD_SR;
        double f0 = 329.0 * exp2(0.15 * sin(2.0 * PD_PI * 5.0 * t) / 12.0);
        double s;
        phase += 2.0 * PD_PI * f0 / (double)PD_SR;
        s = 0.095 * sin(phase)
          + 0.018 * sin(2.0 * phase + 0.3)
          + 0.005 * sin(3.0 * phase + 0.7)
          + 0.045 * sin(13.0 * phase + 1.1);
        in[i] = (float)s;
    }

    pl_pitch_detect_prepare(det, (double)PD_SR);
    pl_pitch_detect_setA4(det, 440.0f);
    pl_pitch_detect_setConfidenceGate(det, 0.70f);
    pl_pitch_detect_setThreshold(det, 0.15f);
    pl_pitch_detect_setMinHz(det, 25.0f);
    pl_pitch_detect_setMaxHz(det, 2000.0f);

    pl_rt_guard_reset();
    pl_rt_guard_enter("package_d D12");
    for (pos = 0; pos + PD_BLK <= N; pos += PD_BLK) {
        PL_PitchResult res;
        int fp = 0;
        pl_pitch_detect_process(det, in + pos, PD_BLK, &res, &fp);
        res = *pl_pitch_detect_last(det);
        if (pos >= onsetSkip) {
            totalPost++;
            if (res.voiced && res.f0 > 0.0f) {
                voicedPost++;
                if ((double)res.f0 < minF0) minF0 = (double)res.f0;
                if ((double)res.f0 > maxF0) maxF0 = (double)res.f0;
                if ((double)res.f0 < 260.0) falseLow++;
            }
        }
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();

    {
        double pct = (totalPost > 0) ? (100.0 * (double)voicedPost / (double)totalPost) : 0.0;
        snprintf(msg, sizeof(msg),
                 "voiced=%.2f%% (>=98%%) falseLow(<260Hz)=%d (==0) range=[%.1f..%.1f]Hz rt=%d",
                 pct, falseLow, minF0, maxF0, viol);
        check(pct >= 98.0 && falseLow == 0 && viol == 0, "D12", msg);
    }

    pl_pitch_detect_destroy(&det);
    free(in);
}

int main(void)
{
    printf("=== Package D Integration Tests (D1..D12) ===\n");
    test_d1_motor_switching_and_alignment();
    test_d2_wsola_formants();
    test_d3_four_octaves_and_retrig();
    test_d4_transient_bypass();
    test_d5_cpu_and_rt();
    test_d6_factor_crossing_smoothness();
    test_d7_melisma_vibrato_continuity();
    test_d8_g4_overtone_stability();
    test_d9_lpc_factor_one_smoothness();
    test_d10_nn_unvoiced_gate();
    test_d11a_strong_h2_octave_rejection();
    test_d11b_true_octave_leap_latency();
    test_d12_high_maxhz_fractional_lag_guard();
    printf("=== Result: %d failures ===\n", g_fail);
    return g_fail ? 1 : 0;
}
