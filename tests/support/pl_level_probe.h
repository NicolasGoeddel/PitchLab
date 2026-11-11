/*
 * PitchLab - Pegelmessung im eingeschwungenen Zustand (WP-46 Messpruefung)
 *
 * ZWECK
 *   Beantwortet die Frage "wie laut ist der Ausgang, wenn alles eingeschwungen
 *   ist" reproduzierbar, statt ein Messfenster zu raten. Bisher lagen kurze
 *   Fenster (z. B. 2048 Samples) komplett in der 85-ms-Einblendung des
 *   Poly-Motors und damit VOR dem eingeschwungenen Zustand; die Zahlen waren
 *   dann ein Artefakt der Messart, kein Pegel.
 *
 * WIE DAS FENSTER BESTIMMT WIRD
 *   Der Beginn des Auswertefensters ergibt sich aus vier Anteilen:
 *
 *     onset        Beginn des hoerbaren Ereignisses (Signal bzw. Note-On),
 *                  in Samples; bei FREE ist das typisch 0 (Dauer-Haltenote).
 *     latency      gemeldete Latenz der Instanz (pl_instance_latency()),
 *                  NICHT hartkodiert.
 *     warmup       Priming-/Einblendezeit der Poly-Engine, typisch
 *                  PL_WARMUP_MS (85 ms) aus src/dsp/pl_voice_pool.h.
 *     glide        4 x Faktor-Glide-Zeit (PL_PARAM_GLIDE_MS). Die Glaettung
 *                  ist exponentiell; 4 Zeitkonstanten sind < 2 % Restfehler.
 *                  Bei konstantem Faktor (0 ms bzw. Faktor bleibt 1,0) ist
 *                  der Anteil 0.
 *     guard        Sicherheitsabstand, Default 20 ms.
 *
 *   Fensterlaenge: mindestens 100 ms (PL_LEVEL_MIN_WINDOW_MS), Default 150 ms.
 *   Der tatsaechlich benutzte Bereich wird als windowStart/windowEnd in
 *   Samples zurueckgegeben, damit die Messung nachvollziehbar ist.
 *
 * ZWEI WEGE, DAMIT ALLE TESTS DENSELBEN MASSSTAB BENUTZEN
 *   1. pl_level_measure()/pl_level_measure_channels(): wertet einen bereits
 *      gerenderten Puffer aus (fuer Tests mit eigenem Render-Loop und
 *      Sonderfaellen wie Note-Off oder Dry/Wet-Szenen).
 *   2. pl_level_render(): rendert selbst ueber die Instanz (Signal, Modus und
 *      Faktor kommen aus dem PL_ParamBlock) und misst danach denselben
 *      Bereich. Die Latenz wird dabei aus der Instanz abgefragt.
 *
 * BEGRIFFE
 *   - rms        : Effektivwert von Kanal 0 (Vergleichsbasis zu den alten
 *                  Zahlen, die ebenfalls Kanal 0 ausgewertet haben).
 *   - rmsStereo  : sqrt(Summe der mittleren Leistungen aller Kanaele). Damit
 *                  laesst sich Panning von echtem Pegel trennen: Equal-Power-
 *                  Panning halbiert den Pegel JE KANAL (Faktor 1/sqrt(2)),
 *                  laesst die Summenleistung aber unveraendert.
 *   - peak       : groesster Betrag ueber alle Kanaele im Fenster.
 *
 * Reines C11, keine JUCE-/Host-Abhaengigkeit. Die Hilfsfunktionen duerfen
 * allokieren (Testcode); der Renderpfad selbst allokiert nur EINMAL vor dem
 * ersten Block, nicht waehrend der Verarbeitung.
 */

#ifndef PL_LEVEL_PROBE_H_INCLUDED
#define PL_LEVEL_PROBE_H_INCLUDED

#include "pl_instance.h"   /* PL_ParamBlock, PL_Instance, pl_instance_* */

