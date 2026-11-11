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
 *   1. Max-Filter ueber +-PL_FORMANT_PEAK_WIN Bins (fuellt die Teilton-
 *      Luecken), dann log|X[k]| mit Pre-Emphasis (Neigung herausrechnen).
 *   2. Rueckwaertstransformation der Laenge N -> Cepstrum c[n].
 *   3. Lifter: nur die niedrigen Quefrenzen behalten (siehe
 *      PL_FORMANT_LIFTER_DIVISOR). Der Uebergang ist eine halbe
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

/**
 * Lifter-Grenze als Bruchteil der FFT-Laenge N: die Huelle behaelt alle
 * Quefrenzen |q| <= N / PL_FORMANT_LIFTER_DIVISOR.
 *
 * Begruendung (N/16, bei N = 4096 also 256 Samples = 5,33 ms bei 48 kHz;
 * frueher N/32 = 2,67 ms):
 *  - Die Teiltonstruktur sitzt bei der Grundperiode 1/f0 und ihren
 *    Vielfachen, also bei LANGEN Quefrenzen. Die tiefste Teststimme hat
 *    130,81 Hz -> 7,6 ms = 367 Samples. Die Grenze muss darunter liegen,
 *    sonst bleibt die Teiltonstruktur in der Huelle und das Begradigen
 *    wirkt nicht. 5,33 ms = Faktor 1,4 unter der Grundperiode.
 *  - Innerhalb dieses Rahmens gilt: Je LAENGER der Lifter, desto schmaler
 *    die Glaettung im Frequenzbereich (Breite rund SR/L: 187 Hz statt
 *    375 Hz). Eine Formantbreite von 150 Hz wird dadurch nicht mehr
 *    plattgebuegelt; der zweite Berg (1200/2000 Hz) bleibt in seiner Hoehe
 *    erhalten. Gemessen (WP-60): Mit N/32 lag der Fehler bei +12 HT bei
 *    159 ct, mit N/16 bei 94 ct.
 *  - Die Bindung an N (statt an eine feste Millisekundenzahl) ist Absicht:
 *    ein laengeres Fenster loest feinere Huellstruktur auf und darf mehr
 *    Quefrenzen behalten; die Grenze waechst mit.
 */
#define PL_FORMANT_LIFTER_DIVISOR ( 16 )

/** Untergrenze der Lifter-Laenge in Samples (kleine FFTs). */
#define PL_FORMANT_LIFTER_MIN     ( 8 )

/** Obergrenze der Lifter-Laenge als Anteil von N (Sicherheitsnetz). */
#define PL_FORMANT_LIFTER_MAX_DIV ( 4 )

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
 * Halbe Breite des Max-Filters auf dem Betragsspektrum, in Bins.
 *
 * Vor dem Logarithmieren wird jeder Bin durch das Maximum seiner Nachbarschaft
 * (+-PL_FORMANT_PEAK_WIN Bins) ersetzt. Das fuellt die Luecken zwischen den
 * Teiltonen mit dem jeweiligen Spitzenpegel, sodass die anschliessende
 * Cepstrum-Glaettung die EINHuellende der Teiltonen schaetzt statt deren
 * geometrisches Mittel. +-6 Bins sind bei 4096/48 kHz rund 150 Hz und decken
 * den Teiltonabstand der Teststimmen (110/130 Hz) sicher ab.
 */
#define PL_FORMANT_PEAK_WIN       ( 6 )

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
 * (Max-Filter ueber +-PL_FORMANT_PEAK_WIN Bins, siehe
 * pl_formant_peak_envelope). -40 dB.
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

/** Effektive Lifter-Laenge in Samples (N/32, begrenzt). Diagnose/Test. */
int pl_formant_lifter_len(const PL_Formant* f);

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
 * +-PL_FORMANT_PEAK_WIN Bins), Laenge N/2+1 (nur lesend).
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
