/*
 * PitchLab - Paket-B-Regressionssuite: 5-Saiter-E-Bass, PSOLA-Bass &
 * Anti-Aliasing, einheitliche Engine-Parameter (glideMs / Snap / Onset).
 *
 * Headless, reines C11, keine JUCE-/SAF-Abhaengigkeit.
 *
 *   BT1  5-Saiter-E-Bass-Erkennung (B0..G2) mit schwachem Grundton,
 *        Anschlag-Transiente & Sub-20-Hz-Rumpeln
 *   BT2  Legato-Bassuebergaenge B0->E1->A1->E1 ohne Stilleluecke
 *   BT3  Pitch-Max-Analysevorfilter (55 Hz + 2.5 kHz Bundklacken),
 *        Hauptaudio-Pfad bit-identisch
 *   BT4  PSOLA 5-Saiter-Bass im FREE-Modus (B0 & E1 @ +12/+24 st)
 *   BT5  PSOLA Up-Pitch-Anti-Aliasing (+24 st) & Unity-Passthrough (< 1e-6)
 *   BT6  Einheitliches glideMs & Snap ueber alle 3 Motoren (Vocoder/PSOLA/PSYNC)
 *   BT7  REFERENCE-Modus (Input 1 Stimme folgt Input 2 E1-Bass + 12 st)
 *   BT8  RT-Guard: 0 Allokationen / 0 Locks in allen Audio-Schleifen
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"
#include "pl_psola.h"
#include "pl_rt_guard.h"

#define BT_SR    ( 48000 )
#define BT_BLOCK ( 128 )
#define BT_PI    ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static uint32_t bt_xorshift32(uint32_t* state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static double bt_rand_u(uint32_t* state)
{
    return (double)(bt_xorshift32(state) & 0x00FFFFFFu)
           / (double)0x01000000u * 2.0 - 1.0;
}

/* Deterministischer E-Bass-Synthesizer: schwacher Grundton am Attack,
 * dominante 2./3. Harmonische, 15-ms-Pick-Burst, 12-Hz-Pickup-Thump. */
static void fill_ebass(float* dst, int nSamples, double f0Hz,
                       double* phaseAcc, uint32_t* rngState,
                       int addFretBuzz2500)
{
    int i;
    for (i = 0; i < nSamples; ++i) {
        double t = (double)i / (double)BT_SR;
        double envRise = (t < 0.003) ? (t / 0.003) : 1.0;
        double envBody = 0.25 + 0.75 * exp(-t / 0.35);
        double env = envRise * envBody;
        double attackTilt = exp(-t / 0.040);
        double a1 = 0.35 + 0.30 * (1.0 - attackTilt);
        double sig = 0.0;
        int k;

        *phaseAcc += f0Hz / (double)BT_SR;
        if (*phaseAcc >= 1.0)
            *phaseAcc -= floor(*phaseAcc);
        {
            double p = 2.0 * BT_PI * (*phaseAcc);
            sig += a1 * sin(p);
            sig += 0.85 * sin(2.0 * p);
            sig += 0.60 * sin(3.0 * p);
            for (k = 4; k <= 12; ++k) {
                double ak = (0.45 / (double)(k - 2)) * (0.3 + 0.7 * attackTilt);
                sig += ak * sin((double)k * p);
            }
        }
        sig *= 0.28 * env;

        if (t < 0.015)
            sig += 0.22 * (1.0 - t / 0.015) * bt_rand_u(rngState);

        sig += 0.35 * exp(-t / 0.025) * sin(2.0 * BT_PI * 12.0 * t);

        if (addFretBuzz2500)
            sig += 0.35 * sin(2.0 * BT_PI * 2500.0 * t) * (0.5 + 0.5 * env);

        dst[i] = (float)sig;
    }
}

static double cents_err(double measHz, double refHz)
{
    if (measHz <= 0.0 || refHz <= 0.0)
        return 9999.0;
    return 1200.0 * log2(measHz / refHz);
}

