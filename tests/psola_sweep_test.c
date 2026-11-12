/*
 * PitchLab - WP-48e: Rasseln (Zipper) bei Glissando/Sweep
 *
 * Nutzerbefund: Bei einem stufenlosen Sweep (Glissando) rasselt der
 * PSOLA-Ausgang - auch ohne Formant-Erhalt. Der Test bildet das nach und
 * sichert die Ursachen ab:
 *
 *   Ursache 1 (gefunden): Die Analyseposition wurde bei JEDER Perioden-
 *   aenderung neu verankert und die Periode lief ueber ein 8-%-Totband in
 *   Treppen. Gemessen: Sweep mit exakter Periode 5,85 %, mit Tracker 9,40 %
 *   Huellvarianz. Jetzt inkrementelle Fuehrung + kontinuierliche Glaettung:
 *   1,87 % / 2,07 %.
 *
 *   W1 Sweep 400->100 Hz, Periode exakt  -> Huellvarianz < 3 % (0,25 dB)
 *   W2 Konstanter Sinus (Referenz)       -> < 0,5 %
 *   W3 Sweep mit Tracker-Glaettung       -> < 3 %
 *   W4 Periode mit +-2 % Zittern         -> < 1 %
 *   W5 RT-Guard: 0 Allokationen/Locks
 *
 * Messgroesse: Der Ausgang wird in 50-ms-Fenster zerlegt; gemessen wird
 * (max-min)/mean der Fenster-RMS. Periodische Amplitudenmodulation ist genau
 * das, was als "Rasseln" hoerbar ist.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_psola.h"
#include "pl_rt_guard.h"

#define SW_SR    ( 48000 )
#define SW_BLOCK ( 128 )
#define SW_N     ( 3 * SW_SR )
#define SW_PI    ( 3.14159265358979323846 )
#define SW_T0    ( 0.5 )
#define SW_T1    ( 2.5 )

static int g_fail = 0;
static long g_rt = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

/* Soll-f0 des Sweeps (400 Hz -> 100 Hz zwischen 0,5 s und 2,5 s). */
static double f0_at(int sample)
{
    const double t = (double)sample / SW_SR;
    double u;
    if (t < SW_T0)       u = 0.0;
    else if (t > SW_T1)  u = 1.0;
    else                 u = (t - SW_T0) / (SW_T1 - SW_T0);
    return 400.0 * pow(100.0 / 400.0, u);
}

static void fill_sweep(float* dst, int n)
{
    double ph = 0.0;
    int i;
    for (i = 0; i < n; ++i) {
        dst[i] = (float)(0.5 * sin(2.0 * SW_PI * ph));
        ph += f0_at(i) / SW_SR;
        if (ph >= 1.0)
            ph -= 1.0;
    }
}

static double envelope_variation(const float* x, int from, int to)
{
    const int win = (int)(0.050 * SW_SR);
    double minE = 1.0e18, maxE = 0.0, sumE = 0.0;
    int n = 0, i;
    for (i = from; i + win < to; i += win / 2) {
        double s = 0.0;
        int k;
        for (k = 0; k < win; ++k)
            s += (double)x[i + k] * (double)x[i + k];
        s = sqrt(s / (double)win);
        if (s < minE) minE = s;
        if (s > maxE) maxE = s;
        sumE += s;
        n++;
    }
    if (n == 0 || sumE <= 0.0)
        return 0.0;
    return (maxE - minE) / (sumE / (double)n);
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

/* mode 0 = Periode exakt aus der Soll-f0, 1 = Tracker-Glaettung (20 ms),
 * 2 = Periode mit +-2 % Zittern. f0Const > 0 = konstante Frequenz. */
static double run_case(const float* in, double f0Const, double factor,
                       int mode, int guard)
{
    PL_PsolaVoice* v = pl_psola_voice_create(1, (double)SW_SR, SW_BLOCK);
    float* out = (float*)calloc((size_t)SW_N, sizeof(float));
    double periodCur = 0.0;
    unsigned seed = 999u;
    int pos;
    double var;

    if (v == NULL || out == NULL) {
        if (out != NULL) free(out);
        if (v != NULL) pl_psola_voice_destroy(&v);
        return -1.0;
    }
    pl_psola_voice_prepare(v, (double)SW_SR, 1, SW_BLOCK);
    pl_psola_voice_set_factor(v, (float)factor);
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos < SW_N; pos += SW_BLOCK) {
        const int len = (SW_N - pos < SW_BLOCK) ? (SW_N - pos) : SW_BLOCK;
        const float* ip[1];
        float* op[1];
        double p = (f0Const > 0.0) ? ((double)SW_SR / f0Const)
                                   : ((double)SW_SR / f0_at(pos + len));

        if (mode == 1) {
            /* Wie im Motor: kontinuierliche Glaettung, kein Totband. */
            const double c = 1.0 - exp(-(double)len / (0.020 * SW_SR));
            if (periodCur <= 0.0)
                periodCur = p;
            else
                periodCur += (p - periodCur) * c;
            p = periodCur;
        } else if (mode == 2) {
            seed = seed * 1664525u + 1013904223u;
            p *= 1.0 + 0.02 * ((double)(seed >> 8) / 8388608.0 - 1.0);
        }

        ip[0] = in + pos;
        op[0] = out + pos;
        pl_psola_voice_set_period(v, (float)p);
        if (guard) pl_rt_guard_enter("wp48e sweep");
        pl_psola_voice_process(v, ip, op, 1, len);
        if (guard) pl_rt_guard_exit();
    }
    if (guard)
        g_rt += pl_rt_guard_violation_count();
    pl_psola_voice_destroy(&v);

    var = 100.0 * envelope_variation(out, SW_SR, SW_N - SW_SR / 10);
    if (!all_finite(out, SW_N))
        var = -1.0;
    free(out);
    return var;
}

int main(void)
{
    static float sweep[SW_N];
    static float steady[SW_N];
    double w1, w2, w3, w4;
    int i;

    fill_sweep(sweep, SW_N);
    for (i = 0; i < SW_N; ++i)
        steady[i] = (float)(0.5 * sin(2.0 * SW_PI * 200.0 * (double)i
                                       / (double)SW_SR));

    printf("PitchLab WP-48e - Sweep ohne Rasseln (Faktor 1.5, 400->100 Hz)\n\n");

    w1 = run_case(sweep, 0.0, 1.5, 0, 1);
    printf("  W1 Sweep, Periode exakt       : Huellvarianz = %.2f %%\n", w1);
    report("W1", w1 >= 0.0 && w1 < 3.0,
           "Sweep ohne Rasseln (Amplitudenschwankung < 3 %)");

    w2 = run_case(steady, 200.0, 1.5, 0, 0);
    printf("  W2 200-Hz-Sinus (Referenz)    : Huellvarianz = %.2f %%\n", w2);
    report("W2", w2 >= 0.0 && w2 < 0.5, "stationaerer Ton bleibt stabil");

    w3 = run_case(sweep, 0.0, 1.5, 1, 0);
    printf("  W3 Sweep mit Tracker-Glaettung: Huellvarianz = %.2f %%\n", w3);
    report("W3", w3 >= 0.0 && w3 < 3.0,
           "auch mit nachlaufender Periode kein Rasseln");

    w4 = run_case(steady, 200.0, 1.5, 2, 0);
    printf("  W4 Periode +-2 %% Zittern      : Huellvarianz = %.2f %%\n", w4);
    report("W4", w4 >= 0.0 && w4 < 1.0, "Periodenzittern wird gedämpft");

    report("W5", g_rt == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
