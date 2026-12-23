/*
 * PitchLab - Polyphonie/Harmonisierung, Tests P1..P6 (Meilenstein P6)
 *
 * Headless, ohne JUCE/SAF. Prueft die Voice-Pool-/Poly-Engine-Ebene
 * (pl_poly_engine) ueber der unveraenderten Pitch-Engine (sparta_pitch_shift).
 *
 *   P1 Harmonien korrekt  220 Hz, Noten 57/64/69 -> Peaks 220/329.63/440 Hz (+/-10 ct)
 *   P2 Voice-Stealing     mehr Noten als maxVoices -> aelteste gestohlen (kein Carrier)
 *   P3 Pegel/Clipping     1/2/4/8 Noten, SUM_1_OVER_N und AUTO_AGC -> Peak <= -0.3 dBFS
 *   P4 Klickfreiheit      schnelle Notenfolge + Steals -> Click-Ratio < 0.5
 *   P5 Determinismus      zweimal identische Sequenz -> bit-identische Ausgabe
 *   P6 Latenz             alle Stimmen 4224 Samples (FRAME+FFT), Impuls-Einsatz
 *                         deckungsgleich; gemeldet == tatsaechlich
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_fft.h"
#include "pl_poly_engine.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define SR  ( 48000 )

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

static float sine220(void* ctx, long t)
{
    (void)ctx;
    return 0.5f * (float)sin(2.0 * SAF_PId * 220.0 * (double)t / (double)SR);
}

/* Rendert mono in 128er-Bloecken; out muss n Samples fassen. */
static void render(PL_PolyEngine* e, float (*gen)(void*, long), void* ctx,
                   long n, float* out)
{
    long t = 0;
    float inb[PL_POLY_FRAME_SIZE];
    float outb[PL_POLY_FRAME_SIZE];
    float* pin[1];
    float* pout[1];

    pin[0] = inb;
    pout[0] = outb;

    while (t < n) {
        int nb = (int)((n - t < PL_POLY_FRAME_SIZE) ? (n - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = gen(ctx, t + i);
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
        t += nb;
    }
}

/* ------------------------------------------------------------------ */
/*                         Spektral-Analyse                           */
/* ------------------------------------------------------------------ */

typedef struct {
    void*          hFFT;
    float_complex* td;
    float_complex* fd;
    float*         mag;
    int            n;
} Analyser;

static void an_init(Analyser* a, int n)
{
    int i;
    a->n = n;
    a->hFFT = NULL;
    pl_fft_create(&a->hFFT, n);
    a->td = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->fd = (float_complex*)calloc((size_t)n, sizeof(float_complex));
    a->mag = (float*)calloc((size_t)(n / 2 + 1), sizeof(float));
    (void)i;
}

static void an_free(Analyser* a)
{
    pl_fft_destroy(&a->hFFT);
    free(a->td);
    free(a->fd);
    free(a->mag);
}

static void an_run(Analyser* a, const float* x)
{
    int n = a->n, i, k;
    for (i = 0; i < n; i++) {
        double w = 0.5 - 0.5 * cos(2.0 * SAF_PId * (double)i / (double)(n - 1));
        a->td[i] = cmplxf((float)((double)x[i] * w), 0.0f);
    }
    pl_fft_forward(a->hFFT, a->td, a->fd);
    for (k = 0; k <= n / 2; k++) {
        float re = crealf(a->fd[k]);
        float im = cimagf(a->fd[k]);
        a->mag[k] = sqrtf(re * re + im * im);
    }
}

/* Parabolisch interpolierte Peak-Frequenz im Fenster [fexp*0.97, fexp*1.03]. */
static double an_peak_near(const Analyser* a, double fexp)
{
    int n = a->n;
    int k0 = (int)(fexp * 0.97 * (double)n / (double)SR);
    int k1 = (int)(fexp * 1.03 * (double)n / (double)SR);
    int k, kp = k0;
    double alpha, beta, gamma, p;

    if (k0 < 1) k0 = 1;
    if (k1 > n / 2 - 1) k1 = n / 2 - 1;
    for (k = k0; k <= k1; k++)
        if (a->mag[k] > a->mag[kp])
            kp = k;

    alpha = a->mag[kp - 1];
    beta  = a->mag[kp];
    gamma = a->mag[kp + 1];
    p = 0.5 * (alpha - gamma) / (alpha - 2.0 * beta + gamma + 1e-30);
    return ((double)kp + p) * (double)SR / (double)n;
}

static double cents_err(double fest, double fexp)
{
    return 1200.0 * log(fest / fexp) / log(2.0);
}

/* ------------------------------------------------------------------ */
/*                              Helfer                                */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* make_engine(double sr, int nch, int maxVoices, int mix)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_prepare(e, sr, nch, 128);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_mix_mode(e, mix);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_pitch_snap(e, 0.0f);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    return e;
}

/* ------------------------------------------------------------------ */
/* P1 Harmonien                                                       */
/* ------------------------------------------------------------------ */
static void test_p1(void)
{
    const int N = (int)(1.2 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
    Analyser a;
    double f220, f330, f440, c220, c330, c440;
    char d[256];

    pl_poly_engine_note_on(e, 57, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 69, 100);
    render(e, sine220, NULL, N, out);

    an_init(&a, 32768);
    an_run(&a, out + (N - 32768));

    f220 = an_peak_near(&a, 220.0);
    f330 = an_peak_near(&a, 329.63);
    f440 = an_peak_near(&a, 440.0);
    c220 = cents_err(f220, 220.0);
    c330 = cents_err(f330, 329.63);
    c440 = cents_err(f440, 440.0);

    snprintf(d, sizeof(d),
             "220=%.2fHz(%.2fct) 329.63=%.2fHz(%.2fct) 440=%.2fHz(%.2fct)",
             f220, c220, f330, c330, f440, c440);
    check(fabs(c220) < 10.0 && fabs(c330) < 10.0 && fabs(c440) < 10.0,
          "P1 Harmonien", d);

    an_free(&a);
    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* P2 Voice-Stealing                                                  */
/* ------------------------------------------------------------------ */
static void test_p2(void)
{
    const int N = (int)(0.2 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
    int v, has60 = 0, has62 = 0, has64 = 0, has65 = 0, has67 = 0;
    int dupe = 0;
    int notes[PL_MAX_VOICES];
    char d[256];

    /* maxVoices=4 -> vier gleichzeitig klingende Noten (Index 0..3). Die
       fuenfte Note stiehlt die aelteste (60). */
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 62, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 65, 100);
    pl_poly_engine_note_on(e, 67, 100);
    render(e, sine220, NULL, N, out);

    for (v = 0; v < PL_MAX_VOICES; v++)
        notes[v] = -1;
    for (v = 0; v < 4; v++) {
        int nt = pl_poly_engine_voice_note(e, v);
        notes[v] = nt;
        if (nt == 60) has60 = 1;
        if (nt == 62) has62 = 1;
        if (nt == 64) has64 = 1;
        if (nt == 65) has65 = 1;
        if (nt == 67) has67 = 1;
    }
    /* Duplikate unter den klingenden Noten ausschliessen. */
    {
        int i, j;
        for (i = 0; i < 4; i++)
            for (j = i + 1; j < 4; j++)
                if (notes[i] >= 0 && notes[i] == notes[j])
                    dupe = 1;
    }

    snprintf(d, sizeof(d),
             "notes[0..3]=%d,%d,%d,%d (erwartet 62/64/65/67)",
             notes[0], notes[1], notes[2], notes[3]);
    check(!has60 && has62 && has64 && has65 && has67 && !dupe,
          "P2 Voice-Stealing", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* P3 Pegel / Clipping                                                */
/* ------------------------------------------------------------------ */
static void level_stats(PL_PolyEngine* e, int maxVoices, int mix,
                        double* peak, double* rms)
{
    const int N = (int)(0.6 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    /* Nahezu unisono (kleine Faktoren) -> kohaerente Addition, wie in der
       Spezifikation fuer SUM_1_OVER_N ("kohaerent-additiv, pegelneutral"). */
    int harm[PL_MAX_VOICES] = { 56, 58, 59, 60, 61, 62, 63, 64 };
    int i, start = (int)(0.2 * SR);
    double pk = 0.0, ss = 0.0;

    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_mix_mode(e, mix);
    for (i = 0; i < maxVoices; i++)
        pl_poly_engine_note_on(e, harm[i], 100);

    render(e, sine220, NULL, N, out);
    for (i = start; i < N; i++) {
        double a = fabs((double)out[i]);
        if (a > pk) pk = a;
        ss += (double)out[i] * (double)out[i];
    }
    *peak = pk;
    *rms = sqrt(ss / (double)(N - start));
    free(out);
}

static void test_p3(void)
{
    const double limitDb = -0.3;
    const double limitLin = pow(10.0, limitDb / 20.0);
    /* "Pegel" wird als Spitzenpegel gemessen (relevant fuer Clipping); der
       Pegelunterschied 2 vs 4 Stimmen ist im sinnvollen Band <= 3 dB. */
    double worstPeak = 0.0, worstPkDiff = 0.0, worstRmsDiff = 0.0;
    char d[256];
    int okPeak = 1;
    int modes[2] = { PL_MIX_SUM_1_OVER_N, PL_MIX_AUTO_AGC };
    int m;

    for (m = 0; m < 2; m++) {
        PL_PolyEngine* e = make_engine(SR, 1, 8, modes[m]);
        double pk2, pk4, pk8, r2, r4, p;

        level_stats(e, 2, modes[m], &pk2, &r2);
        level_stats(e, 4, modes[m], &pk4, &r4);
        level_stats(e, 8, modes[m], &pk8, &p);
        pl_poly_engine_reset(e);
        pl_poly_engine_destroy(&e);

        if (pk2 > limitLin + 1e-4 || pk4 > limitLin + 1e-4
            || pk8 > limitLin + 1e-4)
            okPeak = 0;
        if (pk2 > worstPeak) worstPeak = pk2;
        if (pk4 > worstPeak) worstPeak = pk4;
        if (pk8 > worstPeak) worstPeak = pk8;

        {
            double pkd = fabs(20.0 * log10((pk4 + 1e-12) / (pk2 + 1e-12)));
            double rmsd = fabs(20.0 * log10((r4 + 1e-12) / (r2 + 1e-12)));
            if (pkd > worstPkDiff) worstPkDiff = pkd;
            if (rmsd > worstRmsDiff) worstRmsDiff = rmsd;
        }
    }

    snprintf(d, sizeof(d),
             "worstPeak=%.4f (%.2f dBFS) |Pegeldiff(2vs4) peak=%.2f dB rms=%.2f dB",
             worstPeak, 20.0 * log10(worstPeak + 1e-12), worstPkDiff, worstRmsDiff);
    check(okPeak && worstPkDiff <= 3.0, "P3 Pegel/Clipping", d);
}

/* ------------------------------------------------------------------ */
/* P4 Klickfreiheit                                                   */
/* ------------------------------------------------------------------ */
static double click_max_ratio(const float* x, long n)
{
    const int W = 256;
    const long start = 16384;
    double maxRatio = 0.0;
    long i;

    for (i = start; i < n; i++) {
        long a = (i >= W) ? (i - W) : 0;
        double s = 0.0, rms, dd, ratio;
        long j;
        dd = fabs((double)x[i] - (double)x[i - 1]);
        for (j = a; j <= i; j++)
            s += (double)x[j] * (double)x[j];
        rms = sqrt(s / (double)(i - a + 1));
        /* WP-101b: Rausch-Gate nur fuer hörbare Pegel. 1e-5 (-100 dBFS) statt
         * 1e-9 (-180 dBFS); im Denormal-Bereich ist "dd/rms" bedeutungslos
         * und kein Klick. Die Klick-Schwelle 0.5 bleibt unveraendert. */
        if (rms > 1e-5) {
            ratio = dd / rms;
            if (ratio > maxRatio)
                maxRatio = ratio;
        }
    }
    return maxRatio;
}

static void test_p4(void)
{
    const int N = (int)(2.0 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
    long t;
    int noteIdx = 0;
    int seq[24] = { 60, 64, 67, 72, 60, 62, 65, 69, 62, 64, 71, 74,
                    60, 63, 67, 70, 61, 64, 68, 72, 59, 62, 66, 69 };
    int held[8];
    int nheld = 0;
    double ratio;
    char d[160];

    /* 10 Noten/s: alle 4800 Samples ein Wechsel; gelegentlich Pile-up > maxVoices. */
    for (t = 0; t < N; t += 4800) {
        int nb = (int)((N - t < 4800) ? (N - t) : 4800);
        float inb[4800];
        float outb[4800];
        float* pin[1]; float* pout[1];
        int i;
        int newNote = seq[noteIdx % 24];

        /* Jede 6. Runde: alte Noten loesen, Pile-up erzeugen. */
        if (noteIdx % 6 == 0 && nheld > 0) {
            for (i = 0; i < nheld; i++)
                pl_poly_engine_note_off(e, held[i]);
            nheld = 0;
        }
        pl_poly_engine_note_on(e, newNote, 100);
        if (nheld < 8) held[nheld++] = newNote;
        noteIdx++;

        pin[0] = inb; pout[0] = outb;
        for (i = 0; i < nb; i++)
            inb[i] = sine220(NULL, t + i);
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
    }

    ratio = click_max_ratio(out, N);
    snprintf(d, sizeof(d), "maxRatio = %.4f (Schwelle 0.5)", ratio);
    check(ratio < 0.5, "P4 Klickfreiheit", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* P5 Determinismus                                                   */
/* ------------------------------------------------------------------ */
static void run_det(float* out)
{
    const int N = (int)(0.6 * SR);
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 69, 100);
    {
        /* Zwei Segmente mit Notenwechsel fuer realistischen Verlauf. */
        int half = N / 2;
        render(e, sine220, NULL, half, out);
        pl_poly_engine_note_on(e, 67, 100);
        render(e, sine220, NULL, half, out + half);
    }
    pl_poly_engine_destroy(&e);
}

static void test_p5(void)
{
    const int N = (int)(0.6 * SR);
    float* a = (float*)calloc((size_t)N, sizeof(float));
    float* b = (float*)calloc((size_t)N, sizeof(float));
    int same;
    char d[128];

    run_det(a);
    run_det(b);
    same = (memcmp(a, b, (size_t)N * sizeof(float)) == 0);

    snprintf(d, sizeof(d), "%s", same ? "bit-identisch" : "ABWEICHUNG");
    check(same, "P5 Determinismus", d);

    free(a); free(b);
}

/* ------------------------------------------------------------------ */
/* P6 Latenz                                                          */
/* ------------------------------------------------------------------ */
static long first_onset(const float* x, long n)
{
    /* Gruppenlaufzeit = Lage des Impulsantwort-PEAKS. Ein "erster Ausschlag"
       ist nicht belastbar: bei Pitch-Faktor != 1 erzeugt der Phasen-Vocoder
       ein legitimes Pre-Ringing (die Start-Snap setzt den Faktor sofort),
       das frueher erst durch das Glide-von-1.0 verdeckt war. Der Peak liegt
       unabhaengig davon exakt auf der tatsaechlichen Latenz. */
    long i, best = -1;
    double pk = 0.0;
    for (i = 0; i < n; i++) {
        double a = fabs((double)x[i]);
        if (a > pk) { pk = a; best = i; }
    }
    return best;
}

static float impulse(void* ctx, long t)
{
    (void)ctx;
    return (t == 0) ? 1.0f : 0.0f;
}

static void test_p6(void)
{
    const int N = (int)(0.5 * SR);
    float* outA = (float*)calloc((size_t)N, sizeof(float));
    float* outB = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eA = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N); /* eine Note */
    PL_PolyEngine* eB = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N); /* mehrere Noten */
    long latA, latB, rep;
    int latRep;
    char d[200];

    pl_poly_engine_note_on(eA, 57, 100);
    pl_poly_engine_note_on(eB, 64, 100);
    pl_poly_engine_note_on(eB, 69, 100);

    render(eA, impulse, NULL, N, outA);
    render(eB, impulse, NULL, N, outB);

    latA = first_onset(outA, N);
    latB = first_onset(outB, N);
    rep  = pl_poly_engine_get_latency(eB);
    latRep = (int)rep;

    snprintf(d, sizeof(d),
             "onsetOneNote=%ld onsetPoly=%ld (deckungsgleich) reported=%d (Soll 4224)",
             latA, latB, latRep);
    /* Latenz-Audit: gemeldet 4224 (= FRAME 128 + FFT 4096). Der Impuls-PEAK
       liegt durch den Dekorrelations-Allpass (a=0.22, Stimme 0) genau ein
       Sample hinter dem Einsatz -> onset = 4225 ist erwartet. */
    check(labs(latA - latB) <= 2 && latRep == 4224
          && labs(latA - 4224) <= 1, "P6 Latenz", d);

    free(outA); free(outB);
    pl_poly_engine_destroy(&eA);
    pl_poly_engine_destroy(&eB);
}

/* ------------------------------------------------------------------ */
/* P7: maxVoices = Anzahl klingender Noten (8 klingen, 9. stiehlt)    */
/* ------------------------------------------------------------------ */
static void test_p7(void)
{
    const int N = (int)(0.2 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 1, 8, PL_MIX_SUM_1_OVER_N);
    int i, v, allPresent = 1, distinct = 1, afterOk;
    int seen[8];
    char d[256];

    /* 8 Noten (60..67) -> alle klingen in den Indizes 0..7. */
    for (i = 0; i < 8; i++)
        pl_poly_engine_note_on(e, 60 + i, 100);
    render(e, sine220, NULL, N, out);

    for (v = 0; v < 8; v++)
        seen[v] = pl_poly_engine_voice_note(e, v);
    for (v = 0; v < 8; v++) {
        if (seen[v] < 60 || seen[v] > 67)
            allPresent = 0;
    }
    for (i = 0; i < 8; i++) {
        int j;
        for (j = i + 1; j < 8; j++)
            if (seen[i] == seen[j])
                distinct = 0;
    }

    snprintf(d, sizeof(d),
             "8 Noten aktiv=%d, belegt=%d,%d,%d,%d,%d,%d,%d,%d",
             pl_poly_engine_active_voices(e),
             seen[0], seen[1], seen[2], seen[3],
             seen[4], seen[5], seen[6], seen[7]);
    check(allPresent && distinct && pl_poly_engine_active_voices(e) == 8,
          "P7 maxVoices=8 Noten", d);

    /* 9. Note stiehlt die aelteste (60). */
    pl_poly_engine_note_on(e, 68, 100);
    render(e, sine220, NULL, N, out);

    {
        int has60 = 0, has68 = 0;
        for (v = 0; v < 8; v++) {
            int nt = pl_poly_engine_voice_note(e, v);
            if (nt == 60) has60 = 1;
            if (nt == 68) has68 = 1;
        }
        afterOk = (!has60 && has68
                   && pl_poly_engine_active_voices(e) == 8);
        snprintf(d, sizeof(d),
                 "9. Note 68: 60 gestohlen=%d, 68 klingt=%d, aktiv=%d",
                 has60 ? 0 : 1, has68, pl_poly_engine_active_voices(e));
        check(afterOk, "P7 9. Note stiehlt aelteste", d);
    }

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* P8: Poly ohne Noten -> Wet exakt still (kein Carrier-Rest)         */
/* ------------------------------------------------------------------ */
static void test_p8(void)
{
    const int N = (int)(0.2 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
    int i, silent = 1;
    double wrms;
    char d[160];

    render(e, sine220, NULL, N, out);
    for (i = 0; i < N; i++) {
        if (out[i] != 0.0f) {
            silent = 0;
            break;
        }
    }
    wrms = (double)pl_poly_engine_last_wet_rms(e);

    /* last_wet_rms() liefert sqrt(lastWetRms + 1e-12); bei exakt 0 also 1e-6. */
    snprintf(d, sizeof(d), "alle Samples 0=%d, Wet-RMS=%.3e", silent, wrms);
    check(silent && wrms <= 1.5e-6, "P8 Poly ohne Noten still", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* P-Poly-Dry / P-Poly-Wet / P-FFT / P-OSAMP (WP-26/S5b)              */
/* ------------------------------------------------------------------ */

/* Stereo-Ausgabe mit Mono-Quelle (in[1] == NULL -> Engine-Upmix). */
static void render_stereo_mono_in(PL_PolyEngine* e, float (*gen)(void*, long),
                                  void* ctx, long n, float* L, float* R)
{
    long t = 0;
    float inb[PL_POLY_FRAME_SIZE];
    float oL[PL_POLY_FRAME_SIZE];
    float oR[PL_POLY_FRAME_SIZE];
    const float* pin[2];
    float* pout[2];
    while (t < n) {
        int nb = (int)((n - t < PL_POLY_FRAME_SIZE) ? (n - t) : PL_POLY_FRAME_SIZE);
        int i;
        for (i = 0; i < nb; i++) inb[i] = gen(ctx, t + i);
        pin[0] = inb; pin[1] = NULL;
        pout[0] = oL; pout[1] = oR;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 2, nb);
        for (i = 0; i < nb; i++) { L[t + i] = oL[i]; R[t + i] = oR[i]; }
        t += nb;
    }
}

/* P-Poly-Dry: dryWet=0, keine Note -> Ausgang == Eingang (latenzverzoegert),
 * beide Kanaele identisch. Dry wird nie gemutet. */
static void test_p_poly_dry(void)
{
    const int N = (int)(0.5 * SR);
    float* L = (float*)calloc((size_t)N, sizeof(float));
    float* R = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* e = make_engine(SR, 2, 4, PL_MIX_SUM_1_OVER_N);
    int lat = pl_poly_engine_get_latency(e);
    int i;
    double err = 0.0, errLR = 0.0;
    char d[200];

    pl_poly_engine_set_dry_wet(e, 0.0f);
    pl_poly_engine_reset(e);           /* Wet-Glaettung snappt auf 0 */
    render_stereo_mono_in(e, sine220, NULL, N, L, R);

    for (i = lat; i < N; i++) {
        double want = (double)sine220(NULL, i - lat);
        double e0 = fabs((double)L[i] - want);
        double e1 = fabs((double)R[i] - want);
        double e2 = fabs((double)L[i] - (double)R[i]);
        if (e0 > err) err = e0;
        if (e1 > err) err = e1;
        if (e2 > errLR) errLR = e2;
    }
    snprintf(d, sizeof(d),
             "dryWet=0: maxErr=%.3e (<=1e-6), L/R-Diff=%.3e, lat=%d",
             err, errLR, lat);
    check(err <= 1e-6 && errLR <= 1e-9, "P-Poly-Dry", d);

    free(L); free(R);
    pl_poly_engine_destroy(&e);
}

/* P-Poly-Wet: A) dryWet=1 + gehaltene Note -> hoerbar; B) dryWet=0.5 ohne
 * Note -> Wet exakt 0, Dry-Anteil (0.5 x Eingang) weiterhin vorhanden. */
static void test_p_poly_wet(void)
{
    const int N = (int)(0.6 * SR);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    char d[200];
    int i;

    {
        PL_PolyEngine* e = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N);
        int lat = pl_poly_engine_get_latency(e);
        double ss = 0.0;
        int cnt = 0;
        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_reset(e);
        pl_poly_engine_note_on(e, 57, 100);
        render(e, sine220, NULL, N, out);
        for (i = lat + 4000; i < N; i++) { ss += (double)out[i] * out[i]; cnt++; }
        {
            double rms = (cnt > 0) ? sqrt(ss / (double)cnt) : 0.0;
            snprintf(d, sizeof(d), "dryWet=1, Note gehalten: RMS=%.4f (>0.01)", rms);
            check(rms > 0.01, "P-Poly-Wet A (Note hoerbar)", d);
        }
        pl_poly_engine_destroy(&e);
    }

    {
        PL_PolyEngine* e = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N);
        int lat = pl_poly_engine_get_latency(e);
        double err = 0.0;
        pl_poly_engine_set_dry_wet(e, 0.5f);
        pl_poly_engine_reset(e);
        render(e, sine220, NULL, N, out);   /* keine Note */
        for (i = lat; i < N; i++) {
            double want = 0.5 * (double)sine220(NULL, i - lat);
            double ee = fabs((double)out[i] - want);
            if (ee > err) err = ee;
        }
        snprintf(d, sizeof(d),
                 "dryWet=0.5, keine Note: out==0.5*Dry, maxErr=%.3e (<=1e-6), Wet=0",
                 err);
        check(err <= 1e-6, "P-Poly-Wet B (kein Wet, Dry bleibt)", d);
        pl_poly_engine_destroy(&e);
    }
    free(out);
}

/* Engine mit expliziter FFT/Oversampling (VOR prepare gesetzt). */
static PL_PolyEngine* make_engine_fft(int fft, int osamp, int maxVoices)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_set_fft_size(e, fft, osamp);
    pl_poly_engine_prepare(e, SR, 1, 128);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    return e;
}

/* Rendert eine gehaltene Note mit pitchSemitones-Offset (+7) wet-only. */
static void render_wet_note(PL_PolyEngine* e, long n, float* out)
{
    pl_poly_engine_set_pitch_offset_semitones(e, 7.0f);
    pl_poly_engine_reset(e);
    pl_poly_engine_note_on(e, 60, 100);
    render(e, sine220, NULL, n, out);
}

/* P-FFT: bei pitchSemitones != 0 unterscheidet sich die Wet-Ausgabe zwischen
 * FFT 1024 und 8192; die gemeldete Latenz folgt pl_latency_samples(fft). */
static void test_p_fft(void)
{
    const int fftA = 1024, fftB = 8192;
    const int latA = pl_latency_samples(fftA);
    const int latB = pl_latency_samples(fftB);
    long N = (long)latB + (long)SR;   /* 1 s nach dem spaetesten Einsatz */
    float* outA = (float*)calloc((size_t)N, sizeof(float));
    float* outB = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eA = make_engine_fft(fftA, 4, 1);
    PL_PolyEngine* eB = make_engine_fft(fftB, 4, 1);
    long k, K = (long)SR;
    double ss = 0.0, diff = 0.0;
    int repA, repB;
    char d[240];

    render_wet_note(eA, N, outA);
    render_wet_note(eB, N, outB);
    repA = pl_poly_engine_get_latency(eA);
    repB = pl_poly_engine_get_latency(eB);

    for (k = 0; k < K; k++) {
        double a = (double)outA[latA + k];
        double b = (double)outB[latB + k];
        ss += a * a;
        diff += (a - b) * (a - b);
    }
    {
        double diffRms = sqrt(diff / (double)K);
        double refRms = sqrt(ss / (double)K);
        snprintf(d, sizeof(d),
                 "Wet 1024 vs 8192: RMS=%.4f diffRMS=%.4f (>1e-3), rep=%d/%d soll=%d/%d",
                 refRms, diffRms, repA, repB,
                 pl_latency_samples(fftA), pl_latency_samples(fftB));
        check(repA == pl_latency_samples(fftA)
              && repB == pl_latency_samples(fftB)
              && diffRms > 1e-3,
              "P-FFT (Wet unterscheidet sich, Latenz folgt FFT)", d);
    }

    free(outA); free(outB);
    pl_poly_engine_destroy(&eA);
    pl_poly_engine_destroy(&eB);
}

/* P-OSAMP: Oversampling 4 vs 8 (FFT 4096). Der gemessene Unterschied wird
 * ausgewiesen ("wirkt") oder als Befund ("identisch") benannt - nicht
 * stillschweigend als wirksam behauptet. Latenz ist osamp-unabhaengig. */
static void test_p_osamp(void)
{
    const int fft = 4096;
    long N = (long)pl_latency_samples(fft) + (long)SR;
    float* outA = (float*)calloc((size_t)N, sizeof(float));
    float* outB = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyEngine* eA = make_engine_fft(fft, 4, 1);
    PL_PolyEngine* eB = make_engine_fft(fft, 8, 1);
    long k, K = (long)SR;
    double diff = 0.0;
    int finite = 1;
    char d[240];

    render_wet_note(eA, N, outA);
    render_wet_note(eB, N, outB);

    for (k = 0; k < K; k++) {
        double a = (double)outA[k];
        double b = (double)outB[k];
        if (!isfinite(a) || !isfinite(b)) finite = 0;
        diff += (a - b) * (a - b);
    }
    {
        double diffRms = sqrt(diff / (double)K);
        int latSame = (pl_poly_engine_get_latency(eA)
                       == pl_poly_engine_get_latency(eB));
        snprintf(d, sizeof(d),
                 "osamp 4 vs 8 (FFT 4096): diffRMS=%.5f -> %s, lat_gleich=%d, finit=%d",
                 diffRms, (diffRms > 1e-6) ? "wirkt" : "BEFUND: identisch",
                 latSame, finite);
        check(finite && latSame, "P-OSAMP (Befund ausgewiesen)", d);
    }

    free(outA); free(outB);
    pl_poly_engine_destroy(&eA);
    pl_poly_engine_destroy(&eB);
}

/* ================================================================== */
/* WP-46 Schritt 2: Gate-Hinweis von aussen + wirksame Begrenzung     */
/*                                                                    */
/* Beides ist im Default NEUTRAL und darf kein hoerbares Verhalten     */
/* aendern; hier wird nur nachgewiesen, dass es WIRKT, wenn es von     */
/* aussen gesetzt wird. Produktiv gesetzt wird es erst in Schritt 3.   */
/* ================================================================== */

static long g_guardViol;

static float zero_gen(void* ctx, long t)
{
    (void)ctx; (void)t;
    return 0.0f;
}

static int all_finite(const float* x, long n)
{
    long i;
    for (i = 0; i < n; i++)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static double rms_range(const float* x, long from, long to)
{
    long i;
    double ss = 0.0;
    if (to <= from)
        return 0.0;
    for (i = from; i < to; i++)
        ss += (double)x[i] * (double)x[i];
    return sqrt(ss / (double)(to - from));
}

static double max_abs_range(const float* x, long from, long to)
{
    long i;
    double m = 0.0;
    for (i = from; i < to; i++) {
        double a = fabs((double)x[i]);
        if (a > m)
            m = a;
    }
    return m;
}

/* Rendert ein Segment unter dem RT-Guard (Audio-Pfad: 0 Allokationen/Locks). */
static void render_guarded(PL_PolyEngine* e, float (*gen)(void*, long),
                           long n, float* out, const char* phase)
{
    pl_rt_guard_reset();
    pl_rt_guard_enter(phase);
    render(e, gen, NULL, n, out);
    pl_rt_guard_exit();
    g_guardViol += (long)pl_rt_guard_violation_count();
}

/* Szene fuer den Bit-Identitaets-Nachweis (gleiche Noten, gleiche Zeit,
 * frische Engine): mode 0 = ohne die neuen Setter, 1 = explizit neutral,
 * 2 = auf wirksam gestellt und VOR dem Lauf auf neutral zurueckgesetzt. */
static void run_wp46_scene(int mode, long n, float* out)
{
    PL_PolyEngine* e = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);

    if (mode == 1) {
        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_NEUTRAL);
        pl_poly_engine_set_voice_ceiling(e, 0);
    } else if (mode == 2) {
        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_CLOSED);
        pl_poly_engine_set_voice_ceiling(e, 1);
        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_NEUTRAL);
        pl_poly_engine_set_voice_ceiling(e, 0);
    }

    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_reset(e);
    pl_poly_engine_note_on(e, 60, 100);
    pl_poly_engine_note_on(e, 64, 100);
    pl_poly_engine_note_on(e, 67, 100);
    render(e, sine220, NULL, n / 2, out);
    pl_poly_engine_note_off(e, 64);
    render(e, sine220, NULL, n - n / 2, out + n / 2);
    pl_poly_engine_destroy(&e);
}

/* W46-D: Defaults sind neutral - byte-gleich ueber memcmp. */
static void test_wp46_defaults_neutral(void)
{
    const long N = (long)(0.5 * SR);
    float* a = (float*)calloc((size_t)N, sizeof(float));
    float* b = (float*)calloc((size_t)N, sizeof(float));
    float* c = (float*)calloc((size_t)N, sizeof(float));
    char d[260];
    int sameAB, sameAC;

    run_wp46_scene(0, N, a);
    run_wp46_scene(1, N, b);
    run_wp46_scene(2, N, c);
    sameAB = (memcmp(a, b, (size_t)N * sizeof(float)) == 0);
    sameAC = (memcmp(a, c, (size_t)N * sizeof(float)) == 0);

    snprintf(d, sizeof(d),
             "%ld Samples: ohne Setter vs. explizit neutral %s; "
             "ohne Setter vs. wirksam->neutralisiert %s",
             N, sameAB ? "byte-gleich" : "ABWEICHUNG",
             sameAC ? "byte-gleich" : "ABWEICHUNG");
    check(sameAB && sameAC, "W46-Defaults neutral (bit-identisch)", d);

    free(a); free(b); free(c);
}

/* W46-Gate: neutrale Ableitung aus den Stimmen bleibt; OPEN haelt das Gate
 * auch OHNE klingende Note offen (ueber die vorhandene 10-ms-Blende), CLOSED
 * blendet den Wet-Anteil aus, waehrend der Dry-Anteil bleibt. */
static void test_wp46_gate_override(void)
{
    const long NQ   = 1024;              /* 21,3 ms > 10-ms-Blende */
    const long HALF = 240;               /* 5 ms = halbe Blende */
    const long CAP  = 2 * SR + 4096;
    float* out = (float*)calloc((size_t)CAP, sizeof(float));
    char d[300];

    /* --- A: ohne klingende Note --- */
    {
        PL_PolyEngine* e = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N);
        float gNeutral, gHalf, gOpen, gClosed;
        double peak = 0.0;

        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_reset(e);          /* Gate startet offen (pl_mix_reset) */

        render_guarded(e, zero_gen, NQ, out, "wp46 gate neutral (keine Note)");
        gNeutral = pl_poly_engine_gate_gain(e);
        if (max_abs_range(out, 0, NQ) > peak)
            peak = max_abs_range(out, 0, NQ);

        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_OPEN);
        render_guarded(e, zero_gen, HALF, out, "wp46 gate open (halbe Blende)");
        gHalf = pl_poly_engine_gate_gain(e);
        render_guarded(e, zero_gen, NQ, out, "wp46 gate force open (keine Note)");
        gOpen = pl_poly_engine_gate_gain(e);
        if (max_abs_range(out, 0, NQ) > peak)
            peak = max_abs_range(out, 0, NQ);

        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_CLOSED);
        render_guarded(e, zero_gen, NQ, out, "wp46 gate force closed (keine Note)");
        gClosed = pl_poly_engine_gate_gain(e);

        snprintf(d, sizeof(d),
                 "ohne Note: neutral=%.3f (0), halbe Blende nach OPEN=%.3f "
                 "(~0.5), OPEN=%.3f (1), CLOSED=%.3f (0), max|out|=%.1e",
                 (double)gNeutral, (double)gHalf, (double)gOpen,
                 (double)gClosed, peak);
        check(fabsf(gNeutral) < 1e-6f && gHalf > 0.3f && gHalf < 0.7f
              && gOpen > 0.999f && fabsf(gClosed) < 1e-6f && peak < 1e-12,
              "W46-Gate A (offen erzwingen ohne Note)", d);

        pl_poly_engine_destroy(&e);
    }

    /* --- B: Note gehalten, Gate geschlossen -> Wet stumm --- */
    {
        PL_PolyEngine* e = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N);
        const long N = (long)(0.6 * SR);
        /* 4096 Samples nach dem Umschalten messen; die ersten 1024 (21 ms)
         * werden ausgelassen, weil dort die 10-ms-Ausblendung noch laeuft. */
        const long CUT = 4096;
        const long SETTLE = 1024;
        double rmsOpen, peakClosed;

        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_OPEN);
        pl_poly_engine_reset(e);
        pl_poly_engine_note_on(e, 57, 100);
        render_guarded(e, sine220, N, out, "wp46 gate open (Note)");
        rmsOpen = rms_range(out, N - N / 4, N);

        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_CLOSED);
        render_guarded(e, sine220, CUT, out, "wp46 gate closed (Note)");
        peakClosed = max_abs_range(out, SETTLE, CUT);

        snprintf(d, sizeof(d),
                 "Note gehalten: RMS OPEN=%.4f (>0.01), nach CLOSED "
                 "max|out|=%.2e (0) ueber %.1f ms (nach %.1f ms Blende)",
                 rmsOpen, peakClosed,
                 1000.0 * (double)(CUT - SETTLE) / (double)SR,
                 1000.0 * (double)SETTLE / (double)SR);
        check(rmsOpen > 0.01 && peakClosed <= 1e-12,
              "W46-Gate B (geschlossen erzwingen, Wet stumm)", d);

        pl_poly_engine_destroy(&e);
    }

    /* --- C: Dry bleibt bei geschlossenem Gate unberuehrt --- */
    {
        PL_PolyEngine* e = make_engine(SR, 1, 1, PL_MIX_SUM_1_OVER_N);
        const long N = (long)(0.4 * SR);
        int lat = pl_poly_engine_get_latency(e);
        double err = 0.0;
        long i;

        pl_poly_engine_set_dry_wet(e, 0.5f);
        pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_CLOSED);
        pl_poly_engine_reset(e);          /* Wet-Glaettung snappt auf 0.5 */
        pl_poly_engine_note_on(e, 57, 100);
        render_guarded(e, sine220, N, out, "wp46 gate closed (Dry bleibt)");

        for (i = lat; i < N; i++) {
            double want = 0.5 * (double)sine220(NULL, i - lat);
            double ee = fabs((double)out[i] - want);
            if (ee > err)
                err = ee;
        }
        snprintf(d, sizeof(d),
                 "dryWet=0.5 + Gate CLOSED + Note: out==0.5*Dry, "
                 "maxErr=%.3e (<=1e-6), lat=%d", err, lat);
        check(err <= 1e-6, "W46-Gate C (Dry nie gemutet)", d);

        pl_poly_engine_destroy(&e);
    }

    snprintf(d, sizeof(d),
             "Gate-Setzer/process: %ld Allokationen/Locks (%s)",
             g_guardViol, pl_rt_guard_mechanism_name());
    if (pl_rt_guard_mechanism_available())
        check(g_guardViol == 0, "W46-Gate RT-Guard", d);
    else
        printf("  [SKIP] W46-Gate RT-Guard inaktiv (PL_RT_CHECK=OFF)\n");

    free(out);
}

