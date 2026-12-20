/*
 * PitchLab - WP-60: Formant-Stufe (Spektralhuellkurve per Cepstrum)
 *
 * Siehe pl_formant.h fuer Verfahren und Begruendung der Konstanten.
 *
 * Reines C11. create()/prepare() allokieren; estimate()/envelope_at() sind
 * allokations-, sperr- und logfrei und deterministisch.
 */

#include "pl_formant.h"

#include "pl_fft.h"
#include "pl_simd_math.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Logarithmus-Grenzen: verhindern, dass exp() im Audio-Pfad ueberlaeuft.
 * log(1e-12) bzw. log(1e12) - beide Werte sind mit den Konstanten aus dem
 * Header konsistent und werden hier in Float ausgerechnet, nicht hart
 * eingetragen (der Compiler faltet sie). */
#define PL_FORMANT_LOG_MIN ( -27.631021115928547f )  /* log(1e-12) */
#define PL_FORMANT_LOG_MAX (  27.631021115928547f )  /* log(1e12)  */

struct PL_Formant {
    int          fftSize;      /* volle Laenge N */
    int          nChannels;
    int          lifterLen;    /* effektive Lifter-Grenze in Samples */
    int          peakWin;      /* effektive halbe Max-Filter-Breite in Bins */
    float        sampleRate;   /* Abtastrate fuer Zeit-/Frequenzskalierung */
    float        f0Hz;         /* WP-90b: erkannter Grundton (0 = feste Geometrie) */
    int          mode;         /* PL_FORMANT_* */
    void*        hRfft;        /* WP-85: reeller FFT-Plan der Laenge N */

    float*         tdBuf;      /* N Werte: Cepstrum (rueck) / Zeitbereich (hin) */
    float_complex* fdBuf;      /* N/2+1 Werte: logBetrag bzw. logHuelle */
    float**        env;        /* je Kanal N/2+1 Werte, lineare Magnitude */
    float**        peakEnv;    /* je Kanal N/2+1 Werte, Max-Filter der Betraege */
    float          envScale[PL_MAX_CHANNELS]; /* Maximum der Huelle je Kanal */
    float*         lifterW;    /* Gewichte 0..n2 (Cosinus-Flanke) */
    float*         logBuf;     /* WP-88a: N/2+1 Log-/Exp-Zwischenpuffer */
    int*           maxDeque;   /* WP-90b: n2+1 Indizes fuer O(N)-Max-Filter */
};

/* ------------------------------------------------------------------ */
/*                          Puffer-Verwaltung                         */
/* ------------------------------------------------------------------ */

/* Gibt alle Puffer frei (idempotent). Nur Nicht-Audio-Thread. */
static void pl_formant_free_buffers(PL_Formant* f)
{
    int ch;

    if (f == NULL)
        return;
    if (f->hRfft != NULL)
        pl_rfft_destroy(&f->hRfft);
    free(f->tdBuf);
    free(f->fdBuf);
    free(f->lifterW);
    free(f->logBuf);
    free(f->maxDeque);
    f->tdBuf = NULL;
    f->fdBuf = NULL;
    f->lifterW = NULL;
    f->logBuf = NULL;
    f->maxDeque = NULL;
    if (f->env != NULL) {
        for (ch = 0; ch < f->nChannels; ch++)
            free(f->env[ch]);
        free(f->env);
        f->env = NULL;
    }
    if (f->peakEnv != NULL) {
        for (ch = 0; ch < f->nChannels; ch++)
            free(f->peakEnv[ch]);
        free(f->peakEnv);
        f->peakEnv = NULL;
    }
    f->nChannels = 0;
    f->fftSize = 0;
    f->lifterLen = 0;
}

/* Lifter-Gewicht fuer Quefrenz k (0..lifterLen). Rechteck bis zur halben
 * Grenze, danach halbe Cosinus-Flanke auf 0. Grund: ein harter Abschnitt
 * erzeugt im Spektrum Ripples (Gibbs), die als Welligkeit der Huelle
 * sichtbar werden; die Flanke kostet ein paar Samples Aufloesung und
 * liefert eine glatte Kurve. Deterministisch, keine Tabelle. */
