/*
 * PitchLab - Quellmodus REFERENCE (Input 2), Tests X1..X8
 *
 * Headless, ohne JUCE. Nutzt zwei unabhaengige Detektoren, den
 * Referenz-Tracker (pl_reference_track), den FactorResolver und die
 * bestehende Engine (pl_dsp) zur Ausgangsfrequenz-/Pegelmessung.
 *
 *   X1 Modus wirkt         input_1=220 Hz, input_2=110 Hz -> Ausgang 110 Hz
 *   X2 Kein Stummschalten  REFERENCE ohne MIDI -> Ausgang hoerbar (RMS > -40 dBFS)
 *   X3 Verlustverhalten    input_2 mitten im Ton still -> Faktor halten, kein Klick
 *   X4 Nie eine Referenz   input_2 dauerhaft still -> Faktor 1.0, Ausgang hoerbar
 *   X5 Bass-Bereich        41,2 / 55 / 82,4 Hz erkannt (+-10 cents) und angewandt
 *   X6 MIDI ignoriert      gehaltene MIDI-Note aendert den Referenzfaktor nicht
 *   X7 State-Migration     alte States -> neue pitchSource/pitchReference-Indizes
 *   X8 UI-Zustand          pitchReference nur in MIDI_MONO/MIDI_POLY wirksam
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_reference_track.h"
#include "pl_factor_resolver.h"
#include "sparta_pitch_shift.h"

#define SR       ( 48000 )
#define BLK      ( 256 )
#define PI_D     ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

static double cents_between(double a, double b)
{
    if (a <= 0.0 || b <= 0.0)
        return 9999.0;
    return 1200.0 * log(a / b) / log(2.0);
}

/* ------------------------------------------------------------------ */
/* Signal / Rig-Hilfen                                                */
/* ------------------------------------------------------------------ */
typedef struct { double ph; double t; } Osc;

static void osc_reset(Osc* o) { o->ph = 0.0; o->t = 0.0; }

static void osc_gen(Osc* o, float* buf, int n, double f, double amp)
{
    int i;
    for (i = 0; i < n; i++) {
        o->ph += 2.0 * PI_D * f / (double)SR;
        if (o->ph > 2.0 * PI_D)
            o->ph -= 2.0 * PI_D;
        buf[i] = (float)(amp * sin(o->ph));
        o->t += 1.0 / (double)SR;
    }
}

typedef struct {
    PL_PitchDetector*  main;
    PL_PitchDetector*  ref;
    PL_ReferenceTrack* track;
    PL_FactorResolver* resolver;
} Rig;

static void rig_init(Rig* g, int source)
{
    g->main     = pl_pitch_detect_create();
    g->ref      = pl_pitch_detect_create();
    g->track    = pl_reference_track_create();
    g->resolver = pl_factor_resolver_create();

    pl_pitch_detect_prepare(g->main, (double)SR);
    pl_pitch_detect_prepare(g->ref,  (double)SR);
    pl_pitch_detect_setA4(g->main, 440.0f);
    pl_pitch_detect_setA4(g->ref,  440.0f);
    pl_pitch_detect_setConfidenceGate(g->main, 0.7f);
    pl_pitch_detect_setConfidenceGate(g->ref,  0.7f);
    pl_pitch_detect_setThreshold(g->main, 0.15f);
    pl_pitch_detect_setThreshold(g->ref,  0.15f);

    pl_reference_track_prepare(g->track, (double)SR);
    pl_factor_resolver_setSource(g->resolver, source);
}

static void rig_free(Rig* g)
{
    pl_pitch_detect_destroy(&g->main);
    pl_pitch_detect_destroy(&g->ref);
    pl_reference_track_destroy(&g->track);
    pl_factor_resolver_destroy(&g->resolver);
}

/* Verarbeitet einen Block beider Signale und aktualisiert den Resolver. */
static void rig_process(Rig* g, const float* mainSig, const float* refSig, int n)
{
    const PL_PitchResult* mr;
    const PL_PitchResult* rr;

    pl_reference_track_update_activity(g->track, refSig, n);
    pl_pitch_detect_process(g->main, mainSig, n, NULL, NULL);
    pl_pitch_detect_process(g->ref,  refSig,  n, NULL, NULL);

    mr = pl_pitch_detect_last(g->main);
    rr = pl_pitch_detect_last(g->ref);
    pl_reference_track_set_f0(g->track, mr->f0Fast, mr->voiced,
                              rr->f0Fast, rr->voiced);
    pl_factor_resolver_setReferenceFactor(g->resolver,
        pl_reference_track_get_factor(g->track),
        pl_reference_track_factor_ever_valid(g->track));
}

