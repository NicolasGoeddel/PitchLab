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
 * Obergrenze der Anhebung eines einzelnen Bins beim Begradigen, als Faktor
 * auf den unbearbeiteten Betrag (10000 = +80 dB).
 *
 * Warum so hoch: Beim Transponieren nach unten entsteht ein Formant aus dem
 * Quellband eine Oktave hoeher. Bei einer schmalen Quellhuellkurve liegt
 * dieses Band 80 dB und mehr unter der Spitze (das Testsignal bei -12:
 * F2=1200 Hz wird aus 2400 Hz aufgebaut). Mit der frueheren Grenze +20 dB
 * blieb der Berg dort aus; WP-60 maß 653 ct statt <150 ct.
 *
 * Warum die Grenze trotzdem bleibt: In Baendern, deren Zielbin auf keinem
 * Formant liegt, gilt SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST (+20 dB).
 * Zusammen mit PL_FORMANT_DIV_FLOOR_REL (lokale Grenze in den Teilton-
 * Luecken) und der Pegel-Normalisierung je Frame haelt das Pegel und
 * Teilton-Schaerfe im Rahmen. Der IGNORE-Pfad ruft all das nicht auf.
 */
#define SPARTA_PITCH_SHIFT_FORMANT_MAX_BOOST ( 10000.0f )

/* Anhebung in Baendern, deren ZIEL-Bin auf keinem Formant liegt (-20 dB).
 * Dort ist die starke Anhebung nicht noetig und wuerde nur die Luecken
 * zwischen den Teiltonen fuellen (Teilton-Schaerfe sinkt, Pegel steigt). */
#define SPARTA_PITCH_SHIFT_FORMANT_QUIET_BOOST ( 10.0f )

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
