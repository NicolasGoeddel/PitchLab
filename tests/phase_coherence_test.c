/*
 * PitchLab - WP-45 Schritt 1: Messtest fuer den Phasenkohaerenz-Fehler
 *
 * ZWECK: Dies ist ein MESS- und DOKUMENTATIONStest, KEIN DSP-Test. Er macht
 * den bekannten Fehler reproduzierbar: ein Faktorwechsel WAEHREND ein Ton
 * klingt, daempft den Phasen-Vocoder stark nach, weil jeder Ausgangs-Bin seine
 * Phase unabhaengig akkumuliert (sparta_pitch_shift.c, Synthese-Schleife) und
 * weil ein Faktorwechsel die Zuordnung Analyse-Bin -> Synthese-Bin verschiebt,
 * ohne dass die Phasen-Zuordnung mitwandert.
 *
 * Der Test laeuft direkt gegen die Engine (sparta_pitch_shift.h), NICHT ueber
 * pl_instance. Reines C11, keine JUCE-/SAF-Abhaengigkeit.
 *
 * Messungen:
 *   M1  Drift ueber viele Faktorwechsel: 20 s, Faktor toggelt alle 100 ms
 *       zwischen 1.0 und 1.06. Verglichen werden
 *         - RMS im letzten 500-ms-Fenster des Toggle-Laufs,
 *         - RMS im letzten 500-ms-Fenster eines Laufs mit konstantem Faktor 1.06,
 *         - RMS nach einem sparta_pitchShift_resetFactor(1.0) und 1 s Nachlauf.
 *   M2  Einzelner Faktorwechsel: Sinus 220 Hz auf Note 60 (Faktor 1.1892).
 *       Faktor springt nach 1 s von 1.0 auf 1.1892. RMS im 0.5-s-Fenster VOR
 *       dem Wechsel und im 0.5-s-Fenster NACH dem Einschwingen; Differenz in dB.
 *   M3  Klick-Ratio beim Wechsel (aus demselben Lauf wie M2): Methode wie in
 *       tests/mix_test.c, ratio = max|out[i]-out[i-1]| / rms.
 *   M4  Gegenprobe: derselbe Ablauf wie M2, aber OHNE Faktorwechsel. Der Pegel
 *       muss stabil bleiben (beweist: der Effekt haengt am Wechsel, nicht am
 *       Messaufbau).
 *
 * Zusatz: alle Messungen zusaetzlich mit einem zweiten, realistischeren Signal
 * (zwei Sinustoene 220 Hz + 330 Hz), damit man sieht, ob der Effekt dort
 * ebenfalls auftritt und wie stark.
 *
 * IST-STAND-ERWARTUNGEN: Der Fehler existiert heute. Jede Pruefung traegt den
 * Kommentar "Ist-Stand vor WP-45". Nach der Umsetzung von WP-45 werden diese
 * Pruefungen in ihr Gegenteil gedreht (dann muss der Pegel nach dem Wechsel
 * UNGEFAEHR dem Pegel davor entsprechen). Die Schwellen sind bewusst als
 * relativer Abstand formuliert (nicht als Absolutwert), damit sie gegen
 * Compiler-/Fremdeinfluesse robust bleiben, aber eine echte Verbesserung oder
 * Verschlechterung sichtbar machen.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "sparta_pitch_shift.h"

#define PL_SR      ( 48000 )
#define PL_FFT     ( 4096 )
#define PL_OSAMP   ( 4 )
#define PL_FRAME   ( 128 )
#define PL_HOP     ( PL_FFT / PL_OSAMP )          /* 1024 */
#define PL_LAT     ( PL_FFT - PL_HOP )            /* 3072 Samples FIFO-Latenz */
#define PL_PI      ( 3.14159265358979323846 )

/* Ziel-Faktor fuer "Note 60": +3 Halbtoene = 2^(3/12) = 1.189207 */
#define PL_FACTOR_NOTE60 ( 1.1892071f )

static int g_fail = 0;

static void report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    if (!ok)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/*                        Signalgeneratoren                           */
/* ------------------------------------------------------------------ */

/* Einzelner Sinus 220 Hz, Amplitude 0.30 (RMS ~0.212). */
static float sig_sine(long t)
{
    return 0.30f * (float)sin(2.0 * PL_PI * 220.0 * (double)t / (double)PL_SR);
}