static float pl_formant_lifter_weight(int k, int lifterLen)
{
    const int   half = lifterLen / 2;
    const float pi   = 3.14159265358979323846f;

    if (k <= half)
        return 1.0f;
    if (k >= lifterLen)
        return 0.0f;
    /* 0.5 * (1 + cos(pi * (k-half) / (lifterLen-half))) */
    return 0.5f + 0.5f * cosf(pi * (float)(k - half)
                                  / (float)(lifterLen - half));
}

/* Berechnet lifterLen, peakWin und lifterW[0..lifterLen] aus fftSize,
 * sampleRate und (WP-90b) dem erkannten Grundton f0Hz. Allokationsfrei
 * (lifterW ist auf n2+1 vorallokiert).
 *
 * forceWeights = 1: lifterW immer neu berechnen (prepare/sample-rate).
 * forceWeights = 0: nur wenn sich lifterLen aendert - das ist der O(1)-Pfad
 * von pl_formant_set_f0() bei unveraenderter Geometrie. peakWin wird immer
 * aktualisiert (reiner Skalar, keine Schleife). */
static void pl_formant_update_geometry(PL_Formant* f, int forceWeights)
{
    int n2, maxLifter, maxPeakWin, k;
    int newLifterLen;
    float sr;
    float lifterSec;
    float peakHz;

    if (f == NULL || f->fftSize < 8)
        return;

    n2 = f->fftSize / 2;
    sr = f->sampleRate;
    if (!isfinite(sr) || !(sr > 0.0f))
        sr = PL_FORMANT_DEFAULT_SR;
    f->sampleRate = sr;

    /* WP-90b: feste Geometrie als Ausgangspunkt. Nur ein gueltiger,
     * positiver Grundton darf Lifter und Max-Filter verkuerzen/verbreitern. */
    lifterSec = PL_FORMANT_LIFTER_TIME_SEC;
    peakHz    = PL_FORMANT_PEAK_WIN_HZ;
    if (isfinite(f->f0Hz) && f->f0Hz > 0.0f) {
        const float adaptLifter = PL_FORMANT_ADAPT_LIFTER_PERIOD / f->f0Hz;
        const float adaptPeak   = PL_FORMANT_ADAPT_PEAK_RATIO * f->f0Hz;

        if (adaptLifter < lifterSec)
            lifterSec = adaptLifter;
        if (lifterSec < PL_FORMANT_ADAPT_LIFTER_MIN_SEC)
            lifterSec = PL_FORMANT_ADAPT_LIFTER_MIN_SEC;
        if (adaptPeak > peakHz)
            peakHz = adaptPeak;
        if (peakHz > PL_FORMANT_ADAPT_PEAK_MAX_HZ)
            peakHz = PL_FORMANT_ADAPT_PEAK_MAX_HZ;
    }

    newLifterLen = (int)lroundf(sr * lifterSec);
    maxLifter = f->fftSize / PL_FORMANT_LIFTER_MAX_DIV;
    if (maxLifter > n2)
        maxLifter = n2;
    if (newLifterLen > maxLifter)
        newLifterLen = maxLifter;
    if (newLifterLen < PL_FORMANT_LIFTER_MIN && PL_FORMANT_LIFTER_MIN <= maxLifter)
        newLifterLen = PL_FORMANT_LIFTER_MIN;
    if (newLifterLen < 1)
        newLifterLen = 1;

    f->peakWin = (int)lroundf(peakHz * (float)f->fftSize / sr);
    maxPeakWin = f->fftSize / 16;
    if (maxPeakWin < 1)
        maxPeakWin = 1;
    if (f->peakWin < 1)
        f->peakWin = 1;
    if (f->peakWin > maxPeakWin)
        f->peakWin = maxPeakWin;

    if (forceWeights || newLifterLen != f->lifterLen) {
        f->lifterLen = newLifterLen;
        if (f->lifterW != NULL) {
            for (k = 0; k <= f->lifterLen; k++)
                f->lifterW[k] = pl_formant_lifter_weight(k, f->lifterLen);
        }
    }
}

