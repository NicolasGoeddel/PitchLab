/*
 * PitchLab - Transienten-Sonde (WP-47 Motoren-Bewertung, nur Testhilfe)
 *
 * ZWECK
 *   Beantwortet reproduzierbar die Frage "wie knackig kommt ein Anschlag
 *   heraus". Der heutige Vocoder hat eine FESTE Fensterlaenge: lang loest den
 *   Bass, verschmiert aber Anschlaege; kurz ist knackig, kann den Bass nicht.
 *   Diese Sonde macht den Preis eines langen Fensters sichtbar - vor allem
 *   Energie, die VOR dem Anschlag erscheint (Vorlaeufer / "pre-ringing").
 *
 *   Sie ist bewusst ein reines Messwerkzeug: kein Produktivpfad, keine
 *   Engine-Anbindung, keine Parameter. Sie arbeitet offline auf zwei
 *   Mono-Puffern (trocken/nass) beliebiger Laenge und ist fuer jeden
 *   Motoren-Kandidaten wiederverwendbar.
 *
 * VERGLEICHSBASIS (wichtig)
 *   Der wahre Anschlag (Sample-Index im trockenen Raster) und die Latenz des
 *   zu pruefenden Nass-Pfads werden UEBERGEBEN, nicht geraten. Daraus ergibt
 *   sich der erwartete Nass-Anschlag
 *
 *       expectedOnset = trueOnsetSample + latencySamples
 *
 *   Alle Zeitangaben "ab Anschlag" beziehen sich auf diesen erwarteten
 *   Nass-Anschlag. Ein korrekt latenzkompensierter Pfad liefert damit
 *   Einsatzzeiten um 0, unabhaengig von der Hoehe der Latenz.
 *
 * MASSE (alle aus dem Nass-Puffer, ausser wo "trocken" steht)
 *   1. Einsatzzeit: Zeit vom erwarteten Anschlag bis zum Erreichen von 10 %,
 *      50 % und 90 % der Kurzzeit-RMS-Huellkurve. Negativ = das Mass wurde
 *      VOR dem erwarteten Anschlag erreicht (frueher Energieeintrag).
 *   2. Vorlaeufer-Energie: mittlere Leistung im Fenster [expectedOnset -
 *      precursorMs, expectedOnset), relativ zur mittleren Leistung im
 *      Anschlagsfenster [expectedOnset, expectedOnset + peakWindowMs),
 *      in dB. Kleiner (negativer) Wert = sauberer Anschlag; ein verschmierter
 *      Pfad hebt diesen Wert deutlich an.
 *   3. Spitzenfaktor (Peak-Erhalt): Spitze/RMS im Fenster um den Anschlag,
 *      fuer nass und trocken, plus Verhaeltnis in dB. Ein langes Fenster
 *      senkt den Spitzenfaktor (Anschlag wird flacher).
 *   4. Huellkurven-Korrelation: Pearson-Korrelation der Kurzzeit-Huellkurven
 *      von trocken (ab trueOnset) und nass (ab expectedOnset) im Fenster
 *      correlationMs. Nahe 1 = Anschlagform bleibt erhalten.
 *   5. Spektralfluss: mittlere normierte Betragsaenderung zwischen
 *      aufeinanderfolgenden Spektren (Hann-Fenster, ueberlappend) um den
 *      Anschlag, fuer nass und trocken. Hoch = harte Spektralaenderung
 *      ("knackig"), niedrig = weicher Uebergang. Nutzt die vorhandene FFT aus
 *      src/dsp/pl_fft.h - KEINE neue FFT-Abhaengigkeit.
 *
 * FENSTER UND SCHWELLEN (Defaults, im Spec ueberschreibbar)
 *   envHopMs       1,0 ms   Abtastung der Huellkurve
 *   envWinMs       5,0 ms   RMS-Fenster (5-10 ms sinnvoll)
 *   precursorMs   20,0 ms   Vorlaeufer-Fenster vor dem Anschlag
 *   peakWindowMs  20,0 ms   Anschlagsfenster (Vorlaeufer-Bezug, Spitzenfaktor)
 *   correlationMs 50,0 ms   Fenster der Huellkurven-Korrelation
 *   fluxMs        50,0 ms   Fenster des Spektralflusses
 *   fftSize      512        Zweierpotenz >= 16
 *   Schwellen der Einsatzzeit: 10 %, 50 %, 90 % des Huellkurven-Maximums.
 *
 * SPEICHER
 *   Die Messfunktion selbst allokiert NICHT. Alle Puffer (Huellkurven,
 *   FFT-Plaene, Fenster, Betragsspeicher) liegen im Aufrufer-Objekt
 *   PL_TransientWorkspace, das einmalig mit pl_transient_workspace_init()
 *   angelegt wird. Benoetigte Groessen: siehe Kommentar an der Init-Funktion.
 *
 * RUECKGABEN von pl_transient_measure()
 *   PL_TRANSIENT_OK       0  alles gemessen, Werte finit und brauchbar
 *   PL_TRANSIENT_STEADY   1  kein klarer Anschlag (Dauerklang); Werte finit,
 *                            aber als "steady" markiert
 *   PL_TRANSIENT_ERR_ARG   -1 ungueltige Argumente / Anschlag ausserhalb
 *   PL_TRANSIENT_ERR_SHORT -2 Puffer zu kurz fuer die Fenster
 *   PL_TRANSIENT_ERR_WORKSPACE -3 Workspace passt nicht (fftSize/Kapazitaet)
 *   PL_TRANSIENT_ERR_SILENT -4 Nass-Signal ist (nahezu) still
 *   Bei Fehlern (Rueckgabe < 0) bleibt das Ergebnis-Objekt auf definierte
 *   Null-/Bodenwerte gesetzt; es entstehen keine NaN/Inf.
 *
 * Reines C11, keine Host-Abhaengigkeit.
 */

