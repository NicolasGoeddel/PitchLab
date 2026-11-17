/*
 * PitchLab - WP-61/WP-64: Formant-Erhalt im PSOLA-Motor (LPC-Kette)
 *
 * Prueft, dass die LPC-Kette den Formant an seiner Frequenz haelt, waehrend
 * PSOLA ohne diese Stufe ihn mit der Tonhoehe verschiebt.
 *
 * MESSGROESSE: Band-Ratio, nicht Spektralschwerpunkt.
 * Der Zentroid hat sich als untauglich erwiesen (WP-64): Er reagiert auf
 * absolute Pegel und die Lage der Harmonischen, nicht auf die Huellform, und
 * lieferte fuer einen nachweislich formanterhaltenden Ausgang 1789 Hz statt
 * 1096 Hz. Gemessen wird jetzt der Pegel im Formantband (800-1400 Hz) gegen
 * das Hoehenband (1700-2600 Hz) - das ist genau das, was ein Formant tut.
 *
 *   F1 Trockensignal: Berg liegt im Formantband (Ratio > 3 dB).
 *   F2 PSOLA ohne Formant-Stufe: Formant wandert mit, Ratio faellt (< 1 dB).
 *   F3 PSOLA mit LPC-Kette: Ratio wieder > 3 dB (Berg kehrt zurueck).
 *   F4 Pegel preserve/ignore ausgeglichen (>= 0.7).
 *   F5 RT-Guard: 0 Allokationen/Locks.
 *   F6 Faktor 2.0: Pegel kein Einbruch (Bandwidth Expansion).
 *   F7 Faktor 2.0: kein Grollen unter 80 Hz (Hochpass).
 *
 * Testsignal: Harmonische von 137 Hz mit glottalem Tilt und Huellbergen bei
 * 1040 Hz und 2500 Hz - "Anregung + Formant" im Sinne des LPC-Modells.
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

/* Baender fuer das Formantmass. */
#define PF_BAND_LO   ( 800.0 )
#define PF_BAND_HI   ( 1400.0 )
#define PF_HIGH_LO   ( 1700.0 )
#define PF_HIGH_HI   ( 2600.0 )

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

/* Pegelmaximum in einem Band, in dB. */
static double band_peak_db(const float* x, int from, int len,
                           double lo, double hi)
{
    double best = -200.0, hz;
    for (hz = lo; hz <= hi; hz += 25.0) {
        const double a = goertzel(x, from, len, hz);
        const double db = 20.0 * log10(a + 1.0e-12);
        if (db > best)
            best = db;
    }
    return best;
}