int pl_formant_prepare(PL_Formant* f, int fftSize, int channels)
{
    int ch, n2;

    if (f == NULL)
        return 0;
    pl_formant_free_buffers(f);

    if (fftSize < 8 || channels < 1 || channels > PL_MAX_CHANNELS)
        return 0;

    f->fftSize = fftSize;
    f->nChannels = channels;
    n2 = fftSize / 2;
    if (!isfinite(f->sampleRate) || !(f->sampleRate > 0.0f))
        f->sampleRate = PL_FORMANT_DEFAULT_SR;

    /* WP-85: reelle FFT statt zwei voller komplexer FFTs. Das Log-Spektrum
     * ist reell und gerade; pl_rfft_backward liefert direkt das reelle
     * Cepstrum, pl_rfft_forward die reelle log-Huelle. Die 1/N-Skalierung der
     * Ruecktransformation ist identisch zu pl_fft_backward (siehe pl_fft.c),
     * daher bleibt die Huelle numerisch gleich. */
    if (!pl_rfft_create(&f->hRfft, fftSize))
        goto fail;

    f->tdBuf = (float*)malloc((size_t)fftSize * sizeof(float));
    f->fdBuf = (float_complex*)malloc((size_t)(fftSize / 2 + 1)
                                      * sizeof(float_complex));
    /* Volle Obergrenze n2+1 vorallokieren, damit pl_formant_set_sample_rate()
     * spaeter ohne Allokation auskommt. */
    f->lifterW = (float*)malloc((size_t)(n2 + 1) * sizeof(float));
    f->logBuf = (float*)malloc((size_t)(n2 + 1) * sizeof(float));
    /* WP-90b: Indexpuffer fuer den O(N)-Maximum-Filter, einmalig n2+1. */
    f->maxDeque = (int*)malloc((size_t)(n2 + 1) * sizeof(int));
    f->env = (float**)calloc((size_t)channels, sizeof(float*));
    f->peakEnv = (float**)calloc((size_t)channels, sizeof(float*));
    if (f->tdBuf == NULL || f->fdBuf == NULL || f->lifterW == NULL
        || f->logBuf == NULL || f->maxDeque == NULL
        || f->env == NULL || f->peakEnv == NULL)
        goto fail;

    for (ch = 0; ch < channels; ch++) {
        f->env[ch] = (float*)malloc((size_t)(n2 + 1) * sizeof(float));
        f->peakEnv[ch] = (float*)malloc((size_t)(n2 + 1) * sizeof(float));
        if (f->env[ch] == NULL || f->peakEnv[ch] == NULL)
            goto fail;
    }

    pl_formant_update_geometry(f, 1);
    pl_formant_reset(f);
    return 1;

fail:
    pl_formant_free_buffers(f);
    return 0;
}

PL_Formant* pl_formant_create(int fftSize, int channels)
{
    PL_Formant* f = (PL_Formant*)calloc(1, sizeof(PL_Formant));

    if (f == NULL)
        return NULL;
    f->mode = PL_FORMANT_DEFAULT;
    f->sampleRate = PL_FORMANT_DEFAULT_SR;
    if (!pl_formant_prepare(f, fftSize, channels)) {
        free(f);
        return NULL;
    }
    f->mode = PL_FORMANT_DEFAULT;
    return f;
}

void pl_formant_destroy(PL_Formant** f)
{
    if (f == NULL || *f == NULL)
        return;
    pl_formant_free_buffers(*f);
    free(*f);
    *f = NULL;
}

void pl_formant_reset(PL_Formant* f)
{
    int ch, k, n2;

    if (f == NULL || f->env == NULL)
        return;
    /* WP-90b: Ein Reset stellt die feste Geometrie wieder her; die naechste
     * aktive Analyse ruft pl_formant_set_f0() erneut mit dem aktuellen f0. */
    f->f0Hz = 0.0f;
    pl_formant_update_geometry(f, 0);
    n2 = f->fftSize / 2;
    for (ch = 0; ch < f->nChannels; ch++) {
        for (k = 0; k <= n2; k++) {
            f->env[ch][k] = 1.0f;
            if (f->peakEnv != NULL && f->peakEnv[ch] != NULL)
                f->peakEnv[ch][k] = 1.0f;
        }
        f->envScale[ch] = 1.0f;
    }
}

