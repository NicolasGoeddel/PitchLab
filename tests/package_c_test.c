/*
 * PitchLab - Package C Regression Tests (C1..C6)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * Covers:
 *   C1 NN Formant Wiring Direction (shared & unshared, factor clamp [0.25, 4.0])
 *   C2 LPC Cold-Start Non-Clipping & Delay-Aligned Level Stability
 *   C3 LPC Long-History (96 kHz / 80 ms PSYNC) & Down-Pitch formantShift < 1.0
 *   C4 PSOLA & PSYNC 0-Sample Dry/Wet Impulse Alignment
 *   C5 MIDI Note-On Clean Re-Triggering, Voice-Stealing & Zero Stale Leakage
 *   C6 +4-Octave Pitching (factor = 16.0) Across All 3 Engines + RT-Guard
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_lpc.h"
#include "pl_psola.h"
#include "pl_psync.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"
#endif

#define PC_SR    ( 48000 )
#define PC_BLK   ( 128 )
#define PC_PI    ( 3.14159265358979323846 )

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

static void synth_formant_tone(float* dst, int n, double sr, double f0,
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
            dst[i] += (float)(w * sin(2.0 * PC_PI * fh * (double)i / sr + ph));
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
        double w = 0.5 - 0.5 * cos(2.0 * PC_PI * (double)i / (double)(cnt - 1));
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
        double w = 0.5 - 0.5 * cos(2.0 * PC_PI * (double)i / (double)(cnt - 1));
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
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* ========================================================================= */
/* C1: NN Formant Wiring Direction                                           */
/* ========================================================================= */
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
static void step_up_k(const float* k, int order, double* aOut)
{
    double cur[PL_LPC_ORDER + 1];
    int i, j;
    for (i = 0; i <= order; ++i) cur[i] = 0.0;
    cur[0] = 1.0;
    for (i = 1; i <= order; ++i) {
        double next[PL_LPC_ORDER + 1];
        double ki = (double)k[i - 1];
        for (j = 0; j <= order; ++j) next[j] = cur[j];
        next[i] = ki;
        for (j = 1; j < i; ++j) next[j] = cur[j] - ki * cur[i - j];
        memcpy(cur, next, sizeof(double) * (size_t)(order + 1));
    }
    memcpy(aOut, cur, sizeof(double) * (size_t)(order + 1));
}

static double eval_A_mag(const double* a, int order, double hz, double sr)
{
    double w = 2.0 * PC_PI * hz / sr;
    double re = 1.0, im = 0.0;
    int k;
    for (k = 1; k <= order; ++k) {
        re -= a[k] * cos((double)k * w);
        im += a[k] * sin((double)k * w);
    }
    return sqrt(re * re + im * im);
}

static double pearson_r(const double* a, const double* b, int n)
{
    double ma = 0.0, mb = 0.0, num = 0.0, da = 0.0, db = 0.0;
    int i;
    for (i = 0; i < n; ++i) { ma += a[i]; mb += b[i]; }
    ma /= n; mb /= n;
    for (i = 0; i < n; ++i) {
        double xa = a[i] - ma, xb = b[i] - mb;
        num += xa * xb; da += xa * xa; db += xb * xb;
    }
    return (da > 1e-12 && db > 1e-12) ? (num / sqrt(da * db)) : 0.0;
}

static void lpc_env_of_signal(const float* x, int from, int to,
                              const double* freqs, int nf, double* outDb)
{
    PL_LpcShared* ls = pl_lpc_shared_create(1, PC_SR, PC_BLK);
    double ok[64], oa[PL_LPC_ORDER + 1];
    float okf[64];
    double preA = pl_lpc_preemphasis_alpha((double)PC_SR);
    int pos, i;
    for (pos = from; pos + PC_BLK <= to; pos += PC_BLK) {
        const float* pin[1] = { x + pos };
        pl_lpc_shared_process(ls, pin, 1, PC_BLK);
    }
    memset(ok, 0, sizeof(ok));
    if (pl_lpc_shared_debug_k(ls, ok, 64) == 64) {
        for (i = 0; i < 64; ++i) okf[i] = (float)ok[i];
        step_up_k(okf, 64, oa);
        for (i = 0; i < nf; ++i) {
            double w = 2.0 * PC_PI * freqs[i] / (double)PC_SR;
            double de = sqrt(1.0 + preA * preA - 2.0 * preA * cos(w));
            outDb[i] = -20.0 * log10(eval_A_mag(oa, 64, freqs[i], (double)PC_SR) * de + 1e-9);
        }
    } else {
        for (i = 0; i < nf; ++i) outDb[i] = 0.0;
    }
    pl_lpc_shared_destroy(&ls);
}

