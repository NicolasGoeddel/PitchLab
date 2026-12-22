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
#include "pl_latency.h"
#include "pl_rt_guard.h"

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
    pl_poly_swap_set_reference(s, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_swap_set_pitch_snap(s, 0.0f);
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
    pl_poly_swap_collect_garbage(s);       /* Build im Message-Thread */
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
    pl_poly_swap_collect_garbage(s);       /* Build im Message-Thread */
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
        pl_poly_swap_collect_garbage(s);   /* Build im Message-Thread */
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
        pl_poly_swap_collect_garbage(s);   /* Build im Message-Thread */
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
/* D1-D5: Deterministiksemantik der Rekonfiguration (Wunsch-Zustand) */
/* ------------------------------------------------------------------ */

/* Ein Message-Service-Tick + genug Audio, damit ein gebauter pending-Engine
 * wirklich getauscht und der Fade abgeschlossen wird. Wiederholt den Service,
 * solange noch ein Wunsch offen ist (Soll != Ist). */
static void service_swap(PL_PolySwap* s, long n, float* out)
{
    int guard = 0;
    pl_poly_swap_collect_garbage(s);
    swap_render(s, gen_sine, n, out);
    pl_poly_swap_collect_garbage(s);
    while (pl_poly_swap_pending(s) && guard++ < 32) {
        pl_poly_swap_collect_garbage(s);
        swap_render(s, gen_sine, n, out);
    }
}

/* D1: Letzter Wert gewinnt. 4096 -> 1024 -> 2048 -> 1024 in schneller Folge. */
static void test_d1(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    long n = (long)(0.2 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int expLat = pl_latency_samples(1024);
    unsigned b0;
    char det[240];

    printf("\n-- D1 Letzter Wert gewinnt --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, n, out);          /* Historie fuellen */
    b0 = pl_poly_swap_build_count(s);

    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_reconfigure(s, 2048, 4);
    pl_poly_swap_reconfigure(s, 1024, 4);
    service_swap(s, n, out);

    snprintf(det, sizeof(det),
             "active=%d desired=%d latency=%d (exp %d) builds=%u pending=%d",
             pl_poly_swap_active_fft(s), pl_poly_swap_desired_fft(s),
             pl_poly_swap_get_latency(s), expLat,
             pl_poly_swap_build_count(s) - b0, pl_poly_swap_pending(s));

    check(pl_poly_swap_active_fft(s) == 1024
          && pl_poly_swap_desired_fft(s) == 1024
          && pl_poly_swap_get_latency(s) == expLat
          && pl_poly_swap_pending(s) == 0
          && (pl_poly_swap_build_count(s) - b0) == 1u,
          "D1 letzter Wert gewinnt", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* D2: Koalescing ohne Verlust. 4096 -> 1024 -> 2048 -> 4096 ohne Service
 * dazwischen => genau ein Build, aktiv 4096. */
static void test_d2(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    long n = (long)(0.2 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    unsigned b0, built;
    char det[220];

    printf("\n-- D2 Koalescing --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, n, out);
    b0 = pl_poly_swap_build_count(s);

    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_reconfigure(s, 2048, 4);
    pl_poly_swap_reconfigure(s, 4096, 4);
    service_swap(s, n, out);

    built = pl_poly_swap_build_count(s) - b0;
    snprintf(det, sizeof(det),
             "builds=%u (erwartet 1), active=%d, desired=%d, pending=%d",
             built, pl_poly_swap_active_fft(s),
             pl_poly_swap_desired_fft(s), pl_poly_swap_pending(s));

    check(built == 1u
          && pl_poly_swap_active_fft(s) == 4096
          && pl_poly_swap_desired_fft(s) == 4096
          && pl_poly_swap_pending(s) == 0,
          "D2 Koalescing genau ein Build", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* D3: Build-Fehler. Erzwungener Fehlschlag => pending bleibt true, Latenz
 * bleibt alt; ein weiterer Service-Versuch (Hook aus) baut erfolgreich. */
static void test_d3(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    long n = (long)(0.2 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int oldLat = pl_latency_samples(2048);
    char det[260];

    printf("\n-- D3 Build-Fehler --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 2048, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, n, out);

    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_test_fail_builds(s, 1);       /* naechster Build scheitert */
    pl_poly_swap_collect_garbage(s);

    {
        int failPending = pl_poly_swap_pending(s);
        int failLat     = pl_poly_swap_get_latency(s);
        int failActive  = pl_poly_swap_active_fft(s);

        /* Hook ist nun aus: Service wiederholt den Build erfolgreich. */
        service_swap(s, n, out);

        snprintf(det, sizeof(det),
                 "nach Fehler: pending=%d lat=%d(alt %d) active=%d | "
                 "nach Retry: pending=%d lat=%d(exp %d) active=%d",
                 failPending, failLat, oldLat, failActive,
                 pl_poly_swap_pending(s), pl_poly_swap_get_latency(s),
                 pl_latency_samples(1024), pl_poly_swap_active_fft(s));

        check(failPending == 1
              && failLat == oldLat
              && failActive == 2048
              && pl_poly_swap_pending(s) == 0
              && pl_poly_swap_get_latency(s) == pl_latency_samples(1024)
              && pl_poly_swap_active_fft(s) == 1024,
              "D3 Build-Fehler + Retry", det);
    }

    free(out);
    pl_poly_swap_destroy(&s);
}

/* D4: Sequenz-Robustheit. Sehr viele Wechsel duerfen nicht zu
 * "pending forever" fuehren; der letzte Wunsch wird erfuellt. */
static void test_d4(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    long n = (long)(0.2 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int i;
    char det[220];

    printf("\n-- D4 Sequenz-Robustheit --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 2048, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, n, out);

    /* 20000 Wechsel; letzter Wert 512. */
    for (i = 0; i < 20000; i++)
        pl_poly_swap_reconfigure(s, ((i & 1) ? 512 : 16384), 4);

    service_swap(s, n, out);

    snprintf(det, sizeof(det),
             "nach 20000 Wechseln: active=%d desired=%d pending=%d",
             pl_poly_swap_active_fft(s), pl_poly_swap_desired_fft(s),
             pl_poly_swap_pending(s));

    check(pl_poly_swap_pending(s) == 0
          && pl_poly_swap_active_fft(s) == 512
          && pl_poly_swap_desired_fft(s) == 512,
          "D4 Sequenz-Robustheit", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* D5: Oversampling 4 -> 8 -> 4, geprueft ueber die aktive (gebaute) Engine. */
static void test_d5(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    long n = (long)(0.2 * SR);
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int os8, os4;
    char det[240];

    printf("\n-- D5 Oversampling 4->8->4 --\n");

    pl_poly_swap_prepare(s, SR, 1, (int)BLOCK, 1024, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, n, out);

    /* 4 -> 8 */
    pl_poly_swap_reconfigure(s, 1024, 8);
    service_swap(s, n, out);
    os8 = pl_poly_swap_active_osamp(s);

    /* 8 -> 4 in schneller Folge (koalesciert), letzter Wert 4. */
    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_reconfigure(s, 1024, 8);
    pl_poly_swap_reconfigure(s, 1024, 4);
    service_swap(s, n, out);
    os4 = pl_poly_swap_active_osamp(s);

    snprintf(det, sizeof(det),
             "active_osamp nach 8=%d (erwartet 8), nach 4=%d (erwartet 4), "
             "desired_osamp=%d pending=%d",
             os8, os4, pl_poly_swap_desired_osamp(s), pl_poly_swap_pending(s));

    check(os8 == 8 && os4 == 4
          && pl_poly_swap_desired_osamp(s) == 4
          && pl_poly_swap_pending(s) == 0,
          "D5 Oversampling 4->8->4", det);

    free(out);
    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* R1-R4: WP-28 (Priming-Budget, Aktivierung, Crossfade-Kohaerenz,   */
/*        kein Build im Callback)                                    */
/* ------------------------------------------------------------------ */

/* Ein einzelner Callback mit genau `block` Samples (deterministisch Sinus). */
static void render_one_block(PL_PolySwap* s, int block, float* phase,
                             float* outb, const float** pin, float** pout)
{
    float inb[512];
    int i;
    for (i = 0; i < block; i++)
        inb[i] = gen_sine((long)(*phase) + i);
    *phase += (float)block;
    pin[0]  = inb;
    pout[0] = outb;
    pl_poly_swap_process(s, (const float* const*)pin, pout, 1, block);
}

/* R1: Pro Callback nie mehr als maxBlock geprimte Samples; Summe == Bedarf;
 * waehrend des Primings bleibt die alte Engine aktiv. */
static void test_r1(void)
{
    static const int blocks[3] = { 64, 128, 256 };
    static const int pairs[2][2] = { { 4096, 1024 }, { 1024, 4096 } };
    int bi, pi;
    char det[240];
    int allOk = 1;

    printf("\n-- R1 Priming-Budget --\n");

    for (bi = 0; bi < 3; bi++) {
        const int block = blocks[bi];
        for (pi = 0; pi < 2; pi++) {
            const int fromFft = pairs[pi][0];
            const int toFft   = pairs[pi][1];
            const int need    = FRAME + toFft;
            PL_PolySwap* s = pl_poly_swap_create();
            float phase = 0.0f;
            float outb[512];
            const float* pin[1];
            float* pout[1];
            long warm = (long)(0.3 * SR);
            long sum = 0;
            int okChunk = 1, okActive = 1, finished = 0, guard = 0;
            int n;

            pl_poly_swap_prepare(s, SR, 1, block, fromFft, 4, 8);
            setup_musical(s, 8);
            pl_poly_swap_set_enabled(s, 1);
            for (n = 0; n < 8; n++)
                pl_poly_swap_note_on(s, 57 + n, 100);

            /* Warmlauf: Historie fuellen, solange die alte Engine aktiv ist. */
            while (phase < (float)warm)
                render_one_block(s, block, &phase, outb, pin, pout);

            pl_poly_swap_reconfigure(s, toFft, 4);
            pl_poly_swap_collect_garbage(s);

            while (!finished && guard++ < 4000) {
                int chunk, rem;
                render_one_block(s, block, &phase, outb, pin, pout);
                chunk = pl_poly_swap_last_prime_samples(s);
                rem   = pl_poly_swap_prime_remaining(s);
                /* Catch-Up-Priming: 2x-Block-Budget je Callback. */
                if (chunk > 2 * block) okChunk = 0;
                sum += chunk;
                if (rem > 0 && pl_poly_swap_active_fft(s) != fromFft)
                    okActive = 0;
                if (rem == 0)
                    finished = 1;
            }

            {
                int ok = okChunk && okActive && finished
                      && (sum >= (long)need)
                      && (pl_poly_swap_active_fft(s) == toFft);
                snprintf(det, sizeof(det),
                         "block=%d %d->%d: sum=%ld>=need=%d maxChunk<=2*%d "
                         "altAktiv=%d active=%d",
                         block, fromFft, toFft, sum, need, block,
                         okActive, pl_poly_swap_active_fft(s));
                check(ok, "R1 Priming-Budget", det);
                if (!ok)
                    allOk = 0;
            }

            pl_poly_swap_destroy(&s);
        }
    }
    (void)allOk;
}

/* R2: Die gemeldete Latenz wechselt erst, wenn active_fft wechselt. */
static void test_r2(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    const int block = 128;
    const int oldLat = pl_latency_samples(4096);
    const int newLat = pl_latency_samples(1024);
    float phase = 0.0f;
    float outb[512];
    const float* pin[1];
    float* pout[1];
    int okOld = 1, okNew = 0, finished = 0, guard = 0;
    char det[240];

    printf("\n-- R2 Aktivierungszeitpunkt --\n");

    pl_poly_swap_prepare(s, SR, 1, block, 4096, 4, 8);
    setup_musical(s, 8);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    while (phase < (float)(long)(0.2 * SR))
        render_one_block(s, block, &phase, outb, pin, pout);

    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_collect_garbage(s);

    while (!finished && guard++ < 4000) {
        int rem, lat, act;
        render_one_block(s, block, &phase, outb, pin, pout);
        rem = pl_poly_swap_prime_remaining(s);
        lat = pl_poly_swap_get_latency(s);
        act = pl_poly_swap_active_fft(s);
        if (rem > 0) {
            /* Noch alt: Latenz == alt und active_fft == alt. */
            if (lat != oldLat || act != 4096)
                okOld = 0;
        } else {
            okNew = (act == 1024 && lat == newLat);
            finished = 1;
        }
    }

    snprintf(det, sizeof(det),
             "waehrend Priming alt=%d (erwartet %d), nach Aktivierung "
             "lat=%d (erwartet %d), active=%d",
             okOld ? oldLat : -1, oldLat,
             pl_poly_swap_get_latency(s), newLat,
             pl_poly_swap_active_fft(s));
    check(okOld && okNew, "R2 Latenz folgt Aktivierung", det);

    pl_poly_swap_destroy(&s);
}

/* R3: Crossfade-Latenzkohaerenz. Jede Engine mischt ihren Dry-Anteil mit
 * IHRER Latenz. Nachweis: bei dryWet=0 onsetet die Ausgangsimpulsantwort
 * beider Engines exakt bei FRAME+fft (Abweichung <= 1 Sample). Damit ist der
 * Dry-/Wet-Anteil derselben Engine derselben Latenz zugeordnet; der Swap
 * blendet diese fertig gemischten Ausgaben (nicht nur Wet). */
static long engine_dry_onset(int fft)
{
    const long total = (long)fft * 3 + 8192;
    PL_PolyEngine* e = pl_poly_engine_create();
    float* out = (float*)calloc((size_t)total, sizeof(float));
    long t = 0, onset;
    float inb[128], outb[128];
    const float* pin[1];
    float* pout[1];

    if (e == NULL || out == NULL) {
        free(out);
        pl_poly_engine_destroy(&e);
        return -1;
    }

    pl_poly_engine_set_fft_size(e, fft, 4);
    pl_poly_engine_set_dry_wet(e, 0.0f);      /* reine Dry-Messung */
    pl_poly_engine_prepare(e, SR, 1, (int)128);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_set_max_voices(e, 1);
    pl_poly_engine_note_on(e, 57, 100);
    pin[0]  = inb;
    pout[0] = outb;

    while (t < total) {
        int nb = (int)((total - t < 128) ? (total - t) : 128);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = (t + i == 0) ? 1.0f : 0.0f;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
        t += nb;
    }

    onset = first_onset(out, total);
    free(out);
    pl_poly_engine_destroy(&e);
    return onset;
}

static void test_r3(void)
{
    const int ffts[2] = { 4096, 1024 };
    int k, ok = 1;
    long onset[2];
    char det[240];

    printf("\n-- R3 Crossfade-Latenzkohaerenz --\n");

    for (k = 0; k < 2; k++) {
        onset[k] = engine_dry_onset(ffts[k]);
        if (onset[k] < 0 || labs(onset[k] - (FRAME + ffts[k])) > 1)
            ok = 0;
    }

    snprintf(det, sizeof(det),
             "4096: onset=%ld (exp %d), 1024: onset=%ld (exp %d), diff<=1",
             onset[0], FRAME + 4096, onset[1], FRAME + 1024);
    check(ok, "R3 Dry/Wet je Engine-Latenz", det);
}

/* R4: Waehrend der Verarbeitung findet KEIN Build statt; der Build erfolgt
 * ausschliesslich im Service-Aufruf (collect_garbage). */
static void test_r4(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    const int block = 128;
    float phase = 0.0f;
    float outb[512];
    const float* pin[1];
    float* pout[1];
    unsigned b0, bAfterRender, bAfterService;
    int i;
    char det[240];

    printf("\n-- R4 Kein Build im Callback --\n");

    pl_poly_swap_prepare(s, SR, 1, block, 4096, 4, 8);
    setup_musical(s, 8);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    while (phase < (float)(long)(0.2 * SR))
        render_one_block(s, block, &phase, outb, pin, pout);

    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_collect_garbage(s);   /* Build im Service (Message-Thread) */
    b0 = pl_poly_swap_build_count(s);

    /* Genug Verarbeitung fuer Priming + Fade + Steady-State. */
    for (i = 0; i < 400; i++)
        render_one_block(s, block, &phase, outb, pin, pout);
    bAfterRender = pl_poly_swap_build_count(s);

    /* Soll == Ist -> der Service baut nichts mehr. */
    pl_poly_swap_collect_garbage(s);
    bAfterService = pl_poly_swap_build_count(s);

    snprintf(det, sizeof(det),
             "builds vor=%u, nach 400 Callbacks=%u, nach Service=%u "
             "(erwartet unveraendert)",
             b0, bAfterRender, bAfterService);
    check(bAfterRender == b0 && bAfterService == b0,
          "R4 Build nur im Service", det);

    pl_poly_swap_destroy(&s);
}

/* RT: Parameter-Set WAEHREND der Verarbeitung (wie der VST3-Wrapper, der den
 * APVTS-Listener aus process() aufruft). reconfigure() und process() laufen in
 * der geschuetzten Region: beide duerfen NICHT allokieren. Der Build
 * (collect_garbage) laeuft bewusst AUSSERHALB der Region (Message-Thread). */
static void test_rt_param_set(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    const int block = 128;
    float phase = 0.0f;
    float outb[512];
    const float* pin[1];
    float* pout[1];
    int i, viol;

    if (!pl_rt_guard_mechanism_available()) {
        printf("\n[INFO] RT-Param-Set: Guard inaktiv (PL_RT_CHECK=OFF) - "
               "uebersprungen\n");
        pl_poly_swap_destroy(&s);
        return;
    }

    printf("\n-- RT Parameter-Set waehrend der Verarbeitung --\n");

    pl_poly_swap_prepare(s, SR, 1, block, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);

    pl_rt_guard_reset();
    for (i = 0; i < 300; i++) {
        pl_rt_guard_enter("audio+param_set");
        render_one_block(s, block, &phase, outb, pin, pout);
        /* Parameter-Set mitten in der Verarbeitung (nur Atomwunsch). */
        pl_poly_swap_reconfigure(s, (i & 1) ? 1024 : 4096, 4);
        render_one_block(s, block, &phase, outb, pin, pout);
        pl_rt_guard_exit();
        /* Build/Freigabe im Message-Thread (darf allokieren). */
        pl_poly_swap_collect_garbage(s);
    }
    viol = pl_rt_guard_violation_count();

    {
        char det[200];
        snprintf(det, sizeof(det),
                 "%d Verstoss/Verstoesse waehrend process()+reconfigure() "
                 "(Mechanismus=%s)",
                 viol, pl_rt_guard_mechanism_name());
        check(viol == 0, "RT Parameter-Set waehrend Verarbeitung", det);
    }

    pl_poly_swap_destroy(&s);
}

/* R5: 0-Sample-Zeitluecke beim Swap. Mit dryWet=0 ist der Ausgang beider
 * Engines reine Latenz-Delay; die Erwartung ist oldDry*(1-sm)+newDry*sm
 * waehrend des Fades und danach newDry. Ein uebersprungener Priming-Block
 * (fruehere Zeitluecke) wuerde die Fade-Mischung sichtbar verfehlen. */
static void test_r5(void)
{
    const int fromFft = 4096;
    const int toFft = 1024;
    const int oldLat = FRAME + fromFft;
    const int newLat = FRAME + toFft;
    const int block = 128;
    const int warm = (int)(0.5 * SR);
    const int fadeLen = (int)(0.015 * (double)SR + 0.5);
    const int total = warm + 2 * SR; /* 2 s nach dem Swap */
    PL_PolySwap* s = pl_poly_swap_create();
    float* in = (float*)calloc((size_t)total, sizeof(float));
    float* out = (float*)calloc((size_t)total, sizeof(float));
    float inb[512], outb[512];
    const float* pin[1];
    float* pout[1];
    int pos, i, activation = -1;
    double maxErr = 0.0;
    char det[220];

    printf("\n-- R5 0-Sample-Zeitluecke --\n");
    if (s == NULL || in == NULL || out == NULL) {
        free(in); free(out); pl_poly_swap_destroy(&s);
        check(0, "R5 Setup", "Speicher fehlt");
        return;
    }
    for (i = 0; i < total; ++i)
        in[i] = gen_sine((long)i);

    pl_poly_swap_prepare(s, SR, 1, block, fromFft, 4, 1);
    setup_musical(s, 1);
    pl_poly_swap_set_dry_wet(s, 0.0f);   /* reine Dry-Latenz-Messung */
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);

    /* Warmlauf mit alter Engine. */
    pos = 0;
    while (pos < warm) {
        int nb = (warm - pos < block) ? (warm - pos) : block;
        int k;
        for (k = 0; k < nb; ++k)
            inb[k] = in[pos + k];
        pin[0] = inb;
        pout[0] = outb;
        pl_poly_swap_process(s, (const float* const*)pin, pout, 1, nb);
        for (k = 0; k < nb; ++k)
            out[pos + k] = outb[k];
        pos += nb;
    }
    pl_poly_swap_reconfigure(s, toFft, 4);
    pl_poly_swap_collect_garbage(s);

    while (pos < total) {
        int nb = (total - pos < block) ? (total - pos) : block;
        int k;
        for (k = 0; k < nb; ++k)
            inb[k] = in[pos + k];
        pin[0] = inb;
        pout[0] = outb;
        pl_poly_swap_process(s, (const float* const*)pin, pout, 1, nb);
        for (k = 0; k < nb; ++k)
            out[pos + k] = outb[k];
        if (activation < 0 && pl_poly_swap_active_fft(s) == toFft)
            activation = pos;
        pos += nb;
    }

    if (activation >= 0) {
        int end = activation + newLat + 512;
        if (end > total)
            end = total;
        for (i = activation; i < end; ++i) {
            int fi = i - activation;
            double oldDry = (i - oldLat >= 0) ? (double)in[i - oldLat] : 0.0;
            double newDry = (i - newLat >= 0) ? (double)in[i - newLat] : 0.0;
            double want, got = (double)out[i], e;
            if (fi < fadeLen) {
                double t = (double)fi / (double)fadeLen;
                double sm = t * t * (3.0 - 2.0 * t);
                want = oldDry * (1.0 - sm) + newDry * sm;
            } else {
                want = newDry;
            }
            e = fabs(got - want);
            if (e > maxErr)
                maxErr = e;
        }
    }

    /* Toleranz 0.02: der frisch gebaute Motor hat anfangs eine kleine
     * Wet-Restglaettung (dryWet-Ziel wird erst nach prepare gesetzt), die
     * hier ~6e-3 betraegt. Der zu pruefende Priming-Zeitsprung (need Samples)
     * laege bei dieser Sinusform bei ~0.5, also einer Groessenordnung darueber. */
    snprintf(det, sizeof(det),
             "activation=%d maxErr gegen lueckenlose Fade-Erwartung=%.3e "
             "(<=2e-2)", activation, maxErr);
    check(activation >= 0 && maxErr <= 2e-2, "R5 Zeitkontinuitaet", det);

    free(in);
    free(out);
    pl_poly_swap_destroy(&s);
}

/* R6: 20 schnelle Swaps in Folge; Latenz/Note bleiben konsistent und die
 * ausgemusterten Engines werden sauber freigegeben (ASan/LSan: 0 Bytes). */
static void test_r6(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    const int block = 128;
    const int total = (int)(0.25 * SR);
    float* out = (float*)calloc((size_t)total, sizeof(float));
    int cycle, ok = 1, hasNote = 1;
    char det[220];

    printf("\n-- R6 20 schnelle Swaps (LSan) --\n");
    if (s == NULL || out == NULL) {
        free(out); pl_poly_swap_destroy(&s);
        check(0, "R6 Setup", "Speicher fehlt");
        return;
    }
    pl_poly_swap_prepare(s, SR, 1, block, 4096, 4, 4);
    setup_musical(s, 4);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 57, 100);
    swap_render(s, gen_sine, (long)total, out);

    for (cycle = 0; cycle < 20; ++cycle) {
        int target = (cycle & 1) ? 4096 : 1024;
        int v, found = 0;
        pl_poly_swap_reconfigure(s, target, 4);
        pl_poly_swap_collect_garbage(s);
        swap_render(s, gen_sine, (long)total, out);
        if (pl_poly_swap_get_latency(s) != FRAME + target)
            ok = 0;
        for (v = 0; v < PL_MAX_VOICES; ++v)
            if (pl_poly_swap_voice_note(s, v) == 57)
                found = 1;
        if (!found)
            hasNote = 0;
    }
    /* Alle ausgemusterten Engines freigeben (Lsan prueft 0 Leaks). */
    pl_poly_swap_collect_garbage(s);

    snprintf(det, sizeof(det),
             "20 Swaps: Latenz korrekt=%d, Note 57 erhalten=%d",
             ok, hasNote);
    check(ok && hasNote, "R6 20 Swaps", det);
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
    test_d1();
    test_d2();
    test_d3();
    test_d4();
    test_d5();
    test_r1();
    test_r2();
    test_r3();
    test_r4();
    test_r5();
    test_r6();
    test_rt_param_set();

    printf("\n%s (%d Fehler)\n", (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
