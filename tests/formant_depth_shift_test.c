/*
 * PitchLab - WP-101: Formant Depth & Shift.
 *
 * Reines C11, ohne Host. Prueft:
 *   FDS1  pl_lpc_mix_curve(): exakte Endpunkte, NaN/Inf-Klemmen, strikte
 *         Monotonie, g(0.5) == 0.9756 (Phase-0-Kalibrierung, alpha 0.025).
 *   FDS2  pl_lpc_reset() erhaelt formantMix (frueher stiller Reset auf 100 %),
 *         inkl. End-to-End-Nachweis ueber pl_instance_prepare().
 *   FDS3  LPC/PSOLA Formant Depth (+7 HT): 50 % liegt in der Mitte der
 *         0..100-%-Spanne, 0 % entspricht Ignore, 100 % haelt den Formanten.
 *   FDS4  Phase-Vocoder Formant Depth (Preserve & Flatten) + Unity-Neutralitaet.
 *   FDS5  Phase-Vocoder Formant Shift (Preserve, +7/-7 HT) monoton, komponiert
 *         mit humanizeFormantSpread.
 *   FDS6  Default 100 %/100 % bit-identisch und 0 Allokationen/0 Locks im
 *         Live-Sweep (PSOLA-LPC und Phase Vocoder).
 *
 * Messgroesse: Band-Pegel bzw. geglaettete Huellenkurven-Spitze (Goertzel),
 * keine Lage einzelner Harmonischer.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_lpc.h"
#include "pl_params.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#define FDS_SR       ( 48000 )
#define FDS_BLOCK    ( 256 )
#define FDS_PI       ( 3.14159265358979323846 )

#define FDS_FFT      ( 4096 )
#define FDS_OS       ( 4 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-4s %s\n", cond ? "PASS" : "FAIL", id,
           detail ? detail : "");
    if (!cond)
        ++g_fail;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static double rms_slice(const float* x, int from, int n)
{
    double s = 0.0;
    int i;
    for (i = 0; i < n; ++i)
        s += (double)x[from + i] * (double)x[from + i];
    return sqrt(s / (double)n);
}

/* ------------------------------------------------------------------ */
/*                    Goertzel / Bandmessung                          */
/* ------------------------------------------------------------------ */
static double goertzel_pow(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * FDS_PI * hz / (double)FDS_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * FDS_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return s1 * s1 + s2 * s2 - c * s1 * s2;
}

static double band_peak_db(const float* x, int from, int len,
                           double lo, double hi)
{
    double best = -200.0, hz;
    for (hz = lo; hz <= hi + 1.0e-9; hz += 25.0) {
        const double db = 10.0 * log10(goertzel_pow(x, from, len, hz)
                                       / ((double)len * (double)len)
                                       + 1.0e-30);
        if (db > best)
            best = db;
    }
    return best;
}

/* Mean power of a band on a 10 Hz grid. Stable on a dense harmonic series,
 * where the formant envelope is sampled finely enough to act like a curve. */
static double band_mean_db(const float* x, int from, int len,
                           double lo, double hi)
{
    double sum = 0.0, hz;
    int n = 0;
    for (hz = lo; hz <= hi + 1.0e-9; hz += 10.0) {
        sum += goertzel_pow(x, from, len, hz) / ((double)len * (double)len);
        ++n;
    }
    return 10.0 * log10(sum / (double)n + 1.0e-30);
}

/* Formant Shift contrast on the dense voice: F1 band (550..850 Hz) against
 * (a) the +7 position (~1049 Hz), (b) the -7 position (~467 Hz).
 * Positive = energy sits at the unshifted F1. */
static double f1_contrast_shift_plus7(const float* x, int from, int len)
{
    return band_mean_db(x, from, len, 550.0, 850.0)
         - band_mean_db(x, from, len, 950.0, 1250.0);
}

static double f1_contrast_shift_minus7(const float* x, int from, int len)
{
    return band_mean_db(x, from, len, 550.0, 850.0)
         - band_mean_db(x, from, len, 400.0, 520.0);
}

/* PSOLA contrast: F1 band (800..1400 Hz) against the high band (same bands as
 * tests/psola_formant_test.c; the source voice has its hump at 1040 Hz). */
static double f1_contrast_plus7(const float* x, int from, int len)
{
    return band_peak_db(x, from, len, 800.0, 1400.0)
         - band_peak_db(x, from, len, 1700.0, 2600.0);
}

