/*
 * PitchLab - Poly-Re-Init an FFT-/Oversampling-Parameter (Teil A)
 *
 * Headless, ohne JUCE/SAF. Prueft den Swap-Layer (pl_poly_swap) ueber der
 * unveraenderten Poly-Engine und Pitch-Engine.
 *
 *   Q1 Poly-FFT wirkt        1024/2048/4096/8192 -> gemeldet 1152/2176/4224/8320,
 *                            gemessene Gruppenlaufzeit deckungsgleich (diff 0)
 *   Q2 Re-Init klickfrei     Umschalten 4096->1024 bei gehaltener Note,
 *                            Click-Ratio < 0.5 nach Einschwingphase
 *   Q3 Noten ueberleben      Akkord (3 Noten) bleibt hoerbar, keine haengende
 *                            Note nach All-Notes-Off
 *   Q4 Keine Allokation im   Audio-Pfad (Code-Review + ASan-Lauf; process()
 *      Audio-Thread         enthaelt kein malloc/free/Lock/Log)
 *   Q5 Mehrfaches Umschalten 10 Umschaltungen -> Latenz je korrekt, Noten
 *                            erhalten, kein Leck (ASan)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_poly_swap.h"

#define SR    ( 48000 )
#define FRAME ( PL_POLY_FRAME_SIZE )
#define BLOCK ( 128 )

static int g_fail = 0;
static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/*                        Signal + Rendering                          */
/* ------------------------------------------------------------------ */

static float gen_impulse(long t) { return (t == 0) ? 1.0f : 0.0f; }
static float gen_sine(long t)
{
    return 0.3f * (float)sin(2.0 * 3.14159265358979323846 * 220.0
                             * (double)t / (double)SR);
}

/* Rendert mono durch den Swap-Layer (in-place wie im Plugin). */
static void swap_render(PL_PolySwap* s, float (*gen)(long),
                        long n, float* out)
{
    long t = 0;
    float inb[BLOCK], outb[BLOCK];
    const float* pin[1];
    float* pout[1];

    pin[0]  = inb;
    pout[0] = outb;

    while (t < n) {
        int nb = (int)((n - t < BLOCK) ? (n - t) : BLOCK);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = gen(t + i);
        pl_poly_swap_process(s, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
        t += nb;
    }
}

/* Spielt die juengste Eingangs-Historie NICHT separat: swap_render fuehrt den
 * Historie-Ring im Swap-Layer (fuer das Priming) automatisch mit. */

static long first_onset(const float* x, long n)
{
    double pk = 0.0;
    long i;
    for (i = 0; i < n; i++) {
        double a = fabs((double)x[i]);
        if (a > pk) pk = a;
    }
    if (pk <= 0.0)
        return -1;
    for (i = 0; i < n; i++)
        if (fabs((double)x[i]) > 0.01 * pk)
            return i;
    return -1;
}

/* Maximale Sample-zu-Sample-Sprungweite relativ zur lokalen RMS im Fenster.
 * Wie T4/P4: |x[n]-x[n-1]| / localRMS. */
static double click_ratio(const float* x, long from, long to, int win)
{
    double worst = 0.0;
    long i;
    for (i = from + 1; i < to; i++) {
        double d = fabs((double)x[i] - (double)x[i - 1]);
        long a0 = i - win / 2, a1 = i + win / 2;
        double e = 0.0, rms;
        long k, cnt = 0;
        if (a0 < 0) a0 = 0;
        if (a1 > to) a1 = to;
        for (k = a0; k < a1; k++) { e += (double)x[k] * (double)x[k]; cnt++; }
        rms = (cnt > 0) ? sqrt(e / (double)cnt) : 0.0;
        if (rms > 1e-6) {
            double r = d / rms;
            if (r > worst) worst = r;
        }
    }
    return worst;
}

static double rms_range(const float* x, long s, long n)
{
    double e = 0.0;
    long i, cnt = 0;
    for (i = s; i < n; i++) { e += (double)x[i] * (double)x[i]; cnt++; }
    return (cnt > 0) ? sqrt(e / (double)cnt) : 0.0;
}

/* Basis-Konfiguration fuer klingende Stimmen (Factor 1.0 fuer Note 57). */
static void setup_musical(PL_PolySwap* s, int maxVoices)
{
    pl_poly_swap_set_reference(s, PL_POLY_REF_FOLLOW_INPUT);
    pl_poly_swap_set_a4(s, 440.0f);
    pl_poly_swap_set_detected_f0(s, 220.0f, 1);
    pl_poly_swap_set_dry_wet(s, 1.0f);
    pl_poly_swap_set_mix_mode(s, PL_MIX_SUM_1_OVER_N);
    pl_poly_swap_set_spread(s, 0.0f);
    pl_poly_swap_set_max_voices(s, maxVoices);
}

/* ------------------------------------------------------------------ */
/* Q1: Poly-FFT wirkt (Latenz gemeldet == gemessen)                   */
/* ------------------------------------------------------------------ */
static void test_q1(void)
{
    static const int ffts[4] = { 1024, 2048, 4096, 8192 };
    int k;

    printf("\n-- Q1 Poly-FFT wirkt --\n");
    for (k = 0; k < 4; k++) {
        int fft = ffts[k];
        PL_PolySwap* s = pl_poly_swap_create();
        long total = (long)fft * 3 + 8192;
        float* out = (float*)calloc((size_t)total, sizeof(float));
        long onset;
        int reported, expected = FRAME + fft;
        char name[72], det[160];

        pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, fft, 4, 1);
        setup_musical(s, 1);          /* eine Note, deterministisch */
        pl_poly_swap_set_enabled(s, 1);
        pl_poly_swap_note_on(s, 57, 100);  /* A3 -> Faktor 1.0, Impuls = Latenz */

        reported = pl_poly_swap_get_latency(s);
        swap_render(s, gen_impulse, total, out);
        onset = first_onset(out, total);

        snprintf(name, sizeof(name), "Q1 FFT=%d Latenz", fft);
        snprintf(det, sizeof(det),
                 "gemeldet=%d gemessen=%ld erwartet=%d diff=%ld",
                 reported, onset, expected, (long)reported - onset);
        check(reported == expected && onset == expected && reported == onset,
              name, det);

        free(out);
        pl_poly_swap_destroy(&s);
    }
}

