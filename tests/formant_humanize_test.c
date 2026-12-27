/*
 * PitchLab - WP-98: Per-Stimme-Formant-Humanizing.
 *
 * Reines C11, ohne Host. Prueft:
 *   FH1  Phase-Vocoder-Cepstrum-Formant-Scale (bit-identisch bei 1.0,
 *        +/-8 % Lage, RMS-Neutralitaet). FH1f: Pitch 1.68 + Scale 1.50 im
 *        REGION-Modus bleibt endlich und begrenzt (WP-99e).
 *   FH2  PL_Lpc SpecWarp512 (bit-identisch bei 1.0, +/-8 % Lage, Stabilitaet
 *        und klickfreier Sweep bei delay = 197).
 *   FH3  alle 5 Motoren in der PL_PolyEngine (0 % bit-identisch, 5 % messbar
 *        anders, Formant Mode Off bit-identisch).
 *   FH4  16 Stimmen, Blockgroessen 1/64/128/512, 0 RT-Allokationen.
 *   FH5  Hochton-Vokalgleite (f0 330 -> 750 Hz) als WSOLA/MIDI-Poly-C4 mit
 *        Gospel Loose: kein Limiter-Treffer, kein Pumpen, 0 RT-Allokationen
 *        (WP-99e LPC-Stabilitaet).
 *
 * Messgroesse: Lage des spektralen Huellkurven-Maximums im jeweiligen
 * Formantband (FFT + Glattung + parabolische Interpolation), nicht die Lage
 * einzelner Harmonischer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_fft.h"
#include "pl_formant.h"
#include "pl_lpc.h"
#include "pl_humanize.h"
#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"
#include "pl_rt_guard.h"
/* WP-99e: FH5 laeuft durch die volle Instanz (MIDI Poly + Humanizer). */
#include "pl_instance.h"
#include "pl_params.h"

#define FH_SR    ( 48000.0 )
#define FH_PI    ( 3.14159265358979323846 )
#define FH_NFFT  ( 8192 )
#define FH_N2    ( FH_NFFT / 2 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %-4s %s\n", cond ? "PASS" : "FAIL", name,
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

static double rms_of(const float* x, int from, int n)
{
    double s = 0.0;
    int i;
    for (i = 0; i < n; ++i)
        s += (double)x[from + i] * (double)x[from + i];
    return sqrt(s / (double)n);
}

/* ------------------------------------------------------------------ */
/*      Synthetischer Vokal /a/: Harmonische von 30 Hz                */
/* ------------------------------------------------------------------ */
/* Drei Huellberge bei 730 / 1090 / 2440 Hz (Plan-WP-98 Phase 0).
 * 30 Hz Teiltonabstand, damit das Huellkurven-Maximum nicht auf ein
 * 110-Hz-Raster quantisiert wird (Messauflosung < 2 %). */
static void make_vowel_s(float* dst, int n, double fs)
{
    const double f1 = 730.0 * fs, f2 = 1090.0 * fs, f3 = 2440.0 * fs;
    const double b1 = 90.0, b2 = 110.0, b3 = 200.0;
    double peak = 0.0;
    int i, k;

    for (i = 0; i < n; ++i) {
        const double t = (double)i / FH_SR;
        double v = 0.0;
        for (k = 1; k <= 170; ++k) {
            const double fk = 30.0 * (double)k;
            double amp;
            if (fk > FH_SR * 0.5 - 50.0)
                break;
            amp = 0.02
                + 1.0 / (1.0 + ((fk - f1) / b1) * ((fk - f1) / b1))
                + 0.70 / (1.0 + ((fk - f2) / b2) * ((fk - f2) / b2))
                + 0.50 / (1.0 + ((fk - f3) / b3) * ((fk - f3) / b3));
            v += amp * sin(2.0 * FH_PI * fk * t + 0.7 * (double)k);
        }
        dst[i] = (float)v;
        if (fabs(v) > peak)
            peak = fabs(v);
    }
    if (peak > 1.0e-12) {
        const float g = (float)(0.30 / peak);
        for (i = 0; i < n; ++i)
            dst[i] *= g;
    }
}

static void make_vowel(float* dst, int n)
{
    make_vowel_s(dst, n, 1.0);
}

/* ------------------------------------------------------------------ */
/*        Spektrales Huellkurven-Maximum in einem Band                */
/* ------------------------------------------------------------------ */
/* Misst die Lage des Huellkurven-Maximums (Cepstrum-Schaetzer aus
 * pl_formant), nicht die eines einzelnen Teiltons. */
