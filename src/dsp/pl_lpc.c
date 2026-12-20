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
#include "pl_simd_math.h"
#include "pl_fft.h"          /* WP-98: SpecWarp512 (reine C11-Fenster-FFT) */
#include "pl_formant.h"      /* WP-103: Cepstrum-Huelle fuer Cepstrum LPC */

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"   /* WP-75: neuronales Formant-Mapping */
#endif

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* =========================================================================
 * DSP-KONSTANTEN & SCHUTZSCHICHTEN (zentrale Uebersicht, WP-105)
 * -------------------------------------------------------------------------
 * Alle Zahlenwerte bleiben unveraendert; diese Sektion dokumentiert NUR, wo
 * welche Schutzschicht sitzt und warum sie existiert.
 *
 *  1) Analyse & Levinson-Stabilitaet
 *     PL_LPC_WNC 1e-4 (White-Noise-Correction), PL_LPC_EPS 1e-10,
 *     PL_LPC_MAX_COEF 10.0, Reflexionsklemmung |k| <= 0.999,
 *     Mindestenergie 1e-9 (sonst Identitaet).
 *  2) Cepstrum-LPC (WP-103/WP-111)
 *     PL_LPC_CEPS_GAMMA 0.999, PL_LPC_CEPS_SHELF_CAP_REL 0.35,
 *     PL_LPC_CEPS_ROLL_HZ 55, PL_LPC_CEPS_FLOOR_REL 3.0e-4,
 *     PL_LPC_CEPS_WNC 1e-5, PL_LPC_CEPS_FALLBACK_RAW_REL 0.10,
 *     PL_LPC_CEPS_FALLBACK_PRE_REL 0.015, PL_LPC_CEPS_FALLBACK_MAX_F0 1000,
 *     PL_LPC_CEPS_SMOOTH_STEADY_MS 30, PL_LPC_CEPS_SMOOTH_FAST_0MS 1.5,
 *     PL_LPC_CEPS_SMOOTH_FAST_LA 1.0, PL_LPC_CEPS_ERR_LO_DB 1.4,
 *     PL_LPC_CEPS_ERR_HI_DB 4.0, PL_LPC_CEPS_SHORT_WIN 1024,
 *     PL_LPC_CEPS_SHORT_ON_DB 2.0, PL_LPC_CEPS_SHORT_OFF_DB 1.2,
 *     PL_LPC_CEPS_SHORT_HOLD_UPD 8,
 *     PL_LPC_LOOKAHEAD_SEC 320/48000; Grundton-Untergrenze 60 Hz,
 *     Shelf-Untergrenze 1e-4, Pre-Emphasis-Betragsgang-Untergrenze 1e-4.
 *  3) Reflexions-Glaettung & Onset-Boost (WP-108)
 *     PL_LPC_KSMOOTH_MS 50, PL_LPC_KSMOOTH_ONSET_MS 14,
 *     PL_LPC_ONSET_BOOST_SEC 0.080, qualifizierter Snap nach 512 Samples;
 *     Pausen-Freeze -46 dBFS (0.005), Stille -55 dBFS (0.0018),
 *     Aktiv-Grenze -50 dBFS (0.003), Onset-Trigger 0.004 / 3.5x gegen die
 *     20-ms-EMA rmsIn, Quiet-Floor 0.0005 bei rmsInPeak < 0.006.
 *  4) Adaptive Bandwidth Expansion (symmetric + hochtonabhaengig)
 *     PL_LPC_BWE_BASE 1.00, PL_LPC_BWE_SLOPE 0.02, PL_LPC_BWE_MIN 0.95;
 *     Quell-f0 > 220 Hz, WP-104-Rampe 0.05..0.19, 3 ms ab / 20 ms auf.
 *  5) Formant-Depth-Mixkurve
 *     PL_LPC_MIX_CURVE_ALPHA 0.025, Glaettung 20 ms.
 *  6) SpecWarp512
 *     PL_LPC_WARP_FFT_N 512, Untergrenze 1e-6, Klemmung 0.992,
 *     Gewinn [0.35, 2.5], EMA 25 ms, bweGain [0.15, 4.0].
 *  7) Formant-Shift-FIR
 *     PL_LPC_IR_TAPS 512, 32-Tap-Hann-Auslauf, alpha [0.25, 4.0].
 *  8) Tracking-Hochpass
 *     PL_LPC_TRACK_RATIO 0.85, weiche Blende bei |log2(f)| in
 *     [0.015, 0.060], 20 ms Blende, 2 % Hysterese.
 *  9) Pegelregler & burstGain-Limiter
 *     Stille-Hysterese 0.006 / 0.0005, Flanken 2.2x / 0.45x,
 *     Kaltstart 250 ms, Zeitkonstanten 40 / 100 ms, Burst-Deckel 2.0x
 *     mit WP-104-15-ms-rmsInBurst, 8-Sample-Abfallrampe, 12 ms Erholung.
 * 10) Formant-NN
 *     Voiced-Blende 9 ms / 35 ms, gRatio [0.15, 3.0].
 * ========================================================================= */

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

/* C3: Abtastraten-Skala: 1 bis 54 kHz (bit-identisch), 2 bis 108 kHz,
 * 4 darueber. Alle zeitbezogenen Fenster-/Hop-/IR-Groessen skalieren damit. */
static int lpc_sr_scale(double sampleRate)
{
    if (sampleRate > 108000.0) return 4;
    if (sampleRate > 54000.0)  return 2;
    return 1;
}

/* WP-62: Laenge der Impulsantwort fuer den Formant-Shift-Pfad. 512 Taps
 * (10,7 ms) reichen, damit die Resonanzen einschwingen; nur aktiv, wenn
 * formantShift != 1.0. */
#define PL_LPC_IR_TAPS   ( 512 )
#define PL_LPC_IR_MAX_TAPS ( PL_LPC_IR_TAPS * 4 )
/* Die Impulsantwort wird VOR der Zeitstauchung berechnet und muss deshalb
 * alpha-mal so lang sein (alpha <= 4 bei zwei Oktaven Up-Pitch und
 * formantShift = 0). 4*511+2 abgedeckt. */
#define PL_LPC_IR_SCRATCH ( PL_LPC_IR_TAPS * 4 + 4 )

/* WP-98: Spektral-Warp ueber die inverse Huellkurve |1/A|. 512 Punkte
 * (Fensterlaenge) reichen fuer die Formantaufloesung und halten den
 * Rechenaufwand bei ~5,6 us je Frame (Standard-SIMD-IIR, kein FIR). */
#define PL_LPC_WARP_FFT_N  ( 512 )
#define PL_LPC_WARP_FFT_N2 ( PL_LPC_WARP_FFT_N / 2 )

/* WP-68: Zeitkonstante, mit der die Reflexionskoeffizienten geglaettet werden.
 * 50 ms daempft das Zittern der Pole (gemessen: Koeffizienten-Jitter 0,053 bei
 * 2 % Rauschen im Vokal gegen 0,0003 ohne), ohne Vokalwechsel zu verschmieren. */
#define PL_LPC_KSMOOTH_MS        ( 50.0 )
/* WP-108: Fast attack smoothing (14 ms over 80 ms) + qualified onset snap
 * after 10.7 ms (512 samples @ 48 kHz) once real attack energy enters the
 * analysis window, plus -46 dBFS pause-freeze against room-noise drift. */
#define PL_LPC_KSMOOTH_ONSET_MS  ( 14.0 )
#define PL_LPC_ONSET_BOOST_SEC   ( 0.080 )
#define PL_LPC_PAUSE_FREEZE_RMS  ( 0.005 )
#define PL_LPC_SNAP_DELAY_SEC    ( 512.0 / 48000.0 )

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
/* Paket S.1: Pausen-Freeze-Schwelle (-50 dBFS) fuer die LPC-Pegel-Nachfuehrung.
 * Verhindert Hochregeln auf Zimmer-/Mikrofonrauschen zwischen Staccato-Silben. */
#define PL_LPC_GAIN_ACTIVE_RMS ( 0.003 )

/* WP-103: vorallokierter Arbeitsbereich fuer die Cepstrum-geführte
 * Autokorrelation (nur in create/prepare/attach_shared allokiert, nie im
 * Audio-Pfad). Im 16-Stimmen-Chor existiert genau eine Instanz in PL_LpcShared. */
typedef struct {
    void*         rfft;
    PL_Formant*   formant;
    double        sampleRate;
    int           nFft;       /* C3: winLen (2048 * srScale) */
    int           n2;
    float*        preH;
    float*        invPreH;
    float*        td;
    float_complex* fd;
    float*        rawMag;
    float*        env;
    /* Task 2: langes Cepstrum-Fenster ohne 0,08-Sockel (Hann-Form). */
    double*       hannLong;
    /* WP-111: Fehlergesteuerte Cepstrum-Glaettung (vorallokiert). */
    float*        envCurDb;
    float*        envNewDb;
    int           envCurValid;
    double        lastErrDb;
    double        lastSmoothC;
    /* Task 3: Hysterese fuer den Wechsel LONG <-> SHORT. */
    int           useShortWin;
    int           shortHoldLeft;
    int           winSwitchedToLong;
    int           prevLifterLen;
    int           prevPeakWin;
    int           geomChanged;
} PL_LpcCepsWork;

/* WP-103/WP-111: Konstanten der Cepstrum-LPC-Stufe (gemessen auf E4/G4/Glide
 * und am Sprachkorpus). Da die Cepstrum-Lifterung Nadelpole bereits vor der
 * Levinson-Loesung ausschliesst, genuegt bei Shift ein sanftes gamma = 0,999
 * (statt 0,975). Die adaptive 1024-Sample-Kurzfenster-Glaettung greift nur
 * bei Cepstrum LPC und hohem Huellen-Fehler (Formantbewegung). */
#define PL_LPC_CEPS_GAMMA            ( 0.999 )
#define PL_LPC_CEPS_SHELF_CAP_REL    ( 0.35f )
#define PL_LPC_CEPS_ROLL_HZ          ( 55.0 )
#define PL_LPC_CEPS_FLOOR_REL        ( 3.0e-4 )
#define PL_LPC_CEPS_WNC              ( 1.0e-5 )
/* Task 1: gehaerteter lokaler Fallback ohne externen Detektor. Die doppelte
 * Schwelle (Roh- und Pre-Emphasis-Pegel) unterdrueckt Hamming-Seitenkeulen;
 * die weiche Obergrenze ersetzt die frühere 450-Hz-Klippe. */
#define PL_LPC_CEPS_FALLBACK_RAW_REL ( 0.10f )
#define PL_LPC_CEPS_FALLBACK_PRE_REL ( 0.015f )
#define PL_LPC_CEPS_FALLBACK_MAX_F0  ( 1000.0f )
#define PL_LPC_CEPS_SMOOTH_STEADY_MS ( 30.0 )
#define PL_LPC_CEPS_SMOOTH_FAST_0MS  ( 1.5 )
#define PL_LPC_CEPS_SMOOTH_FAST_LA   ( 1.0 )
#define PL_LPC_CEPS_ERR_LO_DB        ( 1.4 )
#define PL_LPC_CEPS_ERR_HI_DB        ( 4.0 )
#define PL_LPC_CEPS_SHORT_WIN        ( 1024 )
/* Task 3: Hysterese und Mindesthaltezeit fuer das kurze Cepstrum-Fenster.
 * 8 Updates = 21,3 ms bei 48/96/192 kHz (updSamples skaliert mit). */
#define PL_LPC_CEPS_SHORT_ON_DB      ( 2.0 )
#define PL_LPC_CEPS_SHORT_OFF_DB     ( 1.2 )
#define PL_LPC_CEPS_SHORT_HOLD_UPD   ( 8 )
#define PL_LPC_LOOKAHEAD_SEC         ( 320.0 / 48000.0 )

/* WP-111: Nominaler Lookahead in Samples (~6,67 ms @ 48 kHz). Reine Mathematik,
 * keine Allokation; einzige Wahrheit fuer Delay-Ring und Latenz. */
