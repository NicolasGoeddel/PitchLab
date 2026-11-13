/*
 * PitchLab - WP-68: Koeffizienten-Stabilitaet der LPC-Analyse
 *
 * Ein gehaltener Vokal mit Atem-/Rauschanteil fuehrt dazu, dass die
 * LPC-Analyse das Rauschen mit Hilfe der Pole "erklaeren" will. Da Rauschen
 * zufaellig ist, springen die Koeffizienten dann von Update zu Update; das
 * Forward-Filter formt dieses Geflacker auf das Signal und es klingt als
 * unregelmaessiges Gurgeln.
 *
 * Gegenmassnahme: Die Reflexionskoeffizienten werden ueber 50 ms geglaettet.
 * Das ist gefahrlos, weil jeder |k| < 1 und jede konvexe Mischung wieder
 * |k| < 1 ist - die Filter bleiben garantiert stabil. Eine Glaettung der
 * a_k direkt haette diese Garantie nicht.
 *
 * Messung: mittlere und maximale Aenderung des Koeffizientensatzes je Update.
 *
 *   J1 Gehaltener Vokal MIT 2 % Rauschen: mittlere Aenderung < 0,002
 *      (Ist 0,00056; vor der Glaettung 0,00604).
 *   J2 Sauberer Vokal: mittlere Aenderung < 0,0002 (Ist 0,00000).
 *   J3 Kein Ausreisser: maximale Aenderung < 0,02 (vorher 0,0529).
 *   J4 Ausgang endlich und im Pegel plausibel.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_lpc.h"

#define LJ_SR   ( 48000 )
#define LJ_BLK  ( 256 )
#define LJ_N    ( 3 * LJ_SR )
#define LJ_PI   ( 3.14159265358979323846 )
#define LJ_F0   ( 120.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static float g_in[LJ_N];
static float g_out[LJ_N];

static void make_vowel(double noise)
{
    int i, k;
    unsigned int seed = 0x12345678u;
    for (i = 0; i < LJ_N; ++i) {
        const double t = (double)i / LJ_SR;
        double v = 0.0;
        for (k = 1; k <= 60; ++k) {
            const double fk = LJ_F0 * (double)k;
            double amp;
            if (fk > 10000.0) break;
            amp = 1.0 / (1.0 + pow((fk - 700.0) / 130.0, 2.0))
                + 0.7 / (1.0 + pow((fk - 1200.0) / 160.0, 2.0))
                + 0.4 / (1.0 + pow((fk - 2600.0) / 250.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * LJ_PI * fk * t + (double)k * 0.4);
        }
        seed = seed * 1664525u + 1013904223u;
        v += noise * ((double)(seed >> 9) / 8388608.0 - 1.0);
        g_in[i] = (float)(0.18 * v);
    }
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

/* Liefert mittlere und maximale Koeffizientenaenderung je Update. */
static void measure(double* meanOut, double* maxOut, int* finiteOut)
{
    PL_Lpc* l = pl_lpc_create(1, LJ_SR, LJ_BLK);
    double prev[128], cur[128];
    double sum = 0.0, best = 0.0;
    int n = 0, pos, k, cnt;

    pl_lpc_set_delay(l, 0);
    pl_lpc_set_formant_shift(l, 1.0);
    pl_lpc_set_tracking_f0(l, 0.0);
    memset(prev, 0, sizeof(prev));
    memset(g_out, 0, sizeof(g_out));

    for (pos = 0; pos + LJ_BLK <= LJ_N; pos += LJ_BLK) {
        const float* pin[1];
        float* pres[1];
        float* pout[1];
        float resid[LJ_BLK];

        pin[0] = g_in + pos;
        pres[0] = resid;
        pout[0] = g_out + pos;
        pl_lpc_analyze(l, pin, pres, 1, LJ_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LJ_BLK);

        cnt = pl_lpc_debug_coefs(l, cur, 128);
        if (pos > LJ_SR / 2 && pos < LJ_N - LJ_SR / 2) {
            double d = 0.0, s = 0.0;
            for (k = 0; k < cnt; ++k) {
                const double e = fabs(cur[k] - prev[k]);
                if (e > d) d = e;
                s += e;
            }
            if (d > best) best = d;
            sum += s / (double)cnt;
            ++n;
        }
        memcpy(prev, cur, sizeof(prev));
    }
    pl_lpc_destroy(&l);

    *meanOut = (n > 0) ? sum / (double)n : 0.0;
    *maxOut = best;
    *finiteOut = 1;
    for (pos = 0; pos < LJ_N; ++pos)
        if (!isfinite(g_out[pos]))
            *finiteOut = 0;
}

int main(void)
{
    double meanN, maxN, meanC, maxC;
    int finiteN = 0, finiteC = 0;
    char detail[256];

    printf("lpc_jitter: Start\n");

    make_vowel(0.02);              /* Vokal mit Atemanteil */
    measure(&meanN, &maxN, &finiteN);
    printf("  mit Rauschen: mittel %.5f  max %.4f\n", meanN, maxN);

    make_vowel(0.0);               /* sauberer Vokal */
    measure(&meanC, &maxC, &finiteC);
    printf("  ohne Rauschen: mittel %.5f  max %.4f\n", meanC, maxC);

    snprintf(detail, sizeof(detail),
             "mittlere Aenderung %.5f (soll < 0.002; vorher 0.00604)",
             meanN);
    report("J1", meanN < 0.002, detail);

    snprintf(detail, sizeof(detail),
             "sauberer Vokal %.5f (soll < 0.0002)", meanC);
    report("J2", meanC < 0.0002, detail);

    snprintf(detail, sizeof(detail),
             "maximale Aenderung %.4f (soll < 0.02; vorher 0.0529)", maxN);
    report("J3", maxN < 0.02, detail);

    snprintf(detail, sizeof(detail),
             "Ausgang endlich, RMS %.4f", rms_of(g_out, LJ_SR, 2 * LJ_SR));
    report("J4", finiteN && finiteC
                 && rms_of(g_out, LJ_SR, 2 * LJ_SR) > 1.0e-4, detail);

    if (g_fail == 0) {
        printf("  WP-68 Koeffizienten-Stabilitaet: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-68 Koeffizienten-Stabilitaet: %d Kriterien verfehlt\n",
           g_fail);
    return 1;
}
