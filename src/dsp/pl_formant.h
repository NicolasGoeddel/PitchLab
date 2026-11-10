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
 *   1. log|X[k]| fuer alle Bins (Nullen auf eine Untergrenze abgefangen).
 *   2. Rueckwaertstransformation der Laenge N -> Cepstrum c[n].
 *   3. Lifter: nur die niedrigen Quefrenzen behalten (siehe
 *      PL_FORMANT_LIFTER_DIVISOR). Der Uebergang ist eine halbe
 *      Cosinus-Flanke, damit die geschaetzte Huelle keine Rechteck-Ripples
 *      (Gibbs) bekommt.
 *   4. Vorwaertstransformation -> log-Huelle je Bin.
 *   5. exp -> Huelle in linearer Magnitude, nach unten begrenzt relativ zur
 *      Huellspitze (siehe PL_FORMANT_ENV_FLOOR_REL).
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
 * Begruendung des Startwerts (N/32, bei N = 4096 also 128 Samples = 2,67 ms
 * bei 48 kHz):
 *  - Die Spektralhuelle ist ein BREITES, glattes Merkmal. Sie sitzt im
 *    Cepstrum bei KURZEN Quefrenzen. Eine Formantbreite von 150 Hz
 *    entspricht einer Quefrenz von rund 1/(2*pi*150 Hz) = 1 ms; die Grenze
 *    muss also deutlich ueber 1 ms liegen, sonst wird der Berg zu flach.
 *  - Die Teiltonstruktur sitzt bei der Grundperiode 1/f0 und ihren
 *    Vielfachen, also bei LANGEN Quefrenzen. Die tiefste Teststimme hat
 *    130,81 Hz -> 7,6 ms = 367 Samples. Die Grenze muss deutlich darunter
 *    liegen, sonst bleibt die Teiltonstruktur in der Huelle und das
 *    Begradigen wirkt nicht.
 *  2,67 ms liegt genau zwischen beiden: etwa Faktor 2,8 ueber der
 *  Formant-Zeitkonstante und Faktor 2,8 unter der Grundperiode.
 *  - Die Bindung an N (statt an eine feste Millisekundenzahl) ist Absicht:
 *    ein laengeres Fenster loest feinere Huellstruktur auf und darf mehr
 *    Quefrenzen behalten; die Grenze waechst mit.
 */
#define PL_FORMANT_LIFTER_DIVISOR ( 32 )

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
 * Betragsspektrums (-80 dB).
 *
 * Warum ein RELATIVER Boden noetig ist: Ein Teilton-Gemisch hat zwischen den
 * Teiltonen Luecken von 100 dB und mehr. Im logarithmierten Spektrum ist das
 * ein extrem tief gekerbter Kamm; seine Cepstrum-Energie ist nicht auf die
 * Grundperiode beschraenkt, sondern laeuft in einer breiten Schulter bis in
 * die niedrigen Quefrenzen und verzerrt die Huelle (der geschaetzte Berg
 * wandert nach unten und wird breiter). Ein Boden bei -80 dB unter dem
 * Framemaximum kappt diese Kerben, ohne hoerbare Information zu entfernen -
 * alles unter -80 dB ist Rauschen/Denormal.
 */
#define PL_FORMANT_LOG_FLOOR_REL  ( 1.0e-3f )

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
 * (-60 dB). Unterhalb davon (Rauschboden, Bandgrenzen) wird die Huelle auf
 * diesen Wert angehoben.
 *
 * Warum: Ohne diesen Boden wuerde das Begradigen (Betrag / Huelle) im
 * Rauschboden beliebig grosse Werte erzeugen - bei REMOVE waere das ein
 * hoerbar lauter Rauschboden, bei PRESERVE nur ein Rechenrisiko. Mit dem
 * Boden ist die Verstaerkung im tiefen Bereich auf rund +20 dB begrenzt,
 * und weil PRESERVE denselben Boden bei der Wiederanwendung benutzt, heben
 * sich Division und Multiplikation dort wieder auf.
 */
#define PL_FORMANT_ENV_FLOOR_REL  ( 1.0e-3f )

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
