/*
 * PitchLab - WP-61: LPC-Zerlegung in Anregung und Klangkoerper.
 *
 * Details und Begruendung stehen im Dateikopf von pl_lpc.h.
 *
 * Rechenweg je Block:
 *   1. Eingang in einen Ring schreiben (Analysefenster der letzten 1024 Samples).
 *   2. Alle 128 Samples: Hamming-Fenster -> Autokorrelation -> Levinson-Durbin.
 *      Ergebnis A(z) = 1 - sum(a[k] z^-k) beschreibt die Formanten.
 *   3. Inverse Filterung (FIR) mit zwischen den Updates interpolierten
 *      Koeffizienten -> Residuum.
 *   4. Forward-Filterung (IIR) mit dem Koeffizientensatz, der zur Ausgabezeit
 *      passt (Analysezeit = Ausgabezeit - PSOLA-Latenz).
 */

#include "pl_lpc.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"   /* WP-75: neuronales Formant-Mapping */
#endif

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_LPC_PI        ( 3.14159265358979323846 )
#define PL_LPC_EPS       ( 1.0e-10 )
/* White-Noise-Correction stabilisiert die Loesung, ohne die Huelle hoerbar zu
 * verfaelschen (Standardmassnahme der LPC).
 * WP-75: Das frueher hier sitzende Lag-Window (acf[k] *= 1-k/(order+1)) ist
 * entfernt. Bei Ordnung 64 liess es von der hoechsten Verzoegerung nur noch
 * 1,5 % durch und glaettete damit genau die Formantspitzen weg: gemessener
 * Huellenfehler gegen Cepstrum 3,35 dB statt 1,93 dB, auf einem bekannten
 * AR-Modell 2,85 dB statt 0,43 dB (tests/lpc_env_test.c). Die Stabilitaet
 * sichern die Klemmung |k| <= 0,999, der Koeffizienten-Guard und die
 * 50-ms-Glaettung der Reflexionskoeffizienten. */
#define PL_LPC_WNC       ( 1.0e-4 )
#define PL_LPC_MAX_COEF  ( 10.0 )
#define PL_LPC_STATE_RING ( 128 )
#define PL_LPC_STATE_MASK ( PL_LPC_STATE_RING - 1 )
/* Pre-Emphasis: alpha folgt aus der Samplerate (PL_LPC_PREEMPH_FC_HZ, 50 Hz);
 * dieselbe Funktion nutzt die Anzeige, damit beide dieselbe Neigung
 * zurueckrechnen. */
double pl_lpc_preemphasis_alpha(double sampleRate)
{
    if (!(sampleRate > 0.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    return exp(-2.0 * PL_LPC_PI * PL_LPC_PREEMPH_FC_HZ / sampleRate);
}

/* WP-62: Laenge der Impulsantwort fuer den Formant-Shift-Pfad. 512 Taps
 * (10,7 ms) reichen, damit die Resonanzen einschwingen; nur aktiv, wenn
 * formantShift != 1.0. */
#define PL_LPC_IR_TAPS   ( 512 )
/* Die Impulsantwort wird VOR der Zeitstauchung berechnet und muss deshalb
 * alpha-mal so lang sein (alpha <= 4 bei zwei Oktaven Up-Pitch und
 * formantShift = 0). 4*511+2 abgedeckt. */
#define PL_LPC_IR_SCRATCH ( PL_LPC_IR_TAPS * 4 + 4 )

/* WP-68: Zeitkonstante, mit der die Reflexionskoeffizienten geglaettet werden.
 * 50 ms daempft das Zittern der Pole (gemessen: Koeffizienten-Jitter 0,053 bei
 * 2 % Rauschen im Vokal gegen 0,0003 ohne), ohne Vokalwechsel zu verschmieren. */
#define PL_LPC_KSMOOTH_MS ( 50.0 )

/* WP-66: Abstand des Tracking-Hochpasses zur gepitchten Grundfrequenz.
 * 0,85 laesst etwas Sicherheitsabstand, damit die Grundfrequenz selbst und
 * ihre kleinste Auslenkung (Vibrato) nicht beschnitten wird. */
#define PL_LPC_TRACK_RATIO ( 0.85 )

/* V2 (Messung 2026-11-15): Der Tracking-Hochpass wird bei Pitchfaktor nahe 1,0
 * ausgeschaltet. Bei unveraenderter Tonhoehe entstehen keine Korn-/
 * Subharmonik-Artefakte unterhalb der Grundfrequenz, gegen die der Filter
 * gerichtet ist - er wuerde dann nur tiefe Anteile des Nutzsignals daempfen
 * (gemessen: Klangtreue bei Faktor 1,0 von -2,6..-4,0 dB auf -7,7..-17,9 dB;
 * Formant- und Rauschmass bitgleich). Schwelle 0,03 in log2(factor) entspricht
 * rund +-0,36 Halbton. Kein Parameter, feste Konstante.
 *
 * Notiz zum frueheren FESTEN 75-Hz-Hochpass: Er war als Schutz gegen
 * Subharmonische unter der Grundfrequenz hinter der De-Emphasis eingebaut. Die
 * Messung ueber 66 Faelle (PSYNC/PSOLA, Faktoren 0,5..2,0) hat ihn als
 * unnoetig erwiesen - ohne ihn entsteht keine hoerbare Subharmonische, und er
 * kostete nur Grundwelle und Klangtreue. Er wurde am 2026-11-15 entfernt; der
 * Schutz gegen Anteile unter der Ausgangsgrundfrequenz kommt ausschliesslich
 * vom Tracking-Hochpass oben. */
#define PL_LPC_TRACK_OFF_LOG2 ( 0.03 )

struct PL_Lpc {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    int    delay;
    /* WP-62-Rest: wirksame Filterordnung (4..PL_LPC_ORDER). Die Arrays unten
     * sind auf PL_LPC_ORDER dimensioniert; `order` begrenzt nur die Schleifen. */
    int    order;

    /* Analysefenster-Ring (Eingang) je Kanal. */
    float* win[2];
    int    winPos;
    /* Fix (WP-48): Anzahl bereits in den Ring geschriebener Samples seit dem
     * letzten Reset, gedeckelt auf PL_LPC_WIN_SAMPLES. Solange < Fenster, ist
     * die Autokorrelation auf einem unvollstaendigen (zum Reset hin stummen)
     * Fenster und wird NICHT ausgewertet - sonst entstehen aus 256 von 2048
     * Samples Koeffizienten an der Stabilitaetsgrenze (max|a| ~ 1,0). */
    int    winFill;

    /* Aktuelle und vorherige Koeffizienten (Prädiktor, a[1..order]). */
    double aCur[PL_LPC_ORDER + 1];
    double aPrev[PL_LPC_ORDER + 1];

    /* Koeffizienten-Historie fuer den Zeitbezug. */
    double aHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];
    long long histTime[PL_LPC_HISTORY];
    int    histPos;
    int    coefIdx;         /* Cursor auf den aktuell gueltigen Satz        */

    /* Gemeinsame Analyse (WP-72b): Ist `shared` gesetzt, schaetzt diese Stimme
     * NICHT selbst, sondern uebernimmt die ungedaempften Saetze aus dem
     * gemeinsamen Verlauf und daempft sie faktorabhaengig. `sharedCoefIdx` ist
     * der Cursor dieses Zeitbezugs (analog `coefIdx`). */
    PL_LpcShared* shared;
    int    sharedCoefIdx;

    /* WP-68: geglaettete Reflexionskoeffizienten. Sie sind die Groesse, die
     * gefahrlos ueber die Zeit geglaettet werden kann (|k| < 1 bleibt bei
     * konvexer Mischung erhalten -> garantiert stabile Filter). */
    double kCur[PL_LPC_ORDER + 1];
    int    kValid;

    /* WP-75: 1 = Netzvorhersage anwenden (Choice "bewahren (NN)").
     * Reine Konfiguration, im Control-Thread gesetzt. */
    int    nnEnabled;

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    /* WP-75: Zustand der neuronalen Formant-Korrektur (Glaettung der Ziel-k).
     * Nur vorhanden, wenn der Build das Modell enthaelt; sonst ist der
     * Koeffizientenpfad bit-identisch zum Bestand. */
    PL_FormantNN nn;
#endif

    /* Filterzustaende (Ringpuffer statt Shift-Schleife). */
    double invState[2][PL_LPC_STATE_RING];  /* letzte Eingangssamples        */
    double fwdState[2][PL_LPC_STATE_RING];  /* letzte Ausgangssamples        */
    int    invPos[2];
    int    fwdPos[2];
    double preState[2];                     /* x[n-1] fuer Pre-Emphasis      */
    double preAlpha;                        /* WP-75: alpha aus der Rate     */
    double deState[2];                      /* y[n-1] fuer De-Emphasis       */

    long long tAbs;         /* Sample-Zeit der Analyse                        */
    int    updLeft;         /* Samples bis zur naechsten Koeffizientenschaetzung */
    int    lastActive;

    /* Pegelkompensation: Die Kette (Whitening + Forward) ist rechnerisch
     * pegelneutral, mit blockweise konstanten Koeffizienten aber nicht exakt.
     * Gemessen waren es 6 dB Verlust (WP-61), deshalb wird das Verhaeltnis
     * Eingangs- zu Ausgangspegel langsam nachgefuehrt. */
    double rmsIn;
    double rmsOut;
    double gainCur;
    double accOut;          /* Energie des gerade erzeugten Ausgangs        */
    int    levelHold;       /* Fix WP-48: 1 = gainCur nicht nachfuehren      */
    /* WP-75: Kaltstart nach Stille. Die Pegel-EMAs standen dann bei 0 und der
     * Regler fuhr aus dem Nichts ueber Sekunden nach - hoerbar als
     * +17-dB-Ueberschwinger (Pitch-Sync FFT) bzw. als Loch (PSOLA). Statt
     * eines harten Sprungs (der bei Fensterlatenz mit falschen Werten feuert)
     * laufen EMAs und Regler in diesem Fenster mit kurzen Zeitkonstanten;
     * danach gilt wieder die normale, langsame Nachfuehrung. */
    int    coldLeft;        /* Samples bis zum Ende des Kaltstart-Fensters */

    /* WP-63: adaptive Bandwidth Expansion. */
    double factor;          /* Pitch-Faktor (vom Aufrufer)                  */
    double gamma;           /* Zielwert der Pole-Daempfung                  */
    double gammaCur;        /* geglaetteter Wert, im Block verwendet        */
    double bweGain;         /* Gewinnausgleich der Expansion                */

    /* WP-70a: Praegestaerke der Formant-Stufe (0 = neutral, 1 = voll).
     * Wird als zusaetzliche Pol-Daempfung gerechnet, NICHT als Dry/Wet-Mix:
     * Ein Mix im Zeitbereich wuerde zwei Signale mit unterschiedlicher
     * Gruppenlaufzeit addieren und damit kammfiltern. Hier gibt es nur einen
     * Pfad, nur die Polradien aendern sich. */
    double formantMix;      /* Zielwert                                     */
    double mixCur;          /* geglaetteter Wert, im Block verwendet        */

    /* WP-62: Formant-Shift-Ratio (1.0 = Formanten bleiben). */
    double formantShift;
    /* FIR-Pfad fuer ratio != 1 (Impulsantwort + Eingangshistorie). */
    double ir[PL_LPC_IR_TAPS];
    double irHist[2][PL_LPC_IR_TAPS];
    int    irPos;
    /* Ungestauchte Impulsantwort als Zwischenschritt. */
    double irScratch[PL_LPC_IR_SCRATCH];

    /* WP-66: Tracking-Hochpass vor dem Forward-Filter. */
    double trackHz;                 /* gewuenschte Grenzfrequenz, 0 = aus     */
    double trackCur;                /* aktuell gesetzte Grenzfrequenz         */
    double tb0, tb1, tb2, ta1, ta2;
    double trX1[2], trX2[2], trY1[2], trY2[2];

    /* Scratch. */
    double acf[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_WIN_SAMPLES];
    double hamming[PL_LPC_WIN_SAMPLES];
};

/* ------------------------------------------------------------------------- */
/*          Gemeinsame Koeffizientenschaetzung (siehe pl_lpc.h)              */
/* ------------------------------------------------------------------------- */
/* Haelt den Eingangs-Ring, den geglaetteten (UNGEDAEMPFTEN) Koeffizientensatz
 * und dessen Zeitverlauf. Eine Stimme greift nur ab; die faktorabhaengige
 * Nachbearbeitung bleibt bei ihr. */
struct PL_LpcShared {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    int    order;
    int    delay;           /* gemeinsame Verzoegerung (Samples)             */

    /* Analysefenster-Ring (pre-emphasiert) je Kanal. */
    float* win[2];
    int    winPos;
    int    winFill;
    double preState[2];
    double preAlpha;                        /* WP-75: alpha aus der Rate     */

    /* Geglaettete Reflexionskoeffizienten und aktueller ungedaempfter Satz. */
    double kCur[PL_LPC_ORDER + 1];
    int    kValid;
    double aCur[PL_LPC_ORDER + 1];
    double aPrev[PL_LPC_ORDER + 1];

    /* Koeffizienten-Historie mit Zeitstempel. */
    double    aHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];
    long long histTime[PL_LPC_HISTORY];
    int       histPos;

    long long tAbs;
    int    updLeft;
    int    lastActive;

    double acf[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_WIN_SAMPLES];
    double hamming[PL_LPC_WIN_SAMPLES];
};

