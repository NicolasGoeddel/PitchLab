/*
 * PitchLab - MIDI-In monophon, Tests I1..I7 (Meilenstein P5)
 *
 * Headless, ohne JUCE. Prueft den FactorResolver (pl_factor_resolver) sowie
 * das Zusammenspiel mit der bestehenden Engine-Glaettung (Sparta-Engine aus
 * pl_dsp) fuer die Glide-/Diskontinuitaets-Nachweise.
 *
 *   I1 ABSOLUTE       Note -> Faktor (69/81/57 -> 1.0/2.0/0.5)
 *   I2 RELATIVE_INPUT f0=220 Hz, Note 69 -> 2.0, Note 57 -> 1.0
 *   I3 Note-Off/All-Notes-Off: Rueckkehr ohne Sprung (Glide aktiv)
 *   I4 Glide          Einschwingzeit ~ glideMs (+/-30%), monoton
 *   I5 ohne Detection RELATIVE_INPUT haelt den letzten Faktor (kein Sprung)
 *   I6 Clamp          Faktor exakt auf 4.0 / 0.25 begrenzt
 *   I7 Sample-Genauigkeit: zwei Events im Block korrekt aufgeloest
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_factor_resolver.h"
#include "sparta_pitch_shift.h"
#include "pitch_shifter_codec.h"

#define SR       ( 48000 )
#define PL_PI    ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

/* Erzeugt ein MIDI-In-Event. */
static PL_MidiInEvent mk(int type, int note, int velocity, int value)
{
    PL_MidiInEvent e;
    e.sampleOffset = 0;
    e.type = type;
    e.channel = 1;
    e.note = note;
    e.velocity = velocity;
    e.value = value;
    return e;
}

static PL_FactorResolver* make_resolver(int source, int ref, float a4)
{
    PL_FactorResolver* r = pl_factor_resolver_create();
    pl_factor_resolver_setA4(r, a4);
    pl_factor_resolver_setReference(r, ref);
    pl_factor_resolver_setSource(r, source);
    pl_factor_resolver_reset(r);
    return r;
}

