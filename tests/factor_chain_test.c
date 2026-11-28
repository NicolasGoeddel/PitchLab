/*
 * PitchLab - komponierbare Faktor-Kette (WP-41), ctest `factor_chain`, Label core.
 *
 * K1 Summe              : zwei OFFSET-Slots (+3 / -5) => -2 Halbtoene,
 *                         Faktor 2^(-2/12).
 * K2 Absolute Basis     : input2-Basis P + midi-Intervall N (+ optional
 *                         Offset) => 2^((N-P+offset)/12). Mehrere N/P/Offset-
 *                         Kombinationen inkl. Vorzeichenwechsel/Oktave.
 * K3 Clamp-Diagnose     : extreme Summen (+60 / -60) => clamped==1 und
 *                         Faktor exakt 4.0 bzw. 0.25.
 * K4 Nur ein ABSOLUTE   : zwei absolute Slots => Ablehnung (definierter Fehler).
 * K5 Inaktive Slots     : source==NULL traegt 0 bei (identisch zu 0 Halbton).
 * K6 valid==0           : absolute Quelle ohne Ergebnis => valid==0, Aufrufer
 *                         haelt den Faktor (kein Sprung).
 * K7 Determinismus/RT   : zweimal gleiche Eingabe => identisches Ergebnis;
 *                         Kette unter RT-Guard ohne Allokation.
 *
 * Faktor-Vergleich relativ <= 1e-6, Semitone <= 1e-4; Clamp-Werte exakt.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_factor_chain.h"
#include "pl_factor_source.h"
#include "pl_factor_resolver.h"
#include "pl_rt_guard.h"

static int g_fail = 0;
static int g_ran = 0;

static int report(const char* name, int ok, const char* detail)
{
    g_ran++;
    if (!ok)
        g_fail++;
    printf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", name,
           (detail != NULL && detail[0] != '\0') ? ": " : "",
           (detail != NULL) ? detail : "");
    return ok ? 0 : 1;
}

static int fbits_eq(float a, float b)
{
    return memcmp(&a, &b, sizeof(float)) == 0;
}

/* Referenzfrequenz der MIDI-Note 0 (440 * 2^(-69/12)). Damit liefert die
 * MIDI-/Follow-Quelle als Halbton-Wert direkt die gespielte Note N. */
static double note0_hz(void)
{
    return 440.0 * pow(2.0, -69.0 / 12.0);
}

static PL_AnalysisFrame mk_frame(unsigned block)
{
    PL_AnalysisFrame f;
    memset(&f, 0, sizeof(f));
    f.midiNote = -1;
    f.playedNote = -1;
    f.reference = PL_REF_SNAP_TO_NOTE;
    f.a4 = 440.0f;
    f.fixedReferenceNote = 69;
    f.blockIndex = block;
    return f;
}

/* ------------------------------------------------------------------ */
/* K1 Summe zweier OFFSET-Slots                                       */
/* ------------------------------------------------------------------ */

static void test_k1_sum(void)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* fa = pl_factor_source_free();
    PL_FactorSource* fb = pl_factor_source_free();
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorSlot a, b;
    PL_FactorResult r;
    double expect = pow(2.0, -2.0 / 12.0);
    char buf[160];

    if (c == NULL || fa == NULL || fb == NULL) {
        report("K1 create", 0, NULL);
        pl_factor_chain_destroy(&c);
        pl_factor_source_destroy(&fa);
        pl_factor_source_destroy(&fb);
        return;
    }

    a.source = fa; a.kind = PL_SLOT_OFFSET; a.semitones = 3.0f;
    b.source = fb; b.kind = PL_SLOT_OFFSET; b.semitones = -5.0f;
    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &a);
    pl_factor_chain_set_slot(c, 1, &b);

    r = pl_factor_chain_eval(c, &f);
    snprintf(buf, sizeof(buf), "semitones=%.6f factor=%.9f",
             (double)r.semitones, (double)r.factor);

    report("K1 Summe +3/-5 => -2 Halbtoene",
           r.valid == 1
           && fabs((double)r.semitones - (-2.0)) <= 1e-4
           && fabs(((double)r.factor - expect) / expect) <= 1e-6,
           buf);
    report("K1 clamped==0", r.clamped == 0, NULL);

    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&fa);
    pl_factor_source_destroy(&fb);
}