static int lpc_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int lpc_is_finite_d(double x)
{
    return isfinite(x) ? 1 : 0;
}

/* ---- Koeffizienten auf Identitaet (kein Whitening) ---------------------- */
static void lpc_identity(double* a)
{
    int k;
    for (k = 0; k <= PL_LPC_ORDER; ++k)
        a[k] = 0.0;
}

/* ---- Levinson-Durbin --------------------------------------------------- */
/* Loest aus der Autokorrelation die Praediktor-Koeffizienten a[1..order].
 * `kOut` (optional, order+1 Werte) erhaelt die Reflexionskoeffizienten; sie
 * sind die Groesse, die sich gefahrlos ueber die Zeit glaetten laesst: Jeder
 * liegt im Einheitskreis, und jede konvexe Mischung zweier Werte aus (-1,1)
 * liegt wieder dort. Die daraus rekonstruierten Filter sind damit garantiert
 * stabil - anders als bei einer Glaettung der a_k direkt.
 * Rueckgabe 1 = brauchbare Loesung, 0 = Identitaet (still/entartet). */
static int lpc_levinson(const double* r, double* a, int order, double* kOut)
{
    double tmp[PL_LPC_ORDER + 1];
    double err = r[0];
    int i, j;

    lpc_identity(a);
    if (kOut != NULL) {
        for (i = 0; i <= order; ++i)
            kOut[i] = 0.0;
    }
    if (!(err > PL_LPC_EPS) || !lpc_is_finite_d(err))
        return 0;

    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double k;

        for (j = 1; j < i; ++j)
            acc -= a[j] * r[i - j];

        k = acc / err;
        if (!lpc_is_finite_d(k)) {
            lpc_identity(a);
            return 0;
        }
        /* Notbremse: Reflexionskoeffizient muss im Einheitskreis bleiben. */
        if (k > 0.999)  k = 0.999;
        if (k < -0.999) k = -0.999;
        if (kOut != NULL)
            kOut[i] = k;

        memcpy(tmp, a, sizeof(double) * (size_t)(i));
        a[i] = k;
        for (j = 1; j < i; ++j)
            a[j] = tmp[j] - k * tmp[i - j];

        err *= (1.0 - k * k);
        if (!(err > PL_LPC_EPS)) {
            /* Kein weiterer Gewinn: Rest auf 0 setzen. */
            for (j = i + 1; j <= order; ++j)
                a[j] = 0.0;
            break;
        }
    }

    {
        double scale = fabs(a[1]);
        for (i = 2; i <= order; ++i)
            if (fabs(a[i]) > scale)
                scale = fabs(a[i]);
        if (!lpc_is_finite_d(scale) || scale > PL_LPC_MAX_COEF) {
            lpc_identity(a);
            return 0;
        }
    }
    return 1;
}

/* ---- Filter aus (geglaetteten) Reflexionskoeffizienten ----------------- */
/* Baut A(z) = 1 - sum a[k] z^-k aus den Reflexionskoeffizienten k[1..order]
 * (step-up-Rekursion, Umkehrung der Levinson-Schritte). */
static void lpc_from_reflection(const double* k, double* a, int order)
{
    double cur[PL_LPC_ORDER + 1];
    int i, j;

    for (i = 0; i <= order; ++i)
        cur[i] = 0.0;
    cur[0] = 1.0;

    for (i = 1; i <= order; ++i) {
        double next[PL_LPC_ORDER + 1];
        for (j = 0; j <= order; ++j)
            next[j] = cur[j];
        next[i] = k[i];
        for (j = 1; j < i; ++j)
            next[j] = cur[j] - k[i] * cur[i - j];
        memcpy(cur, next, sizeof(double) * (size_t)(order + 1));
    }
    memcpy(a, cur, sizeof(double) * (size_t)(order + 1));
}

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
/* ---- WP-75: Ziel-k aus dem neuronalen Formant-Mapping ------------------- */
/* Ersetzt die ersten PL_FNN_K_COUNT Reflexionskoeffizienten durch die
 * Netzvorhersage (im Modul auf |k| <= 0,999 geklemmt und zeitlich geglaettet);
 * die hoeheren Koeffizienten bleiben unveraendert, die Ordnung bleibt 64.
 * `nSamples` ist die Zeit seit dem letzten Aufruf und steuert die Glaettung.
 * Allokationsfrei, deterministisch. */
