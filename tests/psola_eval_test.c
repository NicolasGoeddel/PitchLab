/*
 * PitchLab - WP-47 (schlank): PSOLA gegen den heutigen Vocoder
 *
 * Reine Bewertung, KEIN Produktivpfad und keine Engine-Integration. Verglichen
 * werden genau zwei Motoren:
 *   - "Vocoder": der bestehende Sparta-Phasen-Vocoder (FFT 1024, Osamp 4,
 *     Latenz 128 + 1024 = 1152 Samples = 24 ms),
 *   - "PSOLA":   der Testprototyp aus tests/support/pl_psola_proto.{h,c}
 *     (Koerner zwei Perioden, Hann, 50 % Ueberlappung, Periodenmarken aus dem
 *     vorhandenen YIN/CMNDF-Detektor).
 *
 * Gemessen werden die WP-47-Kennzahlen:
 *   - Latenz (algorithmisch: Vocoder pl_latency_samples(fft), PSOLA der
 *     zurueckgegebene Synthese-Offset D),
 *   - Tonhoehenfehler in Cent auf einem stationaeren Sinus,
 *   - Rechenlast als x-Echtzeit (Wanduhr, nur Orientierung),
 *   - Klick-Metrik max|delta|/RMS (wie tests/mix_test.c),
 *   - Formant-/Huellkurvenverschiebung als Verhaeltnis der Spektralschwerpunkte
 *     (Ausgang/Trocken) auf einem vokalaehnlichen Signal,
 *   - Verhalten bei sprachaehnlichem Material (voiced + Zischlaute) und bei
 *     einem Dreiklang (dokumentierte Grenze: Periodenschaetzung mehrdeutig).
 *
 * Harte Pruefungen (bewusst schlank):
 *   P1 PSOLA-Tonhoehe auf dem Sinus <= 5 Cent.
 *   P2 PSOLA-Latenz bei C3 (130 Hz) <= 20 ms.
 *   P3 PSOLA-Klick auf dem Sinus < 0.5; alle Ausgaenge finit.
 *   P4 Determinismus: zwei PSOLA-Laeufe byte-gleich.
 *   P5 Vocoder-Latenz == pl_latency_samples(1024).
 * Formant- und Sprach-/Akkordwerte werden berichtet, aber nicht mit einer
 * erfundenen Schwelle "gruen gemacht"; die Empfehlung steht in docs/STATUS.md.
 *
 * Reines C11, keine Host-Abhaengigkeit. Laufzeit klein (2-s-Szenen).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <stdint.h>

#include "sparta_pitch_shift.h"
#include "pl_pitch_detect.h"
#include "pl_latency.h"
#include "pl_psola_proto.h"

#define EV_SR        ( 48000 )
#define EV_N         ( 96000 )       /* 2 s */
#define EV_BLOCK     ( 128 )
#define EV_STRIDE    ( 128 )         /* Periodenstuetzstellen */
#define EV_PI        ( 3.14159265358979323846 )

#define EV_VOC_FFT   ( 1024 )
#define EV_VOC_OS    ( 4 )

#define EV_TOL_CENTS ( 5.0 )
#define EV_TOL_LAT_MS ( 20.0 )
#define EV_CLICK_MAX ( 0.5 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double ev_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1.0e-9 * (double)ts.tv_nsec;
}

static uint32_t g_rng = 0x1BADB002u;