/* ------------------------------------------------------------------ */
/* K2 Absolute Basis (input2) + midi-Intervall                        */
/* ------------------------------------------------------------------ */

static int k2_case(unsigned block, int N, int P, float off)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* in2 = pl_factor_source_input2();
    PL_FactorSource* mid = pl_factor_source_midi();
    PL_FactorSource* fro = pl_factor_source_free();
    PL_AnalysisFrame f = mk_frame(block);
    PL_FactorSlot base, interval, extra;
    PL_FactorResult r;
    double expect = pow(2.0, ((double)N - (double)P + (double)off) / 12.0);
    int ok;

    if (c == NULL || in2 == NULL || mid == NULL || fro == NULL) {
        pl_factor_chain_destroy(&c);
        pl_factor_source_destroy(&in2);
        pl_factor_source_destroy(&mid);
        pl_factor_source_destroy(&fro);
        return report("K2 create", 0, NULL);
    }

    f.produced = 1;
    f.voiced = 1;
    f.f0 = (float)note0_hz();       /* Note 0 => MIDI-Follow liefert N */
    f.playedNote = N;
    f.reference = PL_REF_FOLLOW_INPUT;
    f.a4 = 440.0f;
    f.refEverValid = 1;
    f.refFactor = (float)pow(2.0, (double)P / 12.0);  /* Basis P */

    base.source = in2;  base.kind = PL_SLOT_ABSOLUTE; base.semitones = 0.0f;
    interval.source = mid; interval.kind = PL_SLOT_OFFSET; interval.semitones = 0.0f;
    extra.source = fro; extra.kind = PL_SLOT_OFFSET; extra.semitones = off;

    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &base);
    pl_factor_chain_set_slot(c, 1, &interval);
    if (off != 0.0f)
        pl_factor_chain_set_slot(c, 2, &extra);

    r = pl_factor_chain_eval(c, &f);

    ok = (r.valid == 1)
         && (fabs((double)r.semitones
                  - ((double)N - (double)P + (double)off)) <= 1e-4)
         && (fabs(((double)r.factor - expect) / expect) <= 1e-6);

    if (!ok) {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "N=%d P=%d off=%.2f got semis=%.6f f=%.9f exp=%.9f",
                 N, P, (double)off, (double)r.semitones,
                 (double)r.factor, expect);
        report("K2 Fall", 0, buf);
    }

    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&in2);
    pl_factor_source_destroy(&mid);
    pl_factor_source_destroy(&fro);
    return ok ? 0 : 1;
}

static void test_k2_absolute_base(void)
{
    int ok = 1;
    /* Die Quellen liefern Halbton-VERSCHIEBUNGEN und klemmen ihren Faktor
     * auf 0.25..4.0 (±24 Halbtoene). Damit N und P als Verschiebungen ohne
     * Clamp darstellbar sind, bleiben die Werte hier im Bereich ±24; die
     * Differenzen N-P decken Oktavspruenge (+/-12) und Vorzeichenwechsel ab. */
    static const struct { int n, p; float off; } cases[] = {
        { 12,  0, 0.0f },   /* +12 (Oktave)               */
        {  0, 12, 0.0f },   /* -12 (Vorzeichenwechsel)    */
        { 10, -2, 0.0f },   /* +12 (Basis negativ)        */
        {  7,  0, 5.0f },   /* +12 inkl. Offset           */
        {  1, 13, 0.0f },   /* -12                        */
        {  5, -7, 0.0f },   /* +12                        */
        {  5,  5, 0.0f }    /*  0 (neutral)               */
    };
    int i;

    for (i = 0; i < (int)(sizeof(cases) / sizeof(cases[0])); i++)
        ok &= k2_case((unsigned)(100 + i), cases[i].n, cases[i].p,
                      cases[i].off);

    if (ok)
        report("K2 Absolute Basis: 2^((N-P+offset)/12), 7 Faelle", 1,
               "inkl. Vorzeichenwechsel/Oktave/Offset");
}

/* ------------------------------------------------------------------ */
/* K3 Clamp-Diagnose                                                  */
/* ------------------------------------------------------------------ */

