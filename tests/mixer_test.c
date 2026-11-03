/*
 * PitchLab - Mixer-/Routing-Tests (X1..X6)
 *
 * Headless, ohne JUCE/SAF. Prueft die Mixer-Ebene (pl_poly_engine) ueber der
 * unveraenderten Pitch-Engine:
 *
 *   X1 Dry-only        dryWet=0 -> Ausgang = Eingang, exakt um die gemeldete
 *                      Latenz (3200) verzoegert (Kreuzkorrelation + Pegel)
 *   X2 Kein Loop       10 s Konstantton, dryWet=0 -> keine eingefrorenen
 *                      Bloecke, keine kurze Periode
 *   X3 Dry/Wet 50/50   keine kammartige Ausloeschung, Pegel plausibel, kein Clipping
 *   X4 Carrier-Level   carrierLevel=-60 dB senkt nur den Carrier (>=55 dB),
 *                      Harmonien unveraendert
 *   X5 Spread mono     Mono-Eingang: spread=0 -> beide Ausgaenge bit-identisch;
 *                      spread>0 -> beide Ausgaenge mit Signal, Kanaele verschieden
 *   X6 Spread/Stimme   pro-Stimme-Panning nachweisbar (Pan-Gain je Stimme)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_fft.h"
#include "pl_poly_engine.h"

#define SR       ( 48000 )
#define LAT      4224            /* tatsaechliche/gemeldete Default-Latenz (FRAME+FFT) */

static int g_fail = 0;
static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/*                        Signal + Rendering                          */
/* ------------------------------------------------------------------ */

static float gen220(long t)
{
    return 0.5f * (float)sin(2.0 * SAF_PId * 220.0 * (double)t / (double)SR);
}

/* Nicht-periodisches Mehrton-Signal -> eindeutiger Kreuzkorrelations-Peak. */
static float genmulti(long t)
{
    double x = 0.30 * sin(2.0 * SAF_PId * 220.0 * (double)t / (double)SR)
             + 0.20 * sin(2.0 * SAF_PId * 317.0 * (double)t / (double)SR)
             + 0.15 * sin(2.0 * SAF_PId * 487.0 * (double)t / (double)SR);
    return (float)x;
}