/* W46-Stimmen: wirksame Obergrenze 1 (drei gehaltene Noten -> genau eine
 * klingende Stimme, Abfrage meldet 1), harter Schnitt mitten im Betrieb,
 * keine NaN, und der gewuenschte Parameterwert bleibt getrennt abfragbar. */
static void test_wp46_voice_ceiling(void)
{
    const long N = (long)(0.35 * SR);
    float* out = (float*)calloc((size_t)(2 * N + 4096), sizeof(float));
    char d[300];

    /* --- A: Obergrenze 1 von Anfang an --- */
    {
        PL_PolyEngine* e = make_engine(SR, 1, 8, PL_MIX_SUM_1_OVER_N);
        int want, eff, act, v, nonIdle = 0, note0;
        double rms;

        pl_poly_engine_set_voice_ceiling(e, 1);
        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_reset(e);
        pl_poly_engine_note_on(e, 60, 100);
        pl_poly_engine_note_on(e, 64, 100);
        pl_poly_engine_note_on(e, 67, 100);
        render_guarded(e, sine220, N, out, "wp46 ceiling=1 (drei Noten)");

        want = pl_poly_engine_get_max_voices(e);
        eff  = pl_poly_engine_get_effective_max_voices(e);
        act  = pl_poly_engine_active_voices(e);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE)
                nonIdle++;
        note0 = pl_poly_engine_voice_note(e, 0);
        rms = rms_range(out, N - N / 4, N);

        snprintf(d, sizeof(d),
                 "drei Noten 60/64/67: gewuenscht=%d wirksam=%d aktiv=%d "
                 "nichtIdle=%d note0=%d rms=%.4f finit=%d",
                 want, eff, act, nonIdle, note0, rms, all_finite(out, N));
        check(want == 8 && eff == 1 && act == 1 && nonIdle == 1
              && note0 == 67 && rms > 0.01 && all_finite(out, N),
              "W46-Stimmen A (genau eine wirksame Stimme)", d);

        pl_poly_engine_destroy(&e);
    }

    /* --- B: Obergrenze mitten im Betrieb (harter Schnitt) --- */
    {
        PL_PolyEngine* e = make_engine(SR, 1, 8, PL_MIX_SUM_1_OVER_N);
        int before, after, eff, want, v, cutOk = 1;
        int actAfterReset, effAfterReset;

        pl_poly_engine_set_dry_wet(e, 1.0f);
        pl_poly_engine_reset(e);
        pl_poly_engine_note_on(e, 60, 100);
        pl_poly_engine_note_on(e, 64, 100);
        pl_poly_engine_note_on(e, 67, 100);
        render_guarded(e, sine220, N, out, "wp46 ceiling neutral (drei Noten)");
        before = pl_poly_engine_active_voices(e);

        pl_poly_engine_set_voice_ceiling(e, 1);
        render_guarded(e, sine220, N, out, "wp46 ceiling=1 (harter Schnitt)");
        after = pl_poly_engine_active_voices(e);
        want  = pl_poly_engine_get_max_voices(e);
        eff   = pl_poly_engine_get_effective_max_voices(e);
        for (v = 1; v < PL_MAX_VOICES; v++)
            if (pl_poly_engine_voice_state(e, v) != PL_VOICE_IDLE)
                cutOk = 0;

        pl_poly_engine_set_voice_ceiling(e, 0);
        actAfterReset  = pl_poly_engine_active_voices(e);
        effAfterReset  = pl_poly_engine_get_effective_max_voices(e);

        snprintf(d, sizeof(d),
                 "vorher aktiv=%d, nach ceiling=1 aktiv=%d (Reststimmen stumm=%d), "
                 "gewuenscht=%d wirksam=%d; nach neutral: wirksam=%d aktiv=%d "
                 "(harter Schnitt bleibt), finit=%d",
                 before, after, cutOk, want, eff, effAfterReset, actAfterReset,
                 all_finite(out, N));
        check(before == 3 && after == 1 && cutOk && want == 8 && eff == 1
              && effAfterReset == 8 && actAfterReset == 1
              && all_finite(out, N),
              "W46-Stimmen B (harter Schnitt, kein NaN)", d);

        pl_poly_engine_destroy(&e);
    }

    free(out);
}

