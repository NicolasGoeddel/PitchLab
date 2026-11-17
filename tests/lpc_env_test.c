/*
 * PitchLab - WP-75: Huellen-Qualitaet der LPC-Analyse gegen Cepstrum
 *
 * Das Cepstrum ist die Referenz (Ground Truth) fuer die Spektralhuellkurve.
 * Der Test vergleicht die Huellenform zweier Verfahren auf demselben Frame:
 *
 *   - Cepstrum: Hann-Fenster, log|X|, IFFT, Lifter (128, Cosinus-Flanke),
 *     FFT -> glatte Huelle in dB.
 *   - LPC-64: Autokorrelation -> Levinson -> A(z) = 1 - sum a_j z^-j,
 *     Huelle = 1/|A|, mit De-Emphasis-Korrektur (die k stammen aus dem
 *     pre-emphasierten Signal).
 *
 * Aufbau (bewusst in dieser Reihenfolge, damit eine rote Zahl eine Ursache hat):
 *
 *   S1  Selbsttest der Cepstrum-Kette: ohne Lifter muss die Ruecktrans-
 *       formation exakt 20*log10|X| ergeben. Ist S1 rot, ist die Referenz
 *       defekt und alle anderen Zahlen sind wertlos.
 *   S2  Ground Truth: ein Signal mit BEKANNTER Huelle (deterministisches
 *       Rauschen durch zwei All-Pol-Resonatoren). Ordnung 64 ist dort weit
 *       ueberdimensioniert, LPC muss das Cepstrum treffen - einmal ohne,
 *       einmal mit Pre-Emphasis/De-Emphasis. Damit sind Kette und Korrektur
 *       belegt. Zusaetzlich als Diagnose: dieselbe Analyse MIT Lag-Window,
 *       wie sie der Kern rechnet.
 *   1   IST-Messung des echten Kerns (pl_lpc_shared_process -> k) gegen das
 *       Cepstrum auf einem vokalartigen Signal.
 *   2   Parameter-Suche mit einer Nachbildung derselben Analyse.
 *
 * Gemessen wird der mittlere Betragsunterschied in dB nach Abzug des
 * Mittelwerts im Band (nur Form, der Pegel ist willkuerlich). Zwei Baender:
 * 100..3000 Hz traegt die Formanten (das ist die Form, die hoerbar ist),
 * 100..8000 Hz zusaetzlich die spektrale Neigung. Ein Testsignal ohne
 * Strahlungs-Kompensation faellt mit ~6 dB/Oktave; ein Steigungsfehler von
 * 1 dB/Oktave sind ueber 6 Oktaven schon 6 dB RMS. Deshalb ist die Form
 * (100..3000 Hz) das Kriterium und das breite Band nur Bericht.
 *
 * Reines C11, keine Host-Abhaengigkeit.
 */

#include "pl_lpc.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define ENV_SR       ( 48000 )
#define ENV_N        ( 48000 )      /* 1 s Signal */
#define ENV_BLOCK    ( 64 )
#define ENV_FFT      ( 2048 )       /* == PL_LPC_WIN_SAMPLES des Kerns */
#define ENV_BINS     ( ENV_FFT / 2 )
#define ENV_ORDER    ( PL_LPC_ORDER )
#define ENV_LIFTER   ( 128 )
/* WP-75: alpha aus der Rate, wie im Kern (PL_LPC_PREEMPH_FC_HZ = 50 Hz). */
#define ENV_PRE     ( pl_lpc_preemphasis_alpha((double)ENV_SR) )
/* Anzahl der Zeitsaetze/Fenster, ueber die gemittelt wird. Der Kern schaetzt
 * fortlaufend neu; ein einzelnes Fenster haengt an der Fensterphase des
 * periodischen Testsignals. Acht Saetze mitteln das heraus, und Kern wie
 * Nachbildung werden gleich behandelt. */
#define ENV_SETS     ( 8 )