static void render_mono(PL_PolyEngine* e, const float* in, long n, float* out)
{
    long t = 0;
    float inb[PL_POLY_FRAME_SIZE];
    float outb[PL_POLY_FRAME_SIZE];
    float* pin[1];
    float* pout[1];
    pin[0] = inb;
    pout[0] = outb;

    while (t < n) {
        int nb = (int)((n - t < PL_POLY_FRAME_SIZE) ? (n - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = in[t + i];
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
        t += nb;
    }
}

/* Mono-Quelle (nur in[0]) -> Stereo-Ausgang (in[1] == NULL = Mono-Upmix). */
static void render_mono_to_stereo(PL_PolyEngine* e, const float* in, long n,
                                  float* outL, float* outR)
{
    long t = 0;
    float inb[PL_POLY_FRAME_SIZE];
    float oL[PL_POLY_FRAME_SIZE];
    float oR[PL_POLY_FRAME_SIZE];
    float* pin[2];
    float* pout[2];

    while (t < n) {
        int nb = (int)((n - t < PL_POLY_FRAME_SIZE) ? (n - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = in[t + i];
        pin[0] = inb;
        pin[1] = NULL;
        pout[0] = oL;
        pout[1] = oR;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 2, nb);
        for (i = 0; i < nb; i++) {
            outL[t + i] = oL[i];
            outR[t + i] = oR[i];
        }
        t += nb;
    }
}

/* ------------------------------------------------------------------ */
/*                         Spektral-Analyse                           */
/* ------------------------------------------------------------------ */

typedef struct {
    void*          hFFT;
    float_complex* td;
    float_complex* fd;
    float*         mag;
    int            n;
} Analyser;

static void an_init(Analyser* a, int n)
{
    a->n = n;
    a->hFFT = NULL;
    pl_fft_create(&a->hFFT, n);
    a->td  = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->fd  = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->mag = (float*)calloc((size_t)(n / 2 + 1), sizeof(float));
}

static void an_free(Analyser* a)
{
    pl_fft_destroy(&a->hFFT);
    free(a->td);
    free(a->fd);
    free(a->mag);
}

static void an_run(Analyser* a, const float* x)
{
    int n = a->n, i, k;
    for (i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2.0 * SAF_PId * (double)i / (double)(n - 1));
        a->td[i] = cmplxf((float)((double)x[i] * w), 0.0f);
    }
    pl_fft_forward(a->hFFT, a->td, a->fd);
    for (k = 0; k <= n / 2; k++) {
        float re = crealf(a->fd[k]);
        float im = cimagf(a->fd[k]);
        a->mag[k] = sqrtf(re * re + im * im);
    }
}

/* Maximale Magnitude im Umfeld +/-2 Bins um f (robust gegen Leckage). */
static double an_mag_near(const Analyser* a, double f)
{
    int kc = (int)(f * (double)a->n / (double)SR + 0.5);
    int k, k0 = kc - 2, k1 = kc + 2;
    double m = 0.0;

    if (k0 < 1) k0 = 1;
    if (k1 > a->n / 2 - 1) k1 = a->n / 2 - 1;
    for (k = k0; k <= k1; k++)
        if (a->mag[k] > m)
            m = a->mag[k];
    return m;
}

/* ------------------------------------------------------------------ */
/*                              Helfer                                */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* make_engine(int nch, int maxVoices, int mix)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_prepare(e, (double)SR, nch, PL_POLY_FRAME_SIZE);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_mix_mode(e, mix);
    pl_poly_engine_set_reference(e, PL_POLY_REF_RELATIVE_INPUT);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    return e;
}

static double rms_of(const float* x, long a, long b)
{
    double s = 0.0;
    long i;
    for (i = a; i < b; i++)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

/* Kreuzkorrelations-Lag im Bereich [lo,hi] (Maximum von |sum out*in_shift|). */
static int best_lag(const float* in, const float* out, long n, int lo, int hi)
{
    int lag, bestLag = lo;
    double best = -1.0;
    for (lag = lo; lag <= hi; lag++) {
        double sum = 0.0;
        long i;
        for (i = lag + 2000; i < n - 2000; i++)
            sum += (double)out[i] * (double)in[i - lag];
        if (fabs(sum) > best) {
            best = fabs(sum);
            bestLag = lag;
        }
    }
    return bestLag;
}

/* ------------------------------------------------------------------ */
/* X1 Dry-only                                                        */
/* ------------------------------------------------------------------ */
static void test_x1(void)
{
    const long N = 2L * SR;
    float* in     = (float*)calloc((size_t)N, sizeof(float));
    float* outDry = (float*)calloc((size_t)N, sizeof(float));
    float* outWet = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 1, PL_MIX_SUM_1_OVER_N);
    long i;
    int lagDry, lagWet, reported;
    double ri, ro, db;
    char d[256];

    for (i = 0; i < N; i++)
        in[i] = genmulti(i);

    /* Dry-only (dryWet = 0): Ausgang == Eingang, verzoegert um die Latenz. */
    pl_poly_engine_set_dry_wet(e, 0.0f);
    render_mono(e, in, N, outDry);
    lagDry = best_lag(in, outDry, N, 3800, 4700);

    /* Wet-only (dryWet = 1) auf frischer Engine: Gruppenlaufzeit des Wet-Pfads. */
    pl_poly_engine_reset(e);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    render_mono(e, in, N, outWet);
    lagWet = best_lag(in, outWet, N, 3800, 4700);

    ri = rms_of(in, lagDry + 20000, N - 20000);
    ro = rms_of(outDry, lagDry + 20000, N);
    db = 20.0 * log10((ro + 1e-12) / (ri + 1e-12));
    reported = pl_poly_engine_get_latency(e);

    /* Dry muss exakt die tatsaechliche Wet-Laufzeit treffen, damit Dry/Wet
       phasenrichtig stehen. Nach dem Latenz-Audit ist die gemeldete Latenz
       gleich der tatsaechlichen Gruppenlaufzeit (FRAME+FFT = 4224). */
    snprintf(d, sizeof(d),
             "lagDry=%d lagWet=%d Pegeldiff=%.3f dB (gemeldet=%d)",
             lagDry, lagWet, db, reported);
    check(lagDry == lagWet && fabs(db) <= 0.1, "X1 Dry-only", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(outDry);
    free(outWet);
}

/* ------------------------------------------------------------------ */
/* X2 Kein Loop                                                       */
/* ------------------------------------------------------------------ */
static void test_x2(void)
{
    const long N = 10L * SR;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 1, PL_MIX_SUM_1_OVER_N);
    long i, start = 4L * LAT, maxRun = 0, run = 1;
    double rms, worstShort = 0.0;
    int lag, okPeriod = 1;
    char d[256];

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_dry_wet(e, 0.0f);
    render_mono(e, in, N, out);

    /* Eingefrorene Bloecke: max. Laenge gleicher Folge-Samples. */
    for (i = start + 1; i < N; i++) {
        if (out[i] == out[i - 1]) {
            run++;
            if (run > maxRun) maxRun = run;
        } else {
            run = 1;
        }
    }

    /* Keine Periode < 50 Samples (exakte Wiederholung). */
    for (lag = 1; lag < 50; lag++) {
        long eq = 0, cnt = 0;
        double frac;
        for (i = start + lag; i < N; i++) {
            cnt++;
            if (out[i] == out[i - lag]) eq++;
        }
        frac = (double)eq / (double)cnt;
        if (frac > worstShort) worstShort = frac;
        if (frac > 0.5) okPeriod = 0;
    }

    rms = rms_of(out, start, N);
    snprintf(d, sizeof(d),
             "maxRun=%ld (<50), worstLag<50=%.4f, RMS=%.1f dBFS",
             maxRun, worstShort, 20.0 * log10(rms + 1e-12));
    check(maxRun < 50 && okPeriod && 20.0 * log10(rms + 1e-12) > -60.0,
          "X2 Kein Loop", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* X3 Dry/Wet 50/50                                                   */
/* ------------------------------------------------------------------ */
static void test_x3(void)
{
    const long N = (long)(1.5 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 1, PL_MIX_SUM_1_OVER_N);
    long i, start = LAT + 8000;
    double ri, ro, db, pk = 0.0;
    char d[256];

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_dry_wet(e, 0.5f);
    render_mono(e, in, N, out);

    ri = rms_of(in, start, N);
    ro = rms_of(out, start, N);
    db = 20.0 * log10((ro + 1e-12) / (ri + 1e-12));
    for (i = start; i < N; i++) {
        double a = fabs((double)out[i]);
        if (a > pk) pk = a;
    }

    snprintf(d, sizeof(d), "Pegeldiff=%.3f dB (Soll +/-1), Peak=%.4f",
             db, pk);
    check(fabs(db) <= 1.0 && pk < 0.9662, "X3 Dry/Wet 50/50", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* X4 Carrier-Level                                                   */
/* ------------------------------------------------------------------ */
static void test_x4(void)
{
    const long N = (long)(1.2 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* outA = (float*)calloc((size_t)N, sizeof(float));
    float* outB = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eA = make_engine(1, 2, PL_MIX_SUM_1_OVER_N);
    PL_PolyEngine* eB = make_engine(1, 2, PL_MIX_SUM_1_OVER_N);
    Analyser aA, aB;
    double cA, cB, hA, hB, drop, hchg;
    long i;
    char d[256];

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    /* Carrier (220 Hz) + Harmonie Note 69 -> 440 Hz (RELATIVE_INPUT). */
    pl_poly_engine_note_on(eA, 69, 100);
    pl_poly_engine_note_on(eB, 69, 100);
    pl_poly_engine_set_carrier_level_db(eA, 0.0f);
    pl_poly_engine_set_carrier_level_db(eB, -60.0f);

    render_mono(eA, in, N, outA);
    render_mono(eB, in, N, outB);

    an_init(&aA, 32768);
    an_init(&aB, 32768);
    an_run(&aA, outA + (N - 32768));
    an_run(&aB, outB + (N - 32768));

    cA = an_mag_near(&aA, 220.0);
    cB = an_mag_near(&aB, 220.0);
    hA = an_mag_near(&aA, 440.0);
    hB = an_mag_near(&aB, 440.0);

    drop = 20.0 * log10((cA + 1e-12) / (cB + 1e-12));
    hchg = 20.0 * log10((hB + 1e-12) / (hA + 1e-12));

    snprintf(d, sizeof(d),
             "Carrier-Drop=%.1f dB (>=55), Harmonie-Aenderung=%+.2f dB (<=0.5)",
             drop, hchg);
    check(drop >= 55.0 && fabs(hchg) <= 0.5, "X4 Carrier-Level", d);

    an_free(&aA);
    an_free(&aB);
    pl_poly_engine_destroy(&eA);
    pl_poly_engine_destroy(&eB);
    free(in);
    free(outA);
    free(outB);
}

/* ------------------------------------------------------------------ */
/* X5 Spread bei Mono-Input                                           */
/* ------------------------------------------------------------------ */
static double corr_lr(const float* a, const float* b, long s, long n)
{
    double sab = 0.0, saa = 0.0, sbb = 0.0;
    long i;
    for (i = s; i < n; i++) {
        sab += (double)a[i] * (double)b[i];
        saa += (double)a[i] * (double)a[i];
        sbb += (double)b[i] * (double)b[i];
    }
    return sab / (sqrt(saa * sbb) + 1e-30);
}

static void test_x5(void)
{
    const long N = (long)(1.0 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L = (float*)calloc((size_t)N, sizeof(float));
    float* R = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 4, PL_MIX_SUM_1_OVER_N);
    long i, start = LAT + 8000;
    char d[256];

    for (i = 0; i < N; i++)
        in[i] = gen220(i);
    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 69, 100);

    /* spread = 0 -> beide Ausgaenge bit-identisch. */
    pl_poly_engine_set_spread(e, 0.0f);
    render_mono_to_stereo(e, in, N, L, R);
    {
        int ident = (memcmp(L, R, (size_t)N * sizeof(float)) == 0);
        double rl = rms_of(L, start, N);
        snprintf(d, sizeof(d), "%s, RMS=%.1f dBFS",
                 ident ? "bit-identisch" : "ABWEICHUNG",
                 20.0 * log10(rl + 1e-12));
        check(ident, "X5 Spread=0 mono->stereo identisch", d);
    }

    /* spread = 50 % und 100 % -> beide Ausgaenge Signal, Kanaele verschieden. */
    {
        float sp[2] = { 0.5f, 1.0f };
        int k, allok = 1;
        char det[256];
        det[0] = '\0';
        for (k = 0; k < 2; k++) {
            double rl, rr, c;
            char part[96];
            pl_poly_engine_reset(e);
            pl_poly_engine_note_on(e, 57, 100);
            pl_poly_engine_note_on(e, 64, 100);
            pl_poly_engine_note_on(e, 69, 100);
            pl_poly_engine_set_spread(e, sp[k]);
            render_mono_to_stereo(e, in, N, L, R);
            rl = rms_of(L, start, N);
            rr = rms_of(R, start, N);
            c  = corr_lr(L, R, start, N);
            snprintf(part, sizeof(part), "[%.0f%%: L=%.1f R=%.1f dB corr=%.3f] ",
                     sp[k] * 100.0, 20.0 * log10(rl + 1e-12),
                     20.0 * log10(rr + 1e-12), c);
            strncat(det, part, sizeof(det) - strlen(det) - 1);
            if (!(20.0 * log10(rl + 1e-12) > -60.0
                  && 20.0 * log10(rr + 1e-12) > -60.0 && c < 0.99))
                allok = 0;
        }
        check(allok, "X5 Spread>0 beide Ausgaenge", det);
    }

    pl_poly_engine_destroy(&e);
    free(in);
    free(L);
    free(R);
}

/* ------------------------------------------------------------------ */
/* X6 Spread pro Stimme                                               */
/* ------------------------------------------------------------------ */
static void test_x6(void)
{
    PL_PolyEngine* e = make_engine(2, 4, PL_MIX_SUM_1_OVER_N);
    float p1l, p1r, p2l, p2r, p3l, p3r, pcl, pcr;
    double r1, r2, r3;
    char d[256];

    pl_poly_engine_set_spread(e, 1.0f);

    p1l = pl_poly_engine_voice_pan(e, 1, 0);
    p1r = pl_poly_engine_voice_pan(e, 1, 1);
    p2l = pl_poly_engine_voice_pan(e, 2, 0);
    p2r = pl_poly_engine_voice_pan(e, 2, 1);
    p3l = pl_poly_engine_voice_pan(e, 3, 0);
    p3r = pl_poly_engine_voice_pan(e, 3, 1);
    pcl = pl_poly_engine_voice_pan(e, 0, 0);
    pcr = pl_poly_engine_voice_pan(e, 0, 1);

    r1 = (p1r > 1e-6) ? p1l / p1r : 1e9;
    r2 = (p2r > 1e-6) ? p2l / p2r : 1e9;
    r3 = (p3r > 1e-6) ? p3l / p3r : 1e9;

    snprintf(d, sizeof(d),
             "L/R-Verhaeltnis v1=%.2f v2=%.2f v3=%.2f, Carrier=%.2f/%.2f",
             r1, r2, r3, pcl, pcr);

    /* Stimme 1 links, Stimme 3 rechts, Stimme 2 mittig; Carrier mittig. */
    check(p1l > p1r && p3l < p3r && fabs(p2l - p2r) < 0.02
          && fabs(pcl - 0.70710678f) < 0.01 && fabs(pcr - 0.70710678f) < 0.01
          && fabs(r1 - r2) > 0.5 && fabs(r2 - r3) > 0.5,
          "X6 Spread pro Stimme", d);

    /* Zusaetzlich: Report-Latenz bleibt 3200 (Regressionsgate). */
    {
        int lat = pl_poly_engine_get_latency(e);
        char dd[64];
        snprintf(dd, sizeof(dd), "reported=%d", lat);
        check(lat == LAT, "X6 Latenz-Report", dd);
    }

    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab Mixer-Tests (X1-X6), SR=%d\n", SR);
    test_x1();
    test_x2();
    test_x3();
    test_x4();
    test_x5();
    test_x6();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
