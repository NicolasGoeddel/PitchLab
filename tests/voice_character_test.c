/*
 * PitchLab - WP-110: Voice Character (Residual-Timbre-Shaping) Tests.
 *
 * VC1  exakter bit-identischer Bypass (direkt + End-to-End)
 * VC2  register-spezifische akustische Richtung (Bass vs. Sopran)
 * VC3  aktiv in Formant Preserve UND Flat auf PL_Instance, 0 ms Latenz
 * VC4  16-Stimmen-Skalierung, Slot-Determinismus und Wiederholbarkeit
 * VC5  Stress: Live-Toggle 0 <-> 100 %, 44.1/48/96 kHz, Motorwechsel
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_voice_pool.h"
#include "pl_humanize.h"
#include "pl_voice_char.h"
#include "pl_lpc.h"
#include "pl_fft.h"
#include "support/pl_rt_guard.h"

#define VC_PI   ( 3.14159265358979323846 )
#define VC_SR   ( 48000.0 )
#define VC_SR_I ( 48000 )
#define VC_BLK  ( 128 )
#define VC_IBLK ( 256 )

static int g_fail = 0;

static void check(const char* tag, int ok, const char* detail)
{
    printf("[%s] %s%s%s\n", ok ? "PASS" : "FAIL", tag,
           detail != NULL ? " : " : "", detail != NULL ? detail : "");
    if (!ok)
        g_fail++;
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

static double dft_mag(const float* x, int n, double sr, double freq)
{
    double re = 0.0, im = 0.0;
    const double w = 2.0 * VC_PI * freq / sr;
    int i;
    for (i = 0; i < n; ++i) {
        const double a = w * (double)i;
        re += (double)x[i] * cos(a);
        im -= (double)x[i] * sin(a);
    }
    return 2.0 * sqrt(re * re + im * im) / (double)(n > 0 ? n : 1);
}

static double band_db(const float* x, int s0, int s1, double sr,
                      double fLo, double fHi)
{
    const int N = 4096;
    const int N2 = N / 2;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N2 + 1),
                                               sizeof(float_complex));
    double* psd = (double*)calloc((size_t)(N2 + 1), sizeof(double));
    const double df = sr / (double)N;
    double band = 1.0e-30;
    int pos, i, nFr = 0;

    if (td == NULL || fd == NULL || psd == NULL) {
        free(td); free(fd); free(psd);
        return -200.0;
    }
    pl_rfft_create(&fft, N);
    for (pos = s0; pos + N <= s1; pos += 1024) {
        for (i = 0; i < N; ++i)
            td[i] = (float)((double)x[pos + i] * 0.5
                    * (1.0 - cos(2.0 * VC_PI * (double)i / (double)N)));
        pl_rfft_forward(fft, td, fd);
        for (i = 0; i <= N2; ++i) {
            const double re = (double)crealf(fd[i]);
            const double im = (double)cimagf(fd[i]);
            psd[i] += re * re + im * im;
        }
        nFr++;
    }
    for (i = 1; i <= N2; ++i) {
        const double f = (double)i * df;
        if (f >= fLo && f < fHi)
            band += psd[i] / (double)(nFr > 0 ? nFr : 1);
    }
    pl_rfft_destroy(&fft);
    free(td); free(fd); free(psd);
    return 10.0 * log10(band);
}

/* Mittlere spektrale Dichte (dB/Bin) in einem Band - fuer Vergleiche
 * zwischen unterschiedlich breiten Baendern (Luftband vs. >10-kHz-Hiss). */
static double band_density_db(const float* x, int s0, int s1, double sr,
                              double fLo, double fHi)
{
    const double df = sr / 4096.0;
    const double nBins = (fHi > fLo) ? (fHi - fLo) / df : 1.0;
    return band_db(x, s0, s1, sr, fLo, fHi)
         - 10.0 * log10((nBins > 1.0) ? nBins : 1.0);
}

static void make_bass_pulse(float* buf, int n, double sr)
{
    /* Glottal pulse train at 90 Hz with odd harmonics only; asymmetric grit
     * must create even harmonics, fry must create a 45 Hz sub-period. */
    const double f0 = 90.0;
    int i;
    for (i = 0; i < n; ++i) {
        const double w = 2.0 * VC_PI * f0 * (double)i / sr;
        double s = 0.28 * sin(w)
                 + 0.12 * sin(3.0 * w)
                 + 0.07 * sin(5.0 * w)
                 + 0.04 * sin(7.0 * w)
                 + 0.02 * sin(9.0 * w);
        buf[i] = (float)s;
    }
}

static void make_soprano_pulse(float* buf, int n, double sr)
{
    /* 520 Hz harmonic pulse train plus a low 260 Hz reference component so
     * the 150..400 Hz band has a meaningful denominator. */
    const double f0 = 520.0;
    int i, h;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / sr;
        double s = 0.10 * sin(2.0 * VC_PI * 260.0 * t);
        for (h = 1; h <= 9; ++h)
            s += 0.12 * sin(2.0 * VC_PI * (double)h * f0 * t) / (double)h;
        buf[i] = (float)s;
    }
}

static void process_blocks(PL_VoiceChar* vc, float* buf, int n,
                           float amount, float f0, int voiced,
                           int nActive, float humVar)
{
    int pos;
    (void)humVar; /* WP-110b: Per-Stimme-Zufall kommt jetzt aus pl_humanize. */
    for (pos = 0; pos + VC_BLK <= n; pos += VC_BLK)
        pl_voice_char_process(vc, buf + pos, VC_BLK, amount, f0, voiced,
                              nActive, 0.0f, 0.0f, 0.0f);
    if (n - pos > 0)
        pl_voice_char_process(vc, buf + pos, n - pos, amount, f0, voiced,
                              nActive, 0.0f, 0.0f, 0.0f);
}