static void test_k3_clamp(void)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* up = pl_factor_source_const(30.0f);
    PL_FactorSource* dn = pl_factor_source_const(-30.0f);
    PL_AnalysisFrame f = mk_frame(2);
    PL_FactorSlot s;
    PL_FactorResult r;
    int ok = 1;

    if (c == NULL || up == NULL || dn == NULL) {
        report("K3 create", 0, NULL);
        goto done;
    }

    /* +30 + 30 = +60 => Faktor 16.0 (PL_FACTOR_MAX) */
    s.source = up; s.kind = PL_SLOT_OFFSET; s.semitones = 30.0f;
    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &s);
    pl_factor_chain_set_slot(c, 1, &s);
    r = pl_factor_chain_eval(c, &f);
    ok &= report("K3 +60 => clamped==1, Faktor exakt 16.0",
                 r.valid == 1 && r.clamped == 1
                 && fbits_eq(r.factor, PL_FACTOR_MAX),
                 NULL);

    /* -30 - 30 = -60 => Faktor 0.125 */
    s.source = dn;
    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &s);
    pl_factor_chain_set_slot(c, 1, &s);
    r = pl_factor_chain_eval(c, &f);
    ok &= report("K3 -60 => clamped==1, Faktor exakt 0.125",
                 r.valid == 1 && r.clamped == 1
                 && fbits_eq(r.factor, PL_FACTOR_MIN), NULL);

done:
    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&up);
    pl_factor_source_destroy(&dn);
    (void)ok;
}

/* ------------------------------------------------------------------ */
/* K4 Nur ein ABSOLUTE-Slot erlaubt                                  */
/* ------------------------------------------------------------------ */

static void test_k4_single_absolute(void)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* a = pl_factor_source_const(60.0f);
    PL_FactorSource* b = pl_factor_source_const(48.0f);
    PL_AnalysisFrame f = mk_frame(3);
    PL_FactorSlot sa, sb;
    PL_FactorSlot arr[2];
    PL_FactorResult r;
    int rc1, rc2, rcEval;

    if (c == NULL || a == NULL || b == NULL) {
        report("K4 create", 0, NULL);
        pl_factor_chain_destroy(&c);
        pl_factor_source_destroy(&a);
        pl_factor_source_destroy(&b);
        return;
    }

    sa.source = a; sa.kind = PL_SLOT_ABSOLUTE; sa.semitones = 0.0f;
    sb.source = b; sb.kind = PL_SLOT_ABSOLUTE; sb.semitones = 0.0f;

    pl_factor_chain_clear(c);
    rc1 = pl_factor_chain_set_slot(c, 0, &sa);
    rc2 = pl_factor_chain_set_slot(c, 1, &sb);

    report("K4 erster ABSOLUTE ok, zweiter abgelehnt",
           rc1 == PL_FACTOR_CHAIN_OK
           && rc2 == PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE, NULL);

    arr[0] = sa;
    arr[1] = sb;
    rcEval = pl_factor_combine_eval(arr, 2, &f, &r);
    report("K4 combine_eval mit zwei ABSOLUTE => Fehler, valid==0",
           rcEval == PL_FACTOR_CHAIN_ERR_MULTI_ABSOLUTE && r.valid == 0,
           NULL);

    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&a);
    pl_factor_source_destroy(&b);
}

/* ------------------------------------------------------------------ */
/* K5 Inaktive Slots                                                  */
/* ------------------------------------------------------------------ */

static void test_k5_inactive(void)
{
    PL_FactorChain* c1 = pl_factor_chain_create();
    PL_FactorChain* c2 = pl_factor_chain_create();
    PL_FactorSource* zero = pl_factor_source_const(0.0f);
    PL_AnalysisFrame f = mk_frame(4);
    PL_FactorSlot sZero, sNull;
    PL_FactorResult r1, r2;
    int ok;

    if (c1 == NULL || c2 == NULL || zero == NULL) {
        report("K5 create", 0, NULL);
        pl_factor_chain_destroy(&c1);
        pl_factor_chain_destroy(&c2);
        pl_factor_source_destroy(&zero);
        return;
    }

    sZero.source = zero; sZero.kind = PL_SLOT_OFFSET; sZero.semitones = 0.0f;
    sNull.source = NULL;  sNull.kind = PL_SLOT_OFFSET; sNull.semitones = 0.0f;

    pl_factor_chain_clear(c1);
    pl_factor_chain_set_slot(c1, 0, &sZero);

    pl_factor_chain_clear(c2);
    pl_factor_chain_set_slot(c2, 0, &sNull);
    pl_factor_chain_set_slot(c2, 1, &sZero);

    r1 = pl_factor_chain_eval(c1, &f);
    r2 = pl_factor_chain_eval(c2, &f);

    ok = report("K5 source==NULL traegt 0 bei (identisch zu 0 Halbton)",
                r1.valid == 1 && r2.valid == 1
                && fbits_eq(r1.factor, r2.factor)
                && fbits_eq(r1.semitones, r2.semitones)
                && fbits_eq(r1.factor, 1.0f), NULL);

    pl_factor_chain_destroy(&c1);
    pl_factor_chain_destroy(&c2);
    pl_factor_source_destroy(&zero);
    (void)ok;
}

