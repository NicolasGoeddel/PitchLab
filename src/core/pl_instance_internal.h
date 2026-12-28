/*
 * PitchLab - PL_Instance internal shared header (WP-121 Stage 4).
 *
 * Included exclusively by src/core/pl_instance*.c. Not part of the public API.
 */

#ifndef PL_INSTANCE_INTERNAL_H_INCLUDED
#define PL_INSTANCE_INTERNAL_H_INCLUDED

#include "pl_instance.h"

#include "pl_poly_swap.h"
#include "pl_chord_detect.h"
#include "pl_freeze.h"
#include "pl_pitch_detect.h"
#include "pl_reference_track.h"
#include "pl_midi_out.h"
#include "pl_mpe_out.h"
#include "pl_midi_delay.h"
#include "pl_midi_types.h"
#include "pl_bend.h"
#include "sparta_pitch_shift.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* TSan modelliert Synchronisation ueber atomare Variablen; eigenstaendige
 * Fences loesen sonst -Wtsan aus. Echte Weak-Memory-Builds (ARM64) behalten
 * die Fences unveraendert. */
#if defined(__SANITIZE_THREAD__)
#  define PL_TSAN_BUILD 1
#elif defined(__has_feature)
#  if __has_feature(thread_sanitizer)
#    define PL_TSAN_BUILD 1
#  endif
#endif
#ifndef PL_TSAN_BUILD
#  define PL_TSAN_BUILD 0
#endif
#if PL_TSAN_BUILD
#  define PL_FENCE_RELEASE() ((void)0)
#  define PL_FENCE_ACQUIRE() ((void)0)
#else
#  define PL_FENCE_RELEASE() atomic_thread_fence(memory_order_release)
#  define PL_FENCE_ACQUIRE() atomic_thread_fence(memory_order_acquire)
#endif

/* Interner Anwendungsmodus (WP-20 Teil B). */
#define PL_MODE_LIVE   0
#define PL_MODE_RESYNC 1

/* WP-34: Flush-Schwelle fuer Denormals an der Verarbeitungsgrenze. Werte
 * darunter sind im Float-Bereich praktisch Null (unterhalb ~1e-20 = -400 dBFS)
 * und wuerden sonst als Denormale die CPU verlangsamen. Non-finite Werte
 * (NaN/Inf) werden zu 0 ersetzt. Das veraendert kein legitimes Signal. */
#define PL_AUDIO_DENORMAL_EPS (1.0e-20f)

/* ------------------------------------------------------------------ */
/*              Reconfig-Anforderungen (WP-33)                        */
/* ------------------------------------------------------------------ */
/*
 * Je Kategorie genau EIN Wunsch ("letzter gewinnt"). Der Wunsch besteht aus
 * Wert(en) + eigener Sequenz; `pending` ist Wunsch != aktiv. Geschrieben wird
 * der Wunsch aus jedem Thread (atomar, allokationsfrei), ausgewertet und
 * angewendet ausschliesslich im Control-Thread (apply_requests()).
 */
typedef enum {
    PL_RQ_ENGINE = 0,     /* a = FFT-Parameterindex, b = Oversampling-Index */
    PL_RQ_CHANNELS,       /* a = Kanalzahl 1..PL_INSTANCE_MAX_CHANNELS        */
    PL_RQ_MAX_VOICES,     /* a = Stimmenzahl 1..PL_MAX_VOICES                 */
    PL_RQ_MODE,           /* a = PL_PitchSource                               */
    PL_RQ_PHASE_LOCK,     /* a = 0/1: Identity Phase Locking (WP-45, exp.)    */
    PL_RQ_FORMANT,        /* a = 0..2: Formant-Stufe (WP-60, exp.)            */
    PL_RQ_MOTOR,          /* a = 0/1: Vocoder/PSOLA (WP-48b, exp.)            */
    PL_RQ_COUNT
} PL_RequestCat;

typedef struct {
    _Atomic int      a;          /* Wunsch Primaerwert                       */
    _Atomic int      b;          /* Wunsch Sekundaerwert (nur ENGINE)        */
    _Atomic unsigned wishSeq;    /* ++ je NEUEM Wunsch (Release-Store)       */
    _Atomic unsigned appliedSeq; /* Sequenz, die der Service uebernommen hat */
    _Atomic int      activeA;    /* aktiv geworden (nur Service schreibt)    */
    _Atomic int      activeB;
    _Atomic unsigned applies;    /* Anzahl tatsaechlicher Anwendungen        */
} PL_RequestSlot;

