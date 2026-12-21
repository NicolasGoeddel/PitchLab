/*
 * PitchLab - Selbsttest der RT-Alloc-/Lock-Trap (WP-02)
 *
 * Prueft die in tests/support/pl_rt_guard.{h,c} beschriebene Erfassung:
 *   (a) Allokation INNERHALB einer geschuetzten Region wird erkannt.
 *   (b) Allokation AUSSERHALB wird NICHT als Verstoss gemeldet.
 *   (c) Zaehler/Reset funktionieren.
 *   (d) Der Guard selbst allokiert in der Region nicht (Nachweis ueber
 *       denselben Mechanismus: waehrend einer Region werden nur Guard-APIs
 *       aufgerufen; danach muss der Zaehler 0 sein).
 * Zusaetzlich: Lock-Hook (pl_rt_guard_note_lock) und Verschachtelung.
 *
 * Ist kein Trap-Mechanismus einkompiliert (PL_RT_CHECK=OFF), meldet der Test
 * ein SKIP mit klarer Begruendung und endet erfolgreich (kein stilles
 * "nichts geprueft").
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_rt_guard.h"

static int g_fails = 0;

/* Verhindert, dass der Optimierer ein malloc/free-Paar ohne beobachtbare
 * Wirkung eliminiert (sonst wuerde der Trap nichts zu sehen bekommen).
 * Ein Store an eine volatile Variable laesst den Zeiger entwischen. */
static void* volatile g_alloc_sink = NULL;

static void expect(int cond, const char* msg)
{
    printf("[%s] %s\n", cond ? "PASS" : "FAIL", msg);
    if (!cond)
        g_fails++;
}

