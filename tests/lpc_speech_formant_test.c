/*
 * PitchLab - WP-111: Speech-grade Cepstrum LPC formant tracking,
 * Low-Band Voicing Guard and optional +6.7 ms Formant Lookahead.
 *
 * Tests SF1..SF5, fully synthetic and deterministic (no datasets/ dependency).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_lpc.h"
#include "pl_wsola.h"
#include "pl_psync.h"
#include "pl_multires.h"
#include "pl_fft.h"
#include "pl_transient_bypass.h"
#include "pl_voice_pool.h"
#include "support/pl_rt_guard.h"

#define PI 3.14159265358979323846
#define SR 48000.0
#define BLK 128

static int g_fails = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
        g_fails++; \
    } \
} while (0)

/* ------------------------------------------------------------------------- */
/*                         Synthetic signal helpers                          */
/* ------------------------------------------------------------------------- */

static double peak_slice(const float* x, int a, int b)
{
    double p = 0.0;
    int i;
    for (i = a; i < b; ++i)
        if (fabs((double)x[i]) > p) p = fabs((double)x[i]);
    return p;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i])) return 0;
    return 1;
}

/* Formant-weighted harmonic vowel (same style as package_d_test). */
static void synth_vowel(float* dst, int n, double sr, double f0,
                        double f1, double f2, double f3, double amp,
                        unsigned int noiseSeed, double noiseAmt)
{
    int i, h;
    double pk = 0.0;
    unsigned int seed = noiseSeed;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 8000.0; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt((fh - f1) * (fh - f1) + 3600.0);
        const double e2 = (f2 > 0.0)
            ? (0.8 / sqrt((fh - f2) * (fh - f2) + 6400.0)) : 0.0;
        const double e3 = (f3 > 0.0)
            ? (0.18 / sqrt((fh - f3) * (fh - f3) + 16900.0)) : 0.0;
        const double w = (e1 + e2 + e3) / pow((double)h, 0.85);
        const double ph = 0.37 * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PI * fh * (double)i / sr + ph));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk) pk = fabs((double)dst[i]);
    if (noiseAmt > 0.0 && pk > 1e-12) {
        for (i = 0; i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            dst[i] = (float)((double)dst[i]
                + noiseAmt * pk * (((double)(seed >> 8) / 8388608.0) - 1.0));
        }
    }
    /* 5 ms attack ramp. */
    for (i = 0; i < n; ++i) {
        if (i < 240)
            dst[i] = (float)((double)dst[i] * ((double)i / 240.0));
    }
    pk = 0.0;
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk) pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Alternating /j/ (F1=300, F2=2300) <-> /a/ (F1=750, F2=1200) every
 * 180 ms, with a fast 27 ms formant transition (speech-like CV motion),
 * 130 Hz harmonic source. */
static void synth_formant_sweep(float* dst, int n, double sr, double amp)
{
    int i, h;
    double pk = 0.0;
    const double f0 = 130.0;
    const double T = 0.360; /* /j/ <-> /a/ distance = T/2 = 180 ms */
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        const double t = (double)i / sr;
        const double u = 0.5 + 0.5 * sin(2.0 * PI * t / T);
        const double f1 = 300.0 + (750.0 - 300.0) * u;
        const double f2 = 2300.0 + (1200.0 - 2300.0) * u;
        double s = 0.0;
        for (h = 1; h * f0 < 6500.0; ++h) {
            const double fh = (double)h * f0;
            const double e1 = 1.0 / sqrt((fh - f1) * (fh - f1) + 4900.0);
            const double e2 = 0.75 / sqrt((fh - f2) * (fh - f2) + 8100.0);
            const double w = (e1 + e2) / pow((double)h, 0.55);
            s += w * sin(2.0 * PI * fh * t + 0.41 * (double)h);
        }
        dst[i] = (float)s;
        if (fabs(s) > pk) pk = fabs(s);
    }
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* ------------------------------------------------------------------------- */
/*                    Band-envelope MAE and centroid helpers                 */
/* ------------------------------------------------------------------------- */

#define ENV_BANDS 18
#define ENV_FFT   2048

typedef struct {
    double fLo[ENV_BANDS];
    double fHi[ENV_BANDS];
    int    nBands;
} BandPlan;

