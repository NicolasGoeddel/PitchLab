/*
 * PitchLab - Halbton-Umrechnung (Parameter pitchSemitones), Tests J1..J4
 *
 * Headless, ohne JUCE. Prueft die Control-Layer-Umrechnung
 *   pitchSemitones -> Engine-Faktor = 2^(semitones/12)
 * inkl. Clamping auf 0.25..4.0 (= exakt -24..+24 Halbtoene) sowie den
 * globalen Offset in den MIDI-Modi. Die Engine-API selbst spricht weiterhin
 * Faktoren und bleibt unveraendert.
 *
 *   J1 Basis        12 -> 2.0, -12 -> 0.5, 0 -> 1.0
 *   J2 Clamp        +24 -> 4.0, -24 -> 0.25, ausserhalb -> begrenzt
 *   J3 Offset       apply(1.0,+12) -> 2.0, apply(2.0,-12) -> 1.0, Clamp
 *   J4 MIDI-Kombi   Resolver-Notenfaktor + globaler Halbton-Offset
 */

#include <stdio.h>
#include <math.h>

#include "pl_factor_resolver.h"

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

static void test_j1(void)
{
    const float f12 = pl_semitones_to_factor(12.0f);
    const float fm12 = pl_semitones_to_factor(-12.0f);
    const float f0 = pl_semitones_to_factor(0.0f);
    char detail[200];

    snprintf(detail, sizeof(detail),
             "12->%.4f (Soll 2.000), -12->%.4f (Soll 0.500), 0->%.4f (Soll 1.000)",
             f12, fm12, f0);
    check(fabsf(f12 - 2.0f) < 1e-4f && fabsf(fm12 - 0.5f) < 1e-4f
          && fabsf(f0 - 1.0f) < 1e-4f, "J1 Basis", detail);
}

static void test_j2(void)
{
    const float f24 = pl_semitones_to_factor(24.0f);
    const float f48 = pl_semitones_to_factor(48.0f);
    const float fm24 = pl_semitones_to_factor(-24.0f);
    const float fm36 = pl_semitones_to_factor(-36.0f);
    const float f60 = pl_semitones_to_factor(60.0f);
    const float fm48 = pl_semitones_to_factor(-48.0f);
    char detail[260];

    snprintf(detail, sizeof(detail),
             "+24->%.4f (4.0), +48->%.4f (16.0), +60->%.4f (16.0), -24->%.4f (0.25), -36->%.4f (0.125), -48->%.4f (0.125)",
             f24, f48, f60, fm24, fm36, fm48);
    check(fabsf(f24 - 4.0f) < 1e-4f && fabsf(f48 - 16.0f) < 1e-4f
          && fabsf(f60 - 16.0f) < 1e-4f
          && fabsf(fm24 - 0.25f) < 1e-4f
          && fabsf(fm36 - 0.125f) < 1e-4f
          && fabsf(fm48 - 0.125f) < 1e-4f,
          "J2 Clamp", detail);
}

static void test_j3(void)
{
    const float a = pl_factor_apply_semitones_offset(1.0f, 12.0f);
    const float b = pl_factor_apply_semitones_offset(2.0f, -12.0f);
    const float c = pl_factor_apply_semitones_offset(2.0f, 12.0f);
    const float d = pl_factor_apply_semitones_offset(2.0f, 48.0f);
    char detail[220];

    snprintf(detail, sizeof(detail),
             "1.0+12->%.4f (2.000), 2.0-12->%.4f (1.000), 2.0+12->%.4f (4.000), 2.0+48->%.4f (16.000 Clamp)",
             a, b, c, d);
    check(fabsf(a - 2.0f) < 1e-4f && fabsf(b - 1.0f) < 1e-4f
          && fabsf(c - 4.0f) < 1e-4f && fabsf(d - 16.0f) < 1e-4f,
          "J3 Offset", detail);
}

static void test_j4(void)
{
    /* Resolver (MIDI_MONO/ABSOLUTE): Note 69 -> 1.0, Note 57 -> 0.5.
       Globaler Offset +12 Halbtoene multipliziert den Ziel-Faktor. */
    PL_FactorResolver* r = pl_factor_resolver_create();
    PL_MidiInEvent e;
    float f69, f57, off69, off57, offNeg;
    char detail[240];

    /* Fixed-Modus (detektionsunabhaengig) statt Snap ohne f0: die
     * Snap-Semantik bildet ohne gueltige f0 keinen Faktor mehr aus A4
     * (Hold), daher prueft dieser Test die Halbton-Umrechnung im Fixed-Modus. */
    pl_factor_resolver_setSource(r, PL_SRC_MIDI_MONO);
    pl_factor_resolver_setReference(r, PL_REF_FIXED_A4);
    pl_factor_resolver_reset(r);

    e.sampleOffset = 0; e.channel = 1; e.velocity = 100; e.value = 0;
    e.type = PL_MIDIIN_NOTE_ON; e.note = 69;
    pl_factor_resolver_handleEvent(r, &e);
    f69 = pl_factor_resolver_getTargetFactor(r);

    e.type = PL_MIDIIN_NOTE_ON; e.note = 57;
    pl_factor_resolver_handleEvent(r, &e);
    f57 = pl_factor_resolver_getTargetFactor(r);

    off69  = pl_factor_apply_semitones_offset(f69, 12.0f);   /* 1.0*2 = 2.0 */
    off57  = pl_factor_apply_semitones_offset(f57, 12.0f);   /* 0.5*2 = 1.0 */
    offNeg = pl_factor_apply_semitones_offset(f69, -12.0f);  /* 1.0*0.5 = 0.5 */

    snprintf(detail, sizeof(detail),
             "Note69=%.4f +12->%.4f (2.000), Note57=%.4f +12->%.4f (1.000), Note69 -12->%.4f (0.500)",
             f69, off69, f57, off57, offNeg);
    check(fabsf(f69 - 1.0f) < 1e-4f && fabsf(f57 - 0.5f) < 1e-4f
          && fabsf(off69 - 2.0f) < 1e-4f && fabsf(off57 - 1.0f) < 1e-4f
          && fabsf(offNeg - 0.5f) < 1e-4f, "J4 MIDI-Kombi", detail);

    pl_factor_resolver_destroy(&r);
}

int main(void)
{
    printf("PitchLab Halbton-Tests (J1-J4)\n");
    test_j1();
    test_j2();
    test_j3();
    test_j4();

    if (g_failures != 0) {
        printf("\nERGEBNIS: %d Test(s) FEHLGESCHLAGEN\n", g_failures);
        return 1;
    }
    printf("\nERGEBNIS: alle Tests PASS\n");
    return 0;
}
