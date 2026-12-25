/*
 * PitchLab - LPC internal shared header (WP-121 Stage 3).
 *
 * Included exclusively by src/dsp/pl_lpc*.c. Not part of the public API.
 */

#ifndef PL_LPC_INTERNAL_H_INCLUDED
#define PL_LPC_INTERNAL_H_INCLUDED

#include "pl_lpc.h"
#include "pl_simd_math.h"
#include "pl_fft.h"
#include "pl_formant.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"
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


/* Internal cross-TU helpers (pl_lpc_i_* prefix). */
int pl_lpc_i_sr_scale(double sampleRate);
void pl_lpc_i_ceps_destroy(PL_LpcCepsWork** wp);
int pl_lpc_i_ceps_ensure(PL_LpcCepsWork** wp, double sampleRate);
void pl_lpc_i_ceps_reset(PL_LpcCepsWork* w);
int pl_lpc_i_clamp_int(int v, int lo, int hi);
void pl_lpc_i_identity(double* a);
int pl_lpc_i_is_paused(double blockRms, double rmsIn, double rmsInPeak, int kValid);
void pl_lpc_i_onset_track_block(double blockRms, double rmsIn, int nSamples, double sampleRate, int winLen, int updSamples, int* kOnsetBoostLeft, double* rmsPrevBlock, int* wasQuiet, int* wasDeepSilence, int* snapNextEst, int* onsetAge);
void pl_lpc_i_smooth_reflection(double* kCur, int* kValid, const double* kNew, int order, int updSamples, double sampleRate, int* kOnsetBoostLeft, int* snapNextEst, int onsetAge);
void pl_lpc_i_smooth_reflection_ceps(double* kCur, int* kValid, const double* kNew, int order, int updSamples, double sampleRate, PL_LpcCepsWork* ceps, int lookaheadEnabled);
int pl_lpc_i_levinson(const double* r, double* a, int order, double* kOut);
void pl_lpc_i_from_reflection(const double* k, double* a, int order);
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
double pl_lpc_i_pred_err_prod(const double* k, int order, double gammaMix);
#endif
double pl_lpc_i_window_fill(const float* winCh, const double* hamming, int winPos, int n, double* tmp);
double pl_lpc_i_window_fill_mono_sum(const float* win0, const float* win1, const double* hamming, int winPos, int n, double* tmp);
void pl_lpc_i_autocorr_tail(int order, double* acf, int cepstrumEnabled, PL_LpcCepsWork* ceps, double sampleRate, const double* tmp, int allowLowShelf, int winLen, int extF0Valid, double extF0Hz, int extVoiced);
const double* pl_lpc_i_ceps_select_window(int cepstrumEnabled, PL_LpcCepsWork* ceps, const double* hamming, const double* hammingShort0, const double* hammingShortLA, int lookaheadEnabled);
void pl_lpc_i_damp_coefs(const double* aIn, double* aOut, int order, double gkBase);
int pl_lpc_i_sync_coefs_shared(PL_Lpc* l, long long want);
void pl_lpc_i_apply_coefs_shared(PL_Lpc* l, double* aOut);
void pl_lpc_i_fill_hamming(double* dst, int n);
void pl_lpc_i_fill_window_right(double* dst, int totalN, int winLen, double peakFrac);
void pl_lpc_i_update_tracking(PL_Lpc* l);
int pl_lpc_i_sync_history_cursor(const long long* histTime, int histPos, int* cursor, long long want);
void pl_lpc_i_apply_coefs(PL_Lpc* l, double* aOut);

#endif /* PL_LPC_INTERNAL_H_INCLUDED */