/* Misst die Ausgangsfrequenz der Engine (Interpolation der Nulldurchgaenge). */
static double measure_output_freq(double inFreq, float factor)
{
    void* h = NULL;
    double ph = 0.0, prev = 0.0;
    double firstT = -1.0, lastT = -1.0, freq = 0.0;
    long long total = (long long)(2.5 * (double)SR);
    long long mStart = (long long)(0.8 * (double)SR);
    long long s = 0;
    int count = 0;
    float in[128], out[128];
    int i;

    sparta_pitchShift_create(&h, 1, 2048, 4, (float)SR);
    sparta_pitchShift_setSmoothingTimeSec(h, 0.05);
    sparta_pitchShift_resetFactor(h, factor);

    while (s < total) {
        int n = (total - s < 128) ? (int)(total - s) : 128;
        for (i = 0; i < n; i++) {
            ph += 2.0 * PI_D * inFreq / (double)SR;
            if (ph > 2.0 * PI_D)
                ph -= 2.0 * PI_D;
            in[i] = (float)(0.5 * sin(ph));
        }
        sparta_pitchShift_apply(h, factor, n, in, out);
        for (i = 0; i < n; i++) {
            long long idx = s + i;
            double cur = (double)out[i];
            if (idx >= mStart) {
                if (prev < 0.0 && cur >= 0.0) {
                    double frac = (-prev) / (cur - prev);
                    double tt = ((double)(idx - 1) + frac) / (double)SR;
                    if (firstT < 0.0)
                        firstT = tt;
                    lastT = tt;
                    count++;
                }
            }
            prev = cur;
        }
        s += n;
    }
    sparta_pitchShift_destroy(&h);

    if (count > 2 && lastT > firstT)
        freq = (double)(count - 1) / (lastT - firstT);
    return freq;
}

/* RMS des Ausgangs (skippt die Einschwingzeit). */
static double measure_output_rms(double inFreq, float factor)
{
    void* h = NULL;
    double ph = 0.0, sum = 0.0;
    long long total = (long long)(1.5 * (double)SR);
    long long s0 = (long long)(0.5 * (double)SR);
    long long s = 0, cnt = 0;
    float in[128], out[128];
    int i;

    sparta_pitchShift_create(&h, 1, 2048, 4, (float)SR);
    sparta_pitchShift_setSmoothingTimeSec(h, 0.05);
    sparta_pitchShift_resetFactor(h, factor);

    while (s < total) {
        int n = (total - s < 128) ? (int)(total - s) : 128;
        for (i = 0; i < n; i++) {
            ph += 2.0 * PI_D * inFreq / (double)SR;
            if (ph > 2.0 * PI_D)
                ph -= 2.0 * PI_D;
            in[i] = (float)(0.5 * sin(ph));
        }
        sparta_pitchShift_apply(h, factor, n, in, out);
        for (i = 0; i < n; i++) {
            if (s + i >= s0) {
                sum += (double)out[i] * (double)out[i];
                cnt++;
            }
        }
        s += n;
    }
    sparta_pitchShift_destroy(&h);
    return (cnt > 0) ? sqrt(sum / (double)cnt) : 0.0;
}

static void run_rig_const(Rig* g, double fMain, double fRef, double seconds)
{
    long long total = (long long)(seconds * (double)SR);
    long long s = 0;
    float bufM[BLK], bufR[BLK];
    Osc om, orr;

    osc_reset(&om);
    osc_reset(&orr);
    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        osc_gen(&om, bufM, n, fMain, 0.5);
        if (fRef > 0.0)
            osc_gen(&orr, bufR, n, fRef, 0.5);
        else
            memset(bufR, 0, (size_t)n * sizeof(float));
        rig_process(g, bufM, bufR, n);
        s += n;
    }
}