static float ev_noise(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static double ev_rms(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

static double ev_cents(double got, double ref)
{
    if (got <= 0.0 || ref <= 0.0)
        return 1.0e9;
    return 1200.0 * log2(got / ref);
}

static int ev_all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

/* max|delta| / RMS im Fenster [from, to). */
static double ev_click(const float* x, int from, int to)
{
    double maxD = 0.0;
    double rms = ev_rms(x, from, to);
    int i;
    for (i = (from > 0) ? from : 1; i < to; ++i) {
        const double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > maxD)
            maxD = d;
    }
    return (rms > 1e-12) ? maxD / rms : 0.0;
}

/* ------------------------------------------------------------------ */
/*                        Signalgeneratoren                          */
/* ------------------------------------------------------------------ */

static void ev_fill_sine(float* dst, int n, double f, double amp)
{
    int i;
    for (i = 0; i < n; ++i)
        dst[i] = (float)(amp * sin(2.0 * EV_PI * f * (double)i
                                    / (double)EV_SR));
}

static double ev_gauss(double f, double c, double w)
{
    const double d = (f - c) / w;
    return exp(-0.5 * d * d);
}

/* Vokalaehnlich: Teilton m*f0 mit (1/m)*(Glocke(F1) + 0.7*Glocke(F2)),
 * auf `amp` normiert. */
static void ev_fill_vowel(float* dst, int n, double f0,
                          double f1, double f2, double amp)
{
    double peak = 0.0;
    int m, i;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (m = 1; m * f0 <= 4000.0 && m < 80; ++m) {
        const double f = m * f0;
        const double a = (1.0 / (double)m)
                       * (ev_gauss(f, f1, 150.0)
                          + 0.7 * ev_gauss(f, f2, 250.0));
        for (i = 0; i < n; ++i) {
            const double v = a * sin(2.0 * EV_PI * f * (double)i
                                     / (double)EV_SR);
            dst[i] += (float)v;
            if (fabs(v) > peak)
                peak = fabs(v);
        }
    }
    if (peak > 1e-12) {
        const float sc = (float)(amp / peak);
        for (i = 0; i < n; ++i)
            dst[i] *= sc;
    }
}

/* Sprache: 200 ms vokalaehnlich (130 Hz), 80 ms Rauschen (Zischlaut), mit
 * 10-ms-Ueberblendung. Rein synthetisch und deterministisch. */
static void ev_fill_speech(float* dst, int n)
{
    const int voicedLen = (int)(0.200 * EV_SR);
    const int noiseLen  = (int)(0.080 * EV_SR);
    const int fade      = (int)(0.010 * EV_SR);
    int pos = 0;
    static float vow[EV_N];
    float peak = 0.0f;
    int i;

    g_rng = 0x1BADB002u;
    ev_fill_vowel(vow, n, 130.0, 700.0, 1200.0, 0.45);

    memset(dst, 0, (size_t)n * sizeof(float));
    while (pos < n) {
        int len = voicedLen;
        int k;
        if (len > n - pos)
            len = n - pos;
        for (k = 0; k < len; ++k) {
            const int idx = pos + k;
            float v = vow[idx];
            if (k < fade)
                v *= (float)k / (float)fade;
            if (k > len - fade)
                v *= (float)(len - k) / (float)fade;
            dst[idx] = v;
        }
        pos += len;
        if (pos >= n)
            break;

        len = noiseLen;
        if (len > n - pos)
            len = n - pos;
        for (k = 0; k < len; ++k) {
            const int idx = pos + k;
            float v = 0.30f * ev_noise();
            if (k < fade)
                v *= (float)k / (float)fade;
            if (k > len - fade)
                v *= (float)(len - k) / (float)fade;
            dst[idx] = v;
        }
        pos += len;
    }

    for (i = 0; i < n; ++i)
        if (fabsf(dst[i]) > peak)
            peak = fabsf(dst[i]);
    if (peak > 1e-6f) {
        const float sc = 0.5f / peak;
        for (i = 0; i < n; ++i)
            dst[i] *= sc;
    }
}

/* Dreiklang 220/277,18/329,63 Hz. */
static void ev_fill_chord(float* dst, int n)
{
    const double f[3] = { 220.0, 277.183, 329.628 };
    double peak = 0.0;
    int i, k;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (k = 0; k < 3; ++k)
        for (i = 0; i < n; ++i)
            dst[i] += (float)(0.15 * sin(2.0 * EV_PI * f[k] * (double)i
                                         / (double)EV_SR));
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > peak)
            peak = fabs((double)dst[i]);
    if (peak > 1e-12) {
        const float sc = (float)(0.5 / peak);
        for (i = 0; i < n; ++i)
            dst[i] *= sc;
    }
}

/* ------------------------------------------------------------------ */
/*                Periodenmarken aus dem vorhandenen Detektor        */
/* ------------------------------------------------------------------ */