/* WP-87b: fixed-size active MIDI/MPE/CLAP note tracking (32 slots so held > 16
 * is measured accurately for the Max-Voices overflow warning). */
#define PL_INST_MAX_TRACKED_NOTES (32)

typedef struct
{
    int active; /* 1 = held or sustained */
    int keyDown; /* 1 = key physically down, 0 = held by sustain */
    int note; /* 0..127 */
    int channel; /* 0 = legacy, 1..16 = MPE/CLAP channel */
    int32_t noteId; /* 0 = none, >0 = CLAP note_id + 1 */
    unsigned long long order; /* monotonic Note-On sequence (oldest-first release) */
} PL_TrackedMidiNote;

struct PL_Instance {
    _Atomic int prepared;
    double sampleRate;
    int    maxBlock;
    int    layoutChannels;   /* Kanalzahl beim Aufbau (prepare); nur Control */
    int    nIn, nOut;

    /* DSP-Module */
    PL_PolySwap*      polySwap;
    int               polyChannels;
    _Atomic int       polyPrepared;

    /* WP-40: expliziter Analyse-Transport je Block. Ersetzt die frueheren
     * Einzelfelder lastDetF0/lastDetVoiced und ist der einzige Kanal, aus dem
     * die Faktor-Quellen lesen. */
    PL_AnalysisFrame  frame;
    unsigned          blockCounter;

    PL_PitchDetector* detector;
    PL_MidiOut*       midiOut;
    PL_MpeOut* mpeOut;
    PL_MidiDelay*     midiDelay;
    /* WP-87a: audio-thread only; previous block's MIDI-Out mode. */
    int prevMidiOutMode;
    PL_PitchDetector* refDetector;
    PL_ReferenceTrack* refTrack;
    PL_Bend           bend;

    int  polyKeyDown[128];
    int  polySustained[128];
    int  polySounding;
    int  polySustainDown;

    /* WP-87b: Multi-instance active MIDI/MPE/CLAP note tracking. */
    PL_TrackedMidiNote polyTracked[PL_INST_MAX_TRACKED_NOTES];
    int polyTrackedCount;
    unsigned long long polyTrackedSeq;

    /* WP-87b: MIDI MPE Lower/Upper Zone RPN parser (MCM RPN 6 + RPN 0). */
    int mpeRpnMsb[17]; /* last CC101 per channel 1..16 (-1 = none) */
    int mpeRpnLsb[17]; /* last CC100 per channel 1..16 (-1 = none) */
    int mpeLowerMembers; /* 0 = off, 1..15 = member channels 2..(1+N) */
    int mpeUpperMembers; /* 0 = off, 1..15 = member channels (16-N)..15 */
    int mpeMemberBendRange; /* semitones, default 48 (updated by RPN 0) */
    float mpeChanPendingBend[17]; /* pending MPE member bend (semitones) before Note-On */

    /* WP-87b: Overflow warning hold timer (audio-thread only) + UI atomics. */
    float voiceOverflowHoldSec;
    int voiceOverflowPeakExcess;
    _Atomic int uiMidiInHeldVoices;
    _Atomic int uiVoiceLimitOverflow;
    _Atomic int uiMpeInZoneActive;

    /* WP-46 Schritt 4: zuletzt gespielte Note im MIDI_MONO-Polypfad. Seit
     * WP-49 ist das zugleich die klingende Note des Notenstapels (oberster
     * noch gehaltener Ton); die UI zeigt sie ueber uiPlayedNote an. */
    int  monoPolyPlayedNote;

    /* WP-49: Notenstapel der Ein-Stimmen-Modi (MIDI_MONO). Gehaltene Noten in
     * Anschlag-Reihenfolge, fester Speicher (keine Allokation im Audio-Pfad).
     * Der oberste Eintrag klingt ("letzter Ton gewinnt"); ein Note-Off der
     * klingenden Note faellt auf den naechsten noch gehaltenen Ton zurueck.
     * Nur der Audio-Thread liest/schreibt diese Felder. */
    int  monoStack[128];
    int  monoStackCount;
    int  monoStackActivePrev;   /* 1 = der VORHERIGE Block lief in einem
                                 * Ein-Stimmen-Modus (Uebergangserkennung) */

