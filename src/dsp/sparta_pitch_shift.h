/*
 * Copyright 2019 Leo McCormack
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * @file sparta_pitch_shift.h
 * @brief Plugin-lokale FFT-Phasen-Vocoder Pitch-Shift-Engine
 *
 * Plugin-lokale Kopie von `saf_utility_pitch.c/.h` (SMB / Bernsee) mit
 * numerischer Haertung. Alle Symbole wurden von `smb_pitchShift_*` nach
 * `sparta_pitchShift_*` umbenannt, damit es keinen Namenskonflikt mit dem
 * `saf`-Archiv gibt.
 *
 * Das SAF-Submodul bleibt unveraendert.
 */

#ifndef SPARTA_PITCH_SHIFT_H_INCLUDED
#define SPARTA_PITCH_SHIFT_H_INCLUDED

#include <stdint.h>
#include "pl_compat.h"

#ifdef __cplusplus
extern "C" {
#endif /* __cplusplus */

/** Default-Zeitkonstante der log2-Faktor-Glaettung, in Sekunden (80 ms) */
#define SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC ( 0.080 )

/** Fruehester erlaubter Pitch-Faktor (defensiver Clamp) */
#define SPARTA_PITCH_SHIFT_MIN_FACTOR ( 0.125 )

/** Hoechster erlaubter Pitch-Faktor (defensiver Clamp: +4 Oktaven) */
#define SPARTA_PITCH_SHIFT_MAX_FACTOR ( 16.0 )

/**
 * Suchfenster der Spitzensuche im Betragsspektrum, in Bins (WP-45).
 *
 * Eine Spitze liegt vor, wenn ein Bin betragsgroesser ist als ALLE Bins in
 * diesem Abstand links und rechts (also bei 2 neben den zwei unmittelbaren
 * Nachbarn zusaetzlich die uebernaechsten). Grund fuer 2 statt 1: Ein
 * Hann-Fenster hat eine Hauptkeule von rund 4 Bins Breite; ohne den zweiten
 * Nachbarn wuerden Nebenkeulen-Buckel als eigene "Spitzen" gezaehlt und die
 * Gebiete unnoetig zersplittern. Ein echter Spektralpeak dominiert auch
 * seine uebernaechsten Nachbarn.
 */
#define SPARTA_PITCH_SHIFT_PEAK_SEARCH_BINS ( 2 )

/**
 * Relative Pegelschwelle der Spitzensuche (WP-45), Anteil am Frame-Maximum.
 *
 * Nur Bins innerhalb dieses linearen Anteils am groessten Betrag des Frames
 * gelten als Spitzenkandidaten. 0.05 entspricht rund -26 dB: Die erste
 * Hann-Nebenkeule liegt bei etwa -31.5 dB und damit unter der Schwelle, das
 * Rausch-/Denormal-Feld ohnehin. So zaehlen nur echte Hauptkeulen als Spitzen,
 * nicht jeder winzige Sidelobe-Buckel (sonst zerfiele ein reiner Sinus in
 * hunderte "Gebiete"). Fuer Schritt 3 ist eine musikalisch motivierte Schwelle
 * neu zu bewerten.
 */
#define SPARTA_PITCH_SHIFT_PEAK_REL_FLOOR ( 0.05f )

/**
 * Betriebsarten der Identity-Phase-Locking-Fuehrung (WP-45 / Paket E), 0..2.
 *
 *   AUS (0)        : bisheriges Rechenverhalten, bit-identisch zum Pfad ohne
 *                    Kopplung. Diesen Zustand benutzt der A/B-Null-Test
 *                    (tests/ab_null_test.c), sowie offline_render und
 *                    instance_render.
 *   PHASE_LOCK (1) : Spitzen aus dem Analyse-Betragsspektrum, Peak-Tracking
 *                    ueber Bin-Grenzen inkl. Fenstermitten-Paritaet und
 *                    kausaler Transienten-Phasenreset (vertikale Kohaerenz
 *                    auf Fenstermitte N/2). Alle Bins eines Gebiets folgen
 *                    der Spitzenphase.
 *   GEBIET (2)     : verschiebt jedes Gebiet als Ganzes um einen festen
 *                    Bin-Offset (dest = src + offset, Kollision = Max-Betrag,
 *                    Luecken = naechster Nachbar), kombiniert mit dem
 *                    Peak-Tracking und Transienten-Phasenreset aus Paket E.
 *                    Siehe pl_sparta_map_regions() in sparta_pitch_shift.c.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF      ( 0 )
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL     ( 1 )

/** GEBIET (2): Gebiete als Ganzes verschieben + Tracked Phase-Lock. */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION   ( 2 )

/** Hoechster gueltiger Modus (SATURATION-Grenze fuer Clamping). */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX \
    ( SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION )

/**
 * Betriebsarten der Formant-Stufe (WP-60), 0..2.
 *
 *   IGNORE (0)   : Die Formant-Stufe wird nicht aufgerufen. Die
 *                  Spektralhuellkurve wandert mit dem Faktor mit (bisheriges
 *                  Verhalten, bit-identisch zum Pfad ohne Stufe). Default.
 *   PRESERVE (1) : Huellkurve einmal je Hop aus dem Analyse-Betragsschaetzen,
 *                  Betrag begradigen, verschieben, Huellkurve an der
 *                  Quellfrequenz wieder anwenden. Die Formantlagen bleiben
 *                  stehen (kein "Micky-Maus"/"Monster"-Effekt).
 *   REMOVE (2)   : wie PRESERVE, aber ohne Wiederanwendung; es bleibt das
 *                  begradigte Grundsignal.
 *
 * Die Modusnummern sind identisch mit PL_FORMANT_* aus pl_formant.h; die
 * Engine haelt bewusst nur diese kleinen Makros im oeffentlichen Header,
 * damit Hosts den Header ohne die Modul-Interna einbinden koennen.
 */
#define SPARTA_PITCH_SHIFT_FORMANT_IGNORE   ( 0 )
#define SPARTA_PITCH_SHIFT_FORMANT_PRESERVE ( 1 )
#define SPARTA_PITCH_SHIFT_FORMANT_REMOVE   ( 2 )

/** Hoechster gueltiger Formant-Modus (Clamping-Grenze). Paket H: nur noch
 *  drei Wahlen (Aus/Bewahren/Entfernen); die NN-Variante ist das separate
 *  Modellwahl-Feld `formantModel`. */
#define SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX \
    ( SPARTA_PITCH_SHIFT_FORMANT_REMOVE )

/* "bewahren" braucht die Huelle/LPC-Kette. */
#define SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(m) \
    ( (m) == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE )

/**
 * Obergrenze der linearen Anhebung eines einzelnen Bins beim Begradigen,
 * dimensionslos (500 = +54 dB relativ zum Eingangsbetrag).
 *
 * WP-90: Die fruehere Grenze `10000` war NICHT pegeltreu. Sie wirkte auf den
 * dimensionslosen Quotienten `m/e`, waehrend die tatsaechliche Verstaerkung
 * `ref/e` (also Grenze mal `ref`) betrug. Auf realem Gesang (`ref` bis ~575)
 * wurde daraus ein Fehler von +123..+135 dB, der reines FFT-Rundungsrauschen
 * hoerbar machte. Die Grenze gilt jetzt direkt fuer den dimensionslosen
 * Gewinn `g = ref/e`; sie ist damit unabhaengig vom Signalpegel.
 *
 * Warum 500 (+54 dB): Beim Transponieren nach unten entsteht ein Formant aus
 * dem Quellband eine Oktave hoeher. Bei einer schmalen Quellhuellkurve liegt
 * dieses Band 45..54 dB unter der Spitze (reale Obertoene). 500 reicht, um
 * F2 bei -12 HT aufzubauen, ohne Rundungsrauschen zu einem Rauschhuegel zu
 * verstaerken.
 */
#define SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST ( 500.0f )

/* Anhebung in Baendern, deren ZIEL-Bin auf keinem Formant liegt, ebenfalls
 * dimensionslos (4 = +12 dB). WP-90: frueher `10` auf einem ebenfalls
 * falsch skalierten Quotienten; auf realem Gesang ergab das bis zu +75 dB
 * und fuellte die Luecken zwischen den Teiltonen (Teilton-Schaerfe sank). */
#define SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST ( 4.0f )

/**
 * Rauschboden der Formant-Maske, relativ zum Huellkurven-Bezug `ref`
 * (1e-4 = -80 dB).
 *
 * WP-90: Bins, die nur FFT-Rundungsrauschen enthalten (gemessen ~1e-7 des
 * Framemaximums), wurden frueher ungebremst verstaerkt. Der weiche
 * (`C^inf`) Faktor `wNoise = m^2 / (m^2 + (ref*REL)^2)` blendet die
 * Anhebung fuer solche Bins auf 1.0 (keine Verstaerkung) aus, ohne eine
 * harte Kante einzufuehren. Das beseitigt die numerische Bistabilitaet
 * (0,197 Ausgangssprung bei 1e-9-Eingangsstoerung).
 */
#define SPARTA_PITCH_SHIFT_FORMANT_NOISE_FLOOR_REL ( 1.0e-4f )

/**
 * Knie der harmonischen Maske, relativ zum lokalen Teilton-Gipfel `envPeak`
 * (0.25 = -12 dB).
 *
 * WP-90: Beim Tieftransponieren fuellte die Huelle die Luecken zwischen den
 * Teiltonen. Der weiche Faktor `wHarm = prom^2 / (prom^2 + KNEE^2)` mit
 * `prom = m/envPeak` laesst die Anhebung an den Teilton-Spitzen voll wirken
 * und blendet sie in den Luecken aus. Ueber `shiftAmt` bei Faktor 1.0 exakt
 * auf 1.0 (unveraendert) geglaettet.
 */
#define SPARTA_PITCH_SHIFT_FORMANT_HARM_KNEE ( 0.25f )

/**
 * Obergrenze des Tiefton-Regals (Mechanismus A), relativ zum Huellkurven-
 * Bezug `ref` (0.20 = -14 dB).
 *
 * WP-90: Beim Nach-unten-Pitchen fehlen im Analyseframe die Teiltonen unter
 * der Quell-Grundfrequenz; die Huelle faellt dort steil ab und wirkt beim
 * Wiederanwenden wie ein Hochpass (duenn, hohl). Das Synthese-Regal hebt
 * den Bereich unter dem tiefsten echten Teilton bis hoechstens -14 dB unter
 * die Formantspitze an: voll und warm, ohne zu dröhnen. Nur bei
 * `PRESERVE` und nur bei `factor < 1.0`.
 */
#define SPARTA_PITCH_SHIFT_FORMANT_SHELF_CAP_REL ( 0.20f )

/** Default der Formant-Stufe: IGNORE (kein Eingriff, kein Rechenaufwand). */
#define SPARTA_PITCH_SHIFT_FORMANT_DEFAULT \
    ( SPARTA_PITCH_SHIFT_FORMANT_IGNORE )

/**
 * Default-Betriebsart im C-Kern: AUS (0).
 *
 * Bewusst AUS im C-Kern, damit A/B-Null-Test, offline_render und
 * instance_render ohne Golden-Aenderung bit-identisch bleiben. Der lebende
 * JUCE-PluginProcessor setzt im Konstruktor auf SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL (1).
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT \
    ( SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF )

/**
 * Creates an instance of the pitch shifter
 *
 * @param[in] hSmb         (&) address of pitch shifter handle
 * @param[in] nCH          number of channels
 * @param[in] fftFrameSize FFT size
 * @param[in] osamp        Oversampling/overlapping factor
 * @param[in] sampleRate   Sampling rate, Hz
 */
void sparta_pitchShift_create(void** hSmb,
                              int nCH,
                              int fftFrameSize,
                              int osamp,
                              float sampleRate);

/**
 * Destroys an instance of the pitch shifter
 *
 * @param[in] hSmb (&) address of pitch shifter handle
 */
void sparta_pitchShift_destroy(void** const hSmb);

/**
 * Pitch shifts the input signals
 *
 * @param[in]  hSmb      pitch shifter handle
 * @param[in]  pitchShift Ziel-Pitch-Faktor (wird intern pro Analyse-Frame
 *                        geglaettet), 0.5: eine Oktave tiefer, 1: neutral,
 *                        2: eine Oktave hoeher
 * @param[in]  frameSize Anzahl Samples im Frame
 * @param[in]  inFrame   Eingangsframe; FLAT: nCH x frameSize
 * @param[out] outFrame  Ausgangsframe; FLAT: nCH x frameSize
 */
void sparta_pitchShift_apply(void* hSmb,
                             float pitchShift,
                             int frameSize,
                             float* inFrame,
                             float* outFrame);

/**
 * Setzt die Zeitkonstante der log2-One-Pole-Glaettung.
 *
 * @param[in] hSmb   pitch shifter handle
 * @param[in] tauSec Zeitkonstante in Sekunden; <= 0 deaktiviert die Glaettung
 *                   (der Zielwert wird dann sofort uebernommen)
 *
 * @note WP-32b: Der Wert wird nur als atomarer Wunsch hinterlegt und vom
 *       Audio-Thread am Blockanfang uebernommen (blockgranular). Die Wirkung
 *       setzt damit spaetestens im naechsten Block ein; das `double` wird
 *       nicht mehr zwischen Threads geteilt.
 */
void sparta_pitchShift_setSmoothingTimeSec(void* hSmb, double tauSec);

/**
 * Aktiviert/deaktiviert die lineare Interpolation des Pitch-Faktors ueber die
 * Bin-Achse (f_k = fStart + (fEnd-fStart)*k/(N/2)).
 *
 * @param[in] hSmb   pitch shifter handle
 * @param[in] enable 1: Interpolation an (Default), 0: aus
 */
void sparta_pitchShift_setBinAxisInterpolation(void* hSmb, int enable);

/**
 * Komfort-Setter fuer Identity Phase Locking (WP-45): 1 schaltet VOLL ein,
 * 0 schaltet AUS. Bleibt fuer bestehende Aufrufer erhalten; intern ruft er
 * sparta_pitchShift_setPhaseLockMode(hSmb, enable ? VOLL : AUS).
 *
 * @param[in] hSmb   pitch shifter handle
 * @param[in] enable 0: aus (bit-identisch zum alten Pfad), 1: VOLL
 */
void sparta_pitchShift_setPhaseLock(void* hSmb, int enable);

/**
 * Setzt die Betriebsart des Identity Phase Locking (WP-45 / Paket E).
 *
 * Ist die Kopplung an (Modi 1..2), werden Spektralspitzen per Peak-Tracking
 * ueber Bin-Grenzen fortgefuehrt (inkl. Fenstermitten-Paritaet) und bei
 * erkannten Transienten vertikal auf die Fenstermitte N/2 zurueckgesetzt.
 * Alle Folgebins eines Gebiets uebernehmen ihre aktuelle Phasendifferenz zur
 * jeweiligen Spitze. GEBIET (2) verschiebt zusaetzlich jedes Gebiet als Ganzes
 * um einen festen Bin-Offset.
 *
 * @param[in] hSmb pitch shifter handle
 * @param[in] mode 0 = AUS, 1 = PHASE-LOCK, 2 = GEBIET;
 *                 Werte ausserhalb werden auf 0..2 begrenzt
 *
 * @note Die Umschaltung selbst aendert nur ein Flag; bei AUS laeuft exakt der
 *       bisherige Rechenpfad (bit-identisch). Kein Zustand wird dabei
 *       allokiert oder freigegeben.
 */
void sparta_pitchShift_setPhaseLockMode(void* hSmb, int mode);

/**
 * Debug-Helfer: Anzahl der im zuletzt verarbeiteten Frame (Kanal 0)
 * gefundenen Spektralspitzen. Bei ausgeschaltetem Phase Lock immer 0.
 *
 * @note Nur fuer Tests/Diagnose; NICHT im Audio-Pfad aufrufen.
 */
int sparta_pitchShift_debug_lastPeakCount(void* hSmb);

/**
 * Debug-Helfer: Anzahl der seit Instanziierung auf Kanal 0 ausgeloesten
 * Transienten-Phasenresets (Paket E.2). Bei ausgeschaltetem Phase Lock immer 0.
 *
 * @note Nur fuer Tests/Diagnose; NICHT im Audio-Pfad aufrufen.
 */
int sparta_pitchShift_debug_lastTransientCount(void* hSmb);

/**
 * Setzt einen Ausgangstrimm in dB (Default 0 dB).
 *
 * @param[in] hSmb    pitch shifter handle
 * @param[in] trimDb  Trimm in dB
 */
void sparta_pitchShift_setOutputTrimDb(void* hSmb, float trimDb);

/**
 * Setzt den Glaettungszustand sprungfrei auf einen Faktor (z.B. nach einer
 * Re-Initialisierung, damit kein Glide vom Default-Wert aus startet).
 *
 * @param[in] hSmb   pitch shifter handle
 * @param[in] factor Ziel-Faktor
 */
void sparta_pitchShift_resetFactor(void* hSmb, float factor);

/**
 * Liefert den aktuell geglaetteten Pitch-Faktor (nur lesend, fuer die GUI).
 */
float sparta_pitchShift_getSmoothedFactor(void* hSmb);

/**
 * Debug-Helfer: groesster Betrag in `gSumPhase` ueber alle Kanaele/Bins.
 *
 * @note Nur fuer Tests/Diagnose gedacht; wird NICHT im Audio-Pfad aufgerufen.
 */
double sparta_pitchShift_debug_maxAbsSumPhase(void* hSmb);

/**
 * Setzt die Betriebsart der Formant-Stufe (WP-60).
 *
 * IGNORE laesst den Rechenpfad voellig unberuehrt: Die Stufe wird nicht
 * aufgerufen, es entsteht keine zusaetzliche Rechenzeit, und das Ergebnis ist
 * bit-identisch zum Pfad ohne Formant-Stufe. PRESERVE/REMOVE schaetzen je Hop
 * und Kanal einmal die Spektralhuellkurve (zwei zusaetzliche FFTs), begradigen
 * den Analyse-Betrag und (nur PRESERVE) wenden die urspruengliche Huellkurve
 * an der FREQUENZ des jeweiligen Synthese-Bins wieder an - also an der
 * absoluten Frequenz, an der der verschobene Teilton landet. Damit steht die
 * Huellkurve im Ausgang an derselben Stelle wie im Eingang.
 *
 * @param[in] hSmb pitch shifter handle
 * @param[in] mode 0 = IGNORE (Default), 1 = PRESERVE, 2 = REMOVE;
 *                 Werte ausserhalb werden auf 0..2 begrenzt
 *
 * @note Nur ein Flag; es wird nichts allokiert oder freigegeben. Die
 *       Huellkurven-Puffer sind bereits in create() angelegt. Nur vom
 *       Control-Thread setzen (Umschaltung wirkt ab dem naechsten Hop).
 */
void sparta_pitchShift_setFormantMode(void* hSmb, int mode);

/**
 * Liefert die zuletzt gesetzte Formant-Betriebsart (0..2).
 */
int sparta_pitchShift_getFormantMode(void* hSmb);

/* WP-113: Spectral Voice Character (800 Hz glottal tilt + pre-formant
 * 2.0-6.5 kHz air-band breath) for Phase Vocoder.
 * Default effAmount01 = 0.0f is an exact bit-identical bypass (keeps
 * ab_null and Multi-Res FFT completely untouched). Active only when
 * formantMode != IGNORE. slotSeed != 0 binds the deterministic PRNG
 * seed once (never re-seeds on repeated identical calls). Audio-thread
 * safe, O(1), zero allocations. */
void sparta_pitchShift_setVoiceChar(void* hSmb,
                                    float effAmount01,
                                    float tiltDb,
                                    float breathGain,
                                    int voiced,
                                    uint32_t slotSeed);

/* WP-98: Multiplikative Formant-Skalierung der Cepstrum-Huellkurve (nur bei
 * formantMode == PRESERVE). 1.0 = neutral (bit-identisch), >1 = heller/hoehere
 * Formanten, <1 = dunkler/tiefere Formanten. Bereich [0.5, 2.0]. */
void  sparta_pitchShift_setFormantScale(void* hSmb, float scale);
float sparta_pitchShift_getFormantScale(const void* hSmb);

/* WP-101: Formant-Shift-Ratio im Phase Vocoder (nur bei PRESERVE).
 * 1.0 = Huelle bleibt stehen (bit-identisch), 0.0 = wandert mit der Tonhoehe.
 * Bereich [0.0, 1.0], komponiert multiplikativ mit formantScale. */
void  sparta_pitchShift_setFormantShift(void* hSmb, float ratio);
float sparta_pitchShift_getFormantShift(const void* hSmb);

/* WP-101: Praegestaerke (Formant Depth) im Phase Vocoder (PRESERVE & REMOVE).
 * 1.0 = volle Huelle (bit-identisch), 0.0 = neutral. Skaliert die
 * Cepstrum-Huelle linear in dB: ref * (env / ref)^mix. Bereich [0.0, 1.0]. */
void  sparta_pitchShift_setFormantMix(void* hSmb, float mix);
float sparta_pitchShift_getFormantMix(const void* hSmb);

/**
 * Uebergibt der internen Cepstrum-Formant-Stufe den erkannten Grundton f0
 * in Hz (WP-90b). Werte <= 0 aktivieren die feste Geometrie (Fallback).
 * Allokationsfrei, im Audio-Thread aufrufbar; bei FORMANT_IGNORE ohne Wirkung.
 */
void sparta_pitchShift_setDetectedF0(void* hSmb, float f0Hz);

/**
 * Paket F: Optionale Ausgangsspektrum-Bandmaske (Post-Shift-Crossover).
 *   0 = AUS (bit-identisch zum bisherigen Phase Vocoder)
 *   1 = Tiefpass (1.0 bis fLoHz, Raised-Cosine-Flanke bis fHiHz, 0.0 darueber)
 *   2 = Hochpass (exaktes Amplituden-Komplement zu 1)
 *
 * Pre-computes bandGain[0..N/2] auf dem Control-Thread; im Audio-Pfad nur
 * Multiplikation (keine Allokation, keine Trigonometrie).
 */
#define SPARTA_PITCH_SHIFT_BAND_MASK_OFF  ( 0 )
#define SPARTA_PITCH_SHIFT_BAND_MASK_LOW  ( 1 )
#define SPARTA_PITCH_SHIFT_BAND_MASK_HIGH ( 2 )

void sparta_pitchShift_setOutputBandMask(void* hSmb,
                                         int mode,
                                         float fLoHz,
                                         float fHiHz);

/**
 * WP-85: Verschiebt die START-PHASE des STFT-Hops innerhalb eines Hops.
 *
 * Der Wert `offsetSamples` liegt in `[0, stepSize - 1]` (stepSize =
 * fftFrameSize / osamp) und wird auf diesen Bereich geklemmt. Mit offset > 0
 * feuert die erste Analyse-FFT frueher, mehrere Stimmen verteilen ihre
 * Rechenlast also ueber die Audio-Blöcke statt im selben Block zu "bursten".
 *
 * Die gemeldete Latenz bleibt EXAKT `fftFrameSize` Samples fuer jeden Offset
 * (kein zusaetzliches Verzoegerungsglied); `offsetSamples = 0` ist bit-identisch
 * zum bisherigen Verhalten (Default, Voice 0, ab_null).
 *
 * @param[in] hSmb          pitch shifter handle
 * @param[in] offsetSamples Hop-Offset in Samples; wird geklemmt
 *
 * @note Nur vom Control-Thread (prepare/reset) aufrufen, nicht mitten im
 *       Audio-Block. Der Offset bleibt ueber sparta_pitchShift_reset()
 *       erhalten, damit reaktivierte Stimmen nicht wieder synchron bursten.
 */
void sparta_pitchShift_setHopPhaseOffset(void* hSmb, int offsetSamples);

/**
 * Setzt alle internen FIFOs, Phasenakkumulatoren und Detektorzustaende
 * allokationsfrei auf 0 zurueck (z. B. beim Voice-Reset / Pfad-Wiederanlauf).
 *
 * WP-85: Der per sparta_pitchShift_setHopPhaseOffset() gesetzte Hop-Offset
 * bleibt erhalten (gRover startet bei inFifoLatency + hopPhaseOffset).
 */
void sparta_pitchShift_reset(void* hSmb);

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* SPARTA_PITCH_SHIFT_H_INCLUDED */