#ifndef PL_TRANSIENT_PROBE_H_INCLUDED
#define PL_TRANSIENT_PROBE_H_INCLUDED

#include "pl_fft.h"   /* float_complex, pl_fft_create/forward/destroy */

#ifdef __cplusplus
extern "C" {
#endif

/* Default-Fenster (ms). */
#define PL_TRANSIENT_DEFAULT_HOP_MS        ( 1.0f )
#define PL_TRANSIENT_DEFAULT_ENV_WIN_MS    ( 5.0f )
#define PL_TRANSIENT_DEFAULT_PRECURSOR_MS  ( 20.0f )
#define PL_TRANSIENT_DEFAULT_PEAK_WIN_MS   ( 20.0f )
#define PL_TRANSIENT_DEFAULT_CORR_MS       ( 50.0f )
#define PL_TRANSIENT_DEFAULT_FLUX_MS       ( 50.0f )
#define PL_TRANSIENT_DEFAULT_FFT_SIZE      ( 512 )

/* Schwellen der Einsatzzeit (Anteil des Huellkurven-Maximums). */
#define PL_TRANSIENT_FRAC_10               ( 0.10f )
#define PL_TRANSIENT_FRAC_50               ( 0.50f )
#define PL_TRANSIENT_FRAC_90               ( 0.90f )

/* Ab dieser RMS gilt der Nass-Puffer als still. */
#define PL_TRANSIENT_SILENCE_RMS           ( 1.0e-6 )

/* Boden fuer dB-Werte, die rechnerisch -unendlich waeren (kein NaN). */
#define PL_TRANSIENT_DB_FLOOR              ( -200.0 )
#define PL_TRANSIENT_DB_CEIL               (  200.0 )

/* Rueckgabecodes. */
#define PL_TRANSIENT_OK                    (  0 )
#define PL_TRANSIENT_STEADY                (  1 )
#define PL_TRANSIENT_ERR_ARG               ( -1 )
#define PL_TRANSIENT_ERR_SHORT             ( -2 )
#define PL_TRANSIENT_ERR_WORKSPACE         ( -3 )
#define PL_TRANSIENT_ERR_SILENT            ( -4 )

/* Messparameter. `sampleRate` muss > 0 sein. Groessen <= 0 waehlen den
 * jeweiligen Default. `latencySamples` < 0 wird wie 0 behandelt. */
typedef struct {
    int   sampleRate;       /* > 0 */
    int   trueOnsetSample;  /* wahrer Anschlag im trockenen Raster */
    int   latencySamples;   /* Latenz des Nass-Pfads, >= 0 */
    float hopMs;            /* Huellkurven-Hop (Default 1 ms) */
    float envWinMs;         /* RMS-Fenster (Default 5 ms) */
    float precursorMs;      /* Vorlaeufer-Fenster (Default 20 ms) */
    float peakWindowMs;     /* Anschlagsfenster (Default 20 ms) */
    float correlationMs;    /* Korrelationsfenster (Default 50 ms) */
    float fluxMs;           /* Spektralfluss-Fenster (Default 50 ms) */
    int   fftSize;          /* Zweierpotenz; <= 0 = Workspace-Groesse */
} PL_TransientSpec;

/* Ergebnis aller Masse. Alle dB-Werte sind geklemmt (kein NaN/Inf). */
typedef struct {
    int    valid;                 /* 1 = Messung brauchbar, 0 = Fehler/Still */
    int    status;                /* PL_TRANSIENT_* */

    int    expectedOnsetSample;   /* trueOnset + latency */
    int    detectedOnsetSample;   /* absoluter Sample des 10 %-Punktes */

    int    onset10Samples;        /* relativ zu expectedOnset */
    int    onset50Samples;
    int    onset90Samples;
    double onset10Ms;
    double onset50Ms;
    double onset90Ms;

    double precursorPower;        /* mittlere Leistung vor dem Anschlag */
    double attackPower;           /* mittlere Leistung im Anschlagsfenster */
    double precursorDb;           /* 10*log10(precursor/attack) */

    double crestWet;              /* Spitzenfaktor nass */
    double crestDry;              /* Spitzenfaktor trocken */
    double crestRatioDb;          /* 20*log10(crestWet/crestDry) */

    double envelopeCorrelation;   /* Pearson, -1..1 */

    double spectralFluxWet;       /* mittlerer norm. Spektralfluss nass */
    double spectralFluxDry;       /* trocken */
    double spectralFluxRatio;     /* nass/trocken */

    int    envelopeFrames;        /* Anzahl ausgewerteter Huellkurven-Frames */
} PL_TransientResult;

/* Aufrufer-Objekt fuer alle Puffer der Sonde. Inhalt ist privat; nur ueber
 * die Init-/Destroy-Funktionen anfassen. */
typedef struct {
    void*          fft;          /* pl_fft-Plan */
    int            fftSize;
    int            ready;

    float*         envWet;       /* Huellkurve nass  */
    float*         envDry;       /* Huellkurve trocken */
    int            envCapacity;  /* Frames je Huellkurve */

    float_complex* td;           /* FFT-Zeitbereich */
    float_complex* fd;           /* FFT-Frequenzbereich */
    float*         window;       /* Hann-Fenster (fftSize) */
    float*         mag;          /* Betragsspektrum aktuell  (fftSize/2+1) */
    float*         prevMag;      /* Betragsspektrum vorher   (fftSize/2+1) */
} PL_TransientWorkspace;

/* Initialisiert den Workspace. `fftSize` <= 0 waehlt PL_TRANSIENT_DEFAULT_FFT_SIZE.
 * `maxSamples` ist die groesste Pufferlaenge, die spaeter gemessen wird; die
 * Huellkurven-Speicher werden fuer `maxSamples + 8` Frames dimensioniert (das
 * deckt jeden Hop >= 1 Sample ab). Rueckgabe 0 = OK, -1 = Allokationsfehler. */
int pl_transient_workspace_init(PL_TransientWorkspace* ws, int fftSize,
                                int maxSamples);

/* Gibt alle Puffer und den FFT-Plan frei; setzt das Objekt auf 0. */
void pl_transient_workspace_destroy(PL_TransientWorkspace* ws);

/* Setzt eine Spec auf die Defaults (sampleRate, trueOnset, latency bleiben
 * unveraendert und muessen vom Aufrufer gesetzt werden). */
void pl_transient_spec_init(PL_TransientSpec* spec, int sampleRate);

/* Misst alle Masse auf `wet` (nass) gegen `dry` (trocken). Beide Puffer
 * muessen mindestens `n` Samples haben. `ws` muss mit einem zu `spec->fftSize`
 * passenden Plan initialisiert sein. Siehe Rueckgabecodes oben. */
int pl_transient_measure(const float* dry, const float* wet, int n,
                         const PL_TransientSpec* spec,
                         PL_TransientWorkspace* ws,
                         PL_TransientResult* out);

/* ------------------------------------------------------------------------- */
/* Deterministische Testsignale (kein Zufall bzw. fester interner Seed).     */
/* Alle schreiben in `out`, das mindestens `n` Samples fasst.                */
/* ------------------------------------------------------------------------- */

/* Breitbandiger Burst (~1 ms) aus deterministischem Rauschen, hart
 * aufgeschaltet ab `start`, Laenge `durationMs`, Amplitude `amplitude`.
 * `start` darf beliebig (auch krumm) sein - genau der interessante Fall. */
void pl_signal_burst(float* out, int n, int sampleRate, int start,
                     float durationMs, float amplitude, unsigned seed);

/* Plosiv-Muster: Stille -> kurzer harter Burst -> gehaltener Vokal aus
 * additiven Harmonischen mit zwei Formanthoeckern. `burstStart`, `burstMs`,
 * `vowelHz` (Grundfrequenz), `totalMs` (Gesamtlaenge des erzeugten Signals). */
void pl_signal_plosive(float* out, int n, int sampleRate, int burstStart,
                       float burstMs, float vowelHz, float totalMs);

/* Perkussiver Abfall: exponentiell abklingendes deterministisches Rauschen
 * ab Sample 0, Zeitkonstante `decayMs`. */
void pl_signal_percussive(float* out, int n, int sampleRate,
                          float decayMs, unsigned seed);

/* Gezupfte Saite (Karplus-Strong): kurze Verzoegerungsleitung mit
 * Tiefpass-Rueckkopplung, Anregung mit deterministischem Rauschen, festem
 * Seed. `f0` = Grundton in Hz, `damping` = Rueckkopplung (0..1). */
void pl_signal_pluck(float* out, int n, int sampleRate, float f0,
                     float damping, unsigned seed);

#ifdef __cplusplus
}
#endif

#endif /* PL_TRANSIENT_PROBE_H_INCLUDED */