int main(void)
{
    printf("PitchLab RT-Guard-Selbsttest\n");
    printf("Mechanismus: %s\n", pl_rt_guard_mechanism_name());

    if (!pl_rt_guard_mechanism_available()) {
        printf("SKIP: Kein Trap-Mechanismus verfuegbar (%s)\n",
               pl_rt_guard_mechanism_name());
        printf("SKIP: rt_guard - es wurde NICHTS geprueft (kein --wrap-Linker "
               "oder PL_RT_CHECK=OFF)\n");
        return 0;   /* SKIP ist kein Fehler */
    }

    /* ---- (b) Allokation ausserhalb der Region: kein Verstoss ---- */
    pl_rt_guard_reset();
    {
        void* p = malloc(64);
        g_alloc_sink = p;   /* Zeiger entwischt -> Allokation bleibt erhalten */
        free(p);
    }
    expect(pl_rt_guard_violation_count() == 0,
           "(b) Allokation ausserhalb wird nicht als Verstoss gemeldet");

    /* ---- (a) malloc innerhalb: erkannt ---- */
    pl_rt_guard_reset();
    {
        void* p;
        pl_rt_guard_enter("inside-malloc");
        p = malloc(64);
        g_alloc_sink = p;
        pl_rt_guard_exit();
        free(p);
    }
    expect(pl_rt_guard_violation_count() == 1,
           "(a) malloc innerhalb einer Region wird erkannt");
    {
        const char* ph = NULL;
        const char* kd = NULL;
        if (pl_rt_guard_violation_at(0, &ph, &kd)) {
            expect(ph != NULL && strcmp(ph, "inside-malloc") == 0,
                   "(a) gespeicherte Phase ist korrekt");
            expect(kd != NULL && strcmp(kd, "malloc") == 0,
                   "(a) gespeicherte Art ist 'malloc'");
        } else {
            expect(0, "(a) Verstoss ist auslesbar");
        }
    }

    /* ---- (a) calloc + realloc + free innerhalb: drei Verstoesse ---- */
    pl_rt_guard_reset();
    {
        void* p;
        pl_rt_guard_enter("inside-multi");
        p = calloc(4, 8);
        p = realloc(p, 128);
        free(p);
        pl_rt_guard_exit();
    }
    expect(pl_rt_guard_violation_count() == 3,
           "(a) calloc/realloc/free innerhalb werden erkannt (3)");

    /* ---- Aligned-Alloc ausserhalb: kein Verstoss ---- */
    pl_rt_guard_reset();
    {
        void* p1 = aligned_alloc(64, 128);
        void* p2 = NULL;
        int rc = posix_memalign(&p2, 64, 128);
        g_alloc_sink = p1;
        g_alloc_sink = p2;
        (void)rc;
        free(p1);
        free(p2);
    }
    expect(pl_rt_guard_violation_count() == 0,
           "(a) aligned_alloc/posix_memalign ausserhalb kein Verstoss");

    /* ---- Aligned-Alloc innerhalb: erkannt ---- */
    pl_rt_guard_reset();
    {
        void* p1;
        void* p2 = NULL;
        int rc;
        pl_rt_guard_enter("inside-aligned");
        p1 = aligned_alloc(64, 128);
        g_alloc_sink = p1;
        rc = posix_memalign(&p2, 64, 128);
        g_alloc_sink = p2;
        pl_rt_guard_exit();
        free(p1);
        if (p2 != NULL)
            free(p2);
        expect(rc == 0, "(a) posix_memalign erfolgreich");
    }
    expect(pl_rt_guard_violation_count() == 2,
           "(a) aligned_alloc + posix_memalign innerhalb erkannt (2)");

    /* ---- Lock-Hook innerhalb ---- */
    pl_rt_guard_reset();
    pl_rt_guard_enter("lock-phase");
    pl_rt_guard_note_lock("dummy-mutex");
    pl_rt_guard_exit();
    expect(pl_rt_guard_violation_count() == 1,
           "(lock) note_lock innerhalb wird als Verstoss gemeldet");
    expect(pl_rt_guard_lock_count() == 1, "(lock) lock_count == 1");
    {
        const char* w = NULL;
        if (pl_rt_guard_lock_at(0, &w))
            expect(w != NULL && strcmp(w, "dummy-mutex") == 0,
                   "(lock) gespeicherter Name ist korrekt");
        else
            expect(0, "(lock) Lock-Eintrag ist auslesbar");
    }

    /* ---- Lock-Hook ausserhalb: No-Op ---- */
    pl_rt_guard_reset();
    pl_rt_guard_note_lock("outside");
    expect(pl_rt_guard_violation_count() == 0,
           "(lock) note_lock ausserhalb einer Region wird ignoriert");

    /* ---- (c) Zaehler und Reset ---- */
    pl_rt_guard_reset();
    pl_rt_guard_enter("reset-test");
    {
        void* p = malloc(1);
        g_alloc_sink = p;
        free(p);
    }
    pl_rt_guard_exit();
    expect(pl_rt_guard_violation_count() >= 1,
           "(c) Zaehler ist vor dem Reset > 0");
    pl_rt_guard_reset();
    expect(pl_rt_guard_violation_count() == 0,
           "(c) Reset setzt den Zaehler auf 0");

    /* ---- (d) Guard selbst allokiert in der Region nicht ---- */
    pl_rt_guard_reset();
    pl_rt_guard_enter("guard-internal");
    {
        int c;
        const char* ph = NULL;
        const char* kd = NULL;

        c = pl_rt_guard_violation_count();
        (void)pl_rt_guard_violation_at(0, &ph, &kd);
        (void)pl_rt_guard_lock_count();
        (void)pl_rt_guard_lock_at(0, NULL);
        (void)pl_rt_guard_mechanism_name();
        (void)pl_rt_guard_mechanism_available();
        (void)pl_rt_guard_depth();

        /* Kein printf innerhalb der Region (wuerde libc-interne Allokation
         * anregen); Ergebnis wird nach exit geprueft. */
        if (c != 0)
            g_fails++;
    }
    pl_rt_guard_exit();
    expect(pl_rt_guard_violation_count() == 0,
           "(d) Guard-interne Aufrufe allokieren nicht (keine Selbstverstoesse)");

    /* ---- Verschachtelung ---- */
    pl_rt_guard_reset();
    pl_rt_guard_enter("outer");
    pl_rt_guard_enter("inner");
    {
        void* p = malloc(1);
        g_alloc_sink = p;
        free(p);   /* malloc + free innerhalb -> 2 Verstoesse */
    }
    pl_rt_guard_exit();
    pl_rt_guard_exit();
    expect(pl_rt_guard_depth() == 0, "(nest) Tiefe ist nach exit wieder 0");
    expect(pl_rt_guard_violation_count() == 2,
           "(nest) malloc+free in verschachtelter Region erkannt (2)");

    printf("\n%s (%d Fehler)\n", (g_fails == 0) ? "ALLE PASS" : "FEHLER",
           g_fails);
    return (g_fails == 0) ? 0 : 1;
}