static double peak_hz(const float* x, int start, double lo, double hi)
{
    static float td[FH_NFFT];
    static float_complex fd[FH_N2 + 1];
    static float mag[FH_N2 + 1];
    PL_Formant* f = pl_formant_create(FH_NFFT, 1);
    const float* env;
    void* h = NULL;
    int k, best = -1;
    double bestv = -1.0;
    int b0, b1;

    for (k = 0; k < FH_NFFT; ++k) {
        const double w = 0.5 - 0.5 * cos(2.0 * FH_PI * (double)k
                                         / (double)(FH_NFFT - 1));
        td[k] = (float)((double)x[start + k] * w);
    }
    if (!pl_rfft_create(&h, FH_NFFT) || f == NULL) {
        pl_rfft_destroy(&h);
        pl_formant_destroy(&f);
        return 0.0;
    }
    pl_rfft_forward(h, td, fd);
    pl_rfft_destroy(&h);
    for (k = 0; k <= FH_N2; ++k) {
        const float re = crealf(fd[k]);
        const float im = cimagf(fd[k]);
        mag[k] = sqrtf(re * re + im * im);
    }
    pl_formant_set_sample_rate(f, (float)FH_SR);
    pl_formant_estimate(f, 0, mag);
    env = pl_formant_envelope(f, 0);
    if (env == NULL) {
        pl_formant_destroy(&f);
        return 0.0;
    }

    b0 = (int)floor(lo * (double)FH_NFFT / FH_SR);
    b1 = (int)ceil(hi * (double)FH_NFFT / FH_SR);
    if (b0 < 1) b0 = 1;
    if (b1 > FH_N2 - 1) b1 = FH_N2 - 1;
    for (k = b0; k <= b1; ++k) {
        if ((double)env[k] > bestv) {
            bestv = (double)env[k];
            best = k;
        }
    }
    if (best < 1 || best >= FH_N2 - 1) {
        const double res = (double)best * FH_SR / (double)FH_NFFT;
        pl_formant_destroy(&f);
        return res;
    }

    {
        const double l0 = log((double)env[best - 1] + 1.0e-30);
        const double l1 = log((double)env[best] + 1.0e-30);
        const double l2 = log((double)env[best + 1] + 1.0e-30);
        const double den = l0 - 2.0 * l1 + l2;
        double d = (fabs(den) > 1.0e-12) ? 0.5 * (l0 - l2) / den : 0.0;
        if (d > 1.0) d = 1.0;
        if (d < -1.0) d = -1.0;
        pl_formant_destroy(&f);
        return ((double)best + d) * FH_SR / (double)FH_NFFT;
    }
}

/* Log-Huellkurve (Cepstrum) eines Ausschnitts kopieren. */
static void log_env(const float* x, int start, float* out)
{
    static float td[FH_NFFT];
    static float_complex fd[FH_N2 + 1];
    static float mag[FH_N2 + 1];
    PL_Formant* f = pl_formant_create(FH_NFFT, 1);
    const float* env;
    void* h = NULL;
    int k;

    for (k = 0; k < FH_NFFT; ++k) {
        const double w = 0.5 - 0.5 * cos(2.0 * FH_PI * (double)k
                                         / (double)(FH_NFFT - 1));
        td[k] = (float)((double)x[start + k] * w);
    }
    if (f == NULL || !pl_rfft_create(&h, FH_NFFT)) {
        for (k = 0; k <= FH_N2; ++k)
            out[k] = 0.0f;
        pl_rfft_destroy(&h);
        pl_formant_destroy(&f);
        return;
    }
    pl_rfft_forward(h, td, fd);
    pl_rfft_destroy(&h);
    for (k = 0; k <= FH_N2; ++k) {
        const float re = crealf(fd[k]);
        const float im = cimagf(fd[k]);
        mag[k] = sqrtf(re * re + im * im);
    }
    pl_formant_set_sample_rate(f, (float)FH_SR);
    pl_formant_estimate(f, 0, mag);
    env = pl_formant_envelope(f, 0);
    for (k = 0; k <= FH_N2; ++k)
        out[k] = (env != NULL) ? logf(env[k] + 1.0e-12f) : 0.0f;
    pl_formant_destroy(&f);
}

/* Sucht den Faktor r, sodass env(test, f) ~ env(base, f / r). */
static double fit_scale(const float* base, const float* test, int start)
{
    static float l0[FH_N2 + 1];
    static float l1[FH_N2 + 1];
    double bestR = 1.0, bestErr = 1.0e30;
    int rstep;

    log_env(base, start, l0);
    log_env(test, start, l1);
    for (rstep = 0; rstep <= 140; ++rstep) {
        const double r = 0.86 + 0.002 * (double)rstep;
        double sum = 0.0, sumd = 0.0, sumsq = 0.0;
        int cnt = 0;
        int k;
        for (k = 1; k < FH_N2; ++k) {
            const double f = (double)k * FH_SR / (double)FH_NFFT;
            const double pos = (double)k / r;
            int b0;
            double fr, ref;
            if (f < 400.0 || f > 3500.0)
                continue;
            if (pos >= (double)(FH_N2 - 1))
                continue;
            b0 = (int)pos;
            fr = pos - (double)b0;
            ref = (double)l0[b0] + ((double)l0[b0 + 1] - (double)l0[b0]) * fr;
            sum += (double)l1[k] - ref;
            sumsq += ((double)l1[k] - ref) * ((double)l1[k] - ref);
            ++cnt;
        }
        if (cnt < 50)
            continue;
        sumd = sum / (double)cnt;
        /* Varianz um die mittlere Pegeldifferenz (pegelunabhaengig). */
        {
            const double err = sumsq - 2.0 * sumd * sum
                             + (double)cnt * sumd * sumd;
            if (err < bestErr) {
                bestErr = err;
                bestR = r;
            }
        }
    }
    return bestR;
}

