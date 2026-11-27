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
 * Betriebsarten der Identity-Phase-Locking-Fuehrung (WP-45), 0..5.
 *
 *   AUS (0)    : bisheriges Rechenverhalten, bit-identisch zum Pfad ohne
 *                Kopplung. Diesen Zustand benutzt der A/B-Null-Test
 *                (tests/ab_null_test.c), damit der Bit-Vergleich gegen die
 *                unveraenderte SPARTA-Vendorkopie seine Aufgabe als Netz fuer
 *                FFT/Bin-Mapping/COLA behaelt.
 *   VOLL (1)   : Spitzen aus dem Analyse-Betragsspektrum, jedes Bin gehoert zum
 *                Gebiet der naechsten Spitze (Grenze = Mitte zwischen zwei
 *                Spitzen), alle Bins eines Gebiets folgen der Spitzenphase.
 *                Das ist der bisherige Produktivzustand.
 *   SCHMAL (2) : wie VOLL, aber nur Bins innerhalb der Hauptkeule einer Spitze
 *                (Abstand <= SPARTA_PITCH_SHIFT_PEAK_SEARCH_BINS) werden
 *                gekoppelt. Bins ausserhalb behalten ihren eigenstaendig
 *                akkumulierten Phasenverlauf; damit bleiben Nebenkeulen und
 *                Zwischenlagen unangetastet. Begruendung: Ein Hann-Fenster hat
 *                rund 4 Bins breite Hauptkeulen; breitere Sperrgebiete zwingen
 *                auch Bins ohne echten Teilton auf eine fremde Phase und
 *                erzeugen bei wanderndem Faktor Amplitudenmodulation.
 *   TRAEGE (3) : wie VOLL, aber mit Hysterese ueber die Zeit. Eine Spitze
 *                bleibt Fuehrer eines Bins, solange ihr Betrag mindestens
 *                SPARTA_PITCH_SHIFT_PHASE_LOCK_HOLD_REL des Vorframe-Werts
 *                erreicht (Default 50 %). So springen die Gebietsgrenzen bei
 *                schwankendem Faktor nicht in jedem Fenster neu.
 *   GEBIET (4) : aendert nicht nur die Phase, sondern die ABBILDUNG. Statt
 *                jeden Analyse-Bin einzeln fraktional auf zwei Ziel-Bins zu
 *                verteilen, wird jedes Gebiet als Ganzes um einen festen
 *                Bin-Offset verschoben (dest = src + offset, Offset aus der
 *                Gebiets-Spitze). Damit bleiben die inneren Abstaende eines
 *                Gebiets erhalten; es entstehen keine Summen-/Differenz-
 *                produkte aus mehrfach belegten Ziel-Bins. Kollisionen (zwei
 *                Quellen auf einem Ziel-Bin, z. B. bei Faktor < 1) werden
 *                nicht addiert, sondern der lautere Beitrag gewinnt. Loecher
 *                zwischen zwei abgebildeten Gebieten (bei Faktor > 1) werden
 *                aus dem naechstgelegenen belegten Bin gefuellt. Die Phase
 *                folgt wie bei VOLL der Spitze des eigenen Gebiets.
 *                Siehe pl_sparta_map_regions() in sparta_pitch_shift.c.
 *   GRADIENT (5): wie VOLL (gleiche Spitzen, gleiche Gebiete, gleiches
 *                fraktionales Mapping), aber die Phase wird NICHT als
 *                "Spitzenphase + aktueller Abstand zur Spitze" gesetzt,
 *                sondern von der Spitze nach aussen ueber die LOKALE
 *                Phasendifferenz des Analysefensters fortgeschrieben:
 *                    phi[k+1] = phi[k] + wrap(anaPhase[k+1]-anaPhase[k])
 *                (analog nach links). Die Spitze selbst fuehrt ihre Phase
 *                weiterhin frei ueber die Instantanfrequenz.
 *
 *                Vorueberlegung (bitte nicht wegkuerzen): Fuer gut
 *                aufgeloeste, starke Baender ist beides mathematisch
 *                dasselbe - die Summe der umwickelten Nachbardifferenzen
 *                ergibt nach dem abschliessenden Wickeln denselben Winkel
 *                wie "Spitzenphase + Abstand". Der Unterschied entsteht
 *                erst dort, wo die Nachbarschaft UNZUVERLAESSIG ist: bei
 *                sehr kleinen Betraegen (Rauschboden, Nebenkeulen), bei
 *                einer lokalen Differenz nahe pi (Mehrdeutigkeit, welcher
 *                Nachbar gemeint ist) und an Gebietsgrenzen. Genau dort
 *                bricht GRADIENT die Kette ab; das betroffene Bin und alle
 *                weiteren in dieser Richtung behalten ihren eigenstaendig
 *                akkumulierten Verlauf (wie im Aus-Pfad). Damit werden
 *                schwache oder mehrdeutige Baender nicht auf eine fremde
 *                Spitzenphase gezwungen, waehrend starke Baender untereinander
 *                gekoppelt bleiben.
 *                Siehe pl_sparta_apply_gradient() in sparta_pitch_shift.c.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF      ( 0 )
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL     ( 1 )
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_NARROW   ( 2 )
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_SLOW     ( 3 )

