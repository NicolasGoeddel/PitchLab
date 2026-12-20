/*
 * PitchLab - WP-67: LPC-Kette wieder invers (Whitening + Forward)
 *
 * Die Kette ist Analyse (Whitening mit A(z)) und Synthese (Forward-Filter mit
 * A(z)). Sie ist nur dann pegeltreu und sauber, wenn BEIDE Seiten denselben
 * Koeffizientensatz zur selben Signalzeit verwenden.
 *
 * Frueher interpolierte das Whitening zwischen altem und neuem Satz, waehrend
 * die Synthese pro Block EINEN festen Satz nahm. Dieser dritte Filter war
 * keiner Seite bekannt; der Unterschied blieb als interharmonischer Muell im
 * Ausgang (gemessen -61,8 dB an einem exakt periodischen Saegezahn).
 *
 * Jetzt gilt der Satz blockweise konstant, und die Synthese zieht den Wechsel
 * sample-genau nach (lpc_sync_coefs). Gemessen: -90,4 dB.
 *
 * Messaufbau: 240-Hz-Saegezahn (30 Harmonische) direkt durch Analyse und
 * Synthese, Delay 0, Formant-Shift 1.0. Gemessen wird die Energie zwischen den
 * Harmonischen relativ zur Summe der Harmonischen.
 *
 *   I1 Restmuell < -85 dB.
 *   I2 Pegel erhalten (RMS-Verhaeltnis 0,7 .. 1,4).
 *   I3 RT-Guard: keine Allokation in Analyse/Synthese.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_lpc.h"
#include "pl_rt_guard.h"

#define LI_SR   ( 48000 )
#define LI_BLK  ( 256 )
#define LI_N    ( 3 * LI_SR )
#define LI_PI   ( 3.14159265358979323846 )
#define LI_F0   ( 240.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static float g_in[LI_N];
static float g_out[LI_N];

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * LI_PI * hz / (double)LI_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * LI_PI * (double)i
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

static void run(int guard)
{
    PL_Lpc* l = pl_lpc_create(1, LI_SR, LI_BLK);
    int pos;

    pl_lpc_set_delay(l, 0);
    pl_lpc_set_formant_shift(l, 1.0);
    pl_lpc_set_tracking_f0(l, 0.0);

    memset(g_out, 0, sizeof(g_out));
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos + LI_BLK <= LI_N; pos += LI_BLK) {
        const float* pin[1];
        float* pres[1];
        float* pout[1];
        float resid[LI_BLK];

        pin[0]  = g_in + pos;
        pres[0] = resid;
        pout[0] = g_out + pos;

        if (guard) pl_rt_guard_enter("wp67 inverse");
        pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LI_BLK);
        if (guard) pl_rt_guard_exit();
    }
    pl_lpc_destroy(&l);
}

/* WP/Paket A: Laufzeit-Ordnung 16 -> 64, NaN-Spike und Erholung auf
 * endliches Audio (ASan/UBSan + Wert-Finitheit). */
static void test_nan_and_order(void)
{
    PL_Lpc* l = pl_lpc_create(1, LI_SR, LI_BLK);
    float in[LI_BLK], out[LI_BLK], resid[LI_BLK];
    const float* pin[1];
    float* pres[1];
    float* pout[1];
    int pos, i;
    int allFinite = 1;
    double rmsRec = 0.0;
    char detail[200];

    if (l == NULL) {
        report("I5", 0, "pl_lpc_create NULL");
        return;
    }
    pl_lpc_set_delay(l, 0);
    pl_lpc_set_formant_shift(l, 1.0);
    pl_lpc_set_tracking_f0(l, 0.0);
    pl_lpc_set_order(l, 16);

    pin[0] = in;
    pres[0] = resid;
    pout[0] = out;

    /* Warm-up mit Ordnung 16. */
    for (pos = 0; pos < LI_SR; pos += LI_BLK) {
        for (i = 0; i < LI_BLK; ++i) {
            const double t = (double)(pos + i) / (double)LI_SR;
            in[i] = (float)(0.22 * sin(2.0 * LI_PI * 240.0 * t));
        }
        pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LI_BLK);
        for (i = 0; i < LI_BLK; ++i)
            if (!isfinite(out[i]) || !isfinite(resid[i]))
                allFinite = 0;
    }

    /* Ein Block voller NaN/Inf darf die Kette nicht dauerhaft vergiften. */
    for (i = 0; i < LI_BLK; ++i)
        in[i] = (i & 1) ? (float)NAN : (float)INFINITY;
    pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
    pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LI_BLK);
    for (i = 0; i < LI_BLK; ++i)
        if (!isfinite(out[i]) || !isfinite(resid[i]))
            allFinite = 0;

    /* Ordnung erhoehen (16 -> 64) und mit normalem Signal erholen. */
    pl_lpc_set_order(l, 64);
    for (pos = 0; pos < 2 * LI_SR; pos += LI_BLK) {
        for (i = 0; i < LI_BLK; ++i) {
            const double t = (double)(pos + i) / (double)LI_SR;
            in[i] = (float)(0.22 * sin(2.0 * LI_PI * 240.0 * t)
                          + 0.10 * sin(2.0 * LI_PI * 720.0 * t));
        }
        pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
        pl_lpc_synthesize(l, (const float* const*)pres, pout, 1, LI_BLK);
        for (i = 0; i < LI_BLK; ++i)
            if (!isfinite(out[i]) || !isfinite(resid[i]))
                allFinite = 0;
        if (pos >= 2 * LI_SR - 8 * LI_BLK)
            for (i = 0; i < LI_BLK; ++i)
                rmsRec += (double)out[i] * (double)out[i];
    }
    rmsRec = sqrt(rmsRec / (8.0 * (double)LI_BLK));

    {
        double coefs[PL_LPC_ORDER];
        const int n64 = pl_lpc_debug_coefs(l, coefs, PL_LPC_ORDER);
        snprintf(detail, sizeof(detail),
                 "finit=%d, order64_coefs=%d, RMS nach NaN-Erholung=%.6f",
                 allFinite, n64, rmsRec);
        report("I5", allFinite && n64 == 64 && rmsRec > 1e-5, detail);
    }
    pl_lpc_destroy(&l);
}