static double measure_f0_yin(const float* x, int len, double minHz, double maxHz)
{
    int minLag = (int)floor((double)BT_SR / maxHz);
    int maxLag = (int)ceil((double)BT_SR / minHz);
    int W = len / 2;
    double* d;
    double* cm;
    double runSum = 0.0;
    double bestTau = 0.0, bestCm = 1e9;
    int tau;

    if (minLag < 2) minLag = 2;
    if (maxLag >= W) maxLag = W - 1;

    d  = (double*)calloc((size_t)(maxLag + 2), sizeof(double));
    cm = (double*)calloc((size_t)(maxLag + 2), sizeof(double));
    for (tau = 1; tau <= maxLag; ++tau) {
        double s = 0.0;
        int j;
        for (j = 0; j < W; ++j) {
            double df = (double)x[j] - (double)x[j + tau];
            s += df * df;
        }
        d[tau] = s;
        runSum += s;
        cm[tau] = (runSum > 1e-18) ? (d[tau] * (double)tau / runSum) : 1.0;
    }
    for (tau = minLag; tau <= maxLag - 1; ++tau) {
        if (cm[tau] < 0.15 && cm[tau] <= cm[tau - 1] && cm[tau] <= cm[tau + 1]) {
            double a = cm[tau - 1], b = cm[tau], c = cm[tau + 1];
            double den = a - 2.0 * b + c;
            double sh = (fabs(den) > 1e-12) ? (0.5 * (a - c) / den) : 0.0;
            bestTau = (double)tau + sh;
            break;
        }
    }
    if (bestTau <= 0.0) {
        for (tau = minLag; tau <= maxLag; ++tau) {
            if (cm[tau] < bestCm) {
                bestCm = cm[tau];
                bestTau = (double)tau;
            }
        }
    }
    free(d);
    free(cm);
    return (bestTau > 0.0) ? ((double)BT_SR / bestTau) : 0.0;
}

static void init_default_params(PL_ParamBlock* pb)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        pb->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    pb->generation = 1;
}

static void apply_instance_sync(PL_Instance* inst, const PL_ParamBlock* pb)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i)
        pl_instance_set_param(inst, (PL_ParamId)i, pb->value[i]);
    for (i = 0; i < 16 && pl_instance_reconfigure_pending(inst); ++i)
        pl_instance_service(inst);
}

/* BT1: 5-Saiter-E-Bass Erkennung B0..G2 ------------------------------------ */
static void test_bt1(void)
{
    static const double freqs[5] = { 30.87, 41.20, 55.00, 73.42, 98.00 };
    int nS = (int)(1.5 * BT_SR);
    float* buf = (float*)malloc((size_t)nS * sizeof(float));
    double maxMeanErr = 0.0, maxOctPct = 0.0;
    int sIdx;
    char detail[200];

    for (sIdx = 0; sIdx < 5; ++sIdx) {
        double phase = 0.0;
        uint32_t rng = 0x12345678u + (uint32_t)sIdx * 997u;
        PL_PitchDetector* det = pl_pitch_detect_create();
        double sumErr = 0.0;
        int steady = 0, tot = 0, octErr = 0, pos;

        fill_ebass(buf, nS, freqs[sIdx], &phase, &rng, 0);
        pl_pitch_detect_prepare(det, BT_SR);

        pl_rt_guard_enter("BT1 detect");
        for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
            PL_PitchResult res;
            int fpos = 0;
            if (pl_pitch_detect_process(det, buf + pos, BT_BLOCK, &res, &fpos)) {
                double tMs = 1000.0 * (double)(pos + fpos) / (double)BT_SR;
                tot++;
                if (!res.voiced || fabs(cents_err(res.f0, freqs[sIdx])) > 500.0)
                    octErr++;
                if (tMs >= 700.0) {
                    sumErr += res.voiced ? fabs(cents_err(res.f0, freqs[sIdx])) : 1200.0;
                    steady++;
                }
            }
        }
        pl_rt_guard_exit();
        pl_pitch_detect_destroy(&det);

        {
            double meanErr = (steady > 0) ? (sumErr / steady) : 9999.0;
            double octPct = (tot > 0) ? (100.0 * (double)octErr / (double)tot) : 100.0;
            if (meanErr > maxMeanErr) maxMeanErr = meanErr;
            if (octPct > maxOctPct) maxOctPct = octPct;
        }
    }
    free(buf);

    snprintf(detail, sizeof(detail),
             "maxMeanErr=%.2f ct (<=10), maxOctErr=%.2f%% (<2%%)",
             maxMeanErr, maxOctPct);
    check(maxMeanErr <= 10.0 && maxOctPct < 2.0, "BT1 5-String Bass Detection", detail);
}

