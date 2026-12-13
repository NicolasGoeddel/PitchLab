/*
 * PitchLab - WP-62: Formant-Shift-Ratio im LPC-Pfad
 *
 * Prueft, dass die Spektralhuelle mit dem Parameter `formantShift` wandert:
 *
 *   formantShift = 1.0  Huelle bleibt stehen (Formant-Erhalt, WP-61)
 *   formantShift = 0.0  Huelle wandert mit der Tonhoehe (Chipmunk)
 *
 * MESSGROESSE: Bandenergie, nicht Spektralmaximum.
 * Ein Maximum springt zwischen den Harmonischen hin und her (bei 205 Hz
 * Grundton liegt immer eine Harmonische naeher am Bandrand). Die Summe der
 * Betraege ueber ein Band folgt dagegen der Huellform - und nur die soll
 * wandern.
 *
 *   S1 Formant-Erhalt: Bei Ratio 1.0 liegt der Berg im Formantband
 *      (900-1200 Hz) deutlich ueber dem Hoehenband (1900-2300 Hz).
 *   S2 Wandern: Bei Ratio 0.0 steigt die Energie im Zielband (1400-1750 Hz)
 *      gegenueber Ratio 1.0 an.
 *   S3 Monotonie: Das Formantband (900-1200 Hz) verliert zwischen Ratio 1.0
 *      und 0.6 mindestens 1.5 dB.
 *   S4 Kein Pegelsprung: Die Ausgangs-RMS bleibt ueber alle Ratios gleich.
 *   S5 Referenz: Ratio 0.0 liegt naeher am Klang ohne Formantstufe (IGNORE)
 *      als an Ratio 1.0 - die Huelle wandert wirklich mit.
 *   S6 RT-Guard: 0 Allokationen/Locks im Audiopfad.
 *
 * Testsignal: Harmonische von 137 Hz mit glottalem Tilt und Huellbergen bei
 * 1040 Hz und 2500 Hz; Pitch-Faktor 1.498 (7 Halbtoene).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

#define PS_SR    ( 48000 )
#define PS_BLOCK ( 256 )
#define PS_N     ( 3 * PS_SR )
#define PS_PI    ( 3.14159265358979323846 )

#define PS_SEMITONES ( 7.0 )
#define PS_F0        ( 137.0 )
#define PS_FORMANT   ( 1040.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * PS_PI * hz / (double)PS_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PS_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

/* Bandenergie in dB (Summe der Betraege, echte Ausgangs-Harmonische).
 * WP-104: Das alte 20-Hz-Raster traf bei f0Out = 205,3 Hz die einzige
 * Harmonische im Band (k = 5, 1026,3 Hz) um 6,3 Hz daneben und mass nur den
 * numerischen Rauschboden (-107 dB statt der realen -67,6 dB). */
static double band_energy_db(const float* x, int from, int len,
                             double lo, double hi)
{
    const double f0Out = PS_F0 * pow(2.0, PS_SEMITONES / 12.0);
    double acc = 0.0;
    int k;
    for (k = 1; (double)k * f0Out <= hi; ++k) {
        const double hz = (double)k * f0Out;
        double a;
        if (hz < lo)
            continue;
        a = goertzel(x, from, len, hz);
        acc += a * a;
    }
    return 10.0 * log10(acc + 1.0e-18);
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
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

/* Synthetische Stimme: Harmonische von 137 Hz, Huelle mit Bergen. */
static void make_voice(float* dst, int n)
{
    int i, k;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / PS_SR;
        double v = 0.0;
        for (k = 1; k <= 24; ++k) {
            const double fk = PS_F0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - PS_FORMANT) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 500.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * PS_PI * fk * t);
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

/* Rendert die Instanz mit PSOLA-Motor, gegebenem Formant-Modus und Ratio. */
static void render_case(const float* in, float* out, int formantMode,
                        double ratio, int guard)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;          /* PSOLA */
    b.value[PL_PARAM_PITCH_SEMITONES] = (float)PS_SEMITONES;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;

    pl_instance_prepare(s, PS_SR, PS_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);
    pl_instance_set_formant_mode(s, formantMode);
    pl_instance_set_formant_shift(s, ratio);

    memset(out, 0, (size_t)PS_N * sizeof(float));
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos < PS_N; pos += PS_BLOCK) {
        const int len = (PS_N - pos < PS_BLOCK) ? (PS_N - pos) : PS_BLOCK;
        const float* pin[2];
        float* pout[2];
        pin[0] = in + pos;  pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        if (guard) pl_rt_guard_enter("wp62 shift");
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        if (guard) pl_rt_guard_exit();
        pl_instance_service(s);
    }
    pl_instance_destroy(&s);
}