static void ev_build_periods(const float* in, int n, float* periods, int nPeriods)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    float lastP = 0.0f;
    int pos = 0;
    int i;

    memset(periods, 0, (size_t)nPeriods * sizeof(float));
    if (d == NULL)
        return;
    pl_pitch_detect_prepare(d, (double)EV_SR);

    while (pos < n) {
        const int len = (n - pos < 256) ? (n - pos) : 256;
        PL_PitchResult r;
        int framePos = 0;
        int i0, i1;

        memset(&r, 0, sizeof(r));
        if (pl_pitch_detect_process(d, in + pos, len, &r, &framePos)) {
            lastP = (r.voiced && r.f0 > 0.0f)
                        ? (float)((double)EV_SR / (double)r.f0) : 0.0f;
        }
        i0 = pos / EV_STRIDE;
        i1 = (pos + len - 1) / EV_STRIDE;
        for (i = i0; i <= i1 && i < nPeriods; ++i)
            periods[i] = lastP;
        pos += len;
    }
    pl_pitch_detect_destroy(&d);
}

/* ------------------------------------------------------------------ */
/*                            Motoren                                */
/* ------------------------------------------------------------------ */

/* Vocoder (Ist): direkter Sparta-Aufruf, blockweise. Rueckgabe Latenz. */
static int ev_run_vocoder(const float* in, int n, float factor, float* out)
{
    void* h = NULL;
    float inb[EV_BLOCK];
    float outb[EV_BLOCK];
    int pos = 0;

    sparta_pitchShift_create(&h, 1, EV_VOC_FFT, EV_VOC_OS, (float)EV_SR);
    if (h == NULL) {
        memset(out, 0, (size_t)n * sizeof(float));
        return 0;
    }
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_resetFactor(h, factor);

    while (pos < n) {
        const int len = (n - pos < EV_BLOCK) ? (n - pos) : EV_BLOCK;
        int i;
        for (i = 0; i < len; ++i)
            inb[i] = in[pos + i];
        sparta_pitchShift_apply(h, factor, len, inb, outb);
        for (i = 0; i < len; ++i)
            out[pos + i] = outb[i];
        pos += len;
    }
    sparta_pitchShift_destroy(&h);
    return pl_latency_samples(EV_VOC_FFT);
}

/* PSOLA-Prototyp. Rueckgabe Synthese-Offset D in Samples. */
static int ev_run_psola(const float* in, int n, const float* periods,
                        float factor, float* out)
{
    PL_PsolaProto* p = pl_psola_proto_create((double)EV_SR, n);
    int d;
    if (p == NULL) {
        memset(out, 0, (size_t)n * sizeof(float));
        return 0;
    }
    d = pl_psola_proto_process(p, in, n, periods, EV_STRIDE, factor, out);
    pl_psola_proto_destroy(&p);
    return d;
}

/* ------------------------------------------------------------------ */
/*                          Messungen                                */
/* ------------------------------------------------------------------ */

/* Dominante Frequenz um `expected` per Goertzel (Hann-Fenster, 8192 Samples).
 * Der YIN-Detektor meldet den rauen PSOLA-Ausgang oft als unvoiced; fuer die
 * Bewertung ist die tatsaechliche Spektrallinie die fairere Messgroesse. */
