/*
 * PitchLab - host-neutrales Instanz-Modul (WP-30.1)
 *
 * Uebernimmt die Orchestrierung aus PluginProcessor.cpp: Parameter-Anwendung,
 * Moduslogik, Detection/MIDI, Poly-/Mono-Audiopfad, Latenz und Service. Der
 * JUCE-Adapter wird zum reinen Uebersetzer (Buffer, MIDI, Parameter-Snapshot).
 *
 * Reines C11, keine JUCE-/DPF-/Host-Includes. Keine Allokation, kein Locking
 * und kein Logging in process()/begin_block()/set_param().
 *
 * Thread-Vertrag:
 *   create/destroy/prepare : Control-Thread
 *   set_param/resync/request_* : jeder Thread, allokationsfrei
 *   begin_block/process    : Audio-Thread, allokations-/lockfrei
 *   service                : genau EIN Control-Thread
 *   latency/get_ui/state_get : beliebig, atomar
 *
 * WP-30.1 ist eine 1:1-Portierung: kein Verhaltensunterschied. Die
 * Uebergangsbruecke (atomare Parameterwerte, gespeist aus set_param und
 * begin_block) haelt den Live-Lesepfad von process() zunaechst unveraendert;
 * der alleinige Snapshot-Lesepfad folgt mit WP-30.2.
 */
#ifndef PL_INSTANCE_H_INCLUDED
#define PL_INSTANCE_H_INCLUDED

#include "pl_params.h"
#include "pl_midi_out.h"
#include "pl_factor_resolver.h"
#include "pl_voice_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PL_INSTANCE_MAX_CHANNELS   (2)
#define PL_INSTANCE_MAX_IN_EVENTS  (64)
#define PL_INSTANCE_MAX_OUT_EVENTS (72)

typedef struct PL_Instance PL_Instance;

/* Vollstaendiger Parameter-Snapshot (vom Adapter pro Block aufgerufen). */
typedef struct {
    float value[PL_PARAM_COUNT];
    unsigned generation;
} PL_ParamBlock;

/* Ausgangs-MIDI-Event mit Block-Offset. */
typedef struct {
    int sampleOffset;
    PL_MidiEvent event;
} PL_MidiOutEvent;

/* Analyse-Ergebnis eines Blocks (WP-30.1 noch nicht als Lesepfad genutzt). */
typedef struct {
    float f0, f0Fast, confidence, rms, cents;
    int voiced, midiNote, produced, framePos;
} PL_AnalysisFrame;

/* UI-Zustand (atomar aus den internen Atomics gefuellt). */
typedef struct {
    float f0, confidence, cents;
    int   note, voiced;
    float refF0, refCents;
    int   refNote, refActive, refVoiced, refValid, refEver;
    int   midiNote, bend14;
    int   playedNote;
    float effectiveFactor;
    int   activeVoices;
    int   voiceNote[PL_MAX_VOICES];
    int   voiceState[PL_MAX_VOICES];
} PL_UiState;

/* Diagnose-/Zustandsanzeige. */
typedef struct {
    float param[PL_PARAM_COUNT];
    int source, activeFft, activeOsamp, latencySamples;
    int reconfigurePending, polyPrepared;
} PL_InstanceState;

PL_Instance* pl_instance_create(void);
void pl_instance_destroy(PL_Instance** inst);

/* Konfiguration + Vorallokation (Control-Thread). `initial` darf NULL sein;
 * dann gelten die Deskriptor-Defaults. Rueckgabe 0 = Erfolg, <0 = Fehler. */
int  pl_instance_prepare(PL_Instance* inst, double sampleRate, int maxBlock,
                         int nIn, int nOut, const PL_ParamBlock* initial);
void pl_instance_release(PL_Instance* inst);

/* Live-Parameter (jeder Thread, allokationsfrei): spiegelt den Wert und
 * wendet die Modul-Setter sofort an (LIVE-Pfad inkl. Reconfigure/Panik). */
void pl_instance_set_param(PL_Instance* inst, PL_ParamId id, double value);

/* State-Restore: alle Werte spiegeln (RESYNC, ohne Reconfigure) und die
 * Poly-Engine auf die Zielkonfiguration bringen. */
void pl_instance_resync(PL_Instance* inst, const PL_ParamBlock* values);

/* Block-Snapshot speichern (Audio-Thread, allokationsfrei). */
void pl_instance_begin_block(PL_Instance* inst, const PL_ParamBlock* values);

/* Audio-Pfad. Rueckgabe 0. outEvents wird bis maxOutEvents gefuellt;
 * *nOutEvents erhaelt die Anzahl. */
int  pl_instance_process(PL_Instance* inst,
                         const float* const* in, float* const* out,
                         int nIn, int nOut, int nSamples,
                         const PL_MidiInEvent* inEvents, int nInEvents,
                         PL_MidiOutEvent* outEvents, int maxOutEvents,
                         int* nOutEvents);

/* Reconfigure-/Panik-Wuensche (jeder Thread, allokationsfrei). */
void pl_instance_request_reconfigure(PL_Instance* inst, int fftSize, int osamp);
void pl_instance_request_panic(PL_Instance* inst);

/* Control-Thread: Codec-Re-Init, Poly-GC, Latenz-Neuberechnung, Delay-Abgleich. */
void pl_instance_service(PL_Instance* inst);

/* Gemeldete Latenz (atomar, beliebiger Thread). */
int  pl_instance_latency(const PL_Instance* inst);

/* UI-/Diagnose-Auslese (atomar). */
void pl_instance_get_ui(const PL_Instance* inst, PL_UiState* out);
int  pl_instance_state_get(const PL_Instance* inst, PL_InstanceState* out);

#ifdef __cplusplus
}
#endif

#endif /* PL_INSTANCE_H_INCLUDED */
