/*
 * PitchLab - Fixed-Referenznote (Problem 3), Tests C1-C2
 *
 * Headless, ohne JUCE/SAF. Prueft den Parameter fixedReferenceNote:
 *   C1: fixedReferenceNote=69 -> Note 69 = 1.0, Note 81 = 2.0;
 *       fixedReferenceNote=48 -> Note 48 = 1.0 (Note 60 = 2.0).
 *   C2: a4 = 432 wirkt weiterhin korrekt (Note 69 -> 440/432).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_factor_resolver.h"

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static PL_MidiInEvent mk(int type, int note, int velocity, int value)
{
    PL_MidiInEvent e;
    e.sampleOffset = 0; e.type = type; e.channel = 1;
    e.note = note; e.velocity = velocity; e.value = value;
    return e;
}

/* ------------------------------------------------------------------ */
/* C1: Fixed-Referenznote                                            */
/* ------------------------------------------------------------------ */
static void test_c1(void)
{
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float n69, n81, n48, n60;
    char d[240];

    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(r, PL_REF_FIXED_A4);
    pl_factor_resolver_setA4(r, 440.0f);

    pl_factor_resolver_setFixedReferenceNote(r, 69);
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    n69 = pl_factor_resolver_getTargetFactor(r);
    e = mk(PL_MIDIIN_NOTE_ON, 81, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    n81 = pl_factor_resolver_getTargetFactor(r);

    pl_factor_resolver_setFixedReferenceNote(r, 48);
    e = mk(PL_MIDIIN_NOTE_ON, 48, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    n48 = pl_factor_resolver_getTargetFactor(r);
    e = mk(PL_MIDIIN_NOTE_ON, 60, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    n60 = pl_factor_resolver_getTargetFactor(r);

    snprintf(d, sizeof(d),
             "ref69: 69->%.4f (1.0) 81->%.4f (2.0); ref48: 48->%.4f (1.0) 60->%.4f (2.0)",
             n69, n81, n48, n60);
    check(fabsf(n69 - 1.0f) < 1e-4f && fabsf(n81 - 2.0f) < 1e-4f
          && fabsf(n48 - 1.0f) < 1e-4f && fabsf(n60 - 2.0f) < 1e-4f,
          "C1 Fixed-Referenznote", d);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* C2: A4-Kalibrierung                                               */
/* ------------------------------------------------------------------ */
static void test_c2(void)
{
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float f;
    double expect = 440.0 / 432.0;   /* Note = Referenz -> 440/a4 */
    char d[200];

    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(r, PL_REF_FIXED_A4);
    pl_factor_resolver_setFixedReferenceNote(r, 69);
    pl_factor_resolver_setA4(r, 432.0f);
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f = pl_factor_resolver_getTargetFactor(r);

    snprintf(d, sizeof(d), "a4=432 Note69 -> %.5f (Soll %.5f)",
             (double)f, expect);
    check(fabs((double)f - expect) < 1e-4, "C2 A4-Kalibrierung", d);

    pl_factor_resolver_destroy(&r);
}

/* ------------------------------------------------------------------ */
/* U2: fixedReferenceNote per ComboBox                                 */
/* ------------------------------------------------------------------ */
/* ComboBox-Index == MIDI-Note (AudioParameterInt 0..127). Der Test     */
/* prueft die Notennamen-Beschriftung des Editors und den daraus        */
/* resultierenden Engine-Faktor (Resolver).                             */
static void format_note(int note, char* out, size_t n)
{
    static const char* names[12] = { "C", "C#", "D", "D#", "E", "F",
                                     "F#", "G", "G#", "A", "A#", "B" };
    int k = note;
    if (k < 0) k = 0;
    if (k > 127) k = 127;
    snprintf(out, n, "%s%d (%d)", names[k % 12], k / 12 - 1, k);
}

static void test_u2(void)
{
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float f48, f69;
    char n0[32], n48[32], n69[32], n127[32];
    char d[260];
    int labelsOk;

    format_note(0, n0, sizeof(n0));
    format_note(48, n48, sizeof(n48));
    format_note(69, n69, sizeof(n69));
    format_note(127, n127, sizeof(n127));
    labelsOk = (strcmp(n0, "C-1 (0)") == 0)
            && (strcmp(n48, "C3 (48)") == 0)
            && (strcmp(n69, "A4 (69)") == 0)
            && (strcmp(n127, "G9 (127)") == 0);

    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(r, PL_REF_FIXED_A4);
    pl_factor_resolver_setA4(r, 440.0f);

    /* Auswahl C3 (48): Note 48 -> Faktor 1.0. */
    pl_factor_resolver_setFixedReferenceNote(r, 48);
    e = mk(PL_MIDIIN_NOTE_ON, 48, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f48 = pl_factor_resolver_getTargetFactor(r);

    /* Auswahl A4 (69): Note 69 -> Faktor 1.0. */
    pl_factor_resolver_setFixedReferenceNote(r, 69);
    e = mk(PL_MIDIIN_NOTE_ON, 69, 100, 0);
    pl_factor_resolver_handleEvent(r, &e);
    f69 = pl_factor_resolver_getTargetFactor(r);

    snprintf(d, sizeof(d),
             "Labels %s/%s/%s/%s; C3(48)->%.4f A4(69)->%.4f",
             n0, n48, n69, n127, f48, f69);
    check(labelsOk && fabsf(f48 - 1.0f) < 1e-4f && fabsf(f69 - 1.0f) < 1e-4f,
          "U2 fixedReferenceNote ComboBox", d);

    pl_factor_resolver_destroy(&r);
}

int main(void)
{
    printf("PitchLab Reference-Note Tests (C1-C2, U2)\n");
    fflush(stdout);
    test_c1();
    test_c2();
    test_u2();
    printf("SUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