    /* WP-46 Schritt 3: dauerhaft gehaltene FREE-Referenznote. Nur der
     * Audio-Thread liest/schreibt diese Felder. Sie ist bewusst NICHT in
     * polyKeyDown/polySustained eingetragen: sie erscheint nicht als vom
     * Nutzer gespielte Note (keine MIDI-Out-/Played-Note-Wirkung). */
    int  freeHeld;
    int  freeHeldNote;

    /* WP-81a: diatonischer Skalen-Harmonizer. Nur der Audio-Thread liest/
     * schreibt diese Felder; der UI-Zustand wird ueber Atomics gespiegelt. */
    PL_HarmonyState   harmonyState;
    PL_HarmonyResult  lastHarmony;
    int               harmonyHeld;
    /* WP-81b: Live-MIDI-Akkorderkennung (nur Pitch Mode = MIDI Chord). */
    PL_ChordDetect    chordDetect;
    int               harmonyChordActive;   /* 1 = voriger Block war Chord */
    /* Audit D1: blockuebergreifende Modus-Erkennung fuer Glide-Wiederher-
     * stellung und MIDI-Tasten-/Sustain-Cleanup. Nur Audio-Thread. */
    int               prevHarmonyGlideActive;
    int               prevPolyMidiActive;
    /* WP-114d: Per-Voice-ADSR-Retrigger bei Zielnoten-Wechsel je Slot in
     * MIDI Chord und Scale. Nur Audio-Thread. */
    int               prevHarmonyNotes[PL_MAX_VOICES];
    int               prevHarmonyCount;
    /* WP-99: 1 = voriger Block lief in Fixed Stack. Dient der sauberen
     * Uebergabe an/aus den Harmonizer-Modi (keine haengenden Stimmen,
     * keine stehengebliebenen Pan-Positionen). */
    int               prevFixedStack;
    /* WP-81f: Ein externer Panik-Wunsch (Transport/Bypass/State-Load) loescht
     * einen gehaltenen Akkord; konfigurationsbedingte Panics (Engine-/Fenster-
     * Wechsel, prepare) tun das nicht. */
    _Atomic int       panicClearsChord;

    float* monoScratch;
    int    monoScratchCap;
    float* refScratch;
    int    refScratchCap;
    /* WP-114/WP-114b: Audio Freeze pre-stage + live-dry split scratch. */
    PL_Freeze* freeze;
    float* freezeScratch;
    int    freezeScratchCap;
    float* liveDryScratch;
    int    liveDryScratchCap;
    _Atomic int freezeUiHold;
    _Atomic int freezeUiClear;
    int    prevSustainMode;
    int    freezePedalDown;
    int    freezeCcDown;
    int    freezeCcTracked;
    int    freezeHoldAnyPrev;
    int    prevFreezeState;
    /* WP-87a polish: fast asymmetric RMS envelope (3 ms attack / 30 ms
     * release) feeding Voices (MIDI) / Voices (MPE) velocity & pressure. */
    float midiEnvRms;
    /* WP-114b: captured source f0 + live-input pitch follow state. */
    float  freezeCapturedF0;
    float  freezeLiveLastF0;
    float  freezeLastDetF0;
    float  freezeRecLogF0Sum;
    float  freezeRecLogF0Weight;
    int    freezeFollowDetSent;   /* Freeze-Loop einmalig an Motor gemeldet */
    /* Audio-thread block state of the freeze pre-stage. */
    const float* blockMonoIn;
    int          blockFreezeActive;

    long long absSample;

    _Atomic int refSnapPending;

    /* WP-33: Reconfig-Anforderungen je Kategorie (siehe PL_RequestSlot). */
    PL_RequestSlot   req[PL_RQ_COUNT];
    _Atomic unsigned serviceRuns;

    /* WP-34: Zaehler verworfener Events (nur Audio-Thread schreibt, jeder
     * Thread darf lesen; atomar, allokationsfrei). */
    _Atomic unsigned long long dropped[PL_EVENT_COUNT];