/* ------------------------------------------------------------------ */
/* K6 valid==0 haelt den Faktor                                       */
/* ------------------------------------------------------------------ */

static void test_k6_valid0(void)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* abs = pl_factor_source_const(60.0f);
    PL_AnalysisFrame f = mk_frame(5);
    PL_FactorSlot s;
    PL_FactorResult r;
    float held = 1.234f;   /* vom Aufrufer gehaltener letzter Faktor */
    int ok;

    if (c == NULL || abs == NULL) {
        report("K6 create", 0, NULL);
        pl_factor_chain_destroy(&c);
        pl_factor_source_destroy(&abs);
        return;
    }

    /* "Unvoiced Input 2": die Basis-Quelle liefert kein Ergebnis. */
    pl_factor_source_const_set_valid(abs, 0);
    s.source = abs; s.kind = PL_SLOT_ABSOLUTE; s.semitones = 0.0f;
    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &s);

    r = pl_factor_chain_eval(c, &f);
    if (r.valid)
        held = r.factor;   /* Update nur bei valid */

    ok = report("K6 unvoiced Basis ohne Ergebnis => valid==0, Faktor bleibt",
                r.valid == 0 && fbits_eq(held, 1.234f), NULL);

    (void)ok;
    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&abs);
}

/* ------------------------------------------------------------------ */
/* K7 Determinismus / RT-Guard                                        */
/* ------------------------------------------------------------------ */

static void test_k7_determinism_rt(void)
{
    PL_FactorChain* c = pl_factor_chain_create();
    PL_FactorSource* a = pl_factor_source_const(4.0f);
    PL_FactorSource* b = pl_factor_source_const(-1.5f);
    PL_AnalysisFrame f = mk_frame(6);
    PL_FactorSlot sa, sb;
    PL_FactorResult r1, r2;
    int i, violations, ok;

    if (c == NULL || a == NULL || b == NULL) {
        report("K7 create", 0, NULL);
        pl_factor_chain_destroy(&c);
        pl_factor_source_destroy(&a);
        pl_factor_source_destroy(&b);
        return;
    }

    sa.source = a; sa.kind = PL_SLOT_OFFSET; sa.semitones = 4.0f;
    sb.source = b; sb.kind = PL_SLOT_OFFSET; sb.semitones = -1.5f;
    pl_factor_chain_clear(c);
    pl_factor_chain_set_slot(c, 0, &sa);
    pl_factor_chain_set_slot(c, 1, &sb);

    r1 = pl_factor_chain_eval(c, &f);
    r2 = pl_factor_chain_eval(c, &f);
    ok = report("K7 zweimal gleiche Eingabe => identisches Ergebnis",
                r1.valid == 1 && r2.valid == 1
                && fbits_eq(r1.factor, r2.factor)
                && fbits_eq(r1.semitones, r2.semitones)
                && r1.clamped == r2.clamped, NULL);

    pl_rt_guard_reset();
    pl_rt_guard_enter("factor_chain eval");
    for (i = 0; i < 1000; i++)
        (void)pl_factor_chain_eval(c, &f);
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    {
        char buf[160];
        snprintf(buf, sizeof(buf), "%d Verstoss/Verstoesse, Mechanismus=%s",
                 violations, pl_rt_guard_mechanism_name());
        report("K7 RT-Guard: Kette allokations-/lockfrei", violations == 0, buf);
    }

    (void)ok;
    pl_factor_chain_destroy(&c);
    pl_factor_source_destroy(&a);
    pl_factor_source_destroy(&b);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab komponierbare Faktor-Kette (WP-41)\n");
    test_k1_sum();
    test_k2_absolute_base();
    test_k3_clamp();
    test_k4_single_absolute();
    test_k5_inactive();
    test_k6_valid0();
    test_k7_determinism_rt();

    printf("\n%s (%d Pruefungen, %d Fehler)\n",
           (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_ran, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