/* Vocoder contrast for the 700 Hz /a/: F1 band against the band the F1 hump
 * would occupy after +7 semitones (~1049 Hz) if it were not preserved. */
static double f1_contrast_voc_plus7(const float* x, int from, int len)
{
    return band_peak_db(x, from, len, 450.0, 900.0)
         - band_peak_db(x, from, len, 950.0, 1400.0);
}

static double f1_contrast_flat(const float* x, int from, int len)
{
    return band_peak_db(x, from, len, 600.0, 850.0)
         - band_peak_db(x, from, len, 1900.0, 2600.0);
}

/* ------------------------------------------------------------------ */
/*                       Signalgeneratoren                            */
/* ------------------------------------------------------------------ */
/* PSOLA-Teststimme (wie tests/psola_formant_test.c): 137 Hz, Berg 1040 Hz. */
static void make_voice_psola(float* dst, int n)
{
    int i, k;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)FDS_SR;
        double v = 0.0;
        for (k = 1; k <= 24; ++k) {
            const double fk = 137.0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - 1040.0) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 500.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * FDS_PI * fk * t);
        }
        dst[i] = (float)(0.25 * v);
    }
}

static double fds_lorentz(double f, double c, double bw)
{
    const double r = f / c;
    const double k = bw / c;
    const double d = 1.0 - r * r;
    return (r * k) / sqrt(d * d + (r * k) * (r * k));
}

/* Vokal /a/ fuer den Phase-Vocoder-Depth-Test: f0 130.81 Hz, Formanten
 * 700/1200 Hz (FDS4, RMS- und Bandvergleich). */
static void make_voice_voc(float* dst, int n)
{
    const double f0 = 130.81;
    int i, h;
    double peakAbs = 0.0;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)FDS_SR;
        double s = 0.0;
        for (h = 1; h * f0 < 5000.0; ++h) {
            const double fh = (double)h * f0;
            const double w = (fds_lorentz(fh, 700.0, 100.0)
                              + 0.7 * fds_lorentz(fh, 1200.0, 100.0))
                             / (double)h;
            s += w * sin(2.0 * FDS_PI * fh * t);
        }
        dst[i] = (float)s;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }
    if (peakAbs > 1.0e-12) {
        const double g = 0.25 / peakAbs;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Dichter Teiltonabstand (f0 40 Hz) und EIN Formant bei 700 Hz: fuer den
 * Formant-Shift-Test liegt damit die Huellkurve als dichte Folge von
 * Teiltonen vor, sodass Bandmittel die Berglage eindeutig zeigen. */
static void make_voice_voc_dense(float* dst, int n)
{
    const double f0 = 40.0;
    int i, h;
    double peakAbs = 0.0;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)FDS_SR;
        double s = 0.0;
        for (h = 1; h * f0 < 5000.0; ++h) {
            const double fh = (double)h * f0;
            const double w = fds_lorentz(fh, 700.0, 120.0) / (double)h;
            s += w * sin(2.0 * FDS_PI * fh * t);
        }
        dst[i] = (float)s;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }
    if (peakAbs > 1.0e-12) {
        const double g = 0.25 / peakAbs;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* ------------------------------------------------------------------ */
/*                          FDS1: Kennlinie                           */
/* ------------------------------------------------------------------ */
static void test_fds1_curve(void)
{
    double prev = -1.0, t;
    int mono = 1;

    printf("FDS1 - pl_lpc_mix_curve (alpha 0.025)\n");
    check(pl_lpc_mix_curve(0.0) == 0.0, "FDS1", "g(0) == 0 exakt");
    check(pl_lpc_mix_curve(1.0) == 1.0, "FDS1", "g(1) == 1 exakt");
    check(pl_lpc_mix_curve(NAN) == 1.0, "FDS1", "NaN -> 1.0");
    check(pl_lpc_mix_curve(INFINITY) == 1.0, "FDS1", "+Inf -> 1.0");
    check(pl_lpc_mix_curve(-INFINITY) == 1.0, "FDS1", "-Inf -> 1.0");
    check(pl_lpc_mix_curve(-0.5) == 0.0, "FDS1", "negativ -> 0.0");

    for (t = 0.0; t <= 1.0 + 1.0e-12; t += 0.01) {
        const double g = pl_lpc_mix_curve(t);
        if (!(g > prev))
            mono = 0;
        prev = g;
    }
    check(mono, "FDS1", "strikt monoton auf [0, 1]");

    printf("  (g(0.5) = %.6f)\n", pl_lpc_mix_curve(0.5));
    check(fabs(pl_lpc_mix_curve(0.5) - 0.975610) < 1.0e-3, "FDS1",
          "g(0.5) ~ 0.9756 (+-1e-3)");
}

/* ------------------------------------------------------------------ */
/*                     FDS2: Reset erhaelt formantMix                 */
/* ------------------------------------------------------------------ */
static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static void render_psola_mix(const float* in, float* out, int n,
                             int formantMode, float mixPct)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;
    b.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;
    b.value[PL_PARAM_FORMANT_MODE]    = (float)formantMode;
    b.value[PL_PARAM_FORMANT_MIX]     = mixPct;

    pl_instance_prepare(s, (double)FDS_SR, FDS_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);
    pl_instance_set_formant_mode(s, formantMode);
    pl_instance_set_formant_mix(s, (double)mixPct * 0.01);

    memset(out, 0, (size_t)n * sizeof(float));
    for (pos = 0; pos < n; pos += FDS_BLOCK) {
        const int len = (n - pos < FDS_BLOCK) ? (n - pos) : FDS_BLOCK;
        const float* pin[2];
        float* pout[2];
        pin[0] = in + pos;  pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_instance_service(s);
    }
    pl_instance_destroy(&s);
}