static void test_c1_nn_wiring(void)
{
    const int N = 2 * PC_SR;
    float* sig = (float*)calloc((size_t)N, sizeof(float));
    float* outPres = (float*)calloc((size_t)N, sizeof(float));
    float* outNn = (float*)calloc((size_t)N, sizeof(float));
    double freqs[200], envPres[200], envNn[200], srcEnv[200], nnEnv[200];
    double dOut[200], dTgt[200], dInv[200];
    float srcK[64], nnK[64];
    double preA = pl_lpc_preemphasis_alpha((double)PC_SR);
    int gotSrc = 0, gotNn = 0, i, pos, lat = 0;

    synth_formant_tone(sig, N, PC_SR, 150.0, 730.0, 1090.0, 2440.0, 0.3);
    for (i = 0; i < 200; ++i)
        freqs[i] = 250.0 + (4500.0 - 250.0) * (double)i / 199.0;

    /* Shared mode via PL_PolyEngine (PSOLA, +12 st) */
    for (int m = 0; m < 2; ++m) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        float* dst = (m == 0) ? outPres : outNn;
        pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSOLA);
        pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
        if (m == 1)
            pl_poly_engine_set_formant_model(eng, 1);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);
        pl_poly_engine_hold_note(eng, 81);
        lat = pl_poly_engine_get_latency(eng);
        for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
            const float* pin[1] = { sig + pos };
            float* pout[1] = { dst + pos };
            pl_poly_engine_set_detected_f0(eng, 150.0f, 1);
            pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
        }
        if (m == 1) {
            float fac = 1.0f; long long tm = 0; int act = 0;
            gotSrc = pl_poly_engine_get_formant_src_diag(eng, srcK, 64, &fac, &tm, &act);
            gotNn = pl_poly_engine_compute_formant_nn_diag(eng, srcK, gotSrc, 2.0f, tm, act, nnK, 64);
        }
        pl_poly_engine_destroy(&eng);
    }

    lpc_env_of_signal(outPres, N / 2 + lat, N, freqs, 200, envPres);
    lpc_env_of_signal(outNn,   N / 2 + lat, N, freqs, 200, envNn);

    if (gotSrc == 64 && gotNn == 64) {
        double aSrc[PL_LPC_ORDER + 1], aNn[PL_LPC_ORDER + 1];
        double rDelta, rInv, rEnvNn, rEnvInv;
        double invEnv[200];
        step_up_k(srcK, 64, aSrc);
        step_up_k(nnK, 64, aNn);
        for (i = 0; i < 200; ++i) {
            double w = 2.0 * PC_PI * freqs[i] / (double)PC_SR;
            double de = sqrt(1.0 + preA * preA - 2.0 * preA * cos(w));
            double mSrc = eval_A_mag(aSrc, 64, freqs[i], (double)PC_SR);
            double mNn  = eval_A_mag(aNn, 64, freqs[i], (double)PC_SR);
            srcEnv[i] = -20.0 * log10(mSrc * de + 1e-9);
            nnEnv[i]  = -20.0 * log10(mNn  * de + 1e-9);
            invEnv[i] =  20.0 * log10((mNn + 1e-9) / (mSrc * de + 1e-9));
            dOut[i] = envNn[i] - envPres[i];
            dTgt[i] = nnEnv[i] - srcEnv[i];
            dInv[i] = -dTgt[i];
        }
        rDelta = pearson_r(dOut, dTgt, 200);
        rInv   = pearson_r(dOut, dInv, 200);
        rEnvNn  = pearson_r(envNn, nnEnv, 200);
        rEnvInv = pearson_r(envNn, invEnv, 200);
        {
            char d[200];
            snprintf(d, sizeof(d),
                     "shared: r(1/A_nn)=%.3f vs r(inv)=%.3f, delta r=%.3f vs inv=%.3f",
                     rEnvNn, rEnvInv, rDelta, rInv);
            check(rEnvNn > rEnvInv && rDelta > 0.3 && rDelta > rInv, "C1a", d);
        }
    } else {
        check(0, "C1a", "diag src/nn k missing");
    }

    /* Unshared mode via standalone PL_Lpc: NN must NOT cancel itself out */
    {
        float* u0 = (float*)calloc((size_t)N, sizeof(float));
        float* u1 = (float*)calloc((size_t)N, sizeof(float));
        double diff = 0.0, ref = 0.0, diffDb;
        for (int mode = 0; mode < 2; ++mode) {
            PL_Lpc* lpc = pl_lpc_create(1, PC_SR, PC_BLK);
            PL_PsolaVoice* ps = pl_psola_voice_create(1, PC_SR, PC_BLK);
            float* dst = (mode == 0) ? u0 : u1;
            pl_lpc_set_delay(lpc, pl_psola_voice_latency(ps));
            pl_lpc_set_factor(lpc, 2.0);
            pl_lpc_set_nn_enabled(lpc, mode);
            pl_psola_voice_reset_factor(ps, 2.0f);
            pl_psola_voice_set_factor(ps, 2.0f);
            pl_psola_voice_set_period(ps, (float)(PC_SR / 150.0));
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                float res[PC_BLK], po[PC_BLK];
                const float* pin[1] = { sig + pos };
                float* pr[1] = { res };
                const float* ppin[1] = { res };
                float* ppout[1] = { po };
                const float* synIn[1] = { po };
                float* pout[1] = { dst + pos };
                pl_lpc_analyze(lpc, pin, pr, 1, PC_BLK);
                pl_psola_voice_process(ps, ppin, ppout, 1, PC_BLK);
                pl_lpc_synthesize(lpc, synIn, pout, 1, PC_BLK);
            }
            pl_psola_voice_destroy(&ps);
            pl_lpc_destroy(&lpc);
        }
        for (i = N / 2; i < N; ++i) {
            double d = (double)u1[i] - (double)u0[i];
            diff += d * d;
            ref += (double)u0[i] * (double)u0[i];
        }
        diffDb = 10.0 * log10((diff + 1e-30) / (ref + 1e-30));
        {
            char d[160];
            snprintf(d, sizeof(d), "unshared NN vs PRESERVE diff=%.1f dB (want > -25 dB)", diffDb);
            check(diffDb > -25.0, "C1b", d);
        }
        free(u0); free(u1);
    }

    /* Factor clamp [0.25, 4.0] in pl_formant_nn_predict */
    {
        PL_FormantNN nn4, nn16, nn025, nn01;
        float out4[PL_FNN_K_COUNT], out16[PL_FNN_K_COUNT];
        float out025[PL_FNN_K_COUNT], out01[PL_FNN_K_COUNT];
        float k64[PL_FNN_K_COUNT];
        for (i = 0; i < PL_FNN_K_COUNT; ++i) k64[i] = (float)srcK[i];
        pl_formant_nn_init(&nn4, PC_SR, PL_FNN_SMOOTH_MS);
        pl_formant_nn_init(&nn16, PC_SR, PL_FNN_SMOOTH_MS);
        pl_formant_nn_init(&nn025, PC_SR, PL_FNN_SMOOTH_MS);
        pl_formant_nn_init(&nn01, PC_SR, PL_FNN_SMOOTH_MS);
        pl_formant_nn_predict(&nn4, k64, 4.0f, 128, out4);
        pl_formant_nn_predict(&nn16, k64, 16.0f, 128, out16);
        pl_formant_nn_predict(&nn025, k64, 0.25f, 128, out025);
        pl_formant_nn_predict(&nn01, k64, 0.1f, 128, out01);
        check(all_finite(out16, PL_FNN_K_COUNT)
              && memcmp(out4, out16, sizeof(out4)) == 0
              && memcmp(out025, out01, sizeof(out025)) == 0,
              "C1c", "pl_formant_nn_predict clamps factor to [0.25, 4.0]");
    }

    free(sig); free(outPres); free(outNn);
}
#else
static void test_c1_nn_wiring(void)
{
    printf("  [SKIP] C1   PL_ENABLE_FORMANT_NN=OFF (executed in make testnn)\n");
}
#endif