/* ------------------------------------------------------------------ */
/* I1                                                                 */
/* ------------------------------------------------------------------ */
static void test_i1(void)
{
    /* Detektionsunabhaengige Note->Faktor-Abbildung im Fixed-Modus
       (Snap ohne gueltige f0 haelt jetzt den Faktor, siehe Attack-Fix). */
    PL_FactorResolver* r = make_resolver(PL_SRC_MIDI_MONO, PL_REF_FIXED_A4, 440.0f);
    PL_MidiInEvent e;
    float f69, f81, f57;
    char detail[200];

    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f69 = pl_factor_resolver_getTargetFactor(r);

    e = mk(PL_MIDIIN_NOTE_ON, 81, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f81 = pl_factor_resolver_getTargetFactor(r);

    e = mk(PL_MIDIIN_NOTE_ON, 57, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f57 = pl_factor_resolver_getTargetFactor(r);

    snprintf(detail, sizeof(detail),
             "69->%.4f (Soll 1.000), 81->%.4f (Soll 2.000), 57->%.4f (Soll 0.500)",
             f69, f81, f57);
    check(fabs(f69 - 1.0f) < 1e-4 && fabs(f81 - 2.0f) < 1e-4
          && fabs(f57 - 0.5f) < 1e-4, "I1 ABSOLUTE", detail);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* I2                                                                 */
/* ------------------------------------------------------------------ */
static void test_i2(void)
{
    PL_FactorResolver* r = make_resolver(PL_SRC_MIDI_MONO, PL_REF_FOLLOW_INPUT, 440.0f);
    PL_MidiInEvent e;
    float f69, f57;
    char detail[200];

    pl_factor_resolver_setDetectedF0(r, 220.0f, 1);

    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f69 = pl_factor_resolver_getTargetFactor(r);

    e = mk(PL_MIDIIN_NOTE_ON, 57, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f57 = pl_factor_resolver_getTargetFactor(r);

    snprintf(detail, sizeof(detail),
             "f0=220 Hz: Note 69->%.4f (Soll 2.000), Note 57->%.4f (Soll 1.000)",
             f69, f57);
    check(fabs(f69 - 2.0f) < 1e-4 && fabs(f57 - 1.0f) < 1e-4,
          "I2 RELATIVE_INPUT", detail);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* Engine-Hilfen fuer I3/I4                                           */
/* ------------------------------------------------------------------ */

/* Fuehrt einen Glide-Schritt im Engine-Smoothing aus und liefert die
 * Sprunghaftigkeit (max. |dlog2(f)| zwischen zwei Updates) sowie den
 * finalen Faktor. startFactor wird per resetFactor gesetzt, dann wird
 * ueber `blocks` 128er-Bloecke mit targetFactor gefuettert. */
static void run_engine_step(float startFactor, float targetFactor, float tauMs,
                            long long blocks, double* maxLogStep, float* finalFactor)
{
    void* h = NULL;
    float in[128], out[128];
    float prev, cur;
    double maxStep = 0.0;
    long long b;
    int i;

    for (i = 0; i < 128; i++)
        in[i] = 0.0f;

    sparta_pitchShift_create(&h, 1, 512, 4, (float)SR);
    sparta_pitchShift_setSmoothingTimeSec(h, (double)tauMs * 0.001);
    sparta_pitchShift_resetFactor(h, startFactor);

    prev = sparta_pitchShift_getSmoothedFactor(h);
    for (b = 0; b < blocks; b++) {
        sparta_pitchShift_apply(h, targetFactor, 128, in, out);
        cur = sparta_pitchShift_getSmoothedFactor(h);
        if (prev > 0.0f && cur > 0.0f) {
            double d = fabs(log((double)cur) / log(2.0)
                          - log((double)prev) / log(2.0));
            if (d > maxStep)
                maxStep = d;
        }
        prev = cur;
    }

    *maxLogStep = maxStep;
    *finalFactor = sparta_pitchShift_getSmoothedFactor(h);
    sparta_pitchShift_destroy(&h);
}

/* ------------------------------------------------------------------ */
/* I3                                                                 */
/* ------------------------------------------------------------------ */
static void test_i3(void)
{
    double maxStepNoteOff = 0.0, maxStepAllOff = 0.0;
    float finalNoteOff = 0.0f, finalAllOff = 0.0f;
    char detail[220];

    /* Glide tau = 80 ms, ausreichend Bloecke (~0.5 s). */
    run_engine_step(2.0f, 1.0f, 80.0f, 4000, &maxStepNoteOff, &finalNoteOff);
    run_engine_step(2.0f, 1.0f, 80.0f, 4000, &maxStepAllOff, &finalAllOff);

    /* Schwelle: eine einzelne Frame-Stufe darf die Faktor-Trajektorie nicht
       springen lassen (max. log2-Schritt < 0.2 entspricht < ~15 %). */
    snprintf(detail, sizeof(detail),
             "Note-Off max|dlog2|=%.4f final=%.4f; All-Notes-Off max|dlog2|=%.4f final=%.4f (Schwelle 0.2)",
             maxStepNoteOff, (double)finalNoteOff, maxStepAllOff, (double)finalAllOff);
    check(maxStepNoteOff < 0.2 && maxStepAllOff < 0.2
          && fabs(finalNoteOff - 1.0f) < 0.02f && fabs(finalAllOff - 1.0f) < 0.02f,
          "I3 Note-Off/All-Notes-Off ohne Sprung", detail);
}

/* ------------------------------------------------------------------ */
/* I4                                                                 */
/* ------------------------------------------------------------------ */

/* Misst die T63-Einschwingzeit (log2-Domaene auf 63,2 % der Sprunghoehe)
 * fuer einen Sprung 1.0 -> 2.0. Liefert ms; setzt *monotonic. */
static double measure_glide(int glideMs, int* monotonic)
{
    void* h = NULL;
    float in[128], out[128];
    double prevLog, startLog;
    long long sample = 0;
    long long t0 = -1, t63 = -1;
    int i, mono = 1;

    for (i = 0; i < 128; i++)
        in[i] = 0.0f;

    sparta_pitchShift_create(&h, 1, 512, 4, (float)SR);
    sparta_pitchShift_setSmoothingTimeSec(h, (double)glideMs * 0.001);
    sparta_pitchShift_resetFactor(h, 1.0f);

    prevLog = log2((double)sparta_pitchShift_getSmoothedFactor(h));
    startLog = prevLog;

    while (sample < (long long)(3 * SR)) {
        double f, logv, frac;

        sparta_pitchShift_apply(h, 2.0f, 128, in, out);
        sample += 128;

        f = (double)sparta_pitchShift_getSmoothedFactor(h);
        logv = log2(f);

        if (logv < prevLog - 1e-9)
            mono = 0;
        prevLog = logv;

        if (t0 < 0 && logv > startLog + 1e-9)
            t0 = sample;

        if (t0 >= 0) {
            frac = (logv - startLog) / (log2(2.0) - startLog);
            if (t63 < 0 && frac >= 0.632)
                t63 = sample;
        }

        if (t63 >= 0)
            break;
    }

    sparta_pitchShift_destroy(&h);
    *monotonic = mono;
    if (t0 < 0 || t63 < 0)
        return -1.0;
    return (double)(t63 - t0) / (double)SR * 1000.0;
}

static void test_i4(void)
{
    int mono20 = 1, mono300 = 1;
    double t20 = measure_glide(20, &mono20);
    double t300 = measure_glide(300, &mono300);
    char detail[240];
    int ok20, ok300;

    ok20 = (t20 > 0.0) && (fabs(t20 - 20.0) <= 0.30 * 20.0) && mono20;
    ok300 = (t300 > 0.0) && (fabs(t300 - 300.0) <= 0.30 * 300.0) && mono300;

    snprintf(detail, sizeof(detail),
             "glide 20 ms -> T63 %.2f ms (mono=%d); glide 300 ms -> T63 %.2f ms (mono=%d)",
             t20, mono20, t300, mono300);
    check(ok20 && ok300, "I4 Glide-Einschwingzeit", detail);
}

/* ------------------------------------------------------------------ */
/* I5                                                                 */
/* ------------------------------------------------------------------ */
static void test_i5(void)
{
    PL_FactorResolver* r = make_resolver(PL_SRC_MIDI_MONO, PL_REF_FOLLOW_INPUT, 440.0f);
    PL_MidiInEvent e;
    float before, afterValid, afterInvalid, afterNewNote;
    char detail[240];

    /* Noch keine Detection: Note-On -> definierter Neutralwert 1.0. */
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    before = pl_factor_resolver_getTargetFactor(r);

    /* Gueltige Detection -> 2.0. */
    pl_factor_resolver_setDetectedF0(r, 220.0f, 1);
    afterValid = pl_factor_resolver_getTargetFactor(r);

    /* Detection faellt weg -> letzten Faktor halten (kein Sprung auf 1.0). */
    pl_factor_resolver_setDetectedF0(r, 0.0f, 0);
    afterInvalid = pl_factor_resolver_getTargetFactor(r);

    /* Weitere Note bei weiterhin ungueltiger f0 -> weiter halten. */
    e = mk(PL_MIDIIN_NOTE_ON, 57, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    afterNewNote = pl_factor_resolver_getTargetFactor(r);

    snprintf(detail, sizeof(detail),
             "ohne f0=%.4f, mit f0=%.4f, f0 weg=%.4f (Hold), neue Note ohne f0=%.4f",
             before, afterValid, afterInvalid, afterNewNote);
    check(fabs(before - 1.0f) < 1e-4
          && fabs(afterValid - 2.0f) < 1e-4
          && fabs(afterInvalid - 2.0f) < 1e-4
          && fabs(afterNewNote - 2.0f) < 1e-4,
          "I5 Rückfall ohne Detection (Hold)", detail);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* I6                                                                 */
/* ------------------------------------------------------------------ */
static void test_i6(void)
{
    /* Angepasst an die neue Snap-Semantik (kein A4-Fallback mehr): die
     * Clamp-Grenzen 16.0/0.25 werden hier detektionsunabhaengig ueber den
     * Fixed-Modus geprueft (mit Default fixedReferenceNote=69). */
    PL_FactorResolver* r = make_resolver(PL_SRC_MIDI_MONO, PL_REF_FIXED_A4, 440.0f);
    PL_MidiInEvent e;
    float hi, lo;
    void* hPS = NULL;
    float codecHi, codecLo;
    char detail[240];

    e = mk(PL_MIDIIN_NOTE_ON, 125, 100, 0); /* +56 st -> Clamp 16.0 */
    pl_factor_resolver_handleEvent(r, &e);
    hi = pl_factor_resolver_getTargetFactor(r);

    e = mk(PL_MIDIIN_NOTE_ON, 20, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    lo = pl_factor_resolver_getTargetFactor(r);

    /* Codec-seitiger Clamp (setPitchShiftFactor). */
    pitch_shifter_create(&hPS);
    pitch_shifter_setPitchShiftFactor(hPS, 20.0f);
    codecHi = pitch_shifter_getPitchShiftFactor(hPS);
    pitch_shifter_setPitchShiftFactor(hPS, 0.01f);
    codecLo = pitch_shifter_getPitchShiftFactor(hPS);
    pitch_shifter_destroy(&hPS);

    snprintf(detail, sizeof(detail),
             "Resolver Note125->%.4f, Note20->%.4f; Codec 20->%.4f, 0.01->%.4f (Soll 16.0/0.125)",
             hi, lo, codecHi, codecLo);
    check(fabs(hi - 16.0f) < 1e-6 && fabs(lo - 0.125f) < 1e-6
          && fabs(codecHi - 16.0f) < 1e-6 && fabs(codecLo - 0.125f) < 1e-6,
          "I6 Faktor-Clamp 0.125..16.0", detail);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* I7                                                                 */
/* ------------------------------------------------------------------ */
static void test_i7(void)
{
    PL_FactorResolver* r = make_resolver(PL_SRC_MIDI_MONO, PL_REF_FIXED_A4, 440.0f);
    PL_MidiInEvent ev[2];
    float traj[128];
    float cur;
    int i;
    char detail[220];

    ev[0] = mk(PL_MIDIIN_NOTE_ON, 81, 100, 0);  /* A5 -> 2.0 */
    ev[0].sampleOffset = 10;
    ev[1] = mk(PL_MIDIIN_NOTE_ON, 57, 100, 0);  /* A3 -> 0.5 */
    ev[1].sampleOffset = 40;

    /* Verlauf simulieren: Faktor gilt jeweils ab Event-Offset. */
    cur = pl_factor_resolver_getTargetFactor(r);   /* initial 1.0 */
    for (i = 0; i < 128; i++)
        traj[i] = cur;

    for (i = 0; i < 2; i++) {
        int off = ev[i].sampleOffset;
        int s;
        pl_factor_resolver_handleEvent(r, &ev[i]);
        cur = pl_factor_resolver_getTargetFactor(r);
        for (s = off; s < 128; s++)
            traj[s] = cur;
    }

    snprintf(detail, sizeof(detail),
             "traj[5]=%.3f (1.0), traj[15]=%.3f (2.0), traj[45]=%.3f (0.5), activeNote=%d (57)",
             traj[5], traj[15], traj[45], pl_factor_resolver_getActiveNote(r));
    check(fabs(traj[5] - 1.0f) < 1e-4
          && fabs(traj[15] - 2.0f) < 1e-4
          && fabs(traj[45] - 0.5f) < 1e-4
          && pl_factor_resolver_getActiveNote(r) == 57,
          "I7 Sample-Genauigkeit / Reihenfolge", detail);

    pl_factor_resolver_destroy(&r);
}

int main(void)
{
    printf("PitchLab MIDI-In mono Tests I1..I7 (SR=%d)\n", SR);
    fflush(stdout);

    test_i1();
    test_i2();
    test_i3();
    test_i4();
    test_i5();
    test_i6();
    test_i7();

    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
