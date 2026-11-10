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
 * TEIL 3 (Messteil, nur Ausgabe, KEINE harten Erwartungen): realistische
 * Signale, jeweils AUS gegen AN. Der Nutzer hoert bei Sinus/Rauschen kaum
 * einen Unterschied und beschreibt den Fehler als "leicht verwaschen" und
 * "wie in einem kleinen Raum, ultra-kurzer Delay". Teil 3 versucht, diese
 * Beobachtungen in Messgroessen zu fassen:
 *
 *   P1 Saegezahn 110 Hz, 8 Harmonische, konstant 1.1892
 *   P2 Saegezahn 110 Hz mit Vibrato (5 Hz, +-30 Cent), konstant 1.1892
 *   P3 Saegezahn 110 Hz mit schneller Pitch-Rad-Bewegung (1.0 -> 2.0 -> 1.0
 *      in je 120 ms, 12 Zyklen = 2.88 s), wie beim manuellen Test
 *   P4 Vokalaehnlicher Klang: Saegezahn 110 Hz mit zwei Formantbergen
 *      (700 Hz und 1200 Hz, Glockenbreite 150 Hz), konstant 1.1892
 *   P5 Saegezahn 110 Hz + weisses Rauschen, SNR 20 dB, konstant 1.1892
 *
 * Messgroessen (alle in Teil 3):
 *   S1 Harmonische Schaerfe: Verhaeltnis der mittleren Leistung in den
 *      Harmonischen-Peaks zur mittleren Leistung in den Luecken dazwischen,
 *      Median ueber alle Frames (nur P1, konstanter Faktor). Hoeher = klarer.
 *   S2 Pegelstabilität: RMS in 20-ms-Fenstern, Min/Max in dB und Spannweite.
 *   S3 Klick-Ratio beim schnellen Pitch-Rad: Maximum ueber alle Wechsel.
 *   S4 Autokorrelation 1-20 ms: Lage/Hoehe des staerksten Nebenmaximums
 *      (Naeherung fuer "hoerbare Kopie / kurzer Delay").
 *   S5 Langzeit-Drift (P2, 20 s): RMS im letzten gegen RMS im ersten Fenster,
 *      zusaetzlich mit Faktor 1.0 als Kontrolle (ohne Transposition).
 *   S6 Spektraler Schwerpunkt und Anteil > 5 kHz (Hoehenverlust).
 *      Hinweis: P1/P2/P4 haben im Eingang keine Energie > 5 kHz; dort ist
 *      nur der Schwerpunkt aussagekraeftig.
 *
 * Laufzeit: rund 71 s Audio, in Release etwa 1-2 s (der bestehende Teil
 * braucht ca. 1.9 s fuer ca. 120 s Audio). Keine Verkuerzung noetig.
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
#include <stdint.h>

#include "sparta_pitch_shift.h"
#include "pl_fft.h"     /* Teil 3: Spektralmessungen (S1/S6) */
#include "pl_rt_guard.h" /* Teil 5: Nachweis allokationsfreier Engine-Pfad */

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
/*        WP-45: Betriebsarten und Tabellen-Helfer (5 Spalten)         */
/* ------------------------------------------------------------------ */

/* Spalten der Teile 3/4/5: Aus, Voll, Schmal, Traege, Gradient.
 * Modus 4 (Gebiet) wird dort weiterhin NICHT gefahren, damit die bestehenden
 * Spalten und Messreihen unveraendert vergleichbar bleiben; Teil 6 fuehrt ihn
 * zusaetzlich. `g_pc_mode_index` bildet Spalte auf Engine-Modus ab. */
#define PL_PC_MODES ( 5 )
static const char* const g_pc_mode_name[PL_PC_MODES] = {
    "Aus", "Voll", "Schmal", "Traege", "Gradient"
};
static const int g_pc_mode_index[PL_PC_MODES] = {
    SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
    SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
    SPARTA_PITCH_SHIFT_PHASE_LOCK_NARROW,
    SPARTA_PITCH_SHIFT_PHASE_LOCK_SLOW,
    SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT
};

/* Zeile mit PL_PC_MODES Modus-Spalten (per-Signal-Abschnitte, eingerueckt). */
static void pc_row(const char* label, const double* v, int prec, int width)
{
    int i;

    printf("    %-28s", label);
    for (i = 0; i < PL_PC_MODES; i++)
        printf(" %*.*f", width, prec, v[i]);
    printf("\n");
}

/* Kopfzeile passend zu pc_row(). */
static void pc_head(const char* first)
{
    int i;

    printf("    %-28s", first);
    for (i = 0; i < PL_PC_MODES; i++)
        printf(" %10s", g_pc_mode_name[i]);
    printf("\n");
}

/* Zeile mit PL_PC_MODES Text-Spalten (z. B. Autokorrelations-Lage). */
static void pc_row_str(const char* label, const char* const* v)
{
    int i;

    printf("    %-28s", label);
    for (i = 0; i < PL_PC_MODES; i++)
        printf(" %12s", v[i]);
    printf("\n");
}

/* Zusammenfassungs-Variante mit breiterer erster Spalte. */
static void pc_row_sum(const char* label, const double* v, int prec, int width)
{
    int i;

    printf("  %-46s", label);
    for (i = 0; i < PL_PC_MODES; i++)
        printf(" %*.*f", width, prec, v[i]);
    printf("\n");
}

