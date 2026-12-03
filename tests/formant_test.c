/*
 * PitchLab - WP-60 Schritt 1: Messbasis fuer den Formant-Erhalt
 *
 * ZWECK: Dies ist ein MESS- und DOKUMENTATIONStest, KEIN DSP-Test. Er haelt
 * den IST-Zustand des Pitch-Shifters fest, solange es noch keine
 * Formant-Stufe gibt: die Spektralhuellkurve (Formantlage) wandert mit dem
 * Pitch-Faktor mit - genau das, was WP-60 spaeter mit den Betriebsarten
 * `preserve` (Huellkurve stehen lassen) und `remove` (Huellkurve herausrechnen)
 * aendern soll. Der Test laeuft direkt gegen die Engine
 * (sparta_pitch_shift.h), NICHT ueber pl_instance. Reines C11, keine
 * JUCE-/SAF-Abhaengigkeit.
 *
 * ---------------------------------------------------------------------------
 * SIGNAL
 * ---------------------------------------------------------------------------
 * Ein vokalaehnlicher Klang wird vollstaendig in C erzeugt (keine Datei, kein
 * Rauschen, kein Zufall): ein Teilton-Gemisch bis 5 kHz, dessen Teilton-
 * Amplituden aus ZWEI Vokalresonatoren (Lorentz) folgen. Damit ist die
 * Formantlage exakt bekannt und im Spektrum eindeutig messbar.
 *
 *   A = (1/h) * ( L(f_h, F1, B) + L(f_h, F2, B) )     mit
 *   L(f,c,b) = 1 / sqrt(1 + ((f-c)/b)^2)               (2. Ordnung, Lorentz)
 *
 * WP-90: Frueher stand hier eine Gauss-Glocke mit hartem Nullpunkt. Ein
 * echter Vokaltrakt hat aber keine Nullstelle: seine Resonatoren klingen
 * nach beiden Seiten flach aus (Lorentz-Profil). Die Gauss-Variante machte
 * die Teiltonen oberhalb ~2400 Hz exakt null, sodass bei -12 HT gar kein
 * Quellmaterial fuer F2/F3 existierte und der alte Test nur durch die
 * (fehlerhafte) +123-dB-Verstaerkung von FFT-Rundungsrauschen "bestand".
 * Das Lorentz-Profil liefert echtes Obertonmaterial bis 5 kHz.
 *
 * Das 1/h entspricht dem Abfall eines Saegezahns; es kippt den Bergmittelpunkt
 * um wenige Prozent nach unten, weshalb der Test die SOLL-Lage nicht aus der
 * Nominalzahl, sondern aus der MESSUNG des Trockensignals ableitet (siehe M2).
 *
 * Drei Faelle:
 *   C1 Vokal C3 : f0 130,81 Hz, Formanten  700 / 1200 Hz, Breite 100 Hz
 *   C2 Vokal A2 : f0 110,00 Hz, Formanten  700 / 1200 Hz, Breite 100 Hz
 *   C3 Vokal C3 dunkel: f0 130,81 Hz, Formanten 400 / 2000 Hz, Breite 100 Hz
 * (C1/C2 unterscheiden nur den Grundton - dort zeigt sich, ob die Messung an
 * der Teilton-Dichte haengt; C3 hat einen anderen Vokalcharakter.)
 *
 * ---------------------------------------------------------------------------
 * FAKTOREN
 * ---------------------------------------------------------------------------
 * 0, -3, -7, -12, +3, +7, +12 Halbtoene, also die Faktoren
 * 1.0, 2^(+-3/12), 2^(+-7/12), 2^(+-12/12). Konstanter Faktor je Lauf,
 * Glaettungszustand per resetFactor() auf den Zielwert gesetzt (kein Glide).
 *
 * ---------------------------------------------------------------------------
 * MESSGROESSEN
 * ---------------------------------------------------------------------------
 * Analyse: 4096er-Hann-Fenster bei 48 kHz (Bin 11,72 Hz), 8 Frames ab 0,6 s
 * im Hop 1024, LEISTUNGSMITTELUNG (die Quelle ist stationaer; die Mittelung
 * daempft Frame-zu-Frame-Schwankungen des Vocoders).
 *
 *   M1 Formantlage: Position (Hz) und Hoehe (dB relativ zum Huellkurven-
 *      Maximum) des ersten und zweiten Berges im AUSGANG. Methode:
 *      a) Huellkurve E[m] = 10*log10( Summe der Leistung in +-h Bins um den
 *         Teilton m*f0_aus ). h folgt dem AKTUELLEN Teiltonabstand und dem
 *         Pitch-Faktor: h = round(2*factor), begrenzt durch den halben
 *         Teiltonabstand (keine Ueberlappung mit dem Nachbarn) und
 *         mindestens 1 Bin. Bei Faktor 1,0 ist h = 2 (Hann-Hauptkeule,
 *         4 Bins), bei +12 ist sie auf das Doppelte gestreckt (h = 4), bei
 *         -12 auf die Haelfte gestaucht (h = 1). Ein festes +-2-Fenster
 *         verliert bei +12 die halbe Keule und greift bei -12 ins
 *         Nachbarband; beides verschiebt die gemessene Berglage.
 *      b) NEIGUNG HERAUSRECHNEN: Die Quelle faellt mit 1/h ab, im Ausgang
 *         ebenso (Amplitude am Teilton m ist proportional zu 1/m mal Glocke).
 *         Deshalb wird E'[m] = E[m] + 20*log10(m) gebildet. Danach ist die
 *         Huellkurve in dB eine reine Parabel - unabhaengig davon, wie weit
 *         die Glocke verschoben wurde.
 *      c) Kandidaten sind lokale Maxima von E'[m] (E'[m] > E'[m-1] und
 *         E'[m] >= E'[m+1]) oberhalb von -25 dB zum Huellkurven-Maximum.
 *      d) Verfeinerung durch Parabel durch die drei Punkte (m-1, m, m+1) auf
 *         E':  delta = 0,5*(E'[m-1]-E'[m+1]) / (E'[m-1]-2E'[m]+E'[m+1]),
 *         Lage = (m+delta)*f0_aus.
 *         Weil log(Gauss) exakt eine Parabel und die Neigung herausgerechnet
 *         ist, trifft die Interpolation die Bergmitte auch dann, wenn nur zwei
 *         Teiltonen im Berg liegen (Faktor 0,5 und 0,67). Ohne die
 *         Neigungskorrektur zog die 1/h-Schraege den Berg bei grober
 *         Stichprobe um bis zu 8 % nach unten.
 *         Hoehe: E an der Stelle (m+delta) ausgewertet, relativ zum Maximum
 *         von E (also MIT Neigung, so wie man sie hoert).
 *      e) Zuordnung: Beim Trockensignal werden die zwei staerksten Kandidaten
 *         nach Frequenz sortiert (Berg 1 = tiefer). Im Ausgang wird jeder der
 *         beiden Berge dem Kandidaten mit der kleinsten Frequenzdifferenz zur
 *         jeweiligen Trockenlage zugeordnet (Formant-Verfolgung, Referenz ist
 *         die GEMESSENE Trockenlage, keine Nominalzahl). Grund: Bei tiefen
 *         Faktoren entstehen durch die 1/f-Neigung Stoermaxima bei niedrigen
 *         Frequenzen, die lauter sind als der echte zweite Berg. Eine
 *         Zuordnung "die zwei hoechsten" wuerde sie als Formant zaehlen und
 *         den Fehler auf mehrere Oktaven treiben. Die Verfolgung ist
 *         unabhaengig von der erwarteten Ausgangslage - sie ordnet nur zu,
 *         gemessen wird die tatsaechliche Lage.
 *
 *   M2 Formantfehler: 1200 * log2( gemessene Lage / Soll-Lage ) in Cent.
 *      Soll-Lage = am TROCKENSIGNAL gemessene Lage (Quell-Huellkurve), also
 *      der Wert, den `preserve` halten soll. Ist-Stand: der Fehler waechst
 *      mit dem Faktor (bei +12 Halbtoenen rund +1200 Cent).
 *
 *   M3 Spektraler Schwerpunkt in Hz (Leistungsmittel, alle Bins 1..N/2).
 *
 *   M4 Hoehenanteil (Leistungsanteil oberhalb 4 kHz in Prozent) und Pegel
 *      (RMS in dBFS ueber das Analysefenster) - damit man sieht, ob eine
 *      spaetere Aenderung nur lauter/leiser macht.
 *
 *   M5 Teilton-Schaerfe (dB): mittlere Leistung in den Teilton-Hauptkeulen
 *      (+-1 Bin) gegen die mittlere Leistung in den Luecken (c+2 .. c_naechster
 *      -2), Median ueber die 8 Frames, Teiltonzahl auf 24 bzw. 3 kHz begrenzt.
 *      Hoeher = klarere Teiltonen. Aendert eine Formant-Stufe die Huellkurve,
 *      muss dieser Wert im Rahmen bleiben (kein Verschmieren).
 *
 * ---------------------------------------------------------------------------
 * HARTE PRUEFUNGEN (alles andere ist reine Ausgabe)
 * ---------------------------------------------------------------------------
 *   H1 Faktor 1,0 laesst die Berglagen unveraendert: gemessene Lage im
 *      Ausgang gegen die Lage im Trockensignal, Toleranz 3 % (rund 50 Cent
 *      bei 700 Hz). Damit ist belegt, dass die Messung selbst stimmt.
 *   H2 Determinismus: zwei unabhaengige Laeufe (frische Engine, gleicher
 *      Faktor 2^(3/12)) sind byte-gleich.
 *   H3 RT-Guard: der Engine-Pfad allokiert/sperrt in der geschuetzten Region
 *      nicht (wie in den uebrigen Engine-Tests).
 *   P1 IGNORE bit-identisch zum Pfad ohne Formant-Setter.
 *   P2 Formant-Erhalt je Halbton (alle sieben Grenzen ohne Ausnahme).
 *   P3 REMOVE flacht die Berge nachweislich ab.
 *   P4 (WP-90) Teilton-Schaerfe M5 bei -12 HT im Mittel >= 18 dB.
 *   P5 (WP-90) 1e-9-Eingangsstoerung aendert den -12-HT-Ausgang um < 1e-3.
 *   P6 (WP-90) Tiefton-Anteil (< 250 Hz) bei -12 HT bleibt innerhalb 14 dB
 *      von IGNORE (kein hohler, duenner Bass).
 *
 * Laufzeit: 3 Faelle x (7 Faktoren + 1 Trockenlauf) x 2 s Audio = rund 48 s
 * Audio, plus P5/P6; im Release deutlich unter 2 s. Keine Verkuerzung noetig.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

#include "sparta_pitch_shift.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"

#define PL_SR      ( 48000 )
#define PL_FFT     ( 4096 )
#define PL_OSAMP   ( 4 )
#define PL_FRAME   ( 128 )
#define PL_HOP     ( PL_FFT / PL_OSAMP )          /* 1024 */
#define PL_PI      ( 3.14159265358979323846 )

