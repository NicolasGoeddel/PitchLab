/*
 * PitchLab - WP-61: Formant-Erhalt im PSOLA-Motor (LPC-Kette)
 *
 * Prueft den Nutzerauftrag "Formant unabhaengig von der Tonhoehe" Ende-zu-Ende
 * ueber die host-neutrale Instanz:
 *   F1 Referenz: Trockensignal hat seinen Formantschwerpunkt bei ~1090 Hz.
 *   F2 IGNORE  : Nach +7 Halbtoenen wandert der Schwerpunkt deutlich nach oben
 *                (Formant folgt der Tonhoehe - bisheriges Verhalten).
 *   F3 PRESERVE: Mit LPC-Kette (Residuum -> PSOLA -> Forward-Filter) bleibt der
 *                Schwerpunkt beim Trockenwert.
 *   F4 Der PSOLA-Motor bleibt dabei hoerbar (Pegel da, finit).
 *   F5 RT-Guard: process() allokiert/sperrt nicht (die Kette ist vorallokiert).
 *
 * Testsignal: Harmonische von 137 Hz mit glottalem Tilt und zwei Hüllbergen
 * (1040 Hz, 2500 Hz) - also "Anregung + Formant" im Sinne des LPC-Modells.
 * Gemessen wird der energiegewichtete Spektralschwerpunkt 400..2600 Hz.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#define PF_SR    ( 48000 )
#define PF_BLOCK ( 256 )
#define PF_N     ( 3 * PF_SR )
#define PF_PI    ( 3.14159265358979323846 )

#define PF_SEMITONES ( 7.0 )
#define PF_F0        ( 137.0 )
#define PF_FORMANT   ( 1040.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * PF_PI * hz / (double)PF_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PF_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static double centroid(const float* x, int from, int len)
{
    double num = 0.0, den = 0.0, hz;
    for (hz = 400.0; hz <= 2600.0; hz += 50.0) {
        const double a = goertzel(x, from, len, hz);
        num += hz * a * a;
        den += a * a;
    }
    return (den > 1e-12) ? num / den : 0.0;
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; ++i)
        s += (double)x[i] * x[i];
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

/* Synthetische Stimme: Harmonische von 137 Hz, Huelle mit Bergen. */
static void make_voice(float* dst, int n)
{
    int i, k;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / PF_SR;
        double v = 0.0;
        for (k = 1; k <= 24; ++k) {
            const double fk = PF_F0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - PF_FORMANT) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 500.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * PF_PI * fk * t);
        }
        dst[i] = (float)(0.25 * v);
    }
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

/* Rendert die Instanz mit PSOLA-Motor und gegebenem Formant-Modus. */
static void render_case(const float* in, float* out, int formantMode,
                        int guard)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]   = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]   = 1.0f;          /* PSOLA */
    b.value[PL_PARAM_PITCH_SEMITONES] = (float)PF_SEMITONES;
    b.value[PL_PARAM_DRY_WET]        = 100.0f;

    pl_instance_prepare(s, PF_SR, PF_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);
    pl_instance_set_formant_mode(s, formantMode);

    memset(out, 0, (size_t)PF_N * sizeof(float));
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos < PF_N; pos += PF_BLOCK) {
        const int len = (PF_N - pos < PF_BLOCK) ? (PF_N - pos) : PF_BLOCK;
        const float* pin[2];
        float* pout[2];
        pin[0] = in + pos;  pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        if (guard) pl_rt_guard_enter("wp61 formant");
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        if (guard) pl_rt_guard_exit();
        pl_instance_service(s);
    }
    pl_instance_destroy(&s);
}

int main(void)
{
    static float in[PF_N];
    static float out[PF_N];
    double cDry, cIgnore, cPreserve;
    const int from = PF_SR;
    const int len  = 8192;

    make_voice(in, PF_N);

    printf("PitchLab WP-61 - Formant-Erhalt im PSOLA-Motor (SR %d)\n\n",
           PF_SR);

    cDry = centroid(in, from, len);
    printf("  F1 Trocken: Schwerpunkt = %.0f Hz\n", cDry);
    report("F1", cDry > 900.0 && cDry < 1300.0,
           "Trockensignal hat den Formantschwerpunkt bei ~1090 Hz");

    render_case(in, out, 0, 0);          /* IGNORE */
    cIgnore = centroid(out, from, len);
    printf("  F2 IGNORE  (+7 HT): Schwerpunkt = %.0f Hz, RMS=%.4f\n",
           cIgnore, rms_of(out, from, PF_N));
    report("F2", cIgnore > cDry + 200.0 && all_finite(out, PF_N),
           "ohne Formant-Stufe wandert der Schwerpunkt nach oben");
    {
        const double rmsIgnore = rms_of(out, from, PF_N);

        render_case(in, out, 1, 1);      /* PRESERVE */
        cPreserve = centroid(out, from, len);
        printf("  F3 PRESERVE(+7 HT): Schwerpunkt = %.0f Hz (Soll ~%.0f), "
               "RMS=%.4f\n", cPreserve, cDry, rms_of(out, from, PF_N));
        report("F3", fabs(cPreserve - cDry) < 150.0 && all_finite(out, PF_N),
               "mit LPC-Kette bleibt der Formant beim Trockenwert");

        /* Pegelgleichheit: Die Kette ist pegelneutral (Regelung im Modul),
         * damit der A/B-Vergleich nicht durch Lautheit verfaelscht wird. */
        {
            const double rp = rms_of(out, from, PF_N);
            printf("  F4 Pegel: preserve/ignore = %.2f\n",
                   (rmsIgnore > 1e-9) ? rp / rmsIgnore : 0.0);
            report("F4", rp > 0.0005
                         && rmsIgnore > 1e-9
                         && rp >= 0.7 * rmsIgnore,
                   "Ausgang hoerbar und etwa gleich laut wie ohne Formant-Stufe");
        }
    }

    report("F5", pl_rt_guard_violation_count() == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    printf("\n  Schwerpunkt: trocken %.0f, ignore %.0f, preserve %.0f Hz\n",
           cDry, cIgnore, cPreserve);
    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