/* ------------------------------------------------------------------ */
/*            FH1: Phase Vocoder (sparta_pitchShift)                  */
/* ------------------------------------------------------------------ */
static void run_sparta(float scale, int useScale, const float* in,
                       int nSamples, float* out)
{
    void* h = NULL;
    int pos = 0;

    sparta_pitchShift_create(&h, 1, 4096, 4, (float)FH_SR);
    sparta_pitchShift_setFormantMode(h, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    sparta_pitchShift_setDetectedF0(h, 110.0f);
    if (useScale)
        sparta_pitchShift_setFormantScale(h, scale);
    while (pos < nSamples) {
        int nb = nSamples - pos;
        if (nb > 256)
            nb = 256;
        sparta_pitchShift_apply(h, 1.0f, nb,
                                (float*)(in + pos), out + pos);
        pos += nb;
    }
    sparta_pitchShift_destroy(&h);
}

/* WP-99e FH1f: Pitch 1.68 + Formant-Scale 1.50 im REGION-Modus. Die
 * gewarpte Huellkurve wird hier EINMAL pro Frame gebaut und sowohl fuer die
 * Analyse-Grenze (gMax) als auch fuer die Synthese verwendet. */
static void run_sparta_region(float factor, float scale, const float* in,
                              int nSamples, float* out)
{
    void* h = NULL;
    int pos = 0;

    sparta_pitchShift_create(&h, 1, 4096, 4, (float)FH_SR);
    sparta_pitchShift_setFormantMode(h, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    sparta_pitchShift_setDetectedF0(h, 110.0f);
    sparta_pitchShift_setFormantScale(h, scale);
    sparta_pitchShift_setPhaseLockMode(h, SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION);
    while (pos < nSamples) {
        int nb = nSamples - pos;
        if (nb > 256)
            nb = 256;
        sparta_pitchShift_apply(h, factor, nb, (float*)(in + pos), out + pos);
        pos += nb;
    }
    sparta_pitchShift_destroy(&h);
}

static void test_fh1_vocoder(void)
{
    const int n = (int)(1.6 * FH_SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* a = (float*)calloc((size_t)n, sizeof(float));
    float* b = (float*)calloc((size_t)n, sizeof(float));
    float* c = (float*)calloc((size_t)n, sizeof(float));
    float* d = (float*)calloc((size_t)n, sizeof(float));
    const int start = n - FH_NFFT;
    double pa, pb, pc, pd, ra;

    printf("FH1 - Phase-Vocoder-Cepstrum-Formant-Scale\n");
    if (in == NULL || a == NULL || b == NULL || c == NULL || d == NULL) {
        check(0, "FH1", "Allokation fehlgeschlagen");
        goto done;
    }
    make_vowel(in, n);

    run_sparta(1.0f, 1, in, n, a);       /* explizit 1.0 */
    run_sparta(1.0f, 0, in, n, b);       /* nie gesetzt */
    printf("  INFO: FH1 Basis F1=%.1f Hz F2=%.1f Hz\n",
           peak_hz(a, start, 520.0, 860.0),
           peak_hz(a, start, 900.0, 1420.0));
    check(memcmp(a, b, (size_t)n * sizeof(float)) == 0,
          "FH1a", "scale = 1.0 bit-identisch zum ungesetzten Referenzlauf");

    run_sparta(0.92f, 1, in, n, c);
    run_sparta(1.08f, 1, in, n, d);
    check(all_finite(c, n) && all_finite(d, n), "FH1b", "Ausgang endlich");

    pa = peak_hz(c, start, 520.0, 860.0) / 730.0;
    pb = peak_hz(d, start, 520.0, 860.0) / 730.0;
    pc = peak_hz(c, start, 900.0, 1420.0) / 1090.0;
    pd = peak_hz(d, start, 900.0, 1420.0) / 1090.0;
    printf("  INFO: F1 scale 0.92 -> %.3f, 1.08 -> %.3f; "
           "F2 -> %.3f / %.3f\n", pa, pb, pc, pd);
    {
        const double fitC = fit_scale(a, c, start);
        const double fitD = fit_scale(a, d, start);
        printf("  INFO: FH1 Envelope-Fit 0.92 -> %.3f, 1.08 -> %.3f\n",
               fitC, fitD);
        check(fabs(fitC - 0.92) <= 0.025 && fabs(fitD - 1.08) <= 0.025,
              "FH1c", "Spektrale Lage folgt der Skalierung (+/-2.5 %)");
    }
    check(fabs(pc - 0.92) <= 0.025 && fabs(pd - 1.08) <= 0.025,
          "FH1d", "F2 folgt der Skalierung (+/-8 % +/-2.5 %)");

    ra = rms_of(a, start, FH_NFFT);
    {
        const double rc = rms_of(c, start, FH_NFFT);
        const double rd = rms_of(d, start, FH_NFFT);
        const double dbC = 20.0 * log10((rc + 1e-12) / (ra + 1e-12));
        const double dbD = 20.0 * log10((rd + 1e-12) / (ra + 1e-12));
        printf("  INFO: RMS 0.92 -> %+.2f dB, 1.08 -> %+.2f dB\n", dbC, dbD);
        check(fabs(dbC) <= 1.5 && fabs(dbD) <= 1.5,
              "FH1e", "RMS bleibt innerhalb +/-1.5 dB");
    }

    /* WP-99e FH1f: breite Warpung + starker Up-Shift im REGION-Modus.
     * Vorher zog die gMax-Grenze gegen die UNgewarpte Huelle; jetzt laufen
     * Ziel-Huelle und Bin-Achse konsistent, der Ausgang bleibt begrenzt. */
    {
        float* e = (float*)calloc((size_t)n, sizeof(float));
        double inPeak = 0.0, outPeak = 0.0;
        int i;
        char det[160];

        if (e == NULL) {
            check(0, "FH1f", "Allokation fehlgeschlagen");
            goto done;
        }
        for (i = 0; i < n; ++i) {
            const double a = fabs((double)in[i]);
            if (a > inPeak)
                inPeak = a;
        }
        run_sparta_region(1.68f, 1.50f, in, n, e);
        for (i = 0; i < n; ++i) {
            const double a = fabs((double)e[i]);
            if (a > outPeak)
                outPeak = a;
        }
        snprintf(det, sizeof(det), "inPk=%.3f outPk=%.3f (Grenze %.3f)",
                 inPeak, outPeak, 1.8 * inPeak);
        check(all_finite(e, n) && outPeak < 1.8 * inPeak
              && outPeak < 1.0e3,
              "FH1f", det);
        free(e);
    }

done:
    free(in); free(a); free(b); free(c); free(d);
}

/* ------------------------------------------------------------------ */
/*                 FH2: PL_Lpc SpecWarp512                            */
/* ------------------------------------------------------------------ */
static void render_lpc(float scale, int useScale, int delay, const float* in,
                       int nBlocks, int blk, float* out)
{
    PL_Lpc* l = pl_lpc_create(1, FH_SR, blk);
    float* res = (float*)calloc((size_t)blk, sizeof(float));
    int b;

    pl_lpc_set_delay(l, delay);
    if (useScale)
        pl_lpc_set_formant_scale(l, (double)scale);
    for (b = 0; b < nBlocks; ++b) {
        const float* pin[1];
        float* pres[1];
        float* pout[1];
        pin[0] = in + (size_t)b * (size_t)blk;
        pres[0] = res;
        pout[0] = out + (size_t)b * (size_t)blk;
        pl_lpc_analyze(l, (const float* const*)pin, (float* const*)pres,
                       1, blk);
        pl_lpc_synthesize(l, (const float* const*)pres, (float* const*)pout,
                          1, blk);
    }
    free(res);
    pl_lpc_destroy(&l);
}

static void test_fh2_lpc(void)
{
    const int blk = 256;
    const int nBlocks = (int)(2.4 * FH_SR / (double)blk);
    const int n = nBlocks * blk;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* a = (float*)calloc((size_t)n, sizeof(float));
    float* b = (float*)calloc((size_t)n, sizeof(float));
    float* c = (float*)calloc((size_t)n, sizeof(float));
    float* d = (float*)calloc((size_t)n, sizeof(float));
    float* sweep = (float*)calloc((size_t)(40 * blk), sizeof(float));
    const int start = n - FH_NFFT;
    double pa, pb, pc, pd;

    printf("FH2 - PL_Lpc SpecWarp512 (delay 0 und 197)\n");
    if (in == NULL || a == NULL || b == NULL || c == NULL || d == NULL
        || sweep == NULL) {
        check(0, "FH2", "Allokation fehlgeschlagen");
        goto done;
    }
    make_vowel(in, n);

    render_lpc(1.0f, 1, 0, in, nBlocks, blk, a);
    render_lpc(1.0f, 0, 0, in, nBlocks, blk, b);
    printf("  INFO: FH2 Basis F1=%.1f Hz F2=%.1f Hz\n",
           peak_hz(a, start, 520.0, 880.0),
           peak_hz(a, start, 900.0, 1420.0));
    check(memcmp(a, b, (size_t)n * sizeof(float)) == 0,
          "FH2a", "scale = 1.0 bit-identisch zum ungesetzten Referenzlauf");
    check(all_finite(a, n), "FH2b", "Basis-Ausgang endlich");

    render_lpc(0.92f, 1, 0, in, nBlocks, blk, c);
    render_lpc(1.08f, 1, 0, in, nBlocks, blk, d);
    check(all_finite(c, n) && all_finite(d, n), "FH2c", "Ausgang endlich");
    pa = peak_hz(c, start, 520.0, 880.0) / 730.0;
    pb = peak_hz(d, start, 520.0, 880.0) / 730.0;
    pc = peak_hz(c, start, 900.0, 1420.0) / 1090.0;
    pd = peak_hz(d, start, 900.0, 1420.0) / 1090.0;
    printf("  INFO: F1 scale 0.92 -> %.3f, 1.08 -> %.3f; "
           "F2 -> %.3f / %.3f\n", pa, pb, pc, pd);
    {
        const double fitC = fit_scale(a, c, start);
        const double fitD = fit_scale(a, d, start);
        printf("  INFO: FH2 Envelope-Fit 0.92 -> %.3f, 1.08 -> %.3f\n",
               fitC, fitD);
        check(fabs(fitC - 0.92) <= 0.025 && fabs(fitD - 1.08) <= 0.025,
              "FH2d", "Spektrale Lage folgt der Skalierung (+/-2.5 %)");
    }
    (void)pa; (void)pb; (void)pc; (void)pd;

    /* Sweep bei delay = 197 (delay % 128 != 0): Mid-Block-Sync-Guard. */
    {
        PL_Lpc* l = pl_lpc_create(1, FH_SR, blk);
        float* res = (float*)calloc((size_t)blk, sizeof(float));
        int b;
        int finite = 1;
        double peak = 0.0;
        pl_lpc_set_delay(l, 197);
        for (b = 0; b < 240; ++b) {
            const float* pin[1];
            float* pres[1];
            float* pout[1];
            int i;
            const double sc = (b < 80) ? 0.88
                            : (b < 160) ? (0.88 + (1.12 - 0.88)
                                          * (double)(b - 80) / 80.0)
                            : 1.12;
            pl_lpc_set_formant_scale(l, sc);
            pin[0] = in + (size_t)(b % (nBlocks - 1)) * (size_t)blk;
            pres[0] = res;
            pout[0] = sweep;
            pl_lpc_analyze(l, (const float* const*)pin,
                           (float* const*)pres, 1, blk);
            pl_lpc_synthesize(l, (const float* const*)pres,
                              (float* const*)pout, 1, blk);
            for (i = 0; i < blk; ++i) {
                if (!isfinite(sweep[i]))
                    finite = 0;
                if (fabs((double)sweep[i]) > peak)
                    peak = fabs((double)sweep[i]);
            }
        }
        printf("  INFO: Sweep peak=%.3f\n", peak);
        check(finite && peak < 20.0, "FH2f",
              "Sweep 0.88 -> 1.12 (delay 197) endlich und begrenzt");
        free(res);
        pl_lpc_destroy(&l);
    }

    /* WP-99c: extremer Humanize-Bereich (Formant Spread 45 % -> Skalen
     * 0.6376/1.5683) muss im SpecWarp512-Pfad endlich und begrenzt bleiben. */
    {
        PL_Lpc* l = pl_lpc_create(1, FH_SR, blk);
        float* res = (float*)calloc((size_t)blk, sizeof(float));
        int b;
        int finite = 1;
        double peak = 0.0;
        pl_lpc_set_delay(l, 197);
        for (b = 0; b < 240; ++b) {
            const float* pin[1];
            float* pres[1];
            float* pout[1];
            int i;
            const double sc = (b < 80) ? exp(-0.45)
                            : (b < 160) ? (exp(-0.45) + (exp(0.45) - exp(-0.45))
                                          * (double)(b - 80) / 80.0)
                            : exp(0.45);
            pl_lpc_set_formant_scale(l, sc);
            pin[0] = in + (size_t)(b % (nBlocks - 1)) * (size_t)blk;
            pres[0] = res;
            pout[0] = sweep;
            pl_lpc_analyze(l, (const float* const*)pin,
                           (float* const*)pres, 1, blk);
            pl_lpc_synthesize(l, (const float* const*)pres,
                              (float* const*)pout, 1, blk);
            for (i = 0; i < blk; ++i) {
                if (!isfinite(sweep[i]))
                    finite = 0;
                if (fabs((double)sweep[i]) > peak)
                    peak = fabs((double)sweep[i]);
            }
        }
        printf("  INFO: Extreme-45%% peak=%.3f\n", peak);
        check(finite && peak < 20.0, "FH2g",
              "Formant Spread 45 % (0.6376..1.5683) endlich und begrenzt");
        free(res);
        pl_lpc_destroy(&l);
    }

done:
    free(in); free(a); free(b); free(c); free(d); free(sweep);
}

/* ------------------------------------------------------------------ */
/*        FH3: alle 5 Motoren in der PL_PolyEngine                    */
/* ------------------------------------------------------------------ */
static void poly_setup(PL_PolyEngine* e, int motor, int formantMode,
                       float amount, float spread, int maxVoices, int maxBlock)
{
    PL_HumanizeParams hp;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_formant_mode(e, formantMode);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_fixed_reference_note(e, 69);
    pl_poly_engine_set_glide_ms(e, 0.0f);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_max_voices(e, maxVoices);
    hp.amount = amount;
    hp.timingMs = 0.0f;
    hp.detuneCents = 0.0f;
    hp.scoop = 0.0f;
    hp.dynamics = 0.0f;
    hp.formantSpreadPct = spread;
    hp.retriggerMs = 0.0f;
    hp.voiceCharacterPct = 0.0f;
    pl_poly_engine_set_humanize(e, &hp);
    pl_poly_engine_prepare(e, FH_SR, 1, maxBlock);
}

static void poly_render(int motor, int formantMode, float amount, float spread,
                        const float* in, int nBlocks, int blk, float* out)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    int b;

    poly_setup(e, motor, formantMode, amount, spread, 4, blk);
    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    for (b = 0; b < nBlocks; ++b) {
        const float* pin[1];
        float* pout[1];
        pin[0] = in + (size_t)b * (size_t)blk;
        pout[0] = out + (size_t)b * (size_t)blk;
        pl_poly_engine_process(e, (const float* const*)pin,
                               (float* const*)pout, 1, blk);
    }
    pl_poly_engine_destroy(&e);
}

static void test_fh3_poly_all_motors(void)
{
    const int blk = 256;
    const int nBlocks = 120;
    const int n = nBlocks * blk;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* base = (float*)calloc((size_t)n, sizeof(float));
    float* noSpread = (float*)calloc((size_t)n, sizeof(float));
    float* spread = (float*)calloc((size_t)n, sizeof(float));
    float* extreme = (float*)calloc((size_t)n, sizeof(float));
    float* offSpread = (float*)calloc((size_t)n, sizeof(float));
    float* baseOff = (float*)calloc((size_t)n, sizeof(float));
    int m;

    printf("FH3 - alle 5 Motoren (0 %% bit-identisch, 5/45 %% hoerbar, Off inert)\n");
    if (in == NULL || base == NULL || noSpread == NULL || spread == NULL
        || extreme == NULL || offSpread == NULL || baseOff == NULL) {
        check(0, "FH3", "Allokation fehlgeschlagen");
        goto done;
    }
    make_vowel(in, n);

    for (m = 0; m <= 4; ++m) {
        char msg[160];
        int i, fin = 1, differs = 0;
        double df = 0.0, en = 0.0;

        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 0.0f, 0.0f,
                    in, nBlocks, blk, base);
        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 0.0f,
                    in, nBlocks, blk, noSpread);
        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 5.0f,
                    in, nBlocks, blk, spread);
        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, 1.0f, 45.0f,
                    in, nBlocks, blk, extreme);
        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 0.0f, 0.0f,
                    in, nBlocks, blk, baseOff);
        poly_render(m, SPARTA_PITCH_SHIFT_FORMANT_IGNORE, 1.0f, 5.0f,
                    in, nBlocks, blk, offSpread);

        snprintf(msg, sizeof(msg), "Motor %d", m);
        check(memcmp(base, noSpread, (size_t)n * sizeof(float)) == 0,
              "FH3a", msg);
        check(memcmp(baseOff, offSpread, (size_t)n * sizeof(float)) == 0,
              "FH3b", msg);

        for (i = 0; i < n; ++i) {
            if (!isfinite(spread[i]))
                fin = 0;
            df += ((double)spread[i] - base[i]) * ((double)spread[i] - base[i]);
            en += (double)base[i] * (double)base[i];
            if (memcmp(&spread[i], &base[i], sizeof(float)) != 0)
                differs = 1;
        }
        snprintf(msg, sizeof(msg),
                 "Motor %d: diffRMS=%.6f", m,
                 sqrt(df / (double)n));
        check(fin && differs && df > 1.0e-6 * (en + 1.0e-12),
              "FH3c", msg);

        /* WP-99c: Formant Spread 45 % bleibt endlich und begrenzt; die
         * Voiced-Engines (insb. Vocoder und WSOLA) liefern weiterhin
         * hoerbaren Unterschied zur Basis. */
        fin = 1;
        differs = 0;
        {
            double peak = 0.0;
            for (i = 0; i < n; ++i) {
                if (!isfinite(extreme[i]))
                    fin = 0;
                if (fabs((double)extreme[i]) > peak)
                    peak = fabs((double)extreme[i]);
                if (memcmp(&extreme[i], &base[i], sizeof(float)) != 0)
                    differs = 1;
            }
            snprintf(msg, sizeof(msg), "Motor %d: 45 %% peak=%.3f", m, peak);
            check(fin && differs && peak < 20.0, "FH3d", msg);
        }
    }

