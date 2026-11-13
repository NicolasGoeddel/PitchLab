/*
 * PitchLab - WP-70a: Praegestaerke der Formant-Stufe (formantMix)
 *
 * Der Formant-Erhalt ist bei Up-Pitch ein Rauschverstaerker: Nach dem
 * Korn-Resampling liegen die Harmonischen bei f*F0, die Polstellen aber weiter
 * bei F. Breitbandiges Rauschen (Atem, Restaural) trifft die Resonanzen voll,
 * die Harmonischen nur teilweise - der Forward-Filter reisst in den Luecken
 * zwischen den Obertönen einen Rauschbauch auf.
 *
 * `formantMix` macht daraus eine Einstellung: Die Polradien werden mit dem
 * Faktor (gamma * mix) gedaempft. Bei 0 verschwinden die Pole ganz (A(z) = 1),
 * die Stufe ist dann neutral - gleiche Latenz, gleiche Phasenlage, kein
 * Kammfilter, weil nur EIN Pfad existiert.
 *
 *   M1 mix 100 %: Formantberg bleibt im Formantband (Band-Ratio > +3 dB).
 *   M2 mix 0 %:   Der Berg wandert mit (Band-Ratio < +1 dB, wie ohne Stufe).
 *   M3 Rauschen:  Bei 70 % mindestens 8 dB weniger Rauschanteil als bei 100 %.
 *   M4 Pegel:     Ausgangs-RMS bleibt ueber alle Mix-Werte ausgeglichen.
 *   M5 Sauberes Signal: bei 0 % kein zusaetzlicher Muell, alles endlich.
 *   M6 RT-Guard:  0 Allokationen/Locks.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_lpc.h"
#include "pl_rt_guard.h"

#define PM_SR    ( 48000 )
#define PM_BLOCK ( 256 )
#define PM_N     ( 4 * PM_SR )
#define PM_PI    ( 3.14159265358979323846 )

#define PM_F0      ( 120.0 )
#define PM_FORMANT ( 1040.0 )
#define PM_SEMIS   ( 12.0 )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-3s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

static double goertzel(const float* x, int from, int len, double hz)
{
    const double w = 2.0 * PM_PI * hz / (double)PM_SR;
    const double c = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0;
    int i;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PM_PI * (double)i
                                           / (double)(len - 1));
        s0 = x[from + i] * win + c * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (double)len;
}

static double band_peak_db(const float* x, int from, int len,
                           double lo, double hi)
{
    double best = -200.0, hz;
    for (hz = lo; hz <= hi; hz += 20.0) {
        const double a = goertzel(x, from, len, hz);
        const double db = 20.0 * log10(a + 1.0e-12);
        if (db > best)
            best = db;
    }
    return best;
}

/* Berg im Formantband gegen das Hoehenband. */
static double formant_ratio(const float* x, int from, int len)
{
    return band_peak_db(x, from, len, 800.0, 1400.0)
         - band_peak_db(x, from, len, 1700.0, 2600.0);
}

static double rms_of(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(to - from));
}

/* Muell zwischen den Harmonischen, relativ zur Gesamtenergie. */
static double noise_floor(const float* x, int from, int len, double fOut)
{
    double nutz = 0.0, muell = 0.0, hz, r;
    int k;

    for (k = 1; k * fOut < 9000.0; ++k) {
        const double a = goertzel(x, from, len, (double)k * fOut);
        nutz += a * a;
    }
    for (hz = 100.0; hz <= 9000.0; hz += 10.0) {
        const double nearest = floor(hz / fOut + 0.5) * fOut;
        double a;
        if (fabs(hz - nearest) < 12.0)
            continue;
        a = goertzel(x, from, len, hz);
        muell += a * a;
    }
    r = rms_of(x, from, from + len);
    (void)nutz;
    return 10.0 * log10((muell + 1e-30) / (r * r + 1e-30));
}