/* ------------------------------------------------------------------ */
/* VC1 - exakter bit-identischer Bypass                               */
/* ------------------------------------------------------------------ */
static void test_vc1_bypass(void)
{
    float in[VC_BLK], out[VC_BLK];
    int i, bad;
    char det[160];

    for (i = 0; i < VC_BLK; ++i)
        in[i] = (float)(0.31 * sin(2.0 * VC_PI * 123.0 * (double)i / VC_SR));
    memcpy(out, in, sizeof(out));
    {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, 0, VC_SR);
        pl_voice_char_process(&vc, out, VC_BLK, 0.0f, 90.0f, 1, 1,
                              0.0f, 0.0f, 0.0f);
    }
    bad = (memcmp(in, out, sizeof(out)) != 0);
    snprintf(det, sizeof(det), "memcmp=%d", bad);
    check("VC1a", bad == 0, det);

    /* amount <= 1e-6 ebenfalls exakt unberuehrt */
    memcpy(out, in, sizeof(out));
    {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, 3, VC_SR);
        pl_voice_char_process(&vc, out, VC_BLK, 1.0e-7f, 520.0f, 1, 4,
                              0.0f, 0.0f, 0.0f);
    }
    check("VC1b", memcmp(in, out, sizeof(out)) == 0,
          "amount 1e-7 -> memcmp == 0");
}

static int cmp_float_bufs(const float* a, const float* b, int n, double* maxDiff)
{
    double mx = 0.0;
    int i;
    for (i = 0; i < n; ++i) {
        const double d = fabs((double)a[i] - (double)b[i]);
        if (!isfinite(a[i]) || !isfinite(b[i]))
            return 0;
        if (d > mx)
            mx = d;
    }
    if (maxDiff != NULL)
        *maxDiff = mx;
    return mx == 0.0;
}