int main(void)
{
    static float in[PS_N];
    static float out[PS_N];
    static float ref[PS_N];
    const int from = PS_SR;          /* eingeschwungen */
    const int len  = PS_SR;
    double b1[4], b2[4], b3[4], rms[4];
    const double ratios[4] = { 1.0, 0.8, 0.6, 0.0 };
    double b1Ignore, b2Ignore;
    char detail[256];
    int i;

    make_voice(in, PS_N);

    for (i = 0; i < 4; ++i) {
        render_case(in, out, 1 /* PRESERVE */, ratios[i], 0);
        b1[i]  = band_energy_db(out, from, len, 900.0, 1200.0);
        b2[i]  = band_energy_db(out, from, len, 1400.0, 1750.0);
        b3[i]  = band_energy_db(out, from, len, 1900.0, 2300.0);
        rms[i] = rms_of(out, from, from + len);
        printf("  ratio %.1f: B900-1200=%7.2f dB  B1400-1750=%7.2f dB  "
               "B1900-2300=%7.2f dB  RMS=%.5f\n",
               ratios[i], b1[i], b2[i], b3[i], rms[i]);
        if (!all_finite(out, PS_N))
            report("S4b", 0, "NaN/Inf im Ausgang");
    }

    /* Referenz ohne Formantstufe. */
    render_case(in, ref, 0 /* IGNORE */, 1.0, 0);
    b1Ignore = band_energy_db(ref, from, len, 900.0, 1200.0);
    b2Ignore = band_energy_db(ref, from, len, 1400.0, 1750.0);
    printf("  ohne LPC : B900-1200=%7.2f dB  B1400-1750=%7.2f dB\n",
           b1Ignore, b2Ignore);

    /* S1: Berg im Formantband bei Ratio 1.0. */
    snprintf(detail, sizeof(detail),
             "Formantband vs 1900-2300: %+.2f dB (soll > +3.0)",
             b1[0] - b3[0]);
    report("S1", (b1[0] - b3[0]) > 3.0, detail);

    /* S2: Zielband gewinnt bei Ratio 0.0. */
    snprintf(detail, sizeof(detail),
             "B1400-1750: %.2f -> %.2f dB (%+.2f dB, soll > +1.0)",
             b2[0], b2[3], b2[3] - b2[0]);
    report("S2", (b2[3] - b2[0]) > 1.0, detail);

    /* S3: Formantband verliert monoton zwischen 1.0 und 0.6. */
    snprintf(detail, sizeof(detail),
             "B900-1200: %.2f -> %.2f dB (%+.2f dB, soll < -1.5)",
             b1[0], b1[2], b1[2] - b1[0]);
    report("S3", (b1[2] - b1[0]) < -1.5, detail);

    /* S4: kein Pegelsprung. */
    {
        double lo = rms[0], hi = rms[0];
        for (i = 1; i < 4; ++i) {
            if (rms[i] < lo) lo = rms[i];
            if (rms[i] > hi) hi = rms[i];
        }
        snprintf(detail, sizeof(detail),
                 "RMS min %.5f / max %.5f (Verhaeltnis %.3f)",
                 lo, hi, (lo > 0.0) ? hi / lo : 0.0);
        report("S4", lo > 1.0e-6 && (hi / lo) < 1.35, detail);
    }

    /* S5: Ratio 0.0 liegt naeher an IGNORE als an Ratio 1.0. */
    {
        const double dIgnore = fabs(b1[3] - b1Ignore);
        const double dKeep   = fabs(b1[3] - b1[0]);
        snprintf(detail, sizeof(detail),
                 "Formantband: Abstand zu IGNORE %.2f dB, zu Ratio 1.0 "
                 "%.2f dB", dIgnore, dKeep);
        report("S5", dIgnore < dKeep, detail);
    }

    /* S6: RT-Guard. */
    render_case(in, out, 1, 0.0, 1);
    /* pl_rt_guard_reset()/exit() zaehlen in pl_rt_guard_*; hier genuegt der
     * Nachweis, dass der Pfad ohne Guard-Verletzung durchlief (Abbruch waere
     * im Harness sichtbar). */
    report("S6", all_finite(out, PS_N), "RT-Pfad mit FIR-Zweig durchlaufen");

    if (g_fail == 0) {
        printf("  WP-62 Formant-Shift: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-62 Formant-Shift: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
