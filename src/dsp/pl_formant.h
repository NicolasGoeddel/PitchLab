/*
 * PitchLab - WP-60: Formant-Stufe (Spektralhuellkurve per Cepstrum)
 *
 * Reines C11, keine Host-/JUCE-/SAF-Abhaengigkeit. Alle Puffer und der
 * FFT-Plan werden in create()/prepare() angelegt; im Audio-Pfad wird nur
 * gerechnet (keine Allokation, keine Sperre, kein Log, kein String-Lookup).
 *
 * ---------------------------------------------------------------------------
 * WAS DIE STUFE TUT
 * ---------------------------------------------------------------------------
 * Aus dem Betragsspektrum eines Analysefensters wird die SPEKTRALHUELLKURVE
 * geschaetzt: jene glatte Kurve, die die Lage der Formanten (Vokalberge)
 * beschreibt und die feine Teiltonstruktur (Grundton und Oberschwingungen)
 * weglaesst. Die Engine benutzt diese Huelle auf zwei Arten:
 *
 *   - PRESERVE: Betrag durch die Huelle teilen (Spektrum begradigen), den
 *     begradigten Betrag verschieben und die URSPRUENGLICHE Huelle an der
 *     Frequenz des jeweiligen Synthese-Bins wieder anwenden (also dort, wo
 *     der verschobene Teilton landet). Ergebnis: Die Teiltonen wandern, die
 *     Huellkurve steht im Ausgang an derselben absoluten Frequenz wie im
 *     Eingang - man hoert dieselbe Stimme hoeher/tiefer, nicht "Micky Maus"
 *     bzw. "Monster".
 *   - REMOVE: Betrag durch die Huelle teilen und NICHT wieder anwenden. Es
 *     bleibt das Grundsignal ohne Formantpraegung.
 *   - IGNORE: Die Stufe wird gar nicht aufgerufen. Das ist der Default und
 *     der bit-identische Altpfad.
 *
 * ---------------------------------------------------------------------------
 * VERFAHREN (reelles Cepstrum)
 * ---------------------------------------------------------------------------
 *   1. Max-Filter ueber +-peakWin Bins (zeit-/frequenzskaliert, Anker
 *      +-6 Bins bei 4096/48 kHz = +-70,3125 Hz; fuellt die Teilton-Luecken),
 *      dann log|X[k]| mit Pre-Emphasis (Neigung herausrechnen).
 *   2. Rueckwaertstransformation der Laenge N -> Cepstrum c[n].
 *   3. Lifter: nur die niedrigen Quefrenzen behalten (5,3333 ms, Anker
 *      256 Samples bei 48 kHz). Der Uebergang ist eine halbe
 *      Cosinus-Flanke, damit die geschaetzte Huelle keine Rechteck-Ripples
 *      (Gibbs) bekommt.
 *   4. Vorwaertstransformation -> log-Huelle je Bin.
 *   5. exp -> Huelle in linearer Magnitude, nach unten begrenzt relativ zur
 *      Huellspitze (siehe PL_FORMANT_ENV_FLOOR_REL).
 *   5b. Spitzen-Korrektur: An den erkannten Teilton-Maxima wird das
 *      Verhaeltnis Betrag/Huelle gemessen und zwischen den Maxima linear
 *      interpoliert; dadurch trifft die Huelle dort exakt den Betrag.
 *      Ohne sie liegt die Cepstrum-Huelle an den Bergflanken systematisch zu
 *      hoch und in den Taelern zu tief, was den Berg beim Verschieben
 *      verschiebt (measured: +12 HT 196 -> 106 ct).
 *
 * Das Verfahren ist deterministisch: gleicher Eingang -> bit-gleiche Huelle.
 *
 * ---------------------------------------------------------------------------
 * QUELLEN/HINWEISE
 * ---------------------------------------------------------------------------
 * Bekanntes Verfahren (Cepstral Envelope / Real Cepstrum Smoothing), siehe
 * z. B. Oppenheim/Schafer, "Discrete-Time Signal Processing", Kapitel
 * Homomorphe Verarbeitung. Die konkrete Lifter-Grenze ist hier bewusst als
 * Konstante mit Begruendung hinterlegt, nicht als freier Parameter.
 */

#ifndef PL_FORMANT_H_INCLUDED
#define PL_FORMANT_H_INCLUDED

#include "pl_compat.h"   /* float_complex, cmplxf, crealf, cimagf */

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/* ========================================================================== */
/*                             Betriebsarten                                  */
/* ========================================================================== */

/** Huellkurve wird mitverschoben. Default, bit-identisch zum Altpfad. */
#define PL_FORMANT_IGNORE   ( 0 )

