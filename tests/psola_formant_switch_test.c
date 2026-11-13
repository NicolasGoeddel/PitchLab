/*
 * PitchLab - WP-48: Dauerhafter Regressionstest fuer den Formant-Umschalter
 *
 * Beim Umschalten der Formant-Stufe im PSOLA-Motor (IGNORE -> PRESERVE mitten
 * im Lauf) darf kein Klick und kein Pegel-Loch hoerbar werden. Der Fix blendet
 * den Ausgang ueber 20 ms zwischen Direktpfad und LPC-Pfad und gibt der LPC-
 * Kette 200 ms Vorlauf, bevor sie eingeblendet wird. Dieser Test friert diese
 * Eigenschaft ein.
 *
 * Geprueft werden drei Groessen an EINEM Lauf (das haelt die Laufzeit klein):
 *   S1 Klick: max|dx| im Umschaltfenster / max|dx| eingeschwungen  <= 3x
 *   S2 Loch:  min 10-ms-RMS nach dem Umschalten gegen Vorpegel      >= -5 dB
 *   S3 Pegel: Differenz End-PRESERVE gegen Vor-IGNORE               <= 6 dB
 *
 * Ist-Werte mit dem Fix: Ratio ca. 1,5x, Loch ca. -2,4 dB, Pegel ca. -1,1 dB.
 * Die Schwellen haben bewusst Luft zum Ist-Wert. Sie duerfen NICHT an ein
 * Messergebnis angepasst werden.
 *
 * Signal: Saegezahn-Summensatz, F0 110 Hz, konstante Huellberge (Anregung +
 * Formant), +7 Halbtoene, 48 kHz, Block 128. Deterministisch, kein Zufall,
 * keine Datei, keine Uhrzeit. Reines C11, keine JUCE-Includes (Schichtregel).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_formant.h"

#define SW_SR        ( 48000 )
#define SW_BLOCK     ( 128 )
#define SW_N         ( 3 * SW_SR )        /* 3 s Gesamtlauf */
#define SW_SWITCH    ( SW_SR * 3 / 2 )    /* Umschalten bei 1,5 s */
#define SW_PI        ( 3.14159265358979323846 )
#define SW_SEMIS     ( 7.0 )
#define SW_F0        ( 110.0 )
#define SW_WIN       ( SW_SR / 100 )      /* 10-ms-Fenster */

/* Schwellen (vom Nutzer vorgegeben, NICHT tunen). */
#define SW_CLICK_MAX_RATIO   ( 3.0 )
#define SW_DIP_MIN_DB        ( -5.0 )
#define SW_LEVEL_MAX_DELTA   ( 6.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

/* Saegezahn-Summensatz mit glottalem Tilt und Huellbergen (wie Vorlage). */
static void make_input(float* dst, int n)
{
    int i, k;
    double peak = 0.0;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / (double)SW_SR;
        double v = 0.0;
        for (k = 1; k <= 30; ++k) {
            const double fk = SW_F0 * (double)k;
            double amp = 1.0 / (1.0 + pow((fk - 700.0) / 120.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 1200.0) / 150.0, 2.0));
            amp *= 1.0 / (1.0 + pow((fk - 2500.0) / 400.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * SW_PI * fk * t);
        }
        dst[i] = (float)v;
        if (fabs(v) > peak)
            peak = fabs(v);
    }
    if (peak > 0.0) {
        const double g = 0.25 / peak;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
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

/* Rendert einen Lauf: IGNORE ab Start, PRESERVE ab SW_SWITCH. */
static void render_switch(const float* in, float* out)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;
    int switched = 0;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;              /* PSOLA */
    b.value[PL_PARAM_PITCH_SEMITONES] = (float)SW_SEMIS;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;
    b.value[PL_PARAM_GLIDE_MS]        = 0.0f;

    pl_instance_prepare(s, (double)SW_SR, SW_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);
    pl_instance_set_formant_mode(s, PL_FORMANT_IGNORE);

    memset(out, 0, (size_t)SW_N * sizeof(float));

    for (pos = 0; pos < SW_N; pos += SW_BLOCK) {
        const int len = (SW_N - pos < SW_BLOCK) ? (SW_N - pos) : SW_BLOCK;
        const float* pin[2];
        float* pout[2];

        if (!switched && pos >= SW_SWITCH) {
            pl_instance_set_formant_mode(s, PL_FORMANT_PRESERVE);
            switched = 1;
        }
        pin[0] = in + pos;   pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_instance_service(s);
    }
    pl_instance_destroy(&s);
}