done:
    free(in); free(base); free(noSpread); free(spread); free(extreme);
    free(offSpread); free(baseOff);
}

/* ------------------------------------------------------------------ */
/*         FH4: 16 Stimmen, Blockgroessen, RT-Allokationen            */
/* ------------------------------------------------------------------ */
static void test_fh4_16_voices(void)
{
    static const int blocks[4] = { 1, 64, 128, 512 };
    static const int motors[2] = { PL_VOICE_MOTOR_VOCODER,
                                   PL_VOICE_MOTOR_WSOLA };
    int bi, mi;

    printf("FH4 - 16 Stimmen / Blockgroessen 1..512 / RT-Guard\n");
    for (mi = 0; mi < 2; ++mi) {
        for (bi = 0; bi < 4; ++bi) {
            const int blk = blocks[bi];
            const int total = (int)(0.15 * FH_SR);
            const int nBlocks = total / blk;
            PL_PolyEngine* e = pl_poly_engine_create();
            float* in = (float*)calloc((size_t)blk, sizeof(float));
            float* out = (float*)calloc((size_t)blk, sizeof(float));
            int b, v, i, finite = 1;
            char msg[160];

            if (e == NULL || in == NULL || out == NULL) {
                check(0, "FH4", "Allokation fehlgeschlagen");
                free(in); free(out);
                pl_poly_engine_destroy(&e);
                continue;
            }
            poly_setup(e, motors[mi], SPARTA_PITCH_SHIFT_FORMANT_PRESERVE,
                       1.0f, 6.0f, 16, blk);
            for (v = 0; v < 16; ++v)
                pl_poly_engine_note_on(e, 36 + v, 100);

            pl_rt_guard_reset();
            pl_rt_guard_enter("fh4 16 voices");
            for (b = 0; b < nBlocks; ++b) {
                const float* pin[1];
                float* pout[1];
                for (i = 0; i < blk; ++i) {
                    const double t = (double)(b * blk + i) / FH_SR;
                    in[i] = 0.2f * (float)sin(2.0 * FH_PI * 220.0 * t);
                }
                pin[0] = in;
                pout[0] = out;
                pl_poly_engine_process(e, (const float* const*)pin,
                                       (float* const*)pout, 1, blk);
                for (i = 0; i < blk; ++i)
                    if (!isfinite(out[i]))
                        finite = 0;
            }
            pl_rt_guard_exit();

            snprintf(msg, sizeof(msg), "Motor %d, Block %d, Violations %d",
                     motors[mi], blk, pl_rt_guard_violation_count());
            check(finite && pl_rt_guard_violation_count() == 0,
                  "FH4", msg);

            free(in);
            free(out);
            pl_poly_engine_destroy(&e);
        }
    }
}

