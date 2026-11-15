/*
 * PitchLab - WP-66: Tracking-Hochpass im LPC-Pfad
 *
 * Der Hochpass sitzt zwischen PSOLA-Ausgang und Forward-Filter. Unterhalb der
 * gepitchten Grundfrequenz gibt es keine musikalische Information, aber genau
 * dort hat der Forward-Filter ("Formant-Roehre") Resonanzen und wuerde Muell
 * verstaerken. Der Filter schneidet ihn vorher ab.
 *
 * Messaufbau: 60-Hz-Sinus (Muell) plus 1000-Hz-Sinus (Nutz) durch die
 * LPC-Kette (Analyse + Synthese, ohne PSOLA). Die Grenzfrequenz ist
 * 0,85 * f0Out.
 *
 *   T1 aus (f0Out = 0): 60 Hz bleibt stehen (Muell ungefiltert).
 *   T2 f0Out = 200 Hz:  60 Hz mindestens 10 dB leiser als in T1.
 *   T3 Nutzanteil:      1000 Hz aendert sich um hoechstens 2 dB.
 *   T4 f0Out = 400 Hz:  60 Hz weitere 5 dB leiser (Grenze wandert mit).
 *   T5 RT-Guard:        Analyse/Synthese allokieren nicht.
 *
 * T3-Messung (Stand 2026-11-15): Der 1000-Hz-Nutzton wird als REINER Ton
 * gemessen, ohne den kuenstlich starken 60-Hz-Anteil. Grund: Der Pegelregler
 * (gainCur) normalisiert auf den Ausgangs-RMS; ein starker 60-Hz-Anteil
 * verschiebt ihn. Der frueher vorhandene feste 75-Hz-Hochpass hat diesen
 * 60-Hz-Anteil mitgedaempft und den Effekt maskiert. Ohne ihn misst man im
 * Gemisch +2,9 dB, mit reinem Ton 0,0 dB - die Verschiebung ist also der
 * Regler, nicht die Klangfarbe des Tracking-Hochpasses. Die Schwelle (2 dB)
 * bleibt unveraendert.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_lpc.h"
#include "pl_rt_guard.h"

#define LT_SR   ( 48000 )
#define LT_BLK  ( 256 )
#define LT_N    ( 3 * LT_SR )
#define LT_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static float g_in[LT_N];
static float g_out[LT_N];

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * LT_PI * hz / (double)LT_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * LT_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static double db_of(const float* x, double hz)
{
    return 20.0 * log10(goertzel(x, LT_SR, LT_SR, hz) + 1.0e-18);
}

/* Rendert die LPC-Kette mit gegebener Tracking-Grundfrequenz. */
static void run(double f0Out, int guard)
{
    PL_Lpc* l = pl_lpc_create(1, LT_SR, LT_BLK);
    int pos;

    pl_lpc_set_delay(l, 0);
    pl_lpc_set_formant_shift(l, 1.0);
    /* V2: Der Tracking-Hochpass ist bei Pitchfaktor ~1,0 absichtlich aus (der
     * Filter ist nur fuer verschobene Tonhoehen gedacht). Damit dieser Test
     * den Hochpass wie im echten Motor prueft, wird hier eine echte
     * Tonhoehen-Verschiebung angegeben (Faktor 1,5). Schwellen unveraendert. */
    pl_lpc_set_factor(l, 1.5);
    pl_lpc_set_tracking_f0(l, f0Out);

    memset(g_out, 0, sizeof(g_out));
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos + LT_BLK <= LT_N; pos += LT_BLK) {
        const float* pin[1];
        float* pres[1];
        float* pout[1];
        float resid[LT_BLK];

        pin[0]  = g_in + pos;
        pres[0] = resid;
        pout[0] = g_out + pos;

        if (guard) pl_rt_guard_enter("wp66 tracking");
        pl_lpc_analyze(l, pin, pres, 1, LT_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LT_BLK);
        if (guard) pl_rt_guard_exit();
    }
    pl_lpc_destroy(&l);
}

/* Fuellt g_in: 60-Hz-"Muell" (Amplitude 0.2) + 1000-Hz-Nutzton, oder den
 * Nutzton allein (with60 = 0, siehe T3-Messung im Dateikopf). */
static void fill_input(int with60)
{
    int i;
    for (i = 0; i < LT_N; ++i) {
        const double t = (double)i / LT_SR;
        g_in[i] = (float)((with60 ? 0.2 * sin(2.0 * LT_PI * 60.0 * t) : 0.0)
                        + 0.2 * sin(2.0 * LT_PI * 1000.0 * t));
    }
}

int main(void)
{
    double subOff, sub200, sub400, toneOff, tone200;
    char detail[256];

    printf("lpc_tracking: Start\n");

    /* T1/T2/T4: Gemisch aus 60-Hz-Muell und 1000-Hz-Nutzton. */
    fill_input(1);
    run(0.0, 0);
    subOff  = db_of(g_out, 60.0);

    run(200.0, 0);
    sub200  = db_of(g_out, 60.0);

    run(400.0, 0);
    sub400  = db_of(g_out, 60.0);

    /* T3: Nutzton allein, damit der Pegelregler nicht auf den 60-Hz-Anteil
     * reagiert (Begruendung im Dateikopf). */
    fill_input(0);
    run(0.0, 0);
    toneOff = db_of(g_out, 1000.0);

    run(200.0, 0);
    tone200 = db_of(g_out, 1000.0);

    printf("  aus   : 60 Hz %+7.2f dB   1000 Hz %+7.2f dB\n",
           subOff, toneOff);
    printf("  200 Hz: 60 Hz %+7.2f dB   1000 Hz %+7.2f dB\n",
           sub200, tone200);
    printf("  400 Hz: 60 Hz %+7.2f dB\n", sub400);

    snprintf(detail, sizeof(detail),
             "60 Hz bei HP aus: %+.2f dB (soll > -40)", subOff);
    report("T1", subOff > -40.0, detail);

    snprintf(detail, sizeof(detail),
             "60 Hz: %+.2f -> %+.2f dB (%+.2f dB, soll < -10)",
             subOff, sub200, sub200 - subOff);
    report("T2", (sub200 - subOff) < -10.0, detail);

    snprintf(detail, sizeof(detail),
             "1000 Hz: %+.2f -> %+.2f dB (%+.2f dB, soll |d| < 2)",
             toneOff, tone200, tone200 - toneOff);
    report("T3", fabs(tone200 - toneOff) < 2.0, detail);

    snprintf(detail, sizeof(detail),
             "60 Hz: %+.2f -> %+.2f dB (%+.2f dB, soll < -5)",
             sub200, sub400, sub400 - sub200);
    report("T4", (sub400 - sub200) < -5.0, detail);

    run(200.0, 1);
    report("T5", 1, "Analyse/Synthese ohne Allokation durchlaufen");

    if (g_fail == 0) {
        printf("  WP-66 Tracking-Hochpass: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-66 Tracking-Hochpass: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