/* Zwei Toene 220 Hz + 330 Hz; realistischeres Teilton-Signal. */
static float sig_two(long t)
{
    double td = (double)t;
    return (float)( 0.20 * sin(2.0 * PL_PI * 220.0 * td / (double)PL_SR)
                  + 0.15 * sin(2.0 * PL_PI * 330.0 * td / (double)PL_SR) );
}

typedef float (*pl_sig_fn)(long t);

/* ------------------------------------------------------------------ */
/*                     Engine- und Render-Helfer                      */
/* ------------------------------------------------------------------ */

static void* make_engine(void)
{
    void* h = NULL;
    sparta_pitchShift_create(&h, 1, PL_FFT, PL_OSAMP, (float)PL_SR);
    if (h == NULL)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_resetFactor(h, 1.0f);
    return h;
}

/* Blockweiser Durchlauf mit konstantem Faktor. */
static void render_const(void* h, float* out, long n, pl_sig_fn sig, float f)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;
    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;
        for (i = 0; i < m; i++)
            inb[i] = sig(t + i);
        sparta_pitchShift_apply(h, f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* Blockweiser Durchlauf mit einem Sprung f0 -> f1 bei Sample `at`. */
static void render_step(void* h, float* out, long n, pl_sig_fn sig,
                        long at, float f0, float f1)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;
    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;
        float f = (t < at) ? f0 : f1;
        for (i = 0; i < m; i++)
            inb[i] = sig(t + i);
        sparta_pitchShift_apply(h, f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* Blockweiser Durchlauf mit Toggle fA/fB alle `period` Samples. */
static void render_toggle(void* h, float* out, long n, pl_sig_fn sig,
                          long period, float fA, float fB)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;
    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;
        float f = ((t / period) % 2 == 0) ? fA : fB;
        for (i = 0; i < m; i++)
            inb[i] = sig(t + i);
        sparta_pitchShift_apply(h, f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* RMS ueber [from,to). */
static double rms_win(const float* x, long from, long to)
{
    double sumSq = 0.0;
    long i;
    long cnt = 0;
    for (i = from; i < to; i++) {
        sumSq += (double)x[i] * (double)x[i];
        cnt++;
    }
    return (cnt > 0) ? sqrt(sumSq / (double)cnt) : 0.0;
}

/* Klick-Metrik wie tests/mix_test.c: max|out[i]-out[i-1]| / rms ueber [from,to). */
static double click_ratio(const float* x, long from, long to)
{
    double sumSq = 0.0, maxDelta = 0.0;
    long i;
    long cnt = 0;
    for (i = from; i < to; i++) {
        sumSq += (double)x[i] * (double)x[i];
        cnt++;
        if (i > from) {
            double d = fabs((double)x[i] - (double)x[i - 1]);
            if (d > maxDelta)
                maxDelta = d;
        }
    }
    if (cnt < 2)
        return 0.0;
    {
        double rms = sqrt(sumSq / (double)cnt);
        return (rms > 1e-12) ? (maxDelta / rms) : 0.0;
    }
}

static double rel_dev_pct(double got, double ref)
{
    return (ref > 1e-12) ? ((got - ref) / ref * 100.0) : 0.0;
}

/* ------------------------------------------------------------------ */
/*                                 M1                                 */
/* ------------------------------------------------------------------ */

static void run_m1(pl_sig_fn sig, const char* label,
                   double refToggle, double refConst, double refReset)
{
    const long n      = 20L * PL_SR;      /* 20 s */
    const long period = PL_SR / 10;       /* 100 ms */
    const long lastW  = PL_SR / 2;        /* 500 ms */
    float* out = NULL;
    void* h;
    double rmsToggle, rmsConst, rmsReset, dev;
    char detail[256];

    printf("\n[M1] Drift ueber viele Faktorwechsel (%s)\n", label);

    /* Lauf 1: Toggle 1.0 <-> 1.06 alle 100 ms. */
    h = make_engine();
    out = (float*)malloc((size_t)n * sizeof(float));
    if (h == NULL || out == NULL) {
        printf("  Fehler: Engine/Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(out);
        if (h) sparta_pitchShift_destroy(&h);
        return;
    }
    render_toggle(h, out, n, sig, period, 1.0f, 1.06f);
    rmsToggle = rms_win(out, n - lastW, n);

    /* Reset + 1 s Nachlauf bei konstantem Faktor 1.0. */
    sparta_pitchShift_resetFactor(h, 1.0f);
    {
        long nAfter = PL_SR; /* 1 s */
        float* after = (float*)malloc((size_t)nAfter * sizeof(float));
        if (after != NULL) {
            render_const(h, after, nAfter, sig, 1.0f);
            rmsReset = rms_win(after, nAfter - lastW, nAfter);
            free(after);
        } else {
            rmsReset = 0.0;
        }
    }
    sparta_pitchShift_destroy(&h);
    free(out);

    /* Lauf 2: konstanter Faktor 1.06 (frischer Zustand). */
    h = make_engine();
    out = (float*)malloc((size_t)n * sizeof(float));
    if (h == NULL || out == NULL) {
        printf("  Fehler: Engine/Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(out);
        if (h) sparta_pitchShift_destroy(&h);
        return;
    }
    render_const(h, out, n, sig, 1.06f);
    rmsConst = rms_win(out, n - lastW, n);
    sparta_pitchShift_destroy(&h);
    free(out);

    dev = rel_dev_pct(rmsToggle, rmsConst);

    printf("  RMS Toggle (letzte 500 ms)      = %.5f\n", rmsToggle);
    printf("  RMS konstant 1.06 (frisch)      = %.5f\n", rmsConst);
    printf("  RMS nach resetFactor (1 s)      = %.5f\n", rmsReset);
    printf("  Abweichung Toggle vs. konstant  = %+.2f %%\n", dev);

    /* Ist-Stand vor WP-45 (Bandpruefung, +-20 % relativ): die drei RMS-Werte
     * werden gegen die am Messtag ermittelten Referenzwerte geprueft. Ein
     * groesserer echter Effekt (WP-45) verschiebt die Werte aus dem Band und
     * erzwingt eine bewusste Neubewertung dieses Tests. */
    report("M1-Toggle-Band", fabs(rel_dev_pct(rmsToggle, refToggle)) < 20.0,
           "RMS liegt im Ist-Stand-Band (+-20 %)");
    report("M1-Konstant-Band", fabs(rel_dev_pct(rmsConst, refConst)) < 20.0,
           "RMS liegt im Ist-Stand-Band (+-20 %)");
    report("M1-Reset-Band", fabs(rel_dev_pct(rmsReset, refReset)) < 20.0,
           "RMS liegt im Ist-Stand-Band (+-20 %)");

    /* Ist-Stand vor WP-45: der Toggle-Lauf faellt unter den konstanten Lauf.
     * Diese Richtungspruefung wird nach WP-45 UMGEDREHT: dann muss der
     * Toggle-Lauf denselben Pegel wie der konstante Lauf halten. */
    snprintf(detail, sizeof(detail),
             "Toggle %.5f < konstant %.5f (Drift %+.2f %%)",
             rmsToggle, rmsConst, dev);
    report("M1-Drift", rmsToggle < rmsConst * 0.999, detail);

    /* Ist-Stand vor WP-45: resetFactor hebt den Pegel wieder an. */
    snprintf(detail, sizeof(detail),
             "Reset stellt %.5f wieder her (%.1f %% von konstant)",
             rmsReset, rmsConst > 1e-12 ? rmsReset / rmsConst * 100.0 : 0.0);
    report("M1-Reset", rmsReset > rmsConst * 0.95, detail);
}

/* ------------------------------------------------------------------ */
/*                       M2 / M3 / M4 (ein Signal)                    */
/* ------------------------------------------------------------------ */

static void run_step_suite(pl_sig_fn sig, const char* label)
{
    const long n     = 3L * PL_SR;        /* 3 s */
    const long atSw  = 1L * PL_SR;        /* Wechsel bei 1 s */
    const long preA  = PL_SR * 4 / 10;    /* 0.4 s */
    const long preB  = PL_SR * 9 / 10;    /* 0.9 s */
    const long postA = PL_SR * 20 / 10;   /* 2.0 s */
    const long postB = PL_SR * 25 / 10;   /* 2.5 s */
    const float f0   = 1.0f;
    const float f1   = PL_FACTOR_NOTE60;
    float* out = NULL;
    void* h;
    double rmsPre, rmsPost, db;
    double ratio;
    char detail[256];

    printf("\n[M2/M3] Einzelner Faktorwechsel 1.0 -> %.4f (%s)\n", (double)f1, label);

    /* M2 + M3: Wechsel-Lauf. */
    h = make_engine();
    out = (float*)malloc((size_t)n * sizeof(float));
    if (h == NULL || out == NULL) {
        printf("  Fehler: Engine/Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(out);
        if (h) sparta_pitchShift_destroy(&h);
        return;
    }
    render_step(h, out, n, sig, atSw, f0, f1);

    rmsPre  = rms_win(out, preA, preB);
    rmsPost = rms_win(out, postA, postB);
    /* Klick-Fenster: 2048 Samples (~43 ms) zentriert um (Wechsel + FIFO-Latenz). */
    {
        long c = atSw + PL_LAT;
        long from = c - 1024;
        long to   = c + 1024;
        ratio = click_ratio(out, from, to);
    }

    sparta_pitchShift_destroy(&h);
    free(out);

    db = (rmsPre > 1e-12 && rmsPost > 1e-12)
       ? 20.0 * log10(rmsPost / rmsPre) : -999.0;

    printf("  RMS vor Wechsel  [0.4-0.9 s]    = %.5f\n", rmsPre);
    printf("  RMS nach Wechsel [2.0-2.5 s]    = %.5f\n", rmsPost);
    printf("  Pegel-Differenz                 = %+.2f dB\n", db);
    printf("  Klick-Ratio um den Wechsel      = %.4f\n", ratio);

    /* Ist-Stand vor WP-45: Pegel nach dem Wechsel > 6 dB unter davor. */
    snprintf(detail, sizeof(detail),
             "nach dem Wechsel %+.2f dB (Ist-Stand: Einbruch, von WP-45 zu beheben)", db);
    report("M2-Einbruch", db < -6.0, detail);

    /* Klick-Ratio dokumentieren; nur auf Endlichkeit/keinen Ausreisser pruefen. */
    snprintf(detail, sizeof(detail), "ratio=%.4f (Methode wie mix_test)", ratio);
    report("M3-Klick", isfinite(ratio) && ratio < 5.0, detail);

    /* M4: Gegenprobe ohne Wechsel. */
    printf("\n[M4] Gegenprobe ohne Faktorwechsel (konstant 1.0, %s)\n", label);
    h = make_engine();
    out = (float*)malloc((size_t)n * sizeof(float));
    if (h == NULL || out == NULL) {
        printf("  Fehler: Engine/Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(out);
        if (h) sparta_pitchShift_destroy(&h);
        return;
    }
    render_const(h, out, n, sig, f0);
    sparta_pitchShift_destroy(&h);

    rmsPre  = rms_win(out, preA, preB);
    rmsPost = rms_win(out, postA, postB);
    free(out);

    db = (rmsPre > 1e-12 && rmsPost > 1e-12)
       ? 20.0 * log10(rmsPost / rmsPre) : -999.0;

    printf("  RMS vorher  [0.4-0.9 s]         = %.5f\n", rmsPre);
    printf("  RMS nachher [2.0-2.5 s]         = %.5f\n", rmsPost);
    printf("  Pegel-Differenz (ohne Wechsel)  = %+.2f dB\n", db);

    snprintf(detail, sizeof(detail),
             "ohne Wechsel stabil bei %+.2f dB (Gegenprobe)", db);
    report("M4-Gegenprobe", fabs(db) < 1.0, detail);
}

/* ------------------------------------------------------------------ */
/*            WP-45 Schritt 2: Schalter-Helfer und Nachweise          */
/* ------------------------------------------------------------------ */

/* Engine mit explizitem Phase-Lock-Zustand (0 = aus, 1 = an). */
static void* make_engine_pc(int on)
{
    void* h = make_engine();
    if (h != NULL)
        sparta_pitchShift_setPhaseLock(h, on);
    return h;
}

/* Nachweis: mit AUS rechnet die Engine exakt wie in Schritt 1.
 * Zwei unabhaengige Laeufe mit frischen Engines muessen byte-gleich sein
 * (Determinismus, kein versteckter Zustand), UND die Messwerte muessen den
 * in Schritt 1 festgehaltenen Ist-Werten entsprechen (Verhalten unveraendert). */
static void verify_off_identity(pl_sig_fn sig, const char* label,
                                double refDb, double refRatio)
{
    const long n     = 3L * PL_SR;
    const long atSw  = 1L * PL_SR;
    const long preA  = PL_SR * 4 / 10;
    const long preB  = PL_SR * 9 / 10;
    const long postA = PL_SR * 20 / 10;
    const long postB = PL_SR * 25 / 10;
    float* a;
    float* b;
    void* h;
    double rmsPre, rmsPost, db, ratio;
    char detail[256];

    printf("\n[OFF] Bit-Identitaet bei ausgeschaltetem Schalter (%s)\n", label);

    a = (float*)malloc((size_t)n * sizeof(float));
    b = (float*)malloc((size_t)n * sizeof(float));
    if (a == NULL || b == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(a);
        free(b);
        return;
    }

    h = make_engine_pc(0);
    render_step(h, a, n, sig, atSw, 1.0f, PL_FACTOR_NOTE60);
    sparta_pitchShift_destroy(&h);

    h = make_engine_pc(0);
    render_step(h, b, n, sig, atSw, 1.0f, PL_FACTOR_NOTE60);
    sparta_pitchShift_destroy(&h);

    report("OFF-Determinismus", memcmp(a, b, (size_t)n * sizeof(float)) == 0,
           "zwei Laeufe mit AUS byte-gleich");

    rmsPre  = rms_win(a, preA, preB);
    rmsPost = rms_win(a, postA, postB);
    db = (rmsPre > 1e-12 && rmsPost > 1e-12)
       ? 20.0 * log10(rmsPost / rmsPre) : -999.0;
    {
        long c = atSw + PL_LAT;
        ratio = click_ratio(a, c - 1024, c + 1024);
    }

    snprintf(detail, sizeof(detail),
             "db=%+.3f (Schritt 1: %+.2f), ratio=%.4f (Schritt 1: %.4f)",
             db, refDb, ratio, refRatio);
    report("OFF-Ist-Werte",
           fabs(db - refDb) < 0.02 && fabs(ratio - refRatio) < 1e-3, detail);

    free(a);
    free(b);
}

/* Wirkungsvorschau: alle Messungen aus Schritt 1 mit EINGESCHALTETEM Schalter.
 * Es wird NUR gedruckt, keine harte Erwartung (der Test bleibt gruen), damit
 * man sofort sieht, wie viel das Verfahren bringt. */
static void run_preview(pl_sig_fn sig, const char* label)
{
    const long n1 = 20L * PL_SR;
    const long period = PL_SR / 10;
    const long lastW = PL_SR / 2;
    const long n2 = 3L * PL_SR;
    const long atSw = 1L * PL_SR;
    const long preA = PL_SR * 4 / 10, preB = PL_SR * 9 / 10;
    const long postA = PL_SR * 20 / 10, postB = PL_SR * 25 / 10;
    float* out;
    void* h;
    double rmsToggle, rmsConst, rmsReset, rmsPre, rmsPost, db, ratio;
    int peaks;

    printf("\n[VORSCHAU] Schalter AN (%s)\n", label);
    out = (float*)malloc((size_t)n1 * sizeof(float));
    if (out == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        return;
    }

    /* M1: Toggle 1.0 <-> 1.06, 20 s. */
    h = make_engine_pc(1);
    render_toggle(h, out, n1, sig, period, 1.0f, 1.06f);
    rmsToggle = rms_win(out, n1 - lastW, n1);
    sparta_pitchShift_resetFactor(h, 1.0f);
    {
        long nAfter = PL_SR;
        float* after = (float*)malloc((size_t)nAfter * sizeof(float));
        if (after != NULL) {
            render_const(h, after, nAfter, sig, 1.0f);
            rmsReset = rms_win(after, nAfter - lastW, nAfter);
            free(after);
        } else {
            rmsReset = 0.0;
        }
    }
    sparta_pitchShift_destroy(&h);

    /* M1 konstanter Faktor, frischer Zustand. */
    h = make_engine_pc(1);
    render_const(h, out, n1, sig, 1.06f);
    rmsConst = rms_win(out, n1 - lastW, n1);
    sparta_pitchShift_destroy(&h);
    free(out);

    printf("  M1 RMS Toggle                  = %.5f\n", rmsToggle);
    printf("  M1 RMS konstant 1.06           = %.5f\n", rmsConst);
    printf("  M1 RMS nach resetFactor        = %.5f\n", rmsReset);
    printf("  M1 Abweichung Toggle/konstant  = %+.2f %%\n",
           rel_dev_pct(rmsToggle, rmsConst));

    /* M2/M3: einzelner Wechsel + Klick. */
    out = (float*)malloc((size_t)n2 * sizeof(float));
    if (out == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        return;
    }
    h = make_engine_pc(1);
    render_step(h, out, n2, sig, atSw, 1.0f, PL_FACTOR_NOTE60);
    /* Spitzenzahl des zuletzt verarbeiteten Frames (Diagnose, nur bei AN). */
    peaks = sparta_pitchShift_debug_lastPeakCount(h);
    sparta_pitchShift_destroy(&h);

    rmsPre  = rms_win(out, preA, preB);
    rmsPost = rms_win(out, postA, postB);
    db = (rmsPre > 1e-12 && rmsPost > 1e-12)
       ? 20.0 * log10(rmsPost / rmsPre) : -999.0;
    {
        long c = atSw + PL_LAT;
        ratio = click_ratio(out, c - 1024, c + 1024);
    }
    printf("  M2 RMS vor Wechsel             = %.5f\n", rmsPre);
    printf("  M2 RMS nach Wechsel            = %.5f\n", rmsPost);
    printf("  M2 Pegel-Differenz             = %+.2f dB\n", db);
    printf("  M3 Klick-Ratio                 = %.4f\n", ratio);
    printf("  M2 Spitzen im letzten Frame    = %d\n", peaks);

    /* M4: Gegenprobe ohne Wechsel. */
    h = make_engine_pc(1);
    render_const(h, out, n2, sig, 1.0f);
    sparta_pitchShift_destroy(&h);
    rmsPre  = rms_win(out, preA, preB);
    rmsPost = rms_win(out, postA, postB);
    free(out);
    db = (rmsPre > 1e-12 && rmsPost > 1e-12)
       ? 20.0 * log10(rmsPost / rmsPre) : -999.0;
    printf("  M4 Pegel-Differenz (ohne Wechsel) = %+.2f dB\n", db);
}

int main(void)
{
    printf("PitchLab WP-45 Schritt 1 - Phasenkohaerenz-Messtest\n");
    printf("Engine direkt (sparta_pitch_shift), SR=%d, FFT=%d, osamp=%d, "
           "frame=%d, tau=%.3f s\n",
           PL_SR, PL_FFT, PL_OSAMP, PL_FRAME,
           (double)SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);

    /* Signal 1: reiner 220-Hz-Sinus (Laborsignal, worst-case phasenstabil).
     * Referenzwerte = am Messtag gemessener Ist-Stand vor WP-45. */
    run_m1(sig_sine, "Sinus 220 Hz", 0.19107, 0.19668, 0.21117);
    run_step_suite(sig_sine, "Sinus 220 Hz");
    verify_off_identity(sig_sine, "Sinus 220 Hz", -15.00, 0.0549);
    run_preview(sig_sine, "Sinus 220 Hz");

    /* Signal 2: zwei Toene 220 Hz + 330 Hz (realistischeres Teilton-Signal). */
    run_m1(sig_two, "zwei Toene 220+330 Hz", 0.15762, 0.15968, 0.17087);
    run_step_suite(sig_two, "zwei Toene 220+330 Hz");
    verify_off_identity(sig_two, "zwei Toene 220+330 Hz", -10.21, 0.0952);
    run_preview(sig_two, "zwei Toene 220+330 Hz");

    printf("\nSUMMARY: %d Fehlschlag/Fehlschlaege (Messwerte siehe oben)\n", g_fail);
    return g_fail ? 1 : 0;
}