/** GEBIET (4): Gebiete als Ganzes verschieben (WP-45, experimentell). */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION   ( 4 )

/** GRADIENT (5): Phase ueber lokale Nachbardifferenz fortschreiben (WP-45). */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT ( 5 )

/** Hoechster gueltiger Modus (SATURATION-Grenze fuer Clamping). */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX \
    ( SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT )

/**
 * Relative Betragsschwelle an einer Kante der GRADIENT-Kette (Anteil am
 * Frame-Maximum).
 *
 * Liegt eine der beiden am Kettenschritt beteiligten Analyse-Bins unter diesem
 * Anteil, gilt die Kante als unzuverlaessig und die Kette bricht dort ab.
 * Der Wert ist absichtlich identisch mit SPARTA_PITCH_SHIFT_PEAK_REL_FLOOR
 * (0.05 = rund -26 dB): Dieselbe Grenze, die eine Hauptkeule von der ersten
 * Hann-Nebenkeule trennt, trennt auch "noch tragfaehige Phase" von
 * "Rauschboden". Eine separate Konstante macht die Abhaengigkeit sichtbar und
 * erlaubt eine spaetere Neubewertung ohne Eingriff in die Spitzensuche.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT_REL_FLOOR ( 0.05f )

/**
 * Groesste zulaessige lokale Phasendifferenz zwischen zwei Nachbarn der
 * GRADIENT-Kette, in Radiant. pi/2 = 90 Grad.
 *
 * Begruendung: Die Nachbardifferenz wird nur innerhalb von [-pi, pi) eindeutig
 * gewickelt. Je naeher sie an pi liegt, desto eher kann ein kleiner
 * Frequenz- oder Rauschfehler die Windung in die falsche Richtung kippen; die
 * Kette wuerde dann um 2*pi springen (hoerbar als Klick/Ausloeschung). Oberhalb
 * von pi/2 ist der lokale Zusammenhang nicht mehr belastbar - dort ist der
 * eigenstaendig akkumulierte Verlauf die sicherere Wahl. Der Wert ist bewusst
 * konservativ und kann nach Gehoer nachgezogen werden.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_GRADIENT_MAX_DELTA ( 0.5 * SAF_PId )

/**
 * Relative Halteschwelle der TRAEGE-Hysterese (Anteil am Vorframe-Betrag der
 * Spitze). Faellt der Betrag einer bisherigen Fuehrungsspitze unter diesen
 * Anteil, wird das Bin neu zugeordnet. 0.5 entspricht -6 dB: Ein echter
 * Spektralpeak schwankt zwischen zwei 1024-Sample-Hops selten um mehr als
 * 6 dB, ein verschwindender Teilton dagegen deutlich. Der Wert ist bewusst
 * konservativ (haelt laenger) und kann nach Gehoer nachgezogen werden.
 */
