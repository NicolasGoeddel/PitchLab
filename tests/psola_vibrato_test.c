/*
 * PitchLab - WP-48f: Vibrato-Tracking (kein "flat"-Ton bei Faktor 2.0)
 *
 * Nutzerbefund: Beim Summen mit natuerlichem Vibrato war der um eine Oktave
 * hochgepitchte Ton leicht zu tief. Ursache war das 8-%-Totband der
 * Periodenglaettung: Mehr als ein Halbton - eine Stimme schwankt beim Halten
 * aber nur 1-3 %. Das Totband fror die Periode auf dem Wert aus dem
 * Einschwingen ein und liess sie nur an den Vibrato-Extremen in Treppen
 * nachspringen. Gemessen: -50,33 ct Offset.
 *
 * Testaufbau: 150 Hz mit Sinus-Vibrato (4 Hz, +-2 % Hub), FREE, PSOLA,
 * Faktor 2.0. Gemessen wird ueber Nulldurchgaenge (bei einem Sinus exakt):
 *
 *   V1 Offset gegen die Sollfrequenz 300 Hz: |Offset| < 5 ct.
 *   V2 Vibrato-Hub im Ausgang: > 40 ct (Soll 69 ct; Glaettung frisst etwas).
 *   V3 Ausgangsfrequenz im Sollbereich (300 Hz +- 1 Hz).
 *   V4 RT-Guard: 0 Allokationen/Locks.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#define PV_SR    ( 48000 )
#define PV_BLOCK ( 256 )
#define PV_N     ( 5 * PV_SR )
#define PV_PI    ( 3.14159265358979323846 )

#define PV_F0      ( 150.0 )
#define PV_VIB_HZ  ( 4.0 )
#define PV_DEPTH   ( 0.02 )
#define PV_FACTOR  ( 2.0 )

static int g_fail = 0;
static long g_rt = 0;
static double g_phase;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double f_in(double t)
{
    return PV_F0 * (1.0 + PV_DEPTH * sin(2.0 * PV_PI * PV_VIB_HZ * t));
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

/* Momentanfrequenz aus Nulldurchgaengen; liefert Mittelwert, Minimum und
 * Maximum der Momentanfrequenz. */
static int zc_analysis(const float* x, int from, int to,
                       double* fMean, double* fMin, double* fMax)
{
    double firstT = -1.0, lastT = 0.0, prevCross = -1.0;
    double mn = 1e9, mx = -1e9;
    int count = 0, i;

    for (i = from + 1; i < to; ++i) {
        if (x[i - 1] < 0.0f && x[i] >= 0.0f) {
            const double frac = (double)(-x[i - 1])
                              / ((double)x[i] - (double)x[i - 1]);
            const double t = (double)(i - 1) + frac;
            if (firstT < 0.0) {
                firstT = t;
            } else {
                lastT = t;
                count++;
                if (prevCross >= 0.0) {
                    const double f = (double)PV_SR / (t - prevCross);
                    if (f < mn) mn = f;
                    if (f > mx) mx = f;
                }
            }
            prevCross = t;
        }
    }
    if (count <= 0 || lastT <= firstT)
        return 0;
    *fMean = (double)count * (double)PV_SR / (lastT - firstT);
    *fMin = mn;
    *fMax = mx;
    return 1;
}

static void render(const float* in, float* out)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, i, pos;

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b.generation = 0;
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;           /* PSOLA */
    b.value[PL_PARAM_PITCH_SEMITONES] = 12.0f;          /* Faktor 2 */
    b.value[PL_PARAM_DRY_WET]         = 100.0f;

    pl_instance_prepare(s, PV_SR, PV_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);

    memset(out, 0, (size_t)PV_N * sizeof(float));
    pl_rt_guard_reset();
    for (pos = 0; pos < PV_N; pos += PV_BLOCK) {
        const int len = (PV_N - pos < PV_BLOCK) ? (PV_N - pos) : PV_BLOCK;
        const float* pin[2];
        float* pout[2];
        pin[0] = in + pos; pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        pl_rt_guard_enter("wp48f vibrato");
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_rt_guard_exit();
        pl_instance_service(s);
    }
    g_rt += pl_rt_guard_violation_count();
    pl_instance_destroy(&s);
}

int main(void)
{
    static float in[PV_N];
    static float out[PV_N];
    double fMean = 0.0, fMin = 0.0, fMax = 0.0, ct, hub;
    int i;

    g_phase = 0.0;
    for (i = 0; i < PV_N; ++i) {
        const double t = (double)i / PV_SR;
        in[i] = (float)(0.4 * sin(g_phase));
        g_phase += 2.0 * PV_PI * f_in(t) / PV_SR;
    }

    printf("PitchLab WP-48f - Vibrato-Tracking (%.0f Hz, %.0f Hz Rate, "
           "+-%.0f %%, Faktor %.1f)\n\n",
           PV_F0, PV_VIB_HZ, 100.0 * PV_DEPTH, PV_FACTOR);

    render(in, out);

    if (!zc_analysis(out, 2 * PV_SR, PV_N, &fMean, &fMin, &fMax)) {
        report("V1", 0, "keine Nulldurchgaenge im Ausgang");
        printf("\nERGEBNIS: FEHLER (1 Fehler)\n");
        return 1;
    }

    ct  = 1200.0 * log2(fMean / (PV_FACTOR * PV_F0));
    hub = (fMax > 0.0 && fMin < 1e9) ? 1200.0 * log2(fMax / fMin) : 0.0;

    printf("  V1 f_out = %.3f Hz (Soll %.0f), Offset = %+0.2f ct\n",
           fMean, PV_FACTOR * PV_F0, ct);
    report("V1", fabs(ct) < 5.0 && all_finite(out, PV_N),
           "kein Offset durch eingefrorene Periode (|Offset| < 5 ct)");

    printf("  V2 Vibrato-Hub = %.1f ct (Soll %.1f ct ungeglaettet)\n",
           hub, 1200.0 * log2((1.0 + PV_DEPTH) / (1.0 - PV_DEPTH)));
    report("V2", hub > 40.0, "Vibrato bleibt erhalten (Hub > 40 ct)");

    report("V3", fabs(fMean - PV_FACTOR * PV_F0) < 1.0,
           "Ausgangsfrequenz im Sollbereich (300 Hz +- 1 Hz)");

    report("V4", g_rt == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