#define BAND_FORM_LO  ( 100.0 )
#define BAND_FORM_HI  ( 3000.0 )
#define BAND_FULL_LO  ( 100.0 )
#define BAND_FULL_HI  ( 8000.0 )
/* Band der Ground Truth. Unterhalb 200 Hz liegt das AR-Testsignal 20+ dB unter
 * seinem Gipfel; dort schaetzen LPC und Cepstrum nur noch den Rauschboden.
 * Ein Vergleich dort misst Numerik, nicht Huelle. */
#define BAND_AR_LO    ( 200.0 )
#define BAND_AR_HI    ( 5000.0 )

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_fail = 0;

/* ------------------------------------------------------------------ */
/* FFT (radix-2, komplex; inverse mit 1/N)                             */
/* ------------------------------------------------------------------ */
static void fft(float* re, float* im, int n, int inverse)
{
    int i, j, len;

    for (i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; (j & bit) != 0; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            float t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * M_PI / (double)len;
        const float wr = (float)cos(ang);
        const float wi = (float)sin(ang);
        for (i = 0; i < n; i += len) {
            float cr = 1.0f, ci = 0.0f;
            for (j = 0; j < len / 2; ++j) {
                const int a = i + j, b = a + len / 2;
                const float tr = re[b] * cr - im[b] * ci;
                const float ti = re[b] * ci + im[b] * cr;
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] += tr;
                im[a] += ti;
                {
                    const float ncr = cr * wr - ci * wi;
                    ci = cr * wi + ci * wr;
                    cr = ncr;
                }
            }
        }
    }
    if (inverse)
        for (i = 0; i < n; ++i) { re[i] /= (float)n; im[i] /= (float)n; }
}

/* Hann-Fenster, Signal in den Puffer, Rest 0. */
static void fill_hann(const float* x, int n, float* re, float* im)
{
    int i;
    for (i = 0; i < ENV_FFT; ++i) {
        const double w = 0.5 - 0.5 * cos(2.0 * M_PI * (double)i
                                         / (double)(ENV_FFT - 1));
        re[i] = (i < n) ? (float)((double)x[i] * w) : 0.0f;
        im[i] = 0.0f;
    }
}

/* ------------------------------------------------------------------ */
/* S1: rohes log-Spektrum (Referenz fuer die Cepstrum-Kette)           */
/* ------------------------------------------------------------------ */
static void log_spectrum_db(const float* x, int n, float* db)
{
    static float re[ENV_FFT], im[ENV_FFT];
    int i;

    fill_hann(x, n, re, im);
    fft(re, im, ENV_FFT, 0);
    for (i = 0; i < ENV_BINS; ++i) {
        const double m = hypot((double)re[i], (double)im[i]);
        db[i] = (float)(20.0 * log10(m + 1.0e-12));
    }
}

/* ------------------------------------------------------------------ */
/* Cepstrum-Huelle. lifter <= 0 => kein Lifter (Ruecktransformation    */
/* muss dann exakt log|X| ergeben).                                    */
/* ------------------------------------------------------------------ */
static void cepstrum_db(const float* x, int n, int lifter, float* db)
{
    static float re[ENV_FFT], im[ENV_FFT];
    int i;

    fill_hann(x, n, re, im);
    fft(re, im, ENV_FFT, 0);

    for (i = 0; i < ENV_FFT; ++i) {
        const double m = hypot((double)re[i], (double)im[i]);
        re[i] = (float)log10(m + 1.0e-12);
        im[i] = 0.0f;
    }
    /* reelles Cepstrum: gerade Symmetrie */
    for (i = 1; i < ENV_FFT / 2; ++i)
        re[ENV_FFT - i] = re[i];
    fft(re, im, ENV_FFT, 1);          /* Cepstrum */

    if (lifter > 0) {
        const int half = lifter / 2;
        for (i = 0; i < ENV_FFT; ++i) {
            const int q = (i <= ENV_FFT / 2) ? i : ENV_FFT - i;
            double w = 1.0;
            if (q >= lifter) w = 0.0;
            else if (q > half) w = 0.5 + 0.5 * cos(M_PI * (double)(q - half)
                                                   / (double)(lifter - half));
            re[i] *= (float)w;
        }
    }
    for (i = 0; i < ENV_FFT; ++i)
        im[i] = 0.0f;
    fft(re, im, ENV_FFT, 0);
    for (i = 0; i < ENV_BINS; ++i) {
        double v = 20.0 * (double)re[i];
        if (v < -160.0) v = -160.0;
        if (v > 160.0) v = 160.0;
        db[i] = (float)v;
    }
}