/* ------------------------------------------------------------------ */
/* VC2 - register-spezifische akustische Richtung                     */
/* ------------------------------------------------------------------ */
static void test_vc2_registers(void)
{
    enum { N = VC_SR_I * 2 }; /* 2 s */
    static float in[N];
    static float out[N];
    double ratioFry, ratioH2, ratioH3, lowIn, lowOut, diffLow;
    double peak = 0.0;
    int i, bad = 0;
    static float lowInBuf[N], lowOutBuf[N];
    double preA = pl_lpc_preemphasis_alpha(VC_SR);
    double hfShare = 0.0, airDelta = 0.0, hissRel = 0.0;
    char det[240];

    /* Hilfsfunktionen: 800-Hz-Pivot exakt 0 dB, Bass/Sopran-Richtung. */
    {
        static const float tilts[5] = { -12.0f, -6.0f, 0.0f, 6.0f, 12.0f };
        double maxErr = 0.0;
        int k;
        for (k = 0; k < 5; ++k) {
            const double e = fabs((double)pl_voice_char_tilt_mag_db(
                tilts[k], 800.0f, VC_SR));
            if (e > maxErr) maxErr = e;
        }
        snprintf(det, sizeof(det),
                 "max |mag(800 Hz)| = %.4f dB, tilt(90)=%.2f dB, "
                 "tilt(520)=%.2f dB",
                 maxErr,
                 pl_voice_char_tilt_db(1.0f, 90.0f, 0.0f),
                 pl_voice_char_tilt_db(1.0f, 520.0f, 0.0f));
        check("VC2f tilt pivot/helpers",
              maxErr < 0.05
              && pl_voice_char_tilt_db(1.0f, 90.0f, 0.0f) > 0.0f
              && pl_voice_char_tilt_db(1.0f, 520.0f, 0.0f) < 0.0f,
              det);
    }

    /* --- Bass 90 Hz --- */
    make_bass_pulse(in, N, VC_SR);
    memcpy(out, in, sizeof(out));
    {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, 0, VC_SR);
        process_blocks(&vc, out, N, 1.0f, 90.0f, 1, 1, 0.5f);
    }
    for (i = 0; i < N; ++i) {
        if (!isfinite(out[i])) bad++;
        if (fabsf(out[i]) > peak) peak = fabsf(out[i]);
    }
    {
        const int s0 = (int)(0.5 * VC_SR);
        const int len = (int)VC_SR;
        const double h1 = dft_mag(out + s0, len, VC_SR, 90.0) + 1e-12;
        const double h2 = dft_mag(out + s0, len, VC_SR, 180.0);
        const double h3 = dft_mag(out + s0, len, VC_SR, 270.0);
        const double sub = dft_mag(out + s0, len, VC_SR, 45.0);
        ratioFry = sub / h1;
        ratioH2 = h2 / h1;
        ratioH3 = h3 / h1;
    }
    /* De-Emphasis-Roundtrip (wie am Ausgang von pl_lpc_synthesize) und
     * Tiefton-Band 20..150 Hz vergleichen. */
    {
        double di = 0.0, dout = 0.0;
        for (i = 0; i < N; ++i) {
            di = (double)in[i] + preA * di;
            dout = (double)out[i] + preA * dout;
            lowInBuf[i] = (float)di;
            lowOutBuf[i] = (float)dout;
        }
    }
    lowIn = band_db(lowInBuf, (int)(0.5 * VC_SR), N, VC_SR, 20.0, 150.0);
    lowOut = band_db(lowOutBuf, (int)(0.5 * VC_SR), N, VC_SR, 20.0, 150.0);
    diffLow = lowOut - lowIn;
    {
        const int s0 = (int)(0.5 * VC_SR);
        const double hf = band_db(out, s0, N, VC_SR, 4000.0, 12000.0);
        const double all = band_db(out, s0, N, VC_SR, 20.0, 12000.0);
        hfShare = hf - all;
    }
    snprintf(det, sizeof(det),
             "H2/H1=%.4f H3/H1=%.4f f0/2=%.4f peak=%.3f lowDelta=%+.2f dB "
             "hfShare=%+.1f dB bad=%d",
             ratioH2, ratioH3, ratioFry, peak, diffLow, hfShare, bad);
    check("VC2a Bass 90Hz", bad == 0 && peak < 2.0f
          && (ratioH2 > 0.002 || ratioH3 > 0.02)
          && ratioFry > 0.002 && diffLow < 2.0
          && hfShare < -30.0, det);

    /* --- Soprano 520 Hz --- */
    make_soprano_pulse(in, N, VC_SR);
    memcpy(out, in, sizeof(out));
    {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, 0, VC_SR);
        process_blocks(&vc, out, N, 1.0f, 520.0f, 0, 1, 0.5f);
    }
    for (i = 0; i < N; ++i)
        if (!isfinite(out[i])) bad++;
    {
        const int s0 = (int)(0.5 * VC_SR);
        const double loIn = band_db(in, s0, N, VC_SR, 150.0, 400.0);
        const double hiIn = band_db(in, s0, N, VC_SR, 2500.0, 5000.0);
        const double loOut = band_db(out, s0, N, VC_SR, 150.0, 400.0);
        const double hiOut = band_db(out, s0, N, VC_SR, 2500.0, 5000.0);
        const double dTilt = (hiOut - loOut) - (hiIn - loIn);
        snprintf(det, sizeof(det),
                 "tilt high/low delta=%+.2f dB (voiced=0)", dTilt);
        check("VC2b Soprano tilt", dTilt < -1.0, det);
    }

    /* Breath: voiced=1 > voiced=0 im Luftband 2..6.5 kHz, kein >10-kHz-Hiss.
     * Der Hauch liegt als pre-emphasiertes Residuum vor; fuer die
     * Spektrum-Bewertung wird wie in pl_lpc_synthesize de-emphasiert. */
    {
        static float out1[N];
        static float out0[N];
        static float de1[N];
        static float de0[N];
        PL_VoiceChar vc1, vc0;
        double hi0, hi1, peak1 = 0.0, tail;
        int s0 = (int)(0.5 * VC_SR);
        int len = VC_SR / 2;
        memcpy(out1, in, sizeof(out1));
        memcpy(out0, in, sizeof(out0));
        pl_voice_char_prepare(&vc1, 0, VC_SR);
        pl_voice_char_prepare(&vc0, 0, VC_SR);
        process_blocks(&vc1, out1, N, 1.0f, 520.0f, 1, 1, 0.5f);
        process_blocks(&vc0, out0, N, 1.0f, 520.0f, 0, 1, 0.5f);
        for (i = 0; i < N; ++i) {
            if (!isfinite(out1[i])) bad++;
            if (fabsf(out1[i]) > peak1) peak1 = fabsf(out1[i]);
        }
        {
            double d1 = 0.0, d0 = 0.0;
            for (i = 0; i < N; ++i) {
                d1 = (double)out1[i] + preA * d1;
                d0 = (double)out0[i] + preA * d0;
                de1[i] = (float)d1;
                de0[i] = (float)d0;
                out[i] = (float)(d1 - d0); /* reiner Hauch-Anteil */
            }
        }
        hi0 = band_db(de0, s0, s0 + len, VC_SR, 2000.0, 6500.0);
        hi1 = band_db(de1, s0, s0 + len, VC_SR, 2000.0, 6500.0);
        airDelta = hi1 - hi0;
        hissRel = band_density_db(out, s0, s0 + len, VC_SR,
                                  10000.0, 20000.0)
                - band_density_db(out, s0, s0 + len, VC_SR,
                                  2000.0, 6500.0);
        snprintf(det, sizeof(det),
                 "air(2-6.5k) voiced1-voiced0=%+.2f dB hiss(>10k)-air=%+.1f dB "
                 "peak=%.3f", airDelta, hissRel, peak1);
        check("VC2c Soprano breath", airDelta > 0.2 && hissRel < -3.5
              && peak1 < 2.0f, det);

        /* voiced=0: Stille + Ausklang -> kein Rausch-Schwanz (< -80 dBFS). */
        {
            enum { T = VC_SR_I / 2 };
            float zeros[T];
            static float tailBuf[T];
            memset(zeros, 0, sizeof(zeros));
            memset(tailBuf, 0, sizeof(tailBuf));
            /* ~0.25 s Ausklingen, dann 0.25 s messen. */
            process_blocks(&vc0, zeros, T, 1.0f, 520.0f, 0, 1, 0.5f);
            memcpy(tailBuf, zeros, sizeof(tailBuf));
            tail = rms_of(tailBuf + VC_SR_I / 4, VC_SR_I / 4);
            snprintf(det, sizeof(det), "unvoiced tail RMS=%.3e", tail);
            check("VC2d voiced=0 no noise", tail < 1.0e-4, det);
        }
        /* Frischer Zustand, voicing=0, Nullsignal -> exakt Null. */
        {
            float z[VC_BLK];
            PL_VoiceChar vz;
            memset(z, 0, sizeof(z));
            pl_voice_char_prepare(&vz, 0, VC_SR);
            pl_voice_char_process(&vz, z, VC_BLK, 1.0f, 520.0f, 0, 1,
                                  0.0f, 0.0f, 0.0f);
            i = 0;
            {
                int k;
                for (k = 0; k < VC_BLK; ++k)
                    if (z[k] != 0.0f) i = 1;
            }
            check("VC2e voiced=0 zero input", i == 0, "output == 0");
        }
    }
}

/* ------------------------------------------------------------------ */
/* PL_Instance-Render-Helfer fuer VC1/VC3/VC4/VC5                     */
/* ------------------------------------------------------------------ */
typedef struct {
    int   motor;
    int   formantMode;
    int   formantModel;
    float voiceCharacterPct;
    float humanizePct;
    int   maxVoices;
    int   stackFill;
    int   slots[PL_STACK_MAX_SLOTS];
    int   settleServices;
} VcCfg;

static void vc_default_cfg(VcCfg* c)
{
    int i;
    memset(c, 0, sizeof(*c));
    c->motor = PL_VOICE_MOTOR_WSOLA;
    c->formantMode = 1;
    c->formantModel = 0;
    c->voiceCharacterPct = 0.0f;
    /* WP-110b: Voice Character ist mit Humanize Amount verkoppelt; die
     * Engine-Tests aktivieren den Humanizer deshalb mit 100 %. */
    c->humanizePct = 100.0f;
    c->maxVoices = 3;
    c->stackFill = 0;
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        c->slots[i] = PL_STACK_SLOT_OFF;
    c->slots[0] = -12;
    c->slots[1] = 0;
    c->slots[2] = 12;
    c->settleServices = 16;
}