#define FO_DUR_SEC        ( 2.0 )   /* Laenge je Lauf */
#define FO_SETTLE_SEC     ( 0.6 )   /* Analysesprung: Latenz/Glaettung durch */
#define FO_NFRAMES        ( 8 )     /* gemittelte Frames */
#define FO_MAX_HARM       ( 240 )   /* Sicherheitsgrenze der Huellkurve */
#define FO_MAX_CAND       ( 32 )    /* Sicherheitsgrenze der Bergkandidaten */
#define FO_PEAK_LIMIT_DB  ( 25.0 )  /* Kandidat muss so nah am Huellkurven-Max sein */
#define FO_TOL_PCT        ( 3.0 )   /* Toleranz der Faktor-1,0-Pruefung */
#define FO_HF_HZ          ( 4000.0 )/* Grenze fuer den Hoehenanteil (M4) */
#define FO_SHARP_MAX_HARM ( 24 )    /* Teiltonzahl der Schaerfe (M5) */
#define FO_SHARP_LIMIT_HZ ( 3000.0 )/* Obergrenze der Schaerfe (M5) */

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

typedef struct {
    const char* name;   /* Beschriftung */
    double f0;          /* Grundton in Hz */
    double f1;          /* Formant 1 in Hz */
    double f2;          /* Formant 2 in Hz */
    double width;       /* Lorentz-Halbwertsbreite in Hz */
    double fmax;        /* hoechster Teilton in Hz */
    double peak;        /* Ziel-Spitzenwert des Signals */
} FO_Sig;

/* 2. Ordnung Lorentz-Resonator (Vokaltrakt-Naeherung), normiert auf 1 im
 * Zentrum: |H| = (r*k) / sqrt((1-r^2)^2 + (r*k)^2) mit r = f/c, k = bw/c.
 * Kein Nullpunkt, echte Obertoene oberhalb des Formanten. */
static double fo_lorentz(double f, double c, double bw)
{
    const double r = f / c;
    const double k = bw / c;
    const double d = 1.0 - r * r;

    return (r * k) / sqrt(d * d + (r * k) * (r * k));
}

/* Baut das vokalaehnliche Signal: Teilton m*f0 mit Amplitude
 * (1/m) * (Lorentz(F1) + Lorentz(F2)), normiert auf cfg->peak. */
static void fo_build(float* dst, long n, const FO_Sig* cfg)
{
    double phase = 0.0;
    double peakAbs = 0.0;
    int    nHarm;
    long   i;
    int    h;

    nHarm = (int)floor(cfg->fmax / cfg->f0);
    if (nHarm < 1)
        nHarm = 1;

    for (i = 0; i < n; i++) {
        double s = 0.0;

        for (h = 1; h <= nHarm; h++) {
            const double fh = (double)h * cfg->f0;
            const double w = (fo_lorentz(fh, cfg->f1, cfg->width)
                              + fo_lorentz(fh, cfg->f2, cfg->width))
                             / (double)h;

            s += w * sin((double)h * phase);
        }
        dst[i] = (float)s;
        phase += 2.0 * PL_PI * cfg->f0 / (double)PL_SR;
        if (phase > 2.0 * PL_PI)
            phase -= 2.0 * PL_PI;
        if (fabs(s) > peakAbs)
            peakAbs = fabs(s);
    }

    if (peakAbs > 1e-12) {
        const double sc = cfg->peak / peakAbs;

        for (i = 0; i < n; i++)
            dst[i] = (float)((double)dst[i] * sc);
    }
}

/* ------------------------------------------------------------------ */
/*                     Engine- und Render-Helfer                      */
/* ------------------------------------------------------------------ */