/* ------------------------------------------------------------------ */
/*   FH5: Hochton-Gleite durch die volle Instanz (WP-99e)             */
/* ------------------------------------------------------------------ */

#define FH5_BLK    ( 128 )
#define FH5_LEN    ( 120000 )   /* 2,5 s @ 48 kHz */
#define FH5_SETTLE ( 200 )      /* 533 ms Vorlauf (in Bloecken) */
/* WP-99e: Messfenster fuer das Pumpen. 2400 Samples = 50 ms = 13 C4-Perioden
 * (C4 = 183 Samples). Einzelne 128-Sample-Bloecke sind kuerzer als eine
 * Periode und tragen keinen Pegel. Gemessen wird das Verhaeltnis
 * outRms/inRms, damit die EIGEN-Schwankung der Eingangsgleite (Teilton-
 * verteilung wandert durch die festen Formanten) herausfaellt. */
#define FH5_WIN    ( 2400 )

typedef struct {
    double peak;
    int    over80;
    double ratioMinDb;
    double ratioMaxDb;
    int    ratioWins;
    double agcMax;
    double burstMin;
    int    nonFinite;
} Fh5Measure;

/* Realistischer Kopfstimm-Vokal: f0 gleitet 330 -> 750 Hz, drei Formanten
 * (730/1090/2440 Hz) formen die Teiltonamplituden. Spitze auf 0.25 normiert. */