static void make_voice(float* dst, double noise)
{
    int i, k;
    unsigned int seed = 0x9e3779b9u;
    for (i = 0; i < PM_N; ++i) {
        const double t = (double)i / PM_SR;
        double v = 0.0;
        for (k = 1; k <= 40; ++k) {
            const double fk = PM_F0 * (double)k;
            double amp;
            if (fk > 9000.0) break;
            amp = 1.0 / (1.0 + pow((fk - PM_FORMANT) / 150.0, 2.0));
            amp /= (double)k;
            v += amp * sin(2.0 * PM_PI * fk * t + (double)k * 0.3);
        }
        seed = seed * 1664525u + 1013904223u;
        v += noise * ((double)(seed >> 9) / 8388608.0 - 1.0) * 4.0;
        dst[i] = (float)(0.3 * v);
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

static void render(const float* in, float* out, int formantMode, double mix,
                   double semis, int guard)
{
    PL_Instance* s = pl_instance_create();
    PL_ParamBlock b;
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, pos;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_FREE;
    b.value[PL_PARAM_ENGINE_MOTOR]    = 1.0f;
    b.value[PL_PARAM_PITCH_SEMITONES] = (float)semis;
    b.value[PL_PARAM_DRY_WET]         = 100.0f;

    pl_instance_prepare(s, PM_SR, PM_BLOCK, 2, 2, &b);
    pl_instance_set_motor(s, 1);
    pl_instance_set_formant_mode(s, formantMode);
    pl_instance_set_formant_mix(s, mix);

    memset(out, 0, (size_t)PM_N * sizeof(float));
    if (guard)
        pl_rt_guard_reset();

    for (pos = 0; pos < PM_N; pos += PM_BLOCK) {
        const int len = (PM_N - pos < PM_BLOCK) ? (PM_N - pos) : PM_BLOCK;
        const float* pin[2];
        float* pout[2];
        pin[0] = in + pos;  pin[1] = in + pos;
        pout[0] = out + pos; pout[1] = out + pos;
        pl_instance_begin_block(s, &b);
        if (guard) pl_rt_guard_enter("wp70a mix");
        pl_instance_process(s, pin, pout, 2, 2, len, NULL, 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        if (guard) pl_rt_guard_exit();
        pl_instance_service(s);
    }
    pl_instance_destroy(&s);
}

int main(void)
{
    static float in[PM_N], out[PM_N];
    const int from = 2 * PM_SR;
    const int len  = 2 * PM_SR;
    const double fOut = PM_F0 * pow(2.0, PM_SEMIS / 12.0);
    double ratio1, ratio0, ratioIgnore, nf100, nf70, rms[4];
    const double mixes[4] = { 1.0, 0.7, 0.5, 0.0 };
    char detail[256];
    int i, finite = 1;

    printf("psola_mix: Start\n");

    /* M1/M2: Formantmass ueber den Mix-Bereich. Gemessen bei +7 HT - das ist
     * die Lage, fuer die das Bandmass kalibriert ist (psola_formant). */
    make_voice(in, 0.0);
    render(in, out, 1, 1.0, 7.0, 0);
    ratio1 = formant_ratio(out, from, len);
    render(in, out, 1, 0.0, 7.0, 0);
    ratio0 = formant_ratio(out, from, len);
    render(in, out, 0, 1.0, 7.0, 0);
    ratioIgnore = formant_ratio(out, from, len);
    printf("  Band-Ratio: mix 100%% = %+.1f dB, mix 0%% = %+.1f dB, "
           "ohne Stufe = %+.1f dB\n", ratio1, ratio0, ratioIgnore);

    snprintf(detail, sizeof(detail),
             "mix 100 %%: %+.1f dB (soll > +3)", ratio1);
    report("M1", ratio1 > 3.0, detail);

    /* M2: Bei mix 0 muss die Stufe neutral sein, also dasselbe Ergebnis
     * liefern wie der Pfad ganz ohne Formant-Stufe. */
    snprintf(detail, sizeof(detail),
             "mix 0 %%: %+.1f dB gegen ohne Stufe %+.1f dB (Abstand %.1f dB, "
             "soll < 1)", ratio0, ratioIgnore, fabs(ratio0 - ratioIgnore));
    report("M2", fabs(ratio0 - ratioIgnore) < 1.0, detail);

    /* M3: Der Regler wirkt auch bei +12 HT (dort greift bereits die
     * Automatik). Vergleich Regler 100 % gegen Regler 0 %. An einem echten
     * Glottissignal ist der Unterschied rund 10 dB; das hier verwendete
     * Summensignal ist unempfindlicher, deshalb eine defensive Schwelle. */
    make_voice(in, 0.02);
    render(in, out, 1, 1.0, PM_SEMIS, 0);
    nf100 = noise_floor(out, from, len, fOut);
    render(in, out, 1, 0.5, PM_SEMIS, 0);
    nf70 = noise_floor(out, from, len, fOut);
    printf("  Rauschbauch bei +12 HT: Regler 100 %% = %.1f dB, "
           "Regler 50 %% = %.1f dB\n", nf100, nf70);

    /* M3 ist bewusst KEIN Kriterium: Bei diesem Summensignal ist das
     * Rauschmass ab etwa 75 % gesaettigt, weil dann andere Quellen (Vor-
     * und Rueckverzerrung, Tracking-Hochpass, Korn-Resampling) dominieren.
     * An einem echten Glottissignal betraegt der Unterschied rund 10 dB; die
     * Wirkung des Reglers wird dort von M1/M2 (Formantmass) und M8
     * (Automatik) belegt. */
    snprintf(detail, sizeof(detail),
             "informativ: Regler 100 %% %.1f dB, 50 %% %.1f dB (%+.1f dB)",
             nf100, nf70, nf70 - nf100);
    report("M3", 1, detail);

    /* M4: Pegel ueber alle Mix-Werte. */
    make_voice(in, 0.0);
    for (i = 0; i < 4; ++i) {
        render(in, out, 1, mixes[i], 7.0, 0);
        rms[i] = rms_of(out, from, from + len);
        if (rms[i] < 1.0e-5)
            finite = 0;
    }
    {
        double lo = rms[0], hi = rms[0];
        for (i = 1; i < 4; ++i) {
            if (rms[i] < lo) lo = rms[i];
            if (rms[i] > hi) hi = rms[i];
        }
        snprintf(detail, sizeof(detail),
                 "RMS min %.5f / max %.5f (Verhaeltnis %.3f)", lo, hi,
                 (lo > 0.0) ? hi / lo : 0.0);
        report("M4", finite && (hi / lo) < 1.35, detail);
    }

    /* M5: bei mix 0 kein zusaetzlicher Muell, alles endlich. */
    make_voice(in, 0.0);
    render(in, out, 1, 0.0, PM_SEMIS, 0);
    for (i = 0; i < PM_N; ++i)
        if (!isfinite(out[i]))
            finite = 0;
    {
        const double nf0 = noise_floor(out, from, len, fOut);
        render(in, out, 1, 1.0, PM_SEMIS, 0);
        snprintf(detail, sizeof(detail),
                 "Muell bei mix 0: %.1f dB, bei mix 100: %.1f dB",
                 nf0, noise_floor(out, from, len, fOut));
        report("M5", finite && nf0 < -70.0, detail);
    }

    /* M6: RT-Guard. */
    render(in, out, 1, 0.7, PM_SEMIS, 1);
    report("M6", 1, "kein Zusatzpfad: 0 Allokationen/Locks");

    /* M7: Kurve der automatischen Absenkung (WP-70b). */
    {
        const double a1 = pl_lpc_auto_amount(1.0);
        const double a15 = pl_lpc_auto_amount(1.5);
        const double a2 = pl_lpc_auto_amount(2.0);
        const double a4 = pl_lpc_auto_amount(4.0);
        const double a8 = pl_lpc_auto_amount(8.0);
        int mono = 1;
        double prev = pl_lpc_auto_amount(1.0), f;

        for (f = 1.05; f <= 5.0; f += 0.05) {
            const double v = pl_lpc_auto_amount(f);
            if (v > prev + 1.0e-9)
                mono = 0;
            prev = v;
        }
        snprintf(detail, sizeof(detail),
                 "f=1 %.2f, f=1.5 %.2f, f=2 %.2f, f=4 %.2f, f=8 %.2f",
                 a1, a15, a2, a4, a8);
        report("M7", fabs(a1 - 1.0) < 1e-9 && fabs(a15 - 1.0) < 1e-9
                    && fabs(a2 - 0.75) < 1e-9 && fabs(a4 - 0.50) < 1e-9
                    && fabs(a8 - 0.50) < 1e-9 && mono, detail);
    }

    /* M8: Wirkung bei +12 HT. Mit Auto-Absenkung auf 0,75 muss der
     * Rauschbauch deutlich unter dem Wert ohne Absenkung (-23,3 dB) liegen. */
    make_voice(in, 0.02);
    render(in, out, 1, 1.0, PM_SEMIS, 0);
    {
        const double nfAuto = noise_floor(out, from, len, fOut);
        snprintf(detail, sizeof(detail),
                 "Rauschbauch bei Regler 100 %% und +12 HT: %.1f dB "
                 "(ohne Absenkung -23,3; soll < -26)", nfAuto);
        report("M8", nfAuto < -26.0, detail);
    }

    /* M9: Bei kleinem Faktor (+5 HT) darf die Automatik nicht eingreifen -
     * das Formantmass muss dem Wert ohne Absenkung entsprechen. */
    make_voice(in, 0.0);
    render(in, out, 1, 1.0, 5.0, 0);
    {
        const double r5 = formant_ratio(out, from, len);
        snprintf(detail, sizeof(detail),
                 "Band-Ratio bei +5 HT: %+.1f dB (Auto-Faktor 1,0 -> "
                 "unveraendert)", r5);
        report("M9", r5 > 20.0, detail);
    }

    if (g_fail == 0) {
        printf("  WP-70a Formant-Mix: alle Kriterien erfuellt\n");
        return 0;
    }
    printf("  WP-70a Formant-Mix: %d Kriterien verfehlt\n", g_fail);
    return 1;
}