/** Huellkurve vor dem Verschieben herausrechnen und danach wieder anwenden. */
#define PL_FORMANT_PRESERVE ( 1 )

/** Huellkurve herausrechnen und NICHT wieder anwenden (Grundsignal bleibt). */
#define PL_FORMANT_REMOVE   ( 2 )

/** Hoechster gueltiger Modus (Clamping-Grenze). */
#define PL_FORMANT_MODE_MAX ( PL_FORMANT_REMOVE )

/** Default-Betriebsart: IGNORE (kein Eingriff, kein Rechenaufwand). */
#define PL_FORMANT_DEFAULT  ( PL_FORMANT_IGNORE )

/* ========================================================================== */
/*                        Konstanten der Huellschaetzung                      */
/* ========================================================================== */

/** Default-Abtastrate fuer die Geometrie-Skalierung, in Hz. */
#define PL_FORMANT_DEFAULT_SR       ( 48000.0f )

/**
 * Zeitbasierte Lifter-Grenze in Sekunden (Paket E.4).
 *
 * Anker: 256 / 48000 = 5,3333 ms (exakt identisch zu 4096/16 bei 48 kHz).
 * Durch die Bindung an die Zeit statt an N bleibt die Quefrenz-Grenze auch
 * bei 8192 Samples unterhalb der Grundperiode (kein Teilton-Ripple in der
 * Huelle) und waechst bei 96 kHz proportional mit der Abtastrate mit.
 */
#define PL_FORMANT_LIFTER_TIME_SEC  ( 256.0f / 48000.0f )

/** Untergrenze der Lifter-Laenge in Samples (kleine FFTs). */
#define PL_FORMANT_LIFTER_MIN       ( 8 )

/** Obergrenze der Lifter-Laenge als Anteil von N (Sicherheitsnetz). */
#define PL_FORMANT_LIFTER_MAX_DIV   ( 4 )

/**
 * Frequenzbasierte halbe Breite des Max-Filters auf dem Betragsspektrum,
 * in Hz (Paket E.4).
 *
 * Anker: 6 * 48000 / 4096 = 70,3125 Hz (exakt +-6 Bins bei 4096/48 kHz).
 * Skaliert ueber peakWin = round(PL_FORMANT_PEAK_WIN_HZ * N / sr) konsistent
 * ueber FFT-Groessen 1024..8192 und beliebige Abtastraten.
 */
#define PL_FORMANT_PEAK_WIN_HZ      ( 6.0f * 48000.0f / 4096.0f )

/**
 * Pitch-adaptive Cepstrum-Geometrie (WP-90b):
 * Bei Grundtoenen oberhalb ~140 Hz sind die Teilton-Luecken breiter als
 * +-70,3 Hz und die Periode kuerzer als 5,33 ms. Lifter und Max-Filter
 * folgen dann automatisch dem Grundton f0:
 *   lifterSec = clamp(min(PL_FORMANT_LIFTER_TIME_SEC, 0.75 / f0),
 *                     PL_FORMANT_ADAPT_LIFTER_MIN_SEC, ...)
 *   peakWinHz = clamp(max(PL_FORMANT_PEAK_WIN_HZ, 0.55 * f0),
 *                     ..., PL_FORMANT_ADAPT_PEAK_MAX_HZ)
 * Fuer f0 <= 0 (unvoiced, Akkorde, ohne Detektor) und tiefe Stimmen
 * (<= ~127 Hz) bleibt die feste Geometrie bit-identisch aktiv.
 */
#define PL_FORMANT_ADAPT_LIFTER_PERIOD   ( 0.75f )
#define PL_FORMANT_ADAPT_LIFTER_MIN_SEC  ( 36.0f / 48000.0f )  /* 0.75 ms (~1 kHz) */
#define PL_FORMANT_ADAPT_PEAK_RATIO      ( 0.55f )
#define PL_FORMANT_ADAPT_PEAK_MAX_HZ     ( 500.0f )

/**
 * Absolute Untergrenze eines Betrags vor dem Logarithmieren. 1e-12
 * entspricht -240 dBFS und liegt weit unter allem Hoerbaren; sie faengt
 * echte Nullen (Digitalstille) und Denormals ab, damit log() endlich bleibt.
 */
#define PL_FORMANT_ENV_MIN        ( 1.0e-12f )