/* ========================================================================= */
/* C2: LPC Cold-Start Non-Clipping & Delay-Aligned Level Stability           */
/* ========================================================================= */
static void test_c2_coldstart(void)
{
    /* 500ms silence -> 400ms 110Hz burst -> 300ms silence -> 400ms burst */
    const int N = (int)(1.6 * PC_SR);
    const int b1A = (int)(0.5 * PC_SR), b1B = (int)(0.9 * PC_SR);
    const int b2A = (int)(1.2 * PC_SR), b2B = (int)(1.6 * PC_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int motors[2] = { PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
    const char* mnames[2] = { "PSOLA", "PSYNC" };
    int m, i, pos;

    synth_formant_tone(in + b1A, b1B - b1A, PC_SR, 110.0, 700.0, 1200.0, 2500.0, 0.5);
    synth_formant_tone(in + b2A, b2B - b2A, PC_SR, 110.0, 700.0, 1200.0, 2500.0, 0.5);

    for (m = 0; m < 2; ++m) {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock b;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0, lat;
        double pk = 0.0, mj = 0.0, rmsIn, rmsOut, ratioDb;

        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        b.value[PL_PARAM_ENGINE_MOTOR] = (float)motors[m];
        b.value[PL_PARAM_PITCH_SEMITONES] = 12.0f;
        b.value[PL_PARAM_DRY_WET] = 100.0f;
        b.value[PL_PARAM_FORMANT_MODE] = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        b.value[PL_PARAM_PSYNC_WINDOW_MS] = 40.0f;
        b.value[PL_PARAM_PITCH_MIN_HZ] = 25.0f;
        b.value[PL_PARAM_GLIDE_MS] = 0.0f;

        pl_instance_prepare(inst, PC_SR, PC_BLK, 1, 1, &b);
        pl_instance_set_motor(inst, motors[m]);
        pl_instance_set_formant_mode(inst, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
        pl_instance_service(inst);
        lat = pl_instance_latency(inst);

        for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, PC_BLK, NULL, 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_instance_service(inst);
        }

        for (i = 0; i < N; ++i) {
            double a = fabs((double)out[i]);
            if (a > pk) pk = a;
            if (i > 0) {
                double j = fabs((double)out[i] - (double)out[i - 1]);
                if (j > mj) mj = j;
            }
        }
        rmsIn = rms_slice(in, b2A + (int)(0.1 * PC_SR), b2B - 1024);
        rmsOut = rms_slice(out, b2A + lat + (int)(0.1 * PC_SR), N);
        ratioDb = 20.0 * log10((rmsOut + 1e-12) / (rmsIn + 1e-12));
        {
            char id[16], d[160];
            snprintf(id, sizeof(id), "C2-%s", mnames[m]);
            snprintf(d, sizeof(d), "peak=%.3f (<0.92) maxJump=%.3f (<0.45) rms=%.2fdB (+-3dB)",
                     pk, mj, ratioDb);
            check(all_finite(out, N) && pk < 0.92 && mj < 0.45 && fabs(ratioDb) <= 3.0, id, d);
        }
        pl_instance_destroy(&inst);
    }
    free(in); free(out);
}

/* ========================================================================= */
/* C3: Long-History (96 kHz / 80 ms PSYNC) & Down-Pitch formantShift         */
/* ========================================================================= */
static void test_c3_history_and_downshift(void)
{
    /* C3a: 96 kHz, 80 ms PSYNC + PRESERVE */
    {
        const int sr96 = 96000;
        const int N = 2 * sr96;
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* outI = (float*)calloc((size_t)N, sizeof(float));
        float* outP = (float*)calloc((size_t)N, sizeof(float));
        int pos, lat = 0, i, k;
        double rIgn, rPres;

        for (i = 0; i < N; ++i) {
            const double t = (double)i / (double)sr96;
            double v = 0.0;
            for (k = 1; k <= 30; ++k) {
                const double fk = 110.0 * (double)k;
                double amp = 1.0 / (1.0 + pow((fk - 1040.0) / 220.0, 2.0));
                amp /= sqrt((double)k);
                v += amp * sin(2.0 * PC_PI * fk * t);
            }
            in[i] = (float)(0.20 * v);
        }
        for (int m = 0; m < 2; ++m) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            float* dst = (m == 0) ? outI : outP;
            pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSYNC);
            pl_poly_engine_set_psync_window_ms(eng, 80);
            pl_poly_engine_set_formant_mode(eng, m);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
            pl_poly_engine_prepare(eng, (double)sr96, 1, PC_BLK);
            pl_poly_engine_hold_note(eng, 81);
            lat = pl_poly_engine_get_latency(eng);
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { dst + pos };
                pl_poly_engine_set_detected_f0(eng, 110.0f, 1);
                pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
            }
            pl_poly_engine_destroy(&eng);
        }
        rIgn = band_energy_db(outI, N / 2, N / 2, (double)sr96, 800.0, 1400.0)
             - band_energy_db(outI, N / 2, N / 2, (double)sr96, 1700.0, 2600.0);
        rPres = band_energy_db(outP, N / 2, N / 2, (double)sr96, 800.0, 1400.0)
              - band_energy_db(outP, N / 2, N / 2, (double)sr96, 1700.0, 2600.0);
        {
            char d[160];
            snprintf(d, sizeof(d), "96kHz/80ms lat=%d, ratio IGN=%.1fdB PRES=%.1fdB", lat, rIgn, rPres);
            check(all_finite(outP, N) && lat > 8000 && rPres > 3.0 && rPres > rIgn + 4.0, "C3a", d);
        }
        free(in); free(outI); free(outP);
    }

    /* C3b: Down-pitch -12 st (factor = 0.5), formantShift = 1.0 vs 0.0 */
    {
        const int N = 2 * PC_SR;
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out1 = (float*)calloc((size_t)N, sizeof(float));
        float* out0 = (float*)calloc((size_t)N, sizeof(float));
        int pos;
        double eLo1, eLo0, eHi1, eHi0, shiftDb;

        synth_formant_tone(in, N, (double)PC_SR, 220.0, 1040.0, 2500.0, 0.0, 0.3);
        for (int s = 0; s < 2; ++s) {
            PL_Instance* inst = pl_instance_create();
            PL_ParamBlock b;
            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            int no = 0;
            float* dst = (s == 0) ? out1 : out0;
            block_defaults(&b);
            b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
            b.value[PL_PARAM_ENGINE_MOTOR] = 1.0f;
            b.value[PL_PARAM_PITCH_SEMITONES] = -12.0f;
            b.value[PL_PARAM_DRY_WET] = 100.0f;
            b.value[PL_PARAM_FORMANT_MODE] = 1.0f;
            b.value[PL_PARAM_FORMANT_SHIFT] = (s == 0) ? 100.0f : 0.0f;
            b.value[PL_PARAM_GLIDE_MS] = 0.0f;
            pl_instance_prepare(inst, PC_SR, PC_BLK, 2, 2, &b);
            pl_instance_set_motor(inst, 1);
            pl_instance_set_formant_mode(inst, 1);
            pl_instance_set_formant_shift(inst, (s == 0) ? 1.0 : 0.0);
            pl_instance_service(inst);
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[2] = { in + pos, in + pos };
                float dummyR[PC_BLK];
                float* pout[2] = { dst + pos, dummyR };
                pl_instance_begin_block(inst, &b);
                pl_instance_process(inst, pin, pout, 2, 2, PC_BLK, NULL, 0,
                                    oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
                pl_instance_service(inst);
            }
            pl_instance_destroy(&inst);
        }
        eLo1 = band_energy_db(out1, N / 2, N / 2, PC_SR, 380.0, 700.0);
        eHi1 = band_energy_db(out1, N / 2, N / 2, PC_SR, 850.0, 1250.0);
        eLo0 = band_energy_db(out0, N / 2, N / 2, PC_SR, 380.0, 700.0);
        eHi0 = band_energy_db(out0, N / 2, N / 2, PC_SR, 850.0, 1250.0);
        shiftDb = (eLo0 - eHi0) - (eLo1 - eHi1);
        {
            char d[180];
            snprintf(d, sizeof(d), "down-pitch -12st Lo-Hi: shift=1.0 %+.1fdB -> shift=0.0 %+.1fdB (delta %+.1fdB)",
                     eLo1 - eHi1, eLo0 - eHi0, shiftDb);
            check(all_finite(out0, N) && shiftDb > 3.0, "C3b", d);
        }
        free(in); free(out1); free(out0);
    }
}