int pl_lpc_lookahead_samples(double sampleRate)
{
    int n;
    if (!(sampleRate > 0.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    n = (int)lround(sampleRate * PL_LPC_LOOKAHEAD_SEC);
    if (n < 64) n = 64;
    if (n > 2048) n = 2048;
    return n;
}

/* Pre-Emphasis-Betragsgang |1 - preAlpha * e^(-jw)| einmalig vorberechnen
 * (spart alle cos/sqrt im Audio-Pfad). Gemeinsam genutzt von create und
 * update_sr. */
static void lpc_ceps_destroy(PL_LpcCepsWork** wp);

static void lpc_ceps_build_preemph_lut(PL_LpcCepsWork* w, double sr)
{
    const int n = w->nFft;
    const int n2 = w->n2;
    const double preAlpha = pl_lpc_preemphasis_alpha(sr);
    int k;
    for (k = 0; k <= n2; ++k) {
        const double om = 2.0 * PL_LPC_PI * (double)k / (double)n;
        double h = sqrt(1.0 + preAlpha * preAlpha - 2.0 * preAlpha * cos(om));
        if (h < 1.0e-4)
            h = 1.0e-4;
        w->preH[k]    = (float)h;
        w->invPreH[k] = (float)(1.0 / h);
    }
}

static PL_LpcCepsWork* lpc_ceps_create(double sampleRate)
{
    PL_LpcCepsWork* w;
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    const int n = PL_LPC_WIN_SAMPLES * lpc_sr_scale(sr);
    const int n2 = n / 2;
    int k;

    w = (PL_LpcCepsWork*)calloc(1, sizeof(*w));
    if (w == NULL)
        return NULL;
    w->nFft = n;
    w->n2 = n2;
    w->preH    = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->invPreH = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->td      = (float*)calloc((size_t)n, sizeof(float));
    w->fd      = (float_complex*)calloc((size_t)(n2 + 1), sizeof(float_complex));
    w->rawMag  = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->env     = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->hannLong = (double*)calloc((size_t)n, sizeof(double));
    w->envCurDb = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    w->envNewDb = (float*)calloc((size_t)(n2 + 1), sizeof(float));
    if (w->preH == NULL || w->invPreH == NULL || w->td == NULL
        || w->fd == NULL || w->rawMag == NULL || w->env == NULL
        || w->hannLong == NULL || w->envCurDb == NULL || w->envNewDb == NULL
        || !pl_rfft_create(&w->rfft, n)) {
        lpc_ceps_destroy(&w);
        return NULL;
    }
    w->formant = pl_formant_create(n, 1);
    if (w->formant == NULL) {
        lpc_ceps_destroy(&w);
        return NULL;
    }
    pl_formant_set_sample_rate(w->formant, (float)sr);
    w->sampleRate = sr;

    lpc_ceps_build_preemph_lut(w, sr);
    /* Task 2: asymmetrische Hann-Form (75-%-Spitze) ohne 0,08-Sockel,
     * exakt dieselbe Flankenform wie lpc_fill_hamming(). */
    {
        const int peak = (n * 3) / 4;
        for (k = 0; k < n; ++k) {
            double t;
            if (k <= peak)
                t = (peak > 0) ? ((double)k / (double)peak) : 1.0;
            else
                t = (n - 1 > peak)
                    ? ((double)(n - 1 - k) / (double)(n - 1 - peak)) : 0.0;
            w->hannLong[k] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
        }
    }
    return w;
}

static void lpc_ceps_destroy(PL_LpcCepsWork** wp)
{
    if (wp == NULL || *wp == NULL)
        return;
    pl_rfft_destroy(&(*wp)->rfft);
    pl_formant_destroy(&(*wp)->formant);
    free((*wp)->preH);
    free((*wp)->invPreH);
    free((*wp)->td);
    free((*wp)->fd);
    free((*wp)->rawMag);
    free((*wp)->env);
    free((*wp)->hannLong);
    free((*wp)->envCurDb);
    free((*wp)->envNewDb);
    free(*wp);
    *wp = NULL;
}

static void lpc_ceps_update_sr(PL_LpcCepsWork* w, double sampleRate)
{
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;

    if (w == NULL || w->sampleRate == sr)
        return;
    w->sampleRate = sr;
    if (w->formant != NULL)
        pl_formant_set_sample_rate(w->formant, (float)sr);
    lpc_ceps_build_preemph_lut(w, sr);
}

/* C3: (Neu-)Aufbau des Cepstrum-Arbeitsbereichs passend zu winLen/srScale. */
static int lpc_ceps_ensure(PL_LpcCepsWork** wp, double sampleRate)
{
    double sr = (sampleRate > 0.0 && isfinite(sampleRate)) ? sampleRate : 48000.0;
    int wantN = PL_LPC_WIN_SAMPLES * lpc_sr_scale(sr);

    if (wp == NULL)
        return 0;
    if (*wp == NULL || (*wp)->nFft != wantN) {
        lpc_ceps_destroy(wp);
        *wp = lpc_ceps_create(sr);
        return (*wp != NULL) ? 1 : 0;
    }
    lpc_ceps_update_sr(*wp, sr);
    return 1;
}

/* WP-111: Setzt den Cepstrum-Arbeitsbereich auf den Reset-Zustand zurueck. */
static void lpc_ceps_reset(PL_LpcCepsWork* w)
{
    if (w == NULL)
        return;
    memset(w->envCurDb, 0, (size_t)(w->n2 + 1) * sizeof(float));
    memset(w->envNewDb, 0, (size_t)(w->n2 + 1) * sizeof(float));
    w->envCurValid = 0;
    w->lastErrDb = 0.0;
    w->lastSmoothC = 1.0;
    w->useShortWin = 0;
    w->shortHoldLeft = 0;
    w->winSwitchedToLong = 0;
    w->prevLifterLen = 0;
    w->prevPeakWin = 0;
    w->geomChanged = 0;
    if (w->formant != NULL)
        pl_formant_reset(w->formant);
}

/* WP-111: Bandgrenzen 200..6000 Hz als FFT-Bin-Index. */
static void lpc_ceps_band_bins(int n2, double df, int* lo, int* hi)
{
    int kLo = (int)ceil(200.0 / df);
    int kHi = (int)floor(6000.0 / df);
    if (kLo < 0) kLo = 0;
    if (kHi > n2) kHi = n2;
    if (kHi < kLo) kHi = kLo;
    *lo = kLo;
    *hi = kHi;
}

/* Schreibt die aus der pitch-adaptiven Cepstrum-Huelle abgeleitete
 * Autokorrelation in `acf[0..order]`. Allokationsfrei, Audio-Thread-sicher. */
static void lpc_ceps_refine_acf(PL_LpcCepsWork* w, const double* tmp,
                                int n, int order, double sampleRate,
                                double* acf, int allowLowShelf,
                                int extF0Valid, double extF0Hz, int extVoiced)
{
    const int nFft = w->nFft;
    const int n2   = w->n2;
    const double sr = (sampleRate > 0.0 && isfinite(sampleRate))
                        ? sampleRate : 48000.0;
    const double df = sr / (double)nFft;
    const float* fenv;
    float rawMagMax = 0.0f;
    float fdMagMax = 0.0f;
    float ref;
    int k, bFirst = -1;

    if (w == NULL || w->rfft == NULL || w->formant == NULL || tmp == NULL || acf == NULL)
        return;

    for (k = 0; k < nFft; ++k)
        w->td[k] = (k < n) ? (float)tmp[k] : 0.0f;
    pl_rfft_forward(w->rfft, w->td, w->fd);

    /* Betragsspektrum im Rohbereich (Pre-Emphasis herausgerechnet), damit
     * pl_formant exakt dieselbe Huelle schaetzt wie im Phase Vocoder.
     * Task 1: parallel den Pre-Emphasis-Spitzenpegel merken, damit der
     * lokale Fallback Hamming-Seitenkeulen im Tiefton nicht mit einem echten
     * Teilton verwechselt. */
    for (k = 0; k <= n2; ++k) {
        const float re = crealf(w->fd[k]);
        const float im = cimagf(w->fd[k]);
        const float fm = sqrtf(re * re + im * im);
        const float rm = fm * w->invPreH[k];
        w->rawMag[k] = rm;
        if (k >= 2 && rm > rawMagMax)
            rawMagMax = rm;
        if (k >= 2 && fm > fdMagMax)
            fdMagMax = fm;
    }
    if (!(rawMagMax > 1.0e-9f))
        return;

    /* Task 1: Grundton fuer die pitch-adaptive Geometrie und das kontrollierte
     * Tiefton-Regal. Bevorzugt der externe Detektor; ohne ihn laeuft der
     * gehaertete lokale Fallback (doppelte Schwelle, weiche Obergrenze). */
    {
        float f0Est = 0.0f;
        if (extF0Valid != 0) {
            if (extVoiced != 0 && isfinite(extF0Hz) && extF0Hz >= 40.0) {
                f0Est = (float)extF0Hz;
                bFirst = (int)lround(extF0Hz / df);
                if (bFirst < 2)
                    bFirst = 2;
                if (bFirst > n2 - 1)
                    bFirst = n2 - 1;
            } else {
                /* Unvoiced (Zischlaut/Atem): feste Geometrie, kein Shelf. */
                f0Est = 0.0f;
                bFirst = -1;
            }
        } else {
            for (k = 2; k < n2; ++k) {
                if ((double)k * df < 60.0)
                    continue;
                if (w->rawMag[k] >= rawMagMax * PL_LPC_CEPS_FALLBACK_RAW_REL
                    && w->rawMag[k] * w->preH[k]
                           >= fdMagMax * PL_LPC_CEPS_FALLBACK_PRE_REL
                    && w->rawMag[k] >= w->rawMag[k - 1]
                    && w->rawMag[k] >= w->rawMag[k + 1]) {
                    bFirst = k;
                    break;
                }
            }
            f0Est = (bFirst > 0) ? (float)((double)bFirst * df) : 0.0f;
            if (f0Est > PL_LPC_CEPS_FALLBACK_MAX_F0) {
                f0Est = 0.0f;
                bFirst = -1;
            }
        }
        pl_formant_set_f0(w->formant, f0Est);
        {
            const int curLifter = pl_formant_lifter_len(w->formant);
            const int curPeak   = pl_formant_peak_win(w->formant);
            w->geomChanged = (w->prevLifterLen > 0
                              && (curLifter != w->prevLifterLen
                                  || curPeak != w->prevPeakWin)) ? 1 : 0;
            w->prevLifterLen = curLifter;
            w->prevPeakWin   = curPeak;
        }
    }
    pl_formant_estimate(w->formant, 0, w->rawMag);
    fenv = pl_formant_envelope(w->formant, 0);
    if (fenv == NULL)
        return;

    ref = pl_formant_envelope_scale(w->formant, 0);
    for (k = 0; k <= n2; ++k)
        w->env[k] = fenv[k];

    /* Kontrolliertes Tiefton-Regal unter dem tiefsten Teilton: haelt den
     * Bass straff und voll, verhindert aber das 50-Hz-De-Emphasis-Droehnen.
     * WP-111: nur bei Down-Pitch/unisono (allowLowShelf); beim Up-Pitch
     * entfaellt der -9-dB-Deckel wie im Phase Vocoder. */
    if (allowLowShelf && bFirst > 1 && ref > 1.0e-9f) {
        float shelf = w->env[bFirst];
        const float cap = ref * PL_LPC_CEPS_SHELF_CAP_REL;
        if (shelf > cap)
            shelf = cap;
        for (k = 0; k < bFirst; ++k) {
            const double fHz = (double)k * df;
            const float roll = (fHz < PL_LPC_CEPS_ROLL_HZ)
                               ? (float)(fHz / PL_LPC_CEPS_ROLL_HZ) : 1.0f;
            float tgt = shelf * roll;
            if (tgt < ref * 1.0e-4f)
                tgt = ref * 1.0e-4f;
            w->env[k] = tgt;
        }
    }

    /* WP-111: normierte (mean-zero) dB-Huelle im Band 200..6000 Hz und
     * Huellen-Fehler gegen den letzten gueltigen Stand. */
    {
        const double refd = (ref > 1.0e-12f) ? (double)ref : 1.0;
        double mean = 0.0;
        int kLo, kHi, cnt;
        lpc_ceps_band_bins(n2, df, &kLo, &kHi);
        for (k = 0; k <= n2; ++k) {
            double e = (double)w->env[k] / refd;
            if (e < 1.0e-4)
                e = 1.0e-4;
            w->envNewDb[k] = (float)(20.0 * log10(e));
        }
        cnt = kHi - kLo + 1;
        if (cnt < 1) cnt = 1;
        for (k = kLo; k <= kHi; ++k)
            mean += (double)w->envNewDb[k];
        mean /= (double)cnt;
        for (k = 0; k <= n2; ++k)
            w->envNewDb[k] = (float)((double)w->envNewDb[k] - mean);
        if (w->envCurValid) {
            double sum = 0.0;
            for (k = kLo; k <= kHi; ++k) {
                const double d = (double)w->envNewDb[k]
                               - (double)w->envCurDb[k];
                sum += d * d;
            }
            w->lastErrDb = sqrt(sum / (double)cnt);
        } else {
            w->lastErrDb = 0.0;
        }
    }

    /* Huelle zurueck in den Pre-Emphasis-Raum ueberfuehren, damit 1/A * DeEmph
     * exakt der rohen Cepstrum-Huelle entspricht; |E_pre|^2 -> IRFFT -> ACF. */
    {
        const double flBase = (double)ref * PL_LPC_CEPS_FLOOR_REL;
        for (k = 0; k <= n2; ++k) {
            double e = (double)w->env[k];
            double ePre;
            if (e < flBase)
                e = flBase;
            ePre = e * (double)w->preH[k];
            w->fd[k] = cmplxf((float)(ePre * ePre), 0.0f);
        }
    }

    pl_rfft_backward(w->rfft, w->fd, w->td);
    if (isfinite(w->td[0]) && w->td[0] > 1.0e-18f) {
        for (k = 0; k <= order; ++k)
            acf[k] = (double)w->td[k];
        acf[0] *= (1.0 + PL_LPC_CEPS_WNC);
        acf[0] += PL_LPC_EPS;
    }
}

struct PL_Lpc {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    int    delay;
    /* WP-62-Rest: wirksame Filterordnung (4..PL_LPC_ORDER). Die Arrays unten
     * sind auf PL_LPC_ORDER dimensioniert; `order` begrenzt nur die Schleifen. */
    int    order;
    /* C3: zeitkonstante, SR-skalierte Groessen (1x bei <= 54 kHz). */
    int    srScale;
    int    winLen;
    int    shortWin;
    int    updSamples;
    int    irTaps;
    int    irScratchLen;
    int    warpFftN;
    int    warpFftN2;

    /* Analysefenster-Ring (Eingang) je Kanal. */
    float* win[2];
    int    winPos;
    /* Fix (WP-48): Anzahl bereits in den Ring geschriebener Samples seit dem
     * letzten Reset, gedeckelt auf PL_LPC_WIN_SAMPLES. Solange < Fenster, ist
     * die Autokorrelation auf einem unvollstaendigen (zum Reset hin stummen)
     * Fenster und wird NICHT ausgewertet - sonst entstehen aus 256 von 2048
     * Samples Koeffizienten an der Stabilitaetsgrenze (max|a| ~ 1,0). */
    int    winFill;

    /* Aktuelle Koeffizienten (Praediktor, a[1..order]). */
    double aCur[PL_LPC_ORDER + 1];

    /* Koeffizienten-Historie fuer den Zeitbezug (nur allokiert wenn shared == NULL). */
    double       (*aHist)[PL_LPC_ORDER + 1];
    double       (*kHist)[PL_LPC_ORDER + 1];
    double*        rmsHist;
    /* WP-104: zeitgleiche 15-ms-Peak-Hold-Huelle fuer die Burst-Referenz. */
    double*        rmsBurstHist;
    unsigned char* kValidHist;
    long long*     histTime;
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
    /* Paket F.1b: Onset-Beschleunigung der Reflexionskoeffizienten. */
    int    kOnsetBoostLeft;
    double rmsPrevBlock;
    int    wasQuiet;
    int    wasDeepSilence;
    int    snapNextEst;
    /* WP-108: aktueller Block-RMS und Alter des letzten Onsets (Samples). */
    double blockRmsCur;
    int    onsetAge;

    /* WP-75: 1 = Netzvorhersage anwenden (Choice "bewahren (NN)").
     * Reine Konfiguration, im Control-Thread gesetzt. */
    int    nnEnabled;
    /* WP-103: 1 = Cepstrum-geführte LPC-Huelle (Choice "Cepstrum LPC"). */
    int    cepstrumEnabled;
    /* Task 1: externer Detektor-f0 und Stimmhaftigkeit fuer Cepstrum LPC. */
    double extF0Hz;
    int    extVoiced;
    int    extF0Valid;
    /* WP-111: 1 = zentrierter Lookahead aktiv (ueberlebt reset()). */
    int    lookaheadEnabled;
    double* hammingShort0;
    double* hammingShortLA;
    /* Paket H: gewaehltes Formant-NN-Modell (Index in PL_FNN_MODELS). */
    int    nnModel;
    /* Paket D.3: Voiced-Gate fuer NN-Korrektur (1 = aktiv, 0 = weich -> Source). */
    int    nnVoiced;
    double nnBlend;

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    /* WP-75: Zustand der neuronalen Formant-Korrektur (Glaettung der Ziel-k).
     * Nur vorhanden, wenn der Build das Modell enthaelt; sonst ist der
     * Koeffizientenpfad bit-identisch zum Bestand. */
    PL_FormantNN nn;
    float        nnOutK[PL_FNN_K_COUNT];
#endif

    /* Filterzustaende (Ringpuffer statt Shift-Schleife). WP-88c: Die Ringe
     * liegen doppelt (gespiegelt), damit ein zusammenhaengendes SIMD-Dot ohne
     * Maskierung ueber die Wrap-Grenze lesen kann. */
    double invState[2][2 * PL_LPC_STATE_RING]; /* letzte Eingangssamples     */
    double fwdState[2][2 * PL_LPC_STATE_RING]; /* letzte Ausgangssamples     */
    int    invPos[2];
    int    fwdPos[2];
    double preState[2];                     /* x[n-1] fuer Pre-Emphasis      */
    double preAlpha;                        /* WP-75: alpha aus der Rate     */
    double deState[2];                      /* y[n-1] fuer De-Emphasis       */
    /* Paket S.2, Fix 2: vorallokierter Blockpuffer fuer die UNskalierte
     * Forward-Filterung. Pass 1 schreibt hier hinein, misst den exakten
     * Block-RMS, dann skaliert Pass 2 mit dem im selben Block nachgefuehrten
     * Pegel. Keine Allokation im Audio-Thread. */
    double* synBuf[2];

    long long tAbs;         /* Sample-Zeit der Analyse                        */
    int    updLeft;         /* Samples bis zur naechsten Koeffizientenschaetzung */
    int    lastActive;

    /* Pegelkompensation: Die Kette (Whitening + Forward) ist rechnerisch
     * pegelneutral, mit blockweise konstanten Koeffizienten aber nicht exakt.
     * Gemessen waren es 6 dB Verlust (WP-61), deshalb wird das Verhaeltnis
     * Eingangs- zu Ausgangspegel langsam nachgefuehrt. */
    double rmsIn;
    /* WP-104: 15-ms-Peak-Hold der Block-RMS als Burst-Referenz (Glottis-
     * Pulse auf tiefen Stimmen sollen keinen falschen Limiter ausloesen). */
    double rmsInBurst;
    double rmsInPrev;
    double rmsInPeak;
    double rmsOut;
    double gainCur;
    /* Paket S.2: separate Ausgangssperre gegen Attack-Ausbrueche. Sie skaliert
     * NUR den aktuellen Block nach unten (<=1.0) und laesst gainCur unberuehrt,
     * damit die Pegel-Nachfuehrung (S1/S2b/S3a) unveraendert bleibt. Schnelle
     * Erholung (~8 ms), damit ein Sibilant den folgenden Vokal nicht duckt. */
    double burstGain;
    double accOut;          /* Energie des gerade erzeugten Ausgangs        */
    /* WP-75: Kaltstart nach Stille. Die Pegel-EMAs standen dann bei 0 und der
     * Regler fuhr aus dem Nichts ueber Sekunden nach - hoerbar als
     * +17-dB-Ueberschwinger (Pitch-Sync FFT) bzw. als Loch (PSOLA). Statt
     * eines harten Sprungs (der bei Fensterlatenz mit falschen Werten feuert)
     * laufen EMAs und Regler in diesem Fenster mit kurzen Zeitkonstanten;
     * danach gilt wieder die normale, langsame Nachfuehrung. */
    int    coldLeft;        /* Samples bis zum Ende des Kaltstart-Fensters */
    int    onsetHoldLeft;   /* Haltezeit nach Stille (30 ms), bis rmsOut eingeschwungen ist */
    int    gainActive;      /* Hysterese fuer -50-dBFS-Pausen-Freeze */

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
    /* WP-98: direkte Formant-Skalierung (1.0 = neutral), wirkt im IIR-Pfad. */
    double formantScale;
    /* WP-99e: geglaetteter Spektral-Warp. kWarpCur haelt die
     * Reflexionskoeffizienten des gewarpten Praediktors, damit
     * lpc_spec_warp() den Satz nicht mehr blockweise hart in aRev
     * umschaltet (Umschalt-Transienten auf Nadelpolen). */
    double kWarpCur[PL_LPC_ORDER + 1];
    double warpGainCur;
    int    kWarpValid;
    /* WP-99e: geschaetzte Quell-f0 (f0Out / factor). Treibt den
     * Hochton-Zuschlag der Bandwidth Expansion. */
    double sourceF0Hz;
    /* FIR-Pfad fuer ratio != 1 (Impulsantwort + Eingangshistorie).
     * WP-88c: auch hier ein gespiegelter Doppelring fuer das SIMD-Dot. */
    double* ir;
    double* irHist[2];
    int    irPos;
    /* Ungestauchte Impulsantwort als Zwischenschritt. */
    double* irScratch;

    /* WP-98: vorallokierter Spektral-Warp-Arbeitsbereich (nur create/prepare).
     * warpRfft == NULL -> neutraler Fallback, nie Alloc im Audio-Pfad. */
    void*          warpRfft;
    float*         warpTd;
    float_complex* warpFd;
    float*         warpSpec;

    /* WP-66: Tracking-Hochpass vor dem Forward-Filter. */
    double trackHz;                 /* gewuenschte Grenzfrequenz, 0 = aus     */
    double trackCur;                /* aktuell gesetzte Grenzfrequenz         */
    double trackMix;                /* geglaettete Blende 0..1 (kein Plopp)   */
    double trackMixTarget;          /* Zielblende 0..1 aus |log2(factor)|     */
    double tb0, tb1, tb2, ta1, ta2;
    double trX1[2], trX2[2], trY1[2], trY2[2];

    /* Scratch. */
    double acf[PL_LPC_ORDER + 1];
    double* tmp;
    double* hamming;
    /* WP-103: vorallokierter Cepstrum-Arbeitsbereich (nur ungeteilt; bei
     * shared != NULL freigegeben, damit genau eine Instanz im Pool liegt). */
    PL_LpcCepsWork* ceps;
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
    /* C3: zeitkonstante, SR-skalierte Groessen (1x bei <= 54 kHz). */
    int    srScale;
    int    winLen;
    int    shortWin;
    int    updSamples;

    /* Analysefenster-Ring (pre-emphasiert) je Kanal. */
    float* win[2];
    int    winPos;
    int    winFill;
    double preState[2];
    double preAlpha;                        /* WP-75: alpha aus der Rate     */

    /* Geglaettete Reflexionskoeffizienten und aktueller ungedaempfter Satz. */
    double kCur[PL_LPC_ORDER + 1];
    int    kValid;
    /* Paket F.1b: Onset-Beschleunigung der Reflexionskoeffizienten. */
    int    kOnsetBoostLeft;
    double rmsPrevBlock;
    int    wasQuiet;
    int    wasDeepSilence;
    int    snapNextEst;
    /* WP-108: Block-RMS, Onset-Alter und Spitzenpegel fuer den Pausen-Freeze. */
    double blockRmsCur;
    int    onsetAge;
    double rmsInPeak;
    double aCur[PL_LPC_ORDER + 1];

    /* Koeffizienten-Historie mit Zeitstempel, Reflexionskoeffizienten und Eingangs-RMS. */
    double        aHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];
    double        kHist[PL_LPC_HISTORY][PL_LPC_ORDER + 1];
    double        rmsHist[PL_LPC_HISTORY];
    /* WP-104: zeitgleiche 15-ms-Peak-Hold-Huelle (siehe PL_Lpc). */
    double        rmsBurstHist[PL_LPC_HISTORY];
    unsigned char kValidHist[PL_LPC_HISTORY];
    long long     histTime[PL_LPC_HISTORY];
    int           histPos;
    double        rmsIn;
    double        rmsInBurst;

    long long tAbs;
    int    updLeft;
    int    lastActive;

    double acf[PL_LPC_ORDER + 1];
    double* tmp;
    double* hamming;
    /* WP-111: adaptive Kurzfenster fuer Cepstrum LPC. */
    double* hammingShort0;
    double* hammingShortLA;
    int    lookaheadEnabled;
    int    allowLowShelf;
    /* Task 1: externer Detektor-f0 und Stimmhaftigkeit fuer Cepstrum LPC. */
    double extF0Hz;
    int    extVoiced;
    int    extF0Valid;
    /* WP-103: Cepstrum-LPC fuer die gemeinsame Analyse (einmal pro Pool). */
    int    cepstrumEnabled;
    PL_LpcCepsWork* ceps;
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

/* WP-108: Freeze LPC reflection updates during silence/room-noise pauses so
 * microphone noise (-67..-52 dBFS) does not flatten kCur before the next
 * vocal onset. Never blocks the initial cold-start estimate (!kValid) and
 * preserves a -66 dBFS floor for quiet synthetic signals (rmsInPeak < 0.006). */
static int lpc_is_paused(double blockRms, double rmsIn,
                         double rmsInPeak, int kValid)
{
    const double gate = (rmsInPeak < 0.006) ? 0.0005 : PL_LPC_PAUSE_FREEZE_RMS;
    const double lvl  = (blockRms > rmsIn) ? blockRms : rmsIn;
    if (!kValid)
        return 0;
    return (lvl < gate) ? 1 : 0;
}

/* Paket F.1b / WP-108: Block-Einsatzdetektor fuer beschleunigte k-Glaettung
 * (~8 ms waehrend eines 80-ms-Einsatzfensters nach Pause, Pegelsprung oder
 * stimmlos->stimmhaft-Wechsel). Der Vergleich laeuft gegen die 20-ms-EMA
 * rmsIn statt gegen den Einzelblock, damit tiefe Glottispulse auf ruhigen
 * 70..130-Hz-Stimmen nicht jeden Periodenblock als neuen Onset werten. */
static void lpc_onset_track_block(double blockRms, double rmsIn,
                                  int nSamples, double sampleRate,
                                  int winLen, int updSamples,
                                  int* kOnsetBoostLeft,
                                  double* rmsPrevBlock,
                                  int* wasQuiet, int* wasDeepSilence,
                                  int* snapNextEst, int* onsetAge)
{
    const int boostSamples = (int)(PL_LPC_ONSET_BOOST_SEC * sampleRate);

    if (blockRms < 0.0018) /* < -55 dBFS: tiefe Stille */
        *wasDeepSilence = 1;
    if (rmsIn < PL_LPC_GAIN_ACTIVE_RMS) /* < -50 dBFS (20 ms EMA) */
        *wasQuiet = 1;

    if (blockRms >= 0.004) {
        if (*wasQuiet) {
            if (*kOnsetBoostLeft < boostSamples)
                *kOnsetBoostLeft = boostSamples;
            *snapNextEst = 1;
            *wasDeepSilence = 0;
            *wasQuiet = 0;
            *onsetAge = 0;
        } else if (rmsIn > 0.0 && blockRms > 3.5 * rmsIn) {
            /* Compare against 20 ms EMA rmsIn (not single-block rmsPrevBlock)
             * so steady 70..130 Hz glottal pulses do not re-trigger every period. */
            if (*kOnsetBoostLeft < boostSamples)
                *kOnsetBoostLeft = boostSamples;
            *onsetAge = 0;
        } else if (*onsetAge >= 0 && *onsetAge < winLen * 2) {
            *onsetAge += (nSamples > 0) ? nSamples : updSamples;
        }
    } else {
        *onsetAge = -1;
    }
    *rmsPrevBlock = blockRms;
}

static void lpc_smooth_reflection(double* kCur, int* kValid,
                                  const double* kNew, int order,
                                  int updSamples, double sampleRate,
                                  int* kOnsetBoostLeft, int* snapNextEst,
                                  int onsetAge)
{
    double smoothMs = PL_LPC_KSMOOTH_MS;
    double c;
    int k2;

    if (!(*kValid)) {
        for (k2 = 0; k2 <= order; ++k2)
            kCur[k2] = kNew[k2];
        *kValid = 1;
        *snapNextEst = 0;
        return;
    }

    if (*snapNextEst) {
        const int snapDelay = (int)(PL_LPC_SNAP_DELAY_SEC * sampleRate + 0.5);
        if (onsetAge >= snapDelay) {
            for (k2 = 1; k2 <= order; ++k2)
                kCur[k2] = kNew[k2];
            *snapNextEst = 0;
            return;
        }
        /* Keep snapNextEst armed until real attack energy fills the window;
         * fall through to fast onset smoothing in the meantime. */
    }

    if (*kOnsetBoostLeft > 0)
        smoothMs = PL_LPC_KSMOOTH_ONSET_MS;

    c = 1.0 - exp(-(double)updSamples / (smoothMs * 0.001 * sampleRate));
    for (k2 = 1; k2 <= order; ++k2)
        kCur[k2] += (kNew[k2] - kCur[k2]) * c;
}

/* WP-111: Fehlergesteuerte Reflexions-Glaettung fuer Cepstrum LPC.
 * Bei ruhigen Vokalen bleibt die Zeitkonstante bei 30 ms; steigt der
 * Huellen-Fehler (schnelle Formantbewegung), rampt sie logarithmisch auf
 * 1,5 ms (Lookahead aus) bzw. 1,0 ms (Lookahead an) herunter. Die
 * dB-Huellkurve wird mit exakt demselben Koeffizienten nachgefuehrt. */
static void lpc_smooth_reflection_ceps(double* kCur, int* kValid,
                                       const double* kNew, int order,
                                       int updSamples, double sampleRate,
                                       PL_LpcCepsWork* ceps,
                                       int lookaheadEnabled)
{
    double t, fastMs, tauMs, c, effErr;
    int k2;

    if (ceps == NULL)
        return;
    if (!(*kValid)) {
        for (k2 = 0; k2 <= order; ++k2)
            kCur[k2] = kNew[k2];
        *kValid = 1;
        memcpy(ceps->envCurDb, ceps->envNewDb,
               (size_t)(ceps->n2 + 1) * sizeof(float));
        ceps->envCurValid = 1;
        ceps->lastSmoothC = 1.0;
        return;
    }

    /* Task 3: Nach dem Rueckwechsel SHORT -> LONG die Huellkurve neu
     * verankern, damit der statische Breitenunterschied der Fenster nicht
     * sofort wieder in SHORT zurueckschaltet oder die Glaettung auf 1,5 ms
     * reisst. Ein kleiner, selbst erzeugter Geometriesprung (peakWin/
     * lifterLen = +-1 Bin) wird gedaempft; grosse Vokal-/Konsonant-Spruenge
     * (>= 4 dB) bleiben unveraendert. */
    effErr = ceps->lastErrDb;
    if (ceps->winSwitchedToLong != 0) {
        memcpy(ceps->envCurDb, ceps->envNewDb,
               (size_t)(ceps->n2 + 1) * sizeof(float));
        ceps->lastErrDb = 0.0;
        ceps->winSwitchedToLong = 0;
        effErr = 0.0;
    } else if (ceps->geomChanged && effErr < PL_LPC_CEPS_ERR_HI_DB) {
        effErr *= 0.5;
    }
    t = (effErr - PL_LPC_CEPS_ERR_LO_DB)
        / (PL_LPC_CEPS_ERR_HI_DB - PL_LPC_CEPS_ERR_LO_DB);
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    fastMs = lookaheadEnabled ? PL_LPC_CEPS_SMOOTH_FAST_LA
                              : PL_LPC_CEPS_SMOOTH_FAST_0MS;
    tauMs = exp(log(PL_LPC_CEPS_SMOOTH_STEADY_MS) * (1.0 - t)
                + log(fastMs) * t);
    c = 1.0 - exp(-(double)updSamples
                  / (tauMs * 0.001 * sampleRate));
    for (k2 = 1; k2 <= order; ++k2)
        kCur[k2] += (kNew[k2] - kCur[k2]) * c;

    {
        const int nFft = ceps->nFft;
        const int n2 = ceps->n2;
        const double sr = (sampleRate > 0.0 && isfinite(sampleRate))
                            ? sampleRate : 48000.0;
        const double df = sr / (double)nFft;
        int kLo, kHi, k;
        lpc_ceps_band_bins(n2, df, &kLo, &kHi);
        if (!ceps->envCurValid) {
            memcpy(ceps->envCurDb, ceps->envNewDb,
                   (size_t)(ceps->n2 + 1) * sizeof(float));
            ceps->envCurValid = 1;
        } else {
            for (k = kLo; k <= kHi; ++k) {
                ceps->envCurDb[k] += (float)(
                    ((double)ceps->envNewDb[k] - (double)ceps->envCurDb[k])
                    * c);
            }
        }
    }
    ceps->lastSmoothC = c;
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
    /* Restliche Koeffizienten bis zur Maximalordnung deterministisch auf 0
     * setzen: Aufrufer kopieren stets PL_LPC_ORDER + 1 Elemente und duerfen
     * bei kleiner Ordnung keine uninitialisierten Stack-Werte weiterreichen. */
    for (i = order + 1; i <= PL_LPC_ORDER; ++i)
        a[i] = 0.0;
}

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
/* Paket S.2, Fix 1: exaktes Vorhersagefehler-Leistungsverhaeltnis
 * prod(1 - k[i]^2) fuer ein Allpol-Filter der Ordnung `order`. Der RMS-Gewinn
 * von 1/A(z) ist proportional zu 1/sqrt(prod(1-k^2)); damit ist
 *   G_src / G_tgt = sqrt(eTgt / eSrc).
 * `gammaMix` ist die gemeinsame Pol-Daempfung (gamma*mix): sie verkleinert den
 * wirksamen Reflexionskoeffizienten zu k_i*gamma^i, was hier als gw = gamma^(2i)
 * auf k_i^2 eingeht. Rein analytisch, O(order), kein Zustand, allokationsfrei. */
static double lpc_pred_err_prod(const double* k, int order, double gammaMix)
{
    double prod = 1.0;
    double g2 = gammaMix * gammaMix;
    double gp = g2;
    int i;

    if (!isfinite(g2) || g2 <= 0.0)
        g2 = 1.0;
    gp = g2;
    for (i = 1; i <= order; ++i) {
        double ki = k[i];
        double k2 = ki * ki * gp;
        if (k2 > 0.998) k2 = 0.998;
        prod *= (1.0 - k2);
        gp *= g2;
    }
    return (prod > 1.0e-9) ? prod : 1.0e-9;
}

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
    double target, tauSec, coef;
    int i;

    /* C3: > 54 kHz automatisch Cepstrum-Fallback (keine 48-kHz-NN-Ausgabe). */
    if (l->sampleRate > PL_FNN_MAX_SAFE_SR) {
        for (i = 0; i <= PL_LPC_ORDER; ++i)
            out[i] = k[i];
        return;
    }
    for (i = 0; i < PL_FNN_K_COUNT; ++i)
        kin[i] = (float)k[i + 1];
    pl_formant_nn_predict(&l->nn, kin, (float)l->factor, nSamples, kout);

    /* Paket D.3 / S.1: Voiced-gegatete Blende (9 ms ein bei voiced fuer
     * klareren Staccato-Einsatz, 35 ms aus bei unvoiced/Stille). */
    target = (l->nnVoiced != 0) ? 1.0 : 0.0;
    tauSec = (target > l->nnBlend) ? 0.009 : 0.035;
    coef = 1.0 - exp(-(double)(nSamples > 0 ? nSamples : 1)
                     / (tauSec * l->sampleRate));
    l->nnBlend += (target - l->nnBlend) * coef;
    if (target == 0.0 && l->nnBlend < 1.0e-5)
        l->nnBlend = 0.0;
    else if (target == 1.0 && l->nnBlend > 1.0 - 1.0e-5)
        l->nnBlend = 1.0;

    for (i = 0; i <= PL_LPC_ORDER; ++i)
        out[i] = k[i];
    for (i = 0; i < PL_FNN_K_COUNT; ++i) {
        const double kb = (1.0 - l->nnBlend) * k[i + 1]
                        + l->nnBlend * (double)kout[i];
        out[i + 1] = kb;
        l->nnOutK[i] = (float)kb;
    }
}
#endif

/* ---- Gemeinsame Fenster-/Autokorrelations-Helfer ----------------------- */

/* Fuellt `tmp` mit dem gefensterten Analyseblock (Ring korrekt umgebrochen)
 * und liefert die Energie. Bit-identisch zur frueheren Inline-Schleife. */
static double lpc_window_fill(const float* winCh, const double* hamming,
                              int winPos, int n, double* tmp)
{
    const int first = n - winPos;
    int i;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = (double)winCh[winPos + i] * hamming[i];
        tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < winPos; ++i) {
        const double v = (double)winCh[i] * hamming[first + i];
        tmp[first + i] = v;
        energy += v * v;
    }
    return energy;
}