static void vc_cfg_block(const VcCfg* c, PL_ParamBlock* b)
{
    int i;
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FIXED_STACK;
    b->value[PL_PARAM_PITCH_SEMITONES] = 0.0f;
    b->value[PL_PARAM_FFT_SIZE] = 0.0f;
    b->value[PL_PARAM_OVERSAMPLING] = 0.0f;
    b->value[PL_PARAM_GLIDE_MS] = 0.0f;
    b->value[PL_PARAM_DRY_WET] = 100.0f;
    b->value[PL_PARAM_ENGINE_MOTOR] = (float)c->motor;
    b->value[PL_PARAM_FORMANT_MODE] = (float)c->formantMode;
    b->value[PL_PARAM_FORMANT_MODEL] = (float)c->formantModel;
    b->value[PL_PARAM_VOICE_CHARACTER] = c->voiceCharacterPct;
    b->value[PL_PARAM_HUMANIZE_AMOUNT] = c->humanizePct;
    b->value[PL_PARAM_MAX_VOICES] = (float)c->maxVoices;
    b->value[PL_PARAM_STACK_FILL] = (float)c->stackFill;
    for (i = 0; i < PL_STACK_MAX_SLOTS; ++i)
        b->value[PL_PARAM_STACK_SLOT_1 + i] = (float)c->slots[i];
}

static PL_Instance* vc_make_instance(const VcCfg* c)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    int i;
    if (s == NULL)
        return NULL;
    vc_cfg_block(c, &b);
    if (pl_instance_prepare(s, VC_SR, VC_IBLK, 2, 2, &b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    pl_instance_set_param(s, PL_PARAM_MAX_VOICES, (double)c->maxVoices);
    pl_instance_set_motor(s, c->motor);
    pl_instance_set_formant_mode(s, c->formantMode);
    for (i = 0; i < c->settleServices; ++i)
        pl_instance_service(s);
    return s;
}

static void vc_pump_instance(PL_Instance* s, const float* in, float* out,
                             int n, int blockSize, int skipBlocks)
{
    int pos, bi = 0, i;
    PL_ParamBlock b;
    PL_MidiOutEvent oev[4];
    PL_InstanceState st;

    for (pos = 0; pos + blockSize <= n; pos += blockSize, ++bi) {
        float outL[VC_IBLK], outR[VC_IBLK];
        const float* ip[2];
        float* op[2];
        int nOutEv = 0;
        for (i = 0; i < blockSize; ++i) {
            outL[i] = 0.0f;
            outR[i] = 0.0f;
        }
        ip[0] = in + pos; ip[1] = in + pos;
        op[0] = outL; op[1] = outR;
        pl_instance_state_get(s, &st);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            b.value[i] = st.param[i];
        b.generation = (unsigned)(bi + 1);
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)ip, op, 2, 2,
                            blockSize, NULL, 0, oev, 4, &nOutEv);
        pl_instance_service(s);
        if (bi >= skipBlocks && out != NULL) {
            for (i = 0; i < blockSize; ++i)
                out[pos + i] = outL[i];
        }
    }
}

static void vc_render_cfg(const float* in, float* out, int n,
                          const VcCfg* c, int* latOut)
{
    PL_Instance* s = vc_make_instance(c);
    if (s == NULL) {
        memset(out, 0, (size_t)n * sizeof(float));
        if (latOut != NULL) *latOut = -1;
        return;
    }
    vc_pump_instance(s, in, out, n, VC_IBLK, 0);
    if (latOut != NULL)
        *latOut = pl_instance_latency(s);
    pl_instance_destroy(&s);
}

static void make_voice_signal(float* buf, int n, double f0, double sr)
{
    int i, h;
    for (i = 0; i < n; ++i) {
        const double ph = 2.0 * VC_PI * f0 * (double)i / sr;
        double s = 0.0;
        for (h = 1; h <= 20; ++h) {
            if ((double)h * f0 > 0.42 * sr) break;
            s += sin((double)h * ph) / ((double)h * (double)h * 0.35 + 1.0);
        }
        buf[i] = (float)(s * 0.30);
    }
}

/* ------------------------------------------------------------------ */
/* VC1 End-to-End: 0 % deterministisch, Formant=Off exakt identisch   */
/* ------------------------------------------------------------------ */
static void test_vc1_e2e(void)
{
    enum { N = VC_SR_I * 6 / 5 }; /* 1.2 s */
    static float in[N];
    static float out0a[N];
    static float out0b[N];
    static float outOff0[N];
    static float outOff100[N];
    const int ceps = pl_voice_pool_formant_cepstrum_index();
    VcCfg c;
    int lat0 = -1, lat1 = -1;
    double mx = 0.0;
    char det[200];

    make_voice_signal(in, N, 220.0, VC_SR);

    /* WSOLA + Cepstrum LPC Preserve, 0 % -> deterministisch identisch */
    vc_default_cfg(&c);
    c.motor = PL_VOICE_MOTOR_WSOLA;
    c.formantMode = 1;
    c.formantModel = ceps;
    c.voiceCharacterPct = 0.0f;
    vc_render_cfg(in, out0a, N, &c, &lat0);
    vc_render_cfg(in, out0b, N, &c, &lat1);
    check("VC1c e2e 0% deterministic",
          cmp_float_bufs(out0a, out0b, N, &mx) && lat0 == lat1,
          "two 0 % runs bit-identical");

    /* Formant = Off: 100 % == 0 % bit-identisch (WSOLA + PSOLA) */
    c.formantMode = 0;
    c.voiceCharacterPct = 0.0f;
    vc_render_cfg(in, outOff0, N, &c, NULL);
    c.voiceCharacterPct = 100.0f;
    vc_render_cfg(in, outOff100, N, &c, NULL);
    snprintf(det, sizeof(det), "Formant=Off maxDiff=%.6g",
             (cmp_float_bufs(outOff0, outOff100, N, &mx), mx));
    check("VC1d Formant=Off bypass", mx == 0.0, det);

    c.motor = PL_VOICE_MOTOR_PSOLA;
    c.voiceCharacterPct = 0.0f;
    vc_render_cfg(in, outOff0, N, &c, NULL);
    c.voiceCharacterPct = 100.0f;
    vc_render_cfg(in, outOff100, N, &c, NULL);
    check("VC1e Formant=Off bypass PSOLA",
          cmp_float_bufs(outOff0, outOff100, N, &mx) && mx == 0.0,
          "PSOLA Formant=Off maxDiff == 0");

    /* Humanize Amount = 0 % koppelt Voice Character komplett ab:
     * 100 % Voice Character == 0 % Baseline bit-identisch. */
    c.motor = PL_VOICE_MOTOR_WSOLA;
    c.formantMode = 1;
    c.humanizePct = 0.0f;
    c.voiceCharacterPct = 0.0f;
    vc_render_cfg(in, out0a, N, &c, NULL);
    c.voiceCharacterPct = 100.0f;
    vc_render_cfg(in, out0b, N, &c, NULL);
    snprintf(det, sizeof(det), "Humanize=0 VC=100 maxDiff=%.6g",
             (cmp_float_bufs(out0a, out0b, N, &mx), mx));
    check("VC1f Humanize=0 bypass", mx == 0.0, det);
}