static void test_fds2_reset_preserves_mix(void)
{
    PL_Lpc* l;
    enum { N = FDS_SR * 2 };
    static float in[N];
    static float outA[N];
    static float outB[N];
    int from, len;

    printf("FDS2 - pl_lpc_reset erhaelt formantMix\n");

    l = pl_lpc_create(1, (double)FDS_SR, FDS_BLOCK);
    check(l != NULL, "FDS2", "pl_lpc_create");
    if (l != NULL) {
        pl_lpc_prepare(l, (double)FDS_SR, 1, FDS_BLOCK);
        pl_lpc_set_formant_mix(l, 0.4);
        pl_lpc_reset(l);
        printf("  (mix nach reset = %.3f)\n", pl_lpc_get_formant_mix(l));
        check(fabs(pl_lpc_get_formant_mix(l) - 0.4) < 1.0e-9, "FDS2",
              "l->formantMix == 0.4 nach pl_lpc_reset()");
        pl_lpc_destroy(&l);
    }

    /* End-to-End: prepare() mit 40 % darf nicht auf 100 % zurueckfallen.
     * Vor dem Fix waren beide Laeufe bit-identisch. */
    make_voice_psola(in, N);
    render_psola_mix(in, outA, N, 1, 40.0f);
    render_psola_mix(in, outB, N, 1, 100.0f);
    from = FDS_SR;
    len = FDS_SR;
    {
        double diff = 0.0, ref;
        int i;
        for (i = from; i < from + len; ++i) {
            const double d = (double)outA[i] - (double)outB[i];
            diff += d * d;
        }
        diff = sqrt(diff / (double)len);
        ref = rms_slice(outB, from, len);
        printf("  (40 %% vs 100 %%: diff RMS = %.6f, ref = %.6f)\n",
               diff, ref);
        check(diff > 1.0e-3 * (ref + 1.0e-12), "FDS2",
              "prepare(40 %) klingt anders als prepare(100 %)");
    }
}