static void pc_head_sum(const char* first)
{
    int i;

    printf("  %-46s", first);
    for (i = 0; i < PL_PC_MODES; i++)
        printf(" %10s", g_pc_mode_name[i]);
    printf("\n");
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

/* Engine mit explizitem Engine-Phase-Lock-Modus
 * (0 = Aus .. 4 = Gebiet, 5 = Gradient). */
static void* make_engine_pc_mode(int mode)
{
    void* h = make_engine();
    if (h != NULL)
        sparta_pitchShift_setPhaseLockMode(h, mode);
    return h;
}

/* Kompatibilitaets-Helfer fuer die bestehenden AUS/AN-Aufrufe. */
static void* make_engine_pc(int on)
{
    return make_engine_pc_mode(on);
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

/* Nachweis: Modus 5 (Gradient) rechnet deterministisch. Zwei frische Engines
 * mit demselben Signal und demselben Faktorverlauf muessen byte-gleich sein.
 * Zusaetzlich wird geprueft, dass der Phasenakkumulator endlich bleibt
 * (NaN-Sicherheit der Kette). Keine Erwartung an die Messwerte selbst. */
static void verify_gradient_determinism(pl_sig_fn sig, const char* label)
{
    const long n     = 3L * PL_SR;
    const long atSw  = 1L * PL_SR;
    float* a;
    float* b;
    void* h;
    double maxAbs;
    char detail[256];

    printf("\n[GRADIENT] Determinismus und Endlichkeit (%s)\n", label);

    a = (float*)malloc((size_t)n * sizeof(float));
    b = (float*)malloc((size_t)n * sizeof(float));
    if (a == NULL || b == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(a);
        free(b);
        return;
    }

    h = make_engine_pc_mode(SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT);
    render_step(h, a, n, sig, atSw, 1.0f, PL_FACTOR_NOTE60);
    maxAbs = sparta_pitchShift_debug_maxAbsSumPhase(h);
    sparta_pitchShift_destroy(&h);

    h = make_engine_pc_mode(SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT);
    render_step(h, b, n, sig, atSw, 1.0f, PL_FACTOR_NOTE60);
    sparta_pitchShift_destroy(&h);

    report("GRADIENT-Determinismus", memcmp(a, b, (size_t)n * sizeof(float)) == 0,
           "zwei Laeufe mit Gradient byte-gleich");
    snprintf(detail, sizeof(detail),
             "max|SumPhase|=%.6f (muss endlich und < pi sein)", maxAbs);
    report("GRADIENT-Endlichkeit",
           isfinite(maxAbs) && maxAbs <= PL_PI + 1e-9, detail);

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

/* ==================================================================== */
/*    TEIL 3: realistische Signale, AUS gegen AN (nur Messausgabe)      */
/* ==================================================================== */

/*
 * Warum ein eigener Abschnitt: Sinus und Rauschen sind fuer den
 * Phasen-Vocoder "leichte" Signale. Der Nutzer hoert den Fehler an
 * Saegezahn-/Stimmen-artigem Material mit vielen Teiltonen und bei schnellen
 * Pitch-Bewegungen. Teil 3 erzeugt solche Signale vollstaendig in C (kein
 * WAV, keine externe Datei) und misst fuenf Signale jeweils mit AUS und AN.
 *
 * Es wird NICHTS geprueft: alle Werte werden nur gedruckt, der Test bleibt
 * gruen. Die Zahlen sind zum Bewerten gedacht.
 */

/* Grundfrequenz des Testmaterials. */
#define PL_RP_F0          ( 110.0 )
/* Ziel-Faktor wie im manuellen Test (Note 60, +3 Halbtoene). */
#define PL_RP_FACTOR      ( (double)PL_FACTOR_NOTE60 )
/* Analysebeginn: die erste halbe Sekunde ist Einschwingen (Latenz + Glaettung). */
#define PL_RP_ANALYSE_AB  ( PL_SR / 2 )
/* Pitch-Rad: 0.30 s Vorlauf bei 1.0, dann Rampen von je 120 ms. */
#define PL_RP_WHEEL_LEAD  ( PL_SR * 30 / 100 )
#define PL_RP_WHEEL_HALF  ( PL_SR * 12 / 100 )

/* Beschreibung eines synthetischen Testsignals. */
typedef struct {
    int    nHarm;      /* Anzahl Harmonischer (1..nHarm) */
    int    vibrato;    /* 1: 5 Hz, +-30 Cent */
    int    formant;    /* 1: zwei Formantberge (700 Hz / 1200 Hz) */
    double noiseDb;    /* > 0: weisses Rauschen mit diesem SNR (dB) ergaenzen */
    double peak;       /* Ziel-Spitzenwert des Saegezahn-Anteils */
} PL_RPSig;

/* --------------------------- Rauschen ------------------------------ */

static uint32_t g_rp_rng = 1u;

static float rp_rng_float(void)
{
    uint32_t x = g_rp_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rp_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static double rp_gauss(double f, double c, double w)
{
    double d = (f - c) / w;
    return exp(-0.5 * d * d);
}

/* ----------------------- Signal-Synthese --------------------------- */

/* Baut einen bandbegrenzten Saegezahn (Harmonische 1/n, optional zwei
 * Formantberge, optional Vibrato), normiert auf cfg->peak und ergaenzt
 * optional Rauschen mit dem gewuenschten SNR.
 *
 * Das Vibrato wird als Phasen-Akkumulation gerechnet (Momentanfrequenz
 * f0 * 2^(cents/1200) pro Sample), damit die Wellenform stetig bleibt. */
static void rp_build_saw(float* dst, long n, const PL_RPSig* cfg)
{
    double phase = 0.0;
    double peakAbs = 0.0;
    double sumSq = 0.0;
    long i;
    int h;

    for (i = 0; i < n; i++) {
        double f = PL_RP_F0;
        double s = 0.0;

        if (cfg->vibrato) {
            double cents = 30.0 * sin(2.0 * PL_PI * 5.0 * (double)i / (double)PL_SR);
            f *= pow(2.0, cents / 1200.0);
        }
        for (h = 1; h <= cfg->nHarm; h++) {
            double w = 1.0 / (double)h;
            if (cfg->formant) {
                w *= rp_gauss((double)h * PL_RP_F0, 700.0, 150.0)
                   + rp_gauss((double)h * PL_RP_F0, 1200.0, 150.0);
            }
            s += w * sin((double)h * phase);
        }
        dst[i] = (float)s;
        phase += 2.0 * PL_PI * f / (double)PL_SR;
        if (phase > 2.0 * PL_PI)
            phase -= 2.0 * PL_PI;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }

    if (peakAbs > 1e-12) {
        double sc = cfg->peak / peakAbs;
        for (i = 0; i < n; i++) {
            dst[i] = (float)((double)dst[i] * sc);
            sumSq += (double)dst[i] * (double)dst[i];
        }
    } else {
        for (i = 0; i < n; i++)
            sumSq += (double)dst[i] * (double)dst[i];
    }

    if (cfg->noiseDb > 0.0) {
        double rms = sqrt(sumSq / (double)((n > 0) ? n : 1));
        double sigma = rms / pow(10.0, cfg->noiseDb / 20.0);

        g_rp_rng = 0x1BADB002u;   /* fester Seed: Messung reproduzierbar */
        for (i = 0; i < n; i++)
            dst[i] = (float)((double)dst[i] + sigma * (double)rp_rng_float());
    }
}

/* ----------------------- Render-Helfer ----------------------------- */

/* Blockweiser Durchlauf mit konstantem Faktor aus einem Puffer. */
static void render_buf_const(void* h, float* out, long n, const float* in, float f)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;

    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;

        for (i = 0; i < m; i++)
            inb[i] = in[t + i];
        sparta_pitchShift_apply(h, f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* Blockweiser Durchlauf wie das Pitch-Rad: Faktor faehrt linear im log2-Bereich
 * von 1.0 nach 2.0 und zurueck, je Rampe 120 ms, Zyklen bis zum Pufferende. */
static void render_pitchwheel(void* h, float* out, long n, const float* in)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    const long cycle = 2L * PL_RP_WHEEL_HALF;
    long t = 0;

    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;
        float f = 1.0f;

        if (t >= PL_RP_WHEEL_LEAD) {
            long rel = (t - PL_RP_WHEEL_LEAD) % cycle;
            double u = (rel < PL_RP_WHEEL_HALF)
                     ? (double)rel / (double)PL_RP_WHEEL_HALF
                     : 1.0 - (double)(rel - PL_RP_WHEEL_HALF)
                                   / (double)PL_RP_WHEEL_HALF;
            f = (float)pow(2.0, u);        /* 1.0 -> 2.0 -> 1.0 */
        }
        for (i = 0; i < m; i++)
            inb[i] = in[t + i];
        sparta_pitchShift_apply(h, f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* ----------------------- Spektralanalyse --------------------------- */

typedef struct {
    int            N;
    void*          h;
    float_complex* td;
    float_complex* fd;
    float*         win;
    float*         mag;
} PL_RPSpec;

static void rp_spec_free(PL_RPSpec* s)
{
    if (s->h != NULL)
        pl_fft_destroy(&s->h);
    free(s->td);
    free(s->fd);
    free(s->win);
    free(s->mag);
    memset(s, 0, sizeof(*s));
}

static int rp_spec_init(PL_RPSpec* s, int N)
{
    int i;

    memset(s, 0, sizeof(*s));
    s->N = N;
    if (!pl_fft_create(&s->h, N))
        return 0;
    s->td  = (float_complex*)malloc((size_t)N * sizeof(float_complex));
    s->fd  = (float_complex*)malloc((size_t)N * sizeof(float_complex));
    s->win = (float*)malloc((size_t)N * sizeof(float));
    s->mag = (float*)malloc((size_t)(N / 2 + 1) * sizeof(float));
    if (s->td == NULL || s->fd == NULL || s->win == NULL || s->mag == NULL) {
        rp_spec_free(s);
        return 0;
    }
    for (i = 0; i < N; i++)
        s->win[i] = 0.5f - 0.5f * (float)cos(2.0 * PL_PI * (double)i
                                             / (double)(N - 1));
    return 1;
}

/* Betragsspektrum eines Hann-gewichteten Frames. */
static void rp_spec_mag(PL_RPSpec* s, const float* x)
{
    int i, k, n2 = s->N / 2;

    for (i = 0; i < s->N; i++)
        s->td[i] = cmplxf(x[i] * s->win[i], 0.0f);
    pl_fft_forward(s->h, s->td, s->fd);
    for (k = 0; k <= n2; k++) {
        float re = crealf(s->fd[k]);
        float im = cimagf(s->fd[k]);
        s->mag[k] = sqrtf(re * re + im * im);
    }
}

/* S1: mittlere Leistung in den Harmonischen-Peaks gegen die mittlere Leistung
 * in den Luecken dazwischen, in dB. Hoeher = klarere Harmonische.
 * Erwartete Harmonischen-Lage im Ausgang: m * f0 * Faktor. */
static double rp_s1_frame(const float* mag, int N)
{
    const double f0    = PL_RP_F0 * PL_RP_FACTOR;
    const double binHz = (double)PL_SR / (double)N;
    const int    n2    = N / 2;
    double peakSum = 0.0, gapSum = 0.0;
    int nPeak = 0, nGap = 0;
    int m, k;

    for (m = 1; m <= 8; m++) {
        int c  = (int)floor((double)m * f0 / binHz + 0.5);
        int cn = (int)floor((double)(m + 1) * f0 / binHz + 0.5);

        for (k = c - 3; k <= c + 3; k++) {
            if (k >= 0 && k <= n2) {
                peakSum += (double)mag[k] * (double)mag[k];
                nPeak++;
            }
        }
        if (m < 8) {
            for (k = c + 4; k <= cn - 4; k++) {
                if (k >= 0 && k <= n2) {
                    gapSum += (double)mag[k] * (double)mag[k];
                    nGap++;
                }
            }
        }
    }
    if (nPeak == 0 || nGap == 0)
        return 0.0;
    {
        double p = peakSum / (double)nPeak;
        double g = gapSum / (double)nGap;

        if (g <= 1e-30 || p <= 0.0)
            return 0.0;
        return 10.0 * log10(p / g);
    }
}

/* S6: spektraler Schwerpunkt (Hz) und Anteil der Leistung oberhalb 5 kHz. */
static void rp_s6_frame(const float* mag, int N, double* centroidHz, double* highPct)
{
    const int    n2    = N / 2;
    const double binHz = (double)PL_SR / (double)N;
    const int    kHigh = (int)ceil(5000.0 / binHz);
    double num = 0.0, den = 0.0, hi = 0.0;
    int k;

    for (k = 1; k <= n2; k++) {
        double p = (double)mag[k] * (double)mag[k];

        num += p * (double)k * binHz;
        den += p;
        if (k >= kHigh)
            hi += p;
    }
    *centroidHz = (den > 1e-30) ? (num / den) : 0.0;
    *highPct    = (den > 1e-30) ? (100.0 * hi / den) : 0.0;
}

static double rp_median(double* v, int n)
{
    int i, j;

    if (n <= 0)
        return 0.0;
    for (i = 1; i < n; i++) {
        double key = v[i];

        j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
    return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* S4: staerkstes Nebenmaximum der Autokorrelation im Bereich
 * [lagMinMs, lagMaxMs]. Der Mittelwert des Fensters wird abgezogen (kein
 * DC-Buckel), alle Verzoegerungen nutzen dieselbe Summenlaenge (vergleichbare
 * Werte).
 *
 * Warum zwei Bereiche: Bei einem tonalen Signal liegt das staerkste
 * Nebenmaximum immer bei einem Vielfachen der Periodendauer (bei 130.8 Hz
 * also 7.6 ms, 15.3 ms, ...) und ist dort fast 1.0 - unabhaengig vom
 * Verfahren. Ein "kleiner Raum"-Eindruck waere dagegen eine Kopie bei einer
 * Verzoegerung, die NICHT zur Periode passt (1..5 ms, unterhalb der
 * Grundperiode). Beide Bereiche werden deshalb getrennt gemeldet. */
static void rp_acf_peak(const float* x, long from, long len,
                        int lagMinMs, int lagMaxMs,
                        double* lagMs, double* height)
{
    const int lagMin = PL_SR * lagMinMs / 1000;
    const int lagMax = PL_SR * lagMaxMs / 1000;
    const int ofs    = lagMin - 1;
    const int cnt    = lagMax - lagMin + 3;
    double* r;
    double mean = 0.0, r0 = 0.0, best = -2.0;
    int bestLag = 0;
    long l, L;
    int lag, i;

    *lagMs  = 0.0;
    *height = 0.0;
    if (len < (long)lagMax * 2)
        return;
    L = len - (long)lagMax;

    for (l = 0; l < len; l++)
        mean += (double)x[from + l];
    mean /= (double)len;

    r = (double*)malloc((size_t)cnt * sizeof(double));
    if (r == NULL)
        return;

    for (l = 0; l < L; l++) {
        double a = (double)x[from + l] - mean;
        r0 += a * a;
    }
    if (r0 <= 1e-30) {
        free(r);
        return;
    }

    for (i = 0; i < cnt; i++) {
        double s = 0.0;

        lag = ofs + i;
        for (l = 0; l < L; l++) {
            s += ((double)x[from + l] - mean)
               * ((double)x[from + l + lag] - mean);
        }
        r[i] = s / r0;
    }

    for (i = 1; i < cnt - 1; i++) {
        if (r[i] > r[i - 1] && r[i] >= r[i + 1] && r[i] > best) {
            best = r[i];
            bestLag = ofs + i;
        }
    }
    free(r);

    *lagMs  = (double)bestLag * 1000.0 / (double)PL_SR;
    *height = best;
}

/* S2: RMS in 20-ms-Fenstern; Min/Max in dB und Spannweite in dB. */
static void rp_rms_spread(const float* x, long n, long t0,
                          double* minDb, double* maxDb, double* spreadDb)
{
    const long w = PL_SR / 50;   /* 20 ms */
    double lo = 1e9, hi = -1e9;
    long t;

    for (t = t0; t + w <= n; t += w) {
        double rms = rms_win(x, t, t + w);
        double db  = (rms > 1e-9) ? 20.0 * log10(rms) : -180.0;

        if (db < lo) lo = db;
        if (db > hi) hi = db;
    }
    if (hi < lo) {
        lo = 0.0;
        hi = 0.0;
    }
    *minDb    = lo;
    *maxDb    = hi;
    *spreadDb = hi - lo;
}

static double rp_db(double lin)
{
    return (lin > 1e-9) ? 20.0 * log10(lin) : -180.0;
}

/* ----------------------- Ergebnis-Sammlung ------------------------- */

typedef struct {
    const char* label;
    int    hasS1, hasS2, hasS3, hasS4;
    double rmsDb[PL_PC_MODES];
    double s1Db[PL_PC_MODES];
    double s2MinDb[PL_PC_MODES], s2MaxDb[PL_PC_MODES], s2SpreadDb[PL_PC_MODES];
    double s3Max[PL_PC_MODES];
    double s4LagMs[PL_PC_MODES], s4Height[PL_PC_MODES];
    double s4ShortLagMs[PL_PC_MODES], s4ShortHeight[PL_PC_MODES];
    double centroid[PL_PC_MODES], highPct[PL_PC_MODES];
} PL_RPSum;

static PL_RPSum g_rp_sum[8];
static int     g_rp_nsum = 0;

/* Formatiert ein Autokorrelations-Nebenmaximum. Kleine/negative Werte sind
 * kein Hinweis auf eine hoerbare Kopie und werden als "keins" gemeldet. */
static void rp_fmt_acf(char* buf, size_t sz, double lagMs, double h)
{
    if (!(h > 0.10))
        snprintf(buf, sz, "keins <0.10");
    else
        snprintf(buf, sz, "%.2f ms / %.3f", lagMs, h);
}

/* Messung eines Signals: alle Spalten aus g_pc_mode_index (inkl. Gradient). */
static void rp_measure(const char* label, const PL_RPSig* cfg, long n, int wheel,
                       int doS1, int doS2, int doS3, int doS4)
{
    PL_RPSum* sum = &g_rp_sum[g_rp_nsum];
    PL_RPSpec spec;
    float* in  = NULL;
    float* out[PL_PC_MODES];
    double dryRmsDb, dryCentroid = 0.0, dryHigh = 0.0;
    double dryLagMs = 0.0, dryHeight = 0.0;
    double dryShortLagMs = 0.0, dryShortHeight = 0.0;
    int haveSpec = 0;
    int on;

    memset(sum, 0, sizeof(*sum));
    memset(out, 0, sizeof(out));
    sum->label = label;
    sum->hasS1 = doS1;
    sum->hasS2 = doS2;
    sum->hasS3 = doS3;
    sum->hasS4 = doS4;

    in = (float*)malloc((size_t)n * sizeof(float));
    for (on = 0; on < PL_PC_MODES; on++)
        out[on] = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(in);
        return;
    }
    for (on = 0; on < PL_PC_MODES; on++) {
        if (out[on] == NULL) {
            int j;
            printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
            g_fail++;
            free(in);
            for (j = 0; j < PL_PC_MODES; j++)
                free(out[j]);
            return;
        }
    }

    rp_build_saw(in, n, cfg);
    dryRmsDb = rp_db(rms_win(in, (long)(PL_RP_ANALYSE_AB), n));

    haveSpec = rp_spec_init(&spec, PL_FFT);
    if (haveSpec) {
        long mid = (n - PL_FFT) / 2;

        rp_spec_mag(&spec, in + mid);
        rp_s6_frame(spec.mag, PL_FFT, &dryCentroid, &dryHigh);
    }

    for (on = 0; on < PL_PC_MODES; on++) {
        void* h = make_engine_pc_mode(g_pc_mode_index[on]);

        if (h == NULL) {
            int j;
            printf("  Fehler: Engine-Allokation fehlgeschlagen\n");
            g_fail++;
            if (haveSpec) rp_spec_free(&spec);
            free(in);
            for (j = 0; j < PL_PC_MODES; j++)
                free(out[j]);
            return;
        }
        if (!wheel) {
            /* Konstanter Faktor: Glaettungszustand direkt auf den Zielwert,
             * damit nicht die erste halbe Sekunde von 1.0 hochgleitet. */
            sparta_pitchShift_resetFactor(h, (float)PL_RP_FACTOR);
            render_buf_const(h, out[on], n, in, (float)PL_RP_FACTOR);
        } else {
            render_pitchwheel(h, out[on], n, in);
        }
        sparta_pitchShift_destroy(&h);
    }

    printf("\n[P] %s\n", label);
    printf("    Dauer %.2f s | Eingang RMS %.2f dBFS | Eingang Schwerpunkt %.0f Hz"
           " | Eingang >5 kHz %.3f %%\n",
           (double)n / (double)PL_SR, dryRmsDb, dryCentroid, dryHigh);

    if (doS4) {
        long from = (wheel) ? (long)(0.62 * (double)PL_SR)
                            : (n - 8192) / 2;
        long len  = 8192;

        if (from + len > n)
            len = n - from;
        rp_acf_peak(in, from, len, 1, 20, &dryLagMs, &dryHeight);
        rp_acf_peak(in, from, len, 1, 5, &dryShortLagMs, &dryShortHeight);
    }

    for (on = 0; on < PL_PC_MODES; on++) {
        const float* y = out[on];

        sum->rmsDb[on] = rp_db(rms_win(y, (long)(PL_RP_ANALYSE_AB), n));

        if (doS2)
            rp_rms_spread(y, n, (long)(PL_RP_ANALYSE_AB),
                          &sum->s2MinDb[on], &sum->s2MaxDb[on],
                          &sum->s2SpreadDb[on]);

        if (doS3 && wheel) {
            const long cycle = 2L * PL_RP_WHEEL_HALF;
            double worst = 0.0;
            long ev;

            for (ev = PL_RP_WHEEL_LEAD; ev + cycle <= n; ev += PL_RP_WHEEL_HALF) {
                long c = ev + PL_LAT;
                double r;

                if (c + 1024 >= n || c - 1024 < 0)
                    continue;
                r = click_ratio(y, c - 1024, c + 1024);
                if (r > worst)
                    worst = r;
            }
            sum->s3Max[on] = worst;
        }

        if (doS4) {
            long from = (wheel) ? (long)(0.62 * (double)PL_SR)
                                : (n - 8192) / 2;
            long len  = 8192;

            if (from + len > n)
                len = n - from;
            rp_acf_peak(y, from, len, 1, 20,
                        &sum->s4LagMs[on], &sum->s4Height[on]);
            rp_acf_peak(y, from, len, 1, 5,
                        &sum->s4ShortLagMs[on], &sum->s4ShortHeight[on]);
        }

        if (haveSpec) {
            double* vS1   = NULL;
            double* vCent = NULL;
            double* vHigh = NULL;
            int nf = 0, cap;
            long t;

            cap = (int)((n - (long)(PL_RP_ANALYSE_AB)) / (long)PL_HOP) + 1;
            if (cap < 1)
                cap = 1;
            vCent = (double*)malloc((size_t)cap * sizeof(double));
            vHigh = (double*)malloc((size_t)cap * sizeof(double));
            if (doS1)
                vS1 = (double*)malloc((size_t)cap * sizeof(double));
            if (vCent != NULL && vHigh != NULL && (!doS1 || vS1 != NULL)) {
                for (t = (long)(PL_RP_ANALYSE_AB); t + PL_FFT <= n; t += PL_HOP) {
                    double cent, high;

                    rp_spec_mag(&spec, y + t);
                    rp_s6_frame(spec.mag, PL_FFT, &cent, &high);
                    vCent[nf] = cent;
                    vHigh[nf] = high;
                    if (doS1)
                        vS1[nf] = rp_s1_frame(spec.mag, PL_FFT);
                    nf++;
                }
                if (nf > 0) {
                    sum->centroid[on] = rp_median(vCent, nf);
                    sum->highPct[on]  = rp_median(vHigh, nf);
                    if (doS1)
                        sum->s1Db[on] = rp_median(vS1, nf);
                }
            }
            free(vS1);
            free(vCent);
            free(vHigh);
        }
    }
    if (haveSpec)
        rp_spec_free(&spec);

    /* Ausgabe: eine Spalte je Phase-Lock-Modus. */
    pc_head("Messgroesse");
    pc_row("Pegel RMS (dBFS)", sum->rmsDb, 2, 10);
    if (doS1)
        pc_row("S1 Harm. Schaerfe (dB)", sum->s1Db, 2, 10);
    if (doS2) {
        pc_row("S2 RMS min (dBFS)", sum->s2MinDb, 2, 10);
        pc_row("S2 RMS max (dBFS)", sum->s2MaxDb, 2, 10);
        pc_row("S2 Spannweite (dB)", sum->s2SpreadDb, 2, 10);
    }
    if (doS3)
        pc_row("S3 Klick-Ratio (max)", sum->s3Max, 4, 12);
    if (doS4) {
        char sLong[PL_PC_MODES][32];
        char sShort[PL_PC_MODES][32];
        const char* pLong[PL_PC_MODES];
        const char* pShort[PL_PC_MODES];
        char a[32], b[32];
        int q;

        for (q = 0; q < PL_PC_MODES; q++) {
            rp_fmt_acf(sLong[q], sizeof(sLong[q]),
                       sum->s4LagMs[q], sum->s4Height[q]);
            rp_fmt_acf(sShort[q], sizeof(sShort[q]),
                       sum->s4ShortLagMs[q], sum->s4ShortHeight[q]);
            pLong[q] = sLong[q];
            pShort[q] = sShort[q];
        }
        pc_row_str("S4 Nebenmax 1-20 ms", pLong);
        pc_row_str("S4 Nebenmax 1-5 ms", pShort);
        rp_fmt_acf(a, sizeof(a), dryLagMs, dryHeight);
        rp_fmt_acf(b, sizeof(b), dryShortLagMs, dryShortHeight);
        printf("      trocken: 1-20 ms %s | 1-5 ms %s\n", a, b);
    }
    pc_row("S6 Schwerpunkt (Hz)", sum->centroid, 1, 10);
    pc_row("S6 Anteil > 5 kHz (%)", sum->highPct, 3, 12);

    free(in);
    {
        int q;
        for (q = 0; q < PL_PC_MODES; q++)
            free(out[q]);
    }
    g_rp_nsum++;
}

/* S5: Langzeit-Drift eines 20-s-Laufs mit konstantem Faktor: RMS im ersten
 * gegen RMS im letzten 500-ms-Fenster, in Prozent, plus 2-s-Zeitprofil.
 * Wird zweimal aufgerufen (Faktor 1.1892 und Kontrolle Faktor 1.0), damit
 * sichtbar wird, ob eine Drift am Verfahren oder an der Transposition haengt. */
static void rp_drift_run(const char* label, double factor, long n,
                         const PL_RPSig* cfg)
{
    float* in  = NULL;
    float* out = NULL;
    double first, last;
    int on;

    in  = (float*)malloc((size_t)n * sizeof(float));
    out = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL || out == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(in);
        free(out);
        return;
    }
    rp_build_saw(in, n, cfg);

    printf("\n[S5] %s, %.2f s\n", label, (double)n / (double)PL_SR);
    for (on = 0; on < PL_PC_MODES; on++) {
        void* h = make_engine_pc_mode(g_pc_mode_index[on]);

        if (h == NULL) {
            printf("  Fehler: Engine-Allokation fehlgeschlagen\n");
            g_fail++;
            free(in);
            free(out);
            return;
        }
        sparta_pitchShift_resetFactor(h, (float)factor);
        render_buf_const(h, out, n, in, (float)factor);
        sparta_pitchShift_destroy(&h);

        first = rms_win(out, PL_SR / 2, PL_SR);            /* 0.5 .. 1.0 s */
        last  = rms_win(out, n - PL_SR / 2, n);            /* 19.5 .. 20.0 s */
        printf("    %-6s: erstes Fenster %.5f, letztes Fenster %.5f, "
               "Drift %+.2f %% (%+.2f dB)\n",
               g_pc_mode_name[on], first, last,
               rel_dev_pct(last, first),
               20.0 * log10((last > 1e-12 ? last : 1e-12)
                            / (first > 1e-12 ? first : 1e-12)));
        /* Zeitprofil in 2-s-Fenstern: unterscheidet monotones Absinken von
         * langsamem Schweben (Beating). */
        {
            long w;

            printf("             RMS je 2-s-Fenster:");
            for (w = 0; w + 2L * PL_SR <= n; w += 2L * PL_SR)
                printf(" %.3f", rms_win(out, w, w + 2L * PL_SR));
            printf("\n");
        }
    }
    free(in);
    free(out);
}

/* Zusammenfassende Tabellen ueber alle Signale (Spalten = g_pc_mode_name). */
static void rp_summary(void)
{
    int i, q;

    printf("\n--- Teil 3, Zusammenfassung je Phase-Lock-Modus "
           "(Spalten = Aus/Voll/Schmal/Traege) ---\n");

    printf("\n  Pegel (dBFS)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++)
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].rmsDb, 2, 10);

    printf("\n  S1 Harmonische Schaerfe (dB, Median)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++) {
        if (!g_rp_sum[i].hasS1)
            continue;
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].s1Db, 2, 10);
    }

    printf("\n  S2 Pegelstabilitaet, RMS-Spannweite in 20-ms-Fenstern (dB)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++) {
        if (!g_rp_sum[i].hasS2)
            continue;
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].s2SpreadDb, 2, 10);
    }

    printf("\n  S3 Klick-Ratio beim schnellen Pitch-Rad (Maximum)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++) {
        if (!g_rp_sum[i].hasS3)
            continue;
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].s3Max, 4, 12);
    }

    printf("\n  S4 Autokorrelation, staerkstes Nebenmaximum 1-20 ms "
           "(Lage ms / Hoehe)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++) {
        char buf[48];

        if (!g_rp_sum[i].hasS4)
            continue;
        printf("  %-46s", g_rp_sum[i].label);
        for (q = 0; q < PL_PC_MODES; q++) {
            rp_fmt_acf(buf, sizeof(buf),
                       g_rp_sum[i].s4LagMs[q], g_rp_sum[i].s4Height[q]);
            printf(" %17s", buf);
        }
        printf("\n");
    }
    printf("  Hinweis: 7.65 ms = 1 Periode, 15.29 ms = 2 Perioden bei 130.8 Hz.\n"
           "  Bei tonalen Signalen liegen die Nebenmaxima immer dort (~1.0);\n"
           "  ein Lagewechsel zwischen Modi ist dann ein Gleichstand, kein Delay.\n");

    printf("\n  S4b Autokorrelation unterhalb der Grundperiode, 1-5 ms "
           "(Lage ms / Hoehe)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++) {
        char buf[48];

        if (!g_rp_sum[i].hasS4)
            continue;
        printf("  %-46s", g_rp_sum[i].label);
        for (q = 0; q < PL_PC_MODES; q++) {
            rp_fmt_acf(buf, sizeof(buf),
                       g_rp_sum[i].s4ShortLagMs[q],
                       g_rp_sum[i].s4ShortHeight[q]);
            printf(" %17s", buf);
        }
        printf("\n");
    }

    printf("\n  S6 Spektraler Schwerpunkt (Hz)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++)
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].centroid, 1, 10);

    printf("\n  S6 Anteil > 5 kHz (%%)\n");
    pc_head_sum("Signal");
    for (i = 0; i < g_rp_nsum; i++)
        pc_row_sum(g_rp_sum[i].label, g_rp_sum[i].highPct, 3, 12);

    printf("\n");
}