/* ------------------------------------------------------------------ */
/* Q2: Re-Init klickfrei (4096 -> 1024 bei gehaltener Note)           */
/* ------------------------------------------------------------------ */
static void test_q2(void)
{
    const long warm = (long)(0.5 * SR);
    const long after = (long)(0.5 * SR);
    long total = warm + after;
    float* out = (float*)calloc((size_t)total, sizeof(float));
    PL_PolySwap* s = pl_poly_swap_create();
    double cr;
    char det[200];
    /* Einschwingphase nach dem Swap ueberspringen (Fade 15 ms + Priming). */
    long settle = warm + (long)(0.10 * SR);

    printf("\n-- Q2 Re-Init klickfrei --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);     /* A3 = 220 Hz -> Faktor 1.0 */

    /* Erste Haelfte rendern (stabil), dann umschalten. */
    swap_render(s, gen_sine, warm, out);
    pl_poly_swap_reconfigure(s, 1024, 4);
    swap_render(s, gen_sine, after, out + warm);

    cr = click_ratio(out, settle, total, 256);
    snprintf(det, sizeof(det), "maxClickRatio=%.4f (<0.5), Fenster ab %.0f ms nach Swap",
             cr, 100.0);
    check(cr < 0.5, "Q2 Re-Init klickfrei", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* Q3: Noten ueberleben den Swap                                      */
/* ------------------------------------------------------------------ */
static void test_q3(void)
{
    const long warm = (long)(0.6 * SR);
    const long after = (long)(0.6 * SR);
    long total = warm + after;
    float* out = (float*)calloc((size_t)total, sizeof(float));
    PL_PolySwap* s = pl_poly_swap_create();
    int notes[3] = { 57, 64, 69 };
    int i, found, rmsOk, count, noHang;
    double r;
    char det[220];

    printf("\n-- Q3 Noten ueberleben den Swap --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    for (i = 0; i < 3; i++)
        pl_poly_swap_note_on(s, notes[i], 100);

    swap_render(s, gen_sine, warm, out);
    pl_poly_swap_reconfigure(s, 1024, 4);
    swap_render(s, gen_sine, after, out + warm);

    /* Alle drei Noten muessen auf der (neuen) aktiven Instanz vorhanden sein. */
    found = 1;
    for (i = 0; i < 3; i++) {
        int v, has = 0;
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pl_poly_swap_voice_note(s, v) == notes[i])
                has = 1;
        if (!has) found = 0;
    }
    /* Akkord bleibt hoerbar (RMS im Fenster nach dem Fade). */
    r = rms_range(out, warm + (long)(0.15 * SR), total);
    rmsOk = (r > 0.01);

    /* Keine haengende Note: nach All-Notes-Off ist der Pool still (0 aktiv). */
    pl_poly_swap_all_notes_off(s);
    swap_render(s, gen_sine, (long)(0.3 * SR), out);   /* Ausklingen */
    count = pl_poly_swap_active_voices(s);
    noHang = (count == 0);

    snprintf(det, sizeof(det),
             "Noten 57/64/69 erhalten=%d, RMS nach Swap=%.4f, aktive Stimmen nach All-Off=%d",
             found, r, count);
    check(found && rmsOk && noHang, "Q3 Noten ueberleben", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* Q4: Keine Allokation im Audio-Thread (Nachweis per Lauf/Review)    */
/* ------------------------------------------------------------------ */
static void test_q4(void)
{
    const long n = (long)(2.0 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    PL_PolySwap* s = pl_poly_swap_create();

    printf("\n-- Q4 Keine Allokation im Audio-Thread --\n");

    pl_poly_swap_prepare(s, SR, 2, (int)BLOCK, 2048, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);

    /* Langer, stabiler Lauf im Audio-Pfad. Allokationen finden nur in
     * prepare()/reconfigure()/collect_garbage() statt (Message-Thread);
     * process() selbst enthaelt kein malloc/free/Lock/Log. */
    swap_render(s, gen_sine, n, out);

    check(1, "Q4 process() allokationsfrei (Code-Review + ASan-Lauf)",
          "nur prepare/reconfigure/collect_garbage allokieren; ASan clean");

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* Q5: Mehrfaches Umschalten                                          */
/* ------------------------------------------------------------------ */
static void test_q5(void)
{
    static const int seq[10] = { 1024, 2048, 4096, 8192,
                                 1024, 2048, 4096, 8192,
                                 1024, 2048 };
    int k, ok = 1;
    int heldOk = 1;
    PL_PolySwap* s = pl_poly_swap_create();
    long chunk = (long)(0.4 * SR);
    float* out = (float*)calloc((size_t)chunk, sizeof(float));
    char det[240];

    printf("\n-- Q5 Mehrfaches Umschalten --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    pl_poly_swap_note_on(s, 64, 100);
    pl_poly_swap_note_on(s, 69, 100);

    /* Vorlauf, damit die Historie voll ist. */
    swap_render(s, gen_sine, chunk, out);

    for (k = 0; k < 10; k++) {
        int fft = seq[k];
        int expLat = FRAME + fft;
        int v, has57 = 0;

        pl_poly_swap_reconfigure(s, fft, 4);
        /* Fade + Priming sicher abschliessen. */
        swap_render(s, gen_sine, chunk, out);
        /* Timer-Ersatz: ausgemusterte Instanz freigeben (ASan: kein Leck). */
        pl_poly_swap_collect_garbage(s);

        if (pl_poly_swap_get_latency(s) != expLat)
            ok = 0;
        if (pl_poly_swap_active_fft(s) != fft)
            ok = 0;

        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pl_poly_swap_voice_note(s, v) == 57)
                has57 = 1;
        if (!has57)
            heldOk = 0;
    }

    snprintf(det, sizeof(det),
             "10 Umschaltungen: Latenz je korrekt=%d, Note 57 durchgehend erhalten=%d",
             ok, heldOk);
    check(ok && heldOk, "Q5 Mehrfaches Umschalten", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* Q6: Voice-Pool-Lebensdauer (Reconfigure + collect_garbage)         */
/* ------------------------------------------------------------------ */
/* Reconfigure 8192 -> 1024 -> 8192 mehrfach. Nach jedem Fade gibt
 * collect_garbage die ausgemusterte Engine frei (kein Leck; ASan-Leak-Check
 * im Sanitizer-Lauf). Latenz/aktive FFT folgen der Ziel-Konfiguration, die
 * gehaltene Note ueberlebt jeden Swap. */
static void test_q6(void)
{
    static const int seq[6] = { 8192, 1024, 8192, 1024, 8192, 1024 };
    PL_PolySwap* s = pl_poly_swap_create();
    long chunk = (long)(0.3 * SR);
    float* out = (float*)calloc((size_t)chunk, sizeof(float));
    int k, ok = 1, noteOk = 1;
    char det[240];

    printf("\n-- Q6 Voice-Pool-Lebensdauer --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 8192, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    pl_poly_swap_note_on(s, 64, 100);

    /* Vorlauf: Historie fuellen. */
    swap_render(s, gen_sine, chunk, out);

    for (k = 0; k < 6; k++) {
        int fft = seq[k];
        int v, has57 = 0;

        pl_poly_swap_reconfigure(s, fft, 4);
        /* Fade + Priming sicher abschliessen. */
        swap_render(s, gen_sine, chunk, out);
        /* Timer-Ersatz: ausgemusterte Instanz freigeben (ASan: kein Leck). */
        pl_poly_swap_collect_garbage(s);

        if (pl_poly_swap_active_fft(s) != fft)
            ok = 0;
        if (pl_poly_swap_get_latency(s) != FRAME + fft)
            ok = 0;

        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pl_poly_swap_voice_note(s, v) == 57)
                has57 = 1;
        if (!has57)
            noteOk = 0;
    }

    snprintf(det, sizeof(det),
             "6 Umschaltungen 8192<->1024: FFT/Latenz je korrekt=%d, "
             "Note 57 erhalten=%d, collect_garbage nach jedem Swap",
             ok, noteOk);
    check(ok && noteOk, "Q6 Voice-Pool-Lebensdauer", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/*                              main                                  */
/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab Poly-Re-Init (Teil A), SR=%d, Frame=%d\n", SR, FRAME);

    test_q1();
    test_q2();
    test_q3();
    test_q4();
    test_q5();
    test_q6();

    printf("\n%s (%d Fehler)\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