/* ------------------------------------------------------------------ */
/*        WP-119: Same-Note Note-Off -> Note-On Re-Attach             */
/* ------------------------------------------------------------------ */

static long wp119_ms_to_samples(float ms)
{
    return (long)((double)ms * 0.001 * (double)SR + 0.5);
}

static void wp119_pump(PL_PolyEngine* e, long n)
{
    float buf[PL_POLY_FRAME_SIZE];
    while (n > 0) {
        long nb = (n > PL_POLY_FRAME_SIZE) ? PL_POLY_FRAME_SIZE : n;
        render(e, sine220, NULL, nb, buf);
        n -= nb;
    }
}

static void wp119_pump_ms(PL_PolyEngine* e, float ms)
{
    wp119_pump(e, wp119_ms_to_samples(ms));
}

static void wp119_pool_tick(PL_VoicePool* p, int samples)
{
    int i;
    for (i = 0; i < samples; ++i)
        pl_voice_pool_tick(p);
}

static void wp119_hum_defaults(PL_HumanizeParams* hp)
{
    memset(hp, 0, sizeof(*hp));
    hp->amount = 0.8f;
    hp->timingMs = 15.0f;
    hp->detuneCents = 15.0f;
    hp->scoop = 0.8f;
    hp->dynamics = 0.5f;
    hp->formantSpreadPct = 30.0f;
    hp->retriggerMs = 0.0f;
    hp->voiceCharacterPct = 50.0f;
}