void pl_formant_set_mode(PL_Formant* f, int mode)
{
    if (f == NULL)
        return;
    if (mode < PL_FORMANT_IGNORE)
        mode = PL_FORMANT_IGNORE;
    if (mode > PL_FORMANT_MODE_MAX)
        mode = PL_FORMANT_MODE_MAX;
    f->mode = mode;
}

int pl_formant_get_mode(const PL_Formant* f)
{
    return (f != NULL) ? f->mode : PL_FORMANT_DEFAULT;
}

void pl_formant_set_sample_rate(PL_Formant* f, float sampleRate)
{
    if (f == NULL)
        return;
    f->sampleRate = (isfinite(sampleRate) && sampleRate > 0.0f)
                  ? sampleRate : PL_FORMANT_DEFAULT_SR;
    pl_formant_update_geometry(f, 1);
}

void pl_formant_set_f0(PL_Formant* f, float f0Hz)
{
    float clean;

    if (f == NULL)
        return;
    clean = (isfinite(f0Hz) && f0Hz > 0.0f) ? f0Hz : 0.0f;
    /* O(1)-Schnellpfad: unveraenderter Grundton -> keine Neuberechnung. */
    if (clean == f->f0Hz)
        return;
    f->f0Hz = clean;
    pl_formant_update_geometry(f, 0);
}

float pl_formant_get_f0(const PL_Formant* f)
{
    return (f != NULL) ? f->f0Hz : 0.0f;
}

int pl_formant_lifter_len(const PL_Formant* f)
{
    return (f != NULL) ? f->lifterLen : 0;
}

int pl_formant_peak_win(const PL_Formant* f)
{
    return (f != NULL) ? f->peakWin : 0;
}

int pl_formant_fft_size(const PL_Formant* f)
{
    return (f != NULL) ? f->fftSize : 0;
}

int pl_formant_channels(const PL_Formant* f)
{
    return (f != NULL) ? f->nChannels : 0;
}

/* ------------------------------------------------------------------ */
/*                        Huellkurven-Schaetzung                       */
/* ------------------------------------------------------------------ */

/* WP-90b: Alle Werte <= 0 sowie NaN werden als 0,0 behandelt. Das entspricht
 * exakt dem Startwert 0,0 des naiven Max-Filters (auch dort gewinnt kein
 * negativer oder NaN-Wert gegen 0,0). */
static inline float pl_formant_clean_mag(float x)
{
    return (x > 0.0f) ? x : 0.0f;
}

