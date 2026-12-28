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
 *   X5 Spread mono     Mono-Eingang: spread=0 -> beide Ausgaenge bit-identisch;
 *                      spread>0 -> beide Ausgaenge mit Signal, Kanaele verschieden
 *   X6 Spread/Stimme   pro-Stimme-Panning nachweisbar (Pan-Gain je Stimme)
 *   X7 In-Place-Stereo-Dry  in[0] == out[0], in[1] == NULL: BEIDE Ausgaenge
 *                      tragen das Dry-Signal exakt um die gemeldete Latenz
 *                      verzoegert (nicht 2x), Kanaele bit-identisch
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_fft.h"
#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"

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

/* Stereo-Zuspielung mit GETRENNTEN Eingaengen (input_1 / input_2) zum
 * Nachweis, dass input_2 nie im Ausgang erscheint. */
static void render_stereo_dual(PL_PolyEngine* e,
                               const float* in1, const float* in2, long n,
                               float* outL, float* outR)
{
    long t = 0;
    float b1[PL_POLY_FRAME_SIZE];
    float b2[PL_POLY_FRAME_SIZE];
    float oL[PL_POLY_FRAME_SIZE];
    float oR[PL_POLY_FRAME_SIZE];
    float* pin[2];
    float* pout[2];

    while (t < n) {
        int nb = (int)((n - t < PL_POLY_FRAME_SIZE) ? (n - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++) {
            b1[i] = in1 ? in1[t + i] : 0.0f;
            b2[i] = in2 ? in2[t + i] : 0.0f;
        }
        pin[0] = b1; pin[1] = b2;
        pout[0] = oL; pout[1] = oR;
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
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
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

/* Normalisierte Kreuzkorrelation (robust gegen unterschiedlich viele
 * Summanden je Lag). Peak liegt eindeutig auf der echten Verzoegerung. */
static int best_lag_norm(const float* in, const float* out, long n, int lo, int hi)
{
    int lag, bestLag = lo;
    double best = -1.0;
    for (lag = lo; lag <= hi; lag++) {
        double sab = 0.0, saa = 0.0, sbb = 0.0, c;
        long i;
        for (i = lag + 2000; i < n - 2000; i++) {
            double a = (double)out[i], b = (double)in[i - lag];
            sab += a * b;
            saa += a * a;
            sbb += b * b;
        }
        c = sab / (sqrt(saa * sbb) + 1e-30);
        if (fabs(c) > best) {
            best = fabs(c);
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

    /* Wet-only (dryWet = 1) auf frischer Engine: Gruppenlaufzeit des Wet-Pfads.
       Ohne Carrier-Stimme muss eine Note klingen (Faktor 1.0 -> Eingang). */
    pl_poly_engine_reset(e);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_note_on(e, 57, 100);
    render_mono(e, in, N, outWet);
    lagWet = best_lag(in, outWet, N, 3800, 4700);

    ri = rms_of(in, lagDry + 20000, N - 20000);
    ro = rms_of(outDry, lagDry + 20000, N);
    db = 20.0 * log10((ro + 1e-12) / (ri + 1e-12));
    reported = pl_poly_engine_get_latency(e);

    /* Dry muss exakt die tatsaechliche Wet-Laufzeit treffen, damit Dry/Wet
       phasenrichtig stehen. Nach dem Latenz-Audit ist die gemeldete Latenz
       gleich der tatsaechlichen Gruppenlaufzeit (FRAME+FFT = 4224). */
    /* Der Wet-Pfad laeuft durch den Dekorrelations-Allpass der Stimme (a=0.22);
       dessen Gruppenlaufzeit verschiebt den Korrelations-Peak um ~1 Sample
       gegenueber dem Dry-Pfad (kein Carrier mehr ohne Allpass). */
    snprintf(d, sizeof(d),
             "lagDry=%d lagWet=%d Pegeldiff=%.3f dB (gemeldet=%d)",
             lagDry, lagWet, db, reported);
    check(abs(lagDry - lagWet) <= 1 && fabs(db) <= 0.1, "X1 Dry-only", d);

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
    pl_poly_engine_note_on(e, 57, 100);   /* klingende Note -> Wet-Pfad aktiv */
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
/* X6 Panning nach Tonhoehe (nicht nach Stimmen-ID)                   */
/* ------------------------------------------------------------------ */
static void test_x6(void)
{
    const long N = (long)(1.0 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L  = (float*)calloc((size_t)N, sizeof(float));
    float* R  = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
    int vLow, vMid, vHigh;
    float loL, loR, hiL, hiR, miL, miR;
    char d[256];
    long i;

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_spread(e, 1.0f);
    vLow  = pl_poly_engine_note_on(e, 57, 100);  /* tiefster */
    vMid  = pl_poly_engine_note_on(e, 64, 100);  /* mittig */
    vHigh = pl_poly_engine_note_on(e, 69, 100);  /* hoechster */

    render_mono_to_stereo(e, in, N, L, R);

    loL = pl_poly_engine_voice_pan(e, vLow, 0);
    loR = pl_poly_engine_voice_pan(e, vLow, 1);
    miL = pl_poly_engine_voice_pan(e, vMid, 0);
    miR = pl_poly_engine_voice_pan(e, vMid, 1);
    hiL = pl_poly_engine_voice_pan(e, vHigh, 0);
    hiR = pl_poly_engine_voice_pan(e, vHigh, 1);

    snprintf(d, sizeof(d),
             "tief L/R=%.2f/%.2f mitte %.2f/%.2f hoch %.2f/%.2f",
             loL, loR, miL, miR, hiL, hiR);
    /* Linear in Halbtoenen: der mittlere Ton (7 von 12 Halbtoenen ueber dem
       tiefsten) liegt leicht rechts der Mitte -> zwischen den Extremen. */
    check(loL > loR + 0.3f && hiR > hiL + 0.3f
          && miL > 0.05f && miR > 0.05f && miL < loL && miR < hiR,
          "X6 Panning nach Tonhoehe", d);

    {
        int lat = pl_poly_engine_get_latency(e);
        char dd[64];
        snprintf(dd, sizeof(dd), "reported=%d", lat);
        check(lat == LAT, "X6 Latenz-Report", dd);
    }

    pl_poly_engine_destroy(&e);
    free(in);
    free(L);
    free(R);
}

/* ------------------------------------------------------------------ */
/* X7 In-Place-Stereo-Dry                                             */
/* ------------------------------------------------------------------ */
/* Zweck: Der Host-Wrapper uebergibt im Poly-Zweig in-place
* (in[0] == out[0]) und in[1] == NULL. Die Engine muss den Roh-Eingang
* ALLER Kanaele VOR dem ersten Output-Write sichern. Sonst liest Kanal 1
* den bereits ueberschriebenen Ausgang von Kanal 0 und das rechte
* Dry-Signal ist um eine zweite Latenz (8448 statt 4224) versetzt.
* Erwartung: beide Kanaele exakt um die gemeldete Latenz, identisch. */
static void test_x7(void)
{
   const long N = 2L * SR;
   const int BLK = 512;                 /* Blockgroesse wie im Host */
   float* in  = (float*)calloc((size_t)N, sizeof(float));
   float* io0 = (float*)calloc((size_t)N, sizeof(float)); /* in[0] == out[0] */
   float* r   = (float*)calloc((size_t)N, sizeof(float)); /* out[1] separat */
   float* diff = (float*)calloc((size_t)N, sizeof(float));
   PL_PolyEngine* e = make_engine(2, 1, PL_MIX_SUM_1_OVER_N);
   long i, t;
   int lag0, lag1, reported, finite = 1;
   double drms;
   char d[256];

   for (i = 0; i < N; i++)
       in[i] = genmulti(i);
   memcpy(io0, in, (size_t)N * sizeof(float));

   pl_poly_engine_set_dry_wet(e, 0.0f);

   for (t = 0; t < N; t += BLK) {
       int nb = (int)((N - t < BLK) ? (N - t) : BLK);
       float* pin[2];
       float* pout[2];
       pin[0]  = io0 + t;               /* derselbe Puffer ... */
       pin[1]  = NULL;                  /* ... und Kanal 1 als Mono-Upmix */
       pout[0] = io0 + t;               /* in-place */
       pout[1] = r + t;                 /* separater rechter Puffer */
       pl_poly_engine_process(e, (const float* const*)pin, pout, 2, nb);
   }

   reported = pl_poly_engine_get_latency(e);
   lag0 = best_lag_norm(in, io0, N, reported - 500, reported + 500);
   /* Weiter Bereich, damit der alte Fehler (zweite Latenz = 8448) sichtbar
      wird statt in einen Nebenpeak am Rand zu fallen. */
   lag1 = best_lag_norm(in, r,   N, reported - 500, 2 * reported + 500);

   for (i = 0; i < N; i++) {
       diff[i] = io0[i] - r[i];
       if (!isfinite(io0[i]) || !isfinite(r[i]))
           finite = 0;
   }
   drms = rms_of(diff, reported + 8000, N);

   snprintf(d, sizeof(d),
            "lagL=%d lagR=%d (Soll %d) rmsDiff=%.3g finit=%d",
            lag0, lag1, reported, drms, finite);
   check(lag0 == reported && lag1 == reported && drms < 1e-6 && finite,
         "X7 In-Place-Stereo-Dry", d);

   pl_poly_engine_destroy(&e);
   free(in);
   free(io0);
   free(r);
   free(diff);
}

/* ------------------------------------------------------------------ */
/*          Hilfen fuer inkrementelles Rendern + Pan-Diagnose         */
/* ------------------------------------------------------------------ */

/* Verarbeitet len Samples ab in[start] inkrementell (128er-Bloecke) und
 * schreibt das Ergebnis nach out[start..]. Erlaubt Event-Einschuebe zwischen
 * den Aufrufen. */
static void run_mono_seg(PL_PolyEngine* e, const float* in, long start,
                         long len, float* out)
{
    long t = 0;
    float inb[PL_POLY_FRAME_SIZE];
    float outb[PL_POLY_FRAME_SIZE];
    float* pin[1];
    float* pout[1];
    pin[0] = inb;
    pout[0] = outb;
    while (t < len) {
        int nb = (int)((len - t < PL_POLY_FRAME_SIZE) ? (len - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = in[start + t + i];
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[start + t + i] = outb[i];
        t += nb;
    }
}

/* Pan-Position (-1..1) aus den Equal-Power-Gains zurueckrechnen. */
static float pan_pos_from_gains(float l, float r)
{
    float ang = atan2f(r, l);
    return ang / 0.78539816f - 1.0f;
}

/* Maximaler Sample-Sprung / RMS (Klick-Detektor, wie T4). */
static double click_ratio(const float* x, long a, long b)
{
    double rms = rms_of(x, a, b), maxd = 0.0;
    long i;
    for (i = a + 1; i < b; i++) {
        double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > maxd) maxd = d;
    }
    return (rms > 1e-9) ? maxd / rms : 0.0;
}

/* Ziel-Faktor einer Note im Test-Setup (Target Note + Pitch Snap 0 %,
 * f0 = 220 Hz = MIDI 57). */
static float expect_factor(int note)
{
    return (float)exp2(((double)note - 57.0) / 12.0);
}

/* ------------------------------------------------------------------ */
/* G1: Start sofort (glide = 0)                                       */
/* ------------------------------------------------------------------ */
static void test_g1(void)
{
    const long M = SR / 100; /* 10 ms */
    float* in  = (float*)calloc((size_t)M, sizeof(float));
    float* out = (float*)calloc((size_t)M, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 4, PL_MIX_SUM_1_OVER_N);
    int v;
    float f, target;
    double cents;
    char d[160];
    long i;

    for (i = 0; i < M; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_glide_ms(e, 0.0f);
    v = pl_poly_engine_note_on(e, 69, 100);
    run_mono_seg(e, in, 0, M, out); /* 10 ms nach Note-On */

    target = expect_factor(69);
    f = pl_poly_engine_voice_smoothed_factor(e, v);
    cents = (f > 0.0f && target > 0.0f) ? 1200.0 * log2((double)f / (double)target) : 9999.0;

    snprintf(d, sizeof(d), "v=%d f=%.5f target=%.5f cents=%.2f",
             v, f, target, cents);
    check(fabs(cents) <= 10.0, "G1 Start sofort (glide=0)", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* G2: Glide > 0 bei gehaltener Note (Offset-Wechsel)                 */
/* ------------------------------------------------------------------ */
static void test_g2(void)
{
    const long N = SR; /* 1 s */
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 4, PL_MIX_SUM_1_OVER_N);
    int v;
    long i;
    int seg, mono = 1;
    double t63 = -1.0, prev = -1.0;
    double f0, target, thr;
    char d[160];

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_glide_ms(e, 80.0f);
    v = pl_poly_engine_note_on(e, 69, 100);
    run_mono_seg(e, in, 0, (long)(0.2 * SR), out); /* einschwingen (Snap) */

    /* Gehaltene Note: Ziel-Faktor von 2.0 auf 4.0 (+12 Halbtoene) aendern. */
    f0 = (double)pl_poly_engine_voice_smoothed_factor(e, v);
    pl_poly_engine_set_pitch_offset_semitones(e, 12.0f);
    target = 2.0 * f0; /* log2: +1 Oktave */
    thr = exp2(log2(f0) + 0.63 * (log2(target) - log2(f0)));

    for (seg = 0; seg < 60; seg++) { /* 300 ms in 5-ms-Schritten */
        double f;
        run_mono_seg(e, in, (long)(0.2 * SR) + seg * (SR / 200), SR / 200,
                     out + 0);
        f = (double)pl_poly_engine_voice_smoothed_factor(e, v);
        if (prev >= 0.0 && f < prev - 1e-4)
            mono = 0;
        prev = f;
        if (t63 < 0.0 && f >= thr)
            t63 = (seg + 1) * 5.0;
    }

    snprintf(d, sizeof(d), "T63=%.1f ms (Soll 80 +/-30%%), monoton=%d",
             t63, mono);
    check(t63 >= 56.0 && t63 <= 104.0 && mono, "G2 Glide 80 ms", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* G3: Akkord-Staccato (8 Wechsel / 2 s, glide = 0)                   */
/* ------------------------------------------------------------------ */
static void test_g3(void)
{
    const long N = 2L * SR;
    float* in  = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(1, 8, PL_MIX_SUM_1_OVER_N);
    static const int chords[8][3] = {
        { 57, 64, 69 }, { 60, 67, 72 }, { 55, 62, 71 }, { 59, 66, 74 },
        { 57, 65, 72 }, { 62, 69, 77 }, { 55, 64, 70 }, { 60, 65, 71 }
    };
    long pos = 0;
    int c, k, okFactor = 1, okSnap = 1;
    double worstCents = 0.0, ratio;
    char d[200];

    for (int j = 0; j < N; j++)
        in[j] = gen220(j);

    pl_poly_engine_set_glide_ms(e, 0.0f);

    for (c = 0; c < 8; c++) {
        if (c > 0) { /* vorherigen Akkord loslassen, 30 ms Ausklingen */
            for (k = 0; k < 3; k++)
                pl_poly_engine_note_off(e, chords[c - 1][k]);
            run_mono_seg(e, in, pos, (long)(0.03 * SR), out);
            pos += (long)(0.03 * SR);
        }
        for (k = 0; k < 3; k++) {
            int v = pl_poly_engine_note_on(e, chords[c][k], 100);
            (void)v;
        }
        run_mono_seg(e, in, pos, (long)(0.01 * SR), out); /* 10 ms */
        pos += (long)(0.01 * SR);
        /* Jeder neue Ton muss binnen 10 ms auf Zielhoehe stehen. */
        for (k = 0; k < 3; k++) {
            int vv, found = -1;
            for (vv = 1; vv < 8; vv++) {
                if (pl_poly_engine_voice_note(e, vv) == chords[c][k]) {
                    found = vv;
                    break;
                }
            }
            if (found >= 0) {
                double fc = (double)pl_poly_engine_voice_smoothed_factor(e, found);
                double tc = (double)expect_factor(chords[c][k]);
                double cents = 1200.0 * log2(fc / tc);
                if (fabs(cents) > fabs(worstCents)) worstCents = cents;
                if (fabs(cents) > 10.0) okFactor = 0;
            }
            (void)okSnap;
        }
        { /* Rest der 250-ms-Periode auffuellen */
            long rest = (long)(0.21 * SR);
            run_mono_seg(e, in, pos, rest, out);
            pos += rest;
        }
    }

    ratio = click_ratio(out, LAT + 2000, pos);
    snprintf(d, sizeof(d), "maxCents=%.2f (<10), Klick-Ratio=%.4f (<0.5)",
             worstCents, ratio);
    check(okFactor && ratio < 0.5, "G3 Akkord-Staccato", d);

    pl_poly_engine_destroy(&e);
    free(in);
    free(out);
}

/* ------------------------------------------------------------------ */
/* G4: Glide bei Legato (gehaltene Note, Faktorwechsel der Engine)    */
/* ------------------------------------------------------------------ */
static void test_g4(void)
{
    void* hPS = NULL;
    const int BLK = PL_POLY_FRAME_SIZE;
    float inb[BLK], outb[BLK];
    long i, t, total = 0;
    int seg, mono = 1;
    double t63 = -1.0, prev = -1.0, thr;
    float f0;
    double ratio;
    char d[160];

    sparta_pitchShift_create(&hPS, 1, 4096, 4, (float)SR);
    sparta_pitchShift_setSmoothingTimeSec(hPS, 0.080);
    sparta_pitchShift_resetFactor(hPS, 2.0f);

    /* Einschwingen auf 2.0. */
    for (t = 0; t < (long)(0.2 * SR); t += BLK) {
        for (i = 0; i < BLK; i++) inb[i] = gen220(t + i);
        sparta_pitchShift_apply(hPS, 2.0f, BLK, inb, outb);
        total += BLK;
    }
    f0 = sparta_pitchShift_getSmoothedFactor(hPS);

    /* Legato-Wechsel: Ziel-Faktor auf 4.0 (gehaltene Note, andere Note). */
    thr = exp2(log2((double)f0) + 0.63 * (log2(4.0) - log2((double)f0)));

    for (seg = 0; seg < 60; seg++) {
        double f;
        for (t = 0; t < (long)(SR / 200); t += BLK) {
            for (i = 0; i < BLK; i++) inb[i] = gen220(total + i);
            sparta_pitchShift_apply(hPS, 4.0f, BLK, inb, outb);
            total += BLK;
        }
        f = (double)sparta_pitchShift_getSmoothedFactor(hPS);
        if (prev >= 0.0 && f < prev - 1e-4) mono = 0;
        prev = f;
        if (t63 < 0.0 && f >= thr) t63 = (seg + 1) * 5.0;
    }

    /* Klick-Detektor auf dem letzten Block. */
    ratio = click_ratio(outb, 1, BLK);

    snprintf(d, sizeof(d), "T63=%.1f ms (Soll 80 +/-30%%), monoton=%d, Klick=%.3f",
             t63, mono, ratio);
    check(t63 >= 56.0 && t63 <= 104.0 && mono && ratio < 0.5,
          "G4 Glide Legato", d);

    sparta_pitchShift_destroy(&hPS);
}

/* ------------------------------------------------------------------ */
/* S1: Ausgangssymmetrie (spread = 0, L == R bit-identisch)           */
/* ------------------------------------------------------------------ */
static void test_s1(void)
{
    const long N = (long)(1.0 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L  = (float*)calloc((size_t)N, sizeof(float));
    float* R  = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
    char d[128];
    long i;

    for (i = 0; i < N; i++)
        in[i] = gen220(i);
    pl_poly_engine_set_spread(e, 0.0f);
    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 69, 100);

    render_mono_to_stereo(e, in, N, L, R);

    snprintf(d, sizeof(d), "%s",
             memcmp(L, R, (size_t)N * sizeof(float)) == 0 ? "bit-identisch" : "ABWEICHUNG");
    check(memcmp(L, R, (size_t)N * sizeof(float)) == 0, "S1 Ausgangssymmetrie", d);

    pl_poly_engine_destroy(&e);
    free(in); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* S2: Referenzsignal (input_2) nie hoerbar                           */
/* ------------------------------------------------------------------ */
static void gen_tone(float* x, long n, double f, float amp)
{
    long i;
    for (i = 0; i < n; i++)
        x[i] = amp * (float)sin(2.0 * SAF_PId * f * (double)i / (double)SR);
}

static void test_s2(void)
{
    const long N = (long)(1.0 * SR);
    float* in1 = (float*)calloc((size_t)N, sizeof(float));
    float* in2 = (float*)calloc((size_t)N, sizeof(float));
    float* L   = (float*)calloc((size_t)N, sizeof(float));
    float* R   = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 4, PL_MIX_SUM_1_OVER_N);
    Analyser a;
    double m330, m220, db;
    char d[160];

    gen_tone(in1, N, 330.0, 0.5f);
    gen_tone(in2, N, 220.0, 0.5f);
    pl_poly_engine_note_on(e, 57, 100);   /* Note macht input_1 hoerbar (Faktor 1.0) */

    render_stereo_dual(e, in1, in2, N, L, R);

    an_init(&a, 32768);
    an_run(&a, L + (N - 32768));
    m330 = an_mag_near(&a, 330.0);
    m220 = an_mag_near(&a, 220.0);
    db = 20.0 * log10((m220 + 1e-12) / (m330 + 1e-12));

    snprintf(d, sizeof(d), "220 Hz um %.1f dB unterdrueckt (Soll <= -60), 330=%.4f",
             db, m330);
    check(db <= -60.0 && m330 > 1e-3, "S2 Referenz unhörbar", d);

    an_free(&a);
    pl_poly_engine_destroy(&e);
    free(in1); free(in2); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* S3: Nur input_2 belegt -> Ausgang still                            */
/* ------------------------------------------------------------------ */
static void test_s3(void)
{
    const long N = (long)(1.0 * SR);
    float* in2 = (float*)calloc((size_t)N, sizeof(float));
    float* L   = (float*)calloc((size_t)N, sizeof(float));
    float* R   = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 4, PL_MIX_SUM_1_OVER_N);
    double rl, rr, dbfs;
    char d[160];

    gen_tone(in2, N, 220.0, 0.5f);
    render_stereo_dual(e, NULL, in2, N, L, R); /* input_1 still, input_2 aktiv */

    rl = rms_of(L, (long)(0.5 * SR), N);
    rr = rms_of(R, (long)(0.5 * SR), N);
    dbfs = 20.0 * log10((rl > rr ? rl : rr) + 1e-12);

    snprintf(d, sizeof(d), "RMS=%.1f dBFS (Soll < -80)", dbfs);
    check(dbfs < -80.0, "S3 Nur Referenz -> still", d);

    pl_poly_engine_destroy(&e);
    free(in2); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* S4: Spread = 100 mit 3 Toenen (nach Tonhoehe)                      */
/* ------------------------------------------------------------------ */
static void test_s4(void)
{
    const long N = (long)(1.5 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L  = (float*)calloc((size_t)N, sizeof(float));
    float* R  = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
    int vLow, vMid, vHigh;
    double loL, loR, hiL, hiR, miL, miR;
    double lowSupp, highSupp;
    char d[220];
    long i;

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_spread(e, 1.0f);
    vLow  = pl_poly_engine_note_on(e, 57, 100);
    vMid  = pl_poly_engine_note_on(e, 64, 100);
    vHigh = pl_poly_engine_note_on(e, 69, 100);

    render_mono_to_stereo(e, in, N, L, R);

    loL = pl_poly_engine_voice_pan(e, vLow, 0);
    loR = pl_poly_engine_voice_pan(e, vLow, 1);
    hiL = pl_poly_engine_voice_pan(e, vHigh, 0);
    hiR = pl_poly_engine_voice_pan(e, vHigh, 1);
    miL = pl_poly_engine_voice_pan(e, vMid, 0);
    miR = pl_poly_engine_voice_pan(e, vMid, 1);

    lowSupp  = 20.0 * log10((loR + 1e-12) / (loL + 1e-12)); /* R unter L (links) */
    highSupp = 20.0 * log10((hiL + 1e-12) / (hiR + 1e-12)); /* L unter R (rechts) */

    snprintf(d, sizeof(d),
             "tief R/L=%.1f dB (<= -40), hoch L/R=%.1f dB (<= -40), mitte %.2f/%.2f",
             lowSupp, highSupp, miL, miR);
    check(lowSupp <= -40.0 && highSupp <= -40.0
          && miL > 0.05f && miR > 0.05f && fabs(miL - miR) < 0.25f,
          "S4 Spread 100 nach Tonhoehe", d);

    pl_poly_engine_destroy(&e);
    free(in); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* S5: Spread = 50 -> etwa halbe Auslenkung                           */
/* ------------------------------------------------------------------ */
static void test_s5(void)
{
    const long N = (long)(1.5 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L  = (float*)calloc((size_t)N, sizeof(float));
    float* R  = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
    int vHigh;
    float pos100, pos50;
    char d[160];
    long i;

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 64, 100);

    pl_poly_engine_set_spread(e, 1.0f);
    vHigh = pl_poly_engine_note_on(e, 69, 100);
    render_mono_to_stereo(e, in, N, L, R);
    pos100 = pan_pos_from_gains(pl_poly_engine_voice_pan(e, vHigh, 0),
                                pl_poly_engine_voice_pan(e, vHigh, 1));

    pl_poly_engine_reset(e);
    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_set_spread(e, 0.5f);
    vHigh = pl_poly_engine_note_on(e, 69, 100);
    render_mono_to_stereo(e, in, N, L, R);
    pos50 = pan_pos_from_gains(pl_poly_engine_voice_pan(e, vHigh, 0),
                               pl_poly_engine_voice_pan(e, vHigh, 1));

    snprintf(d, sizeof(d), "pos100=%.3f pos50=%.3f Verhaeltnis=%.3f",
             pos100, pos50, (pos100 > 1e-3) ? pos50 / pos100 : 0.0);
    check(pos100 > 0.8f && fabs(pos50 / pos100 - 0.5f) < 0.15f,
          "S5 Spread 50 ~ halbe Auslenkung", d);

    pl_poly_engine_destroy(&e);
    free(in); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* S6: Pan-Glaettung (kein Sprung beim Hinzufuegen eines tieferen Tons)*/
/* ------------------------------------------------------------------ */
static void test_s6(void)
{
    const long SETTLE = (long)(0.6 * SR);
    const long N = SETTLE + (long)(0.4 * SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L  = (float*)calloc((size_t)N, sizeof(float));
    float* R  = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
    int vMid, vNew;
    long pos;
    float prevPos, maxStep = 0.0f, startPos, endPos;
    double ratio;
    char d[220];
    long i;

    for (i = 0; i < N; i++)
        in[i] = gen220(i);

    pl_poly_engine_set_spread(e, 1.0f);
    vMid  = pl_poly_engine_note_on(e, 64, 100); /* zunaechst tiefster */
    (void)pl_poly_engine_note_on(e, 69, 100);

    /* Auf Pan-Ziel einschwingen. */
    {
        long p;
        for (p = 0; p < SETTLE; p += PL_POLY_FRAME_SIZE)
            run_mono_seg(e, in, p,
                         (SETTLE - p < PL_POLY_FRAME_SIZE) ? (SETTLE - p) : PL_POLY_FRAME_SIZE,
                         L);
    }
    startPos = pan_pos_from_gains(pl_poly_engine_voice_pan(e, vMid, 0),
                                  pl_poly_engine_voice_pan(e, vMid, 1));
    prevPos = startPos;

    /* Tieferen Ton hinzufuegen -> vMid rutscht von links nach mittig. */
    vNew = pl_poly_engine_note_on(e, 57, 100);
    (void)vNew;

    for (pos = SETTLE; pos < N; pos += PL_POLY_FRAME_SIZE) {
        int nb = (int)((N - pos < PL_POLY_FRAME_SIZE) ? (N - pos) : PL_POLY_FRAME_SIZE);
        float curPos;
        run_mono_seg(e, in, pos, nb, L);
        curPos = pan_pos_from_gains(pl_poly_engine_voice_pan(e, vMid, 0),
                                    pl_poly_engine_voice_pan(e, vMid, 1));
        if (fabsf(curPos - prevPos) > maxStep)
            maxStep = fabsf(curPos - prevPos);
        prevPos = curPos;
    }
    endPos = prevPos;

    ratio = click_ratio(L, LAT + 2000, N);

    snprintf(d, sizeof(d),
             "start=%.2f end=%.2f maxBlockStep=%.4f (<0.15) Klick=%.3f",
             startPos, endPos, maxStep, ratio);
    check(startPos < -0.5f && endPos > -0.35f && maxStep < 0.15f && ratio < 0.5,
          "S6 Pan-Glaettung", d);

    pl_poly_engine_destroy(&e);
    free(in); free(L); free(R);
}

/* ------------------------------------------------------------------ */
/* X8: Stereo Spread L+R Mono-Sum Compatibility                       */
/* ------------------------------------------------------------------ */
static void test_x8_mono_sum(void)
{
    static const float kMixes[2] = {0.5f, 1.0f};
    static const char* const kLabels[2] = {"X8 Mono-Sum (50% wet)", "X8 Mono-Sum (100% wet)"};
    const long N = 48000L;
    const long start = LAT + 4096L;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* L = (float*)calloc((size_t)N, sizeof(float));
    float* R = (float*)calloc((size_t)N, sizeof(float));
    float* M = (float*)calloc((size_t)N, sizeof(float));
    int k;
    long i;

    for (i = 0; i < N; i++)
        in[i] = genmulti(i);

    for (k = 0; k < 2; k++) {
        PL_PolyEngine* e = make_engine(2, 8, PL_MIX_SUM_1_OVER_N);
        double rmsL, rmsR, rmsMono, avgRms, peakMono = 0.0;
        int finite = 1;
        char d[220];

        pl_poly_engine_set_spread(e, 1.0f);
        pl_poly_engine_set_dry_wet(e, kMixes[k]);
        pl_poly_engine_note_on(e, 60, 100);
        pl_poly_engine_note_on(e, 64, 100);
        pl_poly_engine_note_on(e, 67, 100);

        render_mono_to_stereo(e, in, N, L, R);

        for (i = start; i < N; i++) {
            float m = 0.5f * (L[i] + R[i]);
            M[i] = m;
            if (!isfinite(L[i]) || !isfinite(R[i]) || !isfinite(m)) finite = 0;
            if (fabs((double)m) > peakMono) peakMono = fabs((double)m);
        }

        rmsL = rms_of(L, start, N);
        rmsR = rms_of(R, start, N);
        rmsMono = rms_of(M, start, N);
        avgRms = 0.5 * (rmsL + rmsR);

        snprintf(d, sizeof(d), "rmsL=%.4f rmsR=%.4f rmsMono=%.4f (min=%.4f) peakMono=%.4f finit=%d",
                 rmsL, rmsR, rmsMono, 0.5 * avgRms, peakMono, finite);
        check(finite && rmsL > 1e-3 && rmsR > 1e-3 && rmsMono >= 0.5 * avgRms && peakMono <= 1.05,
              kLabels[k], d);

        pl_poly_engine_destroy(&e);
    }

    free(in);
    free(L);
    free(R);
    free(M);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab Mixer-Tests (X1-X3, X5-X8, G1-G4, S1-S6), SR=%d\n", SR);
    test_x1();
    test_x2();
    test_x3();
    test_x5();
    test_x6();
    test_x7();
    test_x8_mono_sum();
    test_g1();
    test_g2();
    test_g3();
    test_g4();
    test_s1();
    test_s2();
    test_s3();
    test_s4();
    test_s5();
    test_s6();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