/* ------------------------------------------------------------------ */
/*             FDS3: LPC/PSOLA Formant Depth (+7 HT)                  */
/* ------------------------------------------------------------------ */
static void test_fds3_lpc_depth(void)
{
    enum { N = FDS_SR * 3 };
    static float in[N];
    static float out[N];
    const int from = FDS_SR;
    const int len = 8192;
    double rIgnore, r0, r50, r100, span, midPos;

    printf("FDS3 - LPC/PSOLA Formant Depth (+7 HT)\n");
    make_voice_psola(in, N);

    render_psola_mix(in, out, N, 0, 100.0f);   /* Ignore */
    rIgnore = f1_contrast_plus7(out, from, len);

    render_psola_mix(in, out, N, 1, 0.0f);
    r0 = f1_contrast_plus7(out, from, len);

    render_psola_mix(in, out, N, 1, 50.0f);
    r50 = f1_contrast_plus7(out, from, len);

    render_psola_mix(in, out, N, 1, 100.0f);
    r100 = f1_contrast_plus7(out, from, len);

    span = r100 - r0;
    midPos = (fabs(span) > 1.0e-9) ? (r50 - r0) / span : 0.0;

    printf("  (Ratios: ignore %+.1f, 0 %% %+.1f, 50 %% %+.1f, 100 %% %+.1f dB; "
           "Mitte %.2f)\n", rIgnore, r0, r50, r100, midPos);

    check(fabs(r0 - rIgnore) <= 1.0, "FDS3",
          "0 % entspricht Ignore (<= 1.0 dB)");
    check(r100 > 3.0, "FDS3", "100 % haelt den Formanten (> +3 dB)");
    check(midPos >= 0.35 && midPos <= 0.65, "FDS3",
          "50 % liegt in [35 %, 65 %] der Spanne");
    check(span > 3.0, "FDS3", "Spanne 0 -> 100 % messbar");
}

/* ------------------------------------------------------------------ */
/*        Phase-Vocoder Render-Helfer und Messungen                   */
/* ------------------------------------------------------------------ */
static void* make_voc(int mode, float mix, float shift, float scale)
{
    void* h = NULL;
    sparta_pitchShift_create(&h, 1, FDS_FFT, FDS_OS, (float)FDS_SR);
    if (h == NULL)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setFormantMode(h, mode);
    sparta_pitchShift_setFormantMix(h, mix);
    sparta_pitchShift_setFormantShift(h, shift);
    if (scale != 1.0f)
        sparta_pitchShift_setFormantScale(h, scale);
    sparta_pitchShift_resetFactor(h, 1.0f);
    return h;
}

static void render_voc(void* h, const float* in, float* out, int n, float factor)
{
    float inb[128], outb[128];
    int pos = 0, i;
    for (pos = 0; pos < n; pos += 128) {
        const int m = (n - pos < 128) ? (n - pos) : 128;
        for (i = 0; i < m; ++i)
            inb[i] = in[pos + i];
        sparta_pitchShift_apply(h, factor, m, inb, outb);
        for (i = 0; i < m; ++i)
            out[pos + i] = outb[i];
    }
}