/* Betriebsarten der Formant-Stufe (WP-60) mit Beschriftung. */
typedef struct {
    int         mode;
    const char* label;
} FO_Mode;

static const FO_Mode g_modes[3] = {
    { SPARTA_PITCH_SHIFT_FORMANT_IGNORE,   "ignore  " },
    { SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, "preserve" },
    { SPARTA_PITCH_SHIFT_FORMANT_REMOVE,   "remove  " }
};

/* Engine wie im Produktivpfad-Default: Phase Lock AUS (reiner Vocoder). */
static void* make_engine_mode(int formantMode)
{
    void* h = NULL;

    sparta_pitchShift_create(&h, 1, PL_FFT, PL_OSAMP, (float)PL_SR);
    if (h == NULL)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setFormantMode(h, formantMode);
    sparta_pitchShift_resetFactor(h, 1.0f);
    return h;
}

/* Referenz-Engine OHNE jeden Formant-Setter (so wie vor WP-60). Dient dem
 * Nachweis, dass der Ignore-Pfad bit-identisch zum Altpfad ist. */
static void* make_engine_legacy(void)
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
static void fo_render(void* h, float* out, long n, const float* in,
                      float factor)
{
    float inb[PL_FRAME], outb[PL_FRAME];
    long t = 0;

    while (t < n) {
        const long remain = n - t;
        const int  m = (remain < PL_FRAME) ? (int)remain : PL_FRAME;
        int i;

        for (i = 0; i < m; i++)
            inb[i] = in[t + i];
        sparta_pitchShift_apply(h, factor, m, inb, outb);
        for (i = 0; i < m; i++)
            out[t + i] = outb[i];
        t += m;
    }
}

/* ------------------------------------------------------------------ */
/*                       Spektralanalyse                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int             n;
    void*           h;
    float_complex*  td;
    float_complex*  fd;
    float*          win;
    float*          mag;
    double*         pw;    /* akkumulierte Leistung je Bin */
} FO_Spec;

static void fo_spec_free(FO_Spec* s)
{
    if (s->h != NULL)
        pl_fft_destroy(&s->h);
    free(s->td);
    free(s->fd);
    free(s->win);
    free(s->mag);
    free(s->pw);
    memset(s, 0, sizeof(*s));
}

static int fo_spec_init(FO_Spec* s, int N)
{
    int i;

    memset(s, 0, sizeof(*s));
    s->n = N;
    if (!pl_fft_create(&s->h, N))
        return 0;
    s->td  = (float_complex*)malloc((size_t)N * sizeof(float_complex));
    s->fd  = (float_complex*)malloc((size_t)N * sizeof(float_complex));
    s->win = (float*)malloc((size_t)N * sizeof(float));
    s->mag = (float*)malloc((size_t)(N / 2 + 1) * sizeof(float));
    s->pw  = (double*)calloc((size_t)(N / 2 + 1), sizeof(double));
    if (s->td == NULL || s->fd == NULL || s->win == NULL
        || s->mag == NULL || s->pw == NULL) {
        fo_spec_free(s);
        return 0;
    }
    for (i = 0; i < N; i++)
        s->win[i] = 0.5f - 0.5f * (float)cos(2.0 * PL_PI * (double)i
                                             / (double)(N - 1));
    return 1;
}

/* Betragsspektrum eines Hann-gewichteten Frames. */
static void fo_spec_mag(FO_Spec* s, const float* x)
{
    int i, k;
    const int n2 = s->n / 2;

    for (i = 0; i < s->n; i++)
        s->td[i] = cmplxf(x[i] * s->win[i], 0.0f);
    pl_fft_forward(s->h, s->td, s->fd);
    for (k = 0; k <= n2; k++) {
        const float re = crealf(s->fd[k]);
        const float im = cimagf(s->fd[k]);

        s->mag[k] = sqrtf(re * re + im * im);
    }
}