/* ========================================================================= */
/* C4: PSOLA & PSYNC 0-Sample Dry/Wet Impulse Alignment                      */
/* ========================================================================= */
static void test_c4_dry_wet_alignment(void)
{
    int motors[2] = { PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
    const char* mnames[2] = { "PSOLA", "PSYNC" };
    int m;

    for (m = 0; m < 2; ++m) {
        int peaks[2] = { -1, -1 };
        int repLat = 0, dw;
        for (dw = 0; dw < 2; ++dw) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            const int N = 16384;
            const int impIdx = 4096;
            float* in = (float*)calloc((size_t)N, sizeof(float));
            float* out = (float*)calloc((size_t)N, sizeof(float));
            int pos, i, bestIdx = -1;
            double bestVal = 0.0;

            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_psync_window_ms(eng, 100);
            pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, (float)dw);
            pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
            pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);
            pl_poly_engine_hold_note(eng, 69);
            repLat = pl_poly_engine_get_latency(eng);

            in[impIdx] = 0.5f;
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
            }
            for (i = impIdx; i < N; ++i) {
                double a = fabs((double)out[i]);
                if (a > bestVal) { bestVal = a; bestIdx = i; }
            }
            peaks[dw] = bestIdx - impIdx;
            free(in); free(out);
            pl_poly_engine_destroy(&eng);
        }
        {
            char id[16], d[140];
            snprintf(id, sizeof(id), "C4-%s", mnames[m]);
            snprintf(d, sizeof(d), "reported=%d dryPeak=%d wetPeak=%d diff=%d",
                     repLat, peaks[0], peaks[1], peaks[1] - peaks[0]);
            check(peaks[0] == repLat && abs(peaks[1] - peaks[0]) <= 1, id, d);
        }
    }
}