/* BT2: Legato Bass Transitions B0->E1->A1->E1 ------------------------------- */
static void test_bt2(void)
{
    static const double seq[4] = { 30.87, 41.20, 55.00, 41.20 };
    int noteLen = (int)(0.6 * BT_SR);
    int totalLen = 4 * noteLen;
    float* buf = (float*)malloc((size_t)totalLen * sizeof(float));
    double phase = 0.0;
    uint32_t rng = 0xCAFEBABEu;
    PL_PitchDetector* det = pl_pitch_detect_create();
    double convMs[4] = { -1.0, -1.0, -1.0, -1.0 };
    int octLockErr[4] = { 0, 0, 0, 0 };
    int n, pos;
    char detail[200];

    for (n = 0; n < 4; ++n)
        fill_ebass(buf + n * noteLen, noteLen, seq[n], &phase, &rng, 0);

    pl_pitch_detect_prepare(det, BT_SR);

    pl_rt_guard_enter("BT2 legato");
    for (pos = 0; pos + BT_BLOCK <= totalLen; pos += BT_BLOCK) {
        PL_PitchResult res;
        int fpos = 0;
        if (pl_pitch_detect_process(det, buf + pos, BT_BLOCK, &res, &fpos)) {
            int absS = pos + fpos;
            int seg = absS / noteLen;
            double dtMs;
            if (seg > 3) seg = 3;
            dtMs = 1000.0 * (double)(absS - seg * noteLen) / (double)BT_SR;
            if (res.voiced && fabs(cents_err(res.f0, seq[seg])) <= 30.0) {
                if (convMs[seg] < 0.0)
                    convMs[seg] = dtMs;
            }
            if (dtMs >= 120.0 && (!res.voiced || fabs(cents_err(res.f0, seq[seg])) > 500.0))
                octLockErr[seg]++;
        }
    }
    pl_rt_guard_exit();
    pl_pitch_detect_destroy(&det);
    free(buf);

    {
        double maxConv = 0.0;
        int sumLockErr = 0;
        for (n = 1; n < 4; ++n) {
            if (convMs[n] < 0.0 || convMs[n] > maxConv)
                maxConv = (convMs[n] < 0.0) ? 9999.0 : convMs[n];
            sumLockErr += octLockErr[n];
        }
        snprintf(detail, sizeof(detail),
                 "conv=[%.1f, %.1f, %.1f] ms (<=120), post120OctLockErr=%d",
                 convMs[1], convMs[2], convMs[3], sumLockErr);
        check(convMs[1] > 0.0 && convMs[1] <= 120.0
              && convMs[2] > 0.0 && convMs[2] <= 120.0
              && convMs[3] > 0.0 && convMs[3] <= 120.0
              && sumLockErr == 0,
              "BT2 Legato Bass Transitions", detail);
    }
}