static void fh5_glide(float* dst, int n)
{
    double phase = 0.0;
    double peak = 0.0;
    int i, k;

    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)n;
        const double f0 = 330.0 * pow(750.0 / 330.0, t);
        double v = 0.0;

        for (k = 1; k <= 40; ++k) {
            const double fk = f0 * (double)k;
            double amp;
            if (fk > 0.45 * FH_SR)
                break;
            amp = 0.02
                + 1.0 / (1.0 + ((fk - 730.0) / 90.0) * ((fk - 730.0) / 90.0))
                + 0.70 / (1.0 + ((fk - 1090.0) / 110.0)
                                   * ((fk - 1090.0) / 110.0))
                + 0.50 / (1.0 + ((fk - 2440.0) / 200.0)
                                   * ((fk - 2440.0) / 200.0));
            v += amp * sin(phase * (double)k);
        }
        dst[i] = (float)v;
        if (fabs(v) > peak)
            peak = fabs(v);
        phase += 2.0 * FH_PI * f0 / FH_SR;
    }
    if (peak > 1.0e-12) {
        const float g = (float)(0.25 / peak);
        for (i = 0; i < n; ++i)
            dst[i] *= g;
    }
}

static void fh5_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* Exakte Nutzer-Konfiguration: WSOLA, MIDI Poly C4, Formant Preserve,
 * Gospel Loose, Voice Mix Auto AGC, Dry/Wet 75 %. */