static void lpc_formant_nn_k(PL_Lpc* l, const double* k, double* out,
                             int nSamples)
{
    float kin[PL_FNN_K_COUNT];
    float kout[PL_FNN_K_COUNT];
    int i;

    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        kin[i] = (float)k[i + 1];
    pl_formant_nn_predict(&l->nn, kin, (float)l->factor, nSamples, kout);
    for (i = 0; i <= PL_LPC_ORDER; ++i)
        out[i] = k[i];
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        out[i + 1] = (double)kout[i];
}
#endif

/* ---- Autokorrelation des gefensterten Analyseblocks -------------------- */
static int lpc_autocorrelation(PL_Lpc* l, int ch)
{
    const int n = PL_LPC_WIN_SAMPLES;
    const int wp = l->winPos;
    const int first = n - wp;
    const float* winCh = l->win[ch];
    int i, k;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = (double)winCh[wp + i] * l->hamming[i];
        l->tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < wp; ++i) {
        const double v = (double)winCh[i] * l->hamming[first + i];
        l->tmp[first + i] = v;
        energy += v * v;
    }
    /* Fix (WP-48): erst schaetzen, wenn der Ring mindestens einen vollen
     * Durchlauf (PL_LPC_WIN_SAMPLES) enthaelt. Ein halb gefuelltes Fenster
     * beschreibt den Vokal nicht und liefert Pole an der Stabilitaetsgrenze
     * (max|a| ~ 1,0) - genau die Ursache des Umschalt-Bursts. */
    if (!(energy > 1.0e-9) || l->winFill < n) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            l->acf[k] = 0.0;
        return 0;
    }

    for (k = 0; k <= l->order; ++k) {
        double s = 0.0;
        for (i = k; i < n; ++i)
            s += l->tmp[i] * l->tmp[i - k];
        /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
        l->acf[k] = s;
    }
    l->acf[0] *= (1.0 + PL_LPC_WNC);
    l->acf[0] += PL_LPC_EPS;
    return 1;
}

/* ---- Koeffizientensatz mit Zeitstempel ablegen ------------------------- */
static void lpc_store_coefs(PL_Lpc* l, const double* a)
{
    const int pos = l->histPos;
    memcpy(l->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    l->histTime[pos] = l->tAbs;
    l->histPos = (pos + 1) % PL_LPC_HISTORY;
}

/* ---- Koeffizientensatz zur Zeit (tAbs - delay), Cursor-basiert --------- */
/* Die Saetze wechseln nur an Blockgrenzen, der Synthesepfad laeuft dem
 * Analysepfad aber um `delay` Samples hinterher. Frueher wurde pro Block EIN
 * historischer Satz gewaehlt. Lag der Wechselzeitpunkt zwischen zwei Samples,
 * whitened die Analyse bereits mit dem neuen Satz, waehrend die Synthese noch
 * mit dem alten filterte: ein Mismatch-Fenster an jeder Blockgrenze. Genau das
 * war als Zipper-Rauschen ("Wind in der Roehre") hoerbar - gemessen am
 * stationaeren Saegezahn 28,6 dB schlechter als noetig.
 *
 * Jetzt rueckt der Cursor PRO SAMPLE weiter, sobald der Satz gilt. Analyse und
 * Synthese wechseln damit zur selben Signalzeit (um `delay` versetzt, wie es
 * der Latenz entspricht), und die Kette ist wieder naeherungsweise invers.
 *
 * Rueckgabe 1, wenn ein anderer Satz aktiv ist als beim letzten Aufruf. */
static int lpc_sync_coefs(PL_Lpc* l, long long want)
{
    if (l->coefIdx < 0) {
        long long bestAge = -1;
        int best = -1;
        int i;

        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            if (l->histTime[i] > 0 && l->histTime[i] <= want) {
                const long long age = want - l->histTime[i];
                if (best < 0 || age < bestAge) {
                    bestAge = age;
                    best = i;
                }
            }
        }
        l->coefIdx = (best >= 0)
            ? best
            : (l->histPos + PL_LPC_HISTORY - 1) % PL_LPC_HISTORY;
        return 1;
    }

    for (;;) {
        const int next = (l->coefIdx + 1) % PL_LPC_HISTORY;
        if (next == l->histPos)         /* Ring zu Ende: kein neuerer Satz    */
            break;
        if (l->histTime[next] <= 0 || l->histTime[next] > want)
            break;
        l->coefIdx = next;
        return 1;
    }
    return 0;
}

/* Aktiven Satz in `aOut` uebernehmen. Wird nur beim Satzwechsel aufgerufen
 * (also selten), nicht pro Sample.
 *
 * Die Bandwidth Expansion steckt bereits im gespeicherten Satz (WP-68, in
 * analyze beidseitig angewendet). Deshalb ist hier kein zusaetzlicher
 * Gewinnausgleich noetig: Whitening und Forward-Filter sind identisch, die
 * Kette ist invers, und bweGain bleibt neutral. */
static void lpc_apply_coefs(PL_Lpc* l, double* aOut)
{
    int k;

    aOut[0] = 1.0;
    for (k = 1; k <= l->order; ++k)
        aOut[k] = (l->coefIdx >= 0) ? l->aHist[l->coefIdx][k] : l->aCur[k];
    l->bweGain = 1.0;
}

/* ---- Zeitbezug gegen den GEMEINSAMEN Verlauf (WP-72b) ------------------ */
/* Wie lpc_sync_coefs, aber der Ring gehoert der gemeinsamen Analyse. Der
 * Zeitstempel wird gegen die gemeinsame Uhr (shared->tAbs) geprueft; die
 * Verzoegerung dieser Stimme ist l->delay (durch attach_shared an die
 * gemeinsame gekoppelt). */
static int lpc_sync_coefs_shared(PL_Lpc* l, long long want)
{
    PL_LpcShared* s = l->shared;

    if (s == NULL)
        return 0;
    if (l->sharedCoefIdx < 0) {
        long long bestAge = -1;
        int best = -1;
        int i;
        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            if (s->histTime[i] > 0 && s->histTime[i] <= want) {
                const long long age = want - s->histTime[i];
                if (best < 0 || age < bestAge) {
                    bestAge = age;
                    best = i;
                }
            }
        }
        l->sharedCoefIdx = (best >= 0)
            ? best
            : (s->histPos + PL_LPC_HISTORY - 1) % PL_LPC_HISTORY;
        return 1;
    }
    for (;;) {
        const int next = (l->sharedCoefIdx + 1) % PL_LPC_HISTORY;
        if (next == s->histPos)
            break;
        if (s->histTime[next] <= 0 || s->histTime[next] > want)
            break;
        l->sharedCoefIdx = next;
        return 1;
    }
    return 0;
}

/* Ungedaempften Satz aus dem gemeinsamen Verlauf holen und mit der EIGENEN
 * Bandwidth Expansion und Praegestaerke daempfen. Die Impulsantwort-Stauchung
 * (formantShift) baut spaeter auf diesem privaten, gedaempften Satz auf -
 * eine gestauchte Antwort wird nie zwischen Stimmen geteilt. */
static void lpc_apply_coefs_shared(PL_Lpc* l, double* aOut)
{
    PL_LpcShared* s = l->shared;
    const double* base;
    double gk;
    int k;

    if (s == NULL) {
        lpc_apply_coefs(l, aOut);
        return;
    }
    base = (l->sharedCoefIdx >= 0) ? s->aHist[l->sharedCoefIdx] : s->aCur;
    gk = l->gammaCur * l->mixCur;
    aOut[0] = 1.0;
    for (k = 1; k <= l->order; ++k) {
        aOut[k] = base[k] * gk;
        gk *= l->gammaCur * l->mixCur;
    }
    l->bweGain = 1.0;
}

/* ---- Gemeinsame Analyse: Autokorrelation und Speichern ----------------- */
static int lpc_shared_autocorrelation(PL_LpcShared* s, int ch)
{
    const int n = PL_LPC_WIN_SAMPLES;
    const int wp = s->winPos;
    const int first = n - wp;
    const float* winCh = s->win[ch];
    int i, k;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = (double)winCh[wp + i] * s->hamming[i];
        s->tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < wp; ++i) {
        const double v = (double)winCh[i] * s->hamming[first + i];
        s->tmp[first + i] = v;
        energy += v * v;
    }
    if (!(energy > 1.0e-9) || s->winFill < n) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            s->acf[k] = 0.0;
        return 0;
    }
    for (k = 0; k <= s->order; ++k) {
        double acc = 0.0;
        for (i = k; i < n; ++i)
            acc += s->tmp[i] * s->tmp[i - k];
        /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
        s->acf[k] = acc;
    }
    s->acf[0] *= (1.0 + PL_LPC_WNC);
    s->acf[0] += PL_LPC_EPS;
    return 1;
}