/* ------------------------------------------------------------------ */
/* VC6 - Unison/Fixed-Stack: per-Stimme-Zufall + Determinismus        */
/* ------------------------------------------------------------------ */
static void test_vc6_unison_diff(void)
{
    enum { N = VC_SR_I / 2 }; /* 0.5 s */
    static float in[N];
    static float outA[4][N];
    static float outB[4][N];
    PL_HumanizeParams hp;
    float tilt[4], breath[4], grit[4];
    int pass, v, u, i;
    char det[240];

    make_voice_signal(in, N, 220.0, VC_SR);
    memset(&hp, 0, sizeof(hp));
    hp.amount = 1.0f;
    hp.voiceCharacterPct = 100.0f;

    for (pass = 0; pass < 2; ++pass) {
        PL_Humanize* h = pl_humanize_create();
        if (h == NULL) {
            check("VC6 setup", 0, "humanize");
            return;
        }
        pl_humanize_set_params(h, &hp);
        pl_humanize_prepare(h, VC_SR);
        for (v = 0; v < 4; ++v)
            pl_humanize_trigger_voice(h, v);
        for (i = 0; i < 100; ++i)
            pl_humanize_tick_frame(h, VC_BLK, 0x000Fu);
        for (v = 0; v < 4; ++v) {
            PL_HumanizeChar hc;
            PL_VoiceChar vc;
            float* dst = (pass == 0) ? outA[v] : outB[v];
            int pos;
            pl_humanize_voice_char(h, v, &hc);
            if (pass == 0) {
                tilt[v] = hc.tiltNorm;
                breath[v] = hc.breathAmt;
                grit[v] = hc.gritAmt;
            }
            memcpy(dst, in, sizeof(in));
            pl_voice_char_prepare(&vc, v, VC_SR);
            for (pos = 0; pos + VC_BLK <= N; pos += VC_BLK)
                pl_voice_char_process(&vc, dst + pos, VC_BLK, 1.0f, 220.0f,
                                      1, 4, hc.tiltNorm, hc.breathAmt,
                                      hc.gritAmt);
            if (N - pos > 0)
                pl_voice_char_process(&vc, dst + pos, N - pos, 1.0f, 220.0f,
                                      1, 4, hc.tiltNorm, hc.breathAmt,
                                      hc.gritAmt);
        }
        pl_humanize_destroy(&h);
    }

    {
        float tiltMin = tilt[0], tiltMax = tilt[0];
        float brMin = breath[0], brMax = breath[0];
        float grMin = grit[0], grMax = grit[0];
        int distinct = 1, detOk = 1;
        for (v = 1; v < 4; ++v) {
            if (tilt[v] < tiltMin) tiltMin = tilt[v];
            if (tilt[v] > tiltMax) tiltMax = tilt[v];
            if (breath[v] < brMin) brMin = breath[v];
            if (breath[v] > brMax) brMax = breath[v];
            if (grit[v] < grMin) grMin = grit[v];
            if (grit[v] > grMax) grMax = grit[v];
        }
        for (v = 0; v < 4; ++v) {
            if (memcmp(outA[v], outB[v], (size_t)N * sizeof(float)) != 0)
                detOk = 0;
            for (u = v + 1; u < 4; ++u) {
                if (memcmp(outA[v], outA[u],
                           (size_t)N * sizeof(float)) == 0)
                    distinct = 0;
            }
        }
        snprintf(det, sizeof(det),
                 "tiltSpread=%.2f breathSpread=%.2f gritSpread=%.2f "
                 "distinct=%d det=%d",
                 tiltMax - tiltMin, brMax - brMin, grMax - grMin,
                 distinct, detOk);
        check("VC6a per-voice coords", (tiltMax - tiltMin) > 0.2f
              && (brMax - brMin) > 0.05f
              && (grMax - grMin) > 0.05f, det);
        check("VC6b spectra distinct+deterministic",
              distinct && detOk, det);
    }

    /* Basis-Tilt-Tabelle: mittelwertfrei fuer N = 2, 4, 8, 16. */
    {
        double s2 = 0.0, s4 = 0.0, s8 = 0.0, s16 = 0.0;
        float lo = 0.0f, hi = 0.0f;
        for (i = 0; i < 16; ++i) {
            const float b = pl_humanize_char_base_tilt_norm(i);
            if (b < lo) lo = b;
            if (b > hi) hi = b;
            s16 += b;
            if (i < 8) s8 += b;
            if (i < 4) s4 += b;
            if (i < 2) s2 += b;
        }
        snprintf(det, sizeof(det),
                 "sums=%.4f/%.4f/%.4f/%.4f range=[%.2f,%.2f]",
                 s2, s4, s8, s16, lo, hi);
        check("VC6c base tilt zero-mean",
              fabs(s2) < 1e-4 && fabs(s4) < 1e-4 && fabs(s8) < 1e-4
              && fabs(s16) < 1e-4, det);
    }
}