/* Fuehrt alle Messungen von Teil 3 aus. */
static void rp_suite(void)
{
    PL_RPSig cfg;
    long n;

    printf("\n==============================================================\n");
    printf("TEIL 3 (Messung): realistische Signale, fuenf Phase-Lock-Modi\n");
    printf("Reine Ausgabe, keine Erwartungen - der Test bleibt gruen.\n");
    printf("Hinweis: nur 48 kHz; 44,1 kHz ist hier nicht abgedeckt.\n");
    printf("==============================================================\n");

    g_rp_nsum = 0;

    /* P1: Saegezahn 110 Hz, 8 Harmonische, konstanter Faktor -> S1. */
    n = (long)(3.0 * PL_SR);
    cfg.nHarm = 8; cfg.vibrato = 0; cfg.formant = 0;
    cfg.noiseDb = 0.0; cfg.peak = 0.30;
    rp_measure("P1 Saegezahn 110 Hz / 8 Harm / konstant", &cfg, n, 0,
               1, 0, 0, 1);

    /* P2: Saegezahn mit Vibrato (5 Hz, +-30 Cent) -> S2/S4. */
    cfg.nHarm = 8; cfg.vibrato = 1; cfg.formant = 0;
    cfg.noiseDb = 0.0; cfg.peak = 0.30;
    rp_measure("P2 Saegezahn 110 Hz + Vibrato 5 Hz/30 Cent", &cfg, n, 0,
               0, 1, 0, 1);

    /* P3: schnelle Pitch-Rad-Bewegung 1.0 <-> 2.0, 12 Zyklen -> S3. */
    n = (long)(3.5 * PL_SR);
    cfg.nHarm = 8; cfg.vibrato = 0; cfg.formant = 0;
    cfg.noiseDb = 0.0; cfg.peak = 0.30;
    rp_measure("P3 Saegezahn + Pitch-Rad 1.0-2.0 (120 ms)", &cfg, n, 1,
               0, 1, 1, 1);

    /* P4: vokalaehnlich (Formanten 700 / 1200 Hz) -> S2/S4. */
    n = (long)(3.0 * PL_SR);
    cfg.nHarm = 16; cfg.vibrato = 0; cfg.formant = 1;
    cfg.noiseDb = 0.0; cfg.peak = 0.30;
    rp_measure("P4 Saegezahn + Formanten 700/1200 Hz", &cfg, n, 0,
               0, 1, 0, 1);

    /* P5: Saegezahn + weisses Rauschen, SNR 20 dB -> S2/S4/S6. */
    n = (long)(3.0 * PL_SR);
    cfg.nHarm = 8; cfg.vibrato = 0; cfg.formant = 0;
    cfg.noiseDb = 20.0; cfg.peak = 0.30;
    rp_measure("P5 Saegezahn + Rauschen (SNR 20 dB)", &cfg, n, 0,
               0, 1, 0, 1);

    /* S5: Langzeit-Drift am Vibrato-Signal (20 s) und Kontrolle ohne
     * Transposition (Faktor 1.0) - zeigt, ob die Drift an der Bewegung oder
     * am Verschieben haengt. */
    cfg.nHarm = 8; cfg.vibrato = 1; cfg.formant = 0;
    cfg.noiseDb = 0.0; cfg.peak = 0.30;
    rp_drift_run("Vibrato-Saegezahn, Faktor 1.1892", PL_RP_FACTOR,
                 20L * PL_SR, &cfg);
    rp_drift_run("Kontrolle: Vibrato-Saegezahn, Faktor 1.0", 1.0,
                 20L * PL_SR, &cfg);

    rp_summary();
}