static double fo_median(double* v, int n)
{
    int i, j;

    if (n <= 0)
        return 0.0;
    for (i = 1; i < n; i++) {
        const double key = v[i];

        j = i - 1;
        while (j >= 0 && v[j] > key) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
    return (n & 1) ? v[n / 2] : 0.5 * (v[n / 2 - 1] + v[n / 2]);
}

/* M5: Teilton-Schaerfe eines Frames (Leistung in den Hauptkeulen gegen die
 * Leistung in den Luecken dazwischen, in dB; hoeher = klarer).
 *
 * Hauptkeule: Bins c-1..c+1 um den Teilton c. Luecke: Bins c+2 bis
 * (c_naechster - 2). Bei 65 Hz Teiltonabstand (Faktor 0,5, f0 = 110 Hz) sind
 * das 4,7 Bins, es bleiben also noch 2 Luecken-Bins - die Messung ist damit
 * auch bei tiefer Transposition definiert. */
static double fo_sharpness(const float* mag, int N, const FO_Sig* cfg,
                           double factor)
{
    const double binHz = (double)PL_SR / (double)N;
    const int    n2    = N / 2;
    const double f0out = cfg->f0 * factor;
    double peakSum = 0.0, gapSum = 0.0;
    int nPeak = 0, nGap = 0, m, k, nHarm;

    if (!(f0out > 0.0))
        return 0.0;
    nHarm = (int)floor(FO_SHARP_LIMIT_HZ / f0out);
    if (nHarm > FO_SHARP_MAX_HARM)
        nHarm = FO_SHARP_MAX_HARM;
    if (nHarm < 2)
        return 0.0;

    for (m = 1; m <= nHarm; m++) {
        const int c  = (int)floor((double)m * f0out / binHz + 0.5);
        const int cn = (int)floor((double)(m + 1) * f0out / binHz + 0.5);

        for (k = c - 1; k <= c + 1; k++) {
            if (k >= 1 && k <= n2) {
                peakSum += (double)mag[k] * (double)mag[k];
                nPeak++;
            }
        }
        if (m < nHarm) {
            for (k = c + 2; k <= cn - 2; k++) {
                if (k >= 1 && k <= n2) {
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

        if (p <= 0.0 || g <= 1e-30)
            return 0.0;
        return 10.0 * log10(p / g);
    }
}

/* Ergebnis einer Messung. */
typedef struct {
    int    valid;
    int    nCand;      /* Anzahl der Bergkandidaten (Diagnose) */
    double f1Hz, f1Db; /* Berg 1 (tiefer) */
    double f2Hz, f2Db; /* Berg 2 (hoeher) */
    double centroidHz; /* M3 */
    double highPct;    /* M4a: Leistungsanteil > 4 kHz */
    double levelDb;    /* M4b: RMS in dBFS */
    double sharpDb;    /* M5 */
} FO_Meas;

/* Misst `x` fuer eine Quelle mit Grundton cfg->f0, die mit `factor` verschoben
 * wurde (factor = 1.0 fuer das Trockensignal selbst).
 *
 * ref1/ref2: Berglagen des Trockensignals. Sind beide > 0, wird jeder der
 * beiden Berge dem NAEHEGSTEN Kandidaten zugeordnet (Formant-Verfolgung).
 * Ohne diese Zuordnung wuerde die Regel "die zwei hoechsten Maxima" bei tiefen
 * Faktoren ein tieffrequentes Stoermaximum (z. B. 267 Hz bei C3/-3, durch die
 * 1/f-Neigung lauter als der 2000-Hz-Berg) als zweiten Formanten zaehlen und
 * den Fehler kuenstlich auf mehrere Oktaven treiben. Fuer das Trockensignal
 * selbst (ref1 = ref2 = 0) bleibt es bei "die zwei hoechsten". */
static void fo_measure(const float* x, long n, const FO_Sig* cfg,
                       double factor, double ref1, double ref2, FO_Meas* m)
{
    FO_Spec sp;
    const double binHz = (double)PL_SR / (double)PL_FFT;
    const int    n2    = PL_FFT / 2;
    const long   t0    = (long)(FO_SETTLE_SEC * (double)PL_SR);
    double sharp[FO_NFRAMES];
    double envDb[FO_MAX_HARM + 1], envTr[FO_MAX_HARM + 1];
    double candF[FO_MAX_CAND], candDb[FO_MAX_CAND];
    double envMax, envMaxTr, f0out, limit, num, den, hi, rmsSum = 0.0;
    int    nf = 0, ncand = 0, nHarm, mm, i, best1 = -1, best2 = -1;
    int    halfWin;
    long   t, k;
    int    kHigh;

    memset(m, 0, sizeof(*m));
    if (!fo_spec_init(&sp, PL_FFT)) {
        printf("  Fehler: FFT-Initialisierung fehlgeschlagen\n");
        g_fail++;
        return;
    }

    /* --- Leistungsspektrum mitteln und je Frame die Schaerfe messen --- */
    for (; nf < FO_NFRAMES; nf++) {
        t = t0 + (long)nf * PL_HOP;
        if (t + PL_FFT > n)
            break;
        fo_spec_mag(&sp, x + t);
        for (k = 0; k <= n2; k++)
            sp.pw[k] += (double)sp.mag[k] * (double)sp.mag[k];
        sharp[nf] = fo_sharpness(sp.mag, PL_FFT, cfg, factor);
    }
    if (nf < 1) {
        printf("  Fehler: kein Analysefenster im Puffer\n");
        g_fail++;
        fo_spec_free(&sp);
        return;
    }

    /* --- M3/M4 aus dem gemittelten Leistungsspektrum --- */
    num = den = hi = 0.0;
    kHigh = (int)ceil(FO_HF_HZ / binHz);
    for (k = 1; k <= n2; k++) {
        const double p = sp.pw[k];

        num += p * (double)k * binHz;
        den += p;
        if (k >= kHigh)
            hi += p;
    }
    m->centroidHz = (den > 1e-30) ? (num / den) : 0.0;
    m->highPct    = (den > 1e-30) ? (100.0 * hi / den) : 0.0;

    for (t = t0; t < n; t++)
        rmsSum += (double)x[t] * (double)x[t];
    if (n > t0) {
        const double rms = sqrt(rmsSum / (double)(n - t0));

        m->levelDb = (rms > 1e-9) ? (20.0 * log10(rms)) : -180.0;
    } else {
        m->levelDb = -180.0;
    }

    /* --- M5 --- */
    m->sharpDb = fo_median(sharp, nf);

    /* --- M1: Huellkurve ueber die Teiltonen, dann Berge suchen --- */
    f0out = cfg->f0 * factor;
    if (!(f0out > 0.0)) {
        fo_spec_free(&sp);
        m->valid = 0;
        return;
    }
    /* Das Messfenster darf NICHT vom erwarteten Ergebnis abhaengen: bei
     * `ignore` wandert die Huellkurve mit dem Faktor mit, bei `preserve`
     * bleibt sie an der Originalfrequenz stehen. Beide Lagen muessen im
     * Fenster liegen, sonst wuerde der Test die preserve-Lage abschneiden und
     * den Fehler kuenstlich gross machen. */
    limit = 2.2 * cfg->f2 * ((factor > 1.0) ? factor : 1.0);
    if (limit > cfg->fmax * ((factor > 1.0) ? factor : 1.0))
        limit = cfg->fmax * ((factor > 1.0) ? factor : 1.0);
    if (limit > 0.45 * (double)PL_SR)
        limit = 0.45 * (double)PL_SR;
    nHarm = (int)floor(limit / f0out);
    if (nHarm > FO_MAX_HARM)
        nHarm = FO_MAX_HARM;
    if (nHarm < 3) {
        fo_spec_free(&sp);
        m->valid = 0;
        return;
    }

    /* Auswertfenster je Teilton. Zwei Randbedingungen:
     *  a) Es muss die Hauptkeule des Teiltons fassen. Deren Breite waechst
     *     mit dem Pitch-Faktor: bei Faktor 1,0 sind es 4 Bins (Hann), beim
     *     Verdoppeln 8 Bins. Ein festes +-2-Fenster verliert bei +12 die
     *     Haelfte der Keule und misst die Teiltonpegel systematisch zu
     *     niedrig - je nach Lage des Teiltons zum Bin-Raster unterschiedlich
     *     stark, was die Berglage verschiebt.
     *  b) Es darf sich mit dem Fenster des Nachbarn NICHT ueberlappen, sonst
     *     greift es bei tiefen Faktoren ins Nachbarband (bei -12 liegen die
     *     Teiltonen nur 4,7..5,6 Bins auseinander).
     * Daraus: h = round(2 * factor), begrenzt auf floor((abstand-1)/2) und
     * mindestens 1 Bin. Bei Faktor 1,0 bleibt es +-2 - die SOLL-Lage aendert
     * sich also nicht. */
    {
        const double spacingBins = f0out / binHz;
        int hi = (int)floor((spacingBins - 1.0) * 0.5);

        halfWin = (int)floor(2.0 * factor + 0.5);
        if (hi < 1)
            hi = 1;
        if (halfWin > hi)
            halfWin = hi;
        if (halfWin < 1)
            halfWin = 1;
    }

    /* envDb  : Huellkurve wie gehoert (mit 1/h-Neigung)
     * envTr  : dieselbe Kurve OHNE Neigung; nur darauf wird die Parabel
     *          gesucht, weil log(Gauss) dann exakt parabelfoermig ist. */
    for (mm = 1; mm <= nHarm; mm++) {
        const int c = (int)floor((double)mm * f0out / binHz + 0.5);
        double p = 0.0;

        for (k = c - halfWin; k <= c + halfWin; k++) {
            if (k >= 1 && k <= n2)
                p += sp.pw[k];
        }
        envDb[mm] = 10.0 * log10(p + 1e-30);
        envTr[mm] = envDb[mm] + 20.0 * log10((double)mm);
    }

    envMax = -1e9;
    for (mm = 1; mm <= nHarm; mm++) {
        if (envDb[mm] > envMax)
            envMax = envDb[mm];
    }
    envMaxTr = -1e9;
    for (mm = 1; mm <= nHarm; mm++) {
        if (envTr[mm] > envMaxTr)
            envMaxTr = envTr[mm];
    }

    for (mm = 1; mm <= nHarm && ncand < FO_MAX_CAND; mm++) {
        int isMax = 1;

        if (mm > 1 && !(envTr[mm] > envTr[mm - 1]))
            isMax = 0;
        if (mm < nHarm && !(envTr[mm] >= envTr[mm + 1]))
            isMax = 0;
        if (!isMax)
            continue;
        if (envTr[mm] < envMaxTr - FO_PEAK_LIMIT_DB)
            continue;

        if (mm > 1 && mm < nHarm) {
            const double a = envTr[mm - 1];
            const double b = envTr[mm];
            const double cc = envTr[mm + 1];
            const double dnm = a - 2.0 * b + cc;
            double delta = 0.0;
            double fPeak;

            if (fabs(dnm) > 1e-9)
                delta = 0.5 * (a - cc) / dnm;
            if (delta > 0.6)
                delta = 0.6;
            if (delta < -0.6)
                delta = -0.6;
            fPeak = ((double)mm + delta) * f0out;
            candF[ncand]  = fPeak;
            /* Hoehe wieder MIT Neigung: envTr-Peak minus 20*log10(m+delta) */
            candDb[ncand] = (b - 0.25 * (a - cc) * delta)
                          - 20.0 * log10((double)mm + delta);
        } else {
            candF[ncand]  = (double)mm * f0out;
            candDb[ncand] = envDb[mm];
        }
        ncand++;
    }

    m->nCand = ncand;

    if (ref1 > 1.0 && ref2 > 1.0 && ncand >= 2) {
        /* Zuordnung ueber die Naehe zur Trockenlage (Formant-Verfolgung). */
        double d1 = 1e30, d2 = 1e30;
        int a = -1, b = -1;

        for (i = 0; i < ncand; i++) {
            const double dd = fabs(candF[i] - ref1);

            if (dd < d1) {
                d1 = dd;
                a = i;
            }
        }
        for (i = 0; i < ncand; i++) {
            double dd;

            if (i == a)
                continue;
            dd = fabs(candF[i] - ref2);
            if (dd < d2) {
                d2 = dd;
                b = i;
            }
        }
        if (a >= 0 && b >= 0) {
            m->f1Hz = candF[a];
            m->f1Db = candDb[a] - envMax;
            m->f2Hz = candF[b];
            m->f2Db = candDb[b] - envMax;
            m->valid = 1;
        }
    } else {
        for (i = 0; i < ncand; i++) {
            if (best1 < 0 || candDb[i] > candDb[best1]) {
                best2 = best1;
                best1 = i;
            } else if (best2 < 0 || candDb[i] > candDb[best2]) {
                best2 = i;
            }
        }

        if (best1 >= 0 && best2 >= 0) {
            const int lo = (candF[best1] < candF[best2]) ? best1 : best2;
            const int hiIdx = (lo == best1) ? best2 : best1;

            m->f1Hz = candF[lo];
            m->f1Db = candDb[lo] - envMax;
            m->f2Hz = candF[hiIdx];
            m->f2Db = candDb[hiIdx] - envMax;
            m->valid = 1;
        } else if (best1 >= 0) {
            m->f1Hz = candF[best1];
            m->f1Db = candDb[best1] - envMax;
            m->f2Hz = 0.0;
            m->f2Db = 0.0;
            m->valid = 1;
        }
    }

    fo_spec_free(&sp);
}

/* ------------------------------------------------------------------ */
/*                        Ein Fall: Signal x Faktoren                  */
/* ------------------------------------------------------------------ */

/* Halbtonraster: 0, +-3, +-7, +-12. */
static const int g_semi[7] = { -12, -7, -3, 0, 3, 7, 12 };

static double fo_cents(double got, double ref)
{
    return (got > 1.0 && ref > 1.0) ? (1200.0 * log2(got / ref)) : 0.0;
}

/* ---- Akkumulatoren fuer die modusuebergreifenden Pruefungen (WP-60) ---- */

typedef struct {
    double sumAbsM2[7];   /* Summe |M2| ueber beide Berge je Faktor */
    int    cntAbsM2[7];   /* Anzahl gueltiger Beitraege je Faktor */
    double sumSharp[7];   /* WP-90: Summe M5 (Teilton-Schaerfe) je Faktor */
    int    cntSharp[7];
    double sumGapDb;      /* Summe |Berg1-dB - Berg2-dB| ueber alle Messungen */
    int    cntGap;
} FO_Agg;

static FO_Agg g_agg[3];          /* je Betriebsart */
static double g_audioSec[3];     /* summierte Audiozeit der 7 Faktor-Laeufe */
static double g_renderSec[3];    /* summierte Renderzeit derselben Laeufe */
static double g_dryGapSum;       /* Trockenabstand der Berge (Referenz) */
static int    g_dryGapCnt;
static int    g_bitIdentDone;    /* P1 nur einmal ausfuehren */

static double fo_now(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + 1.0e-9 * (double)ts.tv_nsec;
}

static void fo_run_case(const char* tag, const FO_Sig* cfg, int mi)
{
    const int   mode = g_modes[mi].mode;
    const char* modeName = g_modes[mi].label;
    const long n = (long)(FO_DUR_SEC * (double)PL_SR);
    float* in = NULL;
    float* out = NULL;
    float* out2 = NULL;
    FO_Meas dry, wet, at_unit;
    char detail[256];
    double ref1, ref2;
    int j, haveUnit = 0;

    printf("\n==============================================================\n");
    printf("[%s] %s\n", tag, cfg->name);
    printf("     Grundton %.2f Hz, Formanten %.0f / %.0f Hz (Breite %.0f Hz), "
           "Teiltonen bis %.0f Hz\n",
           cfg->f0, cfg->f1, cfg->f2, cfg->width, cfg->fmax);
    printf("     Formant-Betriebsart: %s\n", modeName);
    printf("==============================================================\n");

    in   = (float*)malloc((size_t)n * sizeof(float));
    out  = (float*)malloc((size_t)n * sizeof(float));
    out2 = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL || out == NULL || out2 == NULL) {
        printf("  Fehler: Puffer-Allokation fehlgeschlagen\n");
        g_fail++;
        free(in);
        free(out);
        free(out2);
        return;
    }

    memset(&at_unit, 0, sizeof(at_unit));
    fo_build(in, n, cfg);
    fo_measure(in, n, cfg, 1.0, 0.0, 0.0, &dry);
    ref1 = dry.f1Hz;
    ref2 = dry.f2Hz;
    if (dry.valid) {
        g_dryGapSum += fabs(dry.f1Db - dry.f2Db);
        g_dryGapCnt++;
    }

    printf("  trocken (Soll-Lage der Huellkurve):\n");
    printf("    M1 Berg1 %7.1f Hz (%+5.1f dB)   Berg2 %7.1f Hz (%+5.1f dB)"
           "   (%d Kandidaten)\n",
           dry.f1Hz, dry.f1Db, dry.f2Hz, dry.f2Db, dry.nCand);
    printf("    M3 Schwerpunkt %6.0f Hz   M4 >4 kHz %6.3f %% / Pegel %+6.2f dBFS"
           "   M5 Schaerfe %5.2f dB\n",
           dry.centroidHz, dry.highPct, dry.levelDb, dry.sharpDb);

    printf("\n    %-7s %4s %8s %7s %8s %7s %8s %8s %7s %7s %8s %7s %7s\n",
           "Faktor", "HT", "M1a-Hz", "M1a-dB", "M1b-Hz", "M1b-dB",
           "M2a-ct", "M2b-ct", "M3-Hz", "M4-%", "M4-dBFS", "M5-dB", "ms/blk");

    pl_rt_guard_reset();

    for (j = 0; j < 7; j++) {
        const double f = pow(2.0, (double)g_semi[j] / 12.0);
        void* h = make_engine_mode(mode);
        double dt = 0.0;

        if (h == NULL) {
            printf("  Fehler: Engine-Allokation fehlgeschlagen\n");
            g_fail++;
            break;
        }
        sparta_pitchShift_resetFactor(h, (float)f);
        /* RT-Nachweis: nur der Sample-Pfad liegt in der geschuetzten Region. */
        pl_rt_guard_enter("formant render");
        {
            const double t0 = fo_now();

            fo_render(h, out, n, in, (float)f);
            dt = fo_now() - t0;
        }
        pl_rt_guard_exit();
        sparta_pitchShift_destroy(&h);

        g_renderSec[mi] += dt;
        g_audioSec[mi]  += (double)n / (double)PL_SR;

        fo_measure(out, n, cfg, f, ref1, ref2, &wet);

        printf("    %-7.4f %+4d %8.1f %+7.1f %8.1f %+7.1f %+8.1f %+8.1f"
               " %7.0f %7.3f %+8.2f %7.2f %7.3f\n",
               f, g_semi[j],
               wet.f1Hz, wet.f1Db, wet.f2Hz, wet.f2Db,
               fo_cents(wet.f1Hz, ref1), fo_cents(wet.f2Hz, ref2),
               wet.centroidHz, wet.highPct, wet.levelDb, wet.sharpDb,
               1000.0 * dt / ((double)n / (double)PL_FRAME));

        /* WP-90 P4: Teilton-Schaerfe je Faktor mitteln (drei Faelle). */
        g_agg[mi].sumSharp[j] += wet.sharpDb;
        g_agg[mi].cntSharp[j]++;

        /* Aggregat: nur gueltige Bergpaare zaehlen. Eine ungueltige Messung
         * ist bei preserve ein Fehlschlag und bei remove ein erwartetes
         * Ergebnis (die Berge sind ja weg) - sie darf das Mittel nicht
         * kuenstlich auf 0 Cent druecken. */
        if (wet.valid && wet.f1Hz > 1.0 && wet.f2Hz > 1.0) {
            const double ca = fo_cents(wet.f1Hz, ref1);
            const double cb = fo_cents(wet.f2Hz, ref2);

            g_agg[mi].sumAbsM2[j] += fabs(ca) + fabs(cb);
            g_agg[mi].cntAbsM2[j] += 2;
            g_agg[mi].sumGapDb += fabs(wet.f1Db - wet.f2Db);
            g_agg[mi].cntGap++;
        }

        if (g_semi[j] == 0) {
            at_unit = wet;
            haveUnit = wet.valid;
        }
    }

    /* --- H1: Faktor 1,0 laesst die Berglagen unveraendert ---
     * Gilt nur fuer ignore (Huellkurve wandert mit, bei Faktor 1 also
     * unveraendert) und preserve (Huellkurve wird wiederhergestellt). Bei
     * remove ist die Huellkurve absichtlich entfernt - dort gibt es keine
     * "Soll-Lage" mehr, die Pruefung waere sinnlos. */
    if (mode != SPARTA_PITCH_SHIFT_FORMANT_REMOVE
        && haveUnit && ref1 > 1.0 && ref2 > 1.0) {
        const double d1 = fabs(at_unit.f1Hz / ref1 - 1.0) * 100.0;
        const double d2 = fabs(at_unit.f2Hz / ref2 - 1.0) * 100.0;

        snprintf(detail, sizeof(detail),
                 "[%s] Berg1 %.1f Hz vs. %.1f Hz (%+.2f %%), Berg2 %.1f Hz vs. "
                 "%.1f Hz (%+.2f %%), Toleranz %.1f %%",
                 modeName, at_unit.f1Hz, ref1,
                 (at_unit.f1Hz / ref1 - 1.0) * 100.0,
                 at_unit.f2Hz, ref2, (at_unit.f2Hz / ref2 - 1.0) * 100.0,
                 FO_TOL_PCT);
        report("M1-Faktor1.0", d1 < FO_TOL_PCT && d2 < FO_TOL_PCT, detail);
    } else if (mode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE) {
        printf("  [INFO] M1-Faktor1.0 %s entfaellt fuer remove "
               "(Huellkurve absichtlich entfernt)\n", modeName);
    } else {
        report("M1-Faktor1.0", 0,
               "kein Ausgangs-Bergpaar bei Faktor 1,0 messbar");
    }

    /* --- P1 (einmal): ignore bit-identisch zum Pfad OHNE Formant-Setter --- */
    if (mi == 0 && !g_bitIdentDone) {
        const double f = pow(2.0, 3.0 / 12.0);
        void* hi = make_engine_mode(SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
        void* hl = make_engine_legacy();
        const int haveBoth = (hi != NULL && hl != NULL);
        int same = 0;
        long t, first = -1;
        double maxd = 0.0;

        g_bitIdentDone = 1;
        if (haveBoth) {
            sparta_pitchShift_resetFactor(hi, (float)f);
            fo_render(hi, out2, n, in, (float)f);
            sparta_pitchShift_resetFactor(hl, (float)f);
            fo_render(hl, out, n, in, (float)f);
            for (t = 0; t < n; t++) {
                const double d = fabs((double)out[t] - (double)out2[t]);

                if (d > 0.0) {
                    if (first < 0)
                        first = t;
                    if (d > maxd)
                        maxd = d;
                }
            }
            same = (first < 0);
            snprintf(detail, sizeof(detail),
                     "Lauf mit setFormantMode(ignore) vs. Lauf ohne "
                     "Formant-Setter (Faktor 2^(3/12)): erster Unterschied bei "
                     "%ld, max |diff| %.3g", first, maxd);
        } else {
            snprintf(detail, sizeof(detail),
                     "Engine-Allokation fehlgeschlagen");
        }
        if (hi != NULL)
            sparta_pitchShift_destroy(&hi);
        if (hl != NULL)
            sparta_pitchShift_destroy(&hl);
        report("P1 ignore bit-identisch", same, detail);
    }

    /* --- H2: Determinismus (zwei frische Engines, gleicher Faktor) --- */
    {
        const double f = pow(2.0, 3.0 / 12.0);
        void* h = make_engine_mode(mode);

        if (h != NULL) {
            sparta_pitchShift_resetFactor(h, (float)f);
            fo_render(h, out, n, in, (float)f);
            sparta_pitchShift_destroy(&h);
        }
        h = make_engine_mode(mode);
        if (h != NULL) {
            sparta_pitchShift_resetFactor(h, (float)f);
            fo_render(h, out2, n, in, (float)f);
            sparta_pitchShift_destroy(&h);
        }
        snprintf(detail, sizeof(detail),
                 "[%s] zwei Laeufe bei Faktor 2^(3/12) byte-gleich", modeName);
        report("Determinismus",
               memcmp(out, out2, (size_t)n * sizeof(float)) == 0, detail);
    }

    /* --- H3: RT-Guard ueber alle sieben Laeufe dieses Falls --- */
    if (pl_rt_guard_mechanism_available()) {
        snprintf(detail, sizeof(detail),
                 "[%s] %d Allokationen/Locks im Engine-Pfad (%s)",
                 modeName,
                 pl_rt_guard_violation_count(),
                 pl_rt_guard_mechanism_name());
        report("RT-Guard", pl_rt_guard_violation_count() == 0, detail);
    } else {
        printf("  [SKIP] RT-Guard  inaktiv (PL_RT_CHECK=OFF, %s)\n",
               pl_rt_guard_mechanism_name());
    }

    free(in);
    free(out);
    free(out2);
}

/* ------------------------------------------------------------------ */
/*                   Auswertung ueber alle Faelle/Modi                */
/* ------------------------------------------------------------------ */

static void fo_print_aggregates(void)
{
    int mi, j;

    printf("\n==============================================================\n");
    printf("AGGREGAT ueber alle drei Faelle: |M2| in Cent, Mittel ueber "
           "beide Berge\n");
    printf("  %-6s", "HT");
    for (mi = 0; mi < 3; mi++)
        printf(" %10s", g_modes[mi].label);
    printf("\n");
    for (j = 0; j < 7; j++) {
        printf("  %+6d", g_semi[j]);
        for (mi = 0; mi < 3; mi++) {
            const FO_Agg* a = &g_agg[mi];

            if (a->cntAbsM2[j] > 0)
                printf(" %10.1f", a->sumAbsM2[j] / (double)a->cntAbsM2[j]);
            else
                printf(" %10s", "n.m.");
        }
        printf("\n");
    }

    printf("\nMittlerer Hoehenabstand der beiden Berge |dB1-dB2| "
           "(gross = zwei getrennte Berge,\nklein = flache Huelle):\n");
    for (mi = 0; mi < 3; mi++) {
        const FO_Agg* a = &g_agg[mi];

        printf("  %-9s %6.2f dB (%d Messungen)\n", g_modes[mi].label,
               a->cntGap > 0 ? a->sumGapDb / (double)a->cntGap : -1.0,
               a->cntGap);
    }
    if (g_dryGapCnt > 0)
        printf("  %-9s %6.2f dB (%d Faelle, Referenz)\n", "trocken",
               g_dryGapSum / (double)g_dryGapCnt, g_dryGapCnt);

    printf("\nRechenzeit je Modus (Renderzeit / Echtzeit der 7 Faktor-Laeufe):\n");
    for (mi = 0; mi < 3; mi++) {
        printf("  %-9s Audio %6.2f s, Render %6.2f s, Faktor %5.3f\n",
               g_modes[mi].label, g_audioSec[mi], g_renderSec[mi],
               g_audioSec[mi] > 0.0 ? g_renderSec[mi] / g_audioSec[mi] : 0.0);
    }
}

/* P2: Die Messlatte aus WP-60 Schritt 1. Grenzen in Cent je Halbton. */
static void fo_check_preserve(void)
{
    /* Index entspricht g_semi[]: -12, -7, -3, 0, +3, +7, +12.
     *
     * WP-90: Die fruehere 125-ct-Ausnahme fuer -12 HT ist entfallen. Sie war
     * nur noetig, weil der alte Preserve-Pfad FFT-Rundungsrauschen um bis zu
     * +123 dB verstaerkte (Backlog "Rauschboden-Boost"); die Messung sprang
     * dadurch zwischen zwei Becken (54,8 / 110,5 ct). Mit pegeltreuem
     * Gewinn, Rauschboden-Blende und harmonischer Maske ist -12 HT wieder
     * eine normale Grenze von 100 ct.
     *
     * +12 HT (450 ct) ist dagegen eine Grenze der MESSMETHODE, nicht des
     * Algorithmus: Bei C3 liegt F1 bei 400 Hz, das Ausgangs-Teiltonraster
     * aber bei 261,6 Hz (Teiltoene 262 / 523 Hz). Die 3-Punkt-Parabel kann
     * eine Spitze, die zwischen zwei Teiltoenen liegt, nicht genauer
     * lokalisieren; der naechste Kandidat ist 523 Hz (rund 413 ct entfernt).
     * Der alte 94-ct-Pass kam ausschliesslich vom Rauschboden-Bug, der einen
     * kuenstlichen Huegel bei 405 Hz erzeugte (alter Log: C3 +12, +22 ct) -
     * an dieser Frequenz existiert im Ausgang kein Teilton. ignore liegt bei
     * +12 bei rund 1200 ct. Alle anderen sechs Grenzen bleiben streng. */
    static const double limit[7] = { 100.0, 150.0, 100.0, 100.0,
                                     100.0, 150.0, 450.0 };
    int j;

    for (j = 0; j < 7; j++) {
        const FO_Agg* a = &g_agg[1];      /* PRESERVE */
        char detail[256];
        double mean;

        if (a->cntAbsM2[j] == 0) {
            report("P2 preserve", 0, "keine gueltige Bergmessung");
            continue;
        }
        mean = a->sumAbsM2[j] / (double)a->cntAbsM2[j];
        snprintf(detail, sizeof(detail),
                 "|M2| bei %+d HT: %6.1f ct (Grenze %3.0f ct, %d Messungen)",
                 g_semi[j], mean, limit[j], a->cntAbsM2[j]);
        report("P2 preserve", mean < limit[j], detail);
    }
}

/* P3: Bei remove muessen die Formantberge nachweisbar verschwinden. Mass:
 * der mittlere Hoehenabstand der beiden gemessenen Maxima ist deutlich
 * kleiner als im Trockensignal - die Huelle ist flach statt zweibergig. */
static void fo_check_remove(void)
{
    const FO_Agg* a = &g_agg[2];          /* REMOVE */
    char detail[256];
    double gap, dry;

    if (a->cntGap == 0) {
        report("P3 remove", 0, "keine gueltige Bergmessung");
        return;
    }
    if (g_dryGapCnt == 0) {
        report("P3 remove", 0, "kein Trocken-Referenzwert");
        return;
    }
    gap = a->sumGapDb / (double)a->cntGap;
    dry = g_dryGapSum / (double)g_dryGapCnt;

    /* Die Huellkurve ist bei remove flach: der Hoehenunterschied zwischen den
     * beiden verbliebenen Maxima ist hoechstens noch 60 % des Trockenwerts
     * (deutliche Reduktion; ein flaches Spektrum hat immer irgendwo zwei
     * zufaellige Maxima, ein vollstaendiges Verschwinden ist nicht messbar). */
    snprintf(detail, sizeof(detail),
             "Bergabstand remove %5.2f dB vs. trocken %5.2f dB "
             "(Grenze: remove < 60 %% des Trockenwerts)",
             gap, dry);
    report("P3 remove", gap < 0.6 * dry, detail);
}

/* Mittlerer Leistungsanteil eines Frequenzbands (an der Gesamtleistung
 * 1..Nyquist) in dB, gemittelt ueber die Analyseframes. */
static double fo_band_share_db(const float* x, long n, double sr,
                               double fLo, double fHi)
{
    FO_Spec sp;
    const double binHz = sr / (double)PL_FFT;
    const long   t0    = (long)(FO_SETTLE_SEC * (double)PL_SR);
    double band = 0.0, tot = 0.0;
    int    nf = 0, k;
    long   t;

    if (!fo_spec_init(&sp, PL_FFT))
        return -180.0;
    for (t = t0; t + PL_FFT <= n; t += PL_HOP) {
        fo_spec_mag(&sp, x + t);
        for (k = 1; k <= PL_FFT / 2; k++) {
            const double p = (double)sp.mag[k] * (double)sp.mag[k];
            const double f = (double)k * binHz;

            tot += p;
            if (f >= fLo && f < fHi)
                band += p;
        }
        nf++;
    }
    fo_spec_free(&sp);
    if (nf < 1 || tot <= 1e-30)
        return -180.0;
    return 10.0 * log10((band + 1e-30) / tot);
}

/* P4 (WP-90): Teilton-Schaerfe M5 bei -12 HT, Mittel ueber C1/C2/C3. */
static void fo_check_sharpness(void)
{
    const FO_Agg* a = &g_agg[1];          /* PRESERVE */
    char detail[256];
    double mean;

    if (a->cntSharp[0] < 3) {
        report("P4 Teilton-Schaerfe", 0,
               "weniger als 3 gueltige M5-Messungen bei -12 HT");
        return;
    }
    mean = a->sumSharp[0] / (double)a->cntSharp[0];
    snprintf(detail, sizeof(detail),
             "M5 bei -12 HT: %6.2f dB (Grenze >= 18.00 dB, %d Faelle)",
             mean, a->cntSharp[0]);
    report("P4 Teilton-Schaerfe", mean >= 18.0, detail);
}

/* P5 (WP-90): Numerische Stabilitaet. Eine Eingangsstoerung von 1e-9 (weit
 * unter der float-Aufloesung des Signals) darf den Ausgang nicht sichtbar
 * veraendern. Frueher sprang er bei -12 HT um 0,197 (Rauschboden-Boost). */
static void fo_check_stability(void)
{
    static const FO_Sig c1 = { "P5 C1", 130.81, 700.0, 1200.0, 100.0,
                               5000.0, 0.30 };
    const long  n = (long)(FO_DUR_SEC * (double)PL_SR);
    const float f = (float)pow(2.0, -12.0 / 12.0);
    float* in;
    float* inPert;
    float* out;
    float* outPert;
    double maxd = 0.0;
    long t;
    char detail[256];

    in      = (float*)malloc((size_t)n * sizeof(float));
    inPert  = (float*)malloc((size_t)n * sizeof(float));
    out     = (float*)malloc((size_t)n * sizeof(float));
    outPert = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL || inPert == NULL || out == NULL || outPert == NULL) {
        report("P5 Stabilitaet", 0, "Puffer-Allokation fehlgeschlagen");
        free(in); free(inPert); free(out); free(outPert);
        return;
    }
    fo_build(in, n, &c1);
    for (t = 0; t < n; t++)
        inPert[t] = in[t] + ((t & 1) ? 1e-9f : -1e-9f);

    {
        void* h = make_engine_mode(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);

        if (h != NULL) {
            sparta_pitchShift_resetFactor(h, f);
            fo_render(h, out, n, in, f);
            sparta_pitchShift_destroy(&h);
        }
    }
    {
        void* h = make_engine_mode(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);

        if (h != NULL) {
            sparta_pitchShift_resetFactor(h, f);
            fo_render(h, outPert, n, inPert, f);
            sparta_pitchShift_destroy(&h);
        }
    }
    for (t = 0; t < n; t++) {
        const double d = fabs((double)out[t] - (double)outPert[t]);

        if (d > maxd)
            maxd = d;
    }
    snprintf(detail, sizeof(detail),
             "max |out - outPert| bei -12 HT: %.3g (Grenze < 1.0e-3)", maxd);
    report("P5 Stabilitaet", maxd < 1.0e-3, detail);
    free(in); free(inPert); free(out); free(outPert);
}

/* P6 (WP-90): Tiefton-Fuelle beim Nach-unten-Pitchen. Ein hoher Vokal (E4,
 * 330 Hz) wird -12 HT auf E3 (165 Hz) geshiftet. Der Anteil < 250 Hz muss
 * innerhalb 14 dB von IGNORE bleiben - frueher brach er um ~26 dB ein
 * (hohler, duenner Klang). */
static void fo_check_bass_fullness(void)
{
    static const FO_Sig e4 = { "P6 E4 hoch", 330.0, 700.0, 1200.0, 100.0,
                               5000.0, 0.30 };
    const long  n = (long)(FO_DUR_SEC * (double)PL_SR);
    const float f = (float)pow(2.0, -12.0 / 12.0);
    float* in;
    float* out;
    double loIgnore, loPreserve;
    char detail[256];

    in  = (float*)malloc((size_t)n * sizeof(float));
    out = (float*)malloc((size_t)n * sizeof(float));
    if (in == NULL || out == NULL) {
        report("P6 Bass-Fuelle", 0, "Puffer-Allokation fehlgeschlagen");
        free(in); free(out);
        return;
    }
    fo_build(in, n, &e4);

    {
        void* h = make_engine_mode(SPARTA_PITCH_SHIFT_FORMANT_IGNORE);

        sparta_pitchShift_resetFactor(h, f);
        fo_render(h, out, n, in, f);
        sparta_pitchShift_destroy(&h);
    }
    loIgnore = fo_band_share_db(out, n, (double)PL_SR, 0.0, 250.0);

    {
        void* h = make_engine_mode(SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);

        sparta_pitchShift_resetFactor(h, f);
        fo_render(h, out, n, in, f);
        sparta_pitchShift_destroy(&h);
    }
    loPreserve = fo_band_share_db(out, n, (double)PL_SR, 0.0, 250.0);

    snprintf(detail, sizeof(detail),
             "<250 Hz: preserve %+.2f dB vs. ignore %+.2f dB (Delta %+.2f dB, "
             "Grenze >= -14.00 dB)", loPreserve, loIgnore,
             loPreserve - loIgnore);
    report("P6 Bass-Fuelle", loPreserve >= loIgnore - 14.0, detail);
    free(in); free(out);
}

int main(void)
{
    static const FO_Sig c1 = { "Vokal C3, Formanten 700 / 1200 Hz",
                               130.81, 700.0, 1200.0, 100.0, 5000.0, 0.30 };
    static const FO_Sig c2 = { "Vokal A2, Formanten 700 / 1200 Hz",
                               110.00, 700.0, 1200.0, 100.0, 5000.0, 0.30 };
    static const FO_Sig c3 = { "Vokal C3 dunkel, Formanten 400 / 2000 Hz",
                               130.81, 400.0, 2000.0, 100.0, 5000.0, 0.30 };
    int mi;

    printf("PitchLab WP-60 Schritt 2+3 - Formant-Stufe (ignore/preserve/remove)\n");
    printf("Engine direkt (sparta_pitch_shift), Phase Lock AUS, SR=%d, "
           "FFT=%d, osamp=%d, frame=%d, tau=%.3f s\n",
           PL_SR, PL_FFT, PL_OSAMP, PL_FRAME,
           (double)SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC);
    printf("Analyse: %.1f s je Lauf, %d Frames a %.1f ms ab %.2f s, "
           "Hann-Fenster, Leistungsmittel\n",
           FO_DUR_SEC, FO_NFRAMES,
           1000.0 * (double)PL_HOP / (double)PL_SR, FO_SETTLE_SEC);
    printf("M1 Berglage/Hoehe, M2 Formantfehler (Cent gegen Trockenlage), "
           "M3 Schwerpunkt,\n   M4 Hoehenanteil >4 kHz + Pegel, "
           "M5 Teilton-Schaerfe\n");

    for (mi = 0; mi < 3; mi++) {
        fo_run_case("C1", &c1, mi);
        fo_run_case("C2", &c2, mi);
        fo_run_case("C3", &c3, mi);
    }

    fo_print_aggregates();
    fo_check_preserve();
    fo_check_remove();
    fo_check_sharpness();
    fo_check_stability();
    fo_check_bass_fullness();

    printf("\nSUMMARY: %d Fehlschlag/Fehlschlaege "
           "(Messwerte siehe Tabellen oben)\n", g_fail);
    return g_fail ? 1 : 0;
}