    /* WP-30.2: `param[]` ist nur noch das Ziel der Modul-Setter
     * (apply_parameter) und die Quelle fuer Diagnose/State - KEIN Lesepfad
     * in process() mehr. `block` ist der alleinige Parameter-Snapshot im
     * Audio-Thread: begin_block kopiert ihn vollstaendig (Werte + generation),
     * process() liest ausschliesslich hier (bget). */
    _Atomic float param[PL_PARAM_COUNT];
    PL_ParamBlock block;
    /* Resync-Generation: Control-Thread (resync/state_load) schreibt nur in
     * param[] und erhoeht resyncSeq; der Audio-Thread uebernimmt bei Bedarf
     * (process ohne zwischenzeitliches begin_block) in den block-Snapshot. */
    _Atomic uint32_t resyncSeq;
    uint32_t seenResyncSeq;

    /* WP-43: Ausfuehrungsplan des aktuellen Blocks. Wird in process() aus dem
     * blocklokalen pitchSource abgeleitet (Maske -> Validierung -> Plan) und
     * ist die Datenquelle fuer Gate-/Dry-/Engine-Entscheidungen. Audio-Thread
     * schreibt, nur Audio-Thread liest (keine UI-/Diagnose-Funktion greift
     * hierauf zu - die Getter leiten den Plan frisch aus dem aktiven Modus ab). */
    PL_RoutePlan blockPlan;

    /* Durchsetzung des Plans im Analyseblock: 1 = der jeweilige Zweig lief im
     * VORHERIGEN Block. Beim Wechsel in einen Zweig ohne Detektor 2/Reference
     * wird der zugehoerige Zustand einmalig zurueckgesetzt (kein "alter"
     * Zustand, der spaeter als aktuell erscheint). */
    int routeDet2Prev;
    int routeReftPrev;

    /* Diagnose-Zaehler des Analyseblocks (nur Audio-Thread schreibt; atomar,
     * allokationsfrei, aus jedem Thread lesbar). */
    _Atomic unsigned long long det2Runs;
    _Atomic unsigned long long reftRuns;

    /* UI-Atome */
    /* WP-118b: Seqlock um die UI-Telemetrie. Gerade = stabil, ungerade =
     * Schreiber aktiv; Detektor-f0 und Stimmen-Faktoren werden im selben
     * Schnappschuss veroeffentlicht. */
    _Atomic uint32_t uiSeq;
    _Atomic float uiF0;
    _Atomic float uiConfidence;
    _Atomic float uiCents;
    _Atomic float uiEffectiveFactor;
    _Atomic int   uiDetectedNote;
    _Atomic int   uiVoiced;
    _Atomic int   uiMidiNote;
    _Atomic int   uiBend14;
    /* WP-87a: multi-voice / MPE MIDI-Out telemetry. */
    _Atomic int uiMidiOutActiveVoices;
    _Atomic int uiMidiOutClippedVoices;
    _Atomic int   uiLatency;
    _Atomic int   uiPlayedNote;
    _Atomic float uiRefF0;
    _Atomic float uiRefCents;
    _Atomic int   uiRefNote;
    _Atomic int   uiRefActive;
    _Atomic int   uiRefVoiced;
    _Atomic int   uiRefValid;
    _Atomic int   uiRefEver;
    _Atomic int   uiActiveVoices;
    _Atomic int   uiVoiceNote[PL_MAX_VOICES];
    _Atomic int   uiVoiceState[PL_MAX_VOICES];
    _Atomic float uiVoiceFactor[PL_MAX_VOICES];
    /* WP-82: Voice-Humanizing-Telemetrie je Stimme (0..15). */
    _Atomic float uiVoiceHumCents[PL_HUMANIZE_MAX_VOICES];
    _Atomic float uiVoiceHumDelayMs[PL_HUMANIZE_MAX_VOICES];
    _Atomic float uiVoiceHumFormantPct[PL_HUMANIZE_MAX_VOICES];
    /* WP-99d: Voice-Dynamics-Gain (1.0 = neutral). */
    _Atomic float uiVoiceHumGain[PL_HUMANIZE_MAX_VOICES];
    /* WP-81a: Skalen-/Rollen-Telemetrie. */
    _Atomic int   uiHarmonyMask;
    _Atomic int   uiHarmonyRoot;
    _Atomic int   uiHarmonyRole[PL_MAX_VOICES];
    /* WP-81b: Akkord-Telemetrie (nur MIDI Chord). */
    _Atomic int   uiChordRootPc;
    _Atomic int   uiChordBassPc;
    _Atomic int   uiChordQuality;
    _Atomic int   uiChordHeld;
    /* WP-DPF-UI: additive X-Ray-Telemetrie (nur entspannte Atomics). */
    _Atomic float uiBbHarmRms;
    _Atomic float uiBbPercRms;
    _Atomic float uiLpcBurstGain;
    _Atomic float uiAgcGain;
    _Atomic float uiTransientEnv;
    _Atomic float uiModWheelIn;
    _Atomic float uiPitchWheelIn;
    _Atomic float uiAftertouchIn;
    _Atomic int   uiSustainIn;
    /* WP-114/WP-114b: Freeze telemetry mirrors. Waveform arrays use a
     * seqlock-like monotonic sequence plus relaxed atomic floats so the UI
     * snapshot is allocation- and lock-free and TSan-clean. */
    _Atomic int      uiFreezeState;
    _Atomic float    uiFreezeLoopSec;
    _Atomic float    uiFreezePlayPos01;
    _Atomic float    uiFreezePlayPos2;
    _Atomic float    uiFreezeNormGain;
    _Atomic float    uiFreezeXfadeEffMs;
    _Atomic float    uiFreezeCapturedF0;
    _Atomic uint32_t uiWaveSeq;
    _Atomic float    uiFreezeWaveMin[PL_FREEZE_WAVE_BINS];
    _Atomic float    uiFreezeWaveMax[PL_FREEZE_WAVE_BINS];
};