static void fh5_params(PL_ParamBlock* b, int model, float spreadPct)
{
    fh5_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE]  = (float)PL_SRC_MIDI_POLY;
    b->value[PL_PARAM_ENGINE_MOTOR]  = (float)PL_VOICE_MOTOR_WSOLA;
    b->value[PL_PARAM_FORMANT_MODE]  = 1.0f;   /* Preserve */
    b->value[PL_PARAM_FORMANT_MODEL] = (float)model;
    b->value[PL_PARAM_VOICE_MIX]     = 2.0f;   /* Auto AGC */
    b->value[PL_PARAM_DRY_WET]       = 75.0f;
    b->value[PL_PARAM_MAX_VOICES]    = 1.0f;
    b->value[PL_PARAM_HUMANIZE_AMOUNT]         = 90.0f;
    b->value[PL_PARAM_HUMANIZE_TIMING_MS]      = 24.0f;
    b->value[PL_PARAM_HUMANIZE_DETUNE_CENTS]   = 18.0f;
    b->value[PL_PARAM_HUMANIZE_SCOOP]          = 65.0f;
    b->value[PL_PARAM_HUMANIZE_DYNAMICS]       = 55.0f;
    b->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = spreadPct;
    b->value[PL_PARAM_HUMANIZE_RETRIGGER_MS]   = 40.0f;
}