/* ==================================================================== */
/*  TEIL 4: dauerhaft schwankender Faktor (der vom Nutzer beschriebene   */
/*          Snap-to-Note-Fall) - nur Messausgabe, keine Erwartungen      */
/* ==================================================================== */
/*
 * Hintergrund: Im Snap-to-Note-Modus wird der Faktor aus "Zielnote geteilt
 * durch erkannte Eingangstonhoehe" gebildet. Eine gehaltene Stimme steht nie
 * exakt still: Wobble/Vibrato von +-30 Cent bei 5 Hz laesst den Faktor in
 * JEDEM Analysefenster neu wandern. Das Identity Phase Locking bestimmt seine
 * Spektralspitzen und Gebietsgrenzen pro Frame neu; bei permanentem
 * Faktorschwanken springen diese Grenzen und erzeugen Amplitudenmodulation
 * ("Kompressionsartefakte", "beigemischter Synthesizer").
 *
 * Aufbau: vokalaehnlicher C3-Saegezahn (16 Harmonische, Formanten 700/1200 Hz).
 *   a) Wobble: Eingangstonhoehe +-30 Cent bei 5 Hz; Faktor wird kontinuierlich
 *      als Ziel/Eingang nachgefuehrt. Zwei Ziele: F3 = 1.335 und "H3" laut
 *      Vorgabe = 1.498 (1.498 entspricht im Cents-Raster eher G3; es zaehlt
 *      der vorgegebene Faktor).
 *   b) zusaetzlich langsames Abdriften um +-10 Cent ueber 2 s (instabile
 *      Stimme).
 *   c) Gegenprobe: identisches Signal, aber KONSTANTER Faktor (Fixed-A4-Fall).
 *
 * Messgroessen je Fall und Schalterstellung (AUS/AN):
 *   AM-Tiefe     : RMS in 10-ms-Fenstern, Spannweite (dB) und Modulationsgrad.
 *   Harm.Schaerfe: Teilton-Energie gegen Luecken (Median ueber Frames).
 *   Schwerpunkt  : spektraler Schwerpunkt in Hz (Formant-/Synthesizer-Verdacht).
 *   Klick-Ratio  : Maximum ueber den Lauf (2048-Sample-Fenster, Hop 1024).
 *   Pegel        : RMS in dBFS.
 * Es wird NICHTS geprueft; der Test bleibt gruen. Die Zahlen sind zum
 * Bewerten gedacht.
 */

#define PL_T4_F0_C3        ( 130.81 )
#define PL_T4_WOBBLE_CENTS ( 30.0 )
#define PL_T4_WOBBLE_HZ    ( 5.0 )
#define PL_T4_DRIFT_CENTS  ( 10.0 )
#define PL_T4_DRIFT_HZ     ( 0.5 )   /* Periode 2 s */
#define PL_T4_RATIO_F3     ( 1.335 )
#define PL_T4_RATIO_H3     ( 1.498 )

/* Momentane Stimmverstimmung in Cent (Wobble, optional langsamer Drift). */
static double t4_cents(long i, int withDrift)
{
    double c = PL_T4_WOBBLE_CENTS
             * sin(2.0 * PL_PI * PL_T4_WOBBLE_HZ * (double)i / (double)PL_SR);

    if (withDrift)
        c += PL_T4_DRIFT_CENTS
           * sin(2.0 * PL_PI * PL_T4_DRIFT_HZ * (double)i / (double)PL_SR);
    return c;
}

/* Vokalaehnliches C3-Signal; Grundton folgt der momentanen Verstimmung. */
static void t4_build_vocal(float* dst, long n, int withDrift)
{
    double phase = 0.0, peakAbs = 0.0;
    long i;
    int h;

    for (i = 0; i < n; i++) {
        double f = PL_T4_F0_C3 * pow(2.0, t4_cents(i, withDrift) / 1200.0);
        double s = 0.0;

        for (h = 1; h <= 16; h++) {
            double w = 1.0 / (double)h;

            w *= rp_gauss((double)h * PL_T4_F0_C3, 700.0, 150.0)
               + rp_gauss((double)h * PL_T4_F0_C3, 1200.0, 150.0);
            s += w * sin((double)h * phase);
        }
        dst[i] = (float)s;
        phase += 2.0 * PL_PI * f / (double)PL_SR;
        if (phase > 2.0 * PL_PI)
            phase -= 2.0 * PL_PI;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }

    if (peakAbs > 1e-12) {
        const double sc = 0.30 / peakAbs;

        for (i = 0; i < n; i++)
            dst[i] = (float)((double)dst[i] * sc);
    }
}

/* Blockweiser Durchlauf. trackInput=1: Faktor = ratio * 2^(-cents/1200),
 * also Ziel/Eingangstonhoehe kontinuierlich nachgefuehrt; sonst konstant. */
