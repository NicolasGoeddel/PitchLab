/*
 * PitchLab - Gemeinsamer Engine-Vertrag (WP-42)
 *
 * Ein einziger, bewusst MINIMALER Vertrag, hinter dem alle drei
 * Ton-erzeugenden Bausteine stehen:
 *
 *   - Mono-Codec      (pitch_shifter_codec.h)
 *   - Poly-Engine     (pl_poly_engine.h)
 *   - Swap-Layer      (pl_poly_swap.h)
 *
 * Ziel: Der Kern muss die drei nicht mehr ueber Verzweigungen und
 * Sonderwissen (Latenz, Priming, Noten, Mischung) unterscheiden, sondern
 * spricht sie einheitlich ueber PL_Engine an. Die Adapter sind REINE
 * WEITERLEITER (keine eigene Logik, keine zusaetzliche Glaettung, keine
 * geaenderte Reihenfolge), damit das Verhalten bit-identisch bleibt.
 *
 * Bewusst NICHT im Vertrag (damit er nicht undicht wird):
 *   - FFT-/Oversampling-Rekonfiguration, Kanal-/Stimmenzahl-Setzen,
 *     Dry/Wet/Spread/Referenz/Mix-Modus: das sind modulspezifische
 *     Konfigurationspfade, die der Eigentuemer (Kern) direkt bedient.
 *   - Sample-genaue Event-Segmentierung, Sustain-/Notenspiegel-Pflege:
 *     das bleibt Kern-Aufgabe (Block-Kontext statt Sonderparameter).
 *   - Noten-, f0-, Bend- und UI-Diagnose.
 * Der Vertrag kennt nur: Faehigkeiten, Latenz als Engine-Eigenschaft und
 * einen Block-Kontext (Puffer + optionales Event-Array + Faktor/Gate).
 *
 * Nicht-besitzende Sicht: Die Adapter halten nur einen Fremdzeiger auf das
 * jeweilige Modul. pl_engine_destroy() gibt AUSSCHLIESSLICH den Adapter frei,
 * niemals das umschlossene Modul.
 *
 * Reines C11. Kein Host-/JUCE-/DPF-Include.
 */

#ifndef PL_ENGINE_H_INCLUDED
#define PL_ENGINE_H_INCLUDED

#include "pl_factor_resolver.h"   /* PL_MidiInEvent (Event-Array im Block) */

#ifdef __cplusplus
extern "C" {
#endif

/* Vorwaertsdeklarationen: der Vertrag oeffnet keine Modul-Header. */
struct PL_PolyEngine;
struct PL_PolySwap;

typedef struct PL_Engine PL_Engine;

/* Deklarierte Faehigkeiten (statt im Kern versteckter Sonderfaelle). */
typedef struct {
    int supports_notes;   /* 1 = verarbeitet Noten-Events (note_on/off/... )  */
    int needs_priming;    /* 1 = muss vor dem ersten Klang geprimt werden      */
    int has_internal_mix; /* 1 = bringt eigene Dry/Wet-Mischung mit            */
} PL_EngineCaps;

/* Block-Kontext fuer genau einen process()-Aufruf. */
typedef struct {
    const float* const*   in;        /* nIn x nSamples, kanalweise           */
    float* const*         out;       /* nOut x nSamples, kanalweise          */
    int  nIn, nOut, nSamples;
    const PL_MidiInEvent* events;    /* darf NULL sein                        */
    int  nEvents;
    float factor;                    /* Ziel-Faktor (nicht-notenbasierte)    */
    int   gateOpen;                  /* Gate-Zustand (nicht-notenbasierte)   */
} PL_EngineBlock;

/* Operations-Tabelle. Alle Eintraege sind Pflicht ausser set_envelope
 * (Platzhalter fuer WP-60; darf NULL sein). */
typedef struct {
    void (*prepare)(void* self, double sampleRate, int maxBlock, int nIn, int nOut);
    void (*process)(void* self, const PL_EngineBlock* block);
    void (*set_factor)(void* self, float factor);
    void (*reset)(void* self);
    void (*set_envelope)(void* self, int mode, float strength); /* WP-60 */
    int  (*latency)(const void* self);
    void (*destroy)(void* self);
} PL_EngineOps;

/* Generischer Konstruktor (z. B. fuer Test-Attrappen, E3). */
PL_Engine* pl_engine_create(const PL_EngineOps* ops, void* self,
                            PL_EngineCaps caps);

/* Adapter fuer die drei Bausteine. `codec` ist das void*-Handle des Codec. */
PL_Engine* pl_engine_from_codec(void* codec);
PL_Engine* pl_engine_from_poly(struct PL_PolyEngine* poly);
PL_Engine* pl_engine_from_swap(struct PL_PolySwap* swap);

/* Zugriff ueber den Vertrag. Alle Funktionen sind null-sicher. */
const PL_EngineCaps* pl_engine_caps(const PL_Engine* e);
void  pl_engine_prepare(PL_Engine* e, double sampleRate, int maxBlock,
                        int nIn, int nOut);
void  pl_engine_process(PL_Engine* e, const PL_EngineBlock* block);
void  pl_engine_set_factor(PL_Engine* e, float factor);
void  pl_engine_reset(PL_Engine* e);
void  pl_engine_set_envelope(PL_Engine* e, int mode, float strength);
int   pl_engine_latency(const PL_Engine* e);
/* Zuletzt ueber set_factor gesetzter Wert (Diagnose; kein Audiopfad). */
float pl_engine_factor(const PL_Engine* e);
/* Gibt NUR den Adapter frei; das umschlossene Modul bleibt Eigentuemer-Sache. */
void  pl_engine_destroy(PL_Engine* e);

#ifdef __cplusplus
}
#endif

#endif /* PL_ENGINE_H_INCLUDED */