/* BT3: Pitch Max Analysis Pre-Filter Isolation ------------------------------ */
static void test_bt3(void)
{
    int nS = (int)(1.5 * BT_SR);
    float* buf = (float*)malloc((size_t)nS * sizeof(float));
    float* out500  = (float*)calloc((size_t)nS, sizeof(float));
    float* out1200 = (float*)calloc((size_t)nS, sizeof(float));
    double phase = 0.0;
    uint32_t rng = 0x55AA1122u;
    int voiced500 = 0, tot500 = 0, err500 = 0;
    float maxDiff = 0.0f;
    int pos, i;
    char detail[200];

    fill_ebass(buf, nS, 55.0, &phase, &rng, 1);

    /* Detektor mit pitchMaxHz=500 -> sauberes Tracking */
    {
        PL_PitchDetector* det = pl_pitch_detect_create();
        pl_pitch_detect_prepare(det, BT_SR);
        pl_pitch_detect_setMaxHz(det, 500.0f);
        pl_rt_guard_enter("BT3 detect");
        for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
            PL_PitchResult res;
            int fp = 0;
            if (pl_pitch_detect_process(det, buf + pos, BT_BLOCK, &res, &fp)) {
                tot500++;
                if (res.voiced) {
                    voiced500++;
                    if (fabs(cents_err(res.f0, 55.0)) > 500.0)
                        err500++;
                } else {
                    err500++;
                }
            }
        }
        pl_rt_guard_exit();
        pl_pitch_detect_destroy(&det);
    }

    /* FREE Hauptaudio mit Vocoder bei pitchMaxHz=500 vs 1200 -> bit-identisch */
    for (i = 0; i < 2; ++i) {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        float* dst = (i == 0) ? out500 : out1200;
        init_default_params(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE] = 0.0f;
        pb.value[PL_PARAM_PITCH_SEMITONES] = 12.0f;
        pb.value[PL_PARAM_ENGINE_MOTOR] = 0.0f;
        pb.value[PL_PARAM_PITCH_MAX_HZ] = (i == 0) ? 500.0f : 1200.0f;
        pl_instance_prepare(inst, BT_SR, BT_BLOCK, 1, 1, &pb);
        apply_instance_sync(inst, &pb);

        pl_rt_guard_enter("BT3 FREE audio");
        for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
            const float* pin[1] = { buf + pos };
            float* pout[1] = { dst + pos };
            PL_MidiOutEvent ev[8];
            int nOut = 0;
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, pin, pout, 1, 1, BT_BLOCK, NULL, 0, ev, 8, &nOut);
        }
        pl_rt_guard_exit();
        pl_instance_destroy(&inst);
    }

    for (i = 0; i < nS; ++i) {
        float d = fabsf(out500[i] - out1200[i]);
        if (d > maxDiff) maxDiff = d;
    }

    snprintf(detail, sizeof(detail),
             "max500: voiced=%d/%d err=%d, FREE max|diff|=%.9g",
             voiced500, tot500, err500, maxDiff);
    check(tot500 > 0 && voiced500 == tot500 && err500 == 0 && maxDiff == 0.0f,
          "BT3 Pitch Max Pre-Filter Isolation", detail);

    free(buf);
    free(out500);
    free(out1200);
}