/* C4: Defensive Mono-Summen-Fensterung fuer nChannels >= 2 (0.5*(ch0+ch1)). */
static double lpc_window_fill_mono_sum(const float* win0, const float* win1,
                                       const double* hamming, int winPos,
                                       int n, double* tmp)
{
    const int first = n - winPos;
    int i;
    double energy = 0.0;

    for (i = 0; i < first; ++i) {
        const double v = 0.5 * ((double)win0[winPos + i]
                              + (double)win1[winPos + i]) * hamming[i];
        tmp[i] = v;
        energy += v * v;
    }
    for (i = 0; i < winPos; ++i) {
        const double v = 0.5 * ((double)win0[i] + (double)win1[i])
                       * hamming[first + i];
        tmp[first + i] = v;
        energy += v * v;
    }
    return energy;
}

/* SIMD-Autokorrelation plus WNC/EPS und optional Cepstrum-Verfeinerung. */
static void lpc_autocorr_tail(int order, double* acf, int cepstrumEnabled,
                              PL_LpcCepsWork* ceps, double sampleRate,
                              const double* tmp, int allowLowShelf,
                              int winLen, int extF0Valid, double extF0Hz,
                              int extVoiced)
{
    pl_simd_autocorr_f64(tmp, winLen, order, acf);
    acf[0] *= (1.0 + PL_LPC_WNC);
    acf[0] += PL_LPC_EPS;
    if (cepstrumEnabled && ceps != NULL)
        lpc_ceps_refine_acf(ceps, tmp, winLen, order,
                            sampleRate, acf, allowLowShelf,
                            extF0Valid, extF0Hz, extVoiced);
}

