/*
 * PitchLab - WP-48b (Teil 1): Motor-Schalter und Latenz/PDC
 *
 * Prueft den Motorschalter ueber die host-neutrale Instanz:
 *   M1 Default ist der Vocoder; die gemeldete Latenz ist 128 + FFT (4224).
 *   M2 Umschalten auf PSOLA (Motor 1) ueber set_motor + service/process:
 *      die neue Engine wird gebaut, geprimt und klickfrei getauscht; die
 *      gemeldete Latenz folgt der AKTIVEN Engine (738 Samples = 15,4 ms).
 *   M3 Der Ausgang bleibt finit und hoerbar; der Wechsel erzeugt keinen
 *      Klick (max|delta|/RMS < 0,5).
 *   M4 Zurueck auf den Vocoder: Latenz wieder 4224, Ausgang finit.
 *   M5 RT-Guard: process()/begin_block() allokieren/sperren nicht.
 *   M6 Parameterweg: pl_instance_set_param(engineMotor) schaltet um (1 -> 0).
 *   M7 Startwert: mit engineMotor = 1 im Initialblock startet die Instanz
 *      direkt im PSOLA-Motor (genau ein Build, Latenz 738).
 *
 * Reines C11, keine Host-Abhaengigkeit.
 */

#include <stdio.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_psola.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define PM_SR        ( 48000 )
#define PM_BLOCK     ( 256 )
#define PM_N         ( 2 * PM_SR )
#define PM_PI        ( 3.14159265358979323846 )
#define PM_VOC_LAT   ( 4224 )   /* 128 + 4096 (Default-FFT) */