/* BT4: PSOLA 5-String Bass FREE Mode (B0 & E1 @ +12/+24 st) ----------------- */
static void test_bt4(void)
{
    static const double freqs[2] = { 30.87, 41.20 };
    static const float semis[2]  = { 12.0f, 24.0f };
    int nS = (int)(1.5 * BT_SR);
    float* in  = (float*)malloc((size_t)nS * sizeof(float));
    float* out = (float*)malloc((size_t)nS * sizeof(float));
    double maxErrCt = 0.0, minRms = 1e9;
    int allFinite = 1;
    int fIdx, sIdx;
    char detail[200];

    for (fIdx = 0; fIdx < 2; ++fIdx) {
        for (sIdx = 0; sIdx < 2; ++sIdx) {
            double phase = 0.0;
            uint32_t rng = 0x7777u + (uint32_t)(fIdx * 10 + sIdx);
            PL_Instance* inst = pl_instance_create();
            PL_ParamBlock pb;
            int pos, i;
            double sq = 0.0, steadyHz, err, tgtHz;

            fill_ebass(in, nS, freqs[fIdx], &phase, &rng, 0);
            memset(out, 0, (size_t)nS * sizeof(float));

            init_default_params(&pb);
            pb.value[PL_PARAM_PITCH_SOURCE] = 0.0f;
            pb.value[PL_PARAM_ENGINE_MOTOR] = 1.0f; /* PSOLA */
            pb.value[PL_PARAM_PITCH_MIN_HZ] = 25.0f; /* 5-String Bass B0 = 30.87 Hz */
            pb.value[PL_PARAM_PITCH_SEMITONES] = semis[sIdx];
            pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
            pl_instance_prepare(inst, BT_SR, BT_BLOCK, 1, 1, &pb);
            apply_instance_sync(inst, &pb);

            pl_rt_guard_enter("BT4 PSOLA FREE");
            for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                PL_MidiOutEvent ev[8];
                int nOut = 0;
                pl_instance_begin_block(inst, &pb);
                pl_instance_process(inst, pin, pout, 1, 1, BT_BLOCK, NULL, 0, ev, 8, &nOut);
            }
            pl_rt_guard_exit();
            pl_instance_destroy(&inst);

            for (i = 0; i < nS; ++i) {
                if (!isfinite(out[i])) allFinite = 0;
                if (i >= BT_SR / 2)
                    sq += (double)out[i] * (double)out[i];
            }
            sq = sqrt(sq / (double)(nS - BT_SR / 2));
            if (sq < minRms) minRms = sq;

            tgtHz = freqs[fIdx] * pow(2.0, (double)semis[sIdx] / 12.0);
            steadyHz = measure_f0_yin(out + BT_SR / 2, BT_SR / 2, tgtHz * 0.4, tgtHz * 2.5);
            err = fabs(cents_err(steadyHz, tgtHz));
            if (err > maxErrCt) maxErrCt = err;
        }
    }

    free(in);
    free(out);
    snprintf(detail, sizeof(detail),
             "maxErr=%.2f ct (<=15), minRms=%.4f, finite=%d",
             maxErrCt, minRms, allFinite);
    check(allFinite && minRms > 0.02 && maxErrCt <= 15.0,
          "BT4 PSOLA 5-String Bass FREE Mode", detail);
}

/* BT5: PSOLA Up-Pitch Anti-Aliasing & Unity Bit-Identity -------------------- */
static double bt_rms(const float* x, int from, int len)
{
    double s = 0.0;
    int i;
    for (i = 0; i < len; ++i)
        s += (double)x[from + i] * (double)x[from + i];
    return sqrt(s / (double)len);
}