static void band_plan_init(BandPlan* bp, double sr)
{
    int b;
    const double f0 = 200.0, f1 = 6000.0;
    const double ratio = pow(f1 / f0, 1.0 / (double)ENV_BANDS);
    bp->nBands = ENV_BANDS;
    for (b = 0; b < ENV_BANDS; ++b) {
        bp->fLo[b] = f0 * pow(ratio, (double)b);
        bp->fHi[b] = f0 * pow(ratio, (double)(b + 1));
    }
    (void)sr;
}

/* Cepstrally smoothed log-magnitude envelope: removes the harmonic line
 * structure (pitch quefrency is >180 samples, envelope lifter is 48) so the
 * comparison measures the vocal-tract envelope, not which harmonic lands in
 * which band. */
static void frame_env_db(const float* x, int start, const BandPlan* bp,
                         void* fft, float* td, float_complex* fd,
                         double sr, double* outDb)
{
    int i, k, b;
    const int N = ENV_FFT;
    const int N2 = N / 2;
    const int lifter = 120;
    const double binHz = sr / (double)N;
    double mean = 0.0;

    for (i = 0; i < N; ++i) {
        const double w = 0.5 - 0.5 * cos(2.0 * PI * (double)i
                                         / (double)(N - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_forward(fft, td, fd);
    for (k = 0; k <= N2; ++k) {
        const double re = crealf(fd[k]);
        const double im = cimagf(fd[k]);
        double mag = sqrt(re * re + im * im);
        if (mag < 1.0e-9) mag = 1.0e-9;
        fd[k] = cmplxf((float)log(mag), 0.0f);
    }
    pl_rfft_backward(fft, fd, td);
    for (i = 1; i < lifter; ++i) {
        const double w = 0.5 * (1.0 + cos(PI * (double)i / (double)lifter));
        td[i] = (float)((double)td[i] * w);
        td[N - i] = (float)((double)td[N - i] * w);
    }
    for (i = lifter; i <= N - lifter; ++i)
        td[i] = 0.0f;
    pl_rfft_forward(fft, td, fd);

    for (b = 0; b < bp->nBands; ++b) {
        double acc = 0.0;
        int cnt = 0;
        for (k = 1; k <= N2; ++k) {
            const double hz = (double)k * binHz;
            if (hz >= bp->fLo[b] && hz < bp->fHi[b]) {
                acc += (double)crealf(fd[k]);
                cnt++;
            }
        }
        outDb[b] = (cnt > 0) ? (acc / (double)cnt) : -20.0;
        mean += outDb[b];
    }
    mean /= (double)bp->nBands;
    for (b = 0; b < bp->nBands; ++b)
        outDb[b] -= mean;
}

/* Mean absolute band-envelope error (dB) between dry and latency-shifted wet. */
static double envelope_mae_db(const float* dry, const float* wet, int lat,
                              int n, int s0, int s1, double sr)
{
    BandPlan bp;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)ENV_FFT, sizeof(float));
    float_complex* fd =
        (float_complex*)calloc((size_t)(ENV_FFT / 2 + 1), sizeof(float_complex));
    double dDb[ENV_BANDS], wDb[ENV_BANDS];
    double sum = 0.0;
    int frames = 0, pos;

    band_plan_init(&bp, sr);
    pl_rfft_create(&fft, ENV_FFT);
    for (pos = s0; pos + ENV_FFT <= s1; pos += 1024) {
        if (pos + lat < 0 || pos + lat + ENV_FFT > n)
            continue;
        frame_env_db(dry, pos, &bp, fft, td, fd, sr, dDb);
        frame_env_db(wet, pos + lat, &bp, fft, td, fd, sr, wDb);
        {
            int b;
            for (b = 0; b < bp.nBands; ++b)
                sum += fabs(wDb[b] - dDb[b]);
        }
        frames++;
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return (frames > 0) ? (sum / (double)(frames * bp.nBands)) : 999.0;
}

static double frame_centroid_hz(const float* x, int start, void* fft,
                                float* td, float_complex* fd, double sr)
{
    int i, k;
    const double binHz = sr / (double)ENV_FFT;
    double num = 0.0, den = 1e-30;
    for (i = 0; i < ENV_FFT; ++i) {
        const double w = 0.5 - 0.5 * cos(2.0 * PI * (double)i
                                         / (double)(ENV_FFT - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= ENV_FFT / 2; ++k) {
        const double hz = (double)k * binHz;
        const double re = crealf(fd[k]);
        const double im = cimagf(fd[k]);
        const double p = re * re + im * im;
        if (hz >= 200.0 && hz <= 6000.0) {
            num += hz * p;
            den += p;
        }
    }
    return num / den;
}

static double centroid_peak_hz(const float* x, int n, int s0, int s1, double sr)
{
    void* fft = NULL;
    float* td = (float*)calloc((size_t)ENV_FFT, sizeof(float));
    float_complex* fd =
        (float_complex*)calloc((size_t)(ENV_FFT / 2 + 1), sizeof(float_complex));
    double peak = 0.0;
    int pos;
    pl_rfft_create(&fft, ENV_FFT);
    for (pos = s0; pos + ENV_FFT <= s1 && pos + ENV_FFT <= n; pos += 1024) {
        const double c = frame_centroid_hz(x, pos, fft, td, fd, sr);
        if (c > peak) peak = c;
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return peak;
}

/* ------------------------------------------------------------------------- */
/*                           Instance helpers                                */
/* ------------------------------------------------------------------------- */

static void block_defaults(PL_ParamBlock* pb)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        pb->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
}

static void configure_wsola_ceps(PL_ParamBlock* pb, float semis,
                                 int formantModel, int lookahead)
{
    block_defaults(pb);
    pb->value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_WSOLA;
    pb->value[PL_PARAM_PITCH_SOURCE] = 0.0f; /* Free */
    pb->value[PL_PARAM_PITCH_SEMITONES] = semis;
    pb->value[PL_PARAM_FORMANT_MODE] = 1.0f; /* Preserve */
    pb->value[PL_PARAM_FORMANT_MODEL] = (float)formantModel;
    pb->value[PL_PARAM_FORMANT_LOOKAHEAD] = lookahead ? 1.0f : 0.0f;
    pb->value[PL_PARAM_DRY_WET] = 100.0f;
    pb->value[PL_PARAM_GLIDE_MS] = 0.0f;
}

static void run_instance(const float* in, float* out, int n,
                         const PL_ParamBlock* pbIn, int* latOut, int guardRt)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb = *pbIn;
    int pos, i;

    pl_instance_prepare(inst, SR, BLK, 2, 2, &pb);
    for (i = 0; i < 24; ++i)
        pl_instance_service(inst);
    if (latOut != NULL)
        *latOut = pl_instance_latency(inst);

    if (guardRt) {
        pl_rt_guard_reset();
        pl_rt_guard_enter("wp111_speech_formant");
    }
    for (pos = 0; pos + BLK <= n; pos += BLK) {
        float inL[BLK], inR[BLK], outL[BLK], outR[BLK];
        const float* ip[2] = { inL, inR };
        float* op[2] = { outL, outR };
        for (i = 0; i < BLK; ++i) {
            inL[i] = in[pos + i];
            inR[i] = in[pos + i];
        }
        pb.generation++;
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, ip, op, 2, 2, BLK, NULL, 0, NULL, 0, NULL);
        if (!guardRt)
            pl_instance_service(inst);
        for (i = 0; i < BLK; ++i)
            out[pos + i] = outL[i];
    }
    if (guardRt)
        pl_rt_guard_exit();
    pl_instance_destroy(&inst);
}

static int measure_latency(int motor, int lookahead)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb;
    int i, lat;

    block_defaults(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    pb.value[PL_PARAM_PITCH_SOURCE] = 0.0f;
    pb.value[PL_PARAM_FORMANT_MODE] = 1.0f;
    pb.value[PL_PARAM_FORMANT_LOOKAHEAD] = lookahead ? 1.0f : 0.0f;
    pl_instance_prepare(inst, SR, BLK, 1, 1, &pb);
    for (i = 0; i < 24; ++i)
        pl_instance_service(inst);
    lat = pl_instance_latency(inst);
    pl_instance_destroy(&inst);
    return lat;
}

/* ------------------------------------------------------------------------- */
/*                              SF1..SF5                                     */
/* ------------------------------------------------------------------------- */

static void test_sf1_contract(void)
{
    printf("SF1 - Parameter & Reset Contract\n");
    {
        const PL_ParamDesc* d = pl_params_find("formantLookahead");
        CHECK(PL_PARAM_COUNT == 105, "SF1: PL_PARAM_COUNT == 105");
        CHECK((int)PL_PARAM_FORMANT_LOOKAHEAD == 83,
              "SF1: PL_PARAM_FORMANT_LOOKAHEAD == 83");
        CHECK(d != NULL, "SF1: descriptor 'formantLookahead' exists");
        CHECK(d && strcmp(d->id, "formantLookahead") == 0,
              "SF1: symbol is formantLookahead");
        CHECK(d && d->type == PL_PARAM_BOOL, "SF1: type is PL_PARAM_BOOL");
        CHECK(d && d->def == 0.0, "SF1: default is Off (0.0)");
        CHECK(d && d->automatable == 0, "SF1: non-automatable");
    }
    {
        PL_Lpc* l = pl_lpc_create(1, SR, 128);
        CHECK(l != NULL && pl_lpc_get_lookahead_enabled(l) == 0,
              "SF1: lookahead default is Off");
        pl_lpc_set_lookahead_enabled(l, 1);
        pl_lpc_reset(l);
        CHECK(pl_lpc_get_lookahead_enabled(l) == 1,
              "SF1: lookahead survives reset()");
        pl_lpc_destroy(&l);
    }
    {
        PL_LpcShared* s = pl_lpc_shared_create(1, SR, 128);
        CHECK(s != NULL && pl_lpc_shared_get_lookahead_enabled(s) == 0,
              "SF1: shared lookahead default is Off");
        pl_lpc_shared_set_lookahead_enabled(s, 1);
        pl_lpc_shared_reset(s);
        CHECK(pl_lpc_shared_get_lookahead_enabled(s) == 1,
              "SF1: shared lookahead survives reset()");
        pl_lpc_shared_destroy(&s);
    }
    CHECK(pl_lpc_lookahead_samples(48000.0) == 320,
          "SF1: lookahead samples @48k == 320");
    CHECK(pl_wsola_effective_delay(48000.0, 1.0)
          == pl_wsola_nominal_latency(48000.0),
          "SF1: wsola effective delay at factor 1.0 == nominal");
    CHECK(pl_wsola_effective_delay(48000.0, 2.0) == 836,
          "SF1: wsola effective delay at factor 2.0 == 836");
}

static void test_sf2_latency(void)
{
    static const char* mnames[5] =
        { "PV", "PSOLA", "PSYNC", "WSOLA", "MULTIRES" };
    static const int motors[5] = {
        PL_VOICE_MOTOR_VOCODER, PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC,
        PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_MULTIRES
    };
    int off[5], on[5], m;
    printf("SF2 - Latency Contract across All 5 Motors\n");
    for (m = 0; m < 5; ++m) {
        off[m] = measure_latency(motors[m], 0);
        on[m]  = measure_latency(motors[m], 1);
    }
    CHECK(off[0] == 4224, "SF2: PV Off latency == 4224");
    CHECK(off[3] == 1400, "SF2: WSOLA Off latency == 1400");
    CHECK(off[1] == 866,  "SF2: PSOLA Off latency == 866");
    CHECK(off[2] == BLK + pl_psync_nominal_latency(40, SR),
          "SF2: PSYNC Off matches baseline");
    CHECK(off[4] == BLK + pl_multires_nominal_latency(4096),
          "SF2: MULTIRES Off matches baseline");
    for (m = 0; m < 5; ++m) {
        const int expectDelta = (motors[m] == PL_VOICE_MOTOR_VOCODER) ? 0 : 320;
        char msg[96];
        snprintf(msg, sizeof(msg),
                 "SF2: %s lookahead delta == +%d (off=%d on=%d)",
                 mnames[m], expectDelta, off[m], on[m]);
        CHECK(on[m] - off[m] == expectDelta, msg);
    }
    /* Live toggle Off -> On -> Off through pl_instance_service(). */
    {
        const int n = (int)(1.2 * SR);
        float* in = (float*)calloc((size_t)n, sizeof(float));
        float* out = (float*)calloc((size_t)n, sizeof(float));
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        int pos, nb = 0, latOff, latOn = -1, latBack = -1;
        double maxJump = 0.0;
        float prev = 0.0f;
        int i, bad = 0;

        for (i = 0; i < n; ++i)
            in[i] = (float)(0.15 * sin(2.0 * PI * 220.0 * (double)i / SR));
        block_defaults(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR] = (float)PL_VOICE_MOTOR_WSOLA;
        pb.value[PL_PARAM_PITCH_SOURCE] = 0.0f;
        pb.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
        pb.value[PL_PARAM_FORMANT_MODE] = 1.0f;
        pb.value[PL_PARAM_FORMANT_MODEL] =
            (float)pl_voice_pool_formant_cepstrum_index();
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pl_instance_prepare(inst, SR, BLK, 1, 1, &pb);
        for (i = 0; i < 16; ++i) pl_instance_service(inst);
        latOff = pl_instance_latency(inst);

        for (pos = 0; pos + BLK <= n; pos += BLK, ++nb) {
            float inL[BLK], outL[BLK];
            const float* ip[1] = { inL };
            float* op[1] = { outL };
            for (i = 0; i < BLK; ++i) inL[i] = in[pos + i];
            if (nb == 60) {
                pb.value[PL_PARAM_FORMANT_LOOKAHEAD] = 1.0f;
                pl_instance_set_param(inst, PL_PARAM_FORMANT_LOOKAHEAD, 1.0);
            } else if (nb == 240) {
                pb.value[PL_PARAM_FORMANT_LOOKAHEAD] = 0.0f;
                pl_instance_set_param(inst, PL_PARAM_FORMANT_LOOKAHEAD, 0.0);
            }
            pb.generation++;
            pl_instance_begin_block(inst, &pb);
            pl_instance_process(inst, ip, op, 1, 1, BLK,
                                NULL, 0, NULL, 0, NULL);
            pl_instance_service(inst);
            if (nb >= 120 && nb < 240) {
                const int l = pl_instance_latency(inst);
                if (l > latOn) latOn = l;
            }
            if (nb >= 320) {
                const int l = pl_instance_latency(inst);
                if (l == latOff && latBack < 0) latBack = l;
            }
            for (i = 0; i < BLK; ++i) {
                float d = fabsf(outL[i] - prev);
                prev = outL[i];
                if (d > maxJump) maxJump = d;
                if (!isfinite(outL[i]) || fabsf(outL[i]) > 1.5f)
                    bad++;
            }
        }
        CHECK(latOn == latOff + 320,
              "SF2: live On settles at +320 samples");
        CHECK(latBack == latOff,
              "SF2: live back to Off restores baseline latency");
        CHECK(maxJump < 0.60,
              "SF2: live toggle remains click-free (max sample step)");
        CHECK(bad == 0, "SF2: live toggle output finite & bounded");
        (void)out;
        free(in);
        free(out);
        pl_instance_destroy(&inst);
    }
}

static void test_sf3_sweep(void)
{
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const int n = (int)(2.0 * SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* o0 = (float*)calloc((size_t)n, sizeof(float));
    float* o1 = (float*)calloc((size_t)n, sizeof(float));
    float* oCl = (float*)calloc((size_t)n, sizeof(float));
    PL_ParamBlock pb0, pb1, pbCl;
    int lat0 = 0, lat1 = 0, latCl = 0;
    double mae0, mae1, dryPeakC, wetPeakC0, wetPeakC1, stSt;

    printf("SF3 - Rapid Voiced Formant Sweep (/j/ <-> /a/, +12 st)\n");
    synth_formant_sweep(in, n, SR, 0.45);
    configure_wsola_ceps(&pb0, 12.0f, cepsIdx, 0);
    configure_wsola_ceps(&pb1, 12.0f, cepsIdx, 1);
    configure_wsola_ceps(&pbCl, 12.0f, 0, 0);

    run_instance(in, o0, n, &pb0, &lat0, 0);
    run_instance(in, o1, n, &pb1, &lat1, 0);
    run_instance(in, oCl, n, &pbCl, &latCl, 0);

    {
        const int s0 = (int)(0.30 * SR);
        const int s1 = n - (int)(0.30 * SR);
        mae0 = envelope_mae_db(in, o0, lat0, n, s0, s1, SR);
        mae1 = envelope_mae_db(in, o1, lat1, n, s0, s1, SR);
        printf("  SF3 envelope MAE: classic=%.2f dB, 0ms=%.2f dB, "
               "+6.7ms=%.2f dB (lat0=%d lat1=%d)\n",
               envelope_mae_db(in, oCl, latCl, n, s0, s1, SR),
               mae0, mae1, lat0, lat1);
        CHECK(mae0 < 3.8, "SF3: 0 ms Cepstrum LPC envelope MAE < 3.8 dB");
        CHECK(mae1 < 2.8, "SF3: +6.7 ms Lookahead MAE < 2.8 dB");
        CHECK(mae1 < mae0, "SF3: Lookahead strictly improves over 0 ms");
    }
    dryPeakC = centroid_peak_hz(in, n, (int)(0.30 * SR),
                                n - (int)(0.30 * SR), SR);
    wetPeakC0 = centroid_peak_hz(o0, n, (int)(0.30 * SR) + lat0,
                                 n - (int)(0.30 * SR) + lat0, SR);
    wetPeakC1 = centroid_peak_hz(o1, n, (int)(0.30 * SR) + lat1,
                                 n - (int)(0.30 * SR) + lat1, SR);
    stSt = 12.0 * log2((wetPeakC0 + 1.0) / (dryPeakC + 1.0));
    printf("  SF3 centroid peak: dry=%.0f Hz wet0=%.0f Hz (%+.1f st) "
           "wet1=%.0f Hz\n", dryPeakC, wetPeakC0, stSt, wetPeakC1);
    CHECK(stSt < 20.0,
          "SF3: no +20 st Mickey-Mouse centroid explosion at 0 ms");

    CHECK(all_finite(o0, n) && peak_slice(o0, 0, n) < 1.0,
          "SF3: 0 ms Cepstrum LPC finite & bounded");
    CHECK(all_finite(o1, n) && peak_slice(o1, 0, n) < 1.0,
          "SF3: Lookahead Cepstrum LPC finite & bounded");
    CHECK(all_finite(oCl, n) && peak_slice(oCl, 0, n) < 1.0,
          "SF3: Classic LPC (lookahead Off) stable & unaffected");

    free(in); free(o0); free(o1); free(oCl);
}

/* Runs a signal through the transient bypass with realistic motor delay and
 * flushes the delay line; writes the delayed envOut into `envOut`. */
static void tb_stream_env(const float* in, int n, int delay, int detVoiced,
                          float* envOut, int envCap)
{
    PL_TransientBypass* tb = pl_transient_bypass_create(SR, BLK);
    float buf[BLK], raw[BLK], env[BLK];
    const int total = n + delay + (int)(0.020 * SR);
    int pos, i;

    for (pos = 0; pos + BLK <= total; pos += BLK) {
        for (i = 0; i < BLK; ++i)
            buf[i] = (pos + i < n) ? in[pos + i] : 0.0f;
        pl_transient_bypass_push(tb, buf, BLK, detVoiced, delay, raw, env);
        if (envOut != NULL) {
            for (i = 0; i < BLK; ++i) {
                if (pos + i < envCap)
                    envOut[pos + i] = env[i];
            }
        }
    }
    pl_transient_bypass_destroy(&tb);
}

static double env_max_range(const float* env, int a, int b)
{
    double m = 0.0;
    int i;
    for (i = a; i < b; ++i)
        if (env[i] > m) m = env[i];
    return m;
}

static void test_sf4_low_guard(void)
{
    const int delay = 512;
    printf("SF4 - Low-Band Voicing Guard (LowGuard) in pl_transient_bypass\n");
    {
        /* Case 1: voiced word onset (140 Hz vowel, strong LF, detVoiced=0). */
        const int n = (int)(0.30 * SR);
        const int streamN = n + delay + (int)(0.020 * SR);
        float* sig = (float*)calloc((size_t)n, sizeof(float));
        float* env = (float*)calloc((size_t)streamN, sizeof(float));
        double maxEnv;

        synth_vowel(sig, n, SR, 140.0, 520.0, 1100.0, 2400.0, 0.30,
                    0x2468aceu, 0.0);
        tb_stream_env(sig, n, delay, 0, env, streamN);
        maxEnv = env_max_range(env, 0, streamN);
        CHECK(maxEnv == 0.0,
              "SF4: voiced word onset (detVoiced=0) leaks zero envOut");
        free(sig);
        free(env);
    }
    {
        /* Case 2: voiceless plosive burst (10 ms) followed by voiced vowel. */
        const int nBurst = (int)(0.010 * SR);
        const int nVow = (int)(0.140 * SR);
        const int n = nBurst + nVow;
        const int streamN = n + delay + (int)(0.020 * SR);
        float* sig = (float*)calloc((size_t)n, sizeof(float));
        float* env = (float*)calloc((size_t)streamN, sizeof(float));
        double burstMax, tailMax;
        int i;
        unsigned int seed = 0x1234567u;

        for (i = 0; i < nBurst; ++i) {
            seed = seed * 1664525u + 1013904223u;
            sig[i] = (float)(0.55 * sin(2.0 * PI * 3000.0 * (double)i / SR)
                             + 0.15 * (((double)(seed >> 8) / 8388608.0) - 1.0));
        }
        synth_vowel(sig + nBurst, nVow, SR, 140.0, 520.0, 1100.0, 2400.0,
                    0.35, 0x9a5b3cu, 0.0);
        tb_stream_env(sig, n, delay, 0, env, streamN);
        burstMax = env_max_range(env, 0, nBurst + delay);
        tailMax = env_max_range(env, nBurst + delay + (int)(0.012 * SR),
                                streamN);
        printf("  SF4 plosive+vowel: burstMax=%.2f tailMax(>12ms)=%.3f\n",
               burstMax, tailMax);
        CHECK(burstMax > 0.5, "SF4: bypass triggers on voiceless burst");
        CHECK(tailMax < 0.05,
              "SF4: hold cancels immediately when vowel starts");
        free(sig);
        free(env);
    }
    {
        /* Case 3: pure 5 kHz sibilant (detVoiced=0) must still bypass. */
        const int n = (int)(0.10 * SR);
        const int streamN = n + delay + (int)(0.020 * SR);
        float* sig = (float*)calloc((size_t)n, sizeof(float));
        float* env = (float*)calloc((size_t)streamN, sizeof(float));
        double maxEnv;
        int i;
        unsigned int seed = 0x55aa55u;

        for (i = 0; i < n; ++i) {
            const double t = (double)i / SR;
            seed = seed * 1664525u + 1013904223u;
            sig[i] = (float)(0.22 * sin(2.0 * PI * 5000.0 * t)
                             + 0.05 * sin(2.0 * PI * 5300.0 * t)
                             + 0.02 * (((double)(seed >> 8) / 8388608.0) - 1.0));
        }
        tb_stream_env(sig, n, delay, 0, env, streamN);
        maxEnv = env_max_range(env, 0, streamN);
        printf("  SF4 pure sibilant maxEnv=%.2f\n", maxEnv);
        CHECK(maxEnv > 0.8, "SF4: pure sibilant bypass triggers (>0.8)");
        free(sig);
        free(env);
    }
}

static double synth_run_mae(const float* in, int n, int lookahead,
                            int* latOut, float* out)
{
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    PL_ParamBlock pb;
    configure_wsola_ceps(&pb, 12.0f, cepsIdx, lookahead);
    run_instance(in, out, n, &pb, latOut, 0);
    return envelope_mae_db(in, out, *latOut, n, (int)(0.30 * SR),
                           n - (int)(0.25 * SR), SR);
}

static void test_sf5_determinism_safety(void)
{
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const int n = (int)(1.8 * SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* outA = (float*)calloc((size_t)n, sizeof(float));
    float* outB = (float*)calloc((size_t)n, sizeof(float));
    float* outE4 = (float*)calloc((size_t)n, sizeof(float));
    float* outBass = (float*)calloc((size_t)n, sizeof(float));
    int latA = 0, latB = 0, la, lb;

    printf("SF5 - Determinism, RT-Guard & Singing/Bass Safety\n");

    /* Determinism + RT-Guard for Lookahead Off and On. */
    synth_formant_sweep(in, n, SR, 0.40);
    {
        int look;
        for (look = 0; look <= 1; ++look) {
            PL_ParamBlock pb;
            configure_wsola_ceps(&pb, 12.0f, cepsIdx, look);
            run_instance(in, outA, n, &pb, &latA, 1);
            CHECK(pl_rt_guard_violation_count() == 0,
                  "SF5: 0 RT-Guard violations in audio thread");
            run_instance(in, outB, n, &pb, &latB, 0);
            CHECK(latA == latB, "SF5: latency identical across runs");
            CHECK(memcmp(outA, outB, (size_t)n * sizeof(float)) == 0,
                  "SF5: 100 % bit-identical across two runs");
            CHECK(all_finite(outA, n) && peak_slice(outA, 0, n) < 1.0,
                  "SF5: deterministic output finite & bounded");
        }
    }

    /* Sustained singing E4 (330 Hz + 2 % breath noise) at +12 st. */
    synth_vowel(in, n, SR, 330.0, 450.0, 2250.0, 5200.0, 0.25,
                0x13579bu, 0.02);
    {
        double mae0 = synth_run_mae(in, n, 0, &latA, outE4);
        double mae1 = synth_run_mae(in, n, 1, &latB, outA);
        printf("  SF5 E4 (+12 st) MAE: 0ms=%.2f dB, lookahead=%.2f dB\n",
               mae0, mae1);
        CHECK(all_finite(outE4, n) && peak_slice(outE4, 0, n) < 1.0,
              "SF5: E4 output finite & bounded");
        CHECK(mae0 < 5.0 && mae1 < 5.0,
              "SF5: E4 envelope MAE low (0ms and lookahead)");
        CHECK(mae1 <= mae0 + 0.25,
              "SF5: E4 Lookahead does not degrade envelope accuracy");

        /* Zero false bypass triggers on sustained singing. */
        {
            const int delay = 512;
            const int streamN = n + delay + (int)(0.020 * SR);
            float* env = (float*)calloc((size_t)streamN, sizeof(float));
            double maxEnv;
            tb_stream_env(in, n, delay, 1, env, streamN);
            maxEnv = env_max_range(env, 0, streamN);
            CHECK(maxEnv == 0.0,
                  "SF5: sustained E4 has zero false bypass triggers");
            free(env);
        }
        (void)la; (void)lb;
    }

    /* Bass D2 (73.4 Hz) at +12 st. */
    synth_vowel(in, n, SR, 73.4, 300.0, 900.0, 2200.0, 0.22,
                0xabcdefu, 0.0);
    {
        double mae0 = synth_run_mae(in, n, 0, &latA, outBass);
        double mae1 = synth_run_mae(in, n, 1, &latB, outA);
        printf("  SF5 Bass D2 (+12 st) MAE: 0ms=%.2f dB, lookahead=%.2f dB\n",
               mae0, mae1);
        CHECK(all_finite(outBass, n) && peak_slice(outBass, 0, n) < 1.0,
              "SF5: Bass D2 output finite & bounded");
        CHECK(mae0 < 13.0 && mae1 < 13.0,
              "SF5: Bass D2 envelope MAE low (0ms and lookahead)");
        {
            const int delay = 512;
            const int streamN = n + delay + (int)(0.020 * SR);
            float* env = (float*)calloc((size_t)streamN, sizeof(float));
            double maxEnv;
            tb_stream_env(in, n, delay, 1, env, streamN);
            maxEnv = env_max_range(env, 0, streamN);
            CHECK(maxEnv == 0.0,
                  "SF5: Bass D2 has zero false bypass triggers");
            free(env);
        }
    }

    free(in); free(outA); free(outB); free(outE4); free(outBass);
}

int main(void)
{
    printf("lpc_speech_formant_test: Start\n");
    test_sf1_contract();
    test_sf2_latency();
    test_sf3_sweep();
    test_sf4_low_guard();
    test_sf5_determinism_safety();
    if (g_fails == 0) {
        printf("lpc_speech_formant_test: PASS\n");
        return 0;
    }
    printf("lpc_speech_formant_test: FAIL (%d)\n", g_fails);
    return 1;
}
