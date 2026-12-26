/*
 * PitchLab - Referenz-Eingang (Dual-Input), Modul fuer input_2
 *
 * Reiner Analyse-Parallelpfad (reines C, ohne JUCE/SAF). Zwei Aufgaben:
 *
 *   1) Belegt-Erkennung von input_2: gleitendes RMS-Fenster (100 ms) mit
 *      Hysterese (Ein -70 dBFS, Aus -73 dBFS). Allokationsfrei; der Puffer
 *      wird ausschliesslich in pl_reference_track_prepare() angelegt.
 *
 *   2) Referenz-Faktor = f0_ref / f0_main. Beide f0-Werte werden von den
 *      Detektoren bereits geglaettet; zusaetzlich wird das Verhaeltnis per
 *      1-Pol auf log2 geglaettet. Bei ungueltiger/plausibilitaetsloser
 *      Referenz wird der letzte gueltige Faktor GEHALTEN (kein Sprung).
 *      Verhaeltnisse nahe 1/2, 2/1, 3/2 sind musikalisch normal und werden
 *      NICHT korrigiert; nur offensichtliche Ausreisser (< 1/4 oder > 4)
 *      gelten als Detektionsfehler (Faktor halten).
 *
 * Der zweite Detektor ist ein reiner Analyse-Parallelpfad; er erhoeht die
 * Audiolatenz nicht.
 */

#ifndef PL_REFERENCE_TRACK_H_INCLUDED
#define PL_REFERENCE_TRACK_H_INCLUDED

#ifdef __cplusplus
extern "C" {
#endif

/* Suchbereich/Plausibilitaet der f0-Werte (entspricht dem Deskriptorbereich
 * 25..4000 Hz, Zweipfad). Der frueher hier benutzte 55-Hz-Bereich verhinderte
 * die Bassreferenz (E1 = 41,2 Hz); die 1200-Hz-Grenze blockierte hohe
 * Guide-Signale oberhalb von D6. */
#define PL_REF_F_MIN_HZ   ( 25.0f )
#define PL_REF_F_MAX_HZ   ( 4000.0f )

/* Grenzen des Referenz-Faktors (identisch zu Codec/Engine, -2 .. +4 Oktaven). */
#define PL_REF_RATIO_MIN  ( 0.125f )
#define PL_REF_RATIO_MAX  ( 16.0f )

typedef struct PL_ReferenceTrack PL_ReferenceTrack;

/* Lifecycle (Allokation nur hier / in prepare). */
PL_ReferenceTrack* pl_reference_track_create(void);
void pl_reference_track_destroy(PL_ReferenceTrack** t);

/* Konfiguration + Vorallokation. Aufruf NICHT im Audio-Thread. */
void pl_reference_track_prepare(PL_ReferenceTrack* t, double sampleRate);
void pl_reference_track_reset(PL_ReferenceTrack* t);

/* Belegt-Erkennung fuer input_2. Verarbeitet nSamples (Host-Rate);
 * input2 == NULL wird als Stille behandelt. Gibt 1 zurueck, wenn input_2
 * als belegt gilt (Hysterese, kein Flackern). Allokationsfrei. */
int pl_reference_track_update_activity(PL_ReferenceTrack* t,
                                       const float* input2,
                                       int nSamples);

/* 1 = input_2 aktuell belegt. */
int pl_reference_track_is_active(const PL_ReferenceTrack* t);

/* Setzt die Glide-Zeitkonstante (ms, 0..3000) ausschliesslich fuer die
 * Ziel-Tonhoehe log2(f0_ref). 0 ms = sofortiger Snap ohne zusaetzliche
 * Mindestglaettung; 1/f0_main bleibt immer ungeglidet. Allokations-/lockfrei. */
void pl_reference_track_set_glide_ms(PL_ReferenceTrack* t, float glideMs);

/* Setzt die (von den Detektoren bereits geglaetteten) f0-Werte. Berechnet
 * f0_ref/f0_main inkl. 1-Pol-Glaettung, Hold und Oktav-/Ausreisserschutz.
 * voiced == 0 markiert den jeweiligen Wert als ungueltig. */
void pl_reference_track_set_f0(PL_ReferenceTrack* t,
                               float f0Main, int voicedMain,
                               float f0Ref,  int voicedRef);

/* Aktueller (gehaltener) Referenz-Faktor; 1.0 solange nie gueltig. */
float pl_reference_track_get_factor(const PL_ReferenceTrack* t);

/* 1 = aktuell gueltige Referenz (input_2 belegt, beide f0 gueltig/plausibel). */
int pl_reference_track_factor_valid(const PL_ReferenceTrack* t);

/* 1 = seit dem letzten reset wurde mindestens einmal eine gueltige Referenz
 * berechnet. Steuert den dokumentierten Rueckfall auf "Follow Input". */
int pl_reference_track_factor_ever_valid(const PL_ReferenceTrack* t);

/* Diagnose (nur lesend). */
float pl_reference_track_get_activity_rms(const PL_ReferenceTrack* t);
float pl_reference_track_get_raw_ratio(const PL_ReferenceTrack* t);

#ifdef __cplusplus
}
#endif

#endif /* PL_REFERENCE_TRACK_H_INCLUDED */