static void lpc_shared_store(PL_LpcShared* s, const double* a)
{
    const int pos = s->histPos;
    memcpy(s->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    s->histTime[pos] = s->tAbs;
    s->histPos = (pos + 1) % PL_LPC_HISTORY;
}

PL_LpcShared* pl_lpc_shared_create(int channels, double sampleRate, int maxBlock)
{
    PL_LpcShared* s = (PL_LpcShared*)calloc(1, sizeof(*s));
    if (s == NULL)
        return NULL;
    if (!pl_lpc_shared_prepare(s, sampleRate, channels, maxBlock)) {
        free(s);
        return NULL;
    }
    return s;
}

void pl_lpc_shared_destroy(PL_LpcShared** sp)
{
    if (sp == NULL || *sp == NULL)
        return;
    free((*sp)->win[0]);
    free((*sp)->win[1]);
    free(*sp);
    *sp = NULL;
}

int pl_lpc_shared_prepare(PL_LpcShared* s, double sampleRate, int channels,
                          int maxBlock)
{
    int ch;
    if (s == NULL)
        return 0;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = lpc_clamp_int(channels, 1, 2);
    if (maxBlock <= 0)
        maxBlock = PL_LPC_UPDATE_SAMPLES;

    for (ch = 0; ch < 2; ++ch) {
        free(s->win[ch]);
        s->win[ch] = NULL;
    }

    s->sampleRate = sampleRate;
    s->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    s->nChannels  = channels;
    s->maxBlock   = maxBlock;
    if (s->order < 4 || s->order > PL_LPC_ORDER)
        s->order = PL_LPC_ORDER;

    for (ch = 0; ch < channels; ++ch) {
        s->win[ch] = (float*)calloc((size_t)PL_LPC_WIN_SAMPLES, sizeof(float));
        if (s->win[ch] == NULL) {
            for (ch = 0; ch < 2; ++ch) {
                free(s->win[ch]);
                s->win[ch] = NULL;
            }
            s->prepared = 0;
            return 0;
        }
    }
    for (ch = 0; ch < PL_LPC_WIN_SAMPLES; ++ch) {
        s->hamming[ch] = 0.54 - 0.46 * cos(2.0 * PL_LPC_PI * (double)ch
                                           / (double)(PL_LPC_WIN_SAMPLES - 1));
    }
    s->prepared = 1;
    pl_lpc_shared_reset(s);
    return 1;
}

void pl_lpc_shared_reset(PL_LpcShared* s)
{
    int ch, i;
    if (s == NULL || !s->prepared)
        return;
    for (ch = 0; ch < 2; ++ch) {
        if (s->win[ch] != NULL)
            memset(s->win[ch], 0,
                   (size_t)PL_LPC_WIN_SAMPLES * sizeof(float));
        s->preState[ch] = 0.0;
    }
    for (i = 0; i <= PL_LPC_ORDER; ++i) {
        s->kCur[i] = 0.0;
        s->aCur[i] = 0.0;
        s->aPrev[i] = 0.0;
    }
    s->kValid = 0;
    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        int j;
        for (j = 0; j <= PL_LPC_ORDER; ++j)
            s->aHist[i][j] = 0.0;
        s->histTime[i] = -1;
    }
    s->histPos = 0;
    s->winPos  = 0;
    s->winFill = 0;
    s->tAbs    = 0;
    s->updLeft = PL_LPC_WIN_SAMPLES;
    s->lastActive = 0;
}

void pl_lpc_shared_set_order(PL_LpcShared* s, int order)
{
    if (s == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    s->order = order;
}

int pl_lpc_shared_get_order(const PL_LpcShared* s)
{
    return (s != NULL) ? s->order : PL_LPC_ORDER;
}

void pl_lpc_shared_set_delay(PL_LpcShared* s, int delaySamples)
{
    if (s == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    s->delay = delaySamples;
}

int pl_lpc_shared_get_delay(const PL_LpcShared* s)
{
    return (s != NULL) ? s->delay : 0;
}

long long pl_lpc_shared_time(const PL_LpcShared* s)
{
    return (s != NULL) ? s->tAbs : 0;
}

int pl_lpc_shared_window_full(const PL_LpcShared* s)
{
    if (s == NULL)
        return 0;
    return (s->winFill >= PL_LPC_WIN_SAMPLES) ? 1 : 0;
}

int pl_lpc_shared_last_active(const PL_LpcShared* s)
{
    return (s != NULL) ? s->lastActive : 0;
}

void pl_lpc_shared_process(PL_LpcShared* s, const float* const* in,
                           int nChannels, int nSamples)
{
    int i, ch;

    if (s == NULL || !s->prepared || nSamples <= 0)
        return;
    if (nSamples > s->maxBlock)
        nSamples = s->maxBlock;
    if (nChannels > s->nChannels)
        nChannels = s->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* Schaetzung VOR dem Schreiben des aktuellen Frames - exakt die Reihenfolge
     * der frueheren Pro-Stimme-Analyse, damit die Koeffizienten und damit das
     * Hoerbild bit-gleich bleiben. */
    if (s->updLeft <= 0) {
        int active = 0;
        for (ch = 0; ch < s->nChannels; ++ch) {
            if (lpc_shared_autocorrelation(s, ch)) {
                double aNew[PL_LPC_ORDER + 1];
                double kNew[PL_LPC_ORDER + 1];
                if (lpc_levinson(s->acf, aNew, s->order, kNew)) {
                    double aSm[PL_LPC_ORDER + 1];
                    const double c = 1.0 - exp(-(double)PL_LPC_UPDATE_SAMPLES
                        / (PL_LPC_KSMOOTH_MS * 0.001 * s->sampleRate));
                    int k2;
                    if (!s->kValid) {
                        for (k2 = 0; k2 <= s->order; ++k2)
                            s->kCur[k2] = kNew[k2];
                        s->kValid = 1;
                    } else {
                        for (k2 = 1; k2 <= s->order; ++k2)
                            s->kCur[k2] += (kNew[k2] - s->kCur[k2]) * c;
                    }
                    /* UNGEDAEMPFT speichern; die Bandwidth Expansion und die
                     * Praegestaerke wendet jede Stimme beim Abgreifen an. */
                    lpc_from_reflection(s->kCur, aSm, s->order);
                    memcpy(s->aPrev, s->aCur,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    memcpy(s->aCur, aSm,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    active = 1;
                }
            }
        }
        s->lastActive = active;
        s->updLeft = PL_LPC_UPDATE_SAMPLES;
        lpc_shared_store(s, s->aCur);
    }

    /* Eingang pre-emphasiert in den gemeinsamen Ring schreiben. */
    for (i = 0; i < nSamples; ++i) {
        for (ch = 0; ch < s->nChannels; ++ch) {
            const float* src = (in != NULL)
                ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                : NULL;
            const double raw = (src != NULL) ? (double)src[i] : 0.0;
            const double x = raw - s->preAlpha * s->preState[ch];
            s->preState[ch] = raw;
            s->win[ch][s->winPos] = (float)(isfinite(x) ? x : 0.0);
        }
        s->winPos = (s->winPos + 1) % PL_LPC_WIN_SAMPLES;
        if (s->winFill < PL_LPC_WIN_SAMPLES)
            s->winFill++;
    }

    s->tAbs += nSamples;
    s->updLeft -= nSamples;
    if (s->updLeft < 0)
        s->updLeft = 0;
}

/* ======================================================================== */

PL_Lpc* pl_lpc_create(int channels, double sampleRate, int maxBlock)
{
    PL_Lpc* l = (PL_Lpc*)calloc(1, sizeof(*l));
    if (l == NULL)
        return NULL;
    if (!pl_lpc_prepare(l, sampleRate, channels, maxBlock)) {
        free(l);
        return NULL;
    }
    return l;
}

void pl_lpc_destroy(PL_Lpc** lp)
{
    if (lp == NULL || *lp == NULL)
        return;
    free((*lp)->win[0]);
    free((*lp)->win[1]);
    free(*lp);
    *lp = NULL;
}

int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock)
{
    int ch;

    if (l == NULL)
        return 0;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = lpc_clamp_int(channels, 1, 2);
    if (maxBlock <= 0)
        maxBlock = PL_LPC_UPDATE_SAMPLES;

    for (ch = 0; ch < 2; ++ch) {
        free(l->win[ch]);
        l->win[ch] = NULL;
    }

    l->sampleRate = sampleRate;
    l->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    l->nChannels  = channels;
    l->maxBlock   = maxBlock;
    l->delay      = 0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_init(&l->nn, sampleRate, PL_FNN_SMOOTH_MS);
#endif
    /* WP-62-Rest: Ordnung ist ein Parameter und ueberlebt reset(); nur ein
     * ungueltiger/ungesetzter Wert wird auf die Maximalordnung gesetzt. */
    if (l->order < 4 || l->order > PL_LPC_ORDER)
        l->order = PL_LPC_ORDER;
    /* WP-62: Default ist Formant-Erhalt (Huelle bleibt stehen). Der Wert
     * ueberlebt pl_lpc_reset(), weil er ein Parameter ist, kein Zustand. */
    l->formantShift = 1.0;
    /* WP-75: NN-Variante ist ein Parameter, kein Zustand; Default aus. */
    l->nnEnabled = 0;

    for (ch = 0; ch < channels; ++ch) {
        l->win[ch] = (float*)calloc((size_t)PL_LPC_WIN_SAMPLES, sizeof(float));
        if (l->win[ch] == NULL) {
            for (ch = 0; ch < 2; ++ch) {
                free(l->win[ch]);
                l->win[ch] = NULL;
            }
            l->prepared = 0;
            return 0;
        }
    }
    for (ch = 0; ch < PL_LPC_WIN_SAMPLES; ++ch) {
        l->hamming[ch] = 0.54 - 0.46 * cos(2.0 * PL_LPC_PI * (double)ch
                                           / (double)(PL_LPC_WIN_SAMPLES - 1));
    }

    l->prepared = 1;
    pl_lpc_reset(l);
    return 1;
}

void pl_lpc_reset(PL_Lpc* l)
{
    int ch, i;

    if (l == NULL || !l->prepared)
        return;

    for (ch = 0; ch < 2; ++ch) {
        if (l->win[ch] != NULL)
            memset(l->win[ch], 0,
                   (size_t)PL_LPC_WIN_SAMPLES * sizeof(float));
        memset(l->invState[ch], 0, sizeof(l->invState[ch]));
        memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));
        l->invPos[ch] = 0;
        l->fwdPos[ch] = 0;
        l->preState[ch] = 0.0;
        l->deState[ch]  = 0.0;
    }
    l->rmsIn   = 0.0;
    l->rmsOut  = 0.0;
    l->gainCur = 1.0;
    l->accOut  = 0.0;
    l->levelHold = 0;
    l->factor  = 1.0;
    l->gamma    = 1.0;
    l->gammaCur = 1.0;
    l->bweGain  = 1.0;
    l->formantMix = 1.0;
    l->mixCur     = 1.0;
    l->coefIdx  = -1;
    l->sharedCoefIdx = -1;
    for (i = 0; i <= PL_LPC_ORDER; ++i)
        l->kCur[i] = 0.0;
    l->kValid = 0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_reset(&l->nn);
#endif
    /* formantShift ist ein Parameter und wird hier NICHT zurueckgesetzt. */
    /* WP-66: Tracking-Hochpass aus, Koeffizienten und Zustand zuruecksetzen. */
    l->trackHz  = 0.0;
    l->trackCur = 0.0;
    l->tb0 = l->tb1 = l->tb2 = l->ta1 = l->ta2 = 0.0;
    for (i = 0; i < 2; ++i) {
        l->trX1[i] = l->trX2[i] = 0.0;
        l->trY1[i] = l->trY2[i] = 0.0;
    }
    memset(l->ir, 0, sizeof(l->ir));
    l->ir[0] = 1.0;
    l->irPos = 0;
    for (i = 0; i < 2; ++i)
        memset(l->irHist[i], 0, sizeof(l->irHist[i]));
    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        lpc_identity(l->aHist[i]);
        l->histTime[i] = -1;
    }
    lpc_identity(l->aCur);
    lpc_identity(l->aPrev);
    l->histPos    = 0;
    l->winPos     = 0;
    l->winFill    = 0;
    l->tAbs       = 0;
    /* Fix (WP-48): echter Vorlauf. Die erste Schaetzung erst, nachdem das
     * Analysefenster vollstaendig gefuellt ist (ein voller Durchlauf von
     * PL_LPC_WIN_SAMPLES), nicht schon nach 256 Samples. Die Autokorrelation
     * prueft zusaetzlich winFill (Guertel und Hosentraeger). */
    l->updLeft    = PL_LPC_WIN_SAMPLES;
    l->lastActive = 0;
}

