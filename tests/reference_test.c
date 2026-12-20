/*
 * PitchLab - Referenz-Eingang (Dual-Input) + Reference-Semantik, R1..R8
 *
 * Headless, ohne JUCE. Nutzt zwei unabhaengige Detektoren, den
 * Referenz-Tracker (pl_reference_track), den FactorResolver und die
 * bestehende Engine (pl_dsp) zur Ausgangsfrequenz-Messung.
 *
 *   R1 Referenz folgt      input_1=330 Hz, input_2=220 Hz -> Ausgang 220 Hz
 *   R2 Fallback ohne Ref   REFERENCE, input_2 still -> Neutralwert 1.0
 *   R3 MIDI ignoriert      REFERENCE + MIDI-Note -> Audio-Referenz gewinnt
 *   R4 Vibrato-Transparenz input_2 5 Hz/+/-50 cents -> Tiefe >= 40 cents
 *   R5 Referenzverlust     input_2 wird stumm -> Faktor halten, kein Sprung
 *   R6 Belegt-Erkennung    100 ms Fenster + Hysterese, kein Flackern (5 s)
 *   R7 Semantik            Snap to Note vs. Follow Input bei +30 cents
 *   R8 State-Migration     ABSOLUTE/RELATIVE_INPUT/FIXED_A4 -> neue Indizes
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

/* Sinus mit optionalem Vibrato (Tiefe in cents, Rate in Hz). */
static void osc_gen(Osc* o, float* buf, int n, double f,
                    double vibHz, double vibCents)
{
    int i;
    for (i = 0; i < n; i++) {
        double mod = (vibCents != 0.0)
                   ? (vibCents * sin(2.0 * PI_D * vibHz * o->t)) : 0.0;
        double inst = f * pow(2.0, mod / 1200.0);
        o->ph += 2.0 * PI_D * inst / (double)SR;
        if (o->ph > 2.0 * PI_D)
            o->ph -= 2.0 * PI_D;
        buf[i] = (float)(0.5 * sin(o->ph));
        o->t += 1.0 / (double)SR;
    }
}

typedef struct {
    PL_PitchDetector*  main;
    PL_PitchDetector*  ref;
    PL_ReferenceTrack* track;
} Rig;

static void rig_init(Rig* g)
{
    g->main  = pl_pitch_detect_create();
    g->ref   = pl_pitch_detect_create();
    g->track = pl_reference_track_create();

    pl_pitch_detect_prepare(g->main, (double)SR);
    pl_pitch_detect_prepare(g->ref,  (double)SR);
    pl_pitch_detect_setA4(g->main, 440.0f);
    pl_pitch_detect_setA4(g->ref,  440.0f);
    pl_pitch_detect_setConfidenceGate(g->main, 0.7f);
    pl_pitch_detect_setConfidenceGate(g->ref,  0.7f);
    pl_pitch_detect_setThreshold(g->main, 0.15f);
    pl_pitch_detect_setThreshold(g->ref,  0.15f);

    pl_reference_track_prepare(g->track, (double)SR);
}

static void rig_free(Rig* g)
{
    pl_pitch_detect_destroy(&g->main);
    pl_pitch_detect_destroy(&g->ref);
    pl_reference_track_destroy(&g->track);
}

/* Verarbeitet einen Block beider Signale. ref darf ein Nullpuffer sein. */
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

/* Fuehrt Rig fuer 'seconds' mit konstanten Signalen. */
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
        osc_gen(&om, bufM, n, fMain, 0.0, 0.0);
        if (fRef > 0.0)
            osc_gen(&orr, bufR, n, fRef, 0.0, 0.0);
        else
            memset(bufR, 0, (size_t)n * sizeof(float));
        rig_process(g, bufM, bufR, n);
        s += n;
    }
}