/* WP-111/Task 3: Adaptive Fensterwahl nur fuer Cepstrum LPC mit Hysterese.
 * Classic LPC und NN-Modelle (cepstrumEnabled == 0) verwenden unveraendert
 * `hamming` (bit-identisch). */
static const double* lpc_ceps_select_window(int cepstrumEnabled,
                                            PL_LpcCepsWork* ceps,
                                            const double* hamming,
                                            const double* hammingShort0,
                                            const double* hammingShortLA,
                                            int lookaheadEnabled)
{
    if (!cepstrumEnabled || ceps == NULL)
        return hamming;
    if (!ceps->envCurValid)
        return (ceps->hannLong != NULL) ? ceps->hannLong : hamming;

    ceps->winSwitchedToLong = 0;
    if (!ceps->useShortWin) {
        if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_ON_DB) {
            ceps->useShortWin   = 1;
            ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
        }
    } else {
        if (ceps->lastErrDb >= PL_LPC_CEPS_SHORT_OFF_DB) {
            ceps->shortHoldLeft = PL_LPC_CEPS_SHORT_HOLD_UPD;
        } else if (ceps->shortHoldLeft > 0) {
            ceps->shortHoldLeft--;
        }
        if (ceps->shortHoldLeft <= 0
            && ceps->lastErrDb < PL_LPC_CEPS_SHORT_OFF_DB) {
            ceps->useShortWin       = 0;
            ceps->winSwitchedToLong = 1;
        }
    }
    if (ceps->useShortWin)
        return lookaheadEnabled ? hammingShortLA : hammingShort0;
    return (ceps->hannLong != NULL) ? ceps->hannLong : hamming;
}

/* Daempft einen Praediktor-Satz mit gk, gk^2, ... (gemeinsame BWE/Mix-Kette).
 * aOut[0] bleibt unberuehrt; die Aufrufer setzen es wie bisher auf 1.0. */
static void lpc_damp_coefs(const double* aIn, double* aOut, int order,
                           double gkBase)
{
    double gk = gkBase;
    int k;
    for (k = 1; k <= order; ++k) {
        aOut[k] = aIn[k] * gk;
        gk *= gkBase;
    }
}

/* ---- Autokorrelation des gefensterten Analyseblocks -------------------- */
static int lpc_autocorrelation(PL_Lpc* l, int ch)
{
    const double* win = lpc_ceps_select_window(
        l->cepstrumEnabled, l->ceps, l->hamming,
        l->hammingShort0, l->hammingShortLA, l->lookaheadEnabled);
    double energy;
    int k;

    /* C4: nChannels == 1 exakt wie bisher; >= 2 einmalige Mono-Summen-Analyse. */
    if (l->nChannels >= 2 && l->win[0] != NULL && l->win[1] != NULL)
        energy = lpc_window_fill_mono_sum(l->win[0], l->win[1], win,
                                          l->winPos, l->winLen, l->tmp);
    else
        energy = lpc_window_fill(l->win[ch], win, l->winPos, l->winLen, l->tmp);

    if (!(energy > 1.0e-9) || l->winFill < l->winLen) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            l->acf[k] = 0.0;
        return 0;
    }

    /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
    lpc_autocorr_tail(l->order, l->acf, l->cepstrumEnabled, l->ceps,
                      l->sampleRate, l->tmp,
                      (l->factor < 0.995) ? 1 : 0, l->winLen,
                      l->extF0Valid, l->extF0Hz, l->extVoiced);
    return 1;
}

/* ---- Koeffizientensatz mit Zeitstempel ablegen ------------------------- */
static void lpc_store_coefs(PL_Lpc* l, const double* a, const double* k,
                            int kValid, double rmsIn)
{
    const int pos = l->histPos;
    if (l->aHist == NULL || l->kHist == NULL || l->rmsHist == NULL
        || l->rmsBurstHist == NULL || l->kValidHist == NULL
        || l->histTime == NULL)
        return;
    memcpy(l->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    memcpy(l->kHist[pos], k, sizeof(double) * (PL_LPC_ORDER + 1));
    l->rmsHist[pos] = rmsIn;
    l->rmsBurstHist[pos] = l->rmsInBurst;
    l->kValidHist[pos] = (unsigned char)(kValid ? 1 : 0);
    l->histTime[pos] = l->tAbs;
    l->histPos = (pos + 1) % PL_LPC_HISTORY;
}

/* ---- Koeffizientensatz zur Zeit (tAbs - delay), Cursor-basiert --------- */

/* Gemeinsamer Cursor-Lauf ueber einen Zeitstempel-Ring. Bit-identisch zur
 * frueheren Kopie in lpc_sync_coefs und lpc_sync_coefs_shared. */
static int lpc_sync_history_cursor(const long long* histTime, int histPos,
                                   int* cursor, long long want)
{
    if (*cursor < 0) {
        long long bestAge = -1;
        int best = -1;
        int i;

        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            if (histTime[i] > 0 && histTime[i] <= want) {
                const long long age = want - histTime[i];
                if (best < 0 || age < bestAge) {
                    bestAge = age;
                    best = i;
                }
            }
        }
        *cursor = (best >= 0)
            ? best
            : (histPos + PL_LPC_HISTORY - 1) % PL_LPC_HISTORY;
        return 1;
    }

    for (;;) {
        const int next = (*cursor + 1) % PL_LPC_HISTORY;
        if (next == histPos)            /* Ring zu Ende: kein neuerer Satz    */
            break;
        if (histTime[next] <= 0 || histTime[next] > want)
            break;
        *cursor = next;
        return 1;
    }
    return 0;
}

static int lpc_sync_coefs(PL_Lpc* l, long long want)
{
    if (l->histTime == NULL)
        return 0;
    return lpc_sync_history_cursor(l->histTime, l->histPos, &l->coefIdx,
                                   want);
}

/* Aktiven Satz in `aOut` uebernehmen. */
static void lpc_apply_coefs(PL_Lpc* l, double* aOut)
{
    int k;

    aOut[0] = 1.0;
    for (k = 1; k <= l->order; ++k)
        aOut[k] = (l->coefIdx >= 0 && l->aHist != NULL)
            ? l->aHist[l->coefIdx][k] : l->aCur[k];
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
    return lpc_sync_history_cursor(s->histTime, s->histPos,
                                   &l->sharedCoefIdx, want);
}

/* Ungedaempften Satz aus dem gemeinsamen Verlauf holen und mit der EIGENEN
 * Bandwidth Expansion und Praegestaerke daempfen. Die Impulsantwort-Stauchung
 * (formantShift) baut spaeter auf diesem privaten, gedaempften Satz auf -
 * eine gestauchte Antwort wird nie zwischen Stimmen geteilt. */
static void lpc_apply_coefs_shared(PL_Lpc* l, double* aOut)
{
    PL_LpcShared* s = l->shared;
    const double* base;

    if (s == NULL) {
        lpc_apply_coefs(l, aOut);
        return;
    }
    base = (l->sharedCoefIdx >= 0) ? s->aHist[l->sharedCoefIdx] : s->aCur;
    aOut[0] = 1.0;
    lpc_damp_coefs(base, aOut, l->order,
                   l->gammaCur * pl_lpc_mix_curve(l->mixCur));
    l->bweGain = 1.0;
}

/* ---- Gemeinsame Analyse: Autokorrelation und Speichern ----------------- */
static int lpc_shared_autocorrelation(PL_LpcShared* s, int ch)
{
    const double* win = lpc_ceps_select_window(
        s->cepstrumEnabled, s->ceps, s->hamming,
        s->hammingShort0, s->hammingShortLA, s->lookaheadEnabled);
    double energy;
    int k;

    /* C4: nChannels == 1 exakt wie bisher; >= 2 einmalige Mono-Summen-Analyse. */
    if (s->nChannels >= 2 && s->win[0] != NULL && s->win[1] != NULL)
        energy = lpc_window_fill_mono_sum(s->win[0], s->win[1], win,
                                          s->winPos, s->winLen, s->tmp);
    else
        energy = lpc_window_fill(s->win[ch], win, s->winPos, s->winLen,
                                 s->tmp);

    if (!(energy > 1.0e-9) || s->winFill < s->winLen) {
        for (k = 0; k <= PL_LPC_ORDER; ++k)
            s->acf[k] = 0.0;
        return 0;
    }
    /* WP-75: kein Lag-Window mehr - siehe Begruendung bei PL_LPC_WNC. */
    lpc_autocorr_tail(s->order, s->acf, s->cepstrumEnabled, s->ceps,
                      s->sampleRate, s->tmp, s->allowLowShelf, s->winLen,
                      s->extF0Valid, s->extF0Hz, s->extVoiced);
    return 1;
}

static void lpc_shared_store(PL_LpcShared* s, const double* a)
{
    const int pos = s->histPos;
    memcpy(s->aHist[pos], a, sizeof(double) * (PL_LPC_ORDER + 1));
    memcpy(s->kHist[pos], s->kCur, sizeof(double) * (PL_LPC_ORDER + 1));
    s->rmsHist[pos] = s->rmsIn;
    s->rmsBurstHist[pos] = s->rmsInBurst;
    s->kValidHist[pos] = (unsigned char)(s->kValid ? 1 : 0);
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
    lpc_ceps_destroy(&(*sp)->ceps);
    free((*sp)->win[0]);
    free((*sp)->win[1]);
    free((*sp)->tmp);
    free((*sp)->hamming);
    free((*sp)->hammingShort0);
    free((*sp)->hammingShortLA);
    free(*sp);
    *sp = NULL;
}

/* WP-108: Right-weighted 75 %-peak raised-cosine window (Hamming 0.08
 * pedestal). Keeps full 2048-sample bass resolution and exact analyze/
 * synthesize pairing while shifting window center of gravity from ~21.3 ms
 * to ~12.8 ms behind the write head (0 ms extra latency, 0 % extra CPU). */
static void lpc_fill_hamming(double* dst, int n)
{
    const int peak = (n * 3) / 4;
    int i;
    for (i = 0; i < n; ++i) {
        double t;
        if (i <= peak)
            t = (peak > 0) ? ((double)i / (double)peak) : 1.0;
        else
            t = (n - 1 > peak) ? ((double)(n - 1 - i) / (double)(n - 1 - peak)) : 0.0;
        dst[i] = 0.08 + 0.92 * 0.5 * (1.0 - cos(PL_LPC_PI * t));
    }
}

/* WP-111: Rechtsbuendiges Kurzfenster (winLen Samples) innerhalb eines
 * totalN-Feldes, Null vor der Fensterflanke; Spitze bei peakFrac. */
static void lpc_fill_window_right(double* dst, int totalN, int winLen,
                                  double peakFrac)
{
    int i;
    int peak;
    if (dst == NULL || totalN <= 0 || winLen <= 0 || winLen > totalN)
        return;
    for (i = 0; i < totalN - winLen; ++i)
        dst[i] = 0.0;
    peak = (int)((double)winLen * peakFrac);
    if (peak < 0) peak = 0;
    if (peak > winLen - 1) peak = winLen - 1;
    for (i = 0; i < winLen; ++i) {
        double t;
        if (i <= peak)
            t = (peak > 0) ? ((double)i / (double)peak) : 1.0;
        else
            t = (winLen - 1 > peak)
                ? ((double)(winLen - 1 - i) / (double)(winLen - 1 - peak))
                : 0.0;
        dst[totalN - winLen + i] = 0.5 * (1.0 - cos(PL_LPC_PI * t));
    }
}

int pl_lpc_shared_prepare(PL_LpcShared* s, double sampleRate, int channels,
                          int maxBlock)
{
    int ch;
    int scale, winLen, shortWin, updSamples;
    if (s == NULL)
        return 0;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = lpc_clamp_int(channels, 1, 2);
    scale = lpc_sr_scale(sampleRate);
    winLen = PL_LPC_WIN_SAMPLES * scale;
    shortWin = PL_LPC_CEPS_SHORT_WIN * scale;
    updSamples = PL_LPC_UPDATE_SAMPLES * scale;
    if (maxBlock <= 0)
        maxBlock = updSamples;

    for (ch = 0; ch < 2; ++ch) {
        free(s->win[ch]);
        s->win[ch] = NULL;
    }
    free(s->tmp); s->tmp = NULL;
    free(s->hamming); s->hamming = NULL;
    free(s->hammingShort0); s->hammingShort0 = NULL;
    free(s->hammingShortLA); s->hammingShortLA = NULL;

    s->sampleRate = sampleRate;
    s->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    s->nChannels  = channels;
    s->maxBlock   = maxBlock;
    s->srScale = scale;
    s->winLen = winLen;
    s->shortWin = shortWin;
    s->updSamples = updSamples;
    if (s->order < 4 || s->order > PL_LPC_ORDER)
        s->order = PL_LPC_ORDER;

    for (ch = 0; ch < channels; ++ch)
        s->win[ch] = (float*)calloc((size_t)winLen, sizeof(float));
    s->tmp = (double*)calloc((size_t)winLen, sizeof(double));
    s->hamming = (double*)calloc((size_t)winLen, sizeof(double));
    s->hammingShort0 = (double*)calloc((size_t)winLen, sizeof(double));
    s->hammingShortLA = (double*)calloc((size_t)winLen, sizeof(double));
    if (s->win[0] == NULL || (channels > 1 && s->win[1] == NULL)
        || s->tmp == NULL || s->hamming == NULL
        || s->hammingShort0 == NULL || s->hammingShortLA == NULL
        || !lpc_ceps_ensure(&s->ceps, sampleRate)) {
        for (ch = 0; ch < 2; ++ch) {
            free(s->win[ch]);
            s->win[ch] = NULL;
        }
        free(s->tmp); s->tmp = NULL;
        free(s->hamming); s->hamming = NULL;
        free(s->hammingShort0); s->hammingShort0 = NULL;
        free(s->hammingShortLA); s->hammingShortLA = NULL;
        s->prepared = 0;
        return 0;
    }
    lpc_fill_hamming(s->hamming, winLen);
    lpc_fill_window_right(s->hammingShort0, winLen, shortWin, 0.75);
    lpc_fill_window_right(s->hammingShortLA, winLen, shortWin, 0.68);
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
            memset(s->win[ch], 0, (size_t)s->winLen * sizeof(float));
        s->preState[ch] = 0.0;
    }
    for (i = 0; i <= PL_LPC_ORDER; ++i) {
        s->kCur[i] = 0.0;
        s->aCur[i] = 0.0;
    }
    s->kValid = 0;
    s->kOnsetBoostLeft = 0;
    s->rmsPrevBlock = 0.0;
    s->wasQuiet = 1;
    s->wasDeepSilence = 1;
    s->snapNextEst = 0;
    s->blockRmsCur = 0.0;
    s->onsetAge = -1;
    s->rmsIn  = 0.0;
    s->rmsInBurst = 0.0;
    s->rmsInPeak = 0.0;
    for (i = 0; i < PL_LPC_HISTORY; ++i) {
        int j;
        for (j = 0; j <= PL_LPC_ORDER; ++j) {
            s->aHist[i][j] = 0.0;
            s->kHist[i][j] = 0.0;
        }
        s->rmsHist[i] = 0.0;
        s->rmsBurstHist[i] = 0.0;
        s->kValidHist[i] = 0;
        s->histTime[i] = -1;
    }
    s->histPos = 0;
    s->winPos  = 0;
    s->winFill = 0;
    s->tAbs    = 0;
    s->updLeft = s->winLen;
    s->lastActive = 0;
    /* WP-111: Lookahead-Flag ueberlebt reset(); Low-Shelf-Default down-safe. */
    s->allowLowShelf = 1;
    s->extF0Hz = 0.0;
    s->extVoiced = 0;
    s->extF0Valid = 0;
    lpc_ceps_reset(s->ceps);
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
    return (s->winFill >= s->winLen) ? 1 : 0;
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

    /* Verzoegerungsrichtige Eingangs-RMS-Huelle (20 ms Tau, identisch zu rmsOut)
     * VOR dem Speichern im Verlauf nachfuehren. */
    {
        double blockRms = 0.0;
        const double cIn = 1.0 - exp(-(double)nSamples / (0.020 * s->sampleRate));
        /* WP-104: 15-ms-Peak-Hold parallel zu rmsIn. Ein Glottis-Puls auf
         * 70..130 Hz ist innerhalb eines 2,67-ms-Blocks legitim 2,2..2,5x
         * lauter als der 20-ms-Mittelwert; die Burst-Sperre soll nur echte
         * Pegelspruenge gegen die KUERZLICH gehoerte Spitze pruefen. */
        const double cPk = 1.0 - exp(-(double)nSamples / (0.015 * s->sampleRate));
        if (in != NULL && in[0] != NULL) {
            double acc = 0.0;
            if (s->nChannels >= 2 && nChannels >= 2 && in[1] != NULL) {
                for (i = 0; i < nSamples; ++i) {
                    const double raw0 = (double)in[0][i];
                    const double raw1 = (double)in[1][i];
                    const double v0 = isfinite(raw0) ? raw0 : 0.0;
                    const double v1 = isfinite(raw1) ? raw1 : 0.0;
                    const double v = 0.5 * (v0 + v1);
                    acc += v * v;
                }
            } else {
                for (i = 0; i < nSamples; ++i) {
                    const double raw = (double)in[0][i];
                    const double v = isfinite(raw) ? raw : 0.0;
                    acc += v * v;
                }
            }
            blockRms = sqrt(acc / (double)nSamples);
            if (blockRms > 1.0e-5 && !(s->rmsIn > 1.0e-5))
                s->rmsIn = blockRms;
            else
                s->rmsIn += (blockRms - s->rmsIn) * cIn;
        } else {
            s->rmsIn += (0.0 - s->rmsIn) * cIn;
        }
        if (blockRms > s->rmsInBurst)
            s->rmsInBurst = blockRms;
        else
            s->rmsInBurst += (blockRms - s->rmsInBurst) * cPk;
        if (blockRms > s->rmsInPeak)
            s->rmsInPeak = blockRms;
        s->blockRmsCur = blockRms;
        lpc_onset_track_block(blockRms, s->rmsIn, nSamples, s->sampleRate,
                              s->winLen, s->updSamples,
                              &s->kOnsetBoostLeft, &s->rmsPrevBlock,
                              &s->wasQuiet, &s->wasDeepSilence,
                              &s->snapNextEst, &s->onsetAge);
    }

    /* Schaetzung VOR dem Schreiben des aktuellen Frames - exakt die Reihenfolge
     * der frueheren Pro-Stimme-Analyse, damit die Koeffizienten und damit das
     * Hoerbild bit-gleich bleiben. */
    if (s->updLeft <= 0) {
        int active = 0;
        const int paused = lpc_is_paused(s->blockRmsCur, s->rmsIn,
                                         s->rmsInPeak, s->kValid);
        if (!paused) {
            /* C4: genau eine Schaetzung je Update (Mono-Summe bei Stereo). */
            if (lpc_shared_autocorrelation(s, 0)) {
                double aNew[PL_LPC_ORDER + 1];
                double kNew[PL_LPC_ORDER + 1];
                if (lpc_levinson(s->acf, aNew, s->order, kNew)) {
                    double aSm[PL_LPC_ORDER + 1];
                    memset(aSm, 0, sizeof(aSm));
                    if (s->cepstrumEnabled && s->ceps != NULL) {
                        lpc_smooth_reflection_ceps(
                            s->kCur, &s->kValid, kNew, s->order,
                            s->updSamples, s->sampleRate, s->ceps,
                            s->lookaheadEnabled);
                    } else {
                        lpc_smooth_reflection(
                            s->kCur, &s->kValid, kNew,
                            s->order, s->updSamples, s->sampleRate,
                            &s->kOnsetBoostLeft,
                            &s->snapNextEst, s->onsetAge);
                    }
                    /* UNGEDAEMPFT speichern; die Bandwidth Expansion und die
                     * Praegestaerke wendet jede Stimme beim Abgreifen an. */
                    lpc_from_reflection(s->kCur, aSm, s->order);
                    memcpy(s->aCur, aSm,
                           sizeof(double) * (PL_LPC_ORDER + 1));
                    active = 1;
                }
            }
        } else {
            /* Pausen-Freeze: kCur/aCur bleiben unveraendert; der Zeitstempel
             * laeuft trotzdem weiter (der Ring bleibt zusammenhaengend). */
            active = s->lastActive;
        }
        if (s->kOnsetBoostLeft > 0) {
            s->kOnsetBoostLeft = (s->kOnsetBoostLeft > s->updSamples)
                ? (s->kOnsetBoostLeft - s->updSamples) : 0;
        }
        s->lastActive = active;
        s->updLeft = s->updSamples;
        lpc_shared_store(s, s->aCur);
    }

    /* Eingang pre-emphasiert in den gemeinsamen Ring schreiben. */
    for (i = 0; i < nSamples; ++i) {
        for (ch = 0; ch < s->nChannels; ++ch) {
            const float* src = (in != NULL)
                ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                : NULL;
            double raw = (src != NULL) ? (double)src[i] : 0.0;
            if (!isfinite(raw))
                raw = 0.0;
            const double x = raw - s->preAlpha * s->preState[ch];
            s->preState[ch] = raw;
            s->win[ch][s->winPos] = (float)(isfinite(x) ? x : 0.0);
        }
        s->winPos = (s->winPos + 1) % s->winLen;
        if (s->winFill < s->winLen)
            s->winFill++;
    }

    s->tAbs += nSamples;
    s->updLeft -= nSamples;
    if (s->updLeft < 0)
        s->updLeft = 0;
}