void pl_lpc_set_delay(PL_Lpc* l, int delaySamples)
{
    if (l == NULL)
        return;
    if (delaySamples < 0)
        delaySamples = 0;
    l->delay = delaySamples;
}

int pl_lpc_get_delay(const PL_Lpc* l)
{
    return (l != NULL) ? l->delay : 0;
}

void pl_lpc_attach_shared(PL_Lpc* l, PL_LpcShared* shared)
{
    if (l == NULL)
        return;
    l->shared = shared;
    l->sharedCoefIdx = -1;
    /* Absicherung der Zeitzuordnung: eine angehaengte Stimme greift mit GENAU
     * der gemeinsamen Verzoegerung ab. Die gemeinsame Verzoegerung wird im
     * Voice-Pool aus EINER Quelle gesetzt (Motor), sodass alle Stimmen
     * denselben Zeitindex sehen; der Test lpc_shared prueft die Gleichheit. */
    if (shared != NULL)
        l->delay = shared->delay;
}

/* WP-62-Rest: wirksame Ordnung. Nur Schleifengrenzen aendern sich, die Puffer
 * bleiben auf PL_LPC_ORDER dimensioniert (keine Allokation, kein Umbau). */
void pl_lpc_set_order(PL_Lpc* l, int order)
{
    if (l == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    l->order = order;
}

int pl_lpc_get_order(const PL_Lpc* l)
{
    return (l != NULL) ? l->order : PL_LPC_ORDER;
}

int pl_lpc_last_active(const PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->shared != NULL)
        return pl_lpc_shared_last_active(l->shared);
    return l->lastActive;
}

int pl_lpc_window_full(const PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->shared != NULL)
        return pl_lpc_shared_window_full(l->shared);
    return (l->winFill >= PL_LPC_WIN_SAMPLES) ? 1 : 0;
}

void pl_lpc_set_level_hold(PL_Lpc* l, int hold)
{
    if (l == NULL)
        return;
    l->levelHold = (hold != 0) ? 1 : 0;
}

void pl_lpc_match_level(PL_Lpc* l, double directRms, double pathRms)
{
    double g;
    if (l == NULL)
        return;
    if (!isfinite(directRms) || !isfinite(pathRms))
        return;
    if (directRms <= 1.0e-7 || pathRms <= 1.0e-9)
        return;

    /* pathRms ist der BEREITS mit gainCur skalierte Pfadausgang. Der Regler
     * wird deshalb multiplikativ korrigiert: gainNeu = gainAlt * direct/path.
     * Ist der Pegel schon gleich (Verhaeltnis 1), aendert sich nichts.
     * Seit WP-75 wird diese Vorbelegung von der Engine nicht mehr benutzt: Der
     * laufende Regler in pl_lpc_synthesize regelt denselben Sachverhalt mit
     * rmsIn (aus pl_lpc_analyze) gegen rmsOut und ist im Vorlauf schon
     * eingeschwungen. Die Funktion bleibt als API erhalten. */
    g = l->gainCur * (directRms / pathRms);
    if (g < 0.25) g = 0.25;
    if (g > 4.0)  g = 4.0;
    l->gainCur = g;
    /* Konsistente Startwerte fuer die Nachfuehrung nach der Blende:
     * target = rmsIn/rmsOut == gainCur, rmsOut ist der UNskalierte Pegel. */
    l->rmsIn  = directRms;
    l->rmsOut = directRms / g;
}

void pl_lpc_set_factor(PL_Lpc* l, double factor)
{
    double g;
    if (l == NULL)
        return;
    if (!(factor > 0.0) || !isfinite(factor))
        factor = 1.0;
    l->factor = factor;
    /* WP-68: Bandwidth Expansion wirkt IMMER - auch ohne Pitch-Verschiebung.
         * Grund: Die LPC-Analyse bildet bei gehaltenen Vokalen mit Atem- oder
         * Rauschanteil sehr scharfe Pole aus, und die springen von Block zu Block
         * (gemessen: Koeffizienten-Jitter 0,053 bei 2 % Rauschen gegen 0,0003
         * ohne). Ein gedämpfter Polsatz ist weniger empfindlich und klingt weicher.
         * Up-Pitch weitet zusaetzlich auf, weil dort die Harmonischen weiter
         * auseinanderliegen. */
        g = PL_LPC_BWE_BASE - PL_LPC_BWE_SLOPE * (factor - 1.0);
        if (g > 1.0) g = 1.0;
        if (g < PL_LPC_BWE_MIN) g = PL_LPC_BWE_MIN;
        l->gamma = g;
}