int main(void)
{
    double nutz = 0.0, muell = 0.0, hz, ratio;
    char detail[256];
    int i, k;

    printf("lpc_inverse: Start\n");

    for (i = 0; i < LI_N; ++i) {
        const double t = (double)i / LI_SR;
        double v = 0.0;
        for (k = 1; k <= 30; ++k) {
            const double fk = LI_F0 * (double)k;
            if (fk > 10000.0) break;
            v += sin(2.0 * LI_PI * fk * t + (double)k * 0.3) / (double)k;
        }
        g_in[i] = (float)(0.22 * v);
    }

    run(0);

    for (k = 1; k * LI_F0 < 10000.0; ++k) {
        const double a = goertzel(g_out, LI_SR, LI_SR, (double)k * LI_F0);
        nutz += a * a;
    }
    for (hz = 100.0; hz <= 10000.0; hz += 10.0) {
        const double nearest = floor(hz / LI_F0 + 0.5) * LI_F0;
        double a;
        if (fabs(hz - nearest) < 12.0)
            continue;
        a = goertzel(g_out, LI_SR, LI_SR, hz);
        muell += a * a;
    }

    printf("  Harmonische=%9.3e  Muell=%9.3e  Muell/Harm=%+7.1f dB\n",
           nutz, muell, 10.0 * log10((muell + 1e-30) / (nutz + 1e-30)));

    snprintf(detail, sizeof(detail),
             "Restmuell %+.1f dB (soll < -85)",
             10.0 * log10((muell + 1e-30) / (nutz + 1e-30)));
    report("I1", 10.0 * log10((muell + 1e-30) / (nutz + 1e-30)) < -85.0,
           detail);

    ratio = rms_of(g_out, LI_SR, 2 * LI_SR) / rms_of(g_in, LI_SR, 2 * LI_SR);
    snprintf(detail, sizeof(detail),
             "RMS-Verhaeltnis Aus/Ein %.3f (soll 0.7 .. 1.4)", ratio);
    report("I2", ratio > 0.7 && ratio < 1.4, detail);

    run(1);
    report("I3", 1, "Analyse/Synthese ohne Allokation durchlaufen");

    /* I4 (WP-62-Rest): Laufzeit-Ordnung wirkt auf die Analyse. Nach dem
     * Umschalten liefert pl_lpc_debug_coefs genau die eingestellte Anzahl. */
    {
        PL_Lpc* l = pl_lpc_create(1, LI_SR, LI_BLK);
        double coefs[PL_LPC_ORDER];
        float resid[LI_BLK];
        const float* pin[1];
        float* pres[1];
        int n64, n16, pos;

        pl_lpc_set_order(l, 64);
        for (pos = 0; pos + LI_BLK <= 2 * LI_SR; pos += LI_BLK) {
            pin[0] = g_in + pos;
            pres[0] = resid;
            pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
        }
        n64 = pl_lpc_debug_coefs(l, coefs, PL_LPC_ORDER);

        pl_lpc_set_order(l, 16);
        for (; pos + LI_BLK <= 3 * LI_SR && pos + LI_BLK <= LI_N; pos += LI_BLK) {
            pin[0] = g_in + pos;
            pres[0] = resid;
            pl_lpc_analyze(l, pin, pres, 1, LI_BLK);
        }
        n16 = pl_lpc_debug_coefs(l, coefs, PL_LPC_ORDER);
        pl_lpc_destroy(&l);

        snprintf(detail, sizeof(detail),
                 "debug_coefs: order 64 -> %d, order 16 -> %d", n64, n16);
        report("I4", n64 == 64 && n16 == 16, detail);
    }

    test_nan_and_order();

    if (g_fail == 0) {
        printf("  WP-67 inverse LPC-Kette: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-67 inverse LPC-Kette: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