/* Test 1: 0-ms-Seam im vollstaendigen Chor-Akkord (alles wiederholt bzw.
 * teilweise verschoben) inkl. Humanizer-Status. */
static void test_wp119_chorale_seam(void)
{
    static const int notes[4] = {60, 64, 67, 72};
    PL_HumanizeParams hp;
    float ca[PL_HUMANIZE_MAX_VOICES], da[PL_HUMANIZE_MAX_VOICES];
    float fa[PL_HUMANIZE_MAX_VOICES], ga[PL_HUMANIZE_MAX_VOICES];
    float cb[PL_HUMANIZE_MAX_VOICES], db[PL_HUMANIZE_MAX_VOICES];
    float fb[PL_HUMANIZE_MAX_VOICES], gb[PL_HUMANIZE_MAX_VOICES];
    int slots[4], i, v, ok = 1;
    char d[320];

    wp119_hum_defaults(&hp);

    /* A: 0-ms-Seam (alle vier Noten neu angeschlagen), B: Kontrolle. */
    {
        PL_PolyEngine* ea = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        PL_PolyEngine* eb = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        if (ea == NULL || eb == NULL) {
            check(0, "WP119-1a Chorale 0-ms Seam", "Engine fehlt");
            if (ea != NULL) pl_poly_engine_destroy(&ea);
            if (eb != NULL) pl_poly_engine_destroy(&eb);
            return;
        }
        pl_poly_engine_set_dry_wet(ea, 1.0f);
        pl_poly_engine_set_dry_wet(eb, 1.0f);
        pl_poly_engine_set_humanize(ea, &hp);
        pl_poly_engine_set_humanize(eb, &hp);
        pl_poly_engine_reset(ea);
        pl_poly_engine_reset(eb);
        for (i = 0; i < 4; ++i) {
            slots[i] = pl_poly_engine_note_on(ea, notes[i], 100);
            (void)pl_poly_engine_note_on(eb, notes[i], 100);
        }
        wp119_pump_ms(ea, 150.0f);
        wp119_pump_ms(eb, 150.0f);

        for (i = 0; i < 4; ++i) {
            if (slots[i] < 0 || pl_poly_engine_voice_state(ea, slots[i]) != PL_VOICE_ACTIVE ||
                pl_poly_engine_voice_gain(ea, slots[i]) < 0.99f)
                ok = 0;
        }
        pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);

        /* Note-Off fuer alle vier, gleiche Block-/Sample-Position Note-On. */
        for (i = 0; i < 4; ++i)
            pl_poly_engine_note_off(ea, notes[i]);
        for (i = 0; i < 4; ++i) {
            if (pl_poly_engine_voice_state(ea, slots[i]) != PL_VOICE_RELEASING ||
                pl_poly_engine_voice_gain(ea, slots[i]) < 0.99f)
                ok = 0;
        }
        for (i = 0; i < 4; ++i) {
            const int r = pl_poly_engine_note_on(ea, notes[i], 100);
            if (r != slots[i]) ok = 0;
        }
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            const int st = pl_poly_engine_voice_state(ea, v);
            if (st == PL_VOICE_PRIMING || st == PL_VOICE_STEALING) ok = 0;
        }
        for (i = 0; i < 4; ++i) {
            if (pl_poly_engine_voice_state(ea, slots[i]) != PL_VOICE_ACTIVE ||
                pl_poly_engine_voice_note(ea, slots[i]) != notes[i] ||
                pl_poly_engine_voice_gain(ea, slots[i]) < 0.99f)
                ok = 0;
        }
        snprintf(d, sizeof(d), "slots=%d/%d/%d/%d, kein PRIMING/STEALING, gain>=0.99", slots[0],
                 slots[1], slots[2], slots[3]);
        check(ok, "WP119-1a Chorale 0-ms Seam", d);

        /* Humanizer unmittelbar nach dem Seam: kein Scoop-/Delay-Sprung. */
        pl_poly_engine_get_humanize_telemetry(ea, cb, db, fb, gb);
        ok = 1;
        for (v = 0; v < 4; ++v) {
            if (fabsf(cb[v] - ca[v]) >= 2.0f) ok = 0;
            if (fabsf(db[v] - da[v]) >= 0.05f) ok = 0;
            if (fabsf(fb[v] - fa[v]) >= 1.0e-3f) ok = 0;
            if (fabsf(gb[v] - ga[v]) >= 1.0e-3f) ok = 0;
        }
        snprintf(d, sizeof(d),
                 "dCents[0]=%.4f dDelay[0]=%.4f ms dFormant[0]=%.5f "
                 "dGain[0]=%.5f",
                 (double)fabsf(cb[0] - ca[0]), (double)fabsf(db[0] - da[0]),
                 (double)fabsf(fb[0] - fa[0]), (double)fabsf(gb[0] - ga[0]));
        check(ok, "WP119-1b Humanizer kein Re-Roll (direkt)", d);

        /* Nach 30 ms: Telemetrie identisch zur Kontrolle (kein Formant-/
         * Gain-/Delay-Re-Roll, Humanizer bleibt warm). */
        wp119_pump_ms(ea, 30.0f);
        wp119_pump_ms(eb, 30.0f);
        pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);
        pl_poly_engine_get_humanize_telemetry(eb, cb, db, fb, gb);
        ok = 1;
        for (v = 0; v < 4; ++v) {
            if (fabsf(ca[v] - cb[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(da[v] - db[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(fa[v] - fb[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(ga[v] - gb[v]) >= 1.0e-4f) ok = 0;
        }
        snprintf(d, sizeof(d),
                 "nach 30 ms: dCents[0]=%.5f dDelay[0]=%.5f dFormant[0]=%.5f "
                 "dGain[0]=%.5f",
                 (double)fabsf(ca[0] - cb[0]), (double)fabsf(da[0] - db[0]),
                 (double)fabsf(fa[0] - fb[0]), (double)fabsf(ga[0] - gb[0]));
        check(ok, "WP119-1c Humanizer identisch zur Kontrolle", d);

        pl_poly_engine_destroy(&ea);
        pl_poly_engine_destroy(&eb);
    }

    /* Partial move: natuerliche Bass-zuerst-Reihenfolge C4-E4-G4-C5 ->
     * C4-F4-A4-C5 im vollen 4-Stimmen-Pool. C4 (aeltester Slot) & C5 bleiben
     * ACTIVE im selben Slot; F4 & A4 stehlen die losgelassenen E4 & G4. */
    {
        static const int initOrder[4] = {60, 64, 67, 72};
        static const int newChord[4] = {60, 65, 69, 72};
        PL_PolyEngine* ec = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        int initSlot[4], c4Slot = -1, c5Slot = -1;
        float c0[PL_HUMANIZE_MAX_VOICES], d0[PL_HUMANIZE_MAX_VOICES];
        float f0[PL_HUMANIZE_MAX_VOICES], g0[PL_HUMANIZE_MAX_VOICES];
        float c1[PL_HUMANIZE_MAX_VOICES], d1[PL_HUMANIZE_MAX_VOICES];
        float f1[PL_HUMANIZE_MAX_VOICES], g1[PL_HUMANIZE_MAX_VOICES];

        if (ec == NULL) {
            check(0, "WP119-1d Partial Move", "Engine fehlt");
            return;
        }
        pl_poly_engine_set_dry_wet(ec, 1.0f);
        pl_poly_engine_set_humanize(ec, &hp);
        pl_poly_engine_reset(ec);
        for (i = 0; i < 4; ++i) {
            initSlot[i] = pl_poly_engine_note_on(ec, initOrder[i], 100);
            if (initOrder[i] == 60) c4Slot = initSlot[i];
            if (initOrder[i] == 72) c5Slot = initSlot[i];
        }
        wp119_pump_ms(ec, 150.0f);
        pl_poly_engine_get_humanize_telemetry(ec, c0, d0, f0, g0);

        for (i = 0; i < 4; ++i)
            pl_poly_engine_note_off(ec, initOrder[i]);
        ok = 1;
        for (i = 0; i < 4; ++i) {
            const int r = pl_poly_engine_note_on(ec, newChord[i], 100);
            if (newChord[i] == 60 && r != c4Slot) ok = 0;
            if (newChord[i] == 72 && r != c5Slot) ok = 0;
        }
        if (c4Slot < 0 || c5Slot < 0) ok = 0;
        if (c4Slot >= 0 && (pl_poly_engine_voice_state(ec, c4Slot) != PL_VOICE_ACTIVE ||
                            pl_poly_engine_voice_note(ec, c4Slot) != 60))
            ok = 0;
        if (c5Slot >= 0 && (pl_poly_engine_voice_state(ec, c5Slot) != PL_VOICE_ACTIVE ||
                            pl_poly_engine_voice_note(ec, c5Slot) != 72))
            ok = 0;
        pl_poly_engine_get_humanize_telemetry(ec, c1, d1, f1, g1);
        if (c4Slot >= 0) {
            if (fabsf(c1[c4Slot] - c0[c4Slot]) >= 2.0f) ok = 0;
            if (fabsf(d1[c4Slot] - d0[c4Slot]) >= 0.05f) ok = 0;
        }
        if (c5Slot >= 0) {
            if (fabsf(c1[c5Slot] - c0[c5Slot]) >= 2.0f) ok = 0;
            if (fabsf(d1[c5Slot] - d0[c5Slot]) >= 0.05f) ok = 0;
        }
        snprintf(d, sizeof(d), "C4-Slot=%d C5-Slot=%d, beide ACTIVE, kein Humanizer-Sprung", c4Slot,
                 c5Slot);
        check(ok, "WP119-1d Partial Move (C4/C5 bleiben)", d);
        pl_poly_engine_destroy(&ec);
    }
}

/* Test 2: 10-ms-Luecke (<= 15 ms) vs. echte 25-ms-Pause. */
static void test_wp119_gap_window(void)
{
    PL_HumanizeParams hp;
    char d[320];
    wp119_hum_defaults(&hp);

    /* 10 ms: Re-Attach im selben Slot, Gain erholt sich, Humanizer warm. */
    {
        PL_PolyEngine* ea = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        PL_PolyEngine* eb = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        float ca[PL_HUMANIZE_MAX_VOICES], da[PL_HUMANIZE_MAX_VOICES];
        float fa[PL_HUMANIZE_MAX_VOICES], ga[PL_HUMANIZE_MAX_VOICES];
        float cb[PL_HUMANIZE_MAX_VOICES], db[PL_HUMANIZE_MAX_VOICES];
        float fb[PL_HUMANIZE_MAX_VOICES], gb[PL_HUMANIZE_MAX_VOICES];
        int ok = 1, slot, v;

        if (ea == NULL || eb == NULL) {
            check(0, "WP119-2a Kurze Luecke 10 ms", "Engine fehlt");
            if (ea != NULL) pl_poly_engine_destroy(&ea);
            if (eb != NULL) pl_poly_engine_destroy(&eb);
            return;
        }
        pl_poly_engine_set_dry_wet(ea, 1.0f);
        pl_poly_engine_set_dry_wet(eb, 1.0f);
        pl_poly_engine_set_humanize(ea, &hp);
        pl_poly_engine_set_humanize(eb, &hp);
        pl_poly_engine_reset(ea);
        pl_poly_engine_reset(eb);
        slot = pl_poly_engine_note_on(ea, 60, 100);
        (void)pl_poly_engine_note_on(eb, 60, 100);
        wp119_pump_ms(ea, 150.0f);
        wp119_pump_ms(eb, 150.0f);

        pl_poly_engine_note_off(ea, 60);
        wp119_pump_ms(ea, 10.0f);
        wp119_pump_ms(eb, 10.0f);
        pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);
        pl_poly_engine_get_humanize_telemetry(eb, cb, db, fb, gb);
        /* Waehrend der Releasing-Luecke bleibt der Humanizer warm. */
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (fabsf(ca[v] - cb[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(da[v] - db[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(fa[v] - fb[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(ga[v] - gb[v]) >= 1.0e-4f) ok = 0;
        }
        if (pl_poly_engine_voice_state(ea, slot) != PL_VOICE_RELEASING) ok = 0;

        {
            const int r = pl_poly_engine_note_on(ea, 60, 100);
            if (r != slot) ok = 0;
        }
        if (pl_poly_engine_voice_state(ea, slot) != PL_VOICE_ACTIVE) ok = 0;
        if (pl_poly_engine_voice_gain(ea, slot) < 0.1f ||
            pl_poly_engine_voice_gain(ea, slot) > 0.95f)
            ok = 0;
        pl_poly_engine_get_humanize_telemetry(ea, cb, db, fb, gb);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (fabsf(cb[v] - ca[v]) >= 2.0f) ok = 0;
            if (fabsf(db[v] - da[v]) >= 0.05f) ok = 0;
        }
        wp119_pump_ms(ea, 50.0f);
        wp119_pump_ms(eb, 50.0f);
        if (pl_poly_engine_voice_gain(ea, slot) < 0.99f) ok = 0;
        pl_poly_engine_get_humanize_telemetry(ea, ca, da, fa, ga);
        pl_poly_engine_get_humanize_telemetry(eb, cb, db, fb, gb);
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (fabsf(ca[v] - cb[v]) >= 1.0e-4f) ok = 0;
            if (fabsf(da[v] - db[v]) >= 1.0e-4f) ok = 0;
        }
        snprintf(d, sizeof(d), "Slot=%d ACTIVE, gain nach 50 ms=%.4f, Humanizer==Kontrolle", slot,
                 (double)pl_poly_engine_voice_gain(ea, slot));
        check(ok, "WP119-2a Kurze Luecke 10 ms (Re-Attach)", d);
        pl_poly_engine_destroy(&ea);
        pl_poly_engine_destroy(&eb);
    }

    /* 25 ms: frische Ansprache (PRIMING, Humanizer-Scoop). */
    {
        PL_PolyEngine* ec = make_engine(SR, 1, 4, PL_MIX_SUM_1_OVER_N);
        float cb[PL_HUMANIZE_MAX_VOICES], db[PL_HUMANIZE_MAX_VOICES];
        float fb[PL_HUMANIZE_MAX_VOICES], gb[PL_HUMANIZE_MAX_VOICES];
        int ok = 1, slot, r;
        float centsAfter;

        if (ec == NULL) {
            check(0, "WP119-2b Echte Pause 25 ms", "Engine fehlt");
            return;
        }
        pl_poly_engine_set_dry_wet(ec, 1.0f);
        pl_poly_engine_set_humanize(ec, &hp);
        pl_poly_engine_reset(ec);
        slot = pl_poly_engine_note_on(ec, 60, 100);
        wp119_pump_ms(ec, 150.0f);
        pl_poly_engine_note_off(ec, 60);
        wp119_pump_ms(ec, 25.0f);
        if (pl_poly_engine_voice_state(ec, slot) != PL_VOICE_IDLE) ok = 0;
        r = pl_poly_engine_note_on(ec, 60, 100);
        centsAfter = 0.0f;
        if (r < 0) {
            ok = 0;
        } else {
            pl_poly_engine_get_humanize_telemetry(ec, cb, db, fb, gb);
            centsAfter = cb[r];
        }
        if (r < 0 || pl_poly_engine_voice_state(ec, r) != PL_VOICE_PRIMING) ok = 0;
        if (r >= 0 && pl_poly_engine_voice_gain(ec, r) > 0.01f) ok = 0;
        if (fabsf(centsAfter) < 2.0f) ok = 0;
        snprintf(d, sizeof(d), "Slot=%d state=%d gain=%.4f cents=%.2f (frischer Onset)", r,
                 (r >= 0) ? pl_poly_engine_voice_state(ec, r) : -1,
                 (double)((r >= 0) ? pl_poly_engine_voice_gain(ec, r) : 0.0f), (double)centsAfter);
        check(ok, "WP119-2b Echte Pause 25 ms (frischer Onset)", d);
        pl_poly_engine_destroy(&ec);
    }
}

/* Test 3: Per-Voice-ADSR (A=120, D=80, S=60 %, R=300 ms). */
static void test_wp119_adsr_reattach(void)
{
    PL_VoicePool* p = pl_voice_pool_create();
    PL_Voice* vo;
    char d[260];
    int ok;

    if (p == NULL) {
        check(0, "WP119-3 ADSR", "Pool fehlt");
        return;
    }
    pl_voice_pool_prepare(p, SR, 1);
    pl_voice_pool_set_max_voices(p, 2);
    pl_voice_pool_set_env_adsr(p, 120.0f, 80.0f, 60.0f, 300.0f);

    /* 3a: Sustain-Seam (0 ms und 10 ms). */
    ok = 1;
    {
        int v0 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        float g0, gRel, minG, maxG;
        int t = 0, v1, v2;

        if (v0 != 0) ok = 0;
        vo = pl_voice_pool_get_voice(p, 0);
        while (vo != NULL && vo->envStage != PL_ENV_SUSTAIN && t < SR) {
            pl_voice_pool_tick(p);
            ++t;
        }
        if (vo == NULL || vo->envStage != PL_ENV_SUSTAIN) ok = 0;
        g0 = (vo != NULL) ? vo->gain : 0.0f;
        if (fabsf(g0 - 0.60f) > 0.01f) ok = 0;

        /* 0-ms-Seam. */
        pl_voice_pool_note_off(p, 60);
        if (vo->state != PL_VOICE_RELEASING || vo->envStage != PL_ENV_RELEASE ||
            vo->envPreRelStage != PL_ENV_SUSTAIN)
            ok = 0;
        v1 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        if (v1 != 0 || vo->state != PL_VOICE_ACTIVE || vo->envStage != PL_ENV_SUSTAIN ||
            fabsf(vo->gain - g0) > 0.01f)
            ok = 0;
        minG = vo->gain;
        maxG = vo->gain;
        for (t = 0; t < wp119_ms_to_samples(20.0f); ++t) {
            pl_voice_pool_tick(p);
            if (vo->gain < minG) minG = vo->gain;
            if (vo->gain > maxG) maxG = vo->gain;
        }
        if (minG < g0 - 0.01f || maxG > g0 + 0.01f || vo->envStage != PL_ENV_SUSTAIN) ok = 0;

        /* 10-ms-Seam. */
        pl_voice_pool_note_off(p, 60);
        wp119_pool_tick(p, (int)wp119_ms_to_samples(10.0f));
        if (vo->state != PL_VOICE_RELEASING) ok = 0;
        gRel = vo->gain;
        if (gRel < 0.4f || gRel > 0.62f) ok = 0;
        v2 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        if (v2 != 0 || vo->state != PL_VOICE_ACTIVE || vo->envStage != PL_ENV_SUSTAIN ||
            fabsf(vo->gain - gRel) > 1.0e-4f)
            ok = 0;
        wp119_pool_tick(p, (int)wp119_ms_to_samples(50.0f));
        if (fabsf(vo->gain - 0.60f) > 0.01f) ok = 0;
        snprintf(d, sizeof(d), "Sustain g0=%.4f gRel=%.4f end=%.4f stage=%d", (double)g0,
                 (double)gRel, (double)vo->gain, vo->envStage);
        check(ok, "WP119-3a ADSR Sustain-Seam 0/10 ms", d);
    }

    /* 3b: Mid-Attack (60 ms von 120 ms) 0-ms-Seam. */
    pl_voice_pool_reset(p);
    ok = 1;
    {
        int v0 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        float start, minG;
        int t, v1;

        if (v0 != 0) ok = 0;
        vo = pl_voice_pool_get_voice(p, 0);
        wp119_pool_tick(p, (int)wp119_ms_to_samples(60.0f));
        if (vo == NULL || vo->envStage != PL_ENV_ATTACK || fabsf(vo->gain - 0.50f) > 0.05f) ok = 0;
        start = (vo != NULL) ? vo->gain : 0.0f;

        pl_voice_pool_note_off(p, 60);
        if (vo->state != PL_VOICE_RELEASING || vo->envPreRelStage != PL_ENV_ATTACK) ok = 0;
        v1 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        if (v1 != 0 || vo->state != PL_VOICE_ACTIVE || vo->envStage != PL_ENV_ATTACK ||
            fabsf(vo->gain - start) > 1.0e-4f)
            ok = 0;
        minG = vo->gain;
        for (t = 0; t < (int)wp119_ms_to_samples(50.0f); ++t) {
            pl_voice_pool_tick(p);
            if (vo->gain < minG) minG = vo->gain;
        }
        if (minG < start - 1.0e-3f) ok = 0;
        if (vo->gain < 0.90f) ok = 0;
        snprintf(d, sizeof(d), "Attack start=%.4f min=%.4f nach 50 ms=%.4f stage=%d", (double)start,
                 (double)minG, (double)vo->gain, vo->envStage);
        check(ok, "WP119-3b ADSR Mid-Attack-Seam", d);
    }

    /* 3c: 50-ms-Luecke (> 15 ms) -> KEIN Re-Attach, frischer Attack. */
    pl_voice_pool_reset(p);
    ok = 1;
    {
        int v0 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        int v1;
        PL_Voice* vn;

        if (v0 != 0) ok = 0;
        vo = pl_voice_pool_get_voice(p, 0);
        wp119_pool_tick(p, (int)wp119_ms_to_samples(300.0f));
        pl_voice_pool_note_off(p, 60);
        wp119_pool_tick(p, (int)wp119_ms_to_samples(50.0f));
        if (vo == NULL || vo->state != PL_VOICE_RELEASING ||
            vo->releaseSamples <= (int)wp119_ms_to_samples(15.0f) || vo->gain <= 1.0e-4f)
            ok = 0;
        v1 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        vn = (v1 >= 0) ? pl_voice_pool_get_voice(p, v1) : NULL;
        if (v1 == 0 || v1 < 0 || vn == NULL) ok = 0;
        if (vn != NULL &&
            (vn->state != PL_VOICE_ACTIVE || vn->envStage != PL_ENV_ATTACK || vn->gain > 0.01f))
            ok = 0;
        if (vo != NULL && vo->state != PL_VOICE_RELEASING) ok = 0;
        snprintf(d, sizeof(d),
                 "alter Slot %d state=%d relSamples=%d, neuer Slot %d "
                 "stage=%d gain=%.4f",
                 0, (vo != NULL) ? vo->state : -1, (vo != NULL) ? vo->releaseSamples : -1, v1,
                 (vn != NULL) ? vn->envStage : -1, (double)((vn != NULL) ? vn->gain : 0.0f));
        check(ok, "WP119-3c ADSR 50-ms-Pause (kein Re-Attach)", d);
    }

    pl_voice_pool_destroy(&p);
}

/* Test 5: Schwellen-Skalierung 15 ms bei 44.1/48/96 kHz. */
static void test_wp119_sample_rate_scaling(void)
{
    static const double srs[3] = {44100.0, 48000.0, 96000.0};
    char d[260];
    int si;

    for (si = 0; si < 3; ++si) {
        PL_VoicePool* p = pl_voice_pool_create();
        PL_Voice* vo;
        int n10, n20, v0, v1, v2;
        const double sr = srs[si];
        int ok = 1;

        if (p == NULL) {
            check(0, "WP119-5 Schwellen-Skalierung", "Pool fehlt");
            continue;
        }
        pl_voice_pool_prepare(p, sr, 1);
        pl_voice_pool_set_max_voices(p, 2);
        pl_voice_pool_set_env_adsr(p, 10.0f, 10.0f, 100.0f, 300.0f);
        n10 = (int)(sr * 0.010 + 0.5);
        n20 = (int)(sr * 0.020 + 0.5);

        v0 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        wp119_pool_tick(p, (int)(sr * 0.030 + 0.5));
        vo = pl_voice_pool_get_voice(p, 0);
        if (v0 != 0 || vo == NULL || vo->gain < 0.99f) ok = 0;

        pl_voice_pool_note_off(p, 60);
        wp119_pool_tick(p, n10);
        v1 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        if (v1 != 0 || vo->state != PL_VOICE_ACTIVE) ok = 0;

        pl_voice_pool_note_off(p, 60);
        wp119_pool_tick(p, n20);
        v2 = pl_voice_pool_note_on_vel(p, 60, 100, 1.0f);
        if (v2 == 0) ok = 0;

        snprintf(d, sizeof(d), "sr=%.0f: 10ms->slot %d (soll 0), 20ms->slot %d (soll != 0)", sr, v1,
                 v2);
        check(ok, "WP119-5 Schwellen-Skalierung", d);
        pl_voice_pool_destroy(&p);
    }
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab Poly-Tests (P1-P8 + WP-26/S5b + WP-46/Schritt 2), SR=%d\n", SR);
    test_p1();
    test_p2();
    test_p3();
    test_p4();
    test_p5();
    test_p6();
    test_p7();
    test_p8();
    test_p_poly_dry();
    test_p_poly_wet();
    test_p_fft();
    test_p_osamp();
    test_wp46_defaults_neutral();
    test_wp46_gate_override();
    test_wp46_voice_ceiling();
    test_wp119_chorale_seam();
    test_wp119_gap_window();
    test_wp119_adsr_reattach();
    test_wp119_sample_rate_scaling();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