void pl_lpc_set_formant_shift(PL_Lpc* l, double ratio)
{
    if (l == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    l->formantShift = ratio;
}

double pl_lpc_get_formant_shift(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantShift : 1.0;
}

/* ---- WP-70a: Praegestaerke der Formant-Stufe --------------------------- */
void pl_lpc_set_formant_mix(PL_Lpc* l, double mix)
{
    if (l == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    l->formantMix = mix;
}

double pl_lpc_get_formant_mix(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantMix : 1.0;
}

void pl_lpc_set_nn_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    l->nnEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_get_nn_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->nnEnabled : 0;
}
/* WP-75: Die faktorabhaengige Absenkung der Praegestaerke (WP-70b,
 * pl_lpc_auto_amount) ist ersatzlos entfernt. Sie wirkte im EXPONENTEN der
 * Koeffizienten (a_k *= (gamma*mix)^k) und schaltete das Whitening bei Faktor
 * 2 praktisch ab: mit mix = 0,75 blieb bei k = 10 nur 0,046, das Residuum war
 * wieder das Original und die Formanten wanderten mit der Tonhoehe (gemessen:
 * Formant 700 Hz lag 21 dB unter dem mitgewanderten Peak, ohne Absenkung
 * 12 dB darueber). Die Praegestaerke kommt jetzt starr von aussen
 * (formantMix, Default 1.0). */


/* ---- Tracking-Hochpass (WP-66) ----------------------------------------- */
void pl_lpc_set_tracking_f0(PL_Lpc* l, double f0OutHz)
{
    if (l == NULL)
        return;
    if (!isfinite(f0OutHz) || f0OutHz <= 0.0) {
        l->trackHz = 0.0;
        return;
    }
    l->trackHz = PL_LPC_TRACK_RATIO * f0OutHz;
}

/* Koeffizienten nur bei relevanter Aenderung neu rechnen (spart cos/sin und
 * vermeidet Koeffizientenspruenge bei minimalem Frequenz-Zittern). */
static void lpc_update_tracking(PL_Lpc* l)
{
    double fc = l->trackHz;
    double w0, cw, sw, alpha, a0;

    if (fc > 0.40 * l->sampleRate)
        fc = 0.40 * l->sampleRate;
    /* V2: Bei Faktor nahe 1,0 (|log2 factor| < 0,03) wird der Tracking-Hochpass
     * umgangen. Siehe Begruendung an PL_LPC_TRACK_OFF_LOG2. Der frueher hier
     * zusaetzliche feste 75-Hz-Hochpass ist entfernt (siehe Dateikopf). */
    if (fabs(log2(l->factor)) < PL_LPC_TRACK_OFF_LOG2)
        fc = 0.0;
    if (fc < 20.0)
        fc = 0.0;                       /* aus */

    if (fc == 0.0) {
        l->trackCur = 0.0;
        return;
    }
    if (l->trackCur > 0.0 && fabs(fc - l->trackCur) < 0.02 * l->trackCur)
        return;

    w0 = 2.0 * PL_LPC_PI * fc / l->sampleRate;
    cw = cos(w0);
    sw = sin(w0);
    alpha = sw / (2.0 * PL_LPC_HP_Q);
    a0 = 1.0 + alpha;
    l->tb0 = (1.0 + cw) * 0.5 / a0;
    l->tb1 = -(1.0 + cw) / a0;
    l->tb2 = (1.0 + cw) * 0.5 / a0;
    l->ta1 = -2.0 * cw / a0;
    l->ta2 = (1.0 - alpha) / a0;
    l->trackCur = fc;
}

int pl_lpc_debug_coefs(const PL_Lpc* l, double* a, int maxOrder)
{
    int n, k;
    if (l == NULL || a == NULL || maxOrder <= 0)
        return 0;
    n = (maxOrder < l->order) ? maxOrder : l->order;
    for (k = 1; k <= n; ++k)
        a[k - 1] = l->aCur[k];
    return n;
}

int pl_lpc_nn_k(const PL_Lpc* l, float* k, int maxK)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    int n, i;

    if (l == NULL || k == NULL || maxK <= 0 || !l->nn.primed)
        return 0;
    n = (maxK < PL_FNN_K_COUNT) ? maxK : PL_FNN_K_COUNT;
    for (i = 0; i < n; ++i)
        k[i] = l->nn.smoothK[i];
    return n;
#else
    (void)l;
    (void)k;
    (void)maxK;
    return 0;
#endif
}

/* WP-75: geglaetteten k-Vektor der gemeinsamen Analyse auslesen. Aendert
 * keinen Zustand; liefert 0, solange noch keine Schaetzung vorliegt. */
int pl_lpc_shared_debug_k(const PL_LpcShared* s, double* k, int maxOrder)
{
    int n, i;
    if (s == NULL || k == NULL || maxOrder <= 0)
        return 0;
    if (!s->kValid)
        return 0;
    n = (maxOrder < s->order) ? maxOrder : s->order;
    if (n <= 0)
        return 0;
    for (i = 1; i <= n; ++i)
        k[i - 1] = s->kCur[i];
    return n;
}