/* Formantmass in dB: Berg im Formantband gegen das Hoehenband. */
static double formant_ratio(const float* x, int from, int len)
{
    return band_peak_db(x, from, len, PF_BAND_LO, PF_BAND_HI)
         - band_peak_db(x, from, len, PF_HIGH_LO, PF_HIGH_HI);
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

/* Energieanteil unter 80 Hz an der Gesamtenergie (Grollen). */
static double low_share(const float* x, int from, int len)
{
    double low = 0.0, total = 0.0, hz;
    int i;
    for (i = from; i < from + len; ++i)
        total += (double)x[i] * (double)x[i];
    if (total <= 1e-12)
        return 0.0;
    for (hz = 20.0; hz <= 80.0; hz += 10.0) {
        const double a = goertzel(x, from, len, hz);
        low += a * a;
    }
    return low / (total / (double)len);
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
                        double semitones, int guard)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;          /* PSOLA */
    b.value[PL_PARAM_PITCH_SEMITONES] = (float)semitones;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;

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
    double rDry, rIgnore, rPreserve;
    const int from = PF_SR;
    const int len  = 8192;

    make_voice(in, PF_N);

    printf("PitchLab WP-61 - Formant-Erhalt (Band-Ratio, SR %d)\n\n", PF_SR);

    rDry = formant_ratio(in, from, len);
    printf("  F1 Trocken: Formantband - Hoehenband = %+.1f dB\n", rDry);
    report("F1", rDry > 3.0 && all_finite(in, PF_N),
           "Trockensignal hat seinen Berg im Formantband");

    render_case(in, out, 0, PF_SEMITONES, 0);          /* IGNORE */
    rIgnore = formant_ratio(out, from, len);
    printf("  F2 IGNORE  (+7 HT): Ratio = %+.1f dB, RMS=%.4f\n",
           rIgnore, rms_of(out, from, PF_N));
    report("F2", rIgnore < 1.0 && all_finite(out, PF_N),
           "ohne Formant-Stufe wandert der Berg nach oben (Ratio < 1 dB)");

    {
        const double rmsIgnore = rms_of(out, from, PF_N);

        render_case(in, out, 1, PF_SEMITONES, 1);      /* PRESERVE */
        rPreserve = formant_ratio(out, from, len);
        printf("  F3 PRESERVE(+7 HT): Ratio = %+.1f dB, RMS=%.4f\n",
               rPreserve, rms_of(out, from, PF_N));
        report("F3", rPreserve > 3.0 && all_finite(out, PF_N),
               "mit LPC-Kette kehrt der Berg ins Formantband zurueck");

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

    /* ---- WP-75: "entfernen" (REMOVE) im PSOLA-Pfad ----
     * Whitening + Motor, aber ohne Forward-Filter: die Formantpraegung
     * verschwindet, der Ausgang bleibt endlich und hoerbar. */
    {
        double rRemove;

        render_case(in, out, 2, PF_SEMITONES, 1);      /* REMOVE */
        rRemove = formant_ratio(out, from, len);
        printf("  F8 REMOVE  (+7 HT): Ratio = %+.1f dB, RMS=%.4f\n",
               rRemove, rms_of(out, from, PF_N));
        report("F8", all_finite(out, PF_N)
                     && rms_of(out, from, PF_N) > 0.0005
                     && rRemove < rPreserve,
               "entfernen: endlich, hoerbar, Berg schwaecher als bei preserve");
    }

    /* ---- Faktor 2.0 (Up-Pitch, Nutzerbefund) ---- */
    {
        double rmsI2, rmsP2, lowP2, lowI2;

        render_case(in, out, 0, 12.0, 0);              /* IGNORE, f = 2 */
        rmsI2 = rms_of(out, from, PF_N);
        lowI2 = low_share(out, from, len);
        printf("  F6 IGNORE  (+12 HT, f=2): RMS=%.4f, Anteil <80 Hz=%.4f\n",
               rmsI2, lowI2);

        render_case(in, out, 1, 12.0, 0);              /* PRESERVE, f = 2 */
        rmsP2 = rms_of(out, from, PF_N);
        lowP2 = low_share(out, from, len);
        printf("  F6 PRESERVE(+12 HT, f=2): RMS=%.4f, Anteil <80 Hz=%.4f\n",
               rmsP2, lowP2);
        printf("     Pegel preserve/ignore = %.2f\n",
               (rmsI2 > 1e-9) ? rmsP2 / rmsI2 : 0.0);
        report("F6", rmsI2 > 1e-9 && rmsP2 >= 0.7 * rmsI2
                     && all_finite(out, PF_N),
               "bei Faktor 2 kein Pegelabfall (Bandwidth Expansion)");
        report("F7", lowP2 <= lowI2 * 1.2 + 0.01,
               "kein Grollen unter 80 Hz (Hochpass hinter De-Emphasis)");
    }

    report("F5", pl_rt_guard_violation_count() == 0,
           "process(): 0 Allokationen/Locks in der geschuetzten Region");

    printf("\n  Band-Ratio: trocken %+.1f, ignore %+.1f, preserve %+.1f dB\n",
           rDry, rIgnore, rPreserve);
    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