/* ------------------------------------------------------------------ */
/* X1 - Modus wirkt                                                   */
/* ------------------------------------------------------------------ */
static void test_x1(void)
{
    Rig g;
    float factor;
    double outF, err;
    char d[240];

    rig_init(&g, PL_SRC_REFERENCE);
    run_rig_const(&g, 220.0, 110.0, 1.5);

    factor = pl_factor_resolver_getTargetFactor(g.resolver);
    outF = measure_output_freq(220.0, factor);
    err  = cents_between(outF, 110.0);

    snprintf(d, sizeof(d), "factor=%.4f (Soll 0.5000), Ausgang=%.2f Hz, Fehler=%.2f cents (Soll <5)",
             (double)factor, outF, err);
    check(fabs((double)factor - 0.5) < 0.005 && fabs(err) < 5.0,
          "X1 Modus REFERENCE wirkt (220/110 -> 110 Hz)", d);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* X2 - Kein Stummschalten                                            */
/* ------------------------------------------------------------------ */
static void test_x2(void)
{
    Rig g;
    float factor;
    double rms, dB;
    char d[220];

    rig_init(&g, PL_SRC_REFERENCE);
    run_rig_const(&g, 220.0, 110.0, 1.0);

    factor = pl_factor_resolver_getTargetFactor(g.resolver);
    rms = measure_output_rms(220.0, factor);
    dB  = 20.0 * log10(rms + 1e-12);

    snprintf(d, sizeof(d), "RMS=%.1f dBFS ohne MIDI-Note (Soll > -40)", dB);
    check(dB > -40.0, "X2 REFERENCE bleibt hoerbar (kein Gate)", d);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* X3 - Verlustverhalten                                              */
/* ------------------------------------------------------------------ */
static void test_x3(void)
{
    Rig g;
    long long total, s = 0;
    float bufM[BLK], bufR[BLK];
    Osc om, orr;
    double f0 = 1.0, maxDev = 0.0, maxStep = 0.0, prevLog = 0.0;
    int hadPrev = 0, validAfter = -1;
    long long lossAt = (long long)(1.0 * (double)SR);
    char d[260];

    rig_init(&g, PL_SRC_REFERENCE);
    osc_reset(&om);
    osc_reset(&orr);
    total = (long long)(2.0 * (double)SR);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        double fv, lg, dev;

        osc_gen(&om, bufM, n, 220.0, 0.5);
        if (s < lossAt)
            osc_gen(&orr, bufR, n, 220.0, 0.5);
        else
            memset(bufR, 0, (size_t)n * sizeof(float));
        rig_process(&g, bufM, bufR, n);

        fv = (double)pl_factor_resolver_getTargetFactor(g.resolver);
        if (s < lossAt)
            f0 = fv;

        if (s >= lossAt) {
            dev = fabs(fv - f0);
            if (dev > maxDev) maxDev = dev;
            lg = log(fv) / log(2.0);
            if (hadPrev) {
                double step = fabs(lg - prevLog);
                if (step > maxStep) maxStep = step;
            }
            prevLog = lg;
            hadPrev = 1;
        }
        s += n;
    }

    validAfter = pl_reference_track_factor_valid(g.track);

    snprintf(d, sizeof(d), "Hold-Faktor=%.4f, max|df|=%.5f, max|dlog2|/Block=%.5f, valid=%d",
             f0, maxDev, maxStep, validAfter);
    check(validAfter == 0 && maxDev < 0.01 && maxStep < 0.02,
          "X3 Referenzverlust (Hold, kein Sprung)", d);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* X4 - Nie eine Referenz                                             */
/* ------------------------------------------------------------------ */
static void test_x4(void)
{
    Rig g;
    float factor;
    double rms, dB;
    char d[220];

    rig_init(&g, PL_SRC_REFERENCE);
    run_rig_const(&g, 220.0, 0.0, 1.0);

    factor = pl_factor_resolver_getTargetFactor(g.resolver);
    rms = measure_output_rms(220.0, factor);
    dB  = 20.0 * log10(rms + 1e-12);

    snprintf(d, sizeof(d), "factor=%.4f (Soll 1.0), ever=%d, RMS=%.1f dBFS",
             (double)factor, pl_reference_track_factor_ever_valid(g.track), dB);
    check(fabs((double)factor - 1.0) < 1e-4
          && pl_reference_track_factor_ever_valid(g.track) == 0
          && dB > -40.0,
          "X4 Nie eine Referenz (Faktor 1.0, hoerbar)", d);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* X5 - Bass-Bereich (41,2 / 55 / 82,4 Hz)                            */
/* ------------------------------------------------------------------ */
static void test_x5(void)
{
    static const double bass[3] = { 41.2, 55.0, 82.4 };
    const double fMain = 110.0;   /* haelt den Faktor im Engine-Bereich */
    int k, allOk = 1;
    char d[400];
    size_t pos = 0;

    d[0] = '\0';
    for (k = 0; k < 3; k++) {
        Rig g;
        const PL_PitchResult* rres;
        float factor;
        double detF0, detErr, outF, outErr, ratio;

        rig_init(&g, PL_SRC_REFERENCE);
        run_rig_const(&g, fMain, bass[k], 2.5);

        rres = pl_pitch_detect_last(g.ref);
        detF0  = (rres != NULL) ? (double)rres->f0 : 0.0;
        detErr = cents_between(detF0, bass[k]);
        factor = pl_factor_resolver_getTargetFactor(g.resolver);
        ratio  = bass[k] / fMain;
        outF   = measure_output_freq(fMain, factor);
        outErr = cents_between(outF, bass[k]);

        if (!(fabs(detErr) <= 10.0 && fabs(outErr) <= 10.0
              && fabs((double)factor - ratio) < 0.01))
            allOk = 0;

        pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
                 "%s%.1f Hz: det=%.2f Hz (%+.1f ct), factor=%.4f, out=%.2f Hz (%+.1f ct)",
                 (k ? " | " : ""), bass[k], detF0, detErr,
                 (double)factor, outF, outErr);
        rig_free(&g);
    }

    check(allOk, "X5 Bass-Bereich erkannt und angewandt", d);
}

/* ------------------------------------------------------------------ */
/* X6 - MIDI ignoriert                                                */
/* ------------------------------------------------------------------ */
static void test_x6(void)
{
    Rig g;
    PL_MidiInEvent e;
    float factorWithMidi;
    char d[240];

    rig_init(&g, PL_SRC_REFERENCE);
    run_rig_const(&g, 220.0, 110.0, 1.2);

    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 81;   /* A5 */
    pl_factor_resolver_handleEvent(g.resolver, &e);
    factorWithMidi = pl_factor_resolver_getTargetFactor(g.resolver);

    snprintf(d, sizeof(d), "REFERENCE + gehaltene Note 81 -> Faktor=%.4f (Soll 0.5, MIDI ignoriert)",
             (double)factorWithMidi);
    check(fabs((double)factorWithMidi - 0.5) < 0.01,
          "X6 MIDI wird in REFERENCE ignoriert", d);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* X7 - State-Migration                                               */
/* ------------------------------------------------------------------ */
static void test_x7(void)
{
    int ns, nr, ok = 1;
    char d[400];
    size_t pos = 0;

    d[0] = '\0';
    /* Schema 2: alter State MIDI_MONO(1) + Follow Reference(2) -> REFERENCE. */
    pl_migrate_legacy_state(2, 1, 2, &ns, &nr);
    pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
        "Schema2 1/2 -> src=%d ref=%d (Soll 1/0)", ns, nr);
    if (!(ns == PL_SRC_REFERENCE && nr == PL_REF_SNAP_TO_NOTE)) ok = 0;

    /* Schema 2 FREE(0)+Snap(0) bleibt FREE+Snap. */
    pl_migrate_legacy_state(2, 0, 0, &ns, &nr);
    pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
        " | 0/0 -> %d/%d (Soll 0/0)", ns, nr);
    if (!(ns == PL_SRC_FREE && nr == PL_REF_SNAP_TO_NOTE)) ok = 0;

    /* Schema 2 MIDI_MONO(1)+Follow Input(1) bleibt MIDI_MONO+Follow Input
       (Index nur umnummeriert). */
    pl_migrate_legacy_state(2, 1, 1, &ns, &nr);
    pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
        " | 1/1 -> %d/%d (Soll 2/1)", ns, nr);
    if (!(ns == PL_SRC_MIDI_MONO && nr == PL_REF_FOLLOW_INPUT)) ok = 0;

    /* Schema 2 MIDI_POLY(2)+Fixed A4(3) -> MIDI_POLY+Fixed A4(Index 2). */
    pl_migrate_legacy_state(2, 2, 3, &ns, &nr);
    pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
        " | 2/3 -> %d/%d (Soll 3/2)", ns, nr);
    if (!(ns == PL_SRC_MIDI_POLY && nr == PL_REF_FIXED_A4)) ok = 0;

    /* Altes 3er-Schema: MIDI_POLY(2)+FIXED_A4(2) -> MIDI_POLY+Fixed A4(2). */
    pl_migrate_legacy_state(0, 2, 2, &ns, &nr);
    pos += (size_t)snprintf(d + pos, sizeof(d) - pos,
        " | Schema0 2/2 -> %d/%d (Soll 3/2)", ns, nr);
    if (!(ns == PL_SRC_MIDI_POLY && nr == PL_REF_FIXED_A4)) ok = 0;

    check(ok, "X7 State-Migration", d);
}

/* ------------------------------------------------------------------ */
/* X8 - UI-Zustand (pitchReference wirksam?)                          */
/* ------------------------------------------------------------------ */
static void test_x8(void)
{
    int aFree = pl_pitch_reference_applicable(PL_SRC_FREE);
    int aRef  = pl_pitch_reference_applicable(PL_SRC_REFERENCE);
    int aMono = pl_pitch_reference_applicable(PL_SRC_MIDI_MONO);
    int aPoly = pl_pitch_reference_applicable(PL_SRC_MIDI_POLY);
    char d[240];

    snprintf(d, sizeof(d),
             "FREE=%d REFERENCE=%d MIDI_MONO=%d MIDI_POLY=%d (Soll 0/0/1/1)",
             aFree, aRef, aMono, aPoly);
    check(aFree == 0 && aRef == 0 && aMono == 1 && aPoly == 1,
          "X8 pitchReference nur in MIDI-Modi wirksam", d);
}

int main(void)
{
    printf("PitchLab REFERENCE-Modus-Tests X1..X8 (SR=%d)\n", SR);
    fflush(stdout);

    test_x1();
    test_x2();
    test_x3();
    test_x4();
    test_x5();
    test_x6();
    test_x7();
    test_x8();

    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