static void test_fds4_voc_depth(void)
{
    enum { N = (int)(FDS_SR * 2.2) };
    static float in[N];
    static float out[6][N];
    const int from = (int)(FDS_SR * 0.6);
    const int len = 8192;
    const float fPlus7 = 1.4983071f;
    void* h;
    double ri, r0, r50, r100, span, midPos;
    double rms0, rms50, rms100;

    printf("FDS4 - Phase-Vocoder Formant Depth\n");
    make_voice_voc(in, N);

    h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 1.0f, 1.0f, 1.0f);
    render_voc(h, in, out[0], N, fPlus7);
    sparta_pitchShift_destroy(&h);
    ri = f1_contrast_voc_plus7(out[0], from, len);

    h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 0.0f, 1.0f, 1.0f);
    render_voc(h, in, out[1], N, fPlus7);
    sparta_pitchShift_destroy(&h);
    r0 = f1_contrast_voc_plus7(out[1], from, len);
    rms0 = rms_slice(out[1], from, len);

    h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 0.5f, 1.0f, 1.0f);
    render_voc(h, in, out[2], N, fPlus7);
    sparta_pitchShift_destroy(&h);
    r50 = f1_contrast_voc_plus7(out[2], from, len);
    rms50 = rms_slice(out[2], from, len);

    h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 1.0f, 1.0f);
    render_voc(h, in, out[3], N, fPlus7);
    sparta_pitchShift_destroy(&h);
    r100 = f1_contrast_voc_plus7(out[3], from, len);
    rms100 = rms_slice(out[3], from, len);

    span = r100 - r0;
    midPos = (fabs(span) > 1.0e-9) ? (r50 - r0) / span : 0.0;

    printf("  (Preserve +7: ignore %+.1f, 0 %% %+.1f, 50 %% %+.1f, 100 %% "
           "%+.1f dB; Mitte %.2f)\n", ri, r0, r50, r100, midPos);
    check(fabs(r0 - ri) <= 1.0, "FDS4",
          "Formant Depth 0 % entspricht Ignore (<= 1.0 dB)");
    check(r100 > r0 + 3.0, "FDS4",
          "100 % haelt den Formanten deutlich ueber dem verschobenen Band");
    check(midPos >= 0.25 && midPos <= 0.75, "FDS4",
          "50 % liegt in [25 %, 75 %] der Spanne");
    printf("  (RMS 0/50/100 %%: %.4f / %.4f / %.4f)\n", rms0, rms50, rms100);
    check(rms50 / (rms0 + 1.0e-12) < 1.25
              && rms0 / (rms50 + 1.0e-12) < 1.25
              && rms100 / (rms0 + 1.0e-12) < 1.25
              && rms0 / (rms100 + 1.0e-12) < 1.25,
          "FDS4", "RMS bleibt ueber 0/50/100 % ausgeglichen (< 1.25)");

    /* Flatten (REMOVE) bei 0 HT: 100 % flacht den F1-Berg ab. */
    {
        double f0, f50, f100, fspan, fpos;

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_REMOVE, 0.0f, 1.0f, 1.0f);
        render_voc(h, in, out[4], N, 1.0f);
        sparta_pitchShift_destroy(&h);
        f0 = f1_contrast_flat(out[4], from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_REMOVE, 0.5f, 1.0f, 1.0f);
        render_voc(h, in, out[5], N, 1.0f);
        sparta_pitchShift_destroy(&h);
        f50 = f1_contrast_flat(out[5], from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_REMOVE, 1.0f, 1.0f, 1.0f);
        render_voc(h, in, out[5], N, 1.0f);
        sparta_pitchShift_destroy(&h);
        f100 = f1_contrast_flat(out[5], from, len);

        fspan = f0 - f100;
        fpos = (fabs(fspan) > 1.0e-9) ? (f0 - f50) / fspan : 0.0;
        printf("  (Flatten 0 HT: 0 %% %+.1f, 50 %% %+.1f, 100 %% %+.1f dB; "
               "Mitte %.2f)\n", f0, f50, f100, fpos);
        check(f100 < f0 - 3.0, "FDS4",
              "Flatten 100 % flacht den F1-Berg deutlich ab");
        check(fpos >= 0.2 && fpos <= 0.8, "FDS4",
              "Flatten 50 % liegt zwischen 0 % und 100 %");
    }

    /* Unity-Pitch-Roundtrip (0 HT, Preserve): RMS und Balance neutral. */
    {
        double inRms = rms_slice(in, from, len);
        double inContrast = f1_contrast_flat(in, from, len);
        const float mixes[3] = { 0.0f, 0.5f, 1.0f };
        int k;
        int neutral = 1;

        for (k = 0; k < 3; ++k) {
            double rr, cc;
            h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, mixes[k],
                         1.0f, 1.0f);
            render_voc(h, in, out[5], N, 1.0f);
            sparta_pitchShift_destroy(&h);
            rr = rms_slice(out[5], from, len);
            cc = f1_contrast_flat(out[5], from, len);
            printf("  (Unity-Preserve %.0f %%: RMS-Verhaeltnis %.3f, "
                   "Balance-Delta %+.1f dB)\n",
                   (double)(mixes[k] * 100.0f), rr / (inRms + 1.0e-12),
                   cc - inContrast);
            if (!(rr / (inRms + 1.0e-12) > 0.7
                  && rr / (inRms + 1.0e-12) < 1.4
                  && fabs(cc - inContrast) < 3.0))
                neutral = 0;
        }
        check(neutral, "FDS4",
              "Unity-Roundtrip bei 0/50/100 % RMS- und balanceneutral");
    }
}