static void test_bt5(void)
{
    int nS = 2 * BT_SR;
    float* in  = (float*)malloc((size_t)nS * sizeof(float));
    float* out = (float*)malloc((size_t)nS * sizeof(float));
    int pos, i, m;
    double rmsTone[2] = { 0.0, 0.0 };
    double attenDb;
    float maxUnityDiff = 0.0f;
    char detail[220];

    /* 1) 1 kHz Passband-Ton vs 10 kHz Stopband-Ton bei factor = 4.0 (+24 st).
     * Ohne Anti-Aliasing faltet der 10-kHz-Ton nach 8 kHz und hat nahezu
     * dieselbe Amplitude (~0 dB); mit 4.-Ord.-AA wird er >= 20 dB gedaempft. */
    for (m = 0; m < 2; ++m) {
        double toneHz = (m == 0) ? 1000.0 : 10000.0;
        PL_PsolaVoice* v = pl_psola_voice_create(1, BT_SR, BT_BLOCK);
        for (i = 0; i < nS; ++i)
            in[i] = (float)(0.25 * sin(2.0 * BT_PI * toneHz * (double)i / (double)BT_SR));
        memset(out, 0, (size_t)nS * sizeof(float));

        pl_psola_voice_prepare(v, BT_SR, 1, BT_BLOCK);
        pl_psola_voice_set_glide_ms(v, 0.0f);
        pl_psola_voice_set_period(v, (float)(BT_SR / 55.0));
        pl_psola_voice_set_factor(v, 4.0f);

        pl_rt_guard_enter("BT5 PSOLA AA");
        for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_psola_voice_process(v, pin, pout, 1, BT_BLOCK);
        }
        pl_rt_guard_exit();
        pl_psola_voice_destroy(&v);

        rmsTone[m] = bt_rms(out, BT_SR, BT_SR);
    }
    attenDb = 20.0 * log10((rmsTone[0] + 1e-12) / (rmsTone[1] + 1e-12));

    /* 2) Unity passthrough (factor = 1.0) bit-identisch bis auf Latenz */
    for (i = 0; i < nS; ++i) {
        double t = (double)i / (double)BT_SR;
        in[i] = (float)(0.4 * sin(2.0 * BT_PI * 110.0 * t));
    }
    memset(out, 0, (size_t)nS * sizeof(float));
    {
        PL_PsolaVoice* v = pl_psola_voice_create(1, BT_SR, BT_BLOCK);
        int lat = pl_psola_nominal_latency(BT_SR);
        pl_psola_voice_prepare(v, BT_SR, 1, BT_BLOCK);
        pl_psola_voice_set_period(v, (float)(BT_SR / 110.0));
        pl_psola_voice_set_factor(v, 1.0f);

        pl_rt_guard_enter("BT5 PSOLA unity");
        for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_psola_voice_process(v, pin, pout, 1, BT_BLOCK);
        }
        pl_rt_guard_exit();
        pl_psola_voice_destroy(&v);

        for (i = BT_SR; i < nS; ++i) {
            float d = fabsf(out[i] - in[i - lat]);
            if (d > maxUnityDiff) maxUnityDiff = d;
        }
    }

    free(in);
    free(out);
    snprintf(detail, sizeof(detail),
             "1kHz/10kHz_x4_atten=%.1f dB (>=20 dB), unity max|diff|=%.2e (<1e-6)",
             attenDb, maxUnityDiff);
    check(attenDb >= 20.0 && maxUnityDiff < 1.0e-6f,
          "BT5 PSOLA Anti-Aliasing & Unity Bit-Identity", detail);
}

/* BT6: Unified glideMs & Snap Across All 3 Engines ------------------------- */
static void test_bt6(void)
{
    float inBuf[BT_BLOCK];
    float outBuf[BT_BLOCK];
    int m, i;
    int allOk = 1;
    char detail[256] = "";
    size_t off = 0;

    for (i = 0; i < BT_BLOCK; ++i)
        inBuf[i] = (float)(0.3 * sin(2.0 * BT_PI * 220.0 * (double)i / (double)BT_SR));

    for (m = 0; m < 3; ++m) {
        const float* pin[1] = { inBuf };
        float* pout[1] = { outBuf };
        float f0ms, f50ms, f600ms, fSnap;
        int v;

        /* 1) glideMs = 0 */
        {
            PL_PolyEngine* e = pl_poly_engine_create();
            int nBlks = (m == PL_VOICE_MOTOR_VOCODER) ? 8 : 1;
            pl_poly_engine_set_motor(e, m);
            pl_poly_engine_set_glide_ms(e, 0.0f);
            pl_poly_engine_prepare(e, BT_SR, 1, BT_BLOCK);
            pl_poly_engine_set_detected_f0(e, 220.0f, 1);
            pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
            v = pl_poly_engine_note_on(e, 57, 100);
            for (i = 0; i < 4; ++i)
                pl_poly_engine_process(e, pin, pout, 1, BT_BLOCK);
            pl_poly_engine_set_pitch_offset_semitones(e, 12.0f);
            pl_rt_guard_enter("BT6 glide=0");
            for (i = 0; i < nBlks; ++i)
                pl_poly_engine_process(e, pin, pout, 1, BT_BLOCK);
            pl_rt_guard_exit();
            f0ms = pl_poly_engine_voice_smoothed_factor(e, v);
            pl_poly_engine_destroy(&e);
        }

        /* 2) glideMs = 150 + snap_factors */
        {
            PL_PolyEngine* e = pl_poly_engine_create();
            int blk50  = (int)round(0.050 * BT_SR / BT_BLOCK);
            int blk600 = (int)round(0.600 * BT_SR / BT_BLOCK);
            pl_poly_engine_set_motor(e, m);
            pl_poly_engine_set_glide_ms(e, 150.0f);
            pl_poly_engine_prepare(e, BT_SR, 1, BT_BLOCK);
            pl_poly_engine_set_detected_f0(e, 220.0f, 1);
            pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
            v = pl_poly_engine_note_on(e, 57, 100);
            for (i = 0; i < 4; ++i)
                pl_poly_engine_process(e, pin, pout, 1, BT_BLOCK);
            pl_poly_engine_set_pitch_offset_semitones(e, 12.0f);
            f50ms = 0.0f;
            pl_rt_guard_enter("BT6 glide=150");
            for (i = 1; i <= blk600; ++i) {
                pl_poly_engine_process(e, pin, pout, 1, BT_BLOCK);
                if (i == blk50)
                    f50ms = pl_poly_engine_voice_smoothed_factor(e, v);
            }
            pl_rt_guard_exit();
            f600ms = pl_poly_engine_voice_smoothed_factor(e, v);

            pl_poly_engine_set_pitch_offset_semitones(e, -12.0f);
            pl_rt_guard_enter("BT6 snap");
            pl_poly_engine_snap_factors(e);
            pl_rt_guard_exit();
            fSnap = pl_poly_engine_voice_smoothed_factor(e, v);
            pl_poly_engine_destroy(&e);
        }

        if (fabsf(f0ms - 2.0f) > 0.02f
            || !(f50ms > 1.15f && f50ms < 1.75f)
            || fabsf(f600ms - 2.0f) > 0.05f
            || fabsf(fSnap - 0.5f) > 0.01f) {
            allOk = 0;
        }
        off += (size_t)snprintf(detail + off, sizeof(detail) - off,
                                "m%d[0=%.2f,50=%.2f,600=%.2f,sn=%.2f] ",
                                m, f0ms, f50ms, f600ms, fSnap);
    }

    check(allOk, "BT6 Unified glideMs & Snap (All 3 Motors)", detail);
}