/* ------------------------------------------------------------------ */
/* Huellen aus Direktform a (Ordnung order) inkl. De-Emphasis          */
/* dB_Y = dB_X - 20log10|1 - pre*e^-jw|                                */
/* ------------------------------------------------------------------ */
static void hull_from_a(const double* a, int order, double pre, float* db)
{
    float re[ENV_FFT], im[ENV_FFT];
    int i, b;

    for (i = 0; i < ENV_FFT; ++i) { re[i] = 0.0f; im[i] = 0.0f; }
    re[0] = 1.0f;
    for (i = 1; i <= order; ++i)
        re[i] = (float)(-a[i]);
    fft(re, im, ENV_FFT, 0);

    for (b = 0; b < ENV_BINS; ++b) {
        const double w = 2.0 * M_PI * (double)b / (double)ENV_FFT;
        const double reD = 1.0 - pre * cos(w);
        const double imD = pre * sin(w);
        const double m = hypot((double)re[b], (double)im[b]);
        const double dm = hypot(reD, imD);
        double v = -20.0 * log10(m + 1e-12) - 20.0 * log10(dm + 1e-12);
        if (v < -160.0) v = -160.0;
        if (v > 160.0) v = 160.0;
        db[b] = (float)v;
    }
}

/* Step-up: Reflexions- -> Direktform (wie lpc_from_reflection im Kern). */
static void reflection_to_direct(const double* k, int order, double* a)
{
    double cur[ENV_ORDER + 1], nxt[ENV_ORDER + 1];
    int i, j;
    for (i = 0; i <= order; ++i) { cur[i] = 0.0; nxt[i] = 0.0; }
    cur[0] = 1.0;
    for (i = 1; i <= order; ++i) {
        for (j = 0; j <= order; ++j) nxt[j] = cur[j];
        nxt[i] = k[i];
        for (j = 1; j < i; ++j) nxt[j] = cur[j] - k[i] * cur[i - j];
        for (j = 0; j <= order; ++j) cur[j] = nxt[j];
    }
    for (i = 0; i <= order; ++i) a[i] = cur[i];
}

/* ------------------------------------------------------------------ */
/* LPC-Nachbildung mit waehlbaren Parametern                           */
/* ------------------------------------------------------------------ */
static int levinson(const double* r, int order, double* a, double* kOut)
{
    double tmp[ENV_ORDER + 1];
    double err = r[0];
    int i, j;

    for (i = 0; i <= order; ++i) a[i] = 0.0;
    for (i = 0; i <= order; ++i) kOut[i] = 0.0;
    if (!(err > 1e-12))
        return 0;
    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double k;
        for (j = 1; j < i; ++j)
            acc -= a[j] * r[i - j];
        k = acc / err;
        if (!isfinite(k)) return 0;
        if (k > 0.999) k = 0.999;
        if (k < -0.999) k = -0.999;
        kOut[i] = k;
        memcpy(tmp, a, sizeof(double) * (size_t)i);
        a[i] = k;
        for (j = 1; j < i; ++j)
            a[j] = tmp[j] - k * tmp[i - j];
        err *= (1.0 - k * k);
        if (!(err > 1e-12)) break;
    }
    return 1;
}

/* window: 0 = Rechteck, 1 = Hamming, 2 = Hann
 * lagMode: 0 = kein Lag-Window
 *          1 = voll wie der Kern (Faktor 1-k/(order+1))
 *          2 = halbe Staerke
 *          3 = nur obere Haelfte der Ordnungen gedaempft (erste
 *              order/2 Koeffizienten unberuehrt - dort sitzen die Formanten) */