/* ------------------------------------------------------------------ */
/* VC3 - active in Preserve AND Flat, 0 ms latency                     */
/* ------------------------------------------------------------------ */
static void test_vc3_preserve_flat(void)
{
    enum { N = VC_SR_I * 3 / 2 }; /* 1.5 s */
    static float in[N];
    static float ref[N];
    static float out[N];
    const int ceps = pl_voice_pool_formant_cepstrum_index();
    const int from = (int)(0.7 * VC_SR);
    const int len = N - from;
    const char* names[4] = {
        "WSOLA+Cepstrum Preserve", "WSOLA Flat",
        "PSOLA Preserve", "Multi-Res Preserve"
    };
    VcCfg cfgs[4];
    int k;

    make_voice_signal(in, N, 220.0, VC_SR);
    for (k = 0; k < 4; ++k) {
        vc_default_cfg(&cfgs[k]);
        cfgs[k].formantMode = 1;
        cfgs[k].formantModel = 0;
        if (k == 0) {
            cfgs[k].motor = PL_VOICE_MOTOR_WSOLA;
            cfgs[k].formantModel = ceps;
        } else if (k == 1) {
            cfgs[k].motor = PL_VOICE_MOTOR_WSOLA;
            cfgs[k].formantMode = 2;
        } else if (k == 2) {
            cfgs[k].motor = PL_VOICE_MOTOR_PSOLA;
        } else {
            cfgs[k].motor = PL_VOICE_MOTOR_MULTIRES;
            cfgs[k].formantModel = 0;
        }
    }

    for (k = 0; k < 4; ++k) {
        int lat0 = -1, lat100 = -1, i, bad = 0, clips = 0;
        double diffSq = 0.0, refSq = 0.0, diffDb;
        float peak = 0.0f;
        char tag[64], det[240];

        cfgs[k].voiceCharacterPct = 0.0f;
        vc_render_cfg(in, ref, N, &cfgs[k], &lat0);
        cfgs[k].voiceCharacterPct = 100.0f;
        vc_render_cfg(in, out, N, &cfgs[k], &lat100);

        for (i = from; i < from + len; ++i) {
            const double r = (double)ref[i];
            const double o = (double)out[i];
            const double d = o - r;
            if (!isfinite(out[i]) || !isfinite(ref[i])) bad++;
            if (fabsf(out[i]) > peak) peak = fabsf(out[i]);
            if (fabsf(out[i]) >= 0.999f) clips++;
            diffSq += d * d;
            refSq += r * r;
        }
        diffDb = 20.0 * log10((sqrt(diffSq / (double)len) + 1e-12)
                              / (sqrt(refSq / (double)len) + 1e-12));
        snprintf(tag, sizeof(tag), "VC3[%s]", names[k]);
        snprintf(det, sizeof(det),
                 "diff=%+.1f dB peak=%.3f clips=%d bad=%d lat0=%d lat100=%d",
                 diffDb, peak, clips, bad, lat0, lat100);
        check(tag, bad == 0 && clips == 0 && peak <= 1.0f
              && diffDb > -25.0 && diffDb < 12.0
              && lat0 == lat100 && lat0 > 0, det);
    }
}

/* ------------------------------------------------------------------ */
/* VC4 - Multi-Voice Scaling, Slot-Determinismus, Wiederholbarkeit    */
/* ------------------------------------------------------------------ */
static void test_vc4_multivoice(void)
{
    enum { N4 = VC_SR_I / 2 };
    static float in[N4];
    static float sums4[N4];
    static float sums16[N4];
    static float singleA[N4];
    static float singleB[N4];
    static float buf[N4];
    int i, v, bad = 0;
    double rms4, rms16, ratio;
    char det[200];

    /* 520 Hz voiced soprano sine: activeNorm scaling + breath. */
    for (i = 0; i < N4; ++i)
        in[i] = (float)(0.20 * sin(2.0 * VC_PI * 520.0 * (double)i / VC_SR));

    memset(sums4, 0, sizeof(sums4));
    memset(sums16, 0, sizeof(sums16));
    /* 4 Stimmen mit nActive=4 als Vergleichsbasis. */
    for (v = 0; v < 4; ++v) {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, v, VC_SR);
        memcpy(buf, in, sizeof(buf));
        process_blocks(&vc, buf, N4, 1.0f, 520.0f, 1, 4, 0.5f);
        for (i = 0; i < N4; ++i) {
            if (!isfinite(buf[i])) bad++;
            sums4[i] += buf[i];
        }
    }
    /* 16 Stimmen mit nActive=16. */
    for (v = 0; v < 16; ++v) {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, v, VC_SR);
        memcpy(buf, in, sizeof(buf));
        process_blocks(&vc, buf, N4, 1.0f, 520.0f, 1, 16, 0.5f);
        for (i = 0; i < N4; ++i) {
            if (!isfinite(buf[i])) bad++;
            sums16[i] += buf[i];
        }
        if (v == 0) memcpy(singleA, buf, sizeof(buf));
        if (v == 1) memcpy(singleB, buf, sizeof(buf));
    }
    rms4 = rms_of(sums4, N4);
    rms16 = rms_of(sums16, N4);
    ratio = (rms4 > 1e-12) ? rms16 / rms4 : 99.0;
    {
        /* Der Hauch (einziger Hochtonanteil bei 520-Hz-Sinus) darf mit 16
         * Stimmen gegenueber 4 nicht aus dem Ruder laufen (~N^-0.25). */
        const double hf4 = band_db(sums4, 0, N4, VC_SR, 2500.0, 12000.0);
        const double hf16 = band_db(sums16, 0, N4, VC_SR, 2500.0, 12000.0);
        snprintf(det, sizeof(det),
                 "sumRms4=%.4f sumRms16=%.4f ratio=%.2f hfDelta=%+.2f dB bad=%d",
                 rms4, rms16, ratio, hf16 - hf4, bad);
        check("VC4a 16V bounded", bad == 0 && hf16 - hf4 < 6.0
              && hf4 > -120.0, det);
    }

    /* Verschiedene Slots liefern verschiedene deterministische Ausgaben. */
    check("VC4b distinct slots", memcmp(singleA, singleB,
          (size_t)N4 * sizeof(float)) != 0,
          "slot 0 vs slot 1 differ");

    /* Wiederholung identisch (frisch vorbereitet, gleicher Slot). */
    {
        PL_VoiceChar vc;
        pl_voice_char_prepare(&vc, 0, VC_SR);
        memcpy(buf, in, sizeof(buf));
        process_blocks(&vc, buf, N4, 1.0f, 520.0f, 1, 16, 0.5f);
        check("VC4c deterministic repeat",
              memcmp(singleA, buf, (size_t)N4 * sizeof(float)) == 0,
              "slot 0 repeat bit-identical");
    }

    /* End-to-End 16 Stimmen ueber Fixed-Stack-Fill: begrenzt + deterministisch. */
    {
        enum { NE = VC_SR_I }; /* 1 s */
        static float ein[NE];
        static float e4[NE];
        static float e16[NE];
        static float e16b[NE];
        VcCfg c;
        double r4, r16, ratioE;
        int i, badE = 0, clips = 0;
        float peak = 0.0f;
        char detE[200];

        make_voice_signal(ein, NE, 220.0, VC_SR);
        vc_default_cfg(&c);
        c.motor = PL_VOICE_MOTOR_WSOLA;
        c.formantMode = 1;
        c.formantModel = pl_voice_pool_formant_cepstrum_index();
        c.voiceCharacterPct = 100.0f;
        c.maxVoices = 4;
        c.stackFill = 1;
        c.slots[0] = 0;
        c.slots[1] = PL_STACK_SLOT_OFF;
        c.slots[2] = PL_STACK_SLOT_OFF;
        vc_render_cfg(ein, e4, NE, &c, NULL);
        c.maxVoices = 16;
        vc_render_cfg(ein, e16, NE, &c, NULL);
        vc_render_cfg(ein, e16b, NE, &c, NULL);
        for (i = NE / 4; i < NE; ++i) {
            if (!isfinite(e16[i])) badE++;
            if (fabsf(e16[i]) > peak) peak = fabsf(e16[i]);
            if (fabsf(e16[i]) >= 0.999f) clips++;
        }
        r4 = rms_of(e4 + NE / 4, NE - NE / 4);
        r16 = rms_of(e16 + NE / 4, NE - NE / 4);
        ratioE = (r4 > 1e-12) ? r16 / r4 : 99.0;
        snprintf(detE, sizeof(detE),
                 "rms4=%.4f rms16=%.4f ratio=%.2f peak=%.3f bad=%d clips=%d",
                 r4, r16, ratioE, peak, badE, clips);
        check("VC4d 16V engine bounded",
              badE == 0 && clips == 0 && ratioE > 0.1 && ratioE < 1.5, detE);
        check("VC4e 16V engine deterministic",
              memcmp(e16, e16b, sizeof(e16)) == 0,
              "two 16-voice renders bit-identical");
    }
}