/* BT7: REFERENCE / Input 2 Bass Tracking ------------------------------------ */
static void test_bt7(void)
{
    int nS = (int)(1.5 * BT_SR);
    float* in1 = (float*)malloc((size_t)nS * sizeof(float));
    float* in2 = (float*)malloc((size_t)nS * sizeof(float));
    float* out = (float*)calloc((size_t)nS, sizeof(float));
    double phase = 0.0;
    uint32_t rng = 0x24681357u;
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb;
    int pos, i;
    double steadyHz, err;
    char detail[200];

    for (i = 0; i < nS; ++i)
        in1[i] = (float)(0.4 * sin(2.0 * BT_PI * 165.0 * (double)i / (double)BT_SR));
    fill_ebass(in2, nS, 41.20, &phase, &rng, 0);

    init_default_params(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = 1.0f;    /* REFERENCE */
    pb.value[PL_PARAM_PITCH_SEMITONES] = 12.0f;
    pb.value[PL_PARAM_ENGINE_MOTOR] = 1.0f;    /* PSOLA */
    pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
    pl_instance_prepare(inst, BT_SR, BT_BLOCK, 2, 1, &pb);
    apply_instance_sync(inst, &pb);

    pl_rt_guard_enter("BT7 REFERENCE");
    for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
        const float* pin[2] = { in1 + pos, in2 + pos };
        float* pout[1] = { out + pos };
        PL_MidiOutEvent ev[8];
        int nOut = 0;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, pin, pout, 2, 1, BT_BLOCK, NULL, 0, ev, 8, &nOut);
    }
    pl_rt_guard_exit();
    pl_instance_destroy(&inst);

    steadyHz = measure_f0_yin(out + (int)(0.7 * BT_SR), (int)(0.5 * BT_SR), 50.0, 220.0);
    err = fabs(cents_err(steadyHz, 82.40));
    snprintf(detail, sizeof(detail),
             "steady=%.2f Hz vs 82.40 Hz (err=%.2f ct <=25)", steadyHz, err);
    check(err <= 25.0, "BT7 REFERENCE Input 2 Bass Tracking", detail);

    free(in1);
    free(in2);
    free(out);
}