static int g_fail = 0;
static float g_outR[PM_N];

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
        dst[i] = (float)(amp * sin(2.0 * PM_PI * f * (double)i
                                    / (double)PM_SR));
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static void render_block(PL_Instance* s, const PL_ParamBlock* b,
                         const float* in, float* out, float* outR, int len)
{
    const float* pin[2];
    float* pout[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0;

    if (outR == NULL)
        outR = out;
    pin[0] = in; pin[1] = in;
    pout[0] = out; pout[1] = outR;
    pl_instance_begin_block(s, b);
    pl_instance_process(s, (const float* const*)pin, pout, 2, 2, len,
                        NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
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

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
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

/* Rendert/service bis der aktive Motor == want und nichts mehr aussteht. */
static int pump_to_motor(PL_Instance* s, const PL_ParamBlock* b,
                         const float* in, float* out, int want, int maxIter)
{
    int it;
    for (it = 0; it < maxIter; ++it) {
        if (pl_instance_get_motor(s) == want
            && pl_instance_reconfigure_pending(s) == 0)
            return 1;
        render_block(s, b, in, out, g_outR, PM_BLOCK);
        pl_instance_service(s);
    }
    return 0;
}

int main(void)
{
    static float in[PM_N];
    static float out[PM_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_InstanceState st0, st1, st2;
    int ok, pos;

    fill_sine(in, PM_N, 220.0, 0.5);
    memset(out, 0, sizeof(out));
    memset(g_outR, 0, sizeof(g_outR));

    block_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR] = 0.0f; /* Phase Vocoder als Ausgangspunkt */
    b.value[PL_PARAM_FORMANT_MODE] = 0.0f;
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
    b.value[PL_PARAM_DRY_WET] = 100.0f;

    s = pl_instance_create();
    if (s == NULL) {
        printf("create() fehlgeschlagen\n");
        return 1;
    }
    if (pl_instance_prepare(s, PM_SR, PM_BLOCK, 2, 2, &b) != 0) {
        printf("prepare() fehlgeschlagen\n");
        pl_instance_destroy(&s);
        return 1;
    }
    pl_instance_state_get(s, &st0);

    printf("PitchLab WP-48b - Motor-Schalter (SR %d, Block %d, FFT 4096)\n\n",
           PM_SR, PM_BLOCK);
    printf("  Vocoder-Latenz: %d (Soll %d), PSOLA-Nominal+Frame: %d\n",
           pl_instance_latency(s), PM_VOC_LAT,
           PL_LATENCY_FRAME + pl_psola_nominal_latency((double)PM_SR));

    /* Vorlauf mit dem Vocoder (Detektion einschwingen lassen). */
    pl_rt_guard_reset();
    for (pos = 0; pos < 16 * PM_BLOCK; pos += PM_BLOCK) {
        pl_rt_guard_enter("wp48b vocoder pre");
        render_block(s, &b, in + pos, out + pos, g_outR + pos, PM_BLOCK);
        pl_rt_guard_exit();
        pl_instance_service(s);
    }

    report("M1", pl_instance_get_motor(s) == 0
                 && pl_instance_latency(s) == PM_VOC_LAT,
           "Default = Vocoder, Latenz == 128 + FFT");

    /* Umschalten auf PSOLA. */
    pl_instance_set_motor(s, 1);
    ok = pump_to_motor(s, &b, in, out, 1, 4000);
    pl_instance_state_get(s, &st1);
    report("M2", ok
                 && pl_instance_get_motor(s) == 1
                 && pl_instance_latency(s)
                        == PL_LATENCY_FRAME
                           + pl_psola_nominal_latency((double)PM_SR)
                 && pl_instance_latency(s) <= (int)(0.020 * PM_SR),
           "PSOLA aktiv, Latenz folgt der aktiven Engine (<= 20 ms)");

    /* Nachlauf mit PSOLA (Eingabe setzt am Vorlauf-Ende fort). */
    for (pos = 16 * PM_BLOCK; pos < PM_N; pos += PM_BLOCK) {
        pl_rt_guard_enter("wp48b psola");
        render_block(s, &b, in + pos, out + pos, g_outR + pos, PM_BLOCK);
        pl_rt_guard_exit();
        pl_instance_service(s);
    }

    {
        const int fin = all_finite(out, PM_N);
        const double rms = rms_of(out, PM_N - PM_SR / 2, PM_N);
        const double click = click_ratio(out, PM_N / 4, PM_N);
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "finit=%d, RMS Ende=%.4f (>0.05), Klick=%.3f (<0.5)",
                 fin, rms, click);
        report("M3", fin && rms > 0.05 && click < 0.5, buf);
    }

    /* Zurueck auf den Vocoder. */
    pl_instance_set_motor(s, 0);
    ok = pump_to_motor(s, &b, in, out, 0, 4000);
    pl_instance_state_get(s, &st2);
    report("M4", ok
                 && pl_instance_get_motor(s) == 0
                 && pl_instance_latency(s) == PM_VOC_LAT,
           "zurueck auf Vocoder, Latenz wieder 128 + FFT");

    report("M5", pl_rt_guard_violation_count() == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    /* M6: derselbe Weg, den der Host-Adapter geht - der Parameter
     * `engineMotor` (Choice 0/1) ueber pl_instance_set_param. */
    pl_instance_set_param(s, PL_PARAM_ENGINE_MOTOR, 1.0);
    ok = pump_to_motor(s, &b, in, out, 1, 4000);
    report("M6a", ok
                  && pl_instance_get_motor(s) == 1
                  && pl_instance_latency(s)
                         == PL_LATENCY_FRAME
                            + pl_psola_nominal_latency((double)PM_SR),
           "engineMotor=1 -> PSOLA aktiv, Latenz 128 + 2 Perioden");
    pl_instance_set_param(s, PL_PARAM_ENGINE_MOTOR, 0.0);
    ok = pump_to_motor(s, &b, in, out, 0, 4000);
    report("M6b", ok
                  && pl_instance_get_motor(s) == 0
                  && pl_instance_latency(s) == PM_VOC_LAT,
           "engineMotor=0 -> Vocoder aktiv, Latenz 128 + FFT");

    /* M7: gespeicherter/gesetzter Startwert muss schon im ersten Build
     * landen (Preset laden mit PSOLA): genau ein Build, keine Nacharbeit. */
    {
        PL_Instance* s2;
        PL_ParamBlock b2;
        PL_InstanceState stStart;

        block_defaults(&b2);
        b2.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
        b2.value[PL_PARAM_ENGINE_MOTOR] = 1.0f;

        s2 = pl_instance_create();
        ok = (s2 != NULL)
             && (pl_instance_prepare(s2, PM_SR, PM_BLOCK, 2, 2, &b2) == 0);
        if (ok) {
            pl_instance_state_get(s2, &stStart);
            report("M7", pl_instance_get_motor(s2) == 1
                         && pl_instance_latency(s2)
                                == PL_LATENCY_FRAME
                                   + pl_psola_nominal_latency((double)PM_SR)
                         && stStart.polyBuildCount == 1,
                   "Start im PSOLA-Motor, ein Build, Latenz 866");
        } else {
            report("M7", 0, "Instanz/Prepare fehlgeschlagen");
        }
        if (s2 != NULL)
            pl_instance_destroy(&s2);
    }

    printf("\n  Poly-Builds: %d -> %d -> %d (Motorwechsel = Reconfigure)\n",
           st0.polyBuildCount, st1.polyBuildCount, st2.polyBuildCount);

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);

    pl_instance_destroy(&s);
    return (g_fail == 0) ? 0 : 1;
}