/* ========================================================================= */
/* C5: MIDI Note-On Clean Re-Triggering & Voice-Stealing (Zero Stale Leak)   */
/* ========================================================================= */
static void test_c5_midi_retrigger(void)
{
    int motors[3] = { PL_VOICE_MOTOR_VOCODER, PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
    const char* mnames[3] = { "Vocoder", "PSOLA", "PSYNC" };
    int m, fm;

    /* 5a: Muted-input retrigger (loud 110Hz -> mute + Note-Off -> 30ms later Note-On) */
    for (m = 0; m < 3; ++m) {
        int maxFm = (m == 0) ? 0 : 1;
        for (fm = 0; fm <= maxFm; ++fm) {
            const int N = PC_SR;
            const int muteAt = 14336;
            const int retrigAt = 15872;
            float* in = (float*)calloc((size_t)N, sizeof(float));
            float* out = (float*)calloc((size_t)N, sizeof(float));
            PL_PolyEngine* eng = pl_poly_engine_create();
            int i, pos, lat;
            double leak = 0.0;

            synth_formant_tone(in, muteAt, PC_SR, 110.0, 700.0, 1200.0, 2500.0, 0.5);
            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_fft_size(eng, 1024, 4);
            pl_poly_engine_set_psync_window_ms(eng, 40);
            pl_poly_engine_set_formant_mode(eng, fm);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);
            lat = pl_poly_engine_get_latency(eng);

            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                pl_poly_engine_set_detected_f0(eng, 110.0f, pos < muteAt);
                if (pos == 0) pl_poly_engine_note_on(eng, 81, 100);
                if (pos == muteAt) pl_poly_engine_note_off(eng, 81);
                if (pos == retrigAt) pl_poly_engine_note_on(eng, 76, 100);
                pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
            }
            for (i = retrigAt + lat; i < retrigAt + lat + (int)(0.100 * PC_SR) && i < N; ++i) {
                double a = fabs((double)out[i]);
                if (a > leak) leak = a;
            }
            {
                char id[24], d[120];
                snprintf(id, sizeof(id), "C5a-%s%s", mnames[m], fm ? "-LPC" : "");
                snprintf(d, sizeof(d), "muted-retrig staleLeak=%.3e (<1e-4)", leak);
                check(leak < 1.0e-4, id, d);
            }
            pl_poly_engine_destroy(&eng);
            free(in); free(out);
        }
    }

    /* 5b: Continuous 55 Hz bass across 6 Note-On/Off cycles + 1-voice stealing */
    {
        const int N = (int)(2.6 * PC_SR);
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));
        int notes[6] = { 60, 67, 62, 69, 64, 71 };
        int evPos[6];
        int k;

        synth_formant_tone(in, N, PC_SR, 55.0, 500.0, 1100.0, 0.0, 0.35);
        for (k = 0; k < 6; ++k) evPos[k] = (int)(0.20 * PC_SR) + k * (int)(0.38 * PC_SR);

        for (m = 0; m < 3; ++m) {
            for (int steal = 0; steal <= (m > 0 ? 1 : 0); ++steal) {
                PL_PolyEngine* eng = pl_poly_engine_create();
                int pos, lat;
                double worstJump = 0.0, worstRatio = 0.0;

                pl_poly_engine_set_motor(eng, motors[m]);
                pl_poly_engine_set_fft_size(eng, 1024, 4);
                pl_poly_engine_set_psync_window_ms(eng, 40);
                pl_poly_engine_set_formant_mode(eng, m > 0 ? 1 : 0);
                pl_poly_engine_set_max_voices(eng, steal ? 1 : 4);
                pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
                pl_poly_engine_set_pitch_snap(eng, 0.0f);
                pl_poly_engine_set_glide_ms(eng, 0.0f);
                pl_poly_engine_set_dry_wet(eng, 1.0f);
                pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);
                lat = pl_poly_engine_get_latency(eng);

                for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                    const float* pin[1] = { in + pos };
                    float* pout[1] = { out + pos };
                    pl_poly_engine_set_detected_f0(eng, 55.0f, 1);
                    for (k = 0; k < 6; ++k) {
                        if (pos <= evPos[k] && evPos[k] < pos + PC_BLK)
                            pl_poly_engine_note_on(eng, notes[k], 100);
                        if (!steal) {
                            int offAt = evPos[k] + (int)(0.24 * PC_SR);
                            if (pos <= offAt && offAt < pos + PC_BLK)
                                pl_poly_engine_note_off(eng, notes[k]);
                        }
                    }
                    pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
                }

                for (k = 0; k < 6; ++k) {
                    int a = evPos[k] + lat;
                    int b = a + (int)(0.025 * PC_SR);
                    int sA = evPos[k] + lat + (int)(0.050 * PC_SR);
                    int sB = evPos[k] + lat + (int)(0.200 * PC_SR);
                    double onsetPk = 0.0, steadyPk = 0.0, onsetJ = 0.0;
                    int i;
                    if (sB >= N) continue;
                    for (i = a; i < b; ++i) {
                        double v = fabs((double)out[i]);
                        if (v > onsetPk) onsetPk = v;
                        if (i > 0) {
                            double dj = fabs((double)out[i] - (double)out[i - 1]);
                            if (dj > onsetJ) onsetJ = dj;
                        }
                    }
                    for (i = sA; i < sB; ++i) {
                        double v = fabs((double)out[i]);
                        if (v > steadyPk) steadyPk = v;
                    }
                    if (onsetJ > worstJump) worstJump = onsetJ;
                    if (steadyPk > 1e-4) {
                        double r = onsetPk / steadyPk;
                        if (r > worstRatio) worstRatio = r;
                    }
                }
                {
                    char id[28], d[140];
                    snprintf(id, sizeof(id), "C5b-%s-%s", mnames[m], steal ? "STEAL" : "RETRIG");
                    snprintf(d, sizeof(d), "onsetMaxJump=%.3f (<0.35) onsetPk/steadyPk=%.2f (<2.0)",
                             worstJump, worstRatio);
                    check(all_finite(out, N) && worstJump < 0.35 && worstRatio < 2.0, id, d);
                }
                pl_poly_engine_destroy(&eng);
            }
        }
        free(in); free(out);
    }
}