/* ======================================================================== */

static void lpc_free_unshared_hist(PL_Lpc* l)
{
    if (l == NULL)
        return;
    free(l->aHist);
    free(l->kHist);
    free(l->rmsHist);
    free(l->rmsBurstHist);
    free(l->kValidHist);
    free(l->histTime);
    l->aHist = NULL;
    l->kHist = NULL;
    l->rmsHist = NULL;
    l->rmsBurstHist = NULL;
    l->kValidHist = NULL;
    l->histTime = NULL;
    lpc_ceps_destroy(&l->ceps);
}

static int lpc_alloc_unshared_hist(PL_Lpc* l)
{
    if (l == NULL)
        return 0;
    if (l->aHist != NULL && l->kHist != NULL && l->rmsHist != NULL
        && l->rmsBurstHist != NULL && l->kValidHist != NULL
        && l->histTime != NULL) {
        return lpc_ceps_ensure(&l->ceps, l->sampleRate);
    }
    lpc_free_unshared_hist(l);
    l->aHist = (double (*)[PL_LPC_ORDER + 1])calloc(
        PL_LPC_HISTORY, sizeof(*l->aHist));
    l->kHist = (double (*)[PL_LPC_ORDER + 1])calloc(
        PL_LPC_HISTORY, sizeof(*l->kHist));
    l->rmsHist = (double*)calloc(PL_LPC_HISTORY, sizeof(double));
    l->rmsBurstHist = (double*)calloc(PL_LPC_HISTORY, sizeof(double));
    l->kValidHist = (unsigned char*)calloc(PL_LPC_HISTORY, sizeof(unsigned char));
    l->histTime = (long long*)calloc(PL_LPC_HISTORY, sizeof(long long));
    if (l->aHist == NULL || l->kHist == NULL || l->rmsHist == NULL
        || l->rmsBurstHist == NULL || l->kValidHist == NULL
        || l->histTime == NULL) {
        lpc_free_unshared_hist(l);
        return 0;
    }
    if (!lpc_ceps_ensure(&l->ceps, l->sampleRate)) {
        lpc_free_unshared_hist(l);
        return 0;
    }
    return 1;
}

/* C3: gibt alle SR-skalierten Arbeitspuffer frei (auch bei prepare-Fehler). */
static void lpc_free_buffers(PL_Lpc* l)
{
    int ch;
    if (l == NULL)
        return;
    for (ch = 0; ch < 2; ++ch) {
        free(l->win[ch]);        l->win[ch] = NULL;
        free(l->synBuf[ch]);     l->synBuf[ch] = NULL;
        free(l->irHist[ch]);     l->irHist[ch] = NULL;
    }
    free(l->tmp);           l->tmp = NULL;
    free(l->hamming);       l->hamming = NULL;
    free(l->hammingShort0); l->hammingShort0 = NULL;
    free(l->hammingShortLA); l->hammingShortLA = NULL;
    free(l->ir);            l->ir = NULL;
    free(l->irScratch);     l->irScratch = NULL;
    free(l->warpTd);        l->warpTd = NULL;
    free(l->warpFd);        l->warpFd = NULL;
    free(l->warpSpec);      l->warpSpec = NULL;
    pl_rfft_destroy(&l->warpRfft);
}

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
    lpc_free_unshared_hist(*lp);
    lpc_free_buffers(*lp);
    free(*lp);
    *lp = NULL;
}

int pl_lpc_prepare(PL_Lpc* l, double sampleRate, int channels, int maxBlock)
{
    int ch;
    int scale, winLen, shortWin, updSamples, irTaps, irScratch;
    int warpN, warpN2;

    if (l == NULL)
        return 0;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    channels = lpc_clamp_int(channels, 1, 2);
    scale = lpc_sr_scale(sampleRate);
    winLen = PL_LPC_WIN_SAMPLES * scale;
    shortWin = PL_LPC_CEPS_SHORT_WIN * scale;
    updSamples = PL_LPC_UPDATE_SAMPLES * scale;
    irTaps = PL_LPC_IR_TAPS * scale;
    irScratch = PL_LPC_IR_SCRATCH * scale;
    warpN = PL_LPC_WARP_FFT_N * scale;
    warpN2 = warpN / 2;
    if (maxBlock <= 0)
        maxBlock = updSamples;

    lpc_free_buffers(l);

    l->sampleRate = sampleRate;
    l->preAlpha = pl_lpc_preemphasis_alpha(sampleRate);
    l->nChannels  = channels;
    l->maxBlock   = maxBlock;
    l->delay      = 0;
    l->srScale = scale;
    l->winLen = winLen;
    l->shortWin = shortWin;
    l->updSamples = updSamples;
    l->irTaps = irTaps;
    l->irScratchLen = irScratch;
    l->warpFftN = warpN;
    l->warpFftN2 = warpN2;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_init(&l->nn, sampleRate, PL_FNN_SMOOTH_MS);
    pl_formant_nn_set_model(&l->nn, l->nnModel);
#endif
    /* WP-62-Rest: Ordnung ist ein Parameter und ueberlebt reset(); nur ein
     * ungueltiger/ungesetzter Wert wird auf die Maximalordnung gesetzt. */
    if (l->order < 4 || l->order > PL_LPC_ORDER)
        l->order = PL_LPC_ORDER;
    /* WP-62: Default ist Formant-Erhalt (Huelle bleibt stehen). Der Wert
     * ueberlebt pl_lpc_reset(), weil er ein Parameter ist, kein Zustand. */
    l->formantShift = 1.0;
    /* WP-101: Praegestaerke ist ebenfalls ein Parameter (Default 100 %) und
     * ueberlebt pl_lpc_reset(). */
    l->formantMix = 1.0;
    /* WP-98: Parameter, kein Zustand -> ueberlebt pl_lpc_reset(). */
    l->formantScale = 1.0;
    /* WP-75: NN-Variante ist ein Parameter, kein Zustand; Default aus. */
    l->nnEnabled = 0;
    l->cepstrumEnabled = 0;
    l->nnModel = 0;

    if (l->shared == NULL && !lpc_alloc_unshared_hist(l)) {
        l->prepared = 0;
        return 0;
    }

    for (ch = 0; ch < channels; ++ch) {
        l->win[ch] = (float*)calloc((size_t)winLen, sizeof(float));
        l->synBuf[ch] = (double*)calloc((size_t)maxBlock, sizeof(double));
    }
    l->tmp = (double*)calloc((size_t)winLen, sizeof(double));
    l->hamming = (double*)calloc((size_t)winLen, sizeof(double));
    l->hammingShort0 = (double*)calloc((size_t)winLen, sizeof(double));
    l->hammingShortLA = (double*)calloc((size_t)winLen, sizeof(double));
    l->ir = (double*)calloc((size_t)irTaps, sizeof(double));
    l->irHist[0] = (double*)calloc((size_t)(2 * irTaps), sizeof(double));
    l->irHist[1] = (double*)calloc((size_t)(2 * irTaps), sizeof(double));
    l->irScratch = (double*)calloc((size_t)irScratch, sizeof(double));
    l->warpTd = (float*)calloc((size_t)warpN, sizeof(float));
    l->warpFd = (float_complex*)calloc((size_t)(warpN2 + 1),
                                       sizeof(float_complex));
    l->warpSpec = (float*)calloc((size_t)(warpN2 + 1), sizeof(float));
    if (l->win[0] == NULL || l->synBuf[0] == NULL
        || l->tmp == NULL || l->hamming == NULL
        || l->hammingShort0 == NULL || l->hammingShortLA == NULL
        || l->ir == NULL || l->irHist[0] == NULL || l->irHist[1] == NULL
        || l->irScratch == NULL || l->warpTd == NULL || l->warpFd == NULL
        || l->warpSpec == NULL) {
        lpc_free_buffers(l);
        lpc_free_unshared_hist(l);
        l->prepared = 0;
        return 0;
    }
    if (!pl_rfft_create(&l->warpRfft, warpN))
        l->warpRfft = NULL;
    lpc_fill_hamming(l->hamming, winLen);
    lpc_fill_window_right(l->hammingShort0, winLen, shortWin, 0.75);
    lpc_fill_window_right(l->hammingShortLA, winLen, shortWin, 0.68);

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
            memset(l->win[ch], 0, (size_t)l->winLen * sizeof(float));
        memset(l->invState[ch], 0, sizeof(l->invState[ch]));
        memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));
        l->invPos[ch] = 0;
        l->fwdPos[ch] = 0;
        l->preState[ch] = 0.0;
        l->deState[ch]  = 0.0;
    }
    l->rmsIn     = 0.0;
    l->rmsInBurst = 0.0;
    l->rmsInPrev = 0.0;
    l->rmsInPeak = 0.0;
    l->rmsOut    = 0.0;
    l->gainCur   = 1.0;
    l->burstGain = 1.0;
    l->accOut    = 0.0;
    l->coldLeft      = (int)(0.250 * l->sampleRate);
    l->onsetHoldLeft = (int)(0.030 * l->sampleRate);
    l->gainActive    = 0;
    l->factor  = 1.0;
    l->gamma    = 1.0;
    l->gammaCur = 1.0;
    l->bweGain  = 1.0;
    /* WP-99e: Warp-Glaettung und Quell-f0 sind Zustand, kein Parameter. */
    l->sourceF0Hz  = 0.0;
    l->kWarpValid  = 0;
    l->warpGainCur = 1.0;
    memset(l->kWarpCur, 0, sizeof(l->kWarpCur));
    /* WP-101: formantMix ist ein Parameter (wie formantShift) und wird hier
     * NICHT zurueckgesetzt. Der Glaettungszustand folgt dem Parameter. */
    l->mixCur = l->formantMix;
    if (!isfinite(l->mixCur))
        l->mixCur = 1.0;
    else if (l->mixCur < 0.0)
        l->mixCur = 0.0;
    else if (l->mixCur > 1.0)
        l->mixCur = 1.0;
    l->coefIdx  = -1;
    l->sharedCoefIdx = -1;
    for (i = 0; i <= PL_LPC_ORDER; ++i)
        l->kCur[i] = 0.0;
    l->kValid = 0;
    l->kOnsetBoostLeft = 0;
    l->rmsPrevBlock = 0.0;
    l->wasQuiet = 1;
    l->wasDeepSilence = 1;
    l->snapNextEst = 0;
    l->blockRmsCur = 0.0;
    l->onsetAge = -1;
    l->nnVoiced = 1;
    l->nnBlend  = 1.0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_reset(&l->nn);
    memset(l->nnOutK, 0, sizeof(l->nnOutK));
#endif
    /* formantShift ist ein Parameter und wird hier NICHT zurueckgesetzt. */
    /* WP-66: Tracking-Hochpass aus, Koeffizienten und Zustand zuruecksetzen. */
    l->trackHz  = 0.0;
    l->trackCur = 0.0;
    l->trackMix = 0.0;
    l->trackMixTarget = 0.0;
    l->tb0 = l->tb1 = l->tb2 = l->ta1 = l->ta2 = 0.0;
    for (i = 0; i < 2; ++i) {
        l->trX1[i] = l->trX2[i] = 0.0;
        l->trY1[i] = l->trY2[i] = 0.0;
    }
    if (l->ir != NULL && l->irTaps > 0) {
        memset(l->ir, 0, (size_t)l->irTaps * sizeof(double));
        l->ir[0] = 1.0;
    }
    l->irPos = 0;
    for (i = 0; i < 2; ++i) {
        if (l->irHist[i] != NULL && l->irTaps > 0)
            memset(l->irHist[i], 0,
                   (size_t)(2 * l->irTaps) * sizeof(double));
    }
    if (l->aHist != NULL && l->kHist != NULL && l->rmsHist != NULL
        && l->rmsBurstHist != NULL && l->kValidHist != NULL
        && l->histTime != NULL) {
        for (i = 0; i < PL_LPC_HISTORY; ++i) {
            lpc_identity(l->aHist[i]);
            lpc_identity(l->kHist[i]);
            l->rmsHist[i] = 0.0;
            l->rmsBurstHist[i] = 0.0;
            l->kValidHist[i] = 0;
            l->histTime[i] = -1;
        }
    }
    lpc_identity(l->aCur);
    l->histPos    = 0;
    l->winPos     = 0;
    l->winFill    = 0;
    l->tAbs       = 0;
    /* Fix (WP-48): echter Vorlauf. Die erste Schaetzung erst, nachdem das
     * Analysefenster vollstaendig gefuellt ist (ein voller Durchlauf von
     * PL_LPC_WIN_SAMPLES), nicht schon nach 256 Samples. Die Autokorrelation
     * prueft zusaetzlich winFill (Guertel und Hosentraeger). */
    l->updLeft    = l->winLen;
    l->lastActive = 0;
    l->extF0Hz = 0.0;
    l->extVoiced = 0;
    l->extF0Valid = 0;
    lpc_ceps_reset(l->ceps);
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
    if (shared != NULL) {
        l->delay = shared->delay;
        /* Gemeinsame Stimmen brauchen keine eigene 256-Frame-Historie (~2 MiB je Pool gespart). */
        lpc_free_unshared_hist(l);
    } else if (l->prepared) {
        (void)lpc_alloc_unshared_hist(l);
    }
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
    return (l->winFill >= l->winLen) ? 1 : 0;
}