static void lpc_hull_db(const float* frame, int n, double pre, int window,
                        int lagMode, double* aOut, double* kOut,
                        float* db)
{
    static double buf[ENV_FFT + 1];
    double r[ENV_ORDER + 1];
    double prev = 0.0;
    int i, lag;

    for (i = 0; i < n; ++i) {
        double v = (double)frame[i] - pre * prev;
        double w = 1.0;
        prev = (double)frame[i];
        if (window == 1) w = 0.54 - 0.46 * cos(2.0 * M_PI * (double)i / (double)(n - 1));
        else if (window == 2) w = 0.5 - 0.5 * cos(2.0 * M_PI * (double)i / (double)(n - 1));
        buf[i] = v * w;
    }
    for (lag = 0; lag <= ENV_ORDER; ++lag) {
        double s = 0.0;
        for (i = lag; i < n; ++i)
            s += buf[i] * buf[i - lag];
        if (lagMode == 1)
            s *= 1.0 - (double)lag / ((double)ENV_ORDER + 1.0);
        else if (lagMode == 2)
            s *= 1.0 - 0.5 * (double)lag / ((double)ENV_ORDER + 1.0);
        else if (lagMode == 3 && lag > ENV_ORDER / 2)
            s *= 1.0 - (double)(lag - ENV_ORDER / 2)
                       / ((double)(ENV_ORDER / 2) + 0.5);
        r[lag] = s;
    }
    r[0] *= (1.0 + 1.0e-4);
    r[0] += 1.0e-10;

    if (!levinson(r, ENV_ORDER, aOut, kOut))
        memset(aOut, 0, sizeof(double) * (ENV_ORDER + 1));
    hull_from_a(aOut, ENV_ORDER, pre, db);
}

/* ------------------------------------------------------------------ */
/* Signale + Metrik                                                    */
/* ------------------------------------------------------------------ */

/* Vokalartig: Harmonische von f0, Amplituden aus drei Glocken, 1/h-Neigung. */
static void make_vowel(float* dst, int n)
{
    static const double fc[3] = { 700.0, 1200.0, 2500.0 };
    static const double bw[3] = { 130.0, 180.0, 260.0 };
    const double f0 = 137.0;
    int i, h;

    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)ENV_SR;
        double v = 0.0;
        for (h = 1; h <= 40; ++h) {
            const double fh = f0 * (double)h;
            double amp = 0.0;
            int b;
            for (b = 0; b < 3; ++b)
                amp += 1.0 / (1.0 + pow((fh - fc[b]) / bw[b], 2.0));
            amp /= (double)h;
            v += amp * sin(2.0 * M_PI * fh * t);
        }
        dst[i] = (float)(0.15 * v);
    }
}

/* Ground Truth: deterministisches Rauschen durch zwei All-Pol-Resonatoren
 * (700 Hz und 1200 Hz). Die Huelle ist damit bekannt und in Ordnung 64
 * mehrfach ueberdimensioniert; LPC muss das Cepstrum treffen.
 * Bandbreiten r=0.90/0.88 entsprechen rund 490/600 Hz - realistisch fuer
 * Sprache und breit genug, dass die 2048-Punkt-Schaetzung sie sicher sieht. */
static void make_ar_signal(float* dst, int n)
{
    const double w1 = 2.0 * M_PI * 700.0 / (double)ENV_SR;
    const double w2 = 2.0 * M_PI * 1200.0 / (double)ENV_SR;
    const double r1 = 0.90, r2 = 0.88;
    const double a1 = -2.0 * r1 * cos(w1), b1 = r1 * r1;
    const double a2 = -2.0 * r2 * cos(w2), b2 = r2 * r2;
    uint32_t st = 1234567u;
    double y1 = 0.0, y2 = 0.0, z1 = 0.0, z2 = 0.0;
    int i;

    for (i = 0; i < n; ++i) {
        double x, v, w;
        st = st * 1664525u + 1013904223u;
        x = (double)(int32_t)st / 2147483648.0;
        v = x - a1 * y1 - b1 * y2;
        y2 = y1; y1 = v;
        w = v - a2 * z1 - b2 * z2;
        z2 = z1; z1 = w;
        dst[i] = (float)(0.05 * w);
    }
}