/* Tiny inline math / param-snapshot helpers (zero overhead). */
static inline int pl_inst_min(int a, int b) { return (a < b) ? a : b; }
static inline int pl_inst_max(int a, int b) { return (a > b) ? a : b; }
static inline float pl_inst_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static inline int pl_inst_clamp(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static inline float pl_inst_audio_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_AUDIO_DENORMAL_EPS)
        return 0.0f;
    return v;
}
static inline float pl_inst_pget(const PL_Instance* s, PL_ParamId id)
{
    return atomic_load_explicit(&s->param[id], memory_order_relaxed);
}
static inline void pl_inst_pset(PL_Instance* s, PL_ParamId id, float v)
{
    atomic_store_explicit(&s->param[id], v, memory_order_relaxed);
}
static inline float pl_inst_bget(const PL_Instance* s, PL_ParamId id)
{
    return s->block.value[id];
}
static inline float pl_inst_block_semitones(const PL_Instance* s)
{
    return pl_inst_bget(s, PL_PARAM_PITCH_SEMITONES);
}

/* Internal cross-TU helpers (pl_inst_* prefix). */
int  pl_inst_mode_uses_poly_engine(int src);
void pl_inst_mono_stack_clear(PL_Instance* s);
void pl_inst_clear_poly_keys(PL_Instance* s);
void pl_inst_reset_harmony_prev(PL_Instance* s);
void pl_inst_reset_ui_humanize_atomics(PL_Instance* s);

int  pl_inst_req_pending(const PL_Instance* s, PL_RequestCat cat);
void pl_inst_req_set(PL_Instance* s, PL_RequestCat cat, int a, int b);
void pl_inst_clear_mpe_input_state(PL_Instance* s);
int  pl_inst_current_fft_size(PL_Instance* s);
int  pl_inst_current_osamp(PL_Instance* s);
void pl_inst_request_engine_from_params(PL_Instance* s);
int  pl_inst_latency_from_active(const PL_Instance* s);
int  pl_inst_compute_latency(PL_Instance* s);
int pl_inst_compute_midi_delay_samples(const PL_Instance* s);

void pl_inst_sync_auto_target_from_params(PL_Instance* s);
int  pl_inst_sync_needed_for_mode(int src, int ref);
void pl_inst_sync_mode_activity_from_params(PL_Instance* s);
void pl_inst_apply_humanize_from_params(PL_Instance* s);
void pl_inst_apply_env_from_params(PL_Instance* s);
void pl_inst_apply_parameter(PL_Instance* s, PL_ParamId id, float value, int mode);
void pl_inst_apply_parameter_from_params(PL_Instance* s, PL_ParamId id, int mode);
void pl_inst_apply_all_parameters(PL_Instance* s, int mode);
void pl_inst_apply_phase_lock(PL_Instance* s, int mode);
void pl_inst_apply_formant(PL_Instance* s, int mode);
int  pl_inst_apply_requests(PL_Instance* s);
void pl_inst_store_resync_params(PL_Instance* s, const PL_ParamBlock* values);

#endif /* PL_INSTANCE_INTERNAL_H_INCLUDED */