/* WP-99e: Bandwidth Expansion jetzt SYMMETRISCH und hochtonabhaengig.
 *
 * Vorher galt g = 1 - 0.02*(factor-1): Bei Down-Pitch (factor < 1) wurde g
 * auf 1.0 geklemmt, also NULL Daempfung - genau dort entstehen bei hoher
 * Quell-f0 Nadelpole (gemessen: Synthese-Gipfel +51..+63 dB), die beim
 * Durchsweepen der Harmonischen instabil werden. Jetzt zaehlen beide
 * Richtungen (|log2(factor)|) und zusaetzlich ein flacher Formant-Warp als
 * Daempfungsgrund, plus ein kleiner Hochton-Zuschlag: Quellstimmen ueber
 * 220 Hz klingen mit deutlich schmaleren Polen, dort liegt der Gipfel am
 * hoechsten. Bei factor == 1 und neutralem Warp bleibt g exakt 1.0, damit
 * die inverse Kette bit-gleich bleibt (lpc_inverse_test). */
static void lpc_update_gamma(PL_Lpc* l)
{
    double g;
    const double shiftOct = fabs(log2(l->factor));
    const double warpOct  = (l->formantScale > 0.0)
                            ? fabs(log2(l->formantScale)) : 0.0;
    double f0Bonus = 0.0;

    if (l->sourceF0Hz > 220.0) {
        double t = (l->sourceF0Hz - 220.0) / 380.0;
        if (t > 1.0)
            t = 1.0;
        f0Bonus = 0.012 * t;
    }

    if (l->cepstrumEnabled) {
        /* WP-103: Cepstrum-Lifterung beseitigt Nadelpole bereits in der
         * Analyse -> nur sanftes Sicherheits-gamma (kein globales Aufweiten
         * der Vokal-Taeler und oberen Hoehen). */
        g = (shiftOct > 0.01 || warpOct > 0.001) ? PL_LPC_CEPS_GAMMA : 1.0;
    } else if (shiftOct <= 0.05 && (warpOct <= 0.001 || f0Bonus <= 0.0)) {
        /* WP-104: Totband bis +-60 ct. Natuerliches Vibrato (z. B. 392 Hz
         * +-55 ct @ 6 Hz um Unisono) kreuzte die alte 12-ct-Schwelle 12x pro
         * Sekunde und liess die Pol-Daempfung im Vibrato-Takt pumpen. */
        g = PL_LPC_BWE_BASE;
    } else {
        const double shiftEff = (shiftOct > 0.05) ? (shiftOct - 0.05) : 0.0;
        const double actOct = (shiftEff > warpOct) ? shiftEff : warpOct;
        double ramp = actOct / 0.14;

        if (ramp < 0.0)
            ramp = 0.0;
        if (ramp > 1.0)
            ramp = 1.0;
        g = PL_LPC_BWE_BASE - (0.008 + f0Bonus) * ramp - 0.012 * shiftOct;
    }
    if (g > 1.0)
        g = 1.0;
    if (g < PL_LPC_BWE_MIN)
        g = PL_LPC_BWE_MIN;
    l->gamma = g;
}

void pl_lpc_set_factor(PL_Lpc* l, double factor)
{
    if (l == NULL)
        return;
    if (!(factor > 0.0) || !isfinite(factor))
        factor = 1.0;
    l->factor = factor;
    /* WP-68/WP-99e: Bandwidth Expansion wirkt IMMER - auch ohne
     * Pitch-Verschiebung: Die LPC-Analyse bildet bei gehaltenen Vokalen mit
     * Atem-/Rauschanteil sehr scharfe Pole aus, und die springen von Block zu
     * Block (gemessen: Koeffizienten-Jitter 0,053 bei 2 % Rauschen gegen
     * 0,0003 ohne). Die Ziel-Daempfung folgt jetzt symmetrisch aus |log2| von
     * Pitch-Faktor und Formant-Warp (lpc_update_gamma). */
    lpc_update_gamma(l);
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

void pl_lpc_set_formant_scale(PL_Lpc* l, double scale)
{
    if (l == NULL)
        return;
    if (!isfinite(scale))
        scale = 1.0;
    if (scale < 0.5) scale = 0.5;
    if (scale > 2.0) scale = 2.0;
    l->formantScale = scale;
    /* WP-99e: Warp weitet die Huellkurve und damit die Pole -> Daempfung
     * mitfuehren. */
    lpc_update_gamma(l);
}

double pl_lpc_get_formant_scale(const PL_Lpc* l)
{
    return (l != NULL) ? l->formantScale : 1.0;
}

double pl_lpc_get_burst_gain(const PL_Lpc* l)
{
    if (l == NULL)
        return 1.0;
    if (!isfinite(l->burstGain))
        return 1.0;
    if (l->burstGain < 0.02)
        return 0.02;
    if (l->burstGain > 1.0)
        return 1.0;
    return l->burstGain;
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

/* WP-101: Hyperbolische Kennlinie fuer Formant Depth. Exakte Endpunkte. */
double pl_lpc_mix_curve(double mix)
{
    if (!isfinite(mix) || mix >= 1.0)
        return 1.0;
    if (mix <= 0.0)
        return 0.0;
    return mix / (mix + PL_LPC_MIX_CURVE_ALPHA * (1.0 - mix));
}

void pl_lpc_set_nn_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    if (enabled != 0 && l->sampleRate > PL_FNN_MAX_SAFE_SR) {
        /* C3: NN nur <= 48 kHz; bei hoeheren Raten Cepstrum-Fallback. */
        l->nnEnabled = 0;
        l->cepstrumEnabled = 1;
        lpc_update_gamma(l);
        return;
    }
    l->nnEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_get_nn_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->nnEnabled : 0;
}

void pl_lpc_set_cepstrum_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    l->cepstrumEnabled = (enabled != 0) ? 1 : 0;
    lpc_update_gamma(l);
}

int pl_lpc_get_cepstrum_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->cepstrumEnabled : 0;
}