/* ------------------------------------------------------------------ */
/* R1 - Referenz folgt                                                */
/* ------------------------------------------------------------------ */
static void test_r1(void)
{
    Rig g;
    float factor;
    int ever;
    double outF, err;
    char detail[220];

    rig_init(&g);
    run_rig_const(&g, 330.0, 220.0, 1.5);

    factor = pl_reference_track_get_factor(g.track);
    ever   = pl_reference_track_factor_ever_valid(g.track);

    outF = measure_output_freq(330.0, factor);
    err  = cents_between(outF, 220.0);

    snprintf(detail, sizeof(detail),
             "factor=%.4f (Soll 0.6667), Ausgang=%.2f Hz, Fehler=%.2f cents (Soll <5)",
             (double)factor, outF, err);
    check(ever && fabs((double)factor - 220.0 / 330.0) < 0.005
          && fabs(err) < 5.0,
          "R1 Referenz folgt (330/220 -> 220 Hz)", detail);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* R2 - Fallback ohne Referenz (REFERENCE, Neutralwert 1.0)           */
/* ------------------------------------------------------------------ */
static void test_r2(void)
{
    Rig g;
    PL_FactorResolver* r;
    PL_MidiInEvent e;
    float f;
    char detail[240];

    /* input_2 durchgehend still. */
    rig_init(&g);
    run_rig_const(&g, 220.0, 0.0, 1.0);

    /* Neuer Modus REFERENCE: ohne je gueltige Referenz Neutralwert 1.0
       (kein Rueckfall auf eine MIDI-Note; MIDI wird ignoriert). */
    r = pl_factor_resolver_create();
    pl_factor_resolver_setSource(r, PL_SRC_REFERENCE);
    pl_factor_resolver_setDetectedF0(r, 220.0f, 1);
    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 69;
    pl_factor_resolver_handleEvent(r, &e);   /* muss ignoriert werden */
    f = pl_factor_resolver_getTargetFactor(r);

    snprintf(detail, sizeof(detail),
             "refValid=%d ever=%d; REFERENCE ohne Referenz -> Faktor %.4f (Soll 1.0000)",
             pl_reference_track_factor_valid(g.track),
             pl_reference_track_factor_ever_valid(g.track),
             (double)f);
    check(pl_reference_track_factor_valid(g.track) == 0
          && pl_reference_track_factor_ever_valid(g.track) == 0
          && fabs((double)f - 1.0) < 1e-4,
          "R2 Fallback ohne Referenz (Neutralwert 1.0)", detail);

    pl_factor_resolver_destroy(&r);
    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* R3 - MIDI-Prioritaet                                               */
/* ------------------------------------------------------------------ */
static void test_r3(void)
{
    PL_FactorResolver* rRef = pl_factor_resolver_create();
    PL_FactorResolver* rMono = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float fRef, fMono;
    double expected;
    char detail[260];

    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 69;

    /* REFERENCE: gespielte MIDI-Note wird ignoriert -> Audio-Referenz 0.5. */
    pl_factor_resolver_setSource(rRef, PL_SRC_REFERENCE);
    pl_factor_resolver_setReferenceFactor(rRef, 0.5f, 1);
    pl_factor_resolver_handleEvent(rRef, &e);
    fRef = pl_factor_resolver_getTargetFactor(rRef);

    /* Gegenprobe MIDI_MONO/Follow Input: MIDI bestimmt den Faktor. */
    pl_factor_resolver_setSource(rMono, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(rMono, PL_REF_FOLLOW_INPUT);
    pl_factor_resolver_setDetectedF0(rMono, 330.0f, 1);
    pl_factor_resolver_handleEvent(rMono, &e);
    fMono = pl_factor_resolver_getTargetFactor(rMono);
    expected = pow(2.0, (69.0 - 64.0) / 12.0);   /* 330 Hz -> Note 64 */

    snprintf(detail, sizeof(detail),
             "REFERENCE+Note69 -> %.4f (Soll 0.5, MIDI ignoriert); MIDI_MONO/Follow -> %.4f (Soll %.4f)",
             (double)fRef, (double)fMono, expected);
    check(fabs((double)fRef - 0.5) < 1e-3
          && fabs((double)fMono - expected) < 1e-3,
          "R3 MIDI in REFERENCE ignoriert (Dokumentation)", detail);

    pl_factor_resolver_destroy(&rRef);
    pl_factor_resolver_destroy(&rMono);
}

/* ------------------------------------------------------------------ */
/* R4 - Vibrato-Transparenz                                           */
/* ------------------------------------------------------------------ */
static void test_r4(void)
{
    Rig g;
    long long total, s = 0;
    float bufM[BLK], bufR[BLK];
    Osc om, orr;
    double minC = 1e9, maxC = -1e9;
    int samples = 0;
    long long settle = (long long)(0.6 * (double)SR);
    char detail[220];

    rig_init(&g);
    osc_reset(&om);
    osc_reset(&orr);
    total = (long long)(1.6 * (double)SR);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        float f;
        osc_gen(&om, bufM, n, 440.0, 0.0, 0.0);
        osc_gen(&orr, bufR, n, 440.0, 5.0, 50.0);  /* 5 Hz, +/-50 cents */
        rig_process(&g, bufM, bufR, n);

        if (s >= settle) {
            f = pl_reference_track_get_factor(g.track);
            if (f > 0.0f) {
                double c = 1200.0 * log((double)f) / log(2.0);
                if (c < minC) minC = c;
                if (c > maxC) maxC = c;
                samples++;
            }
        }
        s += n;
    }

    snprintf(detail, sizeof(detail),
             "Modulationstiefe=%.2f cents (Soll >=40), Bereich [%.1f, %.1f], %d Bloecke",
             (samples > 0) ? (maxC - minC) : 0.0, minC, maxC, samples);
    check(samples > 0 && (maxC - minC) >= 40.0,
          "R4 Vibrato-Transparenz (kein Snap)", detail);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* R5 - Referenzverlust                                               */
/* ------------------------------------------------------------------ */
static void test_r5(void)
{
    Rig g;
    long long total, s = 0;
    float bufM[BLK], bufR[BLK];
    Osc om, orr;
    double f0, maxDev = 0.0, maxStep = 0.0, prevLog = 0.0;
    int hadPrev = 0, validAfterLoss = -1, everAfterLoss = -1;
    long long lossAt = (long long)(1.0 * (double)SR);
    char detail[260];

    rig_init(&g);
    osc_reset(&om);
    osc_reset(&orr);
    total = (long long)(2.0 * (double)SR);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        double fv, lg, dev;

        osc_gen(&om, bufM, n, 220.0, 0.0, 0.0);
        if (s < lossAt)
            osc_gen(&orr, bufR, n, 220.0, 0.0, 0.0);
        else
            memset(bufR, 0, (size_t)n * sizeof(float));
        rig_process(&g, bufM, bufR, n);

        fv = (double)pl_reference_track_get_factor(g.track);

        if (s < lossAt)
            f0 = fv;   /* letzter gueltiger Faktor vor dem Verlust */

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

    validAfterLoss = pl_reference_track_factor_valid(g.track);
    everAfterLoss  = pl_reference_track_factor_ever_valid(g.track);

    snprintf(detail, sizeof(detail),
             "Hold-Faktor=%.4f, max|df|=%.5f, max|dlog2|/Block=%.5f, valid=%d ever=%d",
             f0, maxDev, maxStep, validAfterLoss, everAfterLoss);
    check(everAfterLoss == 1 && validAfterLoss == 0
          && maxDev < 0.01 && maxStep < 0.05,
          "R5 Referenzverlust (Hold, kein Sprung)", detail);

    rig_free(&g);
}

/* ------------------------------------------------------------------ */
/* R6 - Belegt-Erkennung (100 ms + Hysterese)                         */
/* ------------------------------------------------------------------ */
static void feed_level(PL_ReferenceTrack* t, double amp, double seconds)
{
    float buf[BLK];
    long long total = (long long)(seconds * (double)SR);
    long long s = 0;
    double ph = 0.0;
    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        int i;
        for (i = 0; i < n; i++) {
            ph += 2.0 * PI_D * 220.0 / (double)SR;
            if (ph > 2.0 * PI_D) ph -= 2.0 * PI_D;
            buf[i] = (float)(amp * sin(ph));
        }
        pl_reference_track_update_activity(t, buf, n);
        s += n;
    }
}

static void test_r6(void)
{
    PL_ReferenceTrack* t = pl_reference_track_create();
    int activeDuringSilence = 0;
    int lowFromIdle = 0;
    int flicker = 0;
    long long total, s = 0;
    float buf[BLK];
    double ph = 0.0;
    char detail[240];

    pl_reference_track_prepare(t, (double)SR);

    /* 100 ms Stille -> bleibt inaktiv (kein Umschalten). */
    {
        float z[BLK];
        int i;
        memset(z, 0, sizeof(z));
        for (i = 0; i < (int)(0.1 * SR / BLK) + 1; i++) {
            pl_reference_track_update_activity(t, z, BLK);
            if (pl_reference_track_is_active(t))
                activeDuringSilence = 1;
        }
    }

    /* Sehr leises Signal (zwischen Ein-/Aus-Schwelle) aus dem Idle-Zustand:
       unter der Ein-Schwelle -> bleibt inaktiv. */
    feed_level(t, 4.0e-4, 0.3);
    lowFromIdle = pl_reference_track_is_active(t);

    /* Pegel ueber der Schwelle -> aktiv (nach vollem 100-ms-Fenster). */
    feed_level(t, 0.1, 0.3);
    if (!pl_reference_track_is_active(t))
        flicker = 1;

    /* 5 s Dauerpegel: darf nicht flackern (stets aktiv). */
    total = (long long)(5.0 * (double)SR);
    while (s < total) {
        int n = BLK;
        int i;
        for (i = 0; i < n; i++) {
            ph += 2.0 * PI_D * 220.0 / (double)SR;
            if (ph > 2.0 * PI_D) ph -= 2.0 * PI_D;
            buf[i] = (float)(0.1 * sin(ph));
        }
        pl_reference_track_update_activity(t, buf, n);
        if (!pl_reference_track_is_active(t))
            flicker = 1;
        s += n;
    }

    /* Leises Signal (zwischen den Schwellen) aus dem AKTIVEN Zustand:
       Hysterese haelt aktiv. */
    feed_level(t, 4.0e-4, 0.3);
    {
        int stillActive = pl_reference_track_is_active(t);
        snprintf(detail, sizeof(detail),
                 "Stille->aktiv=%d, leise im Idle->aktiv=%d, Flackern=%d, Hysterese aktiv=%d",
                 activeDuringSilence, lowFromIdle, flicker, stillActive);
        check(activeDuringSilence == 0 && lowFromIdle == 0
              && flicker == 0 && stillActive == 1,
              "R6 Belegt-Erkennung (Hysterese, kein Flackern)", detail);
    }

    pl_reference_track_destroy(&t);
}

/* ------------------------------------------------------------------ */
/* R7 - Semantik: Snap to Note vs. Follow Input (+30 cents)          */
/* ------------------------------------------------------------------ */
static void test_r7(void)
{
    const double f0 = 440.0 * pow(2.0, 30.0 / 1200.0);  /* A4 + 30 cents */
    PL_FactorResolver* rs = pl_factor_resolver_create();
    PL_FactorResolver* rf = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float fs, ff;
    double outSnap, outFollow, diff;
    char detail[260];

    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 69;

    pl_factor_resolver_setSource(rs, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(rs, PL_REF_SNAP_TO_NOTE);
    pl_factor_resolver_setDetectedF0(rs, (float)f0, 1);
    pl_factor_resolver_handleEvent(rs, &e);
    fs = pl_factor_resolver_getTargetFactor(rs);

    pl_factor_resolver_setSource(rf, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(rf, PL_REF_FOLLOW_INPUT);
    pl_factor_resolver_setDetectedF0(rf, (float)f0, 1);
    pl_factor_resolver_handleEvent(rf, &e);
    ff = pl_factor_resolver_getTargetFactor(rf);

    outSnap   = f0 * (double)fs;
    outFollow = f0 * (double)ff;
    diff      = cents_between(outFollow, outSnap);

    snprintf(detail, sizeof(detail),
             "Snap=%.2f Hz, Follow=%.2f Hz (Eingang %.2f Hz), Differenz=%.2f cents (Soll ~30)",
             outSnap, outFollow, f0, diff);
    check(fabs(cents_between(outSnap, 440.0)) < 0.5
          && fabs(diff - 30.0) < 1.0,
          "R7 Semantik Snap vs. Follow Input", detail);

    pl_factor_resolver_destroy(&rs);
    pl_factor_resolver_destroy(&rf);
}

/* ------------------------------------------------------------------ */
/* R8 - State-Migration                                               */
/* ------------------------------------------------------------------ */
static void test_r8(void)
{
    int m0 = pl_reference_migrate_legacy(PL_REF_LEGACY_ABSOLUTE);
    int m1 = pl_reference_migrate_legacy(PL_REF_LEGACY_RELATIVE_INPUT);
    int m2 = pl_reference_migrate_legacy(PL_REF_LEGACY_FIXED_A4);
    char detail[260];

    /* "Fixed A4" liegt in der neuen 3er-Liste auf Index 2. */
    snprintf(detail, sizeof(detail),
             "ABSOLUTE->%s(%d), RELATIVE_INPUT->%s(%d), FIXED_A4->%s(%d)",
             pl_reference_name(m0), m0, pl_reference_name(m1), m1,
             pl_reference_name(m2), m2);
    check(m0 == PL_REF_SNAP_TO_NOTE
          && m1 == PL_REF_FOLLOW_INPUT
          && m2 == PL_REF_FIXED_A4,
          "R8 State-Migration (Fixed A4 -> Index 2)", detail);
}

/* Paket A: hoher Pegelstoss (1e6) gefolgt von Stille darf die RMS-Summe
 * nicht negativ/NaN werden lassen; active muss sauber zurueck auf 0. */
static void test_r9_peak_then_silence(void)
{
    PL_ReferenceTrack* t = pl_reference_track_create();
    float buf[BLK];
    int b, i;
    int sawNan = 0;
    int everActive = 0;
    int activeEnd;
    double rmsEnd;
    char detail[220];

    pl_reference_track_prepare(t, (double)SR);

    for (b = 0; b < 300; ++b) {
        for (i = 0; i < BLK; ++i)
            buf[i] = 0.0f;
        if (b == 0)
            buf[0] = 1.0e6f;
        pl_reference_track_update_activity(t, buf, BLK);
        if (!isfinite(pl_reference_track_get_activity_rms(t)))
            sawNan = 1;
        if (pl_reference_track_is_active(t))
            everActive = 1;
    }

    activeEnd = pl_reference_track_is_active(t);
    rmsEnd = (double)pl_reference_track_get_activity_rms(t);
    if (!isfinite(rmsEnd))
        sawNan = 1;
    snprintf(detail, sizeof(detail),
             "je aktiv=%d, active am Ende=%d, rms am Ende=%.8f, NaN=%d",
             everActive, activeEnd, rmsEnd, sawNan);
    check(!sawNan && activeEnd == 0 && rmsEnd < 1.0e-6,
          "R9 1e6-Pegel + Stille: kein NaN, active -> 0", detail);

    pl_reference_track_destroy(&t);
}

int main(void)
{
    printf("PitchLab Referenz-Tests R1..R9 (SR=%d)\n", SR);
    fflush(stdout);

    test_r1();
    test_r2();
    test_r3();
    test_r4();
    test_r5();
    test_r6();
    test_r7();
    test_r8();
    test_r9_peak_then_silence();

    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