/* ------------------------------------------------------------------ */
/*             FDS5: Phase-Vocoder Formant Shift                      */
/* ------------------------------------------------------------------ */
static void test_fds5_voc_shift(void)
{
    enum { N = (int)(FDS_SR * 2.2) };
    static float in[N];
    static float out[N];
    const int from = (int)(FDS_SR * 0.6);
    const int len = 8192;
    void* h;

    printf("FDS5 - Phase-Vocoder Formant Shift\n");
    make_voice_voc_dense(in, N);

    {
        const float fPlus7 = 1.4983071f;
        double c0, c50, c100;

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.0f, 1.0f);
        render_voc(h, in, out, N, fPlus7);
        sparta_pitchShift_destroy(&h);
        c0 = f1_contrast_shift_plus7(out, from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.5f, 1.0f);
        render_voc(h, in, out, N, fPlus7);
        sparta_pitchShift_destroy(&h);
        c50 = f1_contrast_shift_plus7(out, from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 1.0f, 1.0f);
        render_voc(h, in, out, N, fPlus7);
        sparta_pitchShift_destroy(&h);
        c100 = f1_contrast_shift_plus7(out, from, len);

        printf("  (+7 HT: Kontrast 0 %% %+.1f, 50 %% %+.1f, 100 %% %+.1f dB)\n",
               c0, c50, c100);
        check(c100 > 8.0, "FDS5",
              "Shift 100 % haelt die Energie im F1-Band (~700 Hz)");
        check(c0 < 0.0, "FDS5",
              "Shift 0 % verschiebt F1 mit dem Faktor nach oben");
        check(c50 > c0 + 3.0 && c50 < c100 - 3.0, "FDS5",
              "Shift 50 % liegt monoton zwischen 100 % und 0 %");
    }

    {
        const float fMinus7 = 0.6674199f;
        double c0, c50, c100;

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.0f, 1.0f);
        render_voc(h, in, out, N, fMinus7);
        sparta_pitchShift_destroy(&h);
        c0 = f1_contrast_shift_minus7(out, from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.5f, 1.0f);
        render_voc(h, in, out, N, fMinus7);
        sparta_pitchShift_destroy(&h);
        c50 = f1_contrast_shift_minus7(out, from, len);

        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 1.0f, 1.0f);
        render_voc(h, in, out, N, fMinus7);
        sparta_pitchShift_destroy(&h);
        c100 = f1_contrast_shift_minus7(out, from, len);

        printf("  (-7 HT: Kontrast 0 %% %+.1f, 50 %% %+.1f, 100 %% %+.1f dB)\n",
               c0, c50, c100);
        check(c100 > 5.0, "FDS5",
              "Shift 100 % haelt F1 auch bei -7 HT");
        check(c0 < 0.0, "FDS5",
              "Shift 0 % verschiebt F1 mit dem Faktor nach unten");
        check(c50 > c0 + 3.0 && c50 < c100 - 3.0, "FDS5",
              "Shift 50 % liegt monoton zwischen 100 % und 0 %");
    }

    /* Komposition mit humanizeFormantSpread (formantScale > 1). */
    {
        h = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.5f, 1.08f);
        render_voc(h, in, out, N, 1.4983071f);
        sparta_pitchShift_destroy(&h);
        printf("  (Spread 1.08: RMS %.4f)\n", rms_slice(out, from, len));
        check(all_finite(out, N) && rms_slice(out, from, len) > 1.0e-3
                  && rms_slice(out, from, len) < 1.0,
              "FDS5", "Shift 50 % + Formant Spread: endlich und begrenzt");
    }
}