/* ---- 1./2. Analyse und inverse Filterung ------------------------------- */
void pl_lpc_analyze(PL_Lpc* l, const float* const* in, float* const* residual,
                    int nChannels, int nSamples)
{
    int i, ch, k;

    if (l == NULL || !l->prepared || residual == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    /* Die Bandwidth Expansion und die Praegestaerke werden mit 20 ms
     * nachgefuehrt, damit ein Parameterwechsel die Pole nicht sprunghaft
     * verschiebt. */
    {
        const double gCoef = 1.0 - exp(-(double)nSamples
                                       / (0.020 * l->sampleRate));
        l->gammaCur += (l->gamma - l->gammaCur) * gCoef;
        if (fabs(l->gammaCur - l->gamma) < 1.0e-6)
            l->gammaCur = l->gamma;
        /* WP-75: keine faktorabhaengige Absenkung mehr (siehe oben). Der
         * Wert kommt starr von aussen; geglaettet wird nur der Sprung beim
         * Parameterwechsel. */
        {
            const double mixTarget = l->formantMix;
            l->mixCur += (mixTarget - l->mixCur) * gCoef;
            if (fabs(l->mixCur - mixTarget) < 1.0e-6)
                l->mixCur = mixTarget;
        }
    }

    if (l->shared != NULL) {
        /* Gemeinsame Analyse: ungedaempften, geglaetteten Satz uebernehmen und
         * mit der EIGENEN Bandwidth Expansion (gamma) und Praegestaerke (mix)
         * daempfen. aCur ist danach - wie zuvor - der gedaempfte Arbeitssatz
         * fuer das Whitening, blockweise konstant. */
        const double gkBase = l->gammaCur * l->mixCur;
        double gk = gkBase;
        int k2;
        {
            const double* aBase = l->shared->aCur;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
            /* WP-75: Nur in der NN-Variante; die Formantverschiebung haengt vom
             * Faktor DIESER Stimme ab (Poly!), deshalb hier und nicht in der
             * geteilten Analyse. k13..k64 bleiben unveraendert. */
            double aNn[PL_LPC_ORDER + 1];
            double kTgt[PL_LPC_ORDER + 1];
            if (l->nnEnabled) {
                lpc_formant_nn_k(l, l->shared->kCur, kTgt, nSamples);
                lpc_from_reflection(kTgt, aNn, l->order);
                aBase = aNn;
            }
#endif
            l->aCur[0] = 1.0;
            for (k2 = 1; k2 <= l->order; ++k2) {
                l->aCur[k2] = aBase[k2] * gk;
                gk *= gkBase;
            }
        }
        l->lastActive = l->shared->lastActive;
    } else if (l->updLeft <= 0) {
        int active = 0;
        for (ch = 0; ch < l->nChannels; ++ch) {
            if (lpc_autocorrelation(l, ch)) {
                double aNew[PL_LPC_ORDER + 1];
                double kNew[PL_LPC_ORDER + 1];
                if (lpc_levinson(l->acf, aNew, l->order, kNew)) {
                    double aSm[PL_LPC_ORDER + 1];
                    const double c = 1.0 - exp(-(double)PL_LPC_UPDATE_SAMPLES
                        / (PL_LPC_KSMOOTH_MS * 0.001 * l->sampleRate));
                    double gk;
                    int k2;

                    /* WP-68: Reflexionskoeffizienten ueber ~50 ms glaetten.
                     * Garantiert stabil, weil jeder |k| < 1 und jede konvexe
                     * Mischung wieder |k| < 1 ist. Das daempft das Zittern,
                     * das die Analyse bei Atem-/Rauschanteil erzeugt. */
                    if (!l->kValid) {
                        for (k2 = 0; k2 <= l->order; ++k2)
                            l->kCur[k2] = kNew[k2];
                        l->kValid = 1;
                    } else {
                        for (k2 = 1; k2 <= l->order; ++k2)
                            l->kCur[k2] += (kNew[k2] - l->kCur[k2]) * c;
                    }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
                    {
                        /* WP-75: Ziel-k aus dem Netz (nur in der NN-Variante),
                         * dann Filter bauen. Inferenz einmal je Update. */
                        double kTgt[PL_LPC_ORDER + 1];
                        const double* kSrc = l->kCur;
                        if (l->nnEnabled) {
                            lpc_formant_nn_k(l, l->kCur, kTgt,
                                             PL_LPC_UPDATE_SAMPLES);
                            kSrc = kTgt;
                        }
                        lpc_from_reflection(kSrc, aSm, l->order);
                    }
#else
                    lpc_from_reflection(l->kCur, aSm, l->order);
#endif

                    /* Bandwidth Expansion BEIDSEITIG: Derselbe gedaempfte Satz
                     * geht in Whitening und Forward-Filter. Frueher wirkte sie
                     * nur auf der Synthese-Seite; damit war die Kette nicht
                     * mehr invers und der Unterschied blieb als inter-
                     * harmonischer Muell uebrig. */
                    /* WP-70a: Praegestaerke als Pol-Daempfung. Bei mix = 0
                     * verschwinden alle Pole (A(z) = 1), die Kette ist dann
                     * exakt transparent - gleiche Latenz, keine Phasen-
                     * differenz, kein Kammfilter. */
                    gk = l->gammaCur * l->mixCur;
                    for (k2 = 1; k2 <= l->order; ++k2) {
                        aSm[k2] *= gk;
                        gk *= l->gammaCur * l->mixCur;
                    }

                    memcpy(l->aPrev, l->aCur,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    memcpy(l->aCur, aSm,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    active = 1;
                }
            }
        }
        l->lastActive = active;
        l->updLeft = PL_LPC_UPDATE_SAMPLES;
        lpc_store_coefs(l, l->aCur);
    }

    /* Inverse Filterung mit dem Satz, der fuer diesen Block gilt.
     *
     * Der Satz ist blockweise konstant und wechselt hart an der Blockgrenze.
     * Frueher wurde hier zwischen aPrev und aCur interpoliert. Das ist aber
     * NICHT die Interpolation der Huellkurve, sondern ein dritter Filter, den
     * der Synthesepfad nicht kennt: Whitening und Forward-Filter waren damit
     * nicht mehr invers, und der Unterschied blieb als interharmonischer Muell
     * im Ausgang (-61,9 dB). Mit blockweise demselben Satz auf beiden Seiten
     * faellt er auf -90,4 dB; der harte Wechsel selbst ist unhoerbar, weil die
     * Synthese ihn sample-genau mitmacht (lpc_sync_coefs). */
    {
        for (i = 0; i < nSamples; ++i) {
            for (ch = 0; ch < l->nChannels; ++ch) {
                const float* src = (in != NULL)
                    ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                    : NULL;
                const double raw = (src != NULL) ? (double)src[i] : 0.0;
                /* Pre-Emphasis: das gefilterte Signal hat einen flacheren
                 * Tilt, damit die Koeffizienten die Formanten abbilden und
                 * nicht den Grundton. Der Analyse-Ring speichert ebenfalls
                 * das vorverzerrte Signal. */
                const double x = raw - l->preAlpha * l->preState[ch];
                double e = x;
                int pos = l->invPos[ch];
                int kk;

                l->preState[ch] = raw;

                for (kk = 1; kk <= l->order; ++kk)
                    e -= l->aCur[kk] * l->invState[ch][(pos - (kk - 1)) & PL_LPC_STATE_MASK];
                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->invState[ch][pos] = x;
                l->invPos[ch] = pos;

                /* Im gemeinsamen Modus fuehrt die shared-Instanz den Ring. */
                if (l->shared == NULL)
                    l->win[ch][l->winPos] = (float)x;

                if (!isfinite(e))
                    e = 0.0;
                if (residual[ch] != NULL)
                    residual[ch][i] = (float)e;
            }
            if (l->shared == NULL) {
                l->winPos = (l->winPos + 1) % PL_LPC_WIN_SAMPLES;
                /* Fix (WP-48): Fuellstand des Analysefensters mitzaehlen. */
                if (l->winFill < PL_LPC_WIN_SAMPLES)
                    l->winFill++;
            }
        }
    }

    /* Eingangspegel fuer die Pegelkompensation nachfuehren. */
    if (in != NULL && in[0] != NULL) {
        const double c = 1.0 - exp(-(double)nSamples / (0.100 * l->sampleRate));
        double acc = 0.0;
        int k;
        for (k = 0; k < nSamples; ++k)
            acc += (double)in[0][k] * (double)in[0][k];
        acc = sqrt(acc / (double)nSamples);
        /* WP-75: Kaltstart. Stand der Eingangspegel bei 0 (Stille), beginnt ein
         * 100-ms-Fenster mit kurzen Zeitkonstanten (5 ms statt 100 ms). */
        if (!(l->rmsIn > 1.0e-5)) {
            l->rmsIn = acc;
            l->coldLeft = (int)(0.100 * l->sampleRate);
        } else {
            const double cIn = (l->coldLeft > 0)
                               ? (1.0 - exp(-(double)nSamples
                                            / (0.005 * l->sampleRate)))
                               : c;
            l->rmsIn += (acc - l->rmsIn) * cIn;
        }
        if (l->coldLeft > 0)
            l->coldLeft = (l->coldLeft > nSamples) ? l->coldLeft - nSamples : 0;
    }

    if (l->shared == NULL) {
        l->tAbs   += nSamples;
        l->updLeft -= nSamples;
        if (l->updLeft < 0)
            l->updLeft = 0;
    }
}

/* ---- 2b. Impulsantwort fuer den Formant-Shift-Pfad (WP-62) -------------- */
/* Baut die Impulsantwort der gesamten Synthesekette (Bandwidth-Expansion-IIR
 * -> De-Emphasis) und staucht sie danach in der Zeit:
 *
 *     h'(n) = h(alpha * n)      mit alpha = factor^(1 - formantShift)
 *
 * Eine Zeitstauchung um alpha verschiebt jeden Pol von p nach p^alpha, also
 * den Polwinkel von theta nach alpha*theta - der Formant wandert von F nach
 * alpha*F. alpha = 1 laesst ihn stehen (Formant-Erhalt), alpha = factor
 * laesst ihn mit der Tonhoehe mitwandern (Chipmunk). Das Resampling
 * geschieht linear zwischen den Stuetzstellen der ungestauchten Antwort.
 *
 * Nur die Frequenzlage aendert sich, nicht der Pegel: Die verkuerzte
 * Antwort traegt weniger Energie, die Pegelnachfuehrung (gainCur) faengt
 * das auf. */
static void lpc_build_ir(PL_Lpc* l, const double* aIn, double alpha)
{
    double fwdState[PL_LPC_ORDER];
    double* h = l->irScratch;
    double de = 0.0;
    int need, n, k;

    if (!isfinite(alpha) || alpha < 1.0)
        alpha = 1.0;
    if (alpha > 4.0)
        alpha = 4.0;

    need = (int)ceil(alpha * (double)(PL_LPC_IR_TAPS - 1)) + 2;
    if (need > PL_LPC_IR_SCRATCH)
        need = PL_LPC_IR_SCRATCH;

    memset(fwdState, 0, sizeof(fwdState));

    /* Ungestauchte Antwort auf einen Einheitsimpuls. */
    for (n = 0; n < need; ++n) {
        const double e = (n == 0) ? 1.0 : 0.0;
        double y = e;
        double yo;

        for (k = 1; k <= l->order; ++k)
            y += aIn[k] * fwdState[k - 1];
        if (!isfinite(y) || fabs(y) > 1.0e6)
            y = 0.0;

        for (k = l->order; k > 1; --k)
            fwdState[k - 1] = fwdState[k - 2];
        fwdState[0] = y;

        yo = y + l->preAlpha * de;
        de = isfinite(yo) ? yo : 0.0;

        h[n] = de;
    }

    /* Zeitstauchung h'(n) = h(alpha*n), linear interpoliert. */
    for (n = 0; n < PL_LPC_IR_TAPS; ++n) {
        const double pos = alpha * (double)n;
        if (pos >= (double)(need - 1)) {
            l->ir[n] = 0.0;
        } else {
            const int i0 = (int)floor(pos);
            const double fr = pos - (double)i0;
            l->ir[n] = h[i0] + (h[i0 + 1] - h[i0]) * fr;
        }
    }
    l->ir[PL_LPC_IR_TAPS - 1] = 0.0;
}

/* ---- 3. Forward-Filterung ---------------------------------------------- */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples)
{
    double a[PL_LPC_ORDER + 1];
    long long tAna;
    int i, ch, k, useIr = 0;

    if (l == NULL || !l->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    lpc_update_tracking(l);

    /* Erster Satz des Blocks; Zeitbezug = um die Latenz zurueck. Im gemeinsamen
     * Modus stammt die Uhr aus der gemeinsamen Analyse. */
    if (l->shared != NULL) {
        tAna = pl_lpc_shared_time(l->shared) - (long long)l->delay;
        (void)lpc_sync_coefs_shared(l, tAna);
        lpc_apply_coefs_shared(l, a);
    } else {
        tAna = l->tAbs - (long long)l->delay;
        (void)lpc_sync_coefs(l, tAna);
        lpc_apply_coefs(l, a);
    }

    /* WP-62: Bei formantShift < 1 wandert die Spektralhuelle mit der
     * Tonhoehe. Dann wird die Kette (Expansion -> De-Emphasis)
     * als gestauchte Impulsantwort nachgebildet und per FIR gefaltet; bei
     * formantShift = 1 bleibt der bisherige IIR-Pfad aktiv (billiger und
     * exakt das gemessene Verhalten).
     * Im FIR-Zweig bleibt der Satz blockweise konstant (die Impulsantwort
     * wird ohnehin pro Block gebaut); im IIR-Zweig zieht er pro Sample nach. */
    if (l->formantShift < 0.999) {
        const double fr = (isfinite(l->factor) && l->factor > 0.0)
                              ? l->factor : 1.0;
        lpc_build_ir(l, a, pow(fr, 1.0 - l->formantShift));
        useIr = 1;
    }

    /* Pegel-Glaettung: Koeffizient pro Sample. Der Gain wird aus dem
     * Verhaeltnis Eingang/Ausgang nachgefuehrt (100 ms), also mit der
     * Verzoegerung eines Blocks - das ist stabil und nicht hoerbar.
     * (Ein Nachfuehren pro Sample statt pro Block wurde gemessen und wieder
     * verworfen: kein Unterschied im Restmuell, -61,9 gegen -61,6 dB.) */
    {
        /* Im Kaltstart-Fenster regelt der Gewinn schnell (2 ms), danach
         * wieder traege (100 ms). Damit ist der Pegel nach Stille sofort da,
         * ohne dass ein falscher Startwert gesetzt werden muss. */
        const double gTau = (l->coldLeft > 0) ? 0.002 : 0.100;
        const double gCoef = 1.0 - exp(-1.0 / (gTau * l->sampleRate));
        double target = 1.0;
        if (l->rmsIn > 1.0e-7 && l->rmsOut > 1.0e-9) {
            target = l->rmsIn / l->rmsOut;
            /* WP-75: Das Whitening nimmt mit den schmaleren Polen (kein
             * Lag-Window mehr) bis zu rund 60 dB heraus. Die alte Grenze von
             * +-12 dB (0,25..4,0) konnte das nicht ausgleichen und liess beim
             * Blendenbeginn ein Loch von rund 17 dB stehen. Bereich wie im
             * "entfernen"-Zweig. */
            if (target < 1.0 / 1024.0) target = 1.0 / 1024.0;
            if (target > 1024.0)       target = 1024.0;
        }
        /* Fix (WP-48): waehrend Vorlauf/Blende den Regler anhalten. Sonst
         * laeuft er einer kurzen Ausgangs-Delle nach (+4 dB Burst, ~400 ms
         * Einschwingen). Im eingeschwungenen PRESERVE laeuft er normal. */
        if (!l->levelHold) {
            l->gainCur += (target - l->gainCur) * gCoef * (double)nSamples;
            if (l->gainCur < 1.0 / 1024.0) l->gainCur = 1.0 / 1024.0;
            if (l->gainCur > 1024.0)       l->gainCur = 1024.0;
        }
    }

    for (i = 0; i < nSamples; ++i) {
        /* IIR-Zweig: Satzwechsel sample-genau nachziehen (Analyse und Synthese
         * wechseln dann zur selben Signalzeit). Die Pruefung kostet einen
         * Vergleich; die teure Neuberechnung passiert nur beim Wechsel. */
        if (!useIr && i > 0) {
            const int changed = (l->shared != NULL)
                ? lpc_sync_coefs_shared(l, tAna + i)
                : lpc_sync_coefs(l, tAna + i);
            if (changed) {
                if (l->shared != NULL)
                    lpc_apply_coefs_shared(l, a);
                else
                    lpc_apply_coefs(l, a);
            }
        }

        for (ch = 0; ch < l->nChannels; ++ch) {
            const float* src = (residual != NULL)
                ? ((ch < nChannels && residual[ch] != NULL)
                       ? residual[ch] : residual[0])
                : NULL;
            double e = (src != NULL) ? (double)src[i] : 0.0;
            double yout = 0.0;

            /* WP-66: Alles unterhalb der gepitchten Grundfrequenz ist
             * Korn-Artefakt, Aliasing oder Subharmonik - keine musikalische
             * Information. Der Forward-Filter hat dort Resonanzen und wuerde
             * genau diesen Muell verstaerken ("Wind in der Roehre"), deshalb
             * wird er hier abgeschnitten. */
            if (l->trackCur > 0.0) {
                const double hp = l->tb0 * e + l->tb1 * l->trX1[ch]
                                + l->tb2 * l->trX2[ch]
                                - l->ta1 * l->trY1[ch] - l->ta2 * l->trY2[ch];
                l->trX2[ch] = l->trX1[ch];
                l->trX1[ch] = e;
                e = isfinite(hp) ? hp : 0.0;
                l->trY2[ch] = l->trY1[ch];
                l->trY1[ch] = e;
            }

            if (useIr) {
                /* Faltung des Residuals mit der gestauchten Impulsantwort.
                 * Die Ringposition zaehlt Samples, nicht Kanaele, deshalb
                 * wird sie nach der Kanalschleife weitergeschaltet. */
                double acc = 0.0;
                int idx = l->irPos;
                l->irHist[ch][idx] = e;
                for (k = 0; k < PL_LPC_IR_TAPS; ++k) {
                    acc += l->ir[k] * l->irHist[ch][idx];
                    if (--idx < 0)
                        idx += PL_LPC_IR_TAPS;
                }
                if (!isfinite(acc))
                    acc = 0.0;
                yout = acc * l->bweGain;
            } else {
                double y = e;
                double yo;
                int pos = l->fwdPos[ch];

                for (k = 1; k <= l->order; ++k)
                    y += a[k] * l->fwdState[ch][(pos - (k - 1)) & PL_LPC_STATE_MASK];

                if (!isfinite(y) || fabs(y) > 1.0e6)
                    y = 0.0;

                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->fwdState[ch][pos] = y;
                l->fwdPos[ch] = pos;

                /* De-Emphasis (Ruecknahme der Pre-Emphasis). Der frueher hier
                 * sitzende feste 75-Hz-Hochpass ist entfallen (siehe Dateikopf);
                 * der Schutz unterhalb f0 kommt vom Tracking-Hochpass oben. */
                yo = y * l->bweGain + l->preAlpha * l->deState[ch];
                l->deState[ch] = isfinite(yo) ? yo : 0.0;
                yout = l->deState[ch];
            }

            {
                double scaled = yout * l->gainCur;
                if (!isfinite(scaled))
                    scaled = 0.0;
                if (out[ch] != NULL)
                    out[ch][i] = (float)scaled;
                /* Pegel UNGESKALIERT messen (sonst Rueckkopplung im Regler). */
                if (ch == 0 && isfinite(yout))
                    l->accOut += yout * yout;
            }
        }
        if (useIr)
            l->irPos = (l->irPos + 1) % PL_LPC_IR_TAPS;
    }

    /* Ausgangspegel fuer die naechste Nachfuehrung ablegen. Beim Kaltstart
     * werden Ausgangspegel UND Gewinn sofort gesetzt: der Regler startet dann
     * pegelgleich statt ueber Sekunden nachzufahren (gemessen waren das
     * +16 dB Ueberschwinger ueber 2 s im PSYNC bzw. ein Loch im PSOLA). */
    {
        const double c = 1.0 - exp(-(double)nSamples / (0.100 * l->sampleRate));
        const double cFast = 1.0 - exp(-(double)nSamples / (0.005 * l->sampleRate));
        const double r = sqrt(l->accOut / (double)nSamples);
        if (l->coldLeft > 0) {
            /* Kaltstart: Ausgangspegel schnell nachziehen. Der Gewinn folgt
             * ueber seinen eigenen schnellen Koeffizienten (siehe oben). */
            if (r > 1.0e-9)
                l->rmsOut += (r - l->rmsOut) * cFast;
        } else {
            l->rmsOut += (r - l->rmsOut) * c;
        }
        l->accOut  = 0.0;
    }
}