static double ev_peak_near(const float* x, int n, int from, double expected)
{
    const int len = (n - from < 8192) ? (n - from) : 8192;
    double fmin, fmax, f;
    double bestF = 0.0, bestM = -1.0;

    if (len < 256 || expected <= 0.0)
        return 0.0;
    fmin = expected * 0.85;
    fmax = expected * 1.15;

    for (f = fmin; f <= fmax; f += 0.1) {
        const double w0 = 2.0 * EV_PI * f / (double)EV_SR;
        const double coeff = 2.0 * cos(w0);
        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
        double m;
        int i;

        for (i = 0; i < len; ++i) {
            const double w = 0.5 - 0.5 * cos(2.0 * EV_PI * (double)i
                                             / (double)(len - 1));
            s0 = (double)x[from + i] * w + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        m = s1 * s1 + s2 * s2 - coeff * s1 * s2;
        if (m > bestM) {
            bestM = m;
            bestF = f;
        }
    }
    return bestF;
}

/* Spektralschwerpunkt (80..4000 Hz) eines Hann-gefensterten 4096-Frames. */
static double ev_centroid(const float* x, int from, int n)
{
    const int len = (n - from < 4096) ? (n - from) : 4096;
    double num = 0.0, den = 0.0;
    int f, i;

    if (len < 64)
        return 0.0;
    for (f = 80; f <= 4000; f += 20) {
        double re = 0.0, im = 0.0;
        const double w0 = 2.0 * EV_PI * (double)f / (double)EV_SR;
        for (i = 0; i < len; ++i) {
            const double w = 0.5 - 0.5 * cos(2.0 * EV_PI * (double)i
                                             / (double)(len - 1));
            const double a = w0 * (double)i;
            re += (double)x[from + i] * w * cos(a);
            im -= (double)x[from + i] * w * sin(a);
        }
        {
            const double m = re * re + im * im;
            num += (double)f * m;
            den += m;
        }
    }
    return (den > 1e-30) ? num / den : 0.0;
}

/* ------------------------------------------------------------------ */
/*                              Scenes                               */
/* ------------------------------------------------------------------ */

typedef struct {
    const char* name;
    double      f0;
    double      factor;
    float       click;
    double      rms;
    double      f0out;
    double      cents;
    int         latSamples;
    int         finite;
    double      secPerAudio;
    double      centroidRatio;   /* nur Vokal */
} EvRow;

static void ev_print_row(const EvRow* r, const char* motor)
{
    printf("  %-9s %-8s %7.2f %10.3f %11.2f %8.4f %8.3f %9.3f %8s\n",
           r->name, motor,
           1000.0 * (double)r->latSamples / (double)EV_SR,
           r->f0out,
           r->cents,
           r->rms,
           r->click,
           r->centroidRatio,
           r->finite ? "ja" : "NEIN");
}

int main(void)
{
    float* in  = (float*)malloc((size_t)EV_N * sizeof(float));
    float* voc = (float*)malloc((size_t)EV_N * sizeof(float));
    float* pso = (float*)malloc((size_t)EV_N * sizeof(float));
    float* pso2 = (float*)malloc((size_t)EV_N * sizeof(float));
    int nPeriods = (EV_N + EV_STRIDE - 1) / EV_STRIDE;
    float* periods = (float*)malloc((size_t)nPeriods * sizeof(float));
    EvRow rows[8];
    int nRows = 0;
    int i;

    if (in == NULL || voc == NULL || pso == NULL || pso2 == NULL
        || periods == NULL) {
        printf("Fehler: Puffer-Allokation fehlgeschlagen\n");
        return 1;
    }

    printf("PitchLab WP-47 (schlank): PSOLA gegen Vocoder\n");
    printf("SR %d Hz, 2-s-Szenen, Vocoder FFT %d/Osamp %d (Latenz %d = %.1f ms), "
           "PSOLA-Koerner zwei Perioden\n\n",
           EV_SR, EV_VOC_FFT, EV_VOC_OS,
           pl_latency_samples(EV_VOC_FFT),
           1000.0 * (double)pl_latency_samples(EV_VOC_FFT) / (double)EV_SR);

    printf("  %-9s %-8s %7s %10s %11s %8s %8s %9s %8s\n",
           "Szene", "Motor", "Lat/ms", "F0/Hz", "Fehler/ct", "RMS",
           "Klick", "Zentr/R", "finit");

    /* ---- 1. Sinus 220 Hz, Faktor 2^(3/12) ---- */
    {
        const double f0 = 220.0;
        const double f  = pow(2.0, 3.0 / 12.0);
        double t0;
        int latV, latP;
        EvRow rv, rp;

        memset(&rv, 0, sizeof(rv)); memset(&rp, 0, sizeof(rp));
        ev_fill_sine(in, EV_N, f0, 0.5);
        ev_build_periods(in, EV_N, periods, nPeriods);

        t0 = ev_now();
        latV = ev_run_vocoder(in, EV_N, (float)f, voc);
        rv.secPerAudio = ev_now() - t0;

        t0 = ev_now();
        latP = ev_run_psola(in, EV_N, periods, (float)f, pso);
        rp.secPerAudio = ev_now() - t0;

        /* Determinismus PSOLA. */
        (void)ev_run_psola(in, EV_N, periods, (float)f, pso2);

        rv.name = "Sinus220"; rv.f0 = f0; rv.factor = f;
        rv.latSamples = latV; rv.finite = ev_all_finite(voc, EV_N);
        rv.f0out = ev_peak_near(voc, EV_N, latV + 9600, f0 * f);
        rv.cents = ev_cents(rv.f0out, f0 * f);
        rv.rms   = ev_rms(voc, latV + 9600, EV_N);
        rv.click = ev_click(voc, latV + 9600, EV_N);

        rp.name = "Sinus220"; rp.f0 = f0; rp.factor = f;
        rp.latSamples = latP; rp.finite = ev_all_finite(pso, EV_N);
        rp.f0out = ev_peak_near(pso, EV_N, latP + 9600, f0 * f);
        rp.cents = ev_cents(rp.f0out, f0 * f);
        rp.rms   = ev_rms(pso, latP + 9600, EV_N);
        rp.click = ev_click(pso, latP + 9600, EV_N);

        rows[nRows++] = rv;
        rows[nRows++] = rp;
        ev_print_row(&rv, "Vocoder");
        ev_print_row(&rp, "PSOLA");

        report("P1", fabs(rp.cents) <= EV_TOL_CENTS,
               "PSOLA-Tonhoehe Sinus 220 Hz: Fehler <= 5 Cent");
        report("P3", rp.click < EV_CLICK_MAX && rp.finite,
               "PSOLA Sinus: Klick < 0.5 und finit");
        report("P4", memcmp(pso, pso2, (size_t)EV_N * sizeof(float)) == 0,
               "PSOLA Determinismus: zwei Laeufe byte-gleich");
        report("P5", latV == pl_latency_samples(EV_VOC_FFT),
               "Vocoder-Latenz == pl_latency_samples(1024)");
    }

    /* ---- 2. Vokal 130 Hz, +7 Halbtoene (Formant-/Latenz-Szene) ---- */
    {
        const double f0 = 130.0;
        const double f  = pow(2.0, 7.0 / 12.0);
        int latV, latP;
        double cDry, cV, cP;
        EvRow rv, rp;

        memset(&rv, 0, sizeof(rv)); memset(&rp, 0, sizeof(rp));
        ev_fill_vowel(in, EV_N, f0, 700.0, 1200.0, 0.5);
        ev_build_periods(in, EV_N, periods, nPeriods);

        latV = ev_run_vocoder(in, EV_N, (float)f, voc);
        latP = ev_run_psola(in, EV_N, periods, (float)f, pso);

        cDry = ev_centroid(in, 9600, EV_N);
        cV   = ev_centroid(voc, latV + 9600, EV_N);
        cP   = ev_centroid(pso, latP + 9600, EV_N);

        rv.name = "Vokal+7"; rv.f0 = f0; rv.factor = f;
        rv.latSamples = latV; rv.finite = ev_all_finite(voc, EV_N);
        rv.f0out = ev_peak_near(voc, EV_N, latV + 9600, f0 * f);
        rv.cents = ev_cents(rv.f0out, f0 * f);
        rv.rms   = ev_rms(voc, latV + 9600, EV_N);
        rv.click = ev_click(voc, latV + 9600, EV_N);
        rv.centroidRatio = (cDry > 1e-9) ? cV / cDry : 0.0;

        rp.name = "Vokal+7"; rp.f0 = f0; rp.factor = f;
        rp.latSamples = latP; rp.finite = ev_all_finite(pso, EV_N);
        rp.f0out = ev_peak_near(pso, EV_N, latP + 9600, f0 * f);
        rp.cents = ev_cents(rp.f0out, f0 * f);
        rp.rms   = ev_rms(pso, latP + 9600, EV_N);
        rp.click = ev_click(pso, latP + 9600, EV_N);
        rp.centroidRatio = (cDry > 1e-9) ? cP / cDry : 0.0;

        rows[nRows++] = rv;
        rows[nRows++] = rp;
        ev_print_row(&rv, "Vocoder");
        ev_print_row(&rp, "PSOLA");

        report("P2", 1000.0 * (double)rp.latSamples / (double)EV_SR
                       <= EV_TOL_LAT_MS,
               "PSOLA-Latenz bei C3 (130 Hz) <= 20 ms");
        report("P3b", rp.finite && rv.finite,
               "Vokal-Szene: beide Ausgaenge finit");
    }

    /* ---- 3. Sprache (voiced + Zischlaute) ---- */
    {
        const double f = pow(2.0, 3.0 / 12.0);
        int latV, latP;
        EvRow rv, rp;

        memset(&rv, 0, sizeof(rv)); memset(&rp, 0, sizeof(rp));
        ev_fill_speech(in, EV_N);
        ev_build_periods(in, EV_N, periods, nPeriods);

        latV = ev_run_vocoder(in, EV_N, (float)f, voc);
        latP = ev_run_psola(in, EV_N, periods, (float)f, pso);

        rv.name = "Sprache"; rv.f0 = 130.0; rv.factor = f;
        rv.latSamples = latV; rv.finite = ev_all_finite(voc, EV_N);
        rv.f0out = ev_peak_near(voc, EV_N, latV + 9600, 130.0 * f);
        rv.cents = ev_cents(rv.f0out, 130.0 * f);
        rv.rms   = ev_rms(voc, latV + 9600, EV_N);
        rv.click = ev_click(voc, latV + 9600, EV_N);

        rp.name = "Sprache"; rp.f0 = 130.0; rp.factor = f;
        rp.latSamples = latP; rp.finite = ev_all_finite(pso, EV_N);
        rp.f0out = ev_peak_near(pso, EV_N, latP + 9600, 130.0 * f);
        rp.cents = ev_cents(rp.f0out, 130.0 * f);
        rp.rms   = ev_rms(pso, latP + 9600, EV_N);
        rp.click = ev_click(pso, latP + 9600, EV_N);

        rows[nRows++] = rv;
        rows[nRows++] = rp;
        ev_print_row(&rv, "Vocoder");
        ev_print_row(&rp, "PSOLA");

        report("P3c", rp.finite,
               "Sprache: PSOLA-Ausgang finit (Klick nur berichtet)");
    }

    /* ---- 4. Dreiklang (dokumentierte Grenze) ---- */
    {
        const double f = pow(2.0, 3.0 / 12.0);
        int latV, latP;
        EvRow rv, rp;

        memset(&rv, 0, sizeof(rv)); memset(&rp, 0, sizeof(rp));
        ev_fill_chord(in, EV_N);
        ev_build_periods(in, EV_N, periods, nPeriods);

        latV = ev_run_vocoder(in, EV_N, (float)f, voc);
        latP = ev_run_psola(in, EV_N, periods, (float)f, pso);

        rv.name = "Dreiklang"; rv.f0 = 0.0; rv.factor = f;
        rv.latSamples = latV; rv.finite = ev_all_finite(voc, EV_N);
        rv.cents = 0.0;
        rv.rms   = ev_rms(voc, latV + 9600, EV_N);
        rv.click = ev_click(voc, latV + 9600, EV_N);

        rp.name = "Dreiklang"; rp.f0 = 0.0; rp.factor = f;
        rp.latSamples = latP; rp.finite = ev_all_finite(pso, EV_N);
        rp.cents = 0.0;
        rp.rms   = ev_rms(pso, latP + 9600, EV_N);
        rp.click = ev_click(pso, latP + 9600, EV_N);

        rows[nRows++] = rv;
        rows[nRows++] = rp;
        ev_print_row(&rv, "Vocoder");
        ev_print_row(&rp, "PSOLA");

        report("P3d", rp.finite,
               "Dreiklang: PSOLA finit (Periodenschaetzung mehrdeutig - "
               "erwartete Grenze)");
    }

    /* ---- Rechenlast (Orientierung) ---- */
    printf("\n  Rechenlast (Wanduhr, 2-s-Szene, nur Orientierung):\n");
    for (i = 0; i < nRows; ++i) {
        const char* motor = (i % 2 == 0) ? "Vocoder" : "PSOLA";
        if (rows[i].secPerAudio > 0.0)
            printf("    %-9s %-8s %7.2f x Echtzeit\n",
                   rows[i].name, motor, 2.0 / rows[i].secPerAudio);
    }

    printf("\n  Hinweis: Der PSOLA-Prototyp ist die Resampling-Variante\n"
           "  (Koerner auf die Zielperiode skaliert). Formanten wandern\n"
           "  daher mit dem Faktor mit; der Formant-Erhalt braucht WP-60.\n"
           "  Die Periodenmarken kommen aus dem vorhandenen YIN-Detektor.\n");

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: Bewertung abgeschlossen, harte "
                           "Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);

    free(in);
    free(voc);
    free(pso);
    free(pso2);
    free(periods);
    return (g_fail == 0) ? 0 : 1;
}