void pl_formant_estimate(PL_Formant* f, int ch, const float* mag)
{
    float_complex* fd;
    float* td;
    float* env;
    float envMax, floorVal, logFloor, magMax;
    int N, n2, k;

    if (f == NULL || mag == NULL || f->env == NULL
        || f->tdBuf == NULL || f->fdBuf == NULL)
        return;
    if (ch < 0 || ch >= f->nChannels)
        return;

    N   = f->fftSize;
    n2  = N / 2;
    fd  = f->fdBuf;
    td  = f->tdBuf;
    env = f->env[ch];

    /* Relativer Logarithmus-Boden (-80 dB unter dem Framemaximum). Siehe
     * PL_FORMANT_LOG_FLOOR_REL: ohne ihn dominieren die extremen Kerben
     * zwischen den Teiltonen das Cepstrum und verzerren die Huelle. */
    magMax = 0.0f;
    for (k = 0; k <= n2; k++) {
        if (mag[k] > magMax)
            magMax = mag[k];
    }
    logFloor = magMax * PL_FORMANT_LOG_FLOOR_REL;
    if (!(logFloor > PL_FORMANT_ENV_MIN))
        logFloor = PL_FORMANT_ENV_MIN;

    /* 1a. SPITZEN-HUELLKURVE (Max-Filter ueber +-peakWin Bins):
     * Ein Teilton-Gemisch hat zwischen den Teiltonen Luecken von 60 dB und
     * mehr. Der Cepstrum-Lifter mittelt im LOG-Bereich; dort dominieren die
     * vielen leisen Zwischenbins und ziehen die geschaetzte Huelle nach unten
     * (der Berg wandert nach unten und wird breit). Die Huelle soll aber die
     * SPITZEN der Teiltonen verbinden, nicht die Luecken. Das Max-Filter
     * ersetzt jeden Bin durch das Maximum seiner Nachbarschaft und fuellt
     * damit genau diese Luecken. Die Breite +-70,3 Hz (+-6 Bins bei
     * 4096/48 kHz) skaliert mit FFT-Groesse und Abtastrate; die
     * anschliessende Cepstrum-Glaettung ebnet die Treppen wieder ein.
     * Reiner Lesezugriff auf mag, geschrieben wird env[ch] (dort steht noch
     * nichts Gueltiges). */
    {
        const int W = (f->peakWin >= 1) ? f->peakWin : 1;
        int* const dq = f->maxDeque;

        if (dq != NULL) {
            /* WP-90b: O(N)-Maximum-Filter mit monoton fallender Deque.
             * Jeder Index wird hoechstens einmal eingefuegt und entfernt,
             * also <= 2*(n2+1) Vergleiche unabhaengig von W. Puffer ist
             * vorallokiert (n2+1), keine Allokation im Audio-Pfad. */
            int head = 0;
            int tail = 0;
            int r;
            const int initHi = (W < n2) ? W : n2;

            for (r = 0; r <= initHi; r++) {
                const float vr = pl_formant_clean_mag(mag[r]);

                while (head < tail
                       && pl_formant_clean_mag(mag[dq[tail - 1]]) <= vr)
                    tail--;
                dq[tail++] = r;
            }
            for (k = 0; k <= n2; k++) {
                const int hi = k + W;
                const int lo = k - W;
                float mx;

                if (k > 0 && hi <= n2) {
                    const float vhi = pl_formant_clean_mag(mag[hi]);

                    while (head < tail
                           && pl_formant_clean_mag(mag[dq[tail - 1]]) <= vhi)
                        tail--;
                    dq[tail++] = hi;
                }
                while (head < tail && dq[head] < lo)
                    head++;
                mx = (head < tail)
                   ? pl_formant_clean_mag(mag[dq[head]]) : 0.0f;
                env[k] = mx;
                /* Dieselbe Spitzen-Huellkurve fuer die lokale Begrenzung der
                 * Begradigung aufbewahren (siehe pl_formant_peak_envelope). */
                if (f->peakEnv != NULL && f->peakEnv[ch] != NULL)
                    f->peakEnv[ch][k] = mx;
            }
        } else {
            /* Sicherheits-Fallback (prepare() liefert immer einen Puffer). */
            for (k = 0; k <= n2; k++) {
                int j;
                int lo = k - W;
                int hi = k + W;
                float mx = 0.0f;

                if (lo < 0)
                    lo = 0;
                if (hi > n2)
                    hi = n2;
                for (j = lo; j <= hi; j++) {
                    if (mag[j] > mx)
                        mx = mag[j];
                }
                env[k] = mx;
                if (f->peakEnv != NULL && f->peakEnv[ch] != NULL)
                    f->peakEnv[ch][k] = mx;
            }
        }
    }

    /* 1. Logarithmierter Betrag als reelles Spektrum (nur 0..N/2). Die reelle
     *    Ruecktransformation ergibt ein reelles, gerades Cepstrum.
     *
     *    WP-88a: Die relative Log-Untergrenze (logFloor, -80 dB unter dem
     *    Framemaximum) wird zuerst in env[] angewandt. Danach erledigt der
     *    SIMD-Kern Neigungs-Multiplikation, logf und Clamp in einem Batch.
     *    env[] wird im Schritt 5 ohnehin ueberschrieben, die Vorbelegung
     *    veraendert das Ergebnis also nicht.
     *
     *    PRE-EMPHASIS (+6 dB/Oktave): Stimmsignale fallen mit rund 1/f ab.
     *    Diese Neigung als Teil der Huelle zu schaetzen zieht den Berg nach
     *    unten (der Lifter erfasst von der langsam verlaufenden 1/f-Kurve nur
     *    einen Teil). Deshalb wird die Neigung VOR dem Logarithmieren
     *    herausgerechnet (Multiplikation mit der Frequenz, hier dem
     *    Bin-Index) und nach der Schaetzung wieder angewandt (Division). */
    for (k = 0; k <= n2; k++) {
        if (!(env[k] > logFloor))
            env[k] = logFloor;
    }
    pl_simd_formant_log_slope(env, n2 + 1, PL_FORMANT_LOG_MIN,
                              PL_FORMANT_LOG_MAX, f->logBuf);
    for (k = 0; k <= n2; k++)
        fd[k] = cmplxf(f->logBuf[k], 0.0f);

    /* Bin 0 traegt keine Formantinformation, ist im Log-Spektrum aber ein
     * riesiger Sprung: ein Audiosignal hat bei DC praktisch keine Energie
     * (Wert nahe der Untergrenze), waehrend die Nachbarbins bereits Signal
     * zeigen. Dieser Sprung hat breitbandige Cepstrum-Energie, die sich bis in
     * die niedrigen Quefrenzen legt und die Huellkurve im Tieftonbereich
     * anhebt - der geschaetzte Berg wandert dadurch nach unten. Bin 0 wird
     * deshalb auf den Wert von Bin 1 gesetzt; dort gibt es nichts zu bewahren. */
    if (n2 >= 1)
        fd[0] = fd[1];

    /* 2. Reelle Ruecktransformation -> reelles Cepstrum (Adapter skaliert 1/N,
     *    exakt wie pl_fft_backward; siehe pl_fft.c). */
    pl_rfft_backward(f->hRfft, fd, td);

    /* 3. Lifter: nur niedrige Quefrenzen behalten, mit weicher Flanke.
     *    Symmetrisch fuer +/-q, sonst wird die Vorwaertstransformation
     *    unsymmetrisch und die Huelle wellig. */
    for (k = 1; k <= f->lifterLen; k++) {
        const float w = f->lifterW[k];

        td[k]     *= w;
        td[N - k] *= w;
    }
    for (k = f->lifterLen + 1; k < N - f->lifterLen; k++)
        td[k] = 0.0f;

    /* 4. Reelle Vorwaertstransformation -> logarithmierte Huelle je Bin. */
    pl_rfft_forward(f->hRfft, td, fd);

    /* 5. exp -> lineare Magnitude. Der Realteil traegt die Huelle (der
     *    Imaginaerteil ist bei symmetrischem Cepstrum rund null); NaN/Inf
     *    werden auf die Untergrenze gelegt, damit der Bin nie vergiftet. */
    /* WP-88a: Realteil in den Zwischenpuffer, dann exp + Neigungs-Ruecknahme
     * und das Maximum in einem SIMD-Batch. */
    for (k = 0; k <= n2; k++)
        f->logBuf[k] = crealf(fd[k]);
    envMax = pl_simd_formant_exp_unslope(f->logBuf, n2 + 1, PL_FORMANT_LOG_MIN,
                                         PL_FORMANT_LOG_MAX, PL_FORMANT_ENV_MIN,
                                         env);
    /* Bin 0 traegt den Gleichanteil und ist fuer die Formantlage ohne
     * Bedeutung; er wird auf Bin 1 gesetzt, damit die Huelle am Rand stetig
     * beginnt (kein Sprung bei der Interpolation). */
    if (n2 >= 1)
        env[0] = env[1];

    /* 5b. HUELLKURVE AN DEN GEMESSENEN TEILTON-SPITZEN NACHZIEHEN.
     *
     * Die Cepstrum-Schaetzung mittelt im Log-Bereich. Dadurch liegt sie an
     * den Flanken eines Berges systematisch zu hoch und in den Taelern zu
     * tief ("verbreitert"). Beim PRESERVE teilt die Engine den Betrag durch
     * diese Huelle und wendet sie am Zielbin wieder an; ein Fehler an der
     * Quellflanke verschiebt dann den Berg im Ausgang.
     *
     * Korrektur: An jedem lokalen Betragsmaximum (Teilton) wird das
     * Verhaeltnis Betrag/Huelle bestimmt und ueber die Bin-Achse linear
     * zwischen den Maxima interpoliert. Damit trifft die Huelle an den
     * Teiltonen exakt den Betrag; die Begradigung wird dort 1. Das ist die
     * frequenzabhaengige Form der in WP-60 vorgesehenen Spitzen-Korrektur
     * (ein Skalar je Frame wuerde sich beim PRESERVE herauskuerzen und
     * nichts bewirken, weil er Quelle und Ziel gleich skaliert).
     *
     * Rein lesend/schreibend auf bereits vorhandenen Puffern, O(N). */
#if PL_FORMANT_ANCHOR_ENABLE
    {
        const float peakThr = magMax * PL_FORMANT_PEAK_ANCHOR_REL;
        float prevR = 1.0f;
        int   prevB = -1;

        for (k = 2; k < n2 - 1; k++) {
            float r;

            if (!(mag[k] > mag[k - 1] && mag[k] >= mag[k + 1]))
                continue;
            if (!(mag[k] > mag[k - 2] && mag[k] >= mag[k + 2]))
                continue;
            if (!(mag[k] > peakThr) || !(env[k] > PL_FORMANT_ENV_MIN))
                continue;

            r = mag[k] / env[k];
            if (r < PL_FORMANT_ANCHOR_MIN_RATIO)
                r = PL_FORMANT_ANCHOR_MIN_RATIO;
            if (r > PL_FORMANT_ANCHOR_MAX_RATIO)
                r = PL_FORMANT_ANCHOR_MAX_RATIO;

            if (prevB < 0) {
                int j;

                for (j = 0; j <= k; j++)
                    env[j] *= r;
            } else {
                int j;

                for (j = prevB + 1; j <= k; j++) {
                    const float t = (float)(j - prevB)
                                  / (float)(k - prevB);

                    env[j] *= prevR * (1.0f - t) + r * t;
                }
            }
            prevB = k;
            prevR = r;
        }
        if (prevB >= 0) {
            int j;

            for (j = prevB + 1; j <= n2; j++)
                env[j] *= prevR;
        }

        /* Bezugspegel nach der Korrektur neu bestimmen. */
        envMax = 0.0f;
        for (k = 0; k <= n2; k++) {
            if (env[k] > envMax)
                envMax = env[k];
        }
    }
#endif /* PL_FORMANT_ANCHOR_ENABLE */

    /* 6. Boden relativ zur Huellspitze (-60 dB). Der Wert wird sowohl beim
     *    Begradigen als auch beim Wiederanwenden benutzt; dadurch heben sich
     *    Division und Multiplikation im Rauschboden wieder auf. */
    floorVal = envMax * PL_FORMANT_ENV_FLOOR_REL;
    if (!(floorVal > PL_FORMANT_ENV_MIN))
        floorVal = PL_FORMANT_ENV_MIN;
    for (k = 0; k <= n2; k++) {
        if (!(env[k] > floorVal))
            env[k] = floorVal;
    }

    /* Bezugspegel merken (Maximum der Huelle). Die Engine benutzt ihn, um die
     * Begradigung (Betrag / Huelle) pegelneutral zu machen - siehe
     * pl_formant_envelope_scale(). */
    f->envScale[ch] = envMax;
}

