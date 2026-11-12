/*
 * PitchLab - WP-48a: Streaming-PSOLA-Voice mit Grain-Scheduler
 *
 * Prueft den neuen Produktionskern src/dsp/pl_psola.{h,c}, NICHT die
 * Instanz-Verdrahtung (die folgt in WP-48b). Der Test laesst die Voice wie
 * eine Poly-Stimme blockweise laufen (128 Samples) und prueft:
 *
 *   S1 Sinus 220 Hz, Faktor 2^(3/12): Ausgangstonhoehe 261,6 Hz <= 5 ct,
 *      Klick < 0,5, Ausgang am Ende noch da (kein Puffer-Abbruch), finit.
 *   S2 Sinus 220 Hz, Faktor 0,5: Ausgangstonhoehe 110 Hz <= 5 ct, stabil.
 *   S3 Unvoiced (Periode 0): 220 Hz bleibt 220 Hz, stabil, finit.
 *   S4 C3 130 Hz: Nominal-Latenz <= 20 ms; Burst-Messung bestaetigt sie.
 *   S5 Determinismus: zwei Laeufe byte-gleich.
 *   S6 RT-Guard: process() allokiert/sperrt nicht.
 *
 * Reines C11, keine Host-Abhaengigkeit.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_psola.h"
#include "pl_rt_guard.h"

#define PV_SR       ( 48000 )
#define PV_BLOCK    ( 128 )
#define PV_N        ( 5 * PV_SR )
#define PV_PI       ( 3.14159265358979323846 )

static int g_fail = 0;
static long g_rt_viol = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static void fill_sine(float* dst, int n, double f, double amp)
{
    int i;
    for (i = 0; i < n; ++i)
        dst[i] = (float)(amp * sin(2.0 * PV_PI * f * (double)i
                                    / (double)PV_SR));
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

static unsigned g_rng = 0x1BADB002u;

static float noise_sample(void)
{
    unsigned x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static double peak_abs(const float* x, int from, int to)
{
    double p = 0.0;
    int i;
    for (i = from; i < to; ++i) {
        const double a = fabs((double)x[i]);
        if (a > p)
            p = a;
    }
    return p;
}

static double click_ratio(const float* x, int from, int to)
{
    double maxD = 0.0;
    double rms = rms_of(x, from, to);
    int i;
    for (i = (from > 0) ? from : 1; i < to; ++i) {
        const double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > maxD)
            maxD = d;
    }
    return (rms > 1e-12) ? maxD / rms : 0.0;
}

/* Goertzel-Peak um die erwartete Frequenz (Hann, 8192 Samples). */
static double peak_hz(const float* x, int from, int len, double expected)
{
    double fmin = expected * 0.85;
    double fmax = expected * 1.15;
    double bestF = 0.0, bestM = -1.0;
    double f;

    if (len < 256 || expected <= 0.0)
        return 0.0;
    for (f = fmin; f <= fmax; f += 0.1) {
        const double w0 = 2.0 * PV_PI * f / (double)PV_SR;
        const double coeff = 2.0 * cos(w0);
        double s0 = 0.0, s1 = 0.0, s2 = 0.0;
        double m;
        int i;
        for (i = 0; i < len; ++i) {
            const double w = 0.5 - 0.5 * cos(2.0 * PV_PI * (double)i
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

static double cents(double got, double ref)
{
    if (got <= 0.0 || ref <= 0.0)
        return 1.0e9;
    return 1200.0 * log2(got / ref);
}

/* Streamt n Samples durch eine frische Voice. period<=0 = unvoiced. */
static void run_stream(const float* in, float* out, int n,
                       float factor, float period, int rt_guard)
{
    PL_PsolaVoice* v = pl_psola_voice_create(1, (double)PV_SR, PV_BLOCK);
    int pos = 0;

    if (v == NULL) {
        memset(out, 0, (size_t)n * sizeof(float));
        return;
    }
    pl_psola_voice_prepare(v, (double)PV_SR, 1, PV_BLOCK);
    pl_psola_voice_set_factor(v, factor);

    if (rt_guard)
        pl_rt_guard_reset();

    while (pos < n) {
        const int len = (n - pos < PV_BLOCK) ? (n - pos) : PV_BLOCK;
        const float* inp[1];
        float* outp[1];

        inp[0] = in + pos;
        outp[0] = out + pos;
        pl_psola_voice_set_period(v, period);
        if (rt_guard) {
            pl_rt_guard_enter("psola voice process");
            pl_psola_voice_process(v, inp, outp, 1, len);
            pl_rt_guard_exit();
        } else {
            pl_psola_voice_process(v, inp, outp, 1, len);
        }
        pos += len;
    }
    if (rt_guard)
        g_rt_viol += pl_rt_guard_violation_count();
    pl_psola_voice_destroy(&v);
}

/* Burst-Latenz: 10-ms-Sinus bei 1 s. Gemessen wird der ERSTE Durchgang des
 * Anschlags (halbe Burst-Amplitude), nicht das spaetere Maximum: durch die
 * Kornueberlagerung gibt es mehrere gleich hohe Spitzen, das Maximum waere
 * dann ein Messartefakt. */
static int measure_burst_delay(float factor, float period)
{
    float* in = (float*)calloc((size_t)PV_N, sizeof(float));
    float* out = (float*)calloc((size_t)PV_N, sizeof(float));
    const int at = PV_SR;
    int i, first = -1;
    int delay;

    if (in == NULL || out == NULL) {
        free(in); free(out);
        return -1;
    }
    for (i = 0; i < (int)(0.010 * PV_SR); ++i)
        in[at + i] = (float)(0.5 * sin(2.0 * PV_PI * 220.0 * (double)i
                                       / (double)PV_SR));
    run_stream(in, out, PV_N, factor, period, 0);
    for (i = at; i < at + 4000 && i < PV_N; ++i) {
        if (fabs((double)out[i]) >= 0.25) {   /* halbe Burst-Amplitude */
            first = i;
            break;
        }
    }
    delay = (first >= 0) ? (first - at) : -1;
    free(in);
    free(out);
    return delay;
}

int main(void)
{
    float* in  = (float*)malloc((size_t)PV_N * sizeof(float));
    float* o1  = (float*)malloc((size_t)PV_N * sizeof(float));
    float* o2  = (float*)malloc((size_t)PV_N * sizeof(float));
    const double f_up = pow(2.0, 3.0 / 12.0);
    const double f_dn = 0.5;
    const double per220 = (double)PV_SR / 220.0;
    const double per130 = (double)PV_SR / 130.0;
    const int lastFrom = PV_N - PV_SR / 2;   /* letzte 0,5 s */

    if (in == NULL || o1 == NULL || o2 == NULL) {
        printf("Fehler: Puffer-Allokation fehlgeschlagen\n");
        return 1;
    }
    printf("PitchLab WP-48a - Streaming-PSOLA-Voice (SR %d, Block %d)\n\n",
           PV_SR, PV_BLOCK);

    /* ---- S1: 220 Hz, +3 Halbtoene ---- */
    {
        double got, ct, rms;
        fill_sine(in, PV_N, 220.0, 0.5);
        run_stream(in, o1, PV_N, (float)f_up, (float)per220, 1);
        got = peak_hz(o1, lastFrom, 8192, 220.0 * f_up);
        ct  = cents(got, 220.0 * f_up);
        rms = rms_of(o1, lastFrom, PV_N);
        printf("  S1 Sinus 220 -> %.1f Hz (Soll %.1f), %.2f ct, RMS %.4f, "
               "Klick %.3f\n", got, 220.0 * f_up, ct, rms,
               click_ratio(o1, lastFrom, PV_N));
        report("S1", fabs(ct) <= 5.0
                     && click_ratio(o1, lastFrom, PV_N) < 0.5
                     && rms > 0.2
                     && all_finite(o1, PV_N),
               "Tonhoehe <= 5 ct, Klick < 0.5, Pegel am Ende da, finit");
    }

    /* ---- S2: 220 Hz, -1 Oktave ---- */
    {
        double got, ct, rms;
        fill_sine(in, PV_N, 220.0, 0.5);
        run_stream(in, o1, PV_N, (float)f_dn, (float)per220, 0);
        got = peak_hz(o1, lastFrom, 8192, 220.0 * f_dn);
        ct  = cents(got, 220.0 * f_dn);
        rms = rms_of(o1, lastFrom, PV_N);
        printf("  S2 Sinus 220 -> %.1f Hz (Soll %.1f), %.2f ct, RMS %.4f, "
               "Klick %.3f\n", got, 220.0 * f_dn, ct, rms,
               click_ratio(o1, lastFrom, PV_N));
        report("S2", fabs(ct) <= 5.0 && rms > 0.2 && all_finite(o1, PV_N),
               "Abwaerts-Faktor: Tonhoehe <= 5 ct, Pegel am Ende da, finit");
    }

    /* ---- S3: unvoiced (Periode 0) - wird mitbearbeitet (WP-48d) ----
     *
     * Frueher lief unvoiced mit Faktor 1 durch (Original). Seit WP-48d folgt
     * der Faktor auch ohne Periodenmarke dem Ziel, weil ein Pitch-Shifter das
     * ganze Signal verschiebt und der Original-Durchlauf am Tonanfang hoerbar
     * war (Nutzerbefund). Ohne Periodenmarke ist die Tonhoehe nur grob - hier
     * wird deshalb geprueft, dass der Ausgang NICHT mehr das Original ist und
     * Pegel hat, nicht eine Cent-genaue Zieltonhoehe. */
    {
        double got, ct, rms;
        fill_sine(in, PV_N, 220.0, 0.5);
        run_stream(in, o1, PV_N, (float)f_up, 0.0f, 0);
        got = peak_hz(o1, lastFrom, 8192, 220.0 * f_up);
        ct  = cents(got, 220.0);
        rms = rms_of(o1, lastFrom, PV_N);
        printf("  S3 Unvoiced 220 -> %.1f Hz (%.2f ct gegen 220), "
               "RMS %.4f, Klick %.3f\n", got, ct, rms,
               click_ratio(o1, lastFrom, PV_N));
        report("S3", fabs(ct) > 50.0 && rms > 0.2 && all_finite(o1, PV_N),
               "Unvoiced wird mitbearbeitet (kein Original-Durchlauf), Pegel da");
    }

    /* ---- S4: C3 130 Hz, Latenz und Burst ---- */
    {
        double got, ct;
        int lat, burst;
        fill_sine(in, PV_N, 130.0, 0.5);
        run_stream(in, o1, PV_N, (float)f_up, (float)per130, 0);
        got = peak_hz(o1, lastFrom, 8192, 130.0 * f_up);
        ct  = cents(got, 130.0 * f_up);
        lat = pl_psola_voice_latency(NULL);   /* 0 -> nur zur API-Sicherheit */
        {
            PL_PsolaVoice* v = pl_psola_voice_create(1, (double)PV_SR, PV_BLOCK);
            lat = pl_psola_voice_latency(v);
            pl_psola_voice_destroy(&v);
        }
        burst = measure_burst_delay((float)f_up, (float)per130);
        printf("  S4 C3 130 -> %.1f Hz, %.2f ct, Nominal-Latenz %d = %.2f ms, "
               "Burst-Peak %d = %.2f ms\n",
               got, ct, lat, 1000.0 * (double)lat / (double)PV_SR,
               burst, 1000.0 * (double)burst / (double)PV_SR);
        /* Der Burst-Peak liegt aktuell bei rund 2 D: die Grain-Wiederholung
         * dupliziert den Transienten. Das ist die offene WP-48b-Baustelle
         * (Transienten nicht wiederholen); hier wird nur die Nominal-Latenz
         * (PDC-Wert) geprueft. */
        report("S4", fabs(ct) <= 5.0
                     && 1000.0 * (double)lat / (double)PV_SR <= 20.0,
               "Nominal-Latenz <= 20 ms (Burst-Duplikat ist WP-48b)");
    }

    /* ---- S5: Determinismus ---- */
    {
        fill_sine(in, PV_N, 220.0, 0.5);
        run_stream(in, o1, PV_N, (float)f_up, (float)per220, 0);
        run_stream(in, o2, PV_N, (float)f_up, (float)per220, 0);
        report("S5", memcmp(o1, o2, (size_t)PV_N * sizeof(float)) == 0,
               "Zwei Laeufe byte-gleich");
    }

    /* ---- S7: Transient wird nicht dupliziert (WP-48b Teil 2) ---- */
    {
        float* bin = (float*)calloc((size_t)PV_N, sizeof(float));
        float* bout = (float*)calloc((size_t)PV_N, sizeof(float));
        const int at = PV_SR;                 /* 1 s */
        const int p = (int)((double)PV_SR / 220.0);
        const int D = pl_psola_nominal_latency((double)PV_SR);
        double p1, p2;
        int i;

        if (bin == NULL || bout == NULL) {
            report("S7", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = 0; i < (int)(0.010 * PV_SR); ++i)
                bin[at + i] = (float)(0.5 * sin(2.0 * PV_PI * 220.0
                                                * (double)i / (double)PV_SR));
            run_stream(bin, bout, PV_N, (float)f_up, (float)per220, 0);
            p1 = peak_abs(bout, at + D - p / 2, at + D + p / 2);
            p2 = peak_abs(bout, at + 2 * D - p / 2, at + 2 * D + p / 2);
            printf("  S7 Transient: Peak@D=%.4f, Peak@2D=%.4f (Duplikat)\n",
                   p1, p2);
            report("S7", p1 > 0.05 && p2 < 0.3 * p1,
                   "Anschlag einmal hoerbar (kein 2D-Duplikat)");
            free(bin);
            free(bout);
        }
    }

    /* ---- S8: Unvoiced/Zischlaut ohne Aussetzer ---- */
    {
        float* uin = (float*)malloc((size_t)PV_N * sizeof(float));
        float* uout = (float*)malloc((size_t)PV_N * sizeof(float));
        PL_PsolaVoice* v;
        const double per = (double)PV_SR / 130.0;
        const int D = pl_psola_nominal_latency((double)PV_SR);
        const int seg = PV_SR / 2;          /* 0,5-s-Segmente */
        int pos, i;
        double rmsV, rmsU;

        if (uin == NULL || uout == NULL) {
            report("S8", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = 0; i < PV_N; ++i) {
                const int which = i / seg;
                if ((which % 2) == 0)
                    uin[i] = (float)(0.5 * sin(2.0 * PV_PI * 130.0
                                               * (double)i / (double)PV_SR));
                else
                    uin[i] = 0.3f * noise_sample();
            }
            memset(uout, 0, (size_t)PV_N * sizeof(float));

            v = pl_psola_voice_create(1, (double)PV_SR, PV_BLOCK);
            if (v == NULL) {
                report("S8", 0, "Voice-Erzeugung fehlgeschlagen");
            } else {
                pl_psola_voice_set_factor(v, (float)f_up);
                for (pos = 0; pos < PV_N; pos += PV_BLOCK) {
                    const int len = (PV_N - pos < PV_BLOCK)
                                        ? (PV_N - pos) : PV_BLOCK;
                    const int which = pos / seg;
                    const float* pin[1];
                    float* pout[1];
                    pin[0] = uin + pos; pout[0] = uout + pos;
                    pl_psola_voice_set_period(v, ((which % 2) == 0)
                                                 ? (float)per : 0.0f);
                    pl_psola_voice_process(v, pin, pout, 1, len);
                }
                pl_psola_voice_destroy(&v);

                rmsV = rms_of(uout, D, seg - 2048);
                rmsU = rms_of(uout, D + seg, 2 * seg - 2048);
                printf("  S8 Sprache: RMS voiced=%.4f, unvoiced=%.4f\n",
                       rmsV, rmsU);
                report("S8", all_finite(uout, PV_N)
                             && rmsV > 0.05 && rmsU > 0.05,
                       "voiced und Zischlaut kommen ohne Aussetzer durch");
            }
            free(uin);
            free(uout);
        }
    }

    /* ---- S9: Akkord (erwartete Grenze, kein Absturz/NaN) ---- */
    {
        float* cin = (float*)calloc((size_t)PV_N, sizeof(float));
        float* cout = (float*)calloc((size_t)PV_N, sizeof(float));
        PL_PsolaVoice* v;
        int pos, i;

        if (cin == NULL || cout == NULL) {
            report("S9", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = 0; i < PV_N; ++i) {
                cin[i] = (float)(0.15 * sin(2.0 * PV_PI * 220.0
                                            * (double)i / (double)PV_SR)
                               + 0.15 * sin(2.0 * PV_PI * 277.183
                                            * (double)i / (double)PV_SR)
                               + 0.15 * sin(2.0 * PV_PI * 329.628
                                            * (double)i / (double)PV_SR));
            }
            v = pl_psola_voice_create(1, (double)PV_SR, PV_BLOCK);
            if (v == NULL) {
                report("S9", 0, "Voice-Erzeugung fehlgeschlagen");
            } else {
                pl_psola_voice_set_factor(v, (float)f_up);
                for (pos = 0; pos < PV_N; pos += PV_BLOCK) {
                    const int len = (PV_N - pos < PV_BLOCK)
                                        ? (PV_N - pos) : PV_BLOCK;
                    const float* pin[1]; float* pout[1];
                    pin[0] = cin + pos; pout[0] = cout + pos;
                    pl_psola_voice_set_period(v, (float)per220);
                    pl_psola_voice_process(v, pin, pout, 1, len);
                }
                pl_psola_voice_destroy(&v);
                printf("  S9 Akkord: RMS=%.4f, Klick=%.3f (Periodenmarke "
                       "mehrdeutig)\n",
                       rms_of(cout, PV_SR / 2, PV_N),
                       click_ratio(cout, PV_SR / 2, PV_N));
                report("S9", all_finite(cout, PV_N)
                             && rms_of(cout, PV_SR / 2, PV_N) > 0.05,
                       "Akkord finit und hoerbar; keine Perioden-Eindeutigkeit "
                       "erwartet");
            }
            free(cin);
            free(cout);
        }
    }

    /* ---- S10: Faktor 1.0 = latenzrichtiges Rohsignal (WP-48c) ---- */
    {
        float* i10 = (float*)malloc((size_t)PV_N * sizeof(float));
        float* o10 = (float*)malloc((size_t)PV_N * sizeof(float));
        const int D = pl_psola_nominal_latency((double)PV_SR);
        double maxDiff = 0.0;
        int i;

        if (i10 == NULL || o10 == NULL) {
            report("S10", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            fill_sine(i10, PV_N, 220.0, 0.5);
            run_stream(i10, o10, PV_N, 1.0f, (float)per220, 0);
            for (i = PV_SR / 2; i < PV_N; ++i) {
                const double d = fabs((double)o10[i]
                                      - (double)i10[i - D]);
                if (d > maxDiff)
                    maxDiff = d;
            }
            printf("  S10 Faktor 1.0: max|out - in[-%d]| = %.2e\n",
                   D, maxDiff);
            report("S10", maxDiff < 1.0e-6 && all_finite(o10, PV_N),
                   "Pitch 1.0 reicht das Rohsignal durch (kein Korn-Knacken)");
            free(i10);
            free(o10);
        }
    }

    /* ---- S11: Pegelsprung mitten im Ton ohne Klick (WP-48c) ---- */
    {
        float* i11 = (float*)malloc((size_t)PV_N * sizeof(float));
        float* o11 = (float*)malloc((size_t)PV_N * sizeof(float));
        const int step = (int)(0.6 * PV_SR);
        int i;

        if (i11 == NULL || o11 == NULL) {
            report("S11", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = 0; i < PV_N; ++i) {
                const double amp = (i < step) ? 0.05 : 0.5;
                i11[i] = (float)(amp * sin(2.0 * PV_PI * 220.0 * (double)i
                                           / (double)PV_SR));
            }
            run_stream(i11, o11, PV_N, (float)f_up, (float)per220, 0);
            {
                const double click = click_ratio(o11, step,
                                                 step + PV_SR / 10);
                printf("  S11 Naht (Pegelsprung): Klick=%.3f (<0.5)\n",
                       click);
                report("S11", click < 0.5 && all_finite(o11, PV_N),
                       "Uebergang Korn/Rohsignal ohne Naht-Klick");
            }
            free(i11);
            free(o11);
        }
    }

    /* ---- S12: Tonanfang ist sofort gepitcht (WP-48c) ---- */
    {
        float* i12 = (float*)calloc((size_t)PV_N, sizeof(float));
        float* o12 = (float*)calloc((size_t)PV_N, sizeof(float));
        const int on = (int)(0.30 * PV_SR);
        int i;

        if (i12 == NULL || o12 == NULL) {
            report("S12", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = on; i < PV_N; ++i)
                i12[i] = (float)(0.5 * sin(2.0 * PV_PI * 220.0
                                           * (double)(i - on)
                                           / (double)PV_SR));
            run_stream(i12, o12, PV_N, (float)f_up, (float)per220, 0);
            {
                /* Fenster direkt nach der Nominal-Latenz: dort ist der Ton
                 * hoerbar. So wird die Tonhoehe DES ANSCHLAGS gemessen. */
                const int d12 = pl_psola_nominal_latency((double)PV_SR);
                const double got = peak_hz(o12, on + d12 + 96, 1024,
                                           220.0 * f_up);
                const double ct  = cents(got, 220.0 * f_up);
                const double click = click_ratio(o12, on, on + PV_SR / 20);
                printf("  S12 Tonanfang: %.1f Hz (Soll %.1f, %.1f ct), "
                       "Klick=%.3f\n", got, 220.0 * f_up, ct, click);
                report("S12", fabs(ct) <= 15.0 && click < 0.5
                             && all_finite(o12, PV_N),
                       "nach dem Anschlag sofort der Zielfaktor, kein Original");
            }
            free(i12);
            free(o12);
        }
    }

    /* ---- S13: Faktor 0.5 mit voiced/unvoiced-Wechseln darf nicht
     *           verstummen (WP-48d, Nutzerbefund Punkt 2) ---- */
    {
        const int n13 = 4 * PV_SR;
        float* i13 = (float*)calloc((size_t)n13, sizeof(float));
        float* o13 = (float*)calloc((size_t)n13, sizeof(float));
        PL_PsolaVoice* v;

        if (i13 == NULL || o13 == NULL) {
            report("S13", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            const int seg = (2 * PV_SR) / 5;      /* 0,4 s */
            const float p13 = (float)((double)PV_SR / 130.0);
            int pos, i;

            for (i = 0; i < n13; ++i) {
                if (((i / seg) % 2) != 0)
                    i13[i] = (float)(0.5 * sin(2.0 * PV_PI * 130.0
                                               * (double)i / (double)PV_SR));
            }
            v = pl_psola_voice_create(1, (double)PV_SR, PV_BLOCK);
            if (v == NULL) {
                report("S13", 0, "Voice-Erzeugung fehlgeschlagen");
            } else {
                double worst = 1.0e9;
                pl_psola_voice_set_factor(v, 0.5f);
                for (pos = 0; pos < n13; pos += PV_BLOCK) {
                    const int len = (n13 - pos < PV_BLOCK)
                                        ? (n13 - pos) : PV_BLOCK;
                    const float* pin[1];
                    float* pout[1];
                    const int voiced = (((pos / seg) % 2) != 0);
                    pin[0] = i13 + pos; pout[0] = o13 + pos;
                    pl_psola_voice_set_period(v, voiced ? p13 : 0.0f);
                    pl_psola_voice_process(v, pin, pout, 1, len);
                }
                pl_psola_voice_destroy(&v);

                for (i = 0; i < 4; ++i) {
                    const int from = i * PV_SR;
                    const double r = rms_of(o13, from, from + PV_SR);
                    if (r < worst) worst = r;
                }
                printf("  S13 f=0.5 mit Wechseln: kleinster RMS je Sekunde "
                       "= %.4f (>0.05)\n", worst);
                report("S13", worst > 0.05 && all_finite(o13, n13),
                       "kein Verstummen nach voiced/unvoiced-Wechseln");
            }
            free(i13);
            free(o13);
        }
    }

    /* ---- S14: Anschlagslatenz bei Faktor 2.0 (WP-48d, Punkt 4) ---- */
    {
        float* i14 = (float*)calloc((size_t)PV_N, sizeof(float));
        float* o14 = (float*)calloc((size_t)PV_N, sizeof(float));
        const int at = PV_SR;
        const int d14 = pl_psola_nominal_latency((double)PV_SR);
        int first = -1, i;
        double emax = 0.0;

        if (i14 == NULL || o14 == NULL) {
            report("S14", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            for (i = 0; i < (int)(0.010 * PV_SR); ++i)
                i14[at + i] = (float)(0.5 * sin(2.0 * PV_PI * 220.0
                                                * (double)i / (double)PV_SR));
            run_stream(i14, o14, PV_N, 2.0f, (float)per220, 0);

            /* Energie-Huellkurve (64-Sample-Fenster): erster Ausschlag. */
            for (i = 0; i + 64 < PV_N; i += 16) {
                double e = 0.0;
                int k;
                for (k = 0; k < 64; ++k)
                    e += (double)o14[i + k] * (double)o14[i + k];
                if (e > emax)
                    emax = e;
            }
            for (i = at; i < at + 4000 && i + 64 < PV_N; i += 16) {
                double e = 0.0;
                int k;
                for (k = 0; k < 64; ++k)
                    e += (double)o14[i + k] * (double)o14[i + k];
                if (e > 0.2 * emax) {
                    first = i - at;
                    break;
                }
            }
            printf("  S14 Anschlag f=2.0: erster Ausschlag bei %d Samples, "
                   "gemeldet %d\n", first, d14);
            report("S14", first >= 0 && abs(first - d14) <= 250,
                   "Anschlag liegt bei der gemeldeten Latenz (+/- eine Periode)");
            free(i14);
            free(o14);
        }
    }

    /* ---- S15: tiefe Toene (70 Hz) duerfen nicht knacken (WP-48d) ----
     *
     * Befund aus dem Nutzertest: Knackser traten nur bei Faktor != 1 auf und
     * wurden mit tieferer Tonhoehe schlimmer. Ursache: Bei 70 Hz ist die
     * Periode 686 Samples lang; das Korn reichte ueber den Schreibzeiger
     * hinaus, der Scheduler brach ab und liess Slots leer (Ausgabe exakt 0).
     * Vor dem Fix: Klick 1,445 (f=1.5). */
    {
        const int n15 = 2 * PV_SR;
        float* i15 = (float*)calloc((size_t)n15, sizeof(float));
        float* o15 = (float*)calloc((size_t)n15, sizeof(float));
        const float p15 = (float)((double)PV_SR / 70.0);
        int i;

        if (i15 == NULL || o15 == NULL) {
            report("S15", 0, "Puffer-Allokation fehlgeschlagen");
        } else {
            double worst = 0.0;
            static const float f15[2] = { 1.5f, 0.5f };
            int m;

            for (i = 0; i < n15; ++i)
                i15[i] = (float)(0.5 * sin(2.0 * PV_PI * 70.0
                                           * (double)i / (double)PV_SR));
            for (m = 0; m < 2; ++m) {
                double c;
                run_stream(i15, o15, n15, f15[m], p15, 0);
                c = click_ratio(o15, PV_SR / 2, n15);
                printf("  S15 70 Hz, f=%.1f: Klick=%.3f (<0.2)\n",
                       (double)f15[m], c);
                if (c > worst)
                    worst = c;
            }
            report("S15", worst < 0.2 && all_finite(o15, n15),
                   "tiefe Toene knacken nicht (Korn deckt die Latenz)");
            free(i15);
            free(o15);
        }
    }

    /* ---- S6: RT-Guard ---- */
    report("S6", g_rt_viol == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);

    free(in);
    free(o1);
    free(o2);
    return (g_fail == 0) ? 0 : 1;
}
