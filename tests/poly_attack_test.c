/*
 * PitchLab - Attack nach Pause: veralteter Pitch-Faktor (Regressionstest)
 *
 * Reproduziert den vom Nutzer gefundenen Bug im MIDI_POLY-Betrieb:
 * Eine per MIDI gehaltene Note klingt durchgehend; der Sänger singt
 * abwechselnd eine tiefe und eine hoehere Note (Oktavsprung) mit kurzen
 * Pausen. Waehrend der Pause ist die Detection "unvoiced" und der zuletzt
 * gueltige Pitch-Faktor wird eingefroren. Beim naechsten Attack griff
 * bisher der Oktav-Ausreisser-Schutz (Sprung > 11 Halbtoene gegen die
 * GEMERKTE Tonhoehe von VOR der Pause) -> die neue Tonhoehe wurde erst
 * nach 3 Analyse-Frames uebernommen; solange klang der ALTE Faktor.
 *
 * Erwartung (korrekt): Der erste Ton nach einer echten Pause bekommt sofort
 * den richtigen Faktor (die gemerkte Tonhoehe ist nach der Pause verfallen).
 * Der Oktav-Schutz bleibt INNERHALB von laufendem Gesang erhalten.
 *
 * Der Faktor wird direkt ueber pl_poly_engine_set_detected_f0() simuliert
 * (keine echte Detection noetig) - deterministisch und headless.
 *
 * Testname im ctest: poly_attack
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_poly_engine.h"

#define SR      ( 48000 )
#define BLK     ( 256 )
#define PL_T_PI ( 3.14159265358979323846 )

/* MIDI-Note 48 = C3 (gehalten). Gesungen: C2 (65.406 Hz) und C3 (130.813 Hz).
 * Target Note + Pitch Snap 0 % liefert fuer C2 den Faktor 2.0 und fuer C3
 * den Faktor 1.0. */
#define HELD_NOTE   ( 48 )
#define F0_C2       ( 65.40639f )
#define F0_C3       ( 130.81278f )

static int g_fail = 0;
static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static float gen_sine(long t)
{
    return 0.3f * (float)sin(2.0 * PL_T_PI * 130.81278 * (double)t / (double)SR);
}

static PL_PolyEngine* make_engine(void)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_prepare(e, SR, 1, BLK);
    pl_poly_engine_set_max_voices(e, 1);
    pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    return e;
}

static void render_blocks(PL_PolyEngine* e, int nBlocks, long* t)
{
    int b, i;
    float inb[BLK], outb[BLK];
    const float* pin[1];
    float* pout[1];
    pin[0] = inb;
    pout[0] = outb;
    for (b = 0; b < nBlocks; b++) {
        for (i = 0; i < BLK; i++)
            inb[i] = gen_sine(*t + i);
        *t += BLK;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, BLK);
    }
}

/* A1: Nach unvoiced-Pause + Oktavsprung muss der ERSTE voiced-Block den
 * neuen Faktor (1.0) bringen, nicht den eingefrorenen alten (2.0). */
static void test_a1(void)
{
    PL_PolyEngine* e = make_engine();
    long t = 0;
    float sfMid, sfAttack;
    char d[260];
    int ok;

    pl_poly_engine_note_on(e, HELD_NOTE, 100);

    /* Phase "C2 gesungen" -> Faktor 2.0 einschwingen. */
    pl_poly_engine_set_detected_f0(e, F0_C2, 1);
    render_blocks(e, 20, &t);
    sfMid = pl_poly_engine_voice_smoothed_factor(e, 0);

    /* Pause: 12 Bloecke unvoiced (deutlich laenger als die Reset-Schwelle). */
    {
        int b;
        for (b = 0; b < 12; b++) {
            pl_poly_engine_set_detected_f0(e, 0.0f, 0);
            render_blocks(e, 1, &t);
        }
    }

    /* Attack: C3 gesungen (Oktavsprung). */
    pl_poly_engine_set_detected_f0(e, F0_C3, 1);
    render_blocks(e, 1, &t);
    sfAttack = pl_poly_engine_voice_smoothed_factor(e, 0);

    ok = (fabsf(sfMid - 2.0f) < 0.15f)
      && (fabsf(sfAttack - 1.0f) < 0.15f);
    snprintf(d, sizeof(d),
             "Faktor C2=%.3f (soll ~2.0), erster Block nach Attack=%.3f (soll ~1.0)",
             sfMid, sfAttack);
    check(ok, "A1 Attack nach Pause: sofortiger neuer Faktor", d);

    pl_poly_engine_destroy(&e);
}

/* A2: Innerhalb von laufendem Gesang (kein unvoiced dazwischen) bleibt der
 * Oktav-Schutz aktiv: ein echter Oktav-Ausreisser der Detection wird erst
 * nach mehreren Frames uebernommen (kein sofortiger Sprung). */
static void test_a2(void)
{
    PL_PolyEngine* e = make_engine();
    long t = 0;
    float sfAfterOne;
    char d[220];
    int ok;

    pl_poly_engine_note_on(e, HELD_NOTE, 100);

    /* Laufend C2 (voiced), einschwingen. */
    pl_poly_engine_set_detected_f0(e, F0_C2, 1);
    render_blocks(e, 20, &t);

    /* Direkter Oktavsprung OHNE unvoiced dazwischen -> Oktav-Schutz aktiv. */
    pl_poly_engine_set_detected_f0(e, F0_C3, 1);
    render_blocks(e, 1, &t);
    sfAfterOne = pl_poly_engine_voice_smoothed_factor(e, 0);

    /* Schutz soll greifen: nach EINEM Block noch NICHT auf 1.0 gesprungen. */
    ok = (fabsf(sfAfterOne - 2.0f) < 0.15f);
    snprintf(d, sizeof(d),
             "laufender Oktavsprung: Faktor nach 1 Block=%.3f (soll noch ~2.0, Schutz aktiv)",
             sfAfterOne);
    check(ok, "A2 Oktav-Schutz bei laufendem Gesang erhalten", d);

    pl_poly_engine_destroy(&e);
}

int main(void)
{
    printf("PitchLab Poly-Attack-Tests (A1-A2), SR=%d\n", SR);
    test_a1();
    test_a2();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