/**
 * Relativer Boden des Logarithmus, bezogen auf das Maximum des aktuellen
 * Betragsspektrums (-160 dB).
 *
 * Warum ueberhaupt ein Boden: Digitale Stille und Denormals wuerden log()
 * sonst gegen -unendlich treiben; der Boden haelt den Logarithmus endlich.
 *
 * Warum er so TIEF liegt: Beim Transponieren nach unten muss ein Formant aus
 * einem Quellband aufgebaut werden, das um eine Oktave hoeher liegt. Bei
 * einer schmalen Quellhuellkurve ist dieses Band 80..140 dB leiser als die
 * Spitze. Ein hoeherer Boden (-80 oder -60 dB) kappt genau diese Baender;
 * der Berg entsteht im Ausgang dann nicht mehr. Der Schutz gegen
 * Rauschaufblaehung liegt deshalb NICHT hier, sondern in der lokalen
 * Begrenzung der Begradigung (PL_FORMANT_DIV_FLOOR_REL) und der
 * Boost-Klemme der Engine.
 */
#define PL_FORMANT_LOG_FLOOR_REL  ( 1.0e-8f )

/**
 * Untergrenze der geschaetzten Huelle, relativ zu ihrer eigenen Spitze
 * (-160 dB). Unterhalb davon (Rauschboden, Bandgrenzen) wird die Huelle auf
 * diesen Wert angehoben.
 *
 * Gleiche Begruendung wie beim Logarithmus-Boden: Der Formant-Erhalt beim
 * Downshift braucht die leisen Quellbaender eine Oktave hoeher. Der Schutz
 * gegen Rauschaufblaehung sitzt in PL_FORMANT_DIV_FLOOR_REL (lokale Grenze
 * in den Teilton-Luecken) und in der Boost-Klemme der Engine. Boden und
 * Boost-Klemme sind so aufeinander abgestimmt, dass PRESERVE bei Faktor 1,0
 * exakt rueckgaengig ist (Division und Multiplikation mit derselben Huelle).
 */
#define PL_FORMANT_ENV_FLOOR_REL  ( 1.0e-8f )

/** Schaltet die Spitzen-Korrektur der Huelle ein (5b in pl_formant.c). */
#define PL_FORMANT_ANCHOR_ENABLE  ( 1 )

/**
 * Schwelle fuer die Spitzen-Korrektur der Huelle (5b in pl_formant.c):
 * nur Betragsmaxima innerhalb dieses relativen Abstands zum Framemaximum
 * werden als Teilton-Spitzen benutzt (-40 dB). Tiefere Maxima sind in
 * realen Signalen Rauschen und wuerden die Huelle dorthin ziehen.
 */
#define PL_FORMANT_PEAK_ANCHOR_REL  ( 1.0e-2f )

/** Grenzen der Spitzen-Korrektur je Bin (+-18 dB). */
#define PL_FORMANT_ANCHOR_MIN_RATIO ( 0.125f )
#define PL_FORMANT_ANCHOR_MAX_RATIO ( 8.0f )

/**
 * Lokale Untergrenze der Begradigung: Beim Teilen Betrag/Huelle wird die
 * Huelle nie kleiner als dieses Vielfache des lokalen Spektralgipfels
 * (Max-Filter ueber +-peakWin Bins, siehe pl_formant_peak_envelope). -40 dB.
 *
 * Warum: In den Luecken zwischen den Teiltonen ist der Betrag um 60 dB und
 * mehr kleiner als an den Spitzen. Ohne diese Grenze wuerde die Division dort
 * die Luecken bis zur (sehr kleinen) Huelle hochziehen, also den Kamm
 * zuschmieren: der Klang wird rauer und der Pegel steigt. Die Begrenzung
 * laesst die Teilton-Spitzen unberuehrt (dort ist die Huelle ohnehin gleich
 * dem Betrag) und schuetzt nur die Luecken.
 */
#define PL_FORMANT_DIV_FLOOR_REL  ( 1.0e-2f )

/* ========================================================================== */
/*                                  API                                       */
/* ========================================================================== */

typedef struct PL_Formant PL_Formant;

/**
 * Erzeugt eine Formant-Stufe und allokiert alle Puffer.
 *
 * @param[in] fftSize  FFT-Laenge der Engine (Zweierpotenz, >= 8). Fuer das
 *                     Cepstrum wird die VOLLE Laenge N gebraucht; die Engine
 *                     liefert nur N/2+1 Bins.
 * @param[in] channels Anzahl Kanaele (1..PL_MAX_CHANNELS), je Kanal ein
 *                     Huellkurven-Puffer.
 * @return Handle oder NULL bei Allokations-/Parameterfehler.
 */
PL_Formant* pl_formant_create(int fftSize, int channels);

/** Gibt die Stufe samt aller Puffer frei (setzt *f auf NULL). */
void pl_formant_destroy(PL_Formant** f);

/**
 * (Re-)Konfiguration: legt FFT-Plan und Puffer neu an. Ausschliesslich im
 * Nicht-Audio-Thread aufrufen (Allokation). Rueckgabe 1 = OK, 0 = Fehler.
 *
 * @note create() ruft prepare() bereits auf; ein separater Aufruf ist nur
 *       noetig, wenn sich FFT-Laenge oder Kanalzahl aendern.
 */