#define SPARTA_PITCH_SHIFT_PHASE_LOCK_HOLD_REL ( 0.5f )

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
/* WP-75: wie PRESERVE, aber die Formantverschiebung kommt aus dem neuronalen
 * Mapping statt aus der starren Huelle. Choice-Index 3 (angehaengt, keine
 * Migration der bestehenden Indizes). */
#define SPARTA_PITCH_SHIFT_FORMANT_PRESERVE_NN ( 3 )

/** Hoechster gueltiger Formant-Modus (Clamping-Grenze). */
#define SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX \
    ( SPARTA_PITCH_SHIFT_FORMANT_PRESERVE_NN )

/* Beide "bewahren"-Varianten brauchen die Huelle/LPC-Kette. */
#define SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(m) \
    ( (m) == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE \
      || (m) == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE_NN )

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
 * Default-Betriebsart: AUS (0).
 *
 * Bewusst AUS, solange die Variantenwahl (Voll, Schmal, Traege, Gebiet,
 * Gradient) nicht entschieden ist:
 *  - Bei AUS rechnet die Engine bit-identisch zum Pfad ohne Kopplung, alle
 *    Referenzdateien und Testerwartungen bleiben damit unveraendert gueltig.
 *  - Der A/B-Null-Test gegen die unveraenderte SPARTA-Vendorkopie behaelt
 *    seine Aufgabe als Netz fuer FFT/Bin-Mapping/COLA.
 *  - Die Varianten sind eine reine Versuchsreihe (ROADMAP WP-45/WP-47) und
 *    werden im Experimentierschalter der Oberflaeche gewaehlt.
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
 * Setzt die Betriebsart des Identity Phase Locking (WP-45).
 *
 * Ist die Kopplung an (Modi 1..5), zaehlt nur noch die Spektralspitze eines
 * Gebiets ihre Phase eigenstaendig weiter; alle uebrigen Bins eines Gebiets
 * folgen der Spitzenphase zuzueglich ihres aktuellen (pro Frame frisch
 * gelesenen) Phasenabstands zur Spitze. VOLL koppelt das ganze Gebiet bis zur
 * Mitte zur naechsten Spitze, SCHMAL nur die Hauptkeule
 * (SPARTA_PITCH_SHIFT_PEAK_SEARCH_BINS Bins links/rechts), TRAEGE zusaetzlich
 * mit Hysterese ueber die Zeit. Der Faktor wird innerhalb eines gekoppelten
 * Gebiets konstant auf den Spitzen-/Frame-Faktor gesetzt, damit die
 * Bin-Achsen-Interpolation die Kopplung nicht wieder aufhebt.
 *
 * GEBIET (4) koppelt nicht nur die Phase, sondern verschiebt jedes Gebiet als
 * Ganzes (siehe die Modus-Beschreibung oben). GRADIENT (5) behaelt Mapping und
 * Gebiete von VOLL, schreibt die Phase aber ueber lokale Nachbardifferenzen
 * fort und bricht an unzuverlaessigen Kanten ab. Die Modi 0..4 rechnen dabei
 * unveraendert.
 *
 * @param[in] hSmb pitch shifter handle
 * @param[in] mode 0 = AUS, 1 = VOLL, 2 = SCHMAL, 3 = TRAEGE, 4 = GEBIET,
 *                 5 = GRADIENT; Werte ausserhalb werden auf 0..5 begrenzt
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

#ifdef __cplusplus
} /* extern "C" */
#endif /* __cplusplus */

#endif /* SPARTA_PITCH_SHIFT_H_INCLUDED */
