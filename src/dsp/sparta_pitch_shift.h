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
#define SPARTA_PITCH_SHIFT_MIN_FACTOR ( 0.25 )

/** Hoechster erlaubter Pitch-Faktor (defensiver Clamp) */
#define SPARTA_PITCH_SHIFT_MAX_FACTOR ( 4.0 )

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
 * Default-Zustand der Identity-Phase-Locking-Fuehrung (WP-45): AN (1).
 *
 * AN ist der Produktivzustand: beim Umstimmen bleibt der Pegel stehen, statt
 * phasenabhaengig einzubrechen (gemessen: -15 dB auf -3.4 dB je Einzelsprung;
 * Pegelverlust ueber 20 s Vibrato von -2.24 dB auf +0.02 dB).
 *
 * AUS (sparta_pitchShift_setPhaseLock(h, 0)) haelt das Rechenverhalten
 * bit-identisch zum bisherigen Pfad. Diesen Schalter benutzt der A/B-Null-Test
 * (tests/ab_null_test.c), damit der Bit-Vergleich gegen die unveraenderte
 * SPARTA-Vendorkopie seine Aufgabe als Netz fuer FFT/Bin-Mapping/COLA behaelt.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT ( 1 )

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
 * Aktiviert/deaktiviert Identity Phase Locking (WP-45).
 *
 * Ist die Kopplung an, zaehlt nur noch die Spektralspitze eines Gebiets ihre
 * Phase eigenstaendig weiter; alle uebrigen Bins eines Gebiets folgen der
 * Spitzenphase zuzueglich ihres aktuellen (pro Frame frisch gelesenen)
 * Phasenabstands zur Spitze. Der Faktor wird innerhalb eines Gebiets konstant
 * auf den Spitzen-/Frame-Faktor gesetzt, damit die Bin-Achsen-Interpolation
 * die Kopplung nicht wieder aufhebt.
 *
 * @param[in] hSmb   pitch shifter handle
 * @param[in] enable 0: aus (Default), 1: an
 *
 * @note Die Umschaltung selbst aendert nur ein Flag; bei AUS laeuft exakt der
 *       bisherige Rechenpfad (bit-identisch).
 */
void sparta_pitchShift_setPhaseLock(void* hSmb, int enable);

/**
 * Debug-Helfer: Anzahl der im zuletzt verarbeiteten Frame (Kanal 0)
 * gefundenen Spektralspitzen. Bei ausgeschaltetem Phase Lock immer 0.
 *
 * @note Nur fuer Tests/Diagnose; NICHT im Audio-Pfad aufrufen.
 */
int sparta_pitchShift_debug_lastPeakCount(void* hSmb);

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

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* SPARTA_PITCH_SHIFT_H_INCLUDED */