/* ========================================================================= */
/* C6: +4-Octave Pitching (factor = 16.0) Across All 3 Engines + RT-Guard    */
/* ========================================================================= */
static void test_c6_four_octaves_and_rt(void)
{
    const int N = 2 * PC_SR;
    float* inB0 = (float*)calloc((size_t)N, sizeof(float));
    float* inBb2 = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int motors[3] = { PL_VOICE_MOTOR_VOCODER, PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
    const char* mnames[3] = { "Vocoder", "PSOLA", "PSYNC" };
    const double f0B0 = 30.8677;   /* B0  -> MIDI 71 = B4 (493.88 Hz, factor = 16.0) */
    const double tgtB4 = 493.8833;
    const double f0Bb2 = 116.5409; /* A#2 -> MIDI 94 = A#6 (1864.66 Hz, factor = 16.0; aligns FFT bins) */
    const double tgtBb6 = 1864.6550;
    int i, h, m;

    for (h = 1; h <= 16; ++h) {
        for (i = 0; i < N; ++i) {
            double ph = 2.0 * PC_PI * (double)i / (double)PC_SR;
            double a = 0.15 / sqrt((double)h);
            inB0[i]  += (float)(a * sin(ph * f0B0 * h));
            if (h <= 6)
                inBb2[i] += (float)(a * sin(ph * f0Bb2 * h));
        }
    }

    pl_rt_guard_reset();

    for (m = 0; m < 3; ++m) {
        int maxFm = (m == 0) ? 0 : 1;
        /* PSOLA handles 30.87 Hz B0 directly; FFT-based engines hit exact +4 oct on 116.54 Hz A#2 */
        const float* srcSig = (m == 1) ? inB0 : inBb2;
        const double f0In   = (m == 1) ? f0B0 : f0Bb2;
        const int    midi   = (m == 1) ? 71 : 94;
        const double tgtHz  = (m == 1) ? tgtB4 : tgtBb6;
        const double fHi    = (m == 1) ? 1200.0 : 3000.0;
        int fm;
        for (fm = 0; fm <= maxFm; ++fm) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            int pos, lat;
            double domHz, errPct, sf;

            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_fft_size(eng, 8192, 4);
            pl_poly_engine_set_psync_window_ms(eng, 100);
            pl_poly_engine_set_formant_mode(eng, fm);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
            pl_poly_engine_set_pitch_snap(eng, 0.0f);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);

            pl_rt_guard_enter("package_c C6");
            pl_poly_engine_note_on(eng, midi, 100);
            lat = pl_poly_engine_get_latency(eng);
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[1] = { srcSig + pos };
                float* pout[1] = { out + pos };
                pl_poly_engine_set_detected_f0(eng, (float)f0In, 1);
                pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
            }
            pl_rt_guard_exit();

            sf = (double)pl_poly_engine_voice_smoothed_factor(eng, 0);
            domHz = dominant_freq_hz(out, N / 2 + lat, N - (N / 2 + lat), PC_SR, 80.0, fHi);
            errPct = fabs(domHz - tgtHz) * 100.0 / tgtHz;
            {
                char id[24], d[160];
                snprintf(id, sizeof(id), "C6-%s%s", mnames[m], fm ? "-LPC" : "");
                snprintf(d, sizeof(d), "MIDI %d (+4 oct, fac=%.2f): dom=%.1fHz vs %.1fHz (err=%.2f%% <=3%%)",
                         midi, sf, domHz, tgtHz, errPct);
                check(all_finite(out, N) && sf >= 15.9 && errPct <= 3.0, id, d);
            }
            pl_poly_engine_destroy(&eng);
        }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
        if (m > 0) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            int pos, lat;
            double domHz, errPct, sf;
            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_psync_window_ms(eng, 100);
            pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
            pl_poly_engine_set_formant_model(eng, 1);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
            pl_poly_engine_set_pitch_snap(eng, 0.0f);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);

            pl_rt_guard_enter("package_c C6 NN");
            pl_poly_engine_note_on(eng, midi, 100);
            lat = pl_poly_engine_get_latency(eng);
            for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
                const float* pin[1] = { srcSig + pos };
                float* pout[1] = { out + pos };
                pl_poly_engine_set_detected_f0(eng, (float)f0In, 1);
                pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
            }
            pl_rt_guard_exit();

            sf = (double)pl_poly_engine_voice_smoothed_factor(eng, 0);
            domHz = dominant_freq_hz(out, N / 2 + lat, N - (N / 2 + lat), PC_SR, 80.0, fHi);
            errPct = fabs(domHz - tgtHz) * 100.0 / tgtHz;
            {
                char id[24], d[160];
                snprintf(id, sizeof(id), "C6-%s-NN", mnames[m]);
                snprintf(d, sizeof(d), "MIDI %d NN (fac=%.2f): dom=%.1fHz vs %.1fHz (err=%.2f%% <=3%%)",
                         midi, sf, domHz, tgtHz, errPct);
                check(all_finite(out, N) && sf >= 15.9 && errPct <= 3.0, id, d);
            }
            pl_poly_engine_destroy(&eng);
        }