/* ------------------------------------------------------------------ */
/*          FDS6: Default-Bit-Identitaet und RT-Guard                 */
/* ------------------------------------------------------------------ */
static void test_fds6_bit_identity_and_rt(void)
{
    enum { N = (int)(FDS_SR * 1.2) };
    static float in[N];
    static float outA[N];
    static float outB[N];
    void* hA;
    void* hB;
    int identical;

    printf("FDS6 - Default 100 %%/100 %% bit-identisch und RT-Guard\n");
    make_voice_voc(in, N);

    /* A: explizit 100 %/100 % gesetzt, B: ohne jeden Formant-Setter. */
    hA = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 1.0f, 1.0f);
    hB = NULL;
    sparta_pitchShift_create(&hB, 1, FDS_FFT, FDS_OS, (float)FDS_SR);
    sparta_pitchShift_setSmoothingTimeSec(hB, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(hB, 1);
    sparta_pitchShift_setFormantMode(hB, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    sparta_pitchShift_resetFactor(hB, 1.0f);

    render_voc(hA, in, outA, N, 1.4983071f);
    render_voc(hB, in, outB, N, 1.4983071f);
    sparta_pitchShift_destroy(&hA);
    sparta_pitchShift_destroy(&hB);

    identical = memcmp(outA, outB, (size_t)N * sizeof(float)) == 0;
    check(identical, "FDS6",
          "setFormantMix/Shift(1.0) bit-identisch zum unberuehrten Pfad");

    /* RT-Guard: Live-Sweep auf dem Phase Vocoder. */
    hA = make_voc(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 0.0f, 1.0f, 1.0f);
    if (hA != NULL) {
        const int blocks = N / 128;
        int b;
        pl_rt_guard_reset();
        pl_rt_guard_enter("fds6 vocoder sweep");
        for (b = 0; b < blocks; ++b) {
            const float mix = (float)(b % 101) * 0.01f;
            const float shift = (float)((b * 7) % 101) * 0.01f;
            sparta_pitchShift_setFormantMix(hA, mix);
            sparta_pitchShift_setFormantShift(hA, shift);
            sparta_pitchShift_apply(hA, 1.4983071f, 128,
                                    in + b * 128, outA + b * 128);
        }
        pl_rt_guard_exit();
        sparta_pitchShift_destroy(&hA);
        printf("  (Vocoder-Sweep: %d Verstoesse, %d Locks)\n",
               pl_rt_guard_violation_count(), pl_rt_guard_lock_count());
        check(pl_rt_guard_violation_count() == 0
                  && pl_rt_guard_lock_count() == 0,
              "FDS6", "Phase Vocoder: 0 Allokationen / 0 Locks im Sweep");
    } else {
        check(0, "FDS6", "Phase Vocoder Sweep: Engine-Erzeugung");
    }

    /* RT-Guard: Live-Sweep auf PSOLA (LPC). */
    {
        PL_Instance* s = pl_instance_create();
        PL_ParamBlock pb;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0, pos;
        const float* pin[2];
        float* pout[2];

        block_defaults(&pb);
        pb.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
        pb.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;
        pb.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
        pb.value[PL_PARAM_DRY_WET]         = 100.0f;
        pb.value[PL_PARAM_FORMANT_MODE]    = 1.0f;
        pl_instance_prepare(s, (double)FDS_SR, FDS_BLOCK, 2, 2, &pb);
        pl_instance_set_motor(s, 1);
        pl_instance_set_formant_mode(s, 1);

        /* Detektor/Engine einschwingen lassen (ausserhalb des Guards). */
        memset(outA, 0, sizeof(outA));
        for (pos = 0; pos < 8 * FDS_BLOCK; pos += FDS_BLOCK) {
            pin[0] = in + pos; pin[1] = in + pos;
            pout[0] = outA + pos; pout[1] = outA + pos;
            pl_instance_begin_block(s, &pb);
            pl_instance_process(s, pin, pout, 2, 2, FDS_BLOCK, NULL, 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
            pl_instance_service(s);
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("fds6 psola lpc sweep");
        for (; pos + FDS_BLOCK <= N; pos += FDS_BLOCK) {
            const int step = pos / FDS_BLOCK;
            pl_instance_set_formant_mix(s, (double)(step % 101) * 0.01);
            pl_instance_set_formant_shift(s, (double)((step * 3) % 101) * 0.01);
            pin[0] = in + pos; pin[1] = in + pos;
            pout[0] = outA + pos; pout[1] = outA + pos;
            pl_instance_begin_block(s, &pb);
            pl_instance_process(s, pin, pout, 2, 2, FDS_BLOCK, NULL, 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        pl_rt_guard_exit();
        pl_instance_destroy(&s);

        printf("  (PSOLA-LPC-Sweep: %d Verstoesse, %d Locks)\n",
               pl_rt_guard_violation_count(), pl_rt_guard_lock_count());
        check(pl_rt_guard_violation_count() == 0
                  && pl_rt_guard_lock_count() == 0,
              "FDS6", "PSOLA/LPC: 0 Allokationen / 0 Locks im Sweep");
        check(all_finite(outA, N), "FDS6", "Sweep-Ausgang endlich");
    }
}

int main(void)
{
    printf("PitchLab WP-101 - Formant Depth & Shift (FDS1..FDS6)\n");
    pl_rt_guard_reset();

    test_fds1_curve();
    test_fds2_reset_preserves_mix();
    test_fds3_lpc_depth();
    test_fds4_voc_depth();
    test_fds5_voc_shift();
    test_fds6_bit_identity_and_rt();

    if (g_fail != 0) {
        printf("%d Check(s) FEHLGESCHLAGEN\n", g_fail);
        return 1;
    }
    printf("Alle WP-101 FDS-Checks erfolgreich\n");
    return 0;
}