static double rms_window(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

static double db(double x)
{
    return 20.0 * log10(x + 1.0e-12);
}

static double max_step(const float* x, int from, int to)
{
    double best = 0.0;
    int i;
    if (from < 1)
        from = 1;
    for (i = from; i < to; ++i) {
        const double d = fabs((double)x[i] - (double)x[i - 1]);
        if (d > best)
            best = d;
    }
    return best;
}

/* Min 10-ms-RMS im Fenster [from, to) relativ zum Vorpegel (Loch). */
static double dip_db(const float* out, int from, int to, double preDb)
{
    int p;
    double lo = 1e9;
    for (p = from; p + SW_WIN <= to; p += SW_WIN) {
        const double d = db(rms_window(out, p, p + SW_WIN)) - preDb;
        if (d < lo)
            lo = d;
    }
    return lo;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

int main(void)
{
    static float in[SW_N];
    static float out[SW_N];

    /* Vorpegel: letzte Sekunde vor dem Umschalten (IGNORE eingeschwungen). */
    const int preFrom = SW_SWITCH - SW_SR;
    const int preTo   = SW_SWITCH - 480;
    /* Endpegel: letzte halbe Sekunde nach dem Umschalten (PRESERVE ruhig). */
    const int postFrom = SW_N - SW_SR / 2;
    const int postTo   = SW_N;

    double preDb, postDb, stSettled, stSwitch, ratio, dip, levelDelta;
    char detail[256];

    make_input(in, SW_N);
    render_switch(in, out);

    preDb     = db(rms_window(out, preFrom, preTo));
    postDb    = db(rms_window(out, postFrom, postTo));
    stSettled = max_step(out, postFrom, postTo);
    stSwitch  = max_step(out, SW_SWITCH, SW_SWITCH + 350 * SW_SR / 1000);
    ratio     = (stSettled > 1e-9) ? stSwitch / stSettled : 0.0;
    dip       = dip_db(out, SW_SWITCH, SW_SWITCH + 500 * SW_SR / 1000, preDb);
    levelDelta = postDb - preDb;

    printf("PitchLab WP-48 - Formant-Umschalter (PSOLA, +7 HT, SR %d)\n\n",
           SW_SR);
    printf("  Vorpegel (IGNORE) = %+.2f dB, Endpegel (PRESERVE) = %+.2f dB\n",
           preDb, postDb);
    printf("  max|dx| Umschalten = %.6f, eingeschwungen = %.6f\n",
           stSwitch, stSettled);

    snprintf(detail, sizeof(detail),
             "Klick-Ratio %.2fx (Grenze %.1fx)", ratio, SW_CLICK_MAX_RATIO);
    report("S1", all_finite(out, SW_N) && stSettled > 1e-9
                     && ratio <= SW_CLICK_MAX_RATIO, detail);

    snprintf(detail, sizeof(detail),
             "Pegel-Loch %+.2f dB (Grenze %.1f dB)", dip, SW_DIP_MIN_DB);
    report("S2", dip >= SW_DIP_MIN_DB, detail);

    snprintf(detail, sizeof(detail),
             "End-PRESERVE - Vor-IGNORE = %+.2f dB (Grenze %.1f dB)",
             levelDelta, SW_LEVEL_MAX_DELTA);
    report("S3", fabs(levelDelta) <= SW_LEVEL_MAX_DELTA, detail);

    printf("\n  Messwerte: Ratio=%.2fx  Loch=%+.2f dB  Pegel=%+.2f dB\n",
           ratio, dip, levelDelta);
    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ERGEBNIS: alle Pruefungen gruen"
                         : "ERGEBNIS: FEHLER",
           g_fail);
    return (g_fail == 0) ? 0 : 1;
}