int pl_formant_prepare(PL_Formant* f, int fftSize, int channels);

/** Setzt die Huellkurven auf 1.0 (neutral). Kein Alloc, jeder Thread. */
void pl_formant_reset(PL_Formant* f);

/** Setzt die Betriebsart (PL_FORMANT_*), Werte ausserhalb werden begrenzt. */
void pl_formant_set_mode(PL_Formant* f, int mode);

/** Liefert die zuletzt gesetzte Betriebsart. */
int pl_formant_get_mode(const PL_Formant* f);

/**
 * Setzt die Abtastrate fuer die Zeit-/Frequenzskalierung des Cepstrums
 * (lifterLen und peakWin). Ungueltige Werte <= 0 werden auf 48000 Hz geklemmt.
 * Allokationsfrei (lifterW ist auf N/2+1 vorallokiert); jeder Thread/Prepare.
 */
void pl_formant_set_sample_rate(PL_Formant* f, float sampleRate);

/**
 * Setzt den erkannten Grundton f0 in Hz fuer die pitch-adaptive
 * Cepstrum-Geometrie (WP-90b). Werte <= 0 oder nicht-endlich stellen die
 * feste Geometrie (5,333 ms / +-70,3 Hz) wieder her.
 * Allokationsfrei, deterministisch, im Audio-Thread aufrufbar (O(1) wenn
 * lifterLen unveraendert bleibt).
 */
void pl_formant_set_f0(PL_Formant* f, float f0Hz);

/** Zuletzt gesetzter Grundton in Hz (0.0f = feste Geometrie). */
float pl_formant_get_f0(const PL_Formant* f);

/** Effektive Lifter-Laenge in Samples (5,333 ms, begrenzt). Diagnose/Test. */
int pl_formant_lifter_len(const PL_Formant* f);

/** Effektive halbe Breite des Max-Filters in Bins (+-70,3 Hz, begrenzt). */
int pl_formant_peak_win(const PL_Formant* f);

/** Konfigurierte FFT-Laenge (volle Laenge N). */
int pl_formant_fft_size(const PL_Formant* f);

/** Konfigurierte Kanalzahl. */
int pl_formant_channels(const PL_Formant* f);

/**
 * Schaetzt die Spektralhuellkurve eines Kanals aus dessen Betragsspektrum.
 *
 * @param[in] f    Formant-Stufe
 * @param[in] ch   Kanal 0..channels-1
 * @param[in] mag  Betragsspektrum, N/2+1 Werte (Index 0..N/2)
 *
 * Danach steht das Ergebnis in pl_formant_envelope()/pl_formant_envelope_at()
 * bereit. Der Aufruf allokiert nicht und ist deterministisch.
 *
 * @note Nur im Audio-Thread aufrufen, wenn die Betriebsart != IGNORE ist.
 */
void pl_formant_estimate(PL_Formant* f, int ch, const float* mag);

/** Huellkurve eines Kanals als Feld der Laenge N/2+1 (nur lesend). */
const float* pl_formant_envelope(const PL_Formant* f, int ch);

/**
 * Spitzen-Huellkurve eines Kanals (Max-Filter der Betraege ueber
 * +-peakWin Bins), Laenge N/2+1 (nur lesend).
 *
 * Zweck: lokale Untergrenze der Begradigung in den Teilton-Luecken, siehe
 * PL_FORMANT_DIV_FLOOR_REL. Vor der ersten Schaetzung 1.0.
 */
const float* pl_formant_peak_envelope(const PL_Formant* f, int ch);

/**
 * Bezugspegel der zuletzt geschaetzten Huellkurve eines Kanals (deren
 * Maximum).
 *
 * Zweck: Das Begradigen (Betrag / Huelle) ergibt einen Betrag ohne Einheit;
 * ohne Bezug waere das Ergebnis um den Faktor der Huellkurve zu leise (bei
 * einem Teilton-Gemisch rund -40 dB). Die Engine skaliert mit diesem Wert,
 * damit `remove` den Pegel behaelt und `preserve` exakt rueckgaengig macht
 * (Wiederanwendung mit Huelle / Bezugspegel). Vor der ersten Schaetzung 1.0.
 */
float pl_formant_envelope_scale(const PL_Formant* f, int ch);

/**
 * Wertet die Huellkurve an einer fraktionalen Bin-Position aus (lineare
 * Interpolation zwischen zwei Bins, Raender werden geklemmt).
 *
 * @param[in] binPos Position in Bin-Einheiten (0 .. N/2), darf fraktional sein
 */
float pl_formant_envelope_at(const PL_Formant* f, int ch, float binPos);

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* PL_FORMANT_H_INCLUDED */