static void t4_render(void* h, float* out, long n, const float* in,
                      double ratio, int trackInput, int withDrift)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;

    while (t < n) {
        long remain = n - t;
        int m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;
        double f = ratio;

        if (trackInput)
            f *= pow(2.0, -t4_cents(t, withDrift) / 1200.0);
        for (i = 0; i < m; i++)
            inb[i] = in[t + i];
        sparta_pitchShift_apply(h, (float)f, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* AM-Tiefe: RMS in 10-ms-Fenstern, Spannweite in dB und Modulationsgrad
 * m = (max-min)/(max+min) der linearen Fenster-RMS-Werte. */
static void t4_am_depth(const float* x, long n, long t0,
                        double* spanDb, double* modDegree)
{
    const long w = PL_SR / 100;   /* 10 ms */
    double lo = 1e9, hi = -1e9;
    long t;

    for (t = t0; t + w <= n; t += w) {
        double r = rms_win(x, t, t + w);

        if (r < lo) lo = r;
        if (r > hi) hi = r;
    }
    if (hi < lo || hi <= 0.0) {
        *spanDb = 0.0;
        *modDegree = 0.0;
        return;
    }
    *spanDb    = rp_db(hi) - rp_db(lo);
    *modDegree = (hi + lo > 1e-12) ? (hi - lo) / (hi + lo) : 0.0;
}

/* Harmonische Schaerfe bei bekannter Ausgangs-Grundfrequenz f0Out
 * (Teilton-Energie gegen Luecken, in dB; hoeher = klarer). */
static double t4_harm_sharpness(const float* mag, int N, double f0Out)
{
    const double binHz = (double)PL_SR / (double)N;
    const int    n2    = N / 2;
    double peakSum = 0.0, gapSum = 0.0;
    int nPeak = 0, nGap = 0;
    int m, k;

    for (m = 1; m <= 8; m++) {
        int c  = (int)floor((double)m * f0Out / binHz + 0.5);
        int cn = (int)floor((double)(m + 1) * f0Out / binHz + 0.5);

        for (k = c - 3; k <= c + 3; k++) {
            if (k >= 0 && k <= n2) {
                peakSum += (double)mag[k] * (double)mag[k];
                nPeak++;
            }
        }
        if (m < 8) {
            for (k = c + 4; k <= cn - 4; k++) {
                if (k >= 0 && k <= n2) {
                    gapSum += (double)mag[k] * (double)mag[k];
                    nGap++;
                }
            }
        }
    }
    if (nPeak == 0 || nGap == 0)
        return 0.0;
    {
        const double p = peakSum / (double)nPeak;
        const double g = gapSum / (double)nGap;

        if (g <= 1e-30 || p <= 0.0)
            return 0.0;
        return 10.0 * log10(p / g);
    }
}

/* Klick-Ratio als Maximum ueber den Lauf (2048-Sample-Fenster, Hop 1024). */
static double t4_click_max(const float* x, long n, long t0)
{
    const long w = 2048, hop = 1024;
    double worst = 0.0;
    long t;

    for (t = t0; t + w <= n; t += hop) {
        double r = click_ratio(x, t, t + w);

        if (r > worst)
            worst = r;
    }
    return worst;
}

typedef struct {
    const char* label;
    double levelDb[PL_PC_MODES];
    double amSpanDb[PL_PC_MODES], amMod[PL_PC_MODES];
    double sharpDb[PL_PC_MODES];
    double centroid[PL_PC_MODES];
    double clickMax[PL_PC_MODES];
} PL_T4Sum;

static PL_T4Sum g_t4_sum[8];
static int     g_t4_nsum = 0;

/* Ein Fall: alle Spalten aus g_pc_mode_index (inkl. Gradient); nur Ausgabe. */
static void t4_measure(const char* label, double ratio,
                       int trackInput, int withDrift)
{
    const long n  = 3L * PL_SR;
    const long t0 = PL_SR / 2;   /* 0.5 s: Latenz/Glaettung eingeschwungen */
    PL_T4Sum* sum = &g_t4_sum[g_t4_nsum];
    PL_RPSpec spec;
    float* in = NULL;
    float* out[PL_PC_MODES];
    int haveSpec = 0;
    int on;

    memset(sum, 0, sizeof(*sum));
    memset(out, 0, sizeof(out));
    sum->label = label;

    in = (float*)malloc((size_t)n * sizeof(float));
    for (on = 0; on < PL_PC_MODES; on++)
        out[on] = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(in);
        return;
    }
    for (on = 0; on < PL_PC_MODES; on++) {
        if (out[on] == NULL) {
            int j;
            printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
            g_fail++;
            free(in);
            for (j = 0; j < PL_PC_MODES; j++)
                free(out[j]);
            return;
        }
    }

    t4_build_vocal(in, n, withDrift);
    haveSpec = rp_spec_init(&spec, PL_FFT);

    for (on = 0; on < PL_PC_MODES; on++) {
        void* h = make_engine_pc_mode(g_pc_mode_index[on]);
        const double f0 = ratio * (trackInput
                                   ? pow(2.0, -t4_cents(0, withDrift) / 1200.0)
                                   : 1.0);

        if (h == NULL) {
            int j;
            printf("  Fehler: Engine-Allokation fehlgeschlagen\n");
            g_fail++;
            if (haveSpec) rp_spec_free(&spec);
            free(in);
            for (j = 0; j < PL_PC_MODES; j++)
                free(out[j]);
            return;
        }
        sparta_pitchShift_resetFactor(h, (float)f0);
        t4_render(h, out[on], n, in, ratio, trackInput, withDrift);
        sparta_pitchShift_destroy(&h);
    }

    for (on = 0; on < PL_PC_MODES; on++) {
        const float* y = out[on];
        double* vSharp = NULL;
        double* vCent  = NULL;
        int nf = 0, cap;

        sum->levelDb[on]  = rp_db(rms_win(y, t0, n));
        t4_am_depth(y, n, t0, &sum->amSpanDb[on], &sum->amMod[on]);
        sum->clickMax[on] = t4_click_max(y, n, t0);

        if (haveSpec) {
            cap = (int)((n - t0) / (long)PL_HOP) + 1;
            if (cap < 1)
                cap = 1;
            vSharp = (double*)malloc((size_t)cap * sizeof(double));
            vCent  = (double*)malloc((size_t)cap * sizeof(double));
            if (vSharp != NULL && vCent != NULL) {
                double high;
                long t;

                for (t = t0; t + PL_FFT <= n; t += PL_HOP) {
                    rp_spec_mag(&spec, y + t);
                    vSharp[nf] = t4_harm_sharpness(spec.mag, PL_FFT,
                                                   PL_T4_F0_C3 * ratio);
                    rp_s6_frame(spec.mag, PL_FFT, &vCent[nf], &high);
                    nf++;
                }
            }
            if (nf > 0) {
                sum->sharpDb[on]  = rp_median(vSharp, nf);
                sum->centroid[on] = rp_median(vCent, nf);
            }
            free(vSharp);
            free(vCent);
        }
    }
    if (haveSpec)
        rp_spec_free(&spec);

    printf("\n[T4] %s\n", label);
    printf("    Faktor %.3f %s | Eingang %s\n",
           ratio,
           trackInput ? "(Ziel/Eingang nachgefuehrt)" : "(konstant)",
           withDrift ? "mit Drift +-10 Cent/2 s" : "ohne Drift");
    pc_head("Messgroesse");
    pc_row("Pegel RMS (dBFS)", sum->levelDb, 2, 10);
    pc_row("AM Spannweite (dB)", sum->amSpanDb, 2, 10);
    pc_row("AM Modulationsgrad", sum->amMod, 3, 12);
    pc_row("Harm. Schaerfe (dB)", sum->sharpDb, 2, 10);
    pc_row("Schwerpunkt (Hz)", sum->centroid, 1, 10);
    pc_row("Klick-Ratio (max)", sum->clickMax, 4, 12);

    g_t4_nsum++;
    free(in);
    {
        int q;
        for (q = 0; q < PL_PC_MODES; q++)
            free(out[q]);
    }
}

static void t4_summary(void)
{
    int i;

    printf("\n--- Teil 4, Zusammenfassung je Phase-Lock-Modus "
           "(Spalten = Aus/Voll/Schmal/Traege) ---\n");

    printf("\n  AM-Tiefe, RMS-Spannweite in 10-ms-Fenstern (dB)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].amSpanDb, 2, 10);

    printf("\n  AM-Tiefe, Modulationsgrad (0 = konstant, 1 = voll ausgesteuert)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].amMod, 3, 12);

    printf("\n  Harmonische Schaerfe (dB, Median)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].sharpDb, 2, 10);

    printf("\n  Spektraler Schwerpunkt (Hz)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].centroid, 1, 10);

    printf("\n  Klick-Ratio (Maximum ueber den Lauf)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].clickMax, 4, 12);

    printf("\n  Pegel (dBFS)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].levelDb, 2, 10);
    printf("\n");
}

/* ==================================================================== */
/*  TEIL 5: Faktor-Raster, Bin-Lage und Wobble je Modus (F1/F2/F3)      */
/* ==================================================================== */
/*
 * Fragestellung des Nutzers: liegt die sinkende harmonische Schaerfe am
 * Faktor selbst oder an der Lage der Obertöne relativ zu den FFT-Bins?
 *
 * F1 rastet den Faktor ueber 0.50..2.00 und misst je Modus. Aus den
 *    schlechtesten Faktoren aller Modi laesst sich ablesen, ob dieselben
 *    Faktoren auffallen (dann haengt es am Faktor) oder ob jeder Modus an
 *    anderen Stellen einbricht (dann an der Lage der Teiltonen).
 * F2 haelt den Faktor fest und legt die Harmonischen einmal exakt auf
 *    Bin-Mitten und einmal exakt zwischen zwei Bins.
 * F3 wiederholt die Wobble-Faelle aus Teil 4 (die Daten stehen in g_t4_sum).
 *
 * Laufzeit: pro Messpunkt 0,5 s Audio (statt 2 s), Auswertung ab 0,15 s
 * (FIFO-/Glaettungs-Latenz ist bis dahin eingeschwungen). 38 Faktor-Punkte x
 * 4 Modi = 76 s Audio; zusammen mit F2 bleibt der Test deutlich unter 30 s.
 */

#define PL_F5_LEN_SEC   ( 0.5 )
#define PL_F5_SKIP_SEC  ( 0.15 )
#define PL_F5_MAX_POINTS ( 48 )

/* Bandbegrenzter Saegezahn (1/h), auf Spitzenwert 0.30 normiert. */
static void f5_build_saw(float* dst, long n, double f0, int nHarm)
{
    double phase = 0.0, peakAbs = 0.0;
    long i;
    int h;

    for (i = 0; i < n; i++) {
        double s = 0.0;

        for (h = 1; h <= nHarm; h++)
            s += sin((double)h * phase) / (double)h;
        dst[i] = (float)s;
        phase += 2.0 * PL_PI * f0 / (double)PL_SR;
        if (phase > 2.0 * PL_PI)
            phase -= 2.0 * PL_PI;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }
    if (peakAbs > 1e-12) {
        const double sc = 0.30 / peakAbs;

        for (i = 0; i < n; i++)
            dst[i] = (float)((double)dst[i] * sc);
    }
}

/* Robuste harmonische Schaerfe fuer alle Grundfrequenzen: mittlere Leistung
 * in +-1 Bin um die erwarteten Harmonischen (m=1..8) gegen die mittlere
 * Leistung aller uebrigen Bins (Abstand > 1 Bin). Anders als die aelteren
 * Varianten braucht sie keine Luecken zwischen den Harmonischen und ist
 * deshalb auch bei Faktor 0.5 (55 Hz -> 4.7 Bins Abstand) definiert.
 * Hoeher = klarer. */
static double f5_harm_sharpness(const float* mag, int N, double f0Out)
{
    const double binHz = (double)PL_SR / (double)N;
    const int    n2    = N / 2;
    double peakSum = 0.0, gapSum = 0.0;
    int nPeak = 0, nGap = 0;
    int m, k;

    for (m = 1; m <= 8; m++) {
        int c = (int)floor((double)m * f0Out / binHz + 0.5);

        for (k = c - 1; k <= c + 1; k++) {
            if (k >= 1 && k <= n2) {
                peakSum += (double)mag[k] * (double)mag[k];
                nPeak++;
            }
        }
    }
    for (k = 1; k <= n2; k++) {
        int isPeak = 0;

        for (m = 1; m <= 8; m++) {
            int c = (int)floor((double)m * f0Out / binHz + 0.5);

            if (k >= c - 1 && k <= c + 1) {
                isPeak = 1;
                break;
            }
        }
        if (!isPeak) {
            gapSum += (double)mag[k] * (double)mag[k];
            nGap++;
        }
    }
    if (nPeak == 0 || nGap == 0)
        return 0.0;
    {
        const double p = peakSum / (double)nPeak;
        const double g = gapSum / (double)nGap;

        if (p <= 0.0 || g <= 1e-30)
            return 0.0;
        return 10.0 * log10(p / g);
    }
}

/* Median der Schaerfe ueber alle Frames ab PL_F5_SKIP_SEC. */
static double f5_sharpness_run(const float* y, long n, double f0Out)
{
    PL_RPSpec spec;
    double* v;
    long t;
    int nf = 0, cap;
    double result = 0.0;

    if (!rp_spec_init(&spec, PL_FFT))
        return 0.0;
    cap = (int)(n / PL_HOP) + 1;
    v = (double*)malloc((size_t)cap * sizeof(double));
    if (v != NULL) {
        for (t = (long)(PL_F5_SKIP_SEC * PL_SR); t + PL_FFT <= n; t += PL_HOP) {
            rp_spec_mag(&spec, y + t);
            v[nf++] = f5_harm_sharpness(spec.mag, PL_FFT, f0Out);
        }
        if (nf > 0)
            result = rp_median(v, nf);
        free(v);
    }
    rp_spec_free(&spec);
    return result;
}

/* Rendert `in` mit festem Faktor in einem Modus und liefert die Schaerfe
 * bezogen auf die erwartete Ausgangs-Grundfrequenz f0Out. */
static double f5_render_mode(const float* in, long n, float factor,
                             int mode, double f0Out)
{
    /* `mode` ist hier die SPALTE aus g_pc_mode_name, nicht der Engine-Modus. */
    void* h = make_engine_pc_mode(g_pc_mode_index[mode]);
    float* out;
    double s;

    if (h == NULL)
        return 0.0;
    out = (float*)malloc((size_t)n * sizeof(float));
    if (out == NULL) {
        sparta_pitchShift_destroy(&h);
        return 0.0;
    }
    sparta_pitchShift_resetFactor(h, factor);
    /* RT-Nachweis: Der eigentliche Sample-Pfad darf weder allokieren noch
     * sperren. Spektralanalyse/Mittelung liegen ausserhalb der Region. */
    pl_rt_guard_enter("sparta-apply");
    render_buf_const(h, out, n, in, factor);
    pl_rt_guard_exit();
    s = f5_sharpness_run(out, n, f0Out);
    free(out);
    sparta_pitchShift_destroy(&h);
    return s;
}

/* Indizes der `want` kleinsten Werte (aufsteigend), ohne Allokation. */
static void f5_worst(const double* s, int npts, int* out, int want)
{
    int i, j, k;

    for (k = 0; k < want; k++) {
        int best = -1;

        for (i = 0; i < npts; i++) {
            int used = 0;

            for (j = 0; j < k; j++)
                if (out[j] == i)
                    used = 1;
            if (used)
                continue;
            if (best < 0 || s[i] < s[best])
                best = i;
        }
        out[k] = best;
    }
}

/* ------------------------------- F1 -------------------------------- */

static double g_f1_factor[PL_F5_MAX_POINTS];
static double g_f1_sharp[PL_F5_MAX_POINTS][PL_PC_MODES];
static int    g_f1_n = 0;

static void f5_f1(void)
{
    const long n = (long)(PL_F5_LEN_SEC * PL_SR);
    static const double extra[] = {
        1.0595, 1.1225, 1.2599, 1.3348, 1.4983, 1.8877, 2.0
    };
    int worst[PL_PC_MODES][5];
    float* in;
    int i, j, m, nf = 0;

    printf("\n---- TEIL 5 / F1: Faktor-Scan "
           "(Saegezahn 110 Hz, 12 Harmonische) ----\n");

    /* Raster 0.50 .. 2.00 in 0.05-Schritten (31 Punkte). */
    for (i = 0; i <= 30; i++)
        g_f1_factor[nf++] = 0.50 + 0.05 * (double)i;
    /* Musikalisch relevante Verhaeltnisse, ohne Doppelungen. */
    for (i = 0; i < (int)(sizeof(extra) / sizeof(extra[0])); i++) {
        int dup = 0;

        for (j = 0; j < nf; j++)
            if (fabs(g_f1_factor[j] - extra[i]) < 1e-6)
                dup = 1;
        if (!dup && nf < PL_F5_MAX_POINTS)
            g_f1_factor[nf++] = extra[i];
    }
    g_f1_n = nf;

    in = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        return;
    }
    f5_build_saw(in, n, PL_RP_F0, 12);

    for (i = 0; i < nf; i++) {
        for (m = 0; m < PL_PC_MODES; m++)
            g_f1_sharp[i][m] = f5_render_mode(
                in, n, (float)g_f1_factor[i], m,
                PL_RP_F0 * g_f1_factor[i]);
    }
    free(in);

    {
        double fmin = g_f1_factor[0], fmax = g_f1_factor[0];

        for (i = 1; i < nf; i++) {
            if (g_f1_factor[i] < fmin) fmin = g_f1_factor[i];
            if (g_f1_factor[i] > fmax) fmax = g_f1_factor[i];
        }
        printf("  Punkte: %d Faktoren (%.2f .. %.2f), Messdauer je Punkt "
               "%.2f s\n", nf, fmin, fmax, PL_F5_LEN_SEC);
    }

    printf("\n  Kennzahlen der harmonischen Schaerfe (dB)\n");
    printf("  %-8s %10s %10s %10s %14s\n",
           "Modus", "Min", "Max", "Mittel", "schlechtester");
    for (m = 0; m < PL_PC_MODES; m++) {
        double mn = 1e9, mx = -1e9, sum = 0.0;
        int imin = 0;

        for (i = 0; i < nf; i++) {
            const double v = g_f1_sharp[i][m];

            sum += v;
            if (v < mn) { mn = v; imin = i; }
            if (v > mx) mx = v;
        }
        printf("  %-8s %10.2f %10.2f %10.2f %10.3f\n",
               g_pc_mode_name[m], mn, mx, sum / (double)nf,
               g_f1_factor[imin]);
    }

    /* Gezielter Blick auf das Raster 1.70..2.00, das in frueheren Messungen
     * die schlechtesten Werte lieferte. Reine Ausgabe je Modus-Spalte. */
    printf("\n  Schaerfe im schlechten Raster 1.70..2.00 (dB)\n");
    pc_head("Faktor");
    for (i = 0; i < nf; i++) {
        char flabel[32];

        if (g_f1_factor[i] < 1.70 - 1e-9 || g_f1_factor[i] > 2.00 + 1e-9)
            continue;
        snprintf(flabel, sizeof(flabel), "%.4f", g_f1_factor[i]);
        pc_row(flabel, g_f1_sharp[i], 2, 10);
    }

    printf("\n  Die fuenf schlechtesten Faktoren je Modus (Schaerfe in dB)\n");
    for (m = 0; m < PL_PC_MODES; m++) {
        /* f5_worst erwartet einen zusammenhaengenden Vektor; die Werte eines
         * Modus liegen spaltenweise, deshalb lokal kopieren. */
        double col[PL_F5_MAX_POINTS];

        for (i = 0; i < nf; i++)
            col[i] = g_f1_sharp[i][m];
        f5_worst(col, nf, worst[m], 5);
        printf("    %-7s:", g_pc_mode_name[m]);
        for (j = 0; j < 5; j++) {
            const int idx = worst[m][j];

            printf("  %.4f (%.2f)", g_f1_factor[idx],
                   g_f1_sharp[idx][m]);
        }
        printf("\n");
    }

    printf("\n  Uebereinstimmung der Top-5-Faktoren zwischen den Modi\n");
    for (i = 0; i < PL_PC_MODES; i++) {
        for (j = i + 1; j < PL_PC_MODES; j++) {
            int a, b, common = 0;
            char list[128];
            size_t pos = 0;

            list[0] = '\0';
            for (a = 0; a < 5; a++) {
                for (b = 0; b < 5; b++) {
                    if (worst[i][a] == worst[j][b]) {
                        common++;
                        pos += (size_t)snprintf(list + pos, sizeof(list) - pos,
                                                "%s%.4f", pos ? ", " : "",
                                                g_f1_factor[worst[i][a]]);
                        if (pos >= sizeof(list))
                            pos = sizeof(list) - 1;
                    }
                }
            }
            printf("    %-7s / %-7s: %d von 5 gemeinsam",
                   g_pc_mode_name[i], g_pc_mode_name[j], common);
            if (common)
                printf(" (%s)", list);
            printf("\n");
        }
    }

    {
        char list[256];
        size_t pos = 0;
        int commonAll = 0;
        int k, mm, jj;

        list[0] = '\0';
        for (k = 0; k < nf; k++) {
            int inAll = 1;

            for (mm = 0; mm < PL_PC_MODES; mm++) {
                int found = 0;

                for (jj = 0; jj < 5; jj++)
                    if (worst[mm][jj] == k)
                        found = 1;
                if (!found) {
                    inAll = 0;
                    break;
                }
            }
            if (inAll) {
                commonAll++;
                pos += (size_t)snprintf(list + pos, sizeof(list) - pos,
                                        "%s%.4f", pos ? ", " : "",
                                        g_f1_factor[k]);
                if (pos >= sizeof(list))
                    pos = sizeof(list) - 1;
            }
        }
        printf("    Alle Spalten gemeinsam: %d von 5", commonAll);
        if (commonAll)
            printf(" (%s)", list);
        printf("\n");
    }
}

/* ------------------------------- F2 -------------------------------- */

static void f5_f2(void)
{
    const double binHz = (double)PL_SR / (double)PL_FFT;
    const double factor = 1.4983;
    const double f0Center = 11.0 * binHz;    /* Harmonische auf Bin-Mitten */
    const double f0Mid = 11.5 * binHz;       /* Harmonische zwischen Bins */
    const long n = (long)(PL_F5_LEN_SEC * PL_SR);
    double sharpCenter[PL_PC_MODES], sharpMid[PL_PC_MODES], diff[PL_PC_MODES];
    float* in;
    int m;

    printf("\n---- TEIL 5 / F2: Lage der Obertöne relativ zu den FFT-Bins ----\n");
    printf("  FFT %d, SR %d: Bin-Abstand %.5f Hz\n",
           PL_FFT, PL_SR, binHz);
    printf("  Grundton Bin-Mitte     : %.5f Hz (11.0 Bins)\n", f0Center);
    printf("  Grundton Zwischenlage  : %.5f Hz (11.5 Bins)\n", f0Mid);
    printf("  Faktor fest            : %.4f\n", factor);

    in = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        return;
    }

    f5_build_saw(in, n, f0Center, 12);
    for (m = 0; m < PL_PC_MODES; m++)
        sharpCenter[m] = f5_render_mode(in, n, (float)factor, m,
                                        f0Center * factor);

    f5_build_saw(in, n, f0Mid, 12);
    for (m = 0; m < PL_PC_MODES; m++)
        sharpMid[m] = f5_render_mode(in, n, (float)factor, m,
                                     f0Mid * factor);
    free(in);

    for (m = 0; m < PL_PC_MODES; m++)
        diff[m] = sharpMid[m] - sharpCenter[m];

    printf("\n  Harmonische Schaerfe (dB)\n");
    printf("  %-8s %12s %14s %12s\n",
           "Modus", "Bin-Mitte", "Bin-Zwischen", "Differenz");
    for (m = 0; m < PL_PC_MODES; m++)
        printf("  %-8s %12.2f %14.2f %+12.2f\n",
               g_pc_mode_name[m], sharpCenter[m], sharpMid[m], diff[m]);
    printf("  Lesart: grosse negative Differenz = Schaerfe bricht ein, wenn die\n"
           "  Obertöne zwischen zwei Bins liegen; kleine Differenz = unabhaengig\n"
           "  von der Bin-Lage.\n");
}

/* ------------------------------- F3 -------------------------------- */

static void f5_f3(void)
{
    int i;

    printf("\n---- TEIL 5 / F3: Wobble-Faelle aus Teil 4 je Modus ----\n");

    printf("\n  Harmonische Schaerfe (dB, Median)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].sharpDb, 2, 10);

    printf("\n  AM-Spannweite in 10-ms-Fenstern (dB)\n");
    pc_head_sum("Fall");
    for (i = 0; i < g_t4_nsum; i++)
        pc_row_sum(g_t4_sum[i].label, g_t4_sum[i].amSpanDb, 2, 10);
}

static void f5_suite(void)
{
    printf("\n==============================================================\n");
    printf("TEIL 5 (Messung): Faktor-Raster, Bin-Lage, Wobble je Modus\n");
    printf("Reine Ausgabe, keine Erwartungen - der Test bleibt gruen.\n");
    printf("==============================================================\n");

    pl_rt_guard_reset();
    f5_f1();
    f5_f2();
    f5_f3();

    if (pl_rt_guard_mechanism_available())
        printf("\n[RT] Engine-Pfad (F1+F2, fuenf Modi): %d Allokationen/Locks "
               "in den geschuetzten Regionen\n",
               pl_rt_guard_violation_count());
    else
        printf("\n[RT] Guard inaktiv (PL_RT_CHECK=OFF) - nichts geprueft\n");
}

/* ==================================================================== */
/*  TEIL 6: Halbtonraster bei FFT 1024 / Oversampling 8 (Live-Einstellung) */
/* ==================================================================== */
/*
 * Fragestellung: bringt die Gebiets-Abbildung (Modus 4) bei der vom Nutzer
 * gefahrenen Einstellung (FFT 1024, Oversampling 8, 48 kHz) hoerbare Vorteile
 * gegenueber Voll/Schmal/Traege? Gemessen wird je Halbton 0..12:
 *
 *   M-S  Harmonische Schaerfe (dB, Median) - Energie in den Teiltonen gegen
 *        die Luecken (gleiche Definition wie TEIL 5, +-1 Bin). Hoeher = klarer.
 *   M-T  Stoeranteil (%): Energie, die NICHT auf den erwarteten transponierten
 *        Teiltonen liegt (Fenster +-1 Bin, m=1..40), relativ zur
 *        Gesamtenergie. Das ist die Messgroesse fuer "Ringmodulator /
 *        zwei Toene / Bitcruncher".
 *   M-M  Modulationstiefe (dB): Spannweite der 10-ms-Fenster-RMS. Das ist die
 *        Messgroesse fuer "schnelle Modulation".
 *   M-H  Hoehenanteil (%): Energie oberhalb 4 kHz relativ zur Gesamtenergie.
 *        Das ist die Messgroesse fuer "verliert Hoehen".
 *
 * Zwei Signale: vokalaehnlich (Saegezahn 130,8 Hz = C3, zwei Formantberge bei
 * 700/1200 Hz) und reiner Saegezahn 130,8 Hz (1/h bis 5,2 kHz).
 *
 * Es wird NICHT geprueft: alle Werte werden gedruckt, der Test bleibt gruen.
 * Laufzeit: 2 Signale x 13 Faktoren x 5 Modi x 0,40 s = 52 s Audio; die
 * Auswertung nutzt dieselben FFT-Helfer wie TEIL 5 (Hop 256).
 */

#define PL_F6_SR       ( 48000 )
#define PL_F6_FFT      ( 1024 )
#define PL_F6_OSAMP    ( 8 )
#define PL_F6_FRAME    ( PL_F6_FFT / PL_F6_OSAMP )      /* 128 = Hop */
#define PL_F6_HOP      ( 256 )                          /* Analyse-Hop */
#define PL_F6_LEN_SEC  ( 0.40 )
#define PL_F6_SKIP_SEC ( 0.15 )
#define PL_F6_F0       ( 130.8 )                        /* C3 */
#define PL_F6_HARM     ( 40 )
#define PL_F6_MODES    ( 6 )
#define PL_F6_REGION   ( 4 )
#define PL_F6_GRADIENT ( 5 )
#define PL_F6_SCHMAL   ( 2 )
#define PL_F6_FULL     ( 1 )
#define PL_F6_NPOINTS  ( 13 )                           /* Halbtoene 0..12 */

static const char* const g_f6_mode_name[PL_F6_MODES] = {
    "Aus", "Voll", "Schmal", "Traege", "Gebiet", "Gradient"
};

/* Vokalaehnlicher Klang: Harmonische von C3, gewichtet mit 1/h und zwei
 * Formantbergen (700 Hz / 1200 Hz). Auf Spitzenwert 0.30 normiert. */
static void f6_build_vocal(float* dst, long n)
{
    double phase = 0.0, peakAbs = 0.0;
    long i;
    int h;

    for (i = 0; i < n; i++) {
        double s = 0.0;

        for (h = 1; h <= PL_F6_HARM; h++) {
            const double f = (double)h * PL_F6_F0;
            const double w = (1.0 / (double)h)
                           * (rp_gauss(f, 700.0, 180.0)
                            + 0.7 * rp_gauss(f, 1200.0, 220.0));

            s += w * sin((double)h * phase);
        }
        dst[i] = (float)s;
        phase += 2.0 * PL_PI * PL_F6_F0 / (double)PL_F6_SR;
        if (phase > 2.0 * PL_PI)
            phase -= 2.0 * PL_PI;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }
    if (peakAbs > 1e-12) {
        for (i = 0; i < n; i++)
            dst[i] = (float)((double)dst[i] * 0.30 / peakAbs);
    }
}

/* Engine genau in der Live-Einstellung des Nutzers (FFT 1024, osamp 8). */
static void* f6_make_engine(int mode)
{
    void* h = NULL;

    sparta_pitchShift_create(&h, 1, PL_F6_FFT, PL_F6_OSAMP, (float)PL_F6_SR);
    if (h == NULL)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setPhaseLockMode(h, mode);
    sparta_pitchShift_resetFactor(h, 1.0f);
    return h;
}

/* Blockweiser Durchlauf mit blockgrossem Hop (128 = 1024/8). */
static void f6_render(void* h, float* out, long n, const float* in, float factor)
{
    float inb[PL_F6_FRAME], outb[PL_F6_FRAME];
    long t = 0;

    while (t < n) {
        const long remain = n - t;
        const int m = (remain < PL_F6_FRAME) ? (int)remain : PL_F6_FRAME;
        int i;

        for (i = 0; i < m; i++)
            inb[i] = in[t + i];
        sparta_pitchShift_apply(h, factor, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* Stoeranteil eines Frames in %: Energie ausserhalb der +-1-Bin-Fenster um die
 * erwarteten transponierten Teiltonen (m=1..PL_F6_HARM). */
static double f6_frame_stray(const float* mag, int N, double f0Out)
{
    const double binHz = (double)PL_F6_SR / (double)N;
    const int    n2    = N / 2;
    double total = 0.0, inband = 0.0;
    int m, k;

    for (k = 1; k <= n2; k++)
        total += (double)mag[k] * (double)mag[k];
    if (total <= 1e-30)
        return 0.0;

    for (m = 1; m <= PL_F6_HARM; m++) {
        const int c = (int)floor((double)m * f0Out / binHz + 0.5);

        if (c > n2)
            break;
        for (k = c - 1; k <= c + 1; k++) {
            if (k >= 1 && k <= n2)
                inband += (double)mag[k] * (double)mag[k];
        }
    }
    if (inband > total)
        inband = total;   /* Fensterueberlappung nicht doppelt zaehlen */

    return 100.0 * (total - inband) / total;
}

/* Hoehenanteil eines Frames in % (Energie oberhalb 4 kHz). */
static double f6_frame_high(const float* mag, int N)
{
    const double binHz = (double)PL_F6_SR / (double)N;
    const int    n2    = N / 2;
    double total = 0.0, hi = 0.0;
    int k;

    for (k = 1; k <= n2; k++) {
        const double p = (double)mag[k] * (double)mag[k];

        total += p;
        if ((double)k * binHz > 4000.0)
            hi += p;
    }
    return (total > 1e-30) ? (100.0 * hi / total) : 0.0;
}

typedef struct {
    double sharpDb;     /* M-S */
    double strayPct;    /* M-T */
    double modSpanDb;   /* M-M */
    double highPct;     /* M-H */
    double levelDb;     /* M-P: RMS in dBFS (nur Diagnose, zeigt Pegelspruenge) */
} PL_F6Meas;

/* Alle Messgroessen eines gerenderten Signals. */
static int f6_measure(const float* y, long n, double f0Out, PL_F6Meas* out)
{
    PL_RPSpec spec;
    double* vSharp;
    double* vStray;
    double* vHigh;
    long t;
    int nf = 0, cap;
    double span, mod;

    out->sharpDb = 0.0;
    out->strayPct = 0.0;
    out->modSpanDb = 0.0;
    out->highPct = 0.0;
    out->levelDb = 0.0;
    if (!rp_spec_init(&spec, PL_F6_FFT))
        return 0;

    cap = (int)(n / PL_F6_HOP) + 1;
    vSharp = (double*)malloc((size_t)cap * sizeof(double));
    vStray = (double*)malloc((size_t)cap * sizeof(double));
    vHigh  = (double*)malloc((size_t)cap * sizeof(double));
    if (vSharp == NULL || vStray == NULL || vHigh == NULL) {
        free(vSharp);
        free(vStray);
        free(vHigh);
        rp_spec_free(&spec);
        return 0;
    }

    for (t = (long)(PL_F6_SKIP_SEC * PL_F6_SR); t + PL_F6_FFT <= n; t += PL_F6_HOP) {
        rp_spec_mag(&spec, y + t);
        vSharp[nf] = f5_harm_sharpness(spec.mag, PL_F6_FFT, f0Out);
        vStray[nf] = f6_frame_stray(spec.mag, PL_F6_FFT, f0Out);
        vHigh[nf]  = f6_frame_high(spec.mag, PL_F6_FFT);
        nf++;
    }
    if (nf > 0) {
        out->sharpDb  = rp_median(vSharp, nf);
        out->strayPct = rp_median(vStray, nf);
        out->highPct  = rp_median(vHigh, nf);
    }
    t4_am_depth(y, n, (long)(PL_F6_SKIP_SEC * PL_F6_SR), &span, &mod);
    out->modSpanDb = span;
    {
        const double r = rms_win(y, (long)(PL_F6_SKIP_SEC * PL_F6_SR), n);

        out->levelDb = (r > 1e-12) ? 20.0 * log10(r) : -120.0;
    }

    free(vSharp);
    free(vStray);
    free(vHigh);
    rp_spec_free(&spec);
    return 1;
}

/* Ein Messpunkt: rendern (unter RT-Guard) und auswerten. */
static int f6_point(const float* in, long n, float factor, int mode,
                    PL_F6Meas* meas)
{
    void* h = f6_make_engine(mode);
    float* out;
    int ok;

    if (h == NULL)
        return 0;
    out = (float*)malloc((size_t)n * sizeof(float));
    if (out == NULL) {
        sparta_pitchShift_destroy(&h);
        return 0;
    }
    sparta_pitchShift_resetFactor(h, factor);
    pl_rt_guard_enter("teil6-apply");
    f6_render(h, out, n, in, factor);
    pl_rt_guard_exit();

    ok = f6_measure(out, n, PL_F6_F0 * (double)factor, meas);
    free(out);
    sparta_pitchShift_destroy(&h);
    return ok;
}

/* Tabelle: Zeilen = Halbton, Spalten = Modi, danach Gebiet-Voll und
 * Gradient-Voll als Deltaspalten. */
static void f6_table(const char* title, const double* v,
                     const double* factors, int prec)
{
    int n0, m;

    printf("\n  %s\n", title);
    printf("  %-3s %-9s", "Ht", "Faktor");
    for (m = 0; m < PL_F6_MODES; m++)
        printf(" %10s", g_f6_mode_name[m]);
    printf(" %12s %12s\n", "Gebiet-Voll", "Grad-Voll");
    for (n0 = 0; n0 < PL_F6_NPOINTS; n0++) {
        printf("  %-3d %-9.4f", n0, factors[n0]);
        for (m = 0; m < PL_F6_MODES; m++)
            printf(" %10.*f", prec, v[n0 * PL_F6_MODES + m]);
        printf(" %+12.*f %+12.*f\n", prec,
               v[n0 * PL_F6_MODES + PL_F6_REGION]
             - v[n0 * PL_F6_MODES + PL_F6_FULL],
               prec,
               v[n0 * PL_F6_MODES + PL_F6_GRADIENT]
             - v[n0 * PL_F6_MODES + PL_F6_FULL]);
    }
}

/* Zusammenfassung einer Messgroesse ueber die Halbtoene 1..12 fuer ein Paar
 * (Vergleichsbasis `refMode`, Kandidat `cmpMode`, beide als Modus-Spalte). */
static void f6_summary(const char* name, const double* v, int higherIsBetter,
                       const char* unit, int refMode, int cmpMode,
                       const char* refName, const char* cmpName)
{
    int n0, better = 0, worse = 0;
    double sumR = 0.0, sumC = 0.0;

    for (n0 = 1; n0 < PL_F6_NPOINTS; n0++) {
        const double d = v[n0 * PL_F6_MODES + cmpMode]
                       - v[n0 * PL_F6_MODES + refMode];

        sumR += v[n0 * PL_F6_MODES + refMode];
        sumC += v[n0 * PL_F6_MODES + cmpMode];
        if (higherIsBetter ? (d > 0.0) : (d < 0.0))
            better++;
        else if (d != 0.0)
            worse++;
    }
    printf("  %-22s %-6s %9.3f  %-6s %9.3f  Delta %+8.3f %s  "
           "besser %2d / schlechter %2d von 12\n",
           name, refName, sumR / 12.0, cmpName, sumC / 12.0,
           (sumC - sumR) / 12.0, unit, better, worse);
}

/* Drei Vergleiche je Messgroesse: Gebiet gegen Voll (bisherige Frage) sowie
 * Gradient gegen Voll und gegen Schmal (neue Frage aus Modus 5). */
static void f6_summary3(const char* name, const double* v, int higherIsBetter,
                        const char* unit)
{
    f6_summary(name, v, higherIsBetter, unit,
               PL_F6_FULL, PL_F6_REGION, "Voll", "Gebiet");
    f6_summary(name, v, higherIsBetter, unit,
               PL_F6_FULL, PL_F6_GRADIENT, "Voll", "Grad.");
    f6_summary(name, v, higherIsBetter, unit,
               PL_F6_SCHMAL, PL_F6_GRADIENT, "Schmal", "Grad.");
}

static void f6_run_signal(const char* label, const float* in, long n)
{
    PL_F6Meas meas[PL_F6_NPOINTS][PL_F6_MODES];
    double factors[PL_F6_NPOINTS];
    double tSharp[PL_F6_NPOINTS * PL_F6_MODES];
    double tStray[PL_F6_NPOINTS * PL_F6_MODES];
    double tMod[PL_F6_NPOINTS * PL_F6_MODES];
    double tHigh[PL_F6_NPOINTS * PL_F6_MODES];
    double tLevel[PL_F6_NPOINTS * PL_F6_MODES];
    int n0, m, ok = 1;

    printf("\n---- TEIL 6 / %s ----\n", label);
    printf("  FFT %d, Oversampling %d, SR %d, Signal %.2f s, Auswertung ab "
           "%.2f s\n", PL_F6_FFT, PL_F6_OSAMP, PL_F6_SR, PL_F6_LEN_SEC,
           PL_F6_SKIP_SEC);

    for (n0 = 0; n0 < PL_F6_NPOINTS; n0++) {
        const float factor = (float)pow(2.0, (double)n0 / 12.0);

        factors[n0] = (double)factor;
        for (m = 0; m < PL_F6_MODES; m++) {
            if (!f6_point(in, n, factor, m, &meas[n0][m])) {
                ok = 0;
                meas[n0][m].sharpDb = 0.0;
                meas[n0][m].strayPct = 0.0;
                meas[n0][m].modSpanDb = 0.0;
                meas[n0][m].highPct = 0.0;
                meas[n0][m].levelDb = -120.0;
            }
            tSharp[n0 * PL_F6_MODES + m] = meas[n0][m].sharpDb;
            tStray[n0 * PL_F6_MODES + m] = meas[n0][m].strayPct;
            tMod[n0 * PL_F6_MODES + m]   = meas[n0][m].modSpanDb;
            tHigh[n0 * PL_F6_MODES + m]  = meas[n0][m].highPct;
            tLevel[n0 * PL_F6_MODES + m] = meas[n0][m].levelDb;
        }
    }
    if (!ok) {
        printf("  Fehler: Engine/Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
    }

    f6_table("M-S Harmonische Schaerfe (dB, Median) - hoeher = klarer",
             tSharp, factors, 2);
    f6_table("M-T Stoeranteil (% der Energie ausserhalb der Teilton-Fenster)",
             tStray, factors, 2);
    f6_table("M-M Modulationstiefe (dB, Spannweite 10-ms-Fenster)",
             tMod, factors, 2);
    f6_table("M-H Hoehenanteil (% Energie oberhalb 4 kHz)",
             tHigh, factors, 2);
    f6_table("M-P Pegel (dBFS RMS) - nur Diagnose: zeigt Pegelspruenge",
             tLevel, factors, 2);

    printf("\n  Mittel ueber die Halbtoene 1..12 "
           "(Gebiet gegen Voll, Gradient gegen Voll und Schmal)\n");
    f6_summary3("Harmonische Schaerfe", tSharp, 1, "dB");
    f6_summary3("Stoeranteil", tStray, 0, "%");
    f6_summary3("Modulationstiefe", tMod, 0, "dB");
    f6_summary3("Hoehenanteil", tHigh, 1, "%");
    f6_summary3("Pegel (nur Diagnose)", tLevel, 2, "dB");
}

static void f6_suite(void)
{
    const long n = (long)(PL_F6_LEN_SEC * PL_F6_SR);
    float* vocal;
    float* saw;

    printf("\n==============================================================\n");
    printf("TEIL 6 (Messung): Halbtonraster bei FFT 1024 / Oversampling 8\n");
    printf("C3 %.1f Hz, sechs Modi. Reine Ausgabe, keine Erwartungen -\n",
           PL_F6_F0);
    printf("der Test bleibt gruen.\n");
    printf("==============================================================\n");

    pl_rt_guard_reset();

    vocal = (float*)malloc((size_t)n * sizeof(float));
    saw   = (float*)malloc((size_t)n * sizeof(float));
    if (vocal == NULL || saw == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(vocal);
        free(saw);
        return;
    }
    f6_build_vocal(vocal, n);
    f5_build_saw(saw, n, PL_F6_F0, PL_F6_HARM);

    f6_run_signal("vokalaehnlich (Formanten 700/1200 Hz)", vocal, n);
    f6_run_signal("reiner Saegezahn 130,8 Hz", saw, n);

    free(vocal);
    free(saw);

    if (pl_rt_guard_mechanism_available())
        printf("\n[RT] Engine-Pfad (Teil 6, sechs Modi): %d Allokationen/Locks "
               "in den geschuetzten Regionen\n",
               pl_rt_guard_violation_count());
    else
        printf("\n[RT] Guard inaktiv (PL_RT_CHECK=OFF) - nichts geprueft\n");
}

/* Fuehrt Teil 4 aus. */
static void t4_suite(void)
{
    printf("\n==============================================================\n");
    printf("TEIL 4 (Messung): dauerhaft schwankender Faktor (Snap-to-Note)\n");
    printf("C3 %.2f Hz, Wobble +-%.0f Cent bei %.0f Hz, fuenf Modi.\n",
           PL_T4_F0_C3, PL_T4_WOBBLE_CENTS, PL_T4_WOBBLE_HZ);
    printf("Reine Ausgabe, keine Erwartungen - der Test bleibt gruen.\n");
    printf("==============================================================\n");

    g_t4_nsum = 0;

    /* a) Wobble, Faktor folgt der Eingangstonhoehe. */
    t4_measure("T4a-1 Ziel F3 (1.335), Wobble", PL_T4_RATIO_F3, 1, 0);
    t4_measure("T4a-2 Ziel H3 lt. Vorgabe (1.498), Wobble",
               PL_T4_RATIO_H3, 1, 0);

    /* b) zusaetzlich langsames Abdriften (instabile Stimme). */
    t4_measure("T4b-1 Ziel F3, Wobble + Drift", PL_T4_RATIO_F3, 1, 1);
    t4_measure("T4b-2 Ziel H3 lt. Vorgabe, Wobble + Drift",
               PL_T4_RATIO_H3, 1, 1);

    /* c) Gegenprobe: identisches Signal, konstanter Faktor (Fixed-A4-Fall). */
    t4_measure("T4c-1 Ziel F3, konstanter Faktor", PL_T4_RATIO_F3, 0, 0);
    t4_measure("T4c-2 Ziel H3 lt. Vorgabe, konstanter Faktor",
               PL_T4_RATIO_H3, 0, 0);

    t4_summary();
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
    verify_gradient_determinism(sig_sine, "Sinus 220 Hz");
    run_preview(sig_sine, "Sinus 220 Hz");

    /* Signal 2: zwei Toene 220 Hz + 330 Hz (realistischeres Teilton-Signal). */
    run_m1(sig_two, "zwei Toene 220+330 Hz", 0.15762, 0.15968, 0.17087);
    run_step_suite(sig_two, "zwei Toene 220+330 Hz");
    verify_off_identity(sig_two, "zwei Toene 220+330 Hz", -10.21, 0.0952);
    verify_gradient_determinism(sig_two, "zwei Toene 220+330 Hz");
    run_preview(sig_two, "zwei Toene 220+330 Hz");

    /* Teil 3: realistische Signale, AUS gegen AN. Nur Ausgabe. */
    rp_suite();

    /* Teil 4: dauerhaft schwankender Faktor (Snap-to-Note). Nur Ausgabe. */
    t4_suite();

    /* Teil 5: Faktor-Raster (F1), Bin-Lage (F2), Wobble je Modus (F3). */
    f5_suite();

    /* Teil 6: Halbtonraster 0..12 bei der Live-Einstellung (FFT 1024, osamp 8),
       sechs Modi inkl. Gebiet und Gradient. */
    f6_suite();

    printf("\nSUMMARY: %d Fehlschlag/Fehlschlaege (Messwerte siehe oben)\n", g_fail);
    return g_fail ? 1 : 0;
}