/* RMS-Abweichung der HuellenFORM im Band (Mittelwert vorher abgezogen). */
static double mse_shape(const float* a, const float* b, int bins,
                        double fLo, double fHi)
{
    double ma = 0.0, mb = 0.0, s = 0.0;
    int i, c = 0;

    for (i = 0; i < bins; ++i) {
        const double f = (double)i * (double)ENV_SR / (double)ENV_FFT;
        if (f < fLo || f > fHi) continue;
        ma += a[i]; mb += b[i]; ++c;
    }
    if (c == 0) return 0.0;
    ma /= c; mb /= c;
    c = 0;
    for (i = 0; i < bins; ++i) {
        const double f = (double)i * (double)ENV_SR / (double)ENV_FFT;
        if (f < fLo || f > fHi) continue;
        {
            const double d = (a[i] - ma) - (b[i] - mb);
            s += d * d;
            ++c;
        }
    }
    return sqrt(s / (double)c);
}

/* Mittelwert einer Huellenfolge ueber `frames` Fenster, das LETZTE endet am
 * Signalende - dort hat der Kern seine letzten k gebildet. */
static void mean_cep_hull(const float* sig, int frames, int stride,
                          int lifter, float* out)
{
    static float db[ENV_BINS];
    int f, i;

    for (i = 0; i < ENV_BINS; ++i) out[i] = 0.0f;
    for (f = 0; f < frames; ++f) {
        const int start = ENV_N - (frames - f) * stride;
        cepstrum_db(sig + start, ENV_FFT, lifter, db);
        for (i = 0; i < ENV_BINS; ++i) out[i] += db[i];
    }
    for (i = 0; i < ENV_BINS; ++i) out[i] /= (float)frames;
}

static void mean_lpc_hull_n(const float* sig, int n, int frames, int stride,
                            double pre, int window, int lag, float* out)
{
    static float db[ENV_BINS];
    double a[ENV_ORDER + 1], k[ENV_ORDER + 1];
    int f, i;

    for (i = 0; i < ENV_BINS; ++i) out[i] = 0.0f;
    for (f = 0; f < frames; ++f) {
        const int start = ENV_N - (frames - f) * stride;
        lpc_hull_db(sig + start, n, pre, window, lag, a, k, db);
        for (i = 0; i < ENV_BINS; ++i) out[i] += db[i];
    }
    for (i = 0; i < ENV_BINS; ++i) out[i] /= (float)frames;
}

/* ------------------------------------------------------------------ */
/* Kern-Huelle (pl_lpc_shared) fuer den Ist-Zustand                    */
/* ------------------------------------------------------------------ */
/* Sammelt die letzten ENV_SETS Koeffizientensaetze des Kerns, abgetastet im
 * Abstand eines Analysefensters. Rueckgabe: Anzahl der Saetze. */
static int core_k_multi(const float* in, int n,
                        double kOut[ENV_SETS][ENV_ORDER + 1])
{
    PL_LpcShared* sh = pl_lpc_shared_create(1, ENV_SR, ENV_BLOCK);
    /* Achtung Vertrag: pl_lpc_shared_debug_k() liefert 0-basiert
     * (tmp[0] = k1). Die Nachbildung und hull_from_a rechnen 1-basiert,
     * deshalb wird um eine Stelle versetzt kopiert. */
    double tmp[ENV_ORDER];
    int pos, filled = 0, j;

    if (sh == NULL) return 0;
    pl_lpc_shared_prepare(sh, ENV_SR, 1, ENV_BLOCK);
    pl_lpc_shared_set_order(sh, ENV_ORDER);
    for (pos = 0; pos < n; pos += ENV_BLOCK) {
        const int len = (n - pos < ENV_BLOCK) ? (n - pos) : ENV_BLOCK;
        const float* pin[1];
        pin[0] = in + pos;
        pl_lpc_shared_process(sh, pin, 1, len);
        if ((pos % ENV_FFT) == 0
            && pl_lpc_shared_debug_k(sh, tmp, ENV_ORDER) == ENV_ORDER) {
            double* dst = kOut[filled % ENV_SETS];
            dst[0] = 1.0;
            for (j = 0; j < ENV_ORDER; ++j)
                dst[j + 1] = tmp[j];
            ++filled;
        }
    }
    pl_lpc_shared_destroy(&sh);
    return (filled < ENV_SETS) ? filled : ENV_SETS;
}