void pl_lpc_shared_set_cepstrum_enabled(PL_LpcShared* s, int enabled)
{
    if (s == NULL)
        return;
    s->cepstrumEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_shared_get_cepstrum_enabled(const PL_LpcShared* s)
{
    return (s != NULL) ? s->cepstrumEnabled : 0;
}

void pl_lpc_set_lookahead_enabled(PL_Lpc* l, int enabled)
{
    if (l == NULL)
        return;
    l->lookaheadEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_get_lookahead_enabled(const PL_Lpc* l)
{
    return (l != NULL) ? l->lookaheadEnabled : 0;
}

void pl_lpc_shared_set_lookahead_enabled(PL_LpcShared* s, int enabled)
{
    if (s == NULL)
        return;
    s->lookaheadEnabled = (enabled != 0) ? 1 : 0;
}

int pl_lpc_shared_get_lookahead_enabled(const PL_LpcShared* s)
{
    return (s != NULL) ? s->lookaheadEnabled : 0;
}

void pl_lpc_shared_set_allow_low_shelf(PL_LpcShared* s, int allow)
{
    if (s == NULL)
        return;
    s->allowLowShelf = (allow != 0) ? 1 : 0;
}

void pl_lpc_shared_set_source_f0(PL_LpcShared* s, double f0Hz, int voiced)
{
    if (s == NULL)
        return;
    s->extF0Hz    = (isfinite(f0Hz) && f0Hz > 0.0) ? f0Hz : 0.0;
    s->extVoiced  = (voiced != 0) ? 1 : 0;
    s->extF0Valid = 1;
}

void pl_lpc_set_source_f0(PL_Lpc* l, double f0Hz, int voiced)
{
    if (l == NULL)
        return;
    l->extF0Hz    = (isfinite(f0Hz) && f0Hz > 0.0) ? f0Hz : 0.0;
    l->extVoiced  = (voiced != 0) ? 1 : 0;
    l->extF0Valid = 1;
}

void pl_lpc_set_nn_model(PL_Lpc* l, int modelIndex)
{
    if (l == NULL)
        return;
    l->nnModel = (modelIndex > 0) ? modelIndex : 0;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_set_model(&l->nn, l->nnModel);
#endif
}

int pl_lpc_get_nn_model(const PL_Lpc* l)
{
    return (l != NULL) ? l->nnModel : 0;
}

void pl_lpc_set_nn_voiced(PL_Lpc* l, int voiced)
{
    if (l == NULL)
        return;
    l->nnVoiced = (voiced != 0) ? 1 : 0;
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
        l->sourceF0Hz = 0.0;
        lpc_update_gamma(l);
        return;
    }
    l->trackHz = PL_LPC_TRACK_RATIO * f0OutHz;
    /* WP-99e: Quell-f0 (vor dem Pitch-Shift) fuer den Hochton-Zuschlag der
     * Bandwidth Expansion. */
    l->sourceF0Hz = (l->factor > 0.05) ? (f0OutHz / l->factor) : 0.0;
    lpc_update_gamma(l);
}

/* Koeffizienten nur bei relevanter Aenderung neu rechnen (spart cos/sin und
 * vermeidet Koeffizientenspruenge bei minimalem Frequenz-Zittern).
 * Paket D.2: Statt den Hochpass an |log2(factor)| == 0.03 hart aus-/einzuschalten
 * (was bei Vibrato um Faktor 1.0 einen 90-Grad-Phasensprung + eingefrorenen
 * Biquad-Zustand als dumpfes Ploppen erzeugte), bleibt der Biquad durchgehend
 * warm und wird ueber trackMixTarget [0.015 .. 0.060] in 20 ms weich geblendet. */
static void lpc_update_tracking(PL_Lpc* l)
{
    double fc = l->trackHz;
    double dLog, w0, cw, sw, alpha, a0;

    if (fc > 0.40 * l->sampleRate)
        fc = 0.40 * l->sampleRate;
    if (fc < 20.0)
        fc = 0.0;                       /* aus */

    if (fc == 0.0) {
        l->trackMixTarget = 0.0;
        l->trackCur = 0.0;
        return;
    }

    dLog = fabs(log2((l->factor > 0.0 && isfinite(l->factor)) ? l->factor : 1.0));
    if (dLog <= 0.015)
        l->trackMixTarget = 0.0;
    else if (dLog >= 0.060)
        l->trackMixTarget = 1.0;
    else
        l->trackMixTarget = (dLog - 0.015) / 0.045;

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
        k[i] = l->nnOutK[i];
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

    /* Die Bandwidth Expansion und die Praegestaerke werden nachgefuehrt,
     * damit ein Parameterwechsel die Pole nicht sprunghaft verschiebt.
     * WP-99e: Die Daempfung greift ASYMMETRISCH - nach UNTEN (mehr Daempfung,
     * z. B. Note-On, Pitch-Sprung) mit 3 ms, damit die Nadelpole waehrend der
     * ersten Attack-Millisekunden gar nicht erst aufschwingen; nach OBEN
     * (weniger Daempfung) weiterhin weich mit 20 ms. */
    {
        const double gTau = (l->gamma < l->gammaCur) ? 0.003 : 0.020;
        const double gCoef = 1.0 - exp(-(double)nSamples
                                       / (gTau * l->sampleRate));
        const double mixCoef = 1.0 - exp(-(double)nSamples
                                         / (0.020 * l->sampleRate));
        l->gammaCur += (l->gamma - l->gammaCur) * gCoef;
        if (fabs(l->gammaCur - l->gamma) < 1.0e-6)
            l->gammaCur = l->gamma;
        /* WP-75: keine faktorabhaengige Absenkung mehr (siehe oben). Der
         * Wert kommt starr von aussen; geglaettet wird nur der Sprung beim
         * Parameterwechsel. */
        {
            const double mixTarget = l->formantMix;
            l->mixCur += (mixTarget - l->mixCur) * mixCoef;
            if (fabs(l->mixCur - mixTarget) < 1.0e-6)
                l->mixCur = mixTarget;
        }
    }

    if (l->shared != NULL) {
        /* Gemeinsame Analyse: Whitening IMMER mit der QUELL-Huellkurve A_src(z)
         * (ungedaempfter Satz aus shared->aCur, mit stimmenspezifischer BWE/Mix).
         * Die NN-Verschiebung 1/A_nn(z) wird erst bei pl_lpc_synthesize() auf
         * dem zeitrichtigen Satz angewendet! */
        const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
        const double* aBase = l->shared->aCur;
        l->aCur[0] = 1.0;
        lpc_damp_coefs(aBase, l->aCur, l->order, gkBase);
        l->lastActive = l->shared->lastActive;
    } else {
        /* Ungeteilter Modus: Eingangs-RMS VOR dem Ablegen im Verlauf nachfuehren
         * (gleiche 20-ms-Zeitkonstante wie rmsOut). */
        {
            double blockRms = 0.0;
            const double cIn = 1.0 - exp(-(double)nSamples / (0.020 * l->sampleRate));
            /* WP-104: 15-ms-Peak-Hold (siehe pl_lpc_shared_process). */
            const double cPk = 1.0 - exp(-(double)nSamples / (0.015 * l->sampleRate));
            if (in != NULL && in[0] != NULL) {
                double acc = 0.0;
                if (l->nChannels >= 2 && nChannels >= 2 && in[1] != NULL) {
                    for (k = 0; k < nSamples; ++k) {
                        const double raw0 = (double)in[0][k];
                        const double raw1 = (double)in[1][k];
                        const double v0 = isfinite(raw0) ? raw0 : 0.0;
                        const double v1 = isfinite(raw1) ? raw1 : 0.0;
                        const double v = 0.5 * (v0 + v1);
                        acc += v * v;
                    }
                } else {
                    for (k = 0; k < nSamples; ++k) {
                        const double raw = (double)in[0][k];
                        const double v = isfinite(raw) ? raw : 0.0;
                        acc += v * v;
                    }
                }
                blockRms = sqrt(acc / (double)nSamples);
                if (blockRms > 1.0e-5 && !(l->rmsIn > 1.0e-5))
                    l->rmsIn = blockRms;
                else
                    l->rmsIn += (blockRms - l->rmsIn) * cIn;
            } else {
                l->rmsIn += (0.0 - l->rmsIn) * cIn;
            }
            if (blockRms > l->rmsInBurst)
                l->rmsInBurst = blockRms;
            else
                l->rmsInBurst += (blockRms - l->rmsInBurst) * cPk;
            if (blockRms > l->rmsInPeak)
                l->rmsInPeak = blockRms;
            l->blockRmsCur = blockRms;
            lpc_onset_track_block(blockRms, l->rmsIn, nSamples, l->sampleRate,
                                  l->winLen, l->updSamples,
                                  &l->kOnsetBoostLeft, &l->rmsPrevBlock,
                                  &l->wasQuiet, &l->wasDeepSilence,
                                  &l->snapNextEst, &l->onsetAge);
        }

        if (l->updLeft <= 0) {
            int active = 0;
            const int paused = lpc_is_paused(l->blockRmsCur, l->rmsIn,
                                             l->rmsInPeak, l->kValid);
            if (!paused) {
                /* C4: genau eine Schaetzung je Update (Mono-Summe bei Stereo). */
                if (lpc_autocorrelation(l, 0)) {
                    double aNew[PL_LPC_ORDER + 1];
                    double kNew[PL_LPC_ORDER + 1];
                    if (lpc_levinson(l->acf, aNew, l->order, kNew)) {
                        double aSm[PL_LPC_ORDER + 1];
                        memset(aSm, 0, sizeof(aSm));

                        if (l->cepstrumEnabled && l->ceps != NULL) {
                            lpc_smooth_reflection_ceps(
                                l->kCur, &l->kValid, kNew, l->order,
                                l->updSamples, l->sampleRate, l->ceps,
                                l->lookaheadEnabled);
                        } else {
                            lpc_smooth_reflection(
                                l->kCur, &l->kValid, kNew,
                                l->order, l->updSamples, l->sampleRate,
                                &l->kOnsetBoostLeft,
                                &l->snapNextEst, l->onsetAge);
                        }
                        /* Whitening stets aus den geglaetteten QUELL-Koeffizienten
                         * (A_src); NN-Ziel 1/A_nn wird erst in pl_lpc_synthesize()
                         * erzeugt, damit sich A_nn im ungeteilten Pfad nicht selbst
                         * aufhebt. */
                        lpc_from_reflection(l->kCur, aSm, l->order);

                        {
                            const double gkBase = l->gammaCur
                                * pl_lpc_mix_curve(l->mixCur);
                            lpc_damp_coefs(aSm, aSm, l->order, gkBase);
                        }

                        memcpy(l->aCur, aSm,
                               sizeof(double) * (PL_LPC_ORDER + 1));
                        active = 1;
                    }
                }
            } else {
                /* Pausen-Freeze: Koeffizienten unveraendert, Zeitstempel laeuft. */
                active = l->lastActive;
            }
            if (l->kOnsetBoostLeft > 0) {
                l->kOnsetBoostLeft = (l->kOnsetBoostLeft > l->updSamples)
                    ? (l->kOnsetBoostLeft - l->updSamples) : 0;
            }
            l->lastActive = active;
            l->updLeft = l->updSamples;
            lpc_store_coefs(l, l->aCur, l->kCur, l->kValid, l->rmsIn);
        }
    }

    /* Inverse Filterung mit dem Satz, der fuer diesen Block gilt.
     * WP-88c: ein gespiegeltes Koeffizienten-Array und ein zusammenhaengendes
     * SIMD-Dot ersetzen die maskierte Einzelabfrage pro Tap. */
    {
        const int ord = l->order;
        double aRev[PL_LPC_ORDER];
        int kk;
        /* WP-104: Solange noch kein gueltiger Satz existiert (Kaltstart nach
         * Reset, aCur = [1, 0, ...]), darf der Residual NICHT das rohe Signal
         * sein. PSYNCs 40-ms-OLA-Fenster kreuzt sonst Sample 2048 und schiebt
         * un-gewhitete Rohdaten in den frisch scharfen 1/A(z)-Filter
         * (gemessen: +35..+46 dB Ausreisser, ~0,8 s Nachklingen). */
        const int haveEstimate = (l->shared != NULL) ? l->shared->kValid
                                                     : l->kValid;

        for (kk = 0; kk < ord; ++kk)
            aRev[kk] = l->aCur[ord - kk];

        for (i = 0; i < nSamples; ++i) {
            for (ch = 0; ch < l->nChannels; ++ch) {
                const float* src = (in != NULL)
                    ? ((ch < nChannels && in[ch] != NULL) ? in[ch] : in[0])
                    : NULL;
                double raw = (src != NULL) ? (double)src[i] : 0.0;
                if (!isfinite(raw))
                    raw = 0.0;
                const double x = raw - l->preAlpha * l->preState[ch];
                double e = x;
                int pos = l->invPos[ch];
                const int base = pos + (PL_LPC_STATE_RING - (ord - 1));

                l->preState[ch] = raw;

                e -= pl_simd_dot_f64(aRev, &l->invState[ch][base], ord);
                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->invState[ch][pos] = x;
                l->invState[ch][pos + PL_LPC_STATE_RING] = x;
                l->invPos[ch] = pos;

                /* Im gemeinsamen Modus fuehrt die shared-Instanz den Ring. */
                if (l->shared == NULL)
                    l->win[ch][l->winPos] = (float)x;

                if (!isfinite(e))
                    e = 0.0;
                if (residual[ch] != NULL)
                    residual[ch][i] = haveEstimate ? (float)e : 0.0f;
            }
            if (l->shared == NULL) {
                l->winPos = (l->winPos + 1) % l->winLen;
                /* Fix (WP-48): Fuellstand des Analysefensters mitzaehlen. */
                if (l->winFill < l->winLen)
                    l->winFill++;
            }
        }
    }

    if (l->shared == NULL) {
        l->tAbs   += nSamples;
        l->updLeft -= nSamples;
        if (l->updLeft < 0)
            l->updLeft = 0;
    }
}

/* ---- 2b. Impulsantwort fuer den Formant-Shift-Pfad (WP-62) -------------- */
static void lpc_build_ir(PL_Lpc* l, const double* aIn, double alpha)
{
    double fwdState[PL_LPC_ORDER];
    double* h = l->irScratch;
    double de = 0.0;
    int need, n, k;

    if (!isfinite(alpha) || alpha < 0.25)
        alpha = 0.25;
    if (alpha > 4.0)
        alpha = 4.0;

    need = (int)ceil(alpha * (double)(l->irTaps - 1)) + 2;
    if (need < 2)
        need = 2;
    if (need > l->irScratchLen)
        need = l->irScratchLen;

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

    /* Zeitskalierung h'(n) = alpha * h(alpha*n), linear interpoliert. */
    for (n = 0; n < l->irTaps; ++n) {
        const double pos = alpha * (double)n;
        if (pos >= (double)(need - 1)) {
            l->ir[n] = 0.0;
        } else {
            const int i0 = (int)floor(pos);
            const double fr = pos - (double)i0;
            l->ir[n] = alpha * (h[i0] + (h[i0 + 1] - h[i0]) * fr);
        }
    }
    /* Sanftes Hann-Ausklingen auf den letzten (32 * srScale) Taps. */
    {
        const int fade = (l->irTaps / 16 > 0) ? (l->irTaps / 16) : 1;
        for (n = l->irTaps - fade; n < l->irTaps; ++n) {
            const double t = (double)(n - (l->irTaps - fade))
                           / (double)(fade - 1 > 0 ? fade - 1 : 1);
            const double w = 0.5 * (1.0 + cos(PL_LPC_PI * t));
            l->ir[n] *= w;
        }
    }
    l->ir[l->irTaps - 1] = 0.0;
}

/* ---- 2c. Spektral-Warp fuer WP-98 (SpecWarp512 -> Standard-IIR) --------- */
/* Verschiebt die Huelle |1/A(e^jw)| um den Faktor beta: der Betrag wird an
 * der Stelle k/beta gelesen, per Levinson-Durbin wieder zu einem stabilen
 * Praediktor gemacht und der Anregungsgewinn energieangepasst. */
static int lpc_spec_warp(PL_Lpc* l, const double* aIn, int order,
                         double beta, int nSamples,
                         double* aOut, double* outGain)
{
    double r[PL_LPC_ORDER + 1];
    double tmp[PL_LPC_ORDER + 1];
    double kNew[PL_LPC_ORDER + 1];
    double origSum = 0.0, warpSum = 0.0;
    double err;
    int k, i, j;

    if (l == NULL || aIn == NULL || aOut == NULL || outGain == NULL
        || l->warpRfft == NULL || !isfinite(beta) || !(beta > 0.0))
        return 0;

    memset(l->warpTd, 0, (size_t)l->warpFftN * sizeof(float));
    l->warpTd[0] = 1.0f;
    for (k = 1; k <= order && k < l->warpFftN; ++k)
        l->warpTd[k] = (float)(-aIn[k]);

    pl_rfft_forward(l->warpRfft, l->warpTd, l->warpFd);

    /* WP-99e: Boden 1e-6 statt 1e-8. Auf Nadelpolen (+60 dB) rutschte die
     * Inversion sonst in eine praktisch singulaere Toeplitz-Matrix und der
     * Levinson-Schritt lieferte Ausreisser-Reflexionen. 1e-6 laesst weiterhin
     * 60 dB Dynamik zu. */
    for (k = 0; k <= l->warpFftN2; ++k) {
        const float re = crealf(l->warpFd[k]);
        const float im = cimagf(l->warpFd[k]);
        float s = 1.0f / (re * re + im * im + 1.0e-6f);
        if (!isfinite(s) || s < 0.0f)
            s = 0.0f;
        l->warpSpec[k] = s;
    }
    origSum = 0.5 * ((double)l->warpSpec[0]
                     + (double)l->warpSpec[l->warpFftN2]);
    for (k = 1; k < l->warpFftN2; ++k)
        origSum += (double)l->warpSpec[k];

    {
        const float invBeta = (float)(1.0 / beta);
        for (k = 0; k <= l->warpFftN2; ++k) {
            const float pos = (float)k * invBeta;
            float val;
            if (pos <= 0.0f) {
                val = l->warpSpec[0];
            } else if (pos >= (float)l->warpFftN2) {
                val = l->warpSpec[l->warpFftN2];
            } else {
                const int b0 = (int)pos;
                const float fr = pos - (float)b0;
                val = l->warpSpec[b0]
                    + (l->warpSpec[b0 + 1] - l->warpSpec[b0]) * fr;
            }
            l->warpFd[k] = cmplxf(val, 0.0f);
        }
    }
    warpSum = 0.5 * ((double)crealf(l->warpFd[0])
                     + (double)crealf(l->warpFd[l->warpFftN2]));
    for (k = 1; k < l->warpFftN2; ++k)
        warpSum += (double)crealf(l->warpFd[k]);

    pl_rfft_backward(l->warpRfft, l->warpFd, l->warpTd);

    for (k = 0; k <= order && k < l->warpFftN; ++k)
        r[k] = (double)l->warpTd[k];
    if (!isfinite(r[0]) || !(r[0] > 1.0e-12))
        return 0;
    r[0] *= (1.0 + 1.0e-6);

    /* Levinson-Durbin mit harter Reflexionsklemmung -> garantiert stabil.
     * WP-99e: Klemmung jetzt bei +-0.992 (vorher 0.995) und die Koeffizienten
     * werden als Reflexionen in kNew gesammelt, weil der Satz anschliessend
     * geglaettet und aus den Reflexionen neu aufgebaut wird. */
    memset(aOut, 0, sizeof(double) * (size_t)(order + 1));
    aOut[0] = 1.0;
    for (i = 0; i <= order; ++i)
        kNew[i] = 0.0;
    err = r[0];
    for (i = 1; i <= order; ++i) {
        double acc = r[i];
        double rc;
        for (j = 1; j < i; ++j)
            acc -= aOut[j] * r[i - j];
        rc = acc / err;
        if (!isfinite(rc)) {
            aOut[0] = 1.0;
            for (j = 1; j <= order; ++j)
                aOut[j] = 0.0;
            return 0;
        }
        if (rc > 0.992)  rc = 0.992;
        if (rc < -0.992) rc = -0.992;
        kNew[i] = rc;
        memcpy(tmp, aOut, sizeof(double) * (size_t)i);
        aOut[i] = rc;
        for (j = 1; j < i; ++j)
            aOut[j] = tmp[j] - rc * tmp[i - j];
        err *= (1.0 - rc * rc);
        if (!(err > 1.0e-12)) {
            for (j = i + 1; j <= order; ++j)
                kNew[j] = 0.0;
            break;
        }
    }

    {
        const double ratio = (warpSum > 1.0e-12 && origSum > 1.0e-12)
                                ? (origSum / warpSum) : 1.0;
        double g = sqrt((err > 1.0e-12 ? err : 1.0) * ratio);
        double alpha;

        if (!isfinite(g))
            g = 1.0;
        /* WP-99e: Gewinnfenster [0.35, 2.5] statt [0.25, 4.0]. */
        if (g < 0.35) g = 0.35;
        if (g > 2.5)  g = 2.5;

        /* WP-99e + WP-115: Keep 25 ms EMA on steady vowels and smooth glides
         * (preserving WP-99e zero-spike stability on Nicolas Vocal Glide up.wav),
         * while accelerating smoothly down to 3 ms on large spectral jumps
         * (e.g. sibilant -> vowel) in Cepstrum LPC so a sibilant high-pass filter
         * cannot linger 50 ms into the next vowel. Classic LPC stays bit-identical. */
        {
            double tau = 0.025;
            if (l->cepstrumEnabled && l->kWarpValid) {
                const int mN = (order < 16) ? order : 16;
                double sumDiff = 0.0;
                for (i = 1; i <= mN; ++i)
                    sumDiff += fabs(kNew[i] - l->kWarpCur[i]);
                {
                    const double meanDiff = (mN > 0) ? (sumDiff / (double)mN) : 0.0;
                    if (meanDiff > 0.04) {
                        double frac = (meanDiff - 0.04) / 0.12;
                        if (frac > 1.0) frac = 1.0;
                        tau = 0.025 + (0.003 - 0.025) * frac;
                    }
                }
            }
            alpha = (l->sampleRate > 0.0 && nSamples > 0)
                        ? 1.0 - exp(-(double)nSamples / (tau * l->sampleRate))
                        : 1.0;
        }
        if (alpha < 0.0) alpha = 0.0;
        if (alpha > 1.0) alpha = 1.0;
        if (!l->kWarpValid) {
            l->kWarpCur[0] = 1.0;
            for (i = 1; i <= order; ++i)
                l->kWarpCur[i] = kNew[i];
            l->warpGainCur = g;
            l->kWarpValid = 1;
        } else {
            for (i = 1; i <= order; ++i)
                l->kWarpCur[i] += (kNew[i] - l->kWarpCur[i]) * alpha;
            l->warpGainCur += (g - l->warpGainCur) * alpha;
        }
        lpc_from_reflection(l->kWarpCur, aOut, order);
        *outGain = l->warpGainCur;
    }
    return 1;
}

/* ---- 3. Forward-Filterung ---------------------------------------------- */
void pl_lpc_synthesize(PL_Lpc* l, const float* const* residual,
                       float* const* out, int nChannels, int nSamples)
{
    double a[PL_LPC_ORDER + 1];
    double aRev[PL_LPC_ORDER];
    double irRev[PL_LPC_IR_MAX_TAPS];
    long long tAna;
    double rmsInRef = 0.0;
    /* WP-104: zeitgleiche 15-ms-Peak-Hold-Referenz fuer die Burst-Sperre. */
    double rmsInBurstRef = 0.0;
    double gStart, gEnd;
    /* WP-99e: burstGain-Rampe getrennt von der gainCur-Rampe fuehren. */
    double bStartVal = 1.0, bEndVal = 1.0;
    int i, ch, k, useIr = 0, useWarp = 0;
    int edgeSteep = 0;
    long long blkShift = 0LL;

    if (l == NULL || !l->prepared || out == NULL || nSamples <= 0)
        return;
    if (nSamples > l->maxBlock)
        nSamples = l->maxBlock;
    if (nChannels > l->nChannels)
        nChannels = l->nChannels;
    if (nChannels < 1)
        nChannels = 1;

    lpc_update_tracking(l);

    /* Task 4: Cepstrum LPC analysiert Block t0 und stellt tAbs danach auf
     * t0 + nSamples. Die Synthese muss deshalb um genau einen Block
     * zurueckgreifen, damit 1/A(z) auf demselben Block liegt wie das
     * Whitening. Classic LPC bleibt bei 0 (bit-identisch). */
    {
        const int cepsActive = (l->shared != NULL)
            ? (l->shared->cepstrumEnabled != 0)
            : (l->cepstrumEnabled != 0);
        blkShift = cepsActive ? (long long)nSamples : 0LL;
    }

    /* Erster Satz des Blocks; Zeitbezug = exakt um l->delay zurueck, damit
     * Whitening A_src(t) und Synthese 1/A(t) stets paarig zum selben
     * Analysezeitpunkt passen (kein Resonanz-Ueberschwinger bei Vokal-/
     * Sibilant-Wechseln). */
    {
        if (l->shared != NULL) {
            tAna = pl_lpc_shared_time(l->shared) - blkShift
                 - (long long)l->delay;
            (void)lpc_sync_coefs_shared(l, tAna);
            if (l->sharedCoefIdx >= 0) {
                rmsInRef = l->shared->rmsHist[l->sharedCoefIdx];
                rmsInBurstRef =
                    l->shared->rmsBurstHist[l->sharedCoefIdx];
            }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
            if (l->nnEnabled && l->sharedCoefIdx >= 0
                && l->shared->kValidHist[l->sharedCoefIdx]) {
                double kTgt[PL_LPC_ORDER + 1];
                double aNn[PL_LPC_ORDER + 1];
                const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
                double eSrc, eTgt, gRatio;
                lpc_formant_nn_k(l, l->shared->kHist[l->sharedCoefIdx],
                                 kTgt, nSamples);
                lpc_from_reflection(kTgt, aNn, l->order);
                a[0] = 1.0;
                lpc_damp_coefs(aNn, a, l->order, gkBase);
                /* Fix 1: analytischer Gewinnabgleich G_src/G_tgt, damit der
                 * NN-Ziel-Satz (z. B. bei Down-Pitch C2) nicht 3..5x heisser
                 * ist als die Quell-Huellkurve. */
                eSrc = lpc_pred_err_prod(l->shared->kHist[l->sharedCoefIdx],
                                         l->order, gkBase);
                eTgt = lpc_pred_err_prod(kTgt, l->order, gkBase);
                gRatio = sqrt(eTgt / eSrc);
                if (!isfinite(gRatio)) gRatio = 1.0;
                if (gRatio < 0.15) gRatio = 0.15;
                if (gRatio > 3.0)  gRatio = 3.0;
                l->bweGain = gRatio;
            } else {
                lpc_apply_coefs_shared(l, a);
            }
#else
            lpc_apply_coefs_shared(l, a);
#endif
        } else {
            tAna = l->tAbs - blkShift - (long long)l->delay;
            (void)lpc_sync_coefs(l, tAna);
            if (l->coefIdx >= 0 && l->rmsHist != NULL) {
                rmsInRef = l->rmsHist[l->coefIdx];
                if (l->rmsBurstHist != NULL)
                    rmsInBurstRef = l->rmsBurstHist[l->coefIdx];
            }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
            if (l->nnEnabled && l->coefIdx >= 0 && l->kHist != NULL
                && l->kValidHist != NULL && l->kValidHist[l->coefIdx]) {
                double kTgt[PL_LPC_ORDER + 1];
                double aNn[PL_LPC_ORDER + 1];
                const double gkBase = l->gammaCur * pl_lpc_mix_curve(l->mixCur);
                double eSrc, eTgt, gRatio;
                lpc_formant_nn_k(l, l->kHist[l->coefIdx], kTgt, nSamples);
                lpc_from_reflection(kTgt, aNn, l->order);
                a[0] = 1.0;
                lpc_damp_coefs(aNn, a, l->order, gkBase);
                /* Fix 1: analytischer Gewinnabgleich G_src/G_tgt (siehe oben). */
                eSrc = lpc_pred_err_prod(l->kHist[l->coefIdx], l->order, gkBase);
                eTgt = lpc_pred_err_prod(kTgt, l->order, gkBase);
                gRatio = sqrt(eTgt / eSrc);
                if (!isfinite(gRatio)) gRatio = 1.0;
                if (gRatio < 0.15) gRatio = 0.15;
                if (gRatio > 3.0)  gRatio = 3.0;
                l->bweGain = gRatio;
            } else {
                lpc_apply_coefs(l, a);
            }
#else
            lpc_apply_coefs(l, a);
#endif
        }
    }

    /* WP-62: Bei formantShift < 1 wandert die Spektralhuelle mit der Tonhoehe.
     * Paket D.2: Solange formantShift < 0.999 gesetzt ist, bleibt der FIR-Zweig
     * auch beim Durchgang durch alpha == 1.0 durchgehend aktiv (kein harter
     * Sprung zwischen FIR-Historie und eingefrorenem IIR-Zustand bei Vibrato).
     * Bei Default formantShift == 1.0 (>= 0.999) laeuft weiterhin der schnelle IIR. */
    if (l->formantShift < 0.999) {
        const double fr = (isfinite(l->factor) && l->factor > 0.0)
                              ? l->factor : 1.0;
        /* WP-98: direkte Formant-Skalierung komponiert mit der Stauchung. */
        double alpha = pow(fr, 1.0 - l->formantShift) * l->formantScale;
        if (!isfinite(alpha) || alpha < 0.25)
            alpha = 0.25;
        if (alpha > 4.0)
            alpha = 4.0;
        lpc_build_ir(l, a, alpha);
        useIr = 1;
    } else if (fabs(l->formantScale - 1.0) > 1.0e-4
               && l->warpRfft != NULL) {
        /* WP-98: SpecWarp512 im Standard-IIR-Pfad (kein FIR, kein Wechsel der
         * Filtertopologie -> klickfrei beim Hochdrehen von 0 %). */
        double aWarp[PL_LPC_ORDER + 1];
        double wGain = 1.0;
        if (lpc_spec_warp(l, a, l->order, l->formantScale, nSamples,
                          aWarp, &wGain)) {
            for (k = 1; k <= l->order; ++k)
                a[k] = aWarp[k];
            l->bweGain *= wGain;
            if (!isfinite(l->bweGain) || l->bweGain < 0.15)
                l->bweGain = 0.15;
            if (l->bweGain > 4.0)
                l->bweGain = 4.0;
            useWarp = 1;
        }
    } else {
        /* WP-99e: Warp inaktiv -> beim Wiedereinschalten wieder vom aktuellen
         * Huellkurven-Satz starten (sonst springt die Glaettung aus einem
         * veralteten Polsatz). */
        l->kWarpValid  = 0;
        l->warpGainCur = 1.0;
    }

    /* WP-88c: gespiegelte Koeffizienten fuer das SIMD-Dot. */
    if (useIr) {
        for (k = 0; k < l->irTaps; ++k)
            irRev[k] = l->ir[l->irTaps - 1 - k];
    } else {
        for (k = 0; k < l->order; ++k)
            aRev[k] = a[l->order - k];
    }

    /* Paket S.2: Voraussetzungen fuer den Pegelregler, der JETZT erst nach dem
     * unskalierten Filterdurchlauf folgt (Hysterese fuer den -50-dBFS-Pausen-
     * Freeze und der Flankenschutz). */
    {
        if (rmsInRef > l->rmsInPeak)
            l->rmsInPeak = rmsInRef;
        if (l->rmsInPeak < 0.006) {
            /* Leises synthetisches Testsignal (z. B. psola_formant bei -53 dBFS). */
            l->gainActive = (rmsInRef >= 0.0005 && l->rmsOut >= 0.0005) ? 1 : 0;
        } else if (!l->gainActive) {
            if (rmsInRef >= 0.006 && l->rmsOut >= PL_LPC_GAIN_ACTIVE_RMS)
                l->gainActive = 1;
        } else {
            if (rmsInRef < PL_LPC_GAIN_ACTIVE_RMS || l->rmsOut < PL_LPC_GAIN_ACTIVE_RMS)
                l->gainActive = 0;
        }

        if (l->rmsInPrev > 0.0) {
            if (rmsInRef > 2.2 * l->rmsInPrev || rmsInRef < 0.45 * l->rmsInPrev) {
                const int edgeHold = (int)(0.030 * l->sampleRate);
                if (l->onsetHoldLeft < edgeHold)
                    l->onsetHoldLeft = edgeHold;
                edgeSteep = 1;
            }
        }

        gStart = l->gainCur;
        gEnd = gStart;
    }

    /* ---- Pass 1: unskaliert in synBuf filtern, exakten Block-RMS messen ---- */
    {
        const double trackCoef = 1.0 - exp(-1.0 / (0.020 * l->sampleRate));
        l->accOut = 0.0;
        for (i = 0; i < nSamples; ++i) {
        l->trackMix += (l->trackMixTarget - l->trackMix) * trackCoef;
        if (l->trackMixTarget == 0.0 && l->trackMix < 1.0e-6)
            l->trackMix = 0.0;
        else if (l->trackMixTarget == 1.0 && l->trackMix > 1.0 - 1.0e-6)
            l->trackMix = 1.0;

        /* IIR-Zweig: Satzwechsel sample-genau nachziehen. Im NN-Pfad bleibt der
         * pro Block berechnete Ziel-Satz konstant, der Cursor rueckt mit. */
        if (!useIr && i > 0) {
            const int changed = (l->shared != NULL)
                ? lpc_sync_coefs_shared(l, tAna + i)
                : lpc_sync_coefs(l, tAna + i);
            /* WP-98: im Warp-Pfad aRev NICHT mit ungewarpter Koeffizienten
             * ueberschreiben, wenn delay % 128 != 0 mitten im Frame. */
            if (changed && !l->nnEnabled && !useWarp) {
                if (l->shared != NULL)
                    lpc_apply_coefs_shared(l, a);
                else
                    lpc_apply_coefs(l, a);
                for (k = 0; k < l->order; ++k)
                    aRev[k] = a[l->order - k];
            }
        }

        for (ch = 0; ch < l->nChannels; ++ch) {
            const float* src = (residual != NULL)
                ? ((ch < nChannels && residual[ch] != NULL)
                       ? residual[ch] : residual[0])
                : NULL;
            double e = (src != NULL) ? (double)src[i] : 0.0;
            double yout = 0.0;
            if (!isfinite(e))
                e = 0.0;

            if (l->trackCur > 0.0) {
                const double hp = l->tb0 * e + l->tb1 * l->trX1[ch]
                                + l->tb2 * l->trX2[ch]
                                - l->ta1 * l->trY1[ch] - l->ta2 * l->trY2[ch];
                const double hpSafe = isfinite(hp) ? hp : 0.0;
                l->trX2[ch] = l->trX1[ch];
                l->trX1[ch] = e;
                l->trY2[ch] = l->trY1[ch];
                l->trY1[ch] = hpSafe;
                if (l->trackMix > 0.0)
                    e = (1.0 - l->trackMix) * e + l->trackMix * hpSafe;
            }

            if (useIr) {
                double acc;
                const int idx = l->irPos;
                l->irHist[ch][idx] = e;
                l->irHist[ch][idx + l->irTaps] = e;
                acc = pl_simd_dot_f64(irRev, &l->irHist[ch][idx + 1],
                                      l->irTaps);
                if (!isfinite(acc))
                    acc = 0.0;
                yout = acc * l->bweGain;
            } else {
                double y = e;
                double yo;
                int pos = l->fwdPos[ch];
                const int base = pos + (PL_LPC_STATE_RING - (l->order - 1));

                y += pl_simd_dot_f64(aRev, &l->fwdState[ch][base], l->order);

                if (!isfinite(y) || fabs(y) > 1.0e6) {
                    y = 0.0;
                    memset(l->fwdState[ch], 0, sizeof(l->fwdState[ch]));
                    l->deState[ch] = 0.0;
                }

                pos = (pos + 1) & PL_LPC_STATE_MASK;
                l->fwdState[ch][pos] = y;
                l->fwdState[ch][pos + PL_LPC_STATE_RING] = y;
                l->fwdPos[ch] = pos;

                yo = y * l->bweGain + l->preAlpha * l->deState[ch];
                l->deState[ch] = isfinite(yo) ? yo : 0.0;
                yout = l->deState[ch];
            }

            /* Unskaliert ablegen; Pegel UNGESKALIERT auf Kanal 0 messen. */
            l->synBuf[ch][i] = isfinite(yout) ? yout : 0.0;
            if (ch == 0 && isfinite(yout))
                l->accOut += yout * yout;
        }
        if (useIr)
            l->irPos = (l->irPos + 1) % l->irTaps;
        }
    }

    /* ---- Regler im SELBEN Block (Fix 2): blockOutRms -> rmsOut -> gainCur ---
     * Ein +13-dB-Burst wird damit noch im 2,67-ms-Block erkannt und gedeckelt,
     * statt erst im naechsten Block (das war die Ursache des Ueberschwingers). */
    {
        const double blockOutRms = sqrt(l->accOut / (double)nSamples);
        const double rmsInEff = (rmsInRef > 1.0e-6) ? rmsInRef : 1.0e-6;
        const double gTau = (l->coldLeft > 0) ? 0.040 : 0.100;
        const double gBlock = 1.0 - exp(-(double)nSamples / (gTau * l->sampleRate));

        /* Ausgangshuelle wie bisher (20 ms) fuer den Regler. Der INSTANTANE
         * blockOutRms wird NUR fuer den harten Burst-Deckel benutzt - so bleibt
         * das Regelverhalten der bestehenden Pegel-Tests (S1/S2b/S3a) erhalten,
         * waehrend Attack-Bursts trotzdem im selben Block gedeckelt werden. */
        gEnd = gStart;
        {
            const double rmsOutEff = (l->rmsOut > 1.0e-6) ? l->rmsOut : 1.0e-6;
            /* Reglerziel aus der VERZOEGERTEN Ausgangshuelle - exakt wie bisher,
             * damit S1/S2b/S3a unveraendert bleiben. Der Attack-Burst wird von
             * der separaten Ausgangssperre unten abgefangen. */
            double target = rmsInEff / rmsOutEff;

            if (target < 0.25) target = 0.25;
            if (target > 3.0)  target = 3.0;

            /* Regler wie bisher (Package S/F.1b): im Onset-/Flankenschutz nur
             * Erholung unter 1.0, im eingeschwungenen Zustand beide Richtungen,
             * in der Pause einfrieren. Der Schutz gegen Attack-Ausbrueche kommt
             * aus dem harten Block-Deckel weiter unten, der UNABHAENGIG vom
             * Regelzweig greift (auch bei gainCur am Boden / onsetHold). Damit
             * bleiben die bestehenden Pegel-Tests S1/S2b/S3a unberuehrt. */
            if (l->gainActive) {
                if (l->onsetHoldLeft > 0 || edgeSteep) {
                    /* F.1b: keinen Aufwaerts-Boost > 1.0; Erholung < 1.0 -> 1.0
                     * nur, wenn der Ausgang tatsaechlich LEISER als der Eingang. */
                    if (gStart < 1.0 && target > gStart
                        && blockOutRms <= rmsInRef) {
                        const double holdTarget = (target < 1.0) ? target : 1.0;
                        const double recBlock = 1.0 - exp(-(double)nSamples
                                                          / (0.030 * l->sampleRate));
                        gEnd = gStart + (holdTarget - gStart) * recBlock;
                        if (gEnd < 0.10) gEnd = 0.10;
                        if (gEnd > 1.0)  gEnd = 1.0;
                    }
                } else {
                    gEnd = gStart + (target - gStart) * gBlock;
                    if (gEnd < 0.10) gEnd = 0.10;
                    if (gEnd > 3.0)  gEnd = 3.0;
                    if (l->coldLeft > 0)
                        l->coldLeft = (l->coldLeft > nSamples)
                            ? (l->coldLeft - nSamples) : 0;
                }
            } else {
                l->coldLeft = (int)(0.250 * l->sampleRate);
                l->onsetHoldLeft = (int)(0.030 * l->sampleRate);
                gEnd = gStart;
            }
            /* Attack-Sperre UNABHAENGIG vom Regelzweig: stetige Kennlinie ab
             * 2.0x Eingangs-RMS (keine harte 2.5->1.5-Abrisskante), sanft ueber
             * die 128 Samples des Blocks heruntergerampt (klickfrei!) und
             * weich (12 ms) wieder erholt. */
            {
                const double bgStart = l->burstGain;
                /* WP-104: Referenz ist die lautere der beiden Hüllen. Die
                 * 20-ms-Mittelung (rmsInRef) bleibt fuer gainCur/Level-Regel
                 * unveraendert; nur die Burst-Sperre prueft gegen die
                 * 15-ms-Spitze, damit ein einzelner Glottis-Puls keinen
                 * Limiter-Duck (f0/2-Subharmonik) ausloest. */
                const double burstRef = (rmsInBurstRef > rmsInRef)
                    ? rmsInBurstRef : rmsInRef;
                double need = 1.0;
                if (burstRef > 1.0e-5 && blockOutRms * gStart > 2.0 * burstRef
                    && gStart > 1.0e-9) {
                    need = (2.0 * burstRef) / (blockOutRms * gStart);
                    if (need < 0.02) need = 0.02;
                    if (need > 1.0)  need = 1.0;
                }
                if (need < bgStart) {
                    l->burstGain = need;
                } else {
                    const double cUp = 1.0 - exp(-(double)nSamples
                                                 / (0.012 * l->sampleRate));
                    l->burstGain = bgStart + (need - bgStart) * cUp;
                    if (l->burstGain > 1.0) l->burstGain = 1.0;
                }
                /* Ausgangshuelle fuer den NAECHSTEN Block (20 ms, wie bisher). */
                if (isfinite(blockOutRms)) {
                    const double cOut = 1.0 - exp(-(double)nSamples / (0.020 * l->sampleRate));
                    l->rmsOut += (blockOutRms - l->rmsOut) * cOut;
                }
                if (l->onsetHoldLeft > 0)
                    l->onsetHoldLeft = (l->onsetHoldLeft > nSamples)
                        ? (l->onsetHoldLeft - nSamples) : 0;
                l->gainCur = gEnd;
                /* WP-99e: gainCur und burstGain getrennt in Pass 2 rampen.
                 * Die alte Kopplung (gStart*bgStart -> gEnd*bgEnd) verteilte
                 * einen Burst-Abfall auf den ganzen 128-Sample-Block, sodass
                 * die ersten ~1,3 ms des Resonanzspitzen-Blocks mit 50..100 %
                 * Verstaerkung durchgingen. */
                bStartVal = bgStart;
                bEndVal   = l->burstGain;
            }
        }
        l->rmsInPrev = rmsInRef;
        l->accOut = 0.0;
    }

    /* ---- Pass 2: gStart -> gEnd sample-genau anwenden (klickfrei) ----
     * WP-99e: Der burstGain-Abfall (bEndVal < bStartVal) laeuft jetzt in
     * 8 Samples (~0,17 ms @ 48 kHz) herunter und haelt dann; die Erholung
     * laeuft wie bisher weich ueber den ganzen Block. Damit erreicht die
     * Daempfung die Resonanzspitze, bevor sie hoerbar wird, ohne dass die
     * Blende selbst klickt (C0-stetig, 8 Samples). */
    {
        const int attackN = (nSamples < 8) ? nSamples : 8;
        const int isDrop = (bEndVal < bStartVal) ? 1 : 0;

        for (i = 0; i < nSamples; ++i) {
            const double t = (nSamples > 1)
                ? ((double)(i + 1) / (double)nSamples) : 1.0;
            const double gGain = (nSamples > 1) ? gStart + (gEnd - gStart) * t
                                                : gEnd;
            double bgSample;

            if (isDrop) {
                if (attackN > 1 && i < attackN)
                    bgSample = bStartVal
                             + (bEndVal - bStartVal)
                               * ((double)(i + 1) / (double)attackN);
                else
                    bgSample = bEndVal;
            } else {
                bgSample = (nSamples > 1)
                    ? bStartVal + (bEndVal - bStartVal) * t
                    : bEndVal;
            }

            {
                const double gSample = gGain * bgSample;
                for (ch = 0; ch < l->nChannels; ++ch) {
                    double scaled = l->synBuf[ch][i] * gSample;
                    if (!isfinite(scaled))
                        scaled = 0.0;
                    if (out[ch] != NULL)
                        out[ch][i] = (float)scaled;
                }
            }
        }
    }
}