/* ------------------------------------------------------------------ */
/* VC5 - Stress: Live-Toggle, Sampleraten, Motorwechsel               */
/* ------------------------------------------------------------------ */
static void test_vc5_stress(void)
{
    /* Sampleraten 44.1 / 48 / 96 kHz: endlich, begrenzt. */
    {
        static const double rates[3] = { 44100.0, 48000.0, 96000.0 };
        int ri;
        char tag[48], det[160];
        for (ri = 0; ri < 3; ++ri) {
            const int n = (int)(rates[ri] * 0.4);
            float* buf = (float*)calloc((size_t)n, sizeof(float));
            PL_VoiceChar vc;
            int i, bad = 0;
            double peak = 0.0, rms;
            pl_voice_char_prepare(&vc, 2, rates[ri]);
            for (i = 0; i < n; ++i)
                buf[i] = (float)(0.25 * sin(2.0 * VC_PI * 180.0
                                             * (double)i / rates[ri]));
            process_blocks(&vc, buf, n, 1.0f, 180.0f, 1, 4, 0.5f);
            for (i = 0; i < n; ++i) {
                if (!isfinite(buf[i])) bad++;
                if (fabs((double)buf[i]) > peak) peak = fabs((double)buf[i]);
            }
            rms = rms_of(buf, n);
            snprintf(tag, sizeof(tag), "VC5a rate %.0f", rates[ri]);
            snprintf(det, sizeof(det), "rms=%.4f peak=%.3f bad=%d", rms, peak, bad);
            check(tag, bad == 0 && rms > 0.0 && peak < 2.0, det);
            free(buf);
        }
    }

    /* Live-Toggle 0 <-> 100 % + RT-Guard. */
    {
        enum { N = VC_SR_I * 8 / 5 }; /* 1.6 s */
        static float in[N];
        VcCfg c;
        PL_Instance* s;
        int pos, bi = 0, i, bad = 0, clips = 0, violations = -1;
        double maxJump = 0.0, prev = 0.0;
        PL_ParamBlock b;
        PL_InstanceState st;
        PL_MidiOutEvent oev[4];
        char det[200];

        make_voice_signal(in, N, 220.0, VC_SR);
        vc_default_cfg(&c);
        c.formantModel = pl_voice_pool_formant_cepstrum_index();
        c.voiceCharacterPct = 0.0f;
        s = vc_make_instance(&c);
        if (s == NULL) {
            check("VC5b live toggle", 0, "instance");
        } else {
            pl_rt_guard_reset();
            pl_rt_guard_enter("wp110 voice character live toggle");
            for (pos = 0; pos + VC_IBLK <= N; pos += VC_IBLK, ++bi) {
                float outL[VC_IBLK], outR[VC_IBLK];
                const float* ip[2];
                float* op[2];
                int nOutEv = 0;
                if (bi == 80)
                    pl_instance_set_param(s, PL_PARAM_VOICE_CHARACTER, 100.0);
                if (bi == 160)
                    pl_instance_set_param(s, PL_PARAM_VOICE_CHARACTER, 0.0);
                if (bi == 220)
                    pl_instance_set_param(s, PL_PARAM_VOICE_CHARACTER, 100.0);
                ip[0] = in + pos; ip[1] = in + pos;
                op[0] = outL; op[1] = outR;
                pl_instance_state_get(s, &st);
                for (i = 0; i < PL_PARAM_COUNT; ++i)
                    b.value[i] = st.param[i];
                b.generation = (unsigned)(bi + 1);
                pl_instance_begin_block(s, &b);
                pl_instance_process(s, (const float* const*)ip, op, 2, 2,
                                    VC_IBLK, NULL, 0, oev, 4, &nOutEv);
                for (i = 0; i < VC_IBLK; ++i) {
                    const double v = (double)outL[i];
                    if (!isfinite(outL[i]) || !isfinite(outR[i])) bad++;
                    if (fabsf(outL[i]) >= 0.999f) clips++;
                    if (bi > 20) {
                        const double j = fabs(v - prev);
                        if (j > maxJump) maxJump = j;
                    }
                    prev = v;
                }
                pl_instance_service(s);
            }
            pl_rt_guard_exit();
            violations = pl_rt_guard_violation_count();
            snprintf(det, sizeof(det),
                     "bad=%d clips=%d maxJump=%.3f rtViol=%d",
                     bad, clips, maxJump, violations);
            check("VC5b live toggle", bad == 0 && clips == 0
                  && maxJump < 0.75 && violations == 0, det);
            pl_instance_destroy(&s);
        }
    }

    /* Motorwechsel WSOLA -> PSOLA -> PSYNC -> Multi-Res: endlich, keine
       Klicks, und voiceCharacter bleibt ueber den Swap erhalten. */
    {
        enum { N = VC_SR_I * 3 }; /* 3 s */
        static float in[N];
        static const int motors[4] = {
            PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_PSOLA,
            PL_VOICE_MOTOR_PSYNC, PL_VOICE_MOTOR_MULTIRES
        };
        const int segBlocks = 90;
        VcCfg c0, c1;
        PL_Instance* s0;
        PL_Instance* s1;
        int mi, bi, i, bad = 0, clips = 0;
        double maxJump = 0.0, prev = 0.0;
        PL_ParamBlock b;
        PL_InstanceState st;
        PL_MidiOutEvent oev[4];
        char det[240];

        make_voice_signal(in, N, 220.0, VC_SR);
        vc_default_cfg(&c0);
        c0.formantModel = pl_voice_pool_formant_cepstrum_index();
        c0.voiceCharacterPct = 0.0f;
        c1 = c0;
        c1.voiceCharacterPct = 100.0f;
        s0 = vc_make_instance(&c0);
        s1 = vc_make_instance(&c1);
        if (s0 == NULL || s1 == NULL) {
            check("VC5c motor swaps", 0, "instances");
        } else {
            int pos = 0;
            int segDiffsOk = 1;
            for (mi = 0; mi < 4; ++mi) {
                double dSq = 0.0, rSq = 0.0;
                int dCount = 0;
                if (mi > 0) {
                    pl_instance_set_motor(s0, motors[mi]);
                    pl_instance_set_motor(s1, motors[mi]);
                }
                for (bi = 0; bi < segBlocks && pos + VC_IBLK <= N;
                     ++bi, pos += VC_IBLK) {
                    float outL0[VC_IBLK], outL1[VC_IBLK], outR[VC_IBLK];
                    const float* ip[2];
                    float* op0[2];
                    float* op1[2];
                    int nOutEv = 0;
                    ip[0] = in + pos; ip[1] = in + pos;
                    op0[0] = outL0; op0[1] = outR;
                    op1[0] = outL1; op1[1] = outR;

                    pl_instance_state_get(s0, &st);
                    for (i = 0; i < PL_PARAM_COUNT; ++i)
                        b.value[i] = st.param[i];
                    b.generation = (unsigned)(bi + 1);
                    pl_instance_begin_block(s0, &b);
                    pl_instance_process(s0, (const float* const*)ip, op0,
                                        2, 2, VC_IBLK, NULL, 0, oev, 4, &nOutEv);
                    pl_instance_service(s0);

                    pl_instance_state_get(s1, &st);
                    for (i = 0; i < PL_PARAM_COUNT; ++i)
                        b.value[i] = st.param[i];
                    b.generation = (unsigned)(bi + 1);
                    pl_instance_begin_block(s1, &b);
                    pl_instance_process(s1, (const float* const*)ip, op1,
                                        2, 2, VC_IBLK, NULL, 0, oev, 4, &nOutEv);
                    pl_instance_service(s1);

                    for (i = 0; i < VC_IBLK; ++i) {
                        if (!isfinite(outL1[i])) bad++;
                        if (fabsf(outL1[i]) >= 0.999f) clips++;
                        if (bi > 5) {
                            const double j = fabs((double)outL1[i] - prev);
                            if (j > maxJump) maxJump = j;
                        }
                        prev = (double)outL1[i];
                        if (bi >= segBlocks - 20) {
                            const double d = (double)outL1[i] - (double)outL0[i];
                            dSq += d * d;
                            rSq += (double)outL0[i] * (double)outL0[i];
                            dCount++;
                        }
                    }
                }
                if (dCount > 0) {
                    const double dr = sqrt(dSq / (double)dCount);
                    const double rr = sqrt(rSq / (double)dCount);
                    if (!(dr > 1.0e-5 * (rr + 1e-9)))
                        segDiffsOk = 0;
                    if (mi == 3) {
                        snprintf(det, sizeof(det),
                                 "motor %d diffRms=%.5f refRms=%.5f",
                                 motors[mi], dr, rr);
                    }
                } else {
                    segDiffsOk = 0;
                }
            }
            snprintf(det, sizeof(det),
                     "bad=%d clips=%d maxJump=%.3f voiceCharPreserved=%d",
                     bad, clips, maxJump, segDiffsOk);
            check("VC5c motor swaps", bad == 0 && clips == 0
                  && maxJump < 0.75 && segDiffsOk, det);
            pl_instance_destroy(&s0);
            pl_instance_destroy(&s1);
        }
    }
}

int main(void)
{
    printf("voice_character_test: Start (WP-110b)\n");
    test_vc1_bypass();
    test_vc1_e2e();
    test_vc2_registers();
    test_vc3_preserve_flat();
    test_vc4_multivoice();
    test_vc5_stress();
    test_vc6_unison_diff();
    if (g_fail != 0) {
        printf("voice_character_test: %d FAIL\n", g_fail);
        return 1;
    }
    printf("voice_character_test: ALL PASS\n");
    return 0;
}