const float* pl_formant_envelope(const PL_Formant* f, int ch)
{
    if (f == NULL || f->env == NULL || ch < 0 || ch >= f->nChannels)
        return NULL;
    return f->env[ch];
}

const float* pl_formant_peak_envelope(const PL_Formant* f, int ch)
{
    if (f == NULL || f->peakEnv == NULL || ch < 0 || ch >= f->nChannels)
        return NULL;
    return f->peakEnv[ch];
}

float pl_formant_envelope_scale(const PL_Formant* f, int ch)
{
    if (f == NULL || ch < 0 || ch >= f->nChannels)
        return 1.0f;
    if (!(f->envScale[ch] > 0.0f))
        return 1.0f;
    return f->envScale[ch];
}

float pl_formant_envelope_at(const PL_Formant* f, int ch, float binPos)
{
    const float* e;
    int i0, n2;
    float frac;

    if (f == NULL || f->env == NULL || ch < 0 || ch >= f->nChannels)
        return 1.0f;
    e  = f->env[ch];
    n2 = f->fftSize / 2;

    if (!(binPos > 0.0f))
        return e[0];
    if (binPos >= (float)n2)
        return e[n2];

    i0 = (int)binPos;
    if (i0 < 0)
        i0 = 0;
    if (i0 > n2)
        i0 = n2;
    frac = binPos - (float)i0;
    if (!(frac > 0.0f))
        return e[i0];
    return e[i0] * (1.0f - frac) + e[i0 + 1] * frac;
}
