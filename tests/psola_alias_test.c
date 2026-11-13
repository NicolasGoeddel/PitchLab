/*
 * PitchLab - WP-65: Interpolations-Aliasing im Korn (Catmull-Rom)
 *
 * Beim Up-Pitching liest das Korn mit Schrittweite > 1. Lineare Interpolation
 * wirkt dabei als schlechter Tiefpass; die Obertoene falten sich als
 * breitbandiges Rauschen ins Band ("Wind durch eine Roehre"), das der
 * LPC-Formantfilter anschliessend in seinen Resonanzen verstaerkt.
 *
 * MESSGROESSE: Signal-Rausch-Verhaeltnis eines hochfrequenten Sinus.
 * Ein 3-kHz-Sinus wird mit Faktor 2,0 gelesen und landet bei 6 kHz. Alles
 * ausserhalb von 6 kHz +-40 Hz ist Interpolationsmuell - ein sauberes,
 * eindeutiges Mass, das nicht von Harmonischen oder Huellformen abhaengt.
 *
 *   A1 Nutzanteil vorhanden (6-kHz-Berg deutlich ueber dem Rauschen).
 *   A2 SNR > 100 dB. Linear interpolation liegt gemessen bei rund 90 dB,
 *      Catmull-Rom MIT Ueberschwing-Bremse bei 74 dB (verworfen), ohne
 *      Bremse bei 127 dB. Die Schwelle trennt also genau den Fehler, der
 *      hier vermieden werden soll.
 *   A3 Kein NaN/Inf, Ausgangspegel plausibel (kein Einbruch).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_psola.h"

#define PA_SR    ( 48000 )
#define PA_BLOCK ( 256 )
#define PA_N     ( 4 * PA_SR )
#define PA_PI    ( 3.14159265358979323846 )

#define PA_HZ      ( 3000.0 )
#define PA_FACTOR  ( 2.0 )
#define PA_PERIOD  ( 400.0f )     /* 120 Hz Grundton */

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * PA_PI * hz / (double)PA_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PA_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

int main(void)
{
    static float in[PA_N];
    static float out[PA_N];
    PL_PsolaVoice* v;
    const int from = 2 * PA_SR;
    const int len  = 2 * PA_SR;
    const double fOut = PA_HZ * PA_FACTOR;
    double nutz, muell = 0.0, hz, snr;
    int pos, i, finite = 1;
    char detail[256];

    printf("psola_alias: Start\n");

    for (i = 0; i < PA_N; ++i)
        in[i] = (float)(0.3 * sin(2.0 * PA_PI * PA_HZ * (double)i / PA_SR));

    v = pl_psola_voice_create(1, PA_SR, PA_BLOCK);
    if (v == NULL) {
        printf("  [FAIL] PSOLA-Voice nicht erzeugbar\n");
        return 1;
    }
    pl_psola_voice_prepare(v, PA_SR, 1, PA_BLOCK);
    pl_psola_voice_set_period(v, PA_PERIOD);
    pl_psola_voice_set_factor(v, (float)PA_FACTOR);

    memset(out, 0, sizeof(out));
    for (pos = 0; pos + PA_BLOCK <= PA_N; pos += PA_BLOCK) {
        const float* pin[1];
        float* pout[1];
        pin[0]  = in + pos;
        pout[0] = out + pos;
        pl_psola_voice_process(v, pin, pout, 1, PA_BLOCK);
    }
    pl_psola_voice_destroy(&v);

    for (i = 0; i < PA_N; ++i)
        if (!isfinite(out[i]))
            finite = 0;

    nutz = goertzel(out, from, len, fOut);
    for (hz = 200.0; hz <= 20000.0; hz += 25.0) {
        double a;
        if (fabs(hz - fOut) < 40.0)
            continue;
        a = goertzel(out, from, len, hz);
        muell += a * a;
    }
    snr = 10.0 * log10((nutz * nutz) / (muell + 1e-30));

    printf("  f=%.0f Hz, Faktor %.1f -> %.0f Hz\n", PA_HZ, PA_FACTOR, fOut);
    printf("  Nutz=%9.3e  Muell=%9.3e  SNR=%+7.1f dB  RMS=%.4f\n",
           nutz, muell, snr, rms_of(out, from, from + len));

    snprintf(detail, sizeof(detail),
             "Berg bei %.0f Hz: %.3e (soll > 1e-2)", fOut, nutz);
    report("A1", nutz > 1.0e-2, detail);

    snprintf(detail, sizeof(detail),
             "SNR %.1f dB (soll > 100; linear ~90, mit Bremse ~74)", snr);
    report("A2", snr > 100.0, detail);

    snprintf(detail, sizeof(detail),
             "RMS %.4f, alle Werte endlich", rms_of(out, from, from + len));
    report("A3", finite && rms_of(out, from, from + len) > 0.05, detail);

    if (g_fail == 0) {
        printf("  WP-65 Interpolation: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-65 Interpolation: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