/* BT9 (Paket B.1): Ruhig abklingendes 55-Hz-Signal mit Schwebung (kein 27.5-Hz-Drop)
 * sowie B0 mit schwachem Grundton (0 Oktavfehler). */
static void test_bt9(void)
{
    const int nS = (int)(1.5 * BT_SR);
    float* buf = (float*)calloc((size_t)nS, sizeof(float));
    PL_PitchDetector* det = pl_pitch_detect_create();
    int pos, i, sub40Drops = 0, b0Voiced = 0, b0OctErr = 0;
    double phase = 0.0;
    uint32_t rng = 0xB1B1u;
    char detail[200];

    /* Teil A: abklingender 55-Hz-A1-Nachklang mit leichter 73.4-Hz-Schwebung */
    for (i = 0; i < nS; ++i) {
        double t = (double)i / BT_SR;
        double env = 0.018 * exp(-t / 0.8);
        double beat = 1.0 + 0.35 * sin(2.0 * M_PI * (73.4 - 55.0) * t);
        double sig = 0.4 * sin(2.0 * M_PI * 55.0 * t)
                   + 0.8 * sin(2.0 * M_PI * 110.0 * t)
                   + 0.7 * sin(2.0 * M_PI * 165.0 * t)
                   + 0.25 * sin(2.0 * M_PI * 73.4 * t) * exp(-t / 0.4)
                   + 0.05 * sin(2.0 * M_PI * 27.5 * t);
        buf[i] = (float)(env * beat * sig);
    }
    pl_pitch_detect_prepare(det, BT_SR);
    pl_rt_guard_enter("BT9 55Hz tail");
    for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
        PL_PitchResult res;
        int fpos = 0;
        if (pl_pitch_detect_process(det, buf + pos, BT_BLOCK, &res, &fpos)) {
            if (res.voiced && res.f0 > 0.0f && res.f0 < 40.0f)
                sub40Drops++;
        }
    }
    pl_rt_guard_exit();

    /* Teil B: B0 (30.87 Hz, H2 +6 dB > H1) muss weiterhin stabil locken */
    pl_pitch_detect_reset(det);
    fill_ebass(buf, nS, 30.87, &phase, &rng, 0);
    for (pos = 0; pos + BT_BLOCK <= nS; pos += BT_BLOCK) {
        PL_PitchResult res;
        int fpos = 0;
        if (pl_pitch_detect_process(det, buf + pos, BT_BLOCK, &res, &fpos)) {
            double t = (double)(pos + fpos) / BT_SR;
            if (t >= 0.25 && res.voiced) {
                b0Voiced++;
                if (fabs(cents_err(res.f0, 30.87)) > 600.0)
                    b0OctErr++;
            }
        }
    }

    pl_pitch_detect_destroy(&det);
    free(buf);

    snprintf(detail, sizeof(detail),
             "55Hz-tail <40Hz=%d (==0), B0 voiced=%d octErr=%d (==0)",
             sub40Drops, b0Voiced, b0OctErr);
    check(sub40Drops == 0 && b0Voiced > 50 && b0OctErr == 0,
          "BT9 55Hz Decay Tail Subharmonic Guard", detail);
}

int main(void)
{
    printf("PitchLab Paket-B Bass-Tracking-Tests (BT1..BT9)\n");
    pl_rt_guard_reset();

    test_bt1();
    test_bt2();
    test_bt3();
    test_bt4();
    test_bt5();
    test_bt6();
    test_bt7();

    /* BT8: RT-Guard */
    {
        int viol = pl_rt_guard_violation_count();
        int locks = pl_rt_guard_lock_count();
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "mech=%s (%d), violations=%d, locks=%d",
                 pl_rt_guard_mechanism_name(),
                 pl_rt_guard_mechanism_available(),
                 viol, locks);
        check(viol == 0 && locks == 0, "BT8 RT-Guard", detail);
    }

    test_bt9();

    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