#ifdef __cplusplus
extern "C" {
#endif

/* Harte Untergrenze des Auswertefensters (Task: mindestens 100 ms). */
#define PL_LEVEL_MIN_WINDOW_MS      ( 100 )

/* Default-Fensterlaenge, wenn windowMs <= 0 gesetzt ist. */
#define PL_LEVEL_DEFAULT_WINDOW_MS  ( 150 )

/* Default-Sicherheitsabstand vor dem Fenster. */
#define PL_LEVEL_DEFAULT_GUARD_MS   ( 20 )

/* Anzahl der Glide-Zeitkonstanten, die als eingeschwungen gelten (4 => < 2 %
 * Restfehler einer exponentiellen Glaettung). */
#define PL_LEVEL_GLIDE_TAUS         ( 4 )

/* Fensterbeschreibung. `sampleRate` und `latencySamples` kommen aus der
 * Instanz; `warmupMs`/`glideMs` aus dem Parameter-/Engine-Zustand. */
typedef struct {
    int   sampleRate;      /* > 0 */
    int   latencySamples;  /* gemeldete Latenz (pl_instance_latency) */
    float warmupMs;        /* Poly-Einblendung, typ. PL_WARMUP_MS */
    float glideMs;         /* Faktor-Glide (0 = kein Glide) */
    float guardMs;         /* Sicherheitsabstand; <= 0 -> 20 ms */
    int   windowMs;        /* Fenster; <= 0 -> 150 ms, hart min. 100 ms */
    int   onsetSample;     /* Beginn des hoerbaren Ereignisses */
} PL_LevelWindowSpec;

/* Ergebnis einer Pegelmessung. Alle Pegel sind linear (kein dB). */
typedef struct {
    double rms;          /* Effektivwert Kanal 0            */
    double rmsStereo;    /* Summenleistung aller Kanaele    */
    double peak;         /* groesster Betrag, alle Kanaele  */
    int    windowStart;  /* erster ausgewerteter Sample     */
    int    windowEnd;    /* exklusives Ende                 */
    int    settleSamples;/* berechneter Fensterbeginn       */
} PL_LevelResult;

/* Renderbeschreibung fuer pl_level_render(). Signal ist ein Sinus auf allen
 * Kanaelen; `block` (PL_ParamBlock) traegt Modus/Faktor/Dry-Wet usw. */
typedef struct {
    PL_LevelWindowSpec window;     /* latencySamples wird ueberschrieben */
    int   sampleRate;
    int   blockSize;
    int   totalSamples;
    int   nChannels;               /* 1..PL_INSTANCE_MAX_CHANNELS */
    double toneHz;
    float amplitude;
    int   signalUntil;             /* < 0 = bis totalSamples, sonst Stille */
    int   noteOnAt;                /* < 0 = kein Note-On */
    int   noteOffAt;               /* < 0 = kein Note-Off */
    int   note;                    /* MIDI-Note fuer On/Off (0..127) */
} PL_LevelRenderSpec;

/* Fensterbeginn in Samples: onset + latency + warmup + 4*glide + guard. */
int pl_level_settle_samples(const PL_LevelWindowSpec* spec);

/* Fensterlaenge in Samples (>= 100 ms). */
int pl_level_window_samples(const PL_LevelWindowSpec* spec);

/* Fenstergrenzen fuer einen Puffer der Laenge n. Rueckgabe 1 = das Fenster
 * passt vollstaendig in den Puffer, 0 = Puffer zu kurz (die Grenzen werden
 * trotzdem gesetzt, damit der Aufrufer die Ursache sieht). */
int pl_level_window_range(const PL_LevelWindowSpec* spec, int n,
                          int* outStart, int* outEnd);

/* Wertet einen Mono-Puffer aus. Bei zu kurzem Puffer bleibt das Ergebnis
 * null (rms = peak = 0, Grenzen gesetzt). */
void pl_level_measure(const float* buf, int n,
                      const PL_LevelWindowSpec* spec, PL_LevelResult* out);

/* Wie pl_level_measure(), aber mehrkanalig: Kanal 0 bestimmt `rms`,
 * `rmsStereo` summiert die Leistung aller Kanaele, `peak` ist das Maximum
 * ueber alle Kanaele. */
void pl_level_measure_channels(const float* const* chans, int nChannels, int n,
                               const PL_LevelWindowSpec* spec,
                               PL_LevelResult* out);

/* Rendert einen Durchlauf ueber eine frische Instanz und misst den
 * eingeschwungenen Pegel. `block` wird als initialer Parameterblock an
 * pl_instance_prepare() uebergeben und pro Block an begin_block().
 * Rueckgabe 0 = Erfolg, < 0 = Fehler (Allokation/prepare). */
int pl_level_render(const PL_ParamBlock* block, const PL_LevelRenderSpec* spec,
                    PL_LevelResult* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_LEVEL_PROBE_H_INCLUDED */