static void report(const char* name, double mse, double limit)
{
    const int ok = (mse <= limit);
    printf("  %-46s rms=%6.2f dB (Soll <= %4.1f) %s\n",
           name, mse, limit, ok ? "ok" : "FAIL");
    if (!ok)
        ++g_fail;
}

static void note(const char* name, double mse, const char* fmt)
{
    printf("  %-46s rms=%6.2f dB  %s\n", name, mse, fmt);
}

int main(void)
{
    static float vowel[ENV_N];
    static float arsig[ENV_N];
    static float dbRaw[ENV_BINS], dbCep[ENV_BINS], dbLpc[ENV_BINS];
    static float refCep[ENV_BINS], lpcHull[ENV_BINS], uiCep[ENV_BINS];
    double a[ENV_ORDER + 1];
    static double coreSets[ENV_SETS][ENV_ORDER + 1];
    int sets = 0;
    double mseCoreForm = 0.0, mseCoreFull = 0.0;
    double mseUiForm = 0.0, mseUiFull = 0.0;
    double mseBestForm = 1e9, mseBestFull = 1e9;
    int refLifter = ENV_LIFTER;
    const int frameStart = ENV_N - ENV_FFT;   /* Analysefenster des Kerns */

    printf("== WP-75: LPC-Huelle gegen Cepstrum (Ordnung %d, SR %d) ==\n\n",
           ENV_ORDER, ENV_SR);

    make_vowel(vowel, ENV_N);
    make_ar_signal(arsig, ENV_N);

    /* ---- S1: Selbsttest der Cepstrum-Kette ---- */
    printf("  S1 -- Referenzkette\n");
    {
        double e;
        log_spectrum_db(vowel + frameStart, ENV_FFT, dbRaw);
        cepstrum_db(vowel + frameStart, ENV_FFT, 0, dbCep);
        e = mse_shape(dbCep, dbRaw, ENV_BINS, BAND_FULL_LO, BAND_FULL_HI);
        report("S1 Cepstrum ohne Lifter gegen log|X|", e, 0.5);
    }

    /* ---- S2: Ground Truth mit bekanntem AR-Modell ---- */
    /* Zuerst wird der Lifter der Referenz kalibriert: der Cepstrum-Lifter
     * begrenzt die Quefrenzy und damit die Frequenzaufloesung der Referenz.
     * Bei 48 kHz entspricht Lifter 128 rund 375 Hz Glaettung - breiter als
     * ein Formantpol. Ein zu kleiner Lifter macht die Referenz selbst glatt
     * und bestraft dann jede Analyse, die die Pole zeigt. Deshalb wird der
     * Lifter dort gewaehlt, wo die ueberdimensionierte Ordnung 64 die
     * Referenz am besten trifft; die UI-Anzeige (128) wird mitgemeldet. */
    printf("\n  S2 -- Ground Truth (Rauschen durch 2 All-Pol-Resonatoren)\n");
    {
        static const int lifters[5] = { 64, 128, 256, 512, 1024 };
        double best = 1e9;
        double e0, e1, e2;
        unsigned i;

        mean_lpc_hull_n(arsig, ENV_FFT, ENV_SETS, ENV_FFT, 0.00, 1, 0,
                        lpcHull);
        printf("  Referenz-Lifter kalibrieren (LPC-64, ohne Pre-Emphasis):\n");
        for (i = 0; i < 5; ++i) {
            double e;
            mean_cep_hull(arsig, 8, 2048, lifters[i], refCep);
            e = mse_shape(lpcHull, refCep, ENV_BINS,
                          BAND_AR_LO, BAND_AR_HI);
            printf("     Lifter %4d  rms=%6.2f dB\n", lifters[i], e);
            if (e < best) { best = e; refLifter = lifters[i]; }
        }
        printf("  -> Referenz-Lifter %d (UI zeigt Lifter %d)\n",
               refLifter, ENV_LIFTER);

        mean_cep_hull(arsig, 8, 2048, refLifter, refCep);
        e0 = mse_shape(lpcHull, refCep, ENV_BINS, BAND_AR_LO, BAND_AR_HI);

        mean_lpc_hull_n(arsig, ENV_FFT, ENV_SETS, ENV_FFT, 0.95, 1, 0,
                        lpcHull);
        e1 = mse_shape(lpcHull, refCep, ENV_BINS, BAND_AR_LO, BAND_AR_HI);

        mean_lpc_hull_n(arsig, ENV_FFT, ENV_SETS, ENV_FFT, 0.95, 1, 1,
                        lpcHull);
        e2 = mse_shape(lpcHull, refCep, ENV_BINS, BAND_AR_LO, BAND_AR_HI);

        report("S2a LPC-64 ohne Pre-Emphasis", e0, 3.0);
        report("S2b LPC-64 mit Pre-Emphasis + De-Emphasis", e1, 3.0);
        note("S2c dieselbe Analyse MIT Lag-Window (alt)", e2,
             "(Diagnose, keine Schwelle)");
    }

    /* ---- 1. IST-Zustand des Kerns ---- */
    printf("\n  1 -- IST-Kern (2048 Hamming, kein Lag-Window, pre=%.2f)\n",
           ENV_PRE);
    {
        int s, i;

        sets = core_k_multi(vowel, ENV_N, coreSets);
        if (sets < ENV_SETS) {
            printf("  Kern lieferte nur %d Saetze - Test nicht "
                   "aussagekraeftig\n", sets);
            ++g_fail;
            goto summary;
        }
        mean_cep_hull(vowel, ENV_SETS, ENV_FFT, refLifter, refCep);
        mean_cep_hull(vowel, ENV_SETS, ENV_FFT, ENV_LIFTER, uiCep);

        /* Mittlere Kern-Huelle ueber die Saetze */
        for (i = 0; i < ENV_BINS; ++i) lpcHull[i] = 0.0f;
        for (s = 0; s < sets; ++s) {
            reflection_to_direct(coreSets[s], ENV_ORDER, a);
            hull_from_a(a, ENV_ORDER, ENV_PRE, dbLpc);
            for (i = 0; i < ENV_BINS; ++i) lpcHull[i] += dbLpc[i];
        }
        for (i = 0; i < ENV_BINS; ++i) lpcHull[i] /= (float)sets;

        mseCoreForm = mse_shape(lpcHull, refCep, ENV_BINS,
                                BAND_FORM_LO, BAND_FORM_HI);
        mseCoreFull = mse_shape(lpcHull, refCep, ENV_BINS,
                                BAND_FULL_LO, BAND_FULL_HI);
        mseUiForm = mse_shape(lpcHull, uiCep, ENV_BINS,
                              BAND_FORM_LO, BAND_FORM_HI);
        mseUiFull = mse_shape(lpcHull, uiCep, ENV_BINS,
                              BAND_FULL_LO, BAND_FULL_HI);

        report("Kern gegen Referenz, Form 100..3000 Hz", mseCoreForm, 3.0);
        note("Kern gegen Referenz, breit 100..8000 Hz", mseCoreFull,
             "(Bericht)");
        note("Kern gegen UI-Cepstrum (Lifter 128), Form", mseUiForm,
             "(Bericht: was die Anzeige zeigt)");
        note("Kern gegen UI-Cepstrum (Lifter 128), breit", mseUiFull,
             "(Bericht)");
        {
            static const int fr[5] = { 400, 700, 1200, 2500, 5000 };
            int q;
            printf("     Stuetzwerte dB (Referenz-Lifter %d):", refLifter);
            for (q = 0; q < 5; ++q) {
                const int b = (int)((double)fr[q] * (double)ENV_FFT
                                    / (double)ENV_SR);
                printf("  %d Hz cep %+6.1f lpc %+6.1f", fr[q],
                       (double)refCep[b], (double)lpcHull[b]);
            }
            printf("\n");
        }
    }

    /* ---- 2. Parameter-Suche (Nachbildung, reine Messung) ---- */
    printf("\n  2 -- Parameter-Suche (gegen Referenz-Lifter %d)\n", refLifter);
    {
        struct Variant {
            const char* name;
            int    n;
            double pre;
            int    window;    /* 0=Rechteck, 1=Hamming, 2=Hann */
            int    lag;
        };
        static const struct Variant variants[] = {
            /* Stufen des Lag-Windows - die Entscheidungsfrage */
            { "Hamming 2048 Lag voll (alt)",    2048, 0.95, 1, 1 },
            { "Hamming 2048 Lag halbe Staerke", 2048, 0.95, 1, 2 },
            { "Hamming 2048 Lag obere Haelfte", 2048, 0.95, 1, 3 },
            { "Hamming 2048 Lag AUS",           2048, 0.95, 1, 0 },
            /* Fenster und Laenge */
            { "Hann    2048 Lag AUS",           2048, 0.95, 2, 0 },
            { "Hann     960 Lag AUS",            960, 0.95, 2, 0 },
            { "Hamming 1024 Lag AUS",           1024, 0.95, 1, 0 },
            /* Pre-Emphasis */
            { "Hann    1024 Lag AUS pre=0.98",  1024, 0.98, 2, 0 },
            { "Hann    1024 Lag AUS pre=0.99",  1024, 0.99, 2, 0 },
            { "Rechteck1024 Lag AUS pre=0.98",  1024, 0.98, 0, 0 },
        };
        unsigned i;
        for (i = 0; i < sizeof(variants) / sizeof(variants[0]); ++i) {
            const struct Variant* v = &variants[i];
            double mForm, mFull;
            mean_lpc_hull_n(vowel, v->n, ENV_SETS, v->n, v->pre, v->window,
                            v->lag, lpcHull);
            mForm = mse_shape(lpcHull, refCep, ENV_BINS,
                              BAND_FORM_LO, BAND_FORM_HI);
            mFull = mse_shape(lpcHull, refCep, ENV_BINS,
                              BAND_FULL_LO, BAND_FULL_HI);
            printf("  %-36s form %5.2f dB   breit %5.2f dB\n",
                   v->name, mForm, mFull);
            if (mForm < mseBestForm) mseBestForm = mForm;
            if (mFull < mseBestFull) mseBestFull = mFull;
        }
    }

    /* ---- 3. Vergleich Kern gegen beste Nachbildung ---- */
summary:
    printf("\n  3 -- Vergleich\n");
    {
        const int usable = (mseBestForm < 1e8);
        printf("  Kern (Form) %.2f dB, beste Variante (Form) %.2f dB, "
               "Verhaeltnis %.2f\n",
               mseCoreForm, usable ? mseBestForm : 0.0,
               (usable && mseBestForm > 0.0) ? (mseCoreForm / mseBestForm) : 0.0);
        if (!usable) {
            printf("  [FAIL] keine Variante gemessen\n");
            ++g_fail;
        } else if (mseCoreForm > 2.0 * mseBestForm && mseCoreForm > 0.5) {
            printf("  [FAIL] Kern-Huelle ist mindestens doppelt so weit vom "
                   "Cepstrum entfernt wie die beste Parameterwahl.\n");
            ++g_fail;
        }
    }

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