#endif
    }

    if (pl_rt_guard_mechanism_available()) {
        check(pl_rt_guard_violation_count() == 0, "C6-RT", "0 allocations/locks in audio path");
    } else {
        printf("  [SKIP] C6-RT (RT-Guard inactive in this build)\n");
    }

    free(inB0); free(inBb2); free(out);
}

/* ========================================================================= */
/* C7 (Package C.1): Delay-Aligned, Pause-Frozen AUTO_AGC (No Staccato Dip)  */
/* ========================================================================= */
static void test_c7_auto_agc_staccato(void)
{
    const int N = (int)(2.4 * PC_SR);
    const int starts[3] = { (int)(0.20 * PC_SR), (int)(1.00 * PC_SR), (int)(1.75 * PC_SR) };
    const int bLen = (int)(0.25 * PC_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int motors[2] = { PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
    const char* mnames[2] = { "PSOLA", "PSYNC" };
    int b, i, m;

    /* 3 voiced staccato bursts separated by 500-550 ms silence pauses */
    for (b = 0; b < 3; ++b) {
        int s0 = starts[b];
        float* tmp = (float*)calloc((size_t)bLen, sizeof(float));
        synth_formant_tone(tmp, bLen, PC_SR, 150.0, 730.0, 1150.0, 0.0, 0.30);
        for (i = 0; i < bLen && s0 + i < N; ++i) {
            double env = 1.0;
            if (i < 144) env = (double)i / 144.0;
            if (i > bLen - 240) env = (double)(bLen - i) / 240.0;
            in[s0 + i] = (float)(env * tmp[i]);
        }
        free(tmp);
    }

    for (m = 0; m < 2; ++m) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        int pos, lat;
        double attDb, stdDb, dropDb;

        pl_poly_engine_set_motor(eng, motors[m]);
        pl_poly_engine_set_psync_window_ms(eng, 40);
        pl_poly_engine_set_mix_mode(eng, PL_MIX_AUTO_AGC);
        pl_poly_engine_set_formant_mode(eng, 0);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_fixed_reference_note(eng, 69);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_prepare(eng, PC_SR, 1, PC_BLK);
        pl_poly_engine_note_on(eng, 69 + 7, 100);
        lat = pl_poly_engine_get_latency(eng);

        pl_rt_guard_reset();
        pl_rt_guard_enter("C7 AUTO_AGC");
        for (pos = 0; pos + PC_BLK <= N; pos += PC_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            int voiced = (rms_slice(in, pos, pos + PC_BLK) > 1e-3) ? 1 : 0;
            pl_poly_engine_set_detected_f0(eng, 150.0f, voiced);
            pl_poly_engine_process(eng, pin, pout, 1, PC_BLK);
        }
        pl_rt_guard_exit();

        /* Burst 3 attack (10..50 ms) vs steady (150..220 ms) must not dip > 3 dB */
        {
            int s3 = starts[2] + lat;
            double inR  = rms_slice(in, starts[2] + 480, starts[2] + 2400);
            double attR = rms_slice(out, s3 + 480, s3 + 2400);
            double stdR = rms_slice(out, s3 + 7200, s3 + 10560);
            attDb  = 20.0 * log10((attR + 1e-12) / (inR + 1e-12));
            stdDb  = 20.0 * log10((stdR + 1e-12) / (inR + 1e-12));
            dropDb = stdDb - attDb; /* positive => slow swell/fade-in */
            {
                char id[28], d[160];
                snprintf(id, sizeof(id), "C7-%s-AUTO_AGC", mnames[m]);
                snprintf(d, sizeof(d), "B3 att=%+.2fdB std=%+.2fdB swell=%+.2fdB (<=3.0dB) rt=%d",
                         attDb, stdDb, dropDb, pl_rt_guard_violation_count());
                check(all_finite(out, N) && fabs(attDb) <= 4.0 && dropDb <= 3.0
                      && (!pl_rt_guard_mechanism_available()
                          || pl_rt_guard_violation_count() == 0), id, d);
            }
        }
        pl_poly_engine_destroy(&eng);
    }

    free(in); free(out);
}

int main(void)
{
    printf("PitchLab Package C Regression Tests (C1-C7)\n\n");
    test_c1_nn_wiring();
    test_c2_coldstart();
    test_c3_history_and_downshift();
    test_c4_dry_wet_alignment();
    test_c5_midi_retrigger();
    test_c6_four_octaves_and_rt();
    test_c7_auto_agc_staccato();

    printf("\nSUMMARY: %s (%d failure(s))\n", g_fail == 0 ? "PASS" : "FAIL", g_fail);
    return g_fail == 0 ? 0 : 1;
}