static void fh5_render(int model, float spreadPct, Fh5Measure* m)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    PL_MidiInEvent ev = {0};

    PL_InstanceState st;
    static float glide[FH5_LEN];
    float in[FH5_BLK];
    float outL[FH5_BLK];
    const float* pins[1];
    float* pouts[1];
    const int nBlocks = FH5_LEN / FH5_BLK;
    int blk, i;
    /* 50-ms-Fenster: Ein- und Ausgangsenergie getrennt sammeln. */
    long winStart = 0;
    int winCount = 0;
    double winInSq = 0.0, winOutSq = 0.0;

    memset(m, 0, sizeof(*m));
    m->ratioMinDb = 1.0e30;
    m->ratioMaxDb = -1.0e30;
    m->burstMin = 1.0;
    fh5_glide(glide, FH5_LEN);

    fh5_params(&b, model, spreadPct);
    inst = pl_instance_create();
    if (inst == NULL) {
        m->nonFinite = 1;
        return;
    }
    if (pl_instance_prepare(inst, FH_SR, FH5_BLK, 1, 1, &b) != 0) {
        pl_instance_destroy(&inst);
        m->nonFinite = 1;
        return;
    }
    pl_instance_set_param(inst, PL_PARAM_MAX_VOICES, 1.0f);
    pl_instance_service(inst);

    pins[0] = in;
    pouts[0] = outL;

    memset(&ev, 0, sizeof(ev));
    ev.type = PL_MIDIIN_NOTE_ON;
    ev.channel = 1;
    ev.note = 60;                       /* MIDI Poly C4 */
    ev.velocity = 100;
    ev.sampleOffset = 0;

    pl_rt_guard_reset();
    pl_rt_guard_enter("fh5 glide");
    for (blk = 0; blk < nBlocks; ++blk) {
        for (i = 0; i < FH5_BLK; ++i)
            in[i] = glide[blk * FH5_BLK + i];

        pl_instance_state_get(inst, &st);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            b.value[i] = st.param[i];
        b.generation = (unsigned)(blk + 1);

        pl_instance_begin_block(inst, &b);
        {
            PL_MidiOutEvent oev[4];
            int nOut = 0;
            pl_instance_process(inst, (const float* const*)pins, pouts,
                                1, 1, FH5_BLK, (blk == 0) ? &ev : NULL,
                                (blk == 0) ? 1 : 0, oev, 4, &nOut);
        }
        pl_instance_service(inst);

        for (i = 0; i < FH5_BLK; ++i) {
            const float a = fabsf(outL[i]);

            if (!isfinite(outL[i]))
                m->nonFinite++;
            if ((double)a > m->peak)
                m->peak = (double)a;
            if (a >= 0.80f)
                m->over80++;

            winInSq  += (double)in[i] * (double)in[i];
            winOutSq += (double)outL[i] * (double)outL[i];
            ++winCount;
            if (winCount >= FH5_WIN) {
                const double inRms  = sqrt(winInSq / (double)winCount);
                const double outRms = sqrt(winOutSq / (double)winCount);

                if (winStart >= (long)FH5_SETTLE * FH5_BLK
                    && inRms > 1.0e-4 && outRms > 1.0e-7) {
                    const double rDb = 20.0 * log10(outRms / inRms);

                    if (rDb < m->ratioMinDb)
                        m->ratioMinDb = rDb;
                    if (rDb > m->ratioMaxDb)
                        m->ratioMaxDb = rDb;
                    ++m->ratioWins;
                }
                winInSq = winOutSq = 0.0;
                winCount = 0;
                winStart += FH5_WIN;
            }
        }
        if (blk >= FH5_SETTLE) {
            PL_UiState ui;

            memset(&ui, 0, sizeof(ui));
            pl_instance_get_ui(inst, &ui);
            if (isfinite(ui.agcGain) && (double)ui.agcGain > m->agcMax)
                m->agcMax = (double)ui.agcGain;
            if (isfinite(ui.lpcBurstGain)
                && (double)ui.lpcBurstGain < m->burstMin)
                m->burstMin = (double)ui.lpcBurstGain;
        }
    }
    pl_rt_guard_exit();
    pl_instance_destroy(&inst);
}

static void fh5_case(int model, float spreadPct)
{
    Fh5Measure m;
    char det[220];
    double pumpDb = 1.0e9;

    fh5_render(model, spreadPct, &m);
    if (m.ratioWins > 0)
        pumpDb = m.ratioMaxDb - m.ratioMinDb;
    snprintf(det, sizeof(det),
             "model=%d spread=%.1f%% peak=%.3f >=0.80:%d "
             "pump=%.2f dB (out/in %+.2f..%+.2f, %d Fenster) "
             "agc=%.2f burst=%.3f nan=%d",
             model, (double)spreadPct, m.peak, m.over80,
             pumpDb, m.ratioMinDb, m.ratioMaxDb, m.ratioWins,
             m.agcMax, m.burstMin, m.nonFinite);
    printf("  INFO: FH5 %s\n", det);
    check(m.nonFinite == 0 && m.peak < 0.65 && m.over80 == 0, "FH5a", det);
    check(m.ratioWins > 0 && pumpDb < 6.0 && m.agcMax < 1.65
          && m.burstMin >= 0.60,
          "FH5b", det);
    check(pl_rt_guard_violation_count() == 0, "FH5c", det);
}

static void test_fh5_high_pitch_glide(void)
{
    printf("FH5 - Hochton-Vokalgleite (f0 330->750 Hz), WSOLA/MIDI-Poly-C4\n");

    fh5_case(0, 5.5f);
    fh5_case(0, 0.0f);
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    fh5_case(1, 5.5f);
    fh5_case(1, 0.0f);
#endif
}

int main(void)
{
    printf("formant_humanize_test: Start\n");
    test_fh1_vocoder();
    test_fh2_lpc();
    test_fh3_poly_all_motors();
    test_fh4_16_voices();
    test_fh5_high_pitch_glide();
    printf("%s (%d Fehler)\n",
           (g_fail == 0) ? "FH1..FH5 BESTANDEN" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
