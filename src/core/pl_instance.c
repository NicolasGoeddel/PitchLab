/*
 * PitchLab - host-neutrales Instanz-Modul (WP-30.1)
 *
 * 1:1-Portierung der Orchestrierung aus PluginProcessor.cpp. Reihenfolge und
 * Semantik bleiben unveraendert; der JUCE-Adapter wird zum Uebersetzer.
 *
 * Reines C11. Keine Allokation/Locks/Logs in process()/begin_block()/set_param().
 */
#include "pl_instance.h"

#include "pl_poly_swap.h"
#include "pl_chord_detect.h"
#include "pl_freeze.h"
#include "pl_pitch_detect.h"
#include "pl_reference_track.h"
#include "pl_midi_out.h"
#include "pl_midi_delay.h"
#include "pl_midi_types.h"
#include "pl_bend.h"
#include "sparta_pitch_shift.h"   /* WP-45: Phase-Lock-Default */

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
    PL_MidiDelay*     midiDelay;
    PL_PitchDetector* refDetector;
    PL_ReferenceTrack* refTrack;
    PL_Bend           bend;

    int  polyKeyDown[128];
    int  polySustained[128];
    int  polySounding;
    int  polySustainDown;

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

/* ------------------------------------------------------------------ */
/*                       Kleine Helfer (C11)                          */
/* ------------------------------------------------------------------ */

static int pl_min(int a, int b) { return (a < b) ? a : b; }
static int pl_max(int a, int b) { return (a > b) ? a : b; }
static float pl_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static int pl_clamp(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* WP-34: NaN/Inf -> 0, Denormale -> 0. Legitime Signale bleiben unveraendert
 * (nur Werte unterhalb ~-400 dBFS bzw. nicht-finiter Zustand werden geflusht). */
static float pl_audio_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_AUDIO_DENORMAL_EPS)
        return 0.0f;
    return v;
}

/* (halboffener) Ganzzahl-Read eines Parameters. */
static float pget(PL_Instance* s, PL_ParamId id)
{
    return atomic_load_explicit(&s->param[id], memory_order_relaxed);
}

static void pset(PL_Instance* s, PL_ParamId id, float v)
{
    atomic_store_explicit(&s->param[id], v, memory_order_relaxed);
}

/* WP-30.2: Lesepfad im Audio-Thread - ausschliesslich der Block-Snapshot,
 * den begin_block() auf demselben Thread kopiert hat. Kein Atomik-Zugriff. */
static float bget(const PL_Instance* s, PL_ParamId id)
{
    return s->block.value[id];
}

static float block_semitones(const PL_Instance* s)
{
    return bget(s, PL_PARAM_PITCH_SEMITONES);
}

/* ------------------------------------------------------------------ */
/*        Notenstapel der Ein-Stimmen-Modi (WP-49, MIDI_MONO)         */
/* ------------------------------------------------------------------ */
/*
 * Ein-Stimmen-Spielverhalten: Der zuletzt angeschlagene noch gehaltene Ton
 * klingt. Wird ein weiterer Ton dazugedrueckt, uebernimmt er die LAUFENDE
 * Stimme (Umstimmen statt neuer Stimme); wird er losgelassen, faellt der Klang
 * auf den darunter noch gehaltenen Ton zurueck. Alles ohne neue Blende und
 * ohne erneutes Einschwingen - nur ueber die vorhandene Glide-Glaettung.
 *
 * Alle Funktionen laufen ausschliesslich im Audio-Thread und sind allokations-
 * und lockfrei (feste Feldspeicher im PL_Instance).
 */

static void mono_stack_clear(PL_Instance* s)
{
    s->monoStackCount = 0;
}

static int mono_stack_find(const PL_Instance* s, int note)
{
    int i;
    for (i = 0; i < s->monoStackCount; ++i)
        if (s->monoStack[i] == note)
            return i;
    return -1;
}

/* Note oben auf den Stapel legen. Eine bereits gehaltene Note wird zuerst
 * entfernt: nach dem erneuten Anschlag ist sie die oberste und klingt. */
static void mono_stack_push(PL_Instance* s, int note)
{
    int idx = mono_stack_find(s, note);
    if (idx >= 0) {
        int i;
        for (i = idx; i + 1 < s->monoStackCount; ++i)
            s->monoStack[i] = s->monoStack[i + 1];
        s->monoStackCount--;
    }
    if (s->monoStackCount
        < (int)(sizeof(s->monoStack) / sizeof(s->monoStack[0])))
        s->monoStack[s->monoStackCount++] = note;
}

/* Note aus dem Stapel entfernen - auch aus der Mitte. Eine nicht enthaltene
 * Note aendert nichts (Note-Off einer nicht oben liegenden Note). */
static void mono_stack_remove(PL_Instance* s, int note)
{
    const int idx = mono_stack_find(s, note);
    int i;
    if (idx < 0)
        return;
    for (i = idx; i + 1 < s->monoStackCount; ++i)
        s->monoStack[i] = s->monoStack[i + 1];
    s->monoStackCount--;
}

static int mono_stack_top(const PL_Instance* s)
{
    return (s->monoStackCount > 0) ? s->monoStack[s->monoStackCount - 1] : -1;
}

/* Bringt den Klingen-Zustand auf den obersten Stapelton:
 *   - gleiche Note klingt bereits: nichts tun (kein neues Einschwingen),
 *   - andere Note: laufende Stimme uebernehmen (kein Fade, kein Warmup),
 *   - keine Stimme aktiv (erster Ton aus der Stille): regulaerer Start mit
 *     Einblendung - das ist der Schutz gegen Knackser,
 *   - Stapel leer: klingende Note loesen (Gate zu, Stimme in den Ruhezustand).
 * Nur Audio-Thread, kein Alloc, kein Lock. */
static void mono_stack_apply(PL_Instance* s, int velocity)
{
    const int top = mono_stack_top(s);

    if (top < 0) {
        if (s->monoPolyPlayedNote >= 0 && s->polySwap != NULL)
            pl_poly_swap_note_off(s->polySwap, s->monoPolyPlayedNote);
        s->monoPolyPlayedNote = -1;
        return;
    }
    if (s->polySwap == NULL)
        return;
    if (top == s->monoPolyPlayedNote)
        return;                       /* gleiche Note: Klang unveraendert */
    if (pl_poly_swap_note_takeover_vel(s->polySwap, top, velocity) < 0) {
        /* Keine laufende Stimme (erster Ton aus der Stille, oder die Stimme
         * ist nach einer Panik bereits ausgelaufen): regulaerer Start. */
        pl_poly_swap_note_on(s->polySwap, top, velocity);
    }
    s->monoPolyPlayedNote = top;
}

/* WP-46 Schritt 3/4/5: Modi, die ueber den Poly-Motor laufen.
 *   FREE      : feste Referenznote, Gate offen, EINE wirksame Stimme.
 *   REFERENCE : gehaltene Stimme, Faktor direkt per Override (nicht ueber die
 *               Notenmathematik), Gate folgt "voiced", EINE wirksame Stimme.
 *   MIDI_MONO : "MIDI_POLY mit genau einer Stimme" - Noten laufen wie im
 *               Poly-Pfad durch den Stimmen-Pool, das Gate wird neutral aus
 *               den gehaltenen Noten abgeleitet, wirksame Grenze 1.
 *   MIDI_POLY : unveraendert (volle Stimmenzahl, neutrales Gate).
 * Damit ist kein Modus mehr auf dem Mono-Codec. */
static int mode_uses_poly_engine(int src)
{
    /* WP-46: Alle sieben Pitch-Modi laufen ueber den Poly-Motor. Der Wert
     * bleibt als benannte Funktion erhalten, damit die Aufrufstelle lesbar
     * bleibt; das Ergebnis ist seit WP-46 konstant 1. */
    (void)src;
    return 1;
}

/* WP-105: gemeinsames Leeren der Poly-Tasten-/Sustain-Spiegel. */
static void instance_clear_poly_keys(PL_Instance* s)
{
    int n;
    for (n = 0; n < 128; ++n) {
        s->polyKeyDown[n] = 0;
        s->polySustained[n] = 0;
    }
}

/* WP-114d: setzt die Harmony-Retrigger-Erkennung auf "kein Vorzustand". */
static void instance_reset_harmony_prev(PL_Instance* s)
{
    int i;
    if (s == NULL)
        return;
    s->prevHarmonyCount = 0;
    for (i = 0; i < PL_MAX_VOICES; ++i)
        s->prevHarmonyNotes[i] = -1;
}

/* WP-105: gemeinsames Rucksetzen der Humanize-UI-Atomics. */
static void instance_reset_ui_humanize_atomics(PL_Instance* s)
{
    int v;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        atomic_store_explicit(&s->uiVoiceHumCents[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumDelayMs[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumFormantPct[v], 0.0f,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiVoiceHumGain[v], 1.0f,
                              memory_order_relaxed);
    }
}

/* WP-105: Mod-Wheel/Channel-Pressure/Poly-Aftertouch an die Stimmen
 * weitergeben. Rueckgabe 1 = Event war eine dieser drei Arten. */
static int instance_forward_midi_expr(PL_Instance* s, const PL_MidiInEvent* e)
{
    if (e->type == PL_MIDIIN_MOD_WHEEL) {
        pl_poly_swap_set_mod_wheel(s->polySwap,
            (float)pl_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    if (e->type == PL_MIDIIN_CHANNEL_PRESSURE) {
        pl_poly_swap_set_channel_pressure(s->polySwap,
            (float)pl_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    if (e->type == PL_MIDIIN_POLY_AFTERTOUCH) {
        pl_poly_swap_set_poly_aftertouch(s->polySwap, e->note,
            (float)pl_clamp(e->value, 0, 127) / 127.0f);
        return 1;
    }
    return 0;
}

/* 1, solange der Wunsch einer Kategorie noch nicht uebernommen ist. */
static int req_pending(const PL_Instance* s, PL_RequestCat cat)
{
    const PL_RequestSlot* r = &s->req[cat];
    return atomic_load_explicit(&r->wishSeq, memory_order_acquire)
           != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed);
}

/* Wunsch setzen: atomar, allokationsfrei, ohne Lock. Mehrfache gleiche
 * Wuensche erzeugen KEINE neue Sequenz (kein Umbau-Churn, wenn der Audio-Pfad
 * pro Block dieselbe Kanalzahl meldet). */
static void req_set(PL_Instance* s, PL_RequestCat cat, int a, int b)
{
    PL_RequestSlot* r = &s->req[cat];
    if (atomic_load_explicit(&r->a, memory_order_relaxed) == a
        && atomic_load_explicit(&r->b, memory_order_relaxed) == b)
        return;
    atomic_store_explicit(&r->a, a, memory_order_relaxed);
    atomic_store_explicit(&r->b, b, memory_order_relaxed);
    atomic_fetch_add_explicit(&r->wishSeq, 1u, memory_order_release);
}

static int current_fft_size(PL_Instance* s)
{
    int idx = (int)(pget(s, PL_PARAM_FFT_SIZE) + 0.5f);
    idx = pl_clamp(idx, 0, 3);
    return pl_params_fft_size_from_index(idx);
}

static int current_osamp(PL_Instance* s)
{
    int idx = (int)(pget(s, PL_PARAM_OVERSAMPLING) + 0.5f);
    idx = pl_clamp(idx, 0, 1);
    return pl_params_oversampling_from_index(idx);
}

/* Engine-Wunsch (FFT-/Oversampling-Parameterindex) aus dem Parameter-Spiegel. */
static void request_engine_from_params(PL_Instance* s)
{
    req_set(s, PL_RQ_ENGINE,
            pl_clamp((int)(pget(s, PL_PARAM_FFT_SIZE) + 0.5f), 0, 3),
            pl_clamp((int)(pget(s, PL_PARAM_OVERSAMPLING) + 0.5f), 0, 1));
}

/* Latenz der AKTIVEN Konfiguration (WP-30.3, einzige Latenzquelle).
 * WP-46 Schritt 6: Es gibt nur noch den Poly-Motor; die gemeldete Latenz ist
 * ausschliesslich die der aktiven Swap-Engine. Ein nicht aufgebauter Pool
 * meldet 0 (definierter Zustand, kein Codec-Ersatzpfad). */
static int latency_from_active(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_latency(s->polySwap);
}

/* Latenz des aktiven Pfads berechnen und atomar zwischenspeichern. */
static int compute_latency(PL_Instance* s)
{
    const int latency = latency_from_active(s);
    atomic_store_explicit(&s->uiLatency, latency, memory_order_relaxed);
    return latency;
}

/* ------------------------------------------------------------------ */
/*                 Parameter-Anwendung (WP-20 Teil B)                 */
/* ------------------------------------------------------------------ */

/* WP-32b/WP-40: Die Quellkonfiguration wird NICHT aus den Settern heraus
 * aufgeloest. Im laufenden Betrieb schreibt der Audio-Thread sie einmal pro
 * Block in PL_AnalysisFrame; der Verarbeitungspfad liest sie von dort.
 * Die Modul-Setter (apply_parameter) spiegeln daher nur noch die
 * nicht-aufloesenden Ziele (Detektor, MIDI-Out, Poly-Swap). */

/* WP-97: Auto-Ziel aus der nicht automatisierbaren Detektor-Geometrie
 * (Verfahren + Profil + Pitch Min). Reine Spiegel-Operation am Swap-Layer;
 * einen Rebuild fordert der Swap nur im AUTO-Modus und nur bei echter
 * Aenderung an. Im Sidechain-Modus gilt max(Main, Sidechain), weil beide
 * Detektoren zugleich live liefern muessen. */
static void sync_auto_target_from_params(PL_Instance* s)
{
    int src, det, prof;
    float minHz, targetMs;
    if (s->polySwap == NULL)
        return;
    src   = (int)(pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
    det   = (int)(pget(s, PL_PARAM_PITCH_DETECTOR) + 0.5f);
    prof  = (int)(pget(s, PL_PARAM_DETECTION_PROFILE) + 0.5f);
    minHz = pget(s, PL_PARAM_PITCH_MIN_HZ);
    targetMs = pl_pitch_detect_nominal_sync_ms(det, prof, minHz);
    if (src == PL_SRC_REFERENCE) {
        int rDet   = (int)(pget(s, PL_PARAM_REF_PITCH_DETECTOR) + 0.5f);
        int rProf  = (int)(pget(s, PL_PARAM_REF_DETECTION_PROFILE) + 0.5f);
        float rMin = pget(s, PL_PARAM_REF_PITCH_MIN_HZ);
        float rMs  = pl_pitch_detect_nominal_sync_ms(rDet, rProf, rMin);
        if (rMs > targetMs)
            targetMs = rMs;
    }
    pl_poly_swap_set_detector_sync_auto_ms(s->polySwap, targetMs);
}

/* WP-96b: Nur Modi, die den Detektor wirklich brauchen, zahlen den Vorlauf.
 * Free sowie MIDI Mono/Poly mit Fixed Root laufen ohne Tonhoehenbezug und
 * bekommen exakt 0 ms Extra-Latenz. Sidechain/Scale/MIDI Chord/Target Note/
 * Relative haengen dagegen vom erkannten f0 ab. */
static int instance_sync_needed_for_mode(int src, int ref)
{
    if (src == PL_SRC_FREE || src == PL_SRC_FIXED_STACK)
        return 0;
    if ((src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY)
        && ref == PL_REF_FIXED_A4)
        return 0;
    return 1;
}

static void sync_mode_activity_from_params(PL_Instance* s)
{
    int src, ref;
    if (s->polySwap == NULL)
        return;
    src = (int)(pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);
    ref = (int)(pget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f);
    pl_poly_swap_set_sync_active_for_mode(
        s->polySwap, instance_sync_needed_for_mode(src, ref));
}

/* WP-82/WP-99c: Die Humanize-Parameter bilden gemeinsam den Parameterblock
 * der Humanize-Instanz. Jede Aenderung liest den vollstaendigen Satz aus dem
 * atomaren Spiegel und spiegelt ihn ueber den Swap-Layer. Kein Lock. */
static void apply_humanize_from_params(PL_Instance* s)
{
    PL_HumanizeParams hp;
    if (s->polySwap == NULL)
        return;
    hp.amount      = pl_clampf(pget(s, PL_PARAM_HUMANIZE_AMOUNT), 0.0f, 100.0f)
                     * 0.01f;
    hp.timingMs    = pl_clampf(pget(s, PL_PARAM_HUMANIZE_TIMING_MS),
                               0.0f, 30.0f);
    hp.detuneCents = pl_clampf(pget(s, PL_PARAM_HUMANIZE_DETUNE_CENTS),
                               0.0f, 30.0f);
    hp.scoop       = pl_clampf(pget(s, PL_PARAM_HUMANIZE_SCOOP), 0.0f, 100.0f)
                     * 0.01f;
    hp.dynamics    = pl_clampf(pget(s, PL_PARAM_HUMANIZE_DYNAMICS),
                               0.0f, 100.0f) * 0.01f;
    hp.formantSpreadPct = pl_clampf(pget(s, PL_PARAM_HUMANIZE_FORMANT_SPREAD),
                                    0.0f, 50.0f);
    hp.retriggerMs = pl_clampf(pget(s, PL_PARAM_HUMANIZE_RETRIGGER_MS),
                               0.0f, 200.0f);
    hp.voiceCharacterPct = pl_clampf(pget(s, PL_PARAM_VOICE_CHARACTER),
                                     0.0f, 100.0f);
    pl_poly_swap_set_humanize(s->polySwap, &hp);
}

/* WP-114: alle vier ADSR-Parameter gemeinsam an den Swap-Layer spiegeln. */
static void apply_env_from_params(PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_env_adsr(
        s->polySwap,
        pl_clampf(pget(s, PL_PARAM_ENV_ATTACK_MS), 0.0f, 2000.0f),
        pl_clampf(pget(s, PL_PARAM_ENV_DECAY_MS), 0.0f, 2000.0f),
        pl_clampf(pget(s, PL_PARAM_ENV_SUSTAIN_PCT), 0.0f, 100.0f),
        pl_clampf(pget(s, PL_PARAM_ENV_RELEASE_MS), 20.0f, 4000.0f));
}

static void apply_parameter(PL_Instance* s, PL_ParamId id, float value, int mode)
{
    const int live = (mode == PL_MODE_LIVE);

    switch (id) {
    case PL_PARAM_PITCH_SEMITONES:
        /* WP-46 Schritt 6: Der Halbton-Offset geht ausschliesslich an den
         * Poly-Motor; der frueher gespiegelte Codec-Zielwert ist entfallen. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_offset_semitones(s->polySwap, value);
        break;

    case PL_PARAM_FFT_SIZE:
    case PL_PARAM_OVERSAMPLING:
        /* WP-33: NUR Wunsch. Der Poly-Reconfigure wird ausschliesslich in
         * service() angewendet; der Panik-Wunsch bleibt hier, weil er kein
         * Umbau ist. */
        request_engine_from_params(s);
        if (live && s->midiOut != NULL)
            pl_midi_out_request_panic(s->midiOut);
        break;

    case PL_PARAM_A4:
        if (s->detector != NULL)    pl_pitch_detect_setA4(s->detector, value);
        if (s->refDetector != NULL) pl_pitch_detect_setA4(s->refDetector, value);
        if (s->midiOut != NULL)     pl_midi_out_setA4(s->midiOut, value);
        /* WP-32b: Resolver-a4 kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL)    pl_poly_swap_set_a4(s->polySwap, value);
        break;

    case PL_PARAM_FIXED_REFERENCE_NOTE:
        /* WP-32b: Resolver-Referenznote kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_fixed_reference_note(s->polySwap,
                                                  (int)(value + 0.5f));
        break;

    case PL_PARAM_CONFIDENCE_GATE:
        if (s->detector != NULL)
            pl_pitch_detect_setConfidenceGate(s->detector, value);
        if (s->refDetector != NULL)
            pl_pitch_detect_setConfidenceGate(s->refDetector, value);
        if (s->midiOut != NULL)
            pl_midi_out_setGate(s->midiOut, value);
        break;

    case PL_PARAM_PITCH_THRESHOLD:
        if (s->detector != NULL)    pl_pitch_detect_setThreshold(s->detector, value);
        if (s->refDetector != NULL) pl_pitch_detect_setThreshold(s->refDetector, value);
        break;

    case PL_PARAM_MIDI_OUT_ENABLED:
        /* Wird direkt im Audio-Thread aus dem Parameter gelesen (process);
         * es gibt keinen zu spiegelnden Zielwert. */
        break;

    case PL_PARAM_BEND_RANGE:
    {
        const int range = (int)(value + 0.5f);
        if (s->midiOut != NULL)  pl_midi_out_setBendRange(s->midiOut, range);
        break;
    }

    case PL_PARAM_PITCH_SOURCE:
    {
        const int src = (int)(value + 0.5f);
        /* WP-32b: Der Resolver-Modus kommt blocklokal aus dem Snapshot. */
        atomic_store_explicit(&s->refSnapPending,
                              src == PL_SRC_REFERENCE ? 1 : 0,
                              memory_order_relaxed);
        /* WP-33: Modus-/Poly-Aktivierung nur als Wunsch; angewendet in
         * service() (set_enabled + Latch des aktiven Modus). */
        pl_instance_request_mode(s, src);
        /* WP-96b: Free/Fixed Root schalten den Vorlauf automatisch ab.
         * WP-97: Beim Wechsel in/aus Sidechain aendert sich das Auto-Ziel
         * (max(Main, Sidechain)) - neu berechnen. */
        sync_mode_activity_from_params(s);
        sync_auto_target_from_params(s);
        if (live && s->midiOut != NULL)
            pl_midi_out_request_panic(s->midiOut);
        break;
    }

    case PL_PARAM_PITCH_REFERENCE:
    {
        const int ref = (int)(value + 0.5f);
        /* WP-32b: Resolver-Referenz kommt blocklokal aus dem Snapshot. */
        if (s->polySwap != NULL) pl_poly_swap_set_reference(s->polySwap, ref);
        /* WP-96b: Fixed Root bei MIDI Mono/Poly schaltet den Vorlauf ab. */
        sync_mode_activity_from_params(s);
        break;
    }

    case PL_PARAM_GLIDE_MS:
        if (s->polySwap != NULL) pl_poly_swap_set_glide_ms(s->polySwap, value);
        break;

    /* WP-92: Wet-Bus Choir Tone (dB) und Portamento-Art. Beides sind reine
     * Spiegel an den Swap-Layer; die Glaettung/Anwendung laeuft im DSP. */
    case PL_PARAM_CHOIR_BASS_DB:
        if (s->polySwap != NULL)
            pl_poly_swap_set_choir_bass_db(s->polySwap, value);
        break;

    case PL_PARAM_CHOIR_AIR_DB:
        if (s->polySwap != NULL)
            pl_poly_swap_set_choir_air_db(s->polySwap, value);
        break;

    case PL_PARAM_PORTAMENTO_MODE:
        /* WP-100c: floorf, NICHT truncate: PL_PORTAMENTO_OFF ist -1, und
         * (int)(-1.0f + 0.5f) wuerde zu 0 (Overlap) abgeschnitten. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_portamento_mode(s->polySwap,
                                             (int)floorf(value + 0.5f));
        break;

    case PL_PARAM_MAX_VOICES:
        /* WP-33: Wunsch; angewendet ausschliesslich in service(). */
        pl_instance_request_max_voices(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_VOICE_MIX:
        if (s->polySwap != NULL)
            pl_poly_swap_set_mix_mode(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_DRY_WET:
        /* Einziger Mischer ist die PL_Mix-Instanz der Poly-Engine. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_dry_wet(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_SPREAD:
        if (s->polySwap != NULL)
            pl_poly_swap_set_spread(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_VELOCITY_FLOOR:
        if (s->midiOut != NULL)
            pl_midi_out_setVelocityFloorDb(s->midiOut, value);
        break;

    case PL_PARAM_VELOCITY_CEILING:
        if (s->midiOut != NULL)
            pl_midi_out_setVelocityCeilingDb(s->midiOut, value);
        break;

    case PL_PARAM_ENGINE_MOTOR:
        /* WP-48b: Der Motorwechsel ist ein Swap-Reconfigure. Wie bei FFT/
         * Oversampling ist das hier nur der Wunsch; gebaut und ueberblendet
         * wird ausschliesslich in service() (Control-Thread). */
        pl_instance_set_motor(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_SHIFT:
        /* WP-62: Direkt gespiegelt (atomar) - die LPC-Kette liest den Wert
         * selbst, es gibt nichts neu zu bauen. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_shift(s->polySwap,
                                           (double)value * 0.01);
        break;

    case PL_PARAM_FORMANT_MIX:
        /* WP-70a: Praegestaerke der Formant-Stufe, ebenfalls direkt. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_mix(s->polySwap,
                                         (double)value * 0.01);
        break;

    case PL_PARAM_PITCH_MIN_HZ:
        /* WP-62-Rest: Detektor-Suchbereich, direkt (atomar).
         * WP-97: wirkt NUR auf Input 1 (Main); Input 2 hat eigene Parameter. */
        if (s->detector != NULL)
            pl_pitch_detect_setMinHz(s->detector, value);
        /* WP-96b: Pitch Min ist Teil der Fenstergeometrie -> Auto-Ziel neu. */
        sync_auto_target_from_params(s);
        break;

    case PL_PARAM_PITCH_MAX_HZ:
        if (s->detector != NULL)
            pl_pitch_detect_setMaxHz(s->detector, value);
        break;

    case PL_PARAM_LPC_ORDER:
        /* WP-62-Rest: LPC-Ordnung; nur Schleifengrenzen, keine Allokation. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_lpc_order(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_TRACKING_RESPONSIVENESS:
        /* WP-62-Rest: Zeitverhalten der F0-Nachfuehrung, direkt (atomar). */
        if (s->detector != NULL)
            pl_pitch_detect_setResponsiveness(s->detector, value);
        if (s->refDetector != NULL)
            pl_pitch_detect_setResponsiveness(s->refDetector, value);
        break;

    case PL_PARAM_FORMANT_MODE:
        /* WP-61: Betriebsart der Formant-Stufe. Wie Phase-Lock nur ein
         * Wunsch; angewendet wird er im Control-Thread (apply_requests).
         * Die Umschaltblende im Poly-/PSOLA-Pfad bleibt unveraendert. */
        pl_instance_set_formant_mode(s, (int)(value + 0.5f));
        break;

    case PL_PARAM_PSYNC_WINDOW_MS:
        /* Pitch-synchrone FFT: Fensterobergrenze. Aendert FFT/Latenz, daher
         * ein Reconfigure-Wunsch (angewendet im Control-Thread). */
        if (s->polySwap != NULL)
            pl_poly_swap_set_psync_window_ms(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_PITCH_WHEEL_RANGE:
        pl_bend_set_range(&s->bend, (int)(value + 0.5f));
        break;

    case PL_PARAM_VELOCITY_DEPTH:
        if (s->polySwap != NULL)
            pl_poly_swap_set_velocity_depth(s->polySwap, value * 0.01f);
        break;

    case PL_PARAM_MOD_DEPTH_CENTS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_mod_depth_cents(s->polySwap, value);
        break;

    case PL_PARAM_AFTERTOUCH_MODE:
        if (s->polySwap != NULL)
            pl_poly_swap_set_aftertouch_mode(s->polySwap, (int)(value + 0.5f));
        break;

    case PL_PARAM_MULTIRES_SHORT_FFT:
        /* Paket F.1c: Hochband-FFT-Wahl. Aendert Multi-Res-Aufbau bei aktivem
         * Multi-Res-Motor als Hintergrund-Rebuild via Poly-Swap. */
        if (s->polySwap != NULL)
            pl_poly_swap_set_multires_short_fft(s->polySwap,
                                                (int)(value + 0.5f));
        break;

    case PL_PARAM_MULTIRES_SPLIT_HZ:
        if (s->polySwap != NULL)
            pl_poly_swap_set_multires_split_hz(s->polySwap, value);
        break;

    case PL_PARAM_BEATBOX_BYPASS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_beatbox_bypass(s->polySwap,
                                            (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_MODEL:
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_model(s->polySwap,
                                           (int)(value + 0.5f));
        break;

    case PL_PARAM_FORMANT_LOOKAHEAD:
        /* WP-111: Latenzaenderung -> Poly-Swap-Rebuild (klickfrei). */
        if (s->polySwap != NULL)
            pl_poly_swap_set_formant_lookahead(s->polySwap,
                                               (value >= 0.5f) ? 1 : 0);
        break;

    /* WP-118: Pitch Snap/Pull wirken auch in MIDI Mono/Poly (Target Note);
     * Spiegel fuer die Poly-Engine setzen, blocklokal bleibt der Snapshot. */
    case PL_PARAM_HARMONY_TRACK:
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_snap(s->polySwap, value);
        break;
    case PL_PARAM_HARMONY_PULL_SEC:
        if (s->polySwap != NULL)
            pl_poly_swap_set_pitch_pull(s->polySwap, value);
        break;

    /* WP-81a: Harmony-Parameter werden blocklokal aus dem Snapshot gelesen
     * (kein Modulzustand, kein Reconfigure). Der Setter spiegelt nur. */
    case PL_PARAM_HARMONY_KEY:
    case PL_PARAM_HARMONY_SCALE:
    case PL_PARAM_HARMONY_VOICING:
    case PL_PARAM_HARMONY_CHORD_HOLD:
    case PL_PARAM_HARMONY_AVOID_LEAD:
    case PL_PARAM_HARMONY_MOTION:
    case PL_PARAM_HARMONY_SLOT_1:
    case PL_PARAM_HARMONY_SLOT_2:
    case PL_PARAM_HARMONY_SLOT_3:
    case PL_PARAM_HARMONY_SLOT_4:
    case PL_PARAM_HARMONY_SLOT_5:
    case PL_PARAM_HARMONY_SLOT_6:
    case PL_PARAM_HARMONY_SLOT_7:
    case PL_PARAM_HARMONY_SLOT_8:
    case PL_PARAM_HARMONY_SLOT_9:
    case PL_PARAM_HARMONY_SLOT_10:
    case PL_PARAM_HARMONY_SLOT_11:
    case PL_PARAM_HARMONY_SLOT_12:
    case PL_PARAM_HARMONY_SLOT_13:
    case PL_PARAM_HARMONY_SLOT_14:
    case PL_PARAM_HARMONY_SLOT_15:
    case PL_PARAM_HARMONY_SLOT_16:
    /* WP-100: Voice Unison wird ebenfalls blocklokal aus dem Snapshot
     * gelesen (kein Modulzustand, kein Reconfigure). */
    case PL_PARAM_VOICE_UNISON:
    /* WP-99: Die Fixed-Stack-Slots und der Fill-Schalter werden ebenfalls
     * blocklokal aus dem Snapshot gelesen (kein Modulzustand, kein
     * Reconfigure; nur die Audio-Thread-Stimmenaufloesung nutzt sie). */
    case PL_PARAM_STACK_SLOT_1:
    case PL_PARAM_STACK_SLOT_2:
    case PL_PARAM_STACK_SLOT_3:
    case PL_PARAM_STACK_SLOT_4:
    case PL_PARAM_STACK_SLOT_5:
    case PL_PARAM_STACK_SLOT_6:
    case PL_PARAM_STACK_SLOT_7:
    case PL_PARAM_STACK_SLOT_8:
    case PL_PARAM_STACK_FILL:
        break;

    /* WP-82/WP-99c: Voice-Humanizing (LIVE und RESYNC identisch; nur
     * Spiegel). */
    case PL_PARAM_HUMANIZE_AMOUNT:
    case PL_PARAM_HUMANIZE_TIMING_MS:
    case PL_PARAM_HUMANIZE_DETUNE_CENTS:
    case PL_PARAM_HUMANIZE_SCOOP:
    case PL_PARAM_HUMANIZE_DYNAMICS:
    case PL_PARAM_HUMANIZE_FORMANT_SPREAD:
    case PL_PARAM_HUMANIZE_RETRIGGER_MS:
    /* WP-110b: Voice Character laeuft jetzt ueber denselben Humanizer-Pfad
     * (Humanize Amount * Voice Character), wie Formant Spread. */
    case PL_PARAM_VOICE_CHARACTER:
        apply_humanize_from_params(s);
        break;

    /* WP-114b: Audio Freeze & ADSR. Freeze-Konfiguration wird blocklokal im
     * process()-Pfad aus dem Snapshot angewandt; ADSR wird zusaetzlich live
     * an den Swap-Layer gespiegelt (kein Rebuild, 0 ms Latenz). */
    case PL_PARAM_FREEZE_ACTIVE:
    case PL_PARAM_FREEZE_MODE:
    case PL_PARAM_FREEZE_PITCH_FOLLOW:
    case PL_PARAM_FREEZE_XFADE_PCT:
    case PL_PARAM_FREEZE_AUTO_LEVEL:
    case PL_PARAM_SUSTAIN_MODE:
    case PL_PARAM_FREEZE_MIDI_CC:
        break;
    case PL_PARAM_ENV_ATTACK_MS:
    case PL_PARAM_ENV_DECAY_MS:
    case PL_PARAM_ENV_SUSTAIN_PCT:
    case PL_PARAM_ENV_RELEASE_MS:
        apply_env_from_params(s);
        break;

    /* WP-95: Quellprofil und Eingangs-Pegelgate direkt am Detektor
     * (atomare Setter; kein Reconfigure, kein zusaetzlicher Zustand).
     * WP-97: wirken NUR auf Input 1 (Main). Input 2 hat eigene REF_*-Parameter. */
    case PL_PARAM_DETECTION_PROFILE:
        if (s->detector != NULL)
            pl_pitch_detect_setProfile(s->detector, (int)(value + 0.5f));
        /* WP-96b: Profil ist Teil der Fenstergeometrie -> Auto-Ziel neu. */
        sync_auto_target_from_params(s);
        break;

    case PL_PARAM_LEVEL_GATE_DB:
        if (s->detector != NULL)
            pl_pitch_detect_setRmsGateDb(s->detector, value);
        break;

    /* WP-97: Input 1 (Main) Detektor-Verfahren. */
    case PL_PARAM_PITCH_DETECTOR:
        if (s->detector != NULL)
            pl_pitch_detect_setDetector(s->detector, (int)(value + 0.5f));
        sync_auto_target_from_params(s);
        break;

    /* WP-97: getrennte Input-2-(Sidechain-)Konfiguration. */
    case PL_PARAM_REF_PITCH_DETECTOR:
        if (s->refDetector != NULL)
            pl_pitch_detect_setDetector(s->refDetector, (int)(value + 0.5f));
        sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_DETECTION_PROFILE:
        if (s->refDetector != NULL)
            pl_pitch_detect_setProfile(s->refDetector, (int)(value + 0.5f));
        sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_PITCH_MIN_HZ:
        if (s->refDetector != NULL)
            pl_pitch_detect_setMinHz(s->refDetector, value);
        sync_auto_target_from_params(s);
        break;

    case PL_PARAM_REF_PITCH_MAX_HZ:
        if (s->refDetector != NULL)
            pl_pitch_detect_setMaxHz(s->refDetector, value);
        break;

    case PL_PARAM_REF_LEVEL_GATE_DB:
        if (s->refDetector != NULL)
            pl_pitch_detect_setRmsGateDb(s->refDetector, value);
        break;

    /* WP-96: Detector Sync ist ein Reconfigure-Wunsch (Latenz!), Wet Attack
     * Swell ein live-atomarer Spiegel. Beide laufen ueber den Poly-Swap.
     * WP-96b: Die Betriebsart entscheidet, welches Ziel ueberhaupt wirkt. */
    case PL_PARAM_DETECTOR_SYNC_MODE:
        if (s->polySwap != NULL)
            pl_poly_swap_set_detector_sync_mode(s->polySwap,
                                                (int)(value + 0.5f));
        break;

    case PL_PARAM_DETECTOR_SYNC_MS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_detector_sync_ms(s->polySwap, value);
        break;

    case PL_PARAM_WET_ATTACK_SWELL_MS:
        if (s->polySwap != NULL)
            pl_poly_swap_set_wet_attack_swell_ms(s->polySwap, value);
        break;

    case PL_PARAM_COUNT:
        break;
    }
}

static void apply_parameter_from_params(PL_Instance* s, PL_ParamId id, int mode)
{
    apply_parameter(s, id, pget(s, id), mode);
}

static void apply_all_parameters(PL_Instance* s, int mode)
{
    int i;
    const int count = pl_params_count();
    for (i = 0; i < count; ++i)
        apply_parameter_from_params(s, (PL_ParamId)i, mode);
}

/* ------------------------------------------------------------------ */
/*        Anforderungen anwenden (NUR Control-Thread, WP-33)          */
/* ------------------------------------------------------------------ */

/* WP-45 / Paket E.3: Phase-Lock-Modus auf den Poly-Motor anwenden.
 * Reines Flag (keine Allokation, kein Umbau); Poly-Swap haelt einen Spiegel,
 * den spaeter gebaute Engines erben. Nur Control-Thread.
 * `mode`: 0 = Aus, 1 = Phase-Lock, 2 = Gebiet. */
static void apply_phase_lock(PL_Instance* s, int mode)
{
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;

    if (s->polySwap != NULL)
        pl_poly_swap_set_phase_lock_mode(s->polySwap, mode);
}

/* WP-60: Formant-Betriebsart auf den Poly-Motor anwenden. Reines Flag
 * (keine Allokation, kein Umbau); Poly-Swap haelt einen Spiegel, den spaeter
 * gebaute Engines erben. Nur Control-Thread.
 * `mode`: 0 = Ignore, 1 = Preserve, 2 = Remove. */
static void apply_formant(PL_Instance* s, int mode)
{
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;

    if (s->polySwap != NULL)
        pl_poly_swap_set_formant_mode(s->polySwap, mode);
}

/* Wendet je Kategorie HOECHSTENS einen Wunsch an - und zwar den zuletzt
 * gesetzten ("letzter gewinnt"). Aufrufer: pl_instance_service(), prepare()
 * und resync(); alle laufen auf dem Control-Thread. Hier wird gebaut/umgebaut;
 * der Audio-Thread ruft diese Funktion NIE auf.
 * Rueckgabe: Anzahl tatsaechlich angewendeter Kategorien (0..PL_RQ_COUNT). */
static int apply_requests(PL_Instance* s)
{
    int applied = 0;

    /* 1. ENGINE (FFT/Oversampling): reiner Wunsch an die Swap-Engine; gebaut
     *    wird budgetiert in service()/collect_garbage. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_ENGINE];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int fftIdx =
                pl_clamp(atomic_load_explicit(&r->a, memory_order_relaxed), 0, 3);
            const int osIdx =
                pl_clamp(atomic_load_explicit(&r->b, memory_order_relaxed), 0, 1);
            if (s->polySwap != NULL) {
                pl_poly_swap_reconfigure(s->polySwap,
                    pl_params_fft_size_from_index(fftIdx),
                    pl_params_oversampling_from_index(osIdx));
            }
            atomic_store_explicit(&r->activeA, fftIdx, memory_order_relaxed);
            atomic_store_explicit(&r->activeB, osIdx, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 2. CHANNELS: im Poly-Pfad bleibt ein Kanalwunsch latent. Die
     *    Swap-Engine laeuft mit der Aufbau-Kanalzahl; der Wunsch wird nur als
     *    aktiv verbucht (Diagnose/Stats), es wird nichts umgebaut. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_CHANNELS];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int ch =
                pl_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         1, PL_INSTANCE_MAX_CHANNELS);
            atomic_store_explicit(&r->activeA, ch, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 3. MAX_VOICES */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MAX_VOICES];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mv =
                pl_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         1, PL_MAX_VOICES);
            if (s->polySwap != NULL)
                pl_poly_swap_set_max_voices(s->polySwap, mv);
            atomic_store_explicit(&r->activeA, mv, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 4. MODE: Poly-Aktivierung. Der AKTIVE Modus wird genau hier gesetzt und
     *    ist die Grundlage der Latenz-Hoheit (active_is_poly).
     *    WP-46 Schritt 3/4/5: FREE, REFERENCE und MIDI_MONO nutzen den
     *    Poly-Motor mit EINER wirksamen Stimme. FREE erzwingt das Gate offen
     *    (Dauer-Haltenote), REFERENCE laesst es "voiced" folgen, MIDI_MONO
     *    bleibt neutral (Gate aus den gehaltenen Noten). MIDI_POLY bleibt
     *    unveraendert (neutral, volle Stimmenzahl).
     *    WP-46 Schritt 6: Die Gate-Entscheidung faellt AUSSCHLIESSLICH hier
     *    (einziger Gate-Wunsch im Produktivpfad); einen zweiten Gate-Ort im
     *    Audio-Pfad gibt es nicht mehr. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MODE];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int src =
                pl_clamp(atomic_load_explicit(&r->a, memory_order_relaxed),
                         PL_SRC_FREE, PL_SRC_FIXED_STACK);
            if (s->polySwap != NULL) {
                pl_poly_swap_set_enabled(s->polySwap,
                                         mode_uses_poly_engine(src));
                if (src == PL_SRC_FREE) {
                    /* Gate offen; genau eine wirksame Stimme (Haltenote). */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FORCE_OPEN);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
                } else if (src == PL_SRC_REFERENCE) {
                    /* WP-46 Schritt 5: Gate folgt dem tonalen Eingang
                     * (voiced), eine wirksame Stimme (Dauer-Haltenote). Der
                     * Referenzfaktor kommt blockweise als Override. */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FROM_VOICED);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
                } else if (src == PL_SRC_MIDI_MONO) {
                    /* WP-46 Schritt 4: "MIDI_POLY mit genau einer Stimme".
                     * Gate neutral (aus den gehaltenen Noten, wie im
                     * Poly-Pfad), harte Obergrenze 1 - kein Motortausch
                     * zwischen MIDI_MONO und MIDI_POLY, nur die Grenze
                     * unterscheidet sich. WP-100: mit Voice Unison aktiv
                     * entfaellt die Ein-Stimmen-Grenze (maxVoices gilt). */
                    const int uMode = pl_clamp(
                        (int)(pget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
                        PL_UNISON_OFF, PL_UNISON_MAX);
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_NEUTRAL);
                    pl_poly_swap_set_voice_ceiling(s->polySwap,
                                                   (uMode == PL_UNISON_OFF)
                                                       ? 1 : 0);
                } else if (src == PL_SRC_HARMONY_SCALE
                           || src == PL_SRC_HARMONY_CHORD
                           || src == PL_SRC_FIXED_STACK) {
                    /* WP-81a/WP-81b/WP-99: audio-getrieben wie FREE; das
                     * Wet-Gate bleibt offen, die Stimmenzahl folgt dem
                     * Snapshot (Fixed Stack: Max Voices 1..16). */
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_FORCE_OPEN);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
                } else {
                    pl_poly_swap_set_gate_override(s->polySwap,
                                                   PL_POLY_GATE_NEUTRAL);
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
                }
                /* Beim Verlassen von REFERENCE darf kein gueltiger Override
                 * stehen bleiben (sonst wuerde der naechste Modus die
                 * Notenmathematik umgehen). REFERENCE setzt ihn im ersten
                 * Audioblock selbst wieder. */
                if (src != PL_SRC_REFERENCE) {
                    int v;
                    for (v = 0; v < PL_MAX_VOICES; ++v)
                        pl_poly_swap_set_voice_factor_override(s->polySwap, v,
                                                               1.0f, 0);
                }
            }
            atomic_store_explicit(&r->activeA, src, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 5. PHASE_LOCK (WP-45, experimentell): kein Umbau, nur ein Modus auf
     *    den Poly-Swap, damit der Schalter in allen Modi wirkt. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_PHASE_LOCK];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mode = pl_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
            apply_phase_lock(s, mode);
            atomic_store_explicit(&r->activeA, mode, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 6b. MOTOR (WP-48b, experimentell): waehlbarer Stimmen-Motor. Der Wechsel
     *     ist ein Reconfigure-Wunsch; der Swap baut/primt/tauscht klickfrei und
     *     meldet danach die Latenz des aktiven Motors. */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_MOTOR];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int motor = pl_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                0, PL_VOICE_MOTOR_MULTIRES);
            if (s->polySwap != NULL)
                pl_poly_swap_set_motor(s->polySwap, motor);
            atomic_store_explicit(&r->activeA, motor, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    /* 6. FORMANT (WP-60, experimentell): kein Umbau, nur ein Modus auf den
     *    Poly-Swap (gleiches Muster wie PHASE_LOCK). */
    {
        PL_RequestSlot* r = &s->req[PL_RQ_FORMANT];
        const unsigned seq =
            atomic_load_explicit(&r->wishSeq, memory_order_acquire);
        if (seq != atomic_load_explicit(&r->appliedSeq, memory_order_relaxed)) {
            const int mode = pl_clamp(
                atomic_load_explicit(&r->a, memory_order_relaxed),
                SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
                SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
            apply_formant(s, mode);
            atomic_store_explicit(&r->activeA, mode, memory_order_relaxed);
            atomic_store_explicit(&r->appliedSeq, seq, memory_order_relaxed);
            atomic_fetch_add_explicit(&r->applies, 1u, memory_order_relaxed);
            applied++;
        }
    }

    return applied;
}

/* ------------------------------------------------------------------ */
/*                              Lifecycle                             */
/* ------------------------------------------------------------------ */

PL_Instance* pl_instance_create(void)
{
    PL_Instance* s = (PL_Instance*)calloc(1, sizeof(PL_Instance));
    int i;
    if (s == NULL)
        return NULL;

    atomic_init(&s->prepared, 0);
    atomic_init(&s->polyPrepared, 0);
    atomic_init(&s->resyncSeq, 0u);
    s->seenResyncSeq = 0u;

    s->detector    = pl_pitch_detect_create();
    s->refDetector = pl_pitch_detect_create();
    s->refTrack    = pl_reference_track_create();
    s->midiOut     = pl_midi_out_create();
    s->midiDelay   = pl_midi_delay_create(2048);
    s->polySwap    = pl_poly_swap_create();
    s->freeze      = pl_freeze_create();
    atomic_init(&s->freezeUiHold, 0);
    atomic_init(&s->freezeUiClear, 0);
    s->prevSustainMode = 0;
    s->freezePedalDown = 0;
    s->freezeCcDown = 0;
    s->freezeCcTracked = 0;
    s->freezeHoldAnyPrev = 0;
    s->prevFreezeState = PL_FREEZE_STATE_LIVE;
    s->freezeCapturedF0 = 0.0f;
    s->freezeLiveLastF0 = 0.0f;
    s->freezeLastDetF0 = 0.0f;
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
    s->freezeFollowDetSent = 0;

    pl_bend_init(&s->bend, 48000.0);

    atomic_init(&s->refSnapPending, 0);

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        const float v = (d != NULL) ? (float)d->def : 0.0f;
        atomic_init(&s->param[i], v);
        s->block.value[i] = v;
    }
    s->block.generation = 0;

    atomic_init(&s->uiSeq, 0u);
    atomic_init(&s->uiF0, 0.0f);
    atomic_init(&s->uiConfidence, 0.0f);
    atomic_init(&s->uiCents, 0.0f);
    atomic_init(&s->uiEffectiveFactor, 1.0f);
    atomic_init(&s->uiDetectedNote, -1);
    atomic_init(&s->uiVoiced, 0);
    atomic_init(&s->uiMidiNote, -1);
    atomic_init(&s->uiBend14, 8192);
    atomic_init(&s->uiLatency, 0);
    atomic_init(&s->uiPlayedNote, -1);
    atomic_init(&s->uiRefF0, 0.0f);
    atomic_init(&s->uiRefCents, 0.0f);
    atomic_init(&s->uiRefNote, -1);
    atomic_init(&s->uiRefActive, 0);
    atomic_init(&s->uiRefVoiced, 0);
    atomic_init(&s->uiRefValid, 0);
    atomic_init(&s->uiRefEver, 0);
    atomic_init(&s->uiActiveVoices, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        atomic_init(&s->uiVoiceNote[i], -1);
        atomic_init(&s->uiVoiceState[i], PL_VOICE_IDLE);
        atomic_init(&s->uiVoiceFactor[i], 0.0f);
    }
    instance_reset_ui_humanize_atomics(s);
    atomic_init(&s->uiHarmonyMask, 0);
    atomic_init(&s->uiHarmonyRoot, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i)
        atomic_init(&s->uiHarmonyRole[i], PL_HROLE_NONE);
    pl_harmony_init(&s->harmonyState);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    pl_chord_detect_init(&s->chordDetect);
    s->harmonyChordActive = 0;
    instance_reset_harmony_prev(s);
    s->prevFixedStack = 0;
    s->prevHarmonyGlideActive = 0;
    s->prevPolyMidiActive = 0;
    atomic_init(&s->panicClearsChord, 0);
    atomic_init(&s->uiChordRootPc, -1);
    atomic_init(&s->uiChordBassPc, -1);
    atomic_init(&s->uiChordQuality, PL_CHORD_NONE);
    atomic_init(&s->uiChordHeld, 0);
    atomic_init(&s->uiBbHarmRms, 0.0f);
    atomic_init(&s->uiBbPercRms, 0.0f);
    atomic_init(&s->uiLpcBurstGain, 1.0f);
    atomic_init(&s->uiAgcGain, 1.0f);
    atomic_init(&s->uiTransientEnv, 0.0f);
    atomic_init(&s->uiModWheelIn, 0.0f);
    atomic_init(&s->uiPitchWheelIn, 0.0f);
    atomic_init(&s->uiAftertouchIn, 0.0f);
    atomic_init(&s->uiSustainIn, 0);
    atomic_init(&s->uiFreezeState, PL_FREEZE_STATE_LIVE);
    atomic_init(&s->uiFreezeLoopSec, 0.0f);
    atomic_init(&s->uiFreezePlayPos01, 0.0f);
    atomic_init(&s->uiFreezePlayPos2, -1.0f);
    atomic_init(&s->uiFreezeNormGain, 1.0f);
    atomic_init(&s->uiFreezeXfadeEffMs, 0.0f);
    atomic_init(&s->uiFreezeCapturedF0, 0.0f);
    atomic_init(&s->uiWaveSeq, 0u);
    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        atomic_init(&s->uiFreezeWaveMin[i], 0.0f);
        atomic_init(&s->uiFreezeWaveMax[i], 0.0f);
    }

    /* WP-33: Reconfig-Anforderungen. Startzustand: kein Wunsch offen,
     * aktiver Modus = FREE (Deskriptor-Default von pitchSource). */
    for (i = 0; i < (int)PL_RQ_COUNT; ++i) {
        /* -1 = noch kein gueltiger Wunsch. Wichtig fuer die Dedup-Logik in
         * req_set(): der erste Wunsch (auch 0/0, z. B. FFT 1024 + Osamp 4)
         * muss eine Sequenz erzeugen, sonst wuerde er nie angewendet. */
        atomic_init(&s->req[i].a, -1);
        atomic_init(&s->req[i].b, -1);
        atomic_init(&s->req[i].wishSeq, 0u);
        atomic_init(&s->req[i].appliedSeq, 0u);
        atomic_init(&s->req[i].activeA, 0);
        atomic_init(&s->req[i].activeB, 0);
        atomic_init(&s->req[i].applies, 0u);
    }
    atomic_init(&s->req[PL_RQ_MODE].activeA, PL_SRC_FREE);
    /* WP-45: Phase-Lock-Schalter startet auf dem Engine-Default (AN) und ist
     * damit sofort "aktiv" (kein Scheinwunsch beim Aufbau). */
    atomic_init(&s->req[PL_RQ_PHASE_LOCK].a,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    atomic_init(&s->req[PL_RQ_PHASE_LOCK].activeA,
                SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    /* WP-60: Formant-Schalter startet auf dem Engine-Default (Ignore). */
    atomic_init(&s->req[PL_RQ_FORMANT].a,
                SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    atomic_init(&s->req[PL_RQ_FORMANT].activeA,
                SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    atomic_init(&s->serviceRuns, 0u);

    for (i = 0; i < (int)PL_EVENT_COUNT; ++i)
        atomic_init(&s->dropped[i], 0ull);

    s->routeDet2Prev = 0;
    s->routeReftPrev = 0;
    atomic_init(&s->det2Runs, 0ull);
    atomic_init(&s->reftRuns, 0ull);
    s->monoPolyPlayedNote = -1;

    return s;
}

void pl_instance_destroy(PL_Instance** inst)
{
    PL_Instance* s;
    if (inst == NULL || *inst == NULL)
        return;
    s = *inst;

    pl_pitch_detect_destroy(&s->detector);
    pl_pitch_detect_destroy(&s->refDetector);
    pl_reference_track_destroy(&s->refTrack);
    pl_midi_out_destroy(&s->midiOut);
    pl_midi_delay_destroy(&s->midiDelay);
    if (s->polySwap != NULL)
        pl_poly_swap_destroy(&s->polySwap);
    if (s->freeze != NULL)
        pl_freeze_destroy(&s->freeze);

    free(s->monoScratch);
    free(s->refScratch);
    free(s->freezeScratch);
    free(s->liveDryScratch);
    free(s);

    *inst = NULL;
}

/* Scratch-Puffer vorallokieren (nur prepare). */
static int ensure_scratch(float** buf, int* cap, int n)
{
    if (*cap >= n)
        return 0;
    {
        float* p = (float*)realloc(*buf, (size_t)n * sizeof(float));
        if (p == NULL)
            return -1;
        memset(p, 0, (size_t)n * sizeof(float));
        *buf = p;
        *cap = n;
    }
    return 0;
}

/* Initialen Block (oder Deskriptor-Defaults) in die Bruecke spiegeln. Nur in
 * prepare() (kein Audio laeuft) darf s->block initialisiert werden. */
static void store_initial_prepare(PL_Instance* s, const PL_ParamBlock* initial)
{
    int i;
    if (initial != NULL) {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            pset(s, (PL_ParamId)i, initial->value[i]);
            s->block.value[i] = initial->value[i];
        }
        s->block.generation = initial->generation;
    } else {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            const float v = (d != NULL) ? (float)d->def : 0.0f;
            pset(s, (PL_ParamId)i, v);
            s->block.value[i] = v;
        }
    }
}

/* Resync/State-Load: schreibt AUSSCHLIESSLICH die atomaren param[]-Spiegel
 * und erhoeht resyncSeq (Release). s->block bleibt Audio-Thread-Eigentum. */
static void store_resync_params(PL_Instance* s, const PL_ParamBlock* values)
{
    int i;
    if (values != NULL) {
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            pset(s, (PL_ParamId)i, values->value[i]);
    } else {
        for (i = 0; i < PL_PARAM_COUNT; ++i) {
            const PL_ParamDesc* d = pl_params_at(i);
            const float v = (d != NULL) ? (float)d->def : 0.0f;
            pset(s, (PL_ParamId)i, v);
        }
    }
    atomic_fetch_add_explicit(&s->resyncSeq, 1u, memory_order_release);
}

int pl_instance_prepare(PL_Instance* s, double sampleRate, int maxBlock,
                        int nIn, int nOut, const PL_ParamBlock* initial)
{
    uint32_t uiSeq0;
    if (s == NULL)
        return -1;

    s->sampleRate = sampleRate;
    s->maxBlock   = maxBlock;
    s->nIn        = nIn;
    s->nOut       = nOut;
    s->layoutChannels = pl_clamp(nIn, 1, PL_INSTANCE_MAX_CHANNELS);

    /* 1. RESYNC-Durchlauf: Konfiguration VOR der Engine-Allokation. */
    store_initial_prepare(s, initial);
    apply_parameter_from_params(s, PL_PARAM_FFT_SIZE,        PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_OVERSAMPLING,    PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_PITCH_SOURCE,    PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_PITCH_SEMITONES, PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_GLIDE_MS,        PL_MODE_RESYNC);
    /* WP-92: Choir Tone und Portamento VOR dem ersten Engine-Build setzen,
     * damit die Start-Engine sie bereits erbt. */
    apply_parameter_from_params(s, PL_PARAM_CHOIR_BASS_DB,    PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_CHOIR_AIR_DB,     PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_PORTAMENTO_MODE,  PL_MODE_RESYNC);
    /* WP-95: Detektionsprofil und Pegelgate vor dem ersten Frame setzen. */
    apply_parameter_from_params(s, PL_PARAM_DETECTION_PROFILE, PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_LEVEL_GATE_DB,     PL_MODE_RESYNC);
    /* WP-96: Detector Sync VOR dem ersten Engine-Build (Latenz/Ring), Wet
     * Attack Swell als Live-Spiegel. WP-96b: Modus zuerst, damit der
     * Auto-/Manual-Zielwert beim Build bereits feststeht; danach Auto-Ziel
     * und Modusfreigabe aus den Parametern nachziehen. */
    apply_parameter_from_params(s, PL_PARAM_DETECTOR_SYNC_MODE,   PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_DETECTOR_SYNC_MS,     PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_WET_ATTACK_SWELL_MS,  PL_MODE_RESYNC);
    /* WP-97: Verfahren und getrennte Input-2-Konfiguration vor dem ersten
     * Frame setzen, danach das (Sidechain-bewusste) Auto-Ziel nachziehen. */
    apply_parameter_from_params(s, PL_PARAM_PITCH_DETECTOR,        PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_REF_PITCH_DETECTOR,    PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_REF_DETECTION_PROFILE, PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_REF_PITCH_MIN_HZ,      PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_REF_PITCH_MAX_HZ,      PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_REF_LEVEL_GATE_DB,     PL_MODE_RESYNC);
    sync_auto_target_from_params(s);
    sync_mode_activity_from_params(s);
    /* WP-48b: Motorwunsch vor dem ersten Build hinterlegen, damit die
     * Start-Engine bereits mit dem gewaehlten Motor gebaut wird. */
    apply_parameter_from_params(s, PL_PARAM_ENGINE_MOTOR,       PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_MULTIRES_SHORT_FFT, PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_MULTIRES_SPLIT_HZ,  PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_BEATBOX_BYPASS,     PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_FORMANT_MODEL,      PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_FORMANT_LOOKAHEAD,  PL_MODE_RESYNC);
    /* WP-98/WP-99c: Humanize-Block (inkl. Formant Spread und Attack
     * Retrigger) vor dem ersten Build. */
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_AMOUNT,        PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_TIMING_MS,     PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_DETUNE_CENTS,  PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_SCOOP,         PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_DYNAMICS,      PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_FORMANT_SPREAD,PL_MODE_RESYNC);
    apply_parameter_from_params(s, PL_PARAM_HUMANIZE_RETRIGGER_MS,  PL_MODE_RESYNC);
    /* WP-110b: Voice Character vor dem ersten Build spiegeln. */
    apply_parameter_from_params(s, PL_PARAM_VOICE_CHARACTER,        PL_MODE_RESYNC);
    /* WP-114: ADSR vor dem ersten Engine-Build an den Swap spiegeln. */
    apply_env_from_params(s);

    /* WP-33: Kanalzahl des Aufbaus als Anforderung hinterlegen und ALLE
     * Wuensche auf dem Control-Thread anwenden - so landet die Kanalzahl im
     * ersten Build und der Startzustand ist sofort aktiv (pending == 0). */
    pl_instance_request_channels(s, s->layoutChannels);
    apply_requests(s);

    if (s->detector != NULL)
        pl_pitch_detect_prepare(s->detector, sampleRate);
    if (s->refDetector != NULL)
        pl_pitch_detect_prepare(s->refDetector, sampleRate);
    if (s->refTrack != NULL)
        pl_reference_track_prepare(s->refTrack, sampleRate);

    if (ensure_scratch(&s->monoScratch, &s->monoScratchCap,
                       pl_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->refScratch, &s->refScratchCap,
                          pl_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->freezeScratch, &s->freezeScratchCap,
                          pl_max(maxBlock, 1024)) != 0
        || ensure_scratch(&s->liveDryScratch, &s->liveDryScratchCap,
                          pl_max(maxBlock, 1024)) != 0) {
        return -1;
    }
    if (s->freeze != NULL && pl_freeze_prepare(s->freeze, sampleRate) != 0)
        return -1;
    if (s->freeze != NULL)
        pl_freeze_reset(s->freeze);
    atomic_store_explicit(&s->freezeUiHold, 0, memory_order_relaxed);
    atomic_store_explicit(&s->freezeUiClear, 0, memory_order_relaxed);
    s->prevSustainMode = 0;
    s->freezePedalDown = 0;
    s->freezeCcDown = 0;
    s->freezeCcTracked = 0;
    s->freezeHoldAnyPrev = 0;
    s->prevFreezeState = PL_FREEZE_STATE_LIVE;
    s->freezeCapturedF0 = 0.0f;
    s->freezeLiveLastF0 = 0.0f;
    s->freezeLastDetF0 = 0.0f;
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
    s->freezeFollowDetSent = 0;

    if (s->midiOut != NULL) {
        pl_midi_out_request_panic(s->midiOut);
        pl_midi_out_reset(s->midiOut);
    }
    if (s->midiDelay != NULL)
        pl_midi_delay_clear(s->midiDelay);

    instance_clear_poly_keys(s);
    s->polySounding = 0;
    s->polySustainDown = 0;
    /* WP-46 Schritt 3/5: Haltenote wird beim ersten FREE-/REFERENCE-Block neu
     * gesetzt (dieselbe Mechanik, nur ein Modus gleichzeitig aktiv). */
    s->freeHeld = 0;
    s->freeHeldNote = -1;
    /* WP-81a: Harmonizer-Zustand gehoert zum Audio-Pfad und wird mit
     * zurueckgesetzt (keine alte Rastung in einen neuen Take). */
    pl_harmony_reset(&s->harmonyState);
    memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    s->harmonyHeld = 0;
    /* WP-81f: Ein gehaltener MIDI-Akkord ueberlebt einen Host-
     * deactivate()/activate()-Zyklus (Latenzaenderung durch Motor- oder
     * Fensterwechsel). Nur bei Pitch Mode == MIDI Chord und Chord Hold = On;
     * All-Notes-Off, Chord Hold = Off und Moduswechsel loeschen ihn weiterhin
     * (letzteres ueber den harmonyChordActive-Vergleich im Audio-Block). */
    {
        const int keepChord =
            ((int)(pget(s, PL_PARAM_PITCH_SOURCE) + 0.5f)
             == PL_SRC_HARMONY_CHORD)
            && (pget(s, PL_PARAM_HARMONY_CHORD_HOLD) > 0.5f)
            && s->chordDetect.committed.valid
            && (s->chordDetect.committed.pcMask != 0);
        if (keepChord) {
            pl_chord_detect_reset_keep_held(&s->chordDetect, 1);
            s->harmonyChordActive = 1;
            atomic_store_explicit(&s->uiChordRootPc,
                                  s->chordDetect.committed.rootPc,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordBassPc,
                                  s->chordDetect.committed.bassPc,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordQuality,
                                  (int)s->chordDetect.committed.quality,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordHeld, 1, memory_order_relaxed);
        } else {
            pl_chord_detect_reset(&s->chordDetect);
            s->harmonyChordActive = 0;
            atomic_store_explicit(&s->uiChordRootPc, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiChordBassPc, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiChordQuality, PL_CHORD_NONE,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiChordHeld, 0, memory_order_relaxed);
        }
    }
    instance_reset_harmony_prev(s);
    /* WP-46 Schritt 4 / WP-49: UI-Notenspiegel und Notenstapel des
     * MIDI_MONO-Polypfads. */
    s->monoPolyPlayedNote = -1;
    s->monoStackCount = 0;
    s->monoStackActivePrev = 0;
    s->prevFixedStack = 0;
    s->prevHarmonyGlideActive = 0;
    s->prevPolyMidiActive = 0;

    {
        memset(&s->frame, 0, sizeof(s->frame));
        s->frame.midiNote = -1;
        s->frame.playedNote = -1;
        s->blockCounter = 0;
        pl_bend_init(&s->bend, sampleRate);

        /* 2. RESYNC-Durchlauf: alle Live-Werte spiegeln. */
        apply_all_parameters(s, PL_MODE_RESYNC);

        if (s->polySwap != NULL) {
            s->polyChannels = s->layoutChannels;
            pl_poly_swap_prepare(s->polySwap, sampleRate, s->polyChannels,
                                 maxBlock, current_fft_size(s), current_osamp(s),
                                 (int)(pget(s, PL_PARAM_MAX_VOICES) + 0.5f));
            s->polyPrepared = 1;
        }

        /* 3. RESYNC-Durchlauf: poly_prepare setzt Engine-Setter zurueck. */
        apply_all_parameters(s, PL_MODE_RESYNC);
        /* Wuensche (maxVoices/Modus) auf die vorbereitete Poly-Engine anwenden. */
        apply_requests(s);
        /* WP-45: Schalter auf die FRISCH gebaute Poly-Engine anwenden, auch
         * wenn der Wunsch unveraendert (Default AN) ist. */
        apply_phase_lock(s, atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                                                 memory_order_relaxed));
        /* WP-60: Formant-Betriebsart auf die frisch gebaute Poly-Engine. */
        apply_formant(s, atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                                              memory_order_relaxed));

        /* Snap der Poly-Mischung: dryWet-Ziel und Gate sofort uebernehmen,
         * damit der Startzustand exakt der Konfiguration entspricht (kein
         * Einblenden eines alten Defaults). */
        if (s->polySwap != NULL && s->polyPrepared)
            pl_poly_swap_reset(s->polySwap);
    }

    s->absSample = 0;
    /* WP-118b: alle UI-Spiegel im selben Seqlock-Schnappschuss zuruecksetzen. */
    uiSeq0 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 1u, memory_order_relaxed);
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiMidiNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiBend14, 8192, memory_order_relaxed);
    atomic_store_explicit(&s->uiPlayedNote, -1, memory_order_relaxed);
    atomic_store_explicit(&s->uiEffectiveFactor, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiActiveVoices, 0, memory_order_relaxed);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            atomic_store_explicit(&s->uiVoiceNote[v], -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceState[v], PL_VOICE_IDLE,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceFactor[v], 0.0f,
                                  memory_order_relaxed);
        }
        instance_reset_ui_humanize_atomics(s);
    }
    atomic_store_explicit(&s->uiBbHarmRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiBbPercRms, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiLpcBurstGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiAgcGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiTransientEnv, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiModWheelIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiPitchWheelIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiAftertouchIn, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiSustainIn, 0, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeState, PL_FREEZE_STATE_LIVE,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeLoopSec, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos01, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezePlayPos2, -1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeNormGain, 1.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeXfadeEffMs, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiFreezeCapturedF0, 0.0f, memory_order_relaxed);
    atomic_store_explicit(&s->uiWaveSeq, 0u, memory_order_relaxed);
    {
        int wi;
        for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
            atomic_store_explicit(&s->uiFreezeWaveMin[wi], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiFreezeWaveMax[wi], 0.0f,
                                  memory_order_relaxed);
        }
    }
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 2u, memory_order_relaxed);

    {
        const int lat = compute_latency(s);
        if (s->midiDelay != NULL)
            pl_midi_delay_set_delay(s->midiDelay, lat);
    }

    atomic_store_explicit(&s->prepared, 1, memory_order_release);
    return 0;
}

void pl_instance_release(PL_Instance* s)
{
    if (s == NULL)
        return;
    if (s->midiOut != NULL)
        pl_midi_out_request_panic(s->midiOut);
    if (s->midiDelay != NULL)
        pl_midi_delay_clear(s->midiDelay);
}

/* ------------------------------------------------------------------ */
/*                        Parameter-Eingang                           */
/* ------------------------------------------------------------------ */

void pl_instance_set_param(PL_Instance* s, PL_ParamId id, double value)
{
    if (s == NULL || (int)id < 0 || (int)id >= PL_PARAM_COUNT)
        return;
    /* WP-30.2: Setter schreibt NUR den Atomik-Spiegel (Ziel der Modul-Setter)
     * und den Modulzustand - NICHT den Block. Den Block besitzt allein
     * begin_block() im Audio-Thread; so gibt es keinen konkurrierenden
     * Schreiber auf dem blocklokalen Lesepfad. */
    pset(s, id, (float)value);
    apply_parameter(s, id, (float)value, PL_MODE_LIVE);
}

void pl_instance_resync(PL_Instance* s, const PL_ParamBlock* values)
{
    if (s == NULL)
        return;
    store_resync_params(s, values);
    apply_all_parameters(s, PL_MODE_RESYNC);
    /* WP-33: alle Wuensche sofort anwenden (Control-Thread), damit ein
     * geladener Zustand nicht auf einen Timer-Service warten muss. */
    apply_requests(s);
    /* WP-45: Phase-Lock-Zustand bleibt ausserhalb des States; nach einem
     * Resync trotzdem auf die Engine durchziehen. */
    apply_phase_lock(s, atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                                             memory_order_relaxed));
    /* WP-60: Formant-Betriebsart ebenfalls (nicht Teil des States). */
    apply_formant(s, atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                                          memory_order_relaxed));
}

void pl_instance_begin_block(PL_Instance* s, const PL_ParamBlock* values)
{
    if (s == NULL || values == NULL)
        return;
    /* WP-30.2: vollstaendigen Snapshot (Werte + generation) uebernehmen.
     * Dies ist der EINZIGE Schreiber des Blockzustands im Audio-Thread und
     * zugleich der alleinige Parameter-Lesepfad von process(). Der Atomik-
     * Spiegel `param[]` wird hier bewusst NICHT mehr gespiegelt - er ist nur
     * noch Ziel der Modul-Setter (apply_parameter). */
    s->block = *values;
    s->seenResyncSeq = atomic_load_explicit(&s->resyncSeq,
                                            memory_order_acquire);
}

/* FFT-Groesse -> Parameter-/Choice-Index (0..3). -1 = unbekannt. */
static int fft_index_from_size(int fftSize)
{
    int i;
    for (i = 0; i < 4; ++i)
        if (pl_params_fft_size_from_index(i) == fftSize)
            return i;
    return -1;
}

/* Ueberabtastfaktor (4/8) -> Choice-Index (0..1). -1 = unbekannt. */
static int osamp_index_from_value(int osamp)
{
    int i;
    for (i = 0; i < 2; ++i)
        if (pl_params_oversampling_from_index(i) == osamp)
            return i;
    return -1;
}

void pl_instance_request_engine(PL_Instance* s, int fftSize, int osamp)
{
    int fi, oi;
    if (s == NULL)
        return;
    fi = fft_index_from_size(fftSize);
    if (fi < 0)
        return;                        /* unbekannte Groesse: Wunsch bleibt */
    oi = osamp_index_from_value(osamp);
    if (oi < 0)
        oi = atomic_load_explicit(&s->req[PL_RQ_ENGINE].b, memory_order_relaxed);
    req_set(s, PL_RQ_ENGINE, fi, oi);
}

void pl_instance_request_reconfigure(PL_Instance* s, int fftSize, int osamp)
{
    pl_instance_request_engine(s, fftSize, osamp);
}

void pl_instance_request_channels(PL_Instance* s, int channels)
{
    if (s == NULL)
        return;
    req_set(s, PL_RQ_CHANNELS,
            pl_clamp(channels, 1, PL_INSTANCE_MAX_CHANNELS), 0);
}

void pl_instance_request_max_voices(PL_Instance* s, int maxVoices)
{
    if (s == NULL)
        return;
    req_set(s, PL_RQ_MAX_VOICES, pl_clamp(maxVoices, 1, PL_MAX_VOICES), 0);
}

void pl_instance_request_mode(PL_Instance* s, int source)
{
    if (s == NULL)
        return;
    req_set(s, PL_RQ_MODE,
            pl_clamp(source, PL_SRC_FREE, PL_SRC_FIXED_STACK), 0);
}

/* WP-45 / Paket E.3: nur ein atomarer Wunsch; Anwendung in service().
 * Gilt fuer den Poly-Swap (alle Modi). `mode`: 0 = Aus, 1 = Phase-Lock,
 * 2 = Gebiet; ausserhalb 0..2 wird begrenzt. */
void pl_instance_set_phase_lock(PL_Instance* s, int mode)
{
    if (s == NULL)
        return;
    mode = pl_clamp(mode, SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                    SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
    req_set(s, PL_RQ_PHASE_LOCK, mode, 0);
}

int pl_instance_get_phase_lock(const PL_Instance* s)
{
    if (s == NULL)
        return SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    return pl_clamp(
        atomic_load_explicit(&s->req[PL_RQ_PHASE_LOCK].a,
                             memory_order_relaxed),
        SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX);
}

/* WP-60 (experimentell): nur ein atomarer Wunsch; Anwendung in service().
 * Gilt fuer den Poly-Swap (alle Modi). */
void pl_instance_set_formant_mode(PL_Instance* s, int mode)
{
    if (s == NULL)
        return;
    mode = pl_clamp(mode, SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
                    SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
    req_set(s, PL_RQ_FORMANT, mode, 0);
}

int pl_instance_get_formant_mode(const PL_Instance* s)
{
    if (s == NULL)
        return SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    return pl_clamp(
        atomic_load_explicit(&s->req[PL_RQ_FORMANT].a,
                             memory_order_relaxed),
        SPARTA_PITCH_SHIFT_FORMANT_IGNORE,
        SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX);
}

/* WP-62: Formant-Shift-Ratio 0..1 fuer den LPC-Pfad. 1.0 haelt die
 * Spektralhuelle an ihrem Platz (Formant-Erhalt), 0.0 laesst sie mit der
 * Tonhoehe wandern (Chipmunk-Effekt). Direkt auf den Swap gespiegelt - kein
 * Rebuild noetig, die LPC-Kette liest den Wert selbst. */
void pl_instance_set_formant_shift(PL_Instance* s, double ratio)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_formant_shift(s->polySwap, ratio);
}

double pl_instance_get_formant_shift(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 1.0;
    return pl_poly_swap_get_formant_shift(s->polySwap);
}

/* WP-70a: Praegestaerke der Formant-Stufe (1.0 = voll, 0.0 = neutral). */
void pl_instance_set_formant_mix(PL_Instance* s, double mix)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_set_formant_mix(s->polySwap, mix);
}

double pl_instance_get_formant_mix(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 1.0;
    return pl_poly_swap_get_formant_mix(s->polySwap);
}

/* WP-48b/Paket D/Paket F: 0 = Vocoder (Default), 1 = PSOLA, 2 = Pitch-Sync FFT,
 * 3 = WSOLA, 4 = Multi-Res FFT. Nur ein atomarer Wunsch; angewendet im
 * Control-Thread als Swap-Reconfigure. Gespeist wird er aus dem Parameter
 * `engineMotor`; der direkte Aufruf bleibt fuer Tests und spaetere Adapter
 * erhalten. */
void pl_instance_set_motor(PL_Instance* s, int motor)
{
    if (s == NULL)
        return;
    req_set(s, PL_RQ_MOTOR, pl_clamp(motor, 0, PL_VOICE_MOTOR_MULTIRES), 0);
}

int pl_instance_get_motor(const PL_Instance* s)
{
    if (s == NULL || s->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_motor(s->polySwap);
}

void pl_instance_request_panic(PL_Instance* s)
{
    if (s == NULL)
        return;
    /* WP-81f: Ein explizit angeforderter Panic (Transport/Bypass/State-Load)
     * soll einen gehaltenen Akkord loeschen. Interne Reconfig-Panics laufen
     * direkt ueber pl_midi_out_request_panic und setzen dieses Flag nicht. */
    atomic_store_explicit(&s->panicClearsChord, 1, memory_order_relaxed);
    if (s->midiOut != NULL)
        pl_midi_out_request_panic(s->midiOut);
}

/* ------------------------------------------------------------------ */
/*                            Audio-Pfad                              */
/* ------------------------------------------------------------------ */

/* Audio-Aufruf der aktiven Poly-Engine ueber den Swap-Layer. Hier findet
 * KEINE eigene Logik statt (kein Gate, kein Faktor, keine Segmentierung);
 * die Event-Segmentierung bleibt Kern-Aufgabe. */
static void engine_process(PL_Instance* s,
                           const float* const* in, float* const* out,
                           int nCh, int nSamples)
{
    if (s == NULL || s->polySwap == NULL)
        return;
    pl_poly_swap_process(s->polySwap, in, out, nCh, nSamples);
}

/* WP-46 Schritt 6: definierter Rueckfall, wenn der Poly-Pool NICHT bereit ist
 * (vor dem ersten prepare() oder nach einem fehlgeschlagenen Aufbau). Es gibt
 * keinen Codec-Ersatzpfad mehr. Statt zu schweigen oder zu abstuerzen wird der
 * gesaeuberte Eingang trocken durchgereicht (NaN/Inf -> 0, Denormale -> 0):
 * kein Absturz, kein NaN, keine Allokation, kein Lock, kein Zustand.
 *
 * Wichtig: Der Normalfall (Pool bereit) erreicht diese Funktion nie - alle
 * vier Modi laufen dann ueber den Poly-Motor mit eigener PL_Mix-Instanz. */
static void run_dry_fallback(const float* const* in, float* const* out,
                             int nIn, int nOut, int nSamples)
{
    int ch, i;

    if (out == NULL || nSamples <= 0)
        return;
    if (in == NULL || in[0] == NULL) {
        for (ch = 0; ch < nOut; ++ch)
            if (out[ch] != NULL)
                memset(out[ch], 0, (size_t)nSamples * sizeof(float));
        return;
    }
    for (i = 0; i < nSamples; ++i) {
        const float v0 = pl_audio_sanitize(in[0][i]);
        for (ch = 0; ch < nOut; ++ch) {
            if (out[ch] == NULL)
                continue;
            if (ch > 0 && ch < nIn && in[ch] != NULL)
                out[ch][i] = pl_audio_sanitize(in[ch][i]);
            else
                out[ch][i] = v0;
        }
    }
}

/* WP-99: Fixed-Stack-Aufloesung.
 *
 * Reine Rechnung im Audio-Thread, ausschliesslich Stack-Speicher, keine
 * Allokation. Aus den acht Slot-Offsets wird die klingende Stimmenliste:
 *   - fillToMax != 0: aktive Slots zyklisch bis maxVoices wiederholen.
 *   - sonst: genau min(aktiveSlots, maxVoices) Stimmen.
 * Die Pan-Positionen sind symmetrisch ueber -1..+1 verteilt und stabil nach
 * (Offset, Slot-Index) sortiert: identische Unison-Stimmen faechern gleich-
 * maessig auf, unterschiedliche Intervalle laufen von tief (links) nach hoch
 * (rechts). Rueckgabe: Anzahl aktiver Stimmen (0 = alle Slots Off -> Wet
 * bleibt still). */
static int resolve_fixed_stack(const int slots8[PL_STACK_MAX_SLOTS],
                               int fillToMax, int maxVoices,
                               int outOffsets[PL_MAX_VOICES],
                               int outNotes[PL_MAX_VOICES],
                               float outFactors[PL_MAX_VOICES],
                               float outPans[PL_MAX_VOICES])
{
    int active[PL_STACK_MAX_SLOTS];
    int order[PL_MAX_VOICES];
    int nAct = 0;
    int nOut, k, v;

    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;

    for (k = 0; k < PL_STACK_MAX_SLOTS; ++k) {
        int st = slots8[k];
        if (st <= PL_STACK_SLOT_OFF)
            continue;
        if (st < PL_STACK_SLOT_MIN_ST) st = PL_STACK_SLOT_MIN_ST;
        if (st > PL_STACK_SLOT_MAX_ST) st = PL_STACK_SLOT_MAX_ST;
        active[nAct++] = st;
    }
    if (nAct == 0)
        return 0;

    if (fillToMax != 0 && maxVoices > nAct)
        nOut = maxVoices;
    else
        nOut = (nAct < maxVoices) ? nAct : maxVoices;

    for (v = 0; v < nOut; ++v) {
        const int st = (fillToMax != 0) ? active[v % nAct] : active[v];
        outOffsets[v] = st;
        outNotes[v]   = pl_clamp(60 + st, 0, 127);
        outFactors[v] = exp2f((float)st / 12.0f);
    }

    /* Stabile Einfuege-Sortierung (hoechstens 16 Elemente) nach
     * (Offset, Slot-Index): gleiche Offsets behalten ihre Reihenfolge. */
    for (v = 0; v < nOut; ++v)
        order[v] = v;
    for (v = 1; v < nOut; ++v) {
        const int idx = order[v];
        int j = v - 1;
        while (j >= 0) {
            const int a = order[j];
            const int before = (outOffsets[a] < outOffsets[idx])
                || (outOffsets[a] == outOffsets[idx] && a < idx);
            if (before)
                break;
            order[j + 1] = order[j];
            --j;
        }
        order[j + 1] = idx;
    }

    if (nOut == 1) {
        outPans[0] = 0.0f;
    } else {
        for (v = 0; v < nOut; ++v) {
            const int slot = order[v];
            outPans[slot] = -1.0f + 2.0f * (float)v / (float)(nOut - 1);
        }
    }
    return nOut;
}

/* WP-100: Unison-Erweiterung der Harmonizer-Aufloesung (Scale / MIDI Chord).
 *
 * Reine Stack-Arbeit, keine Allokation. Die Basis-Rollen bleiben IMMER in den
 * Slots 0..nBase-1; Kopien fuellen die Slots danach, damit ein Live-Wechsel
 * von Voice Unison keine bestehende Harmoniestimme verschiebt. Das Panning
 * bleibt choebalanced: einstimmige Voicings faechern voll [-1..+1], der Bass
 * eines mehrstimmigen Satzes bleibt eng um die Mitte, Oberstimmen paaren sich
 * symmetrisch um ihre Basisposition. */
static int expand_harmony_unison(const PL_HarmonyResult* base,
                                 int unisonMode, int maxVoices,
                                 int outNotes[PL_MAX_VOICES],
                                 float outFactors[PL_MAX_VOICES],
                                 float outPans[PL_MAX_VOICES],
                                 uint8_t outRoles[PL_MAX_VOICES])
{
    int nBase, nOut, v, b;
    int cnt[PL_MAX_VOICES];

    if (base == NULL)
        return 0;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    nBase = pl_min(base->nVoices, maxVoices);
    if (nBase <= 0)
        return 0;

    /* Exakter Bypass: Off (1x) ist bit-identisch zum Bestand. */
    if (unisonMode == PL_UNISON_OFF) {
        for (v = 0; v < nBase; ++v) {
            outNotes[v]   = base->targetMidi[v];
            outFactors[v] = base->factor[v];
            outPans[v]    = base->pan[v];
            outRoles[v]   = base->role[v];
        }
        return nBase;
    }

    if (unisonMode == PL_UNISON_FILL)
        nOut = maxVoices;
    else
        nOut = pl_min(nBase * (unisonMode + 1), maxVoices);

    for (v = 0; v < nOut; ++v) {
        b = v % nBase;
        outNotes[v]   = base->targetMidi[b];
        outFactors[v] = base->factor[b];
        outRoles[v]   = base->role[b];
    }
    for (b = 0; b < nBase; ++b)
        cnt[b] = (b < nOut) ? ((nOut - 1 - b) / nBase + 1) : 0;

    for (v = 0; v < nOut; ++v) {
        const int r = v / nBase;
        b = v % nBase;
        if (cnt[b] <= 1) {
            outPans[v] = base->pan[b];
        } else if (nBase == 1) {
            outPans[v] = -1.0f + 2.0f * (float)r / (float)(cnt[0] - 1);
        } else if (base->role[b] == PL_HROLE_BASS) {
            outPans[v] = -0.25f + 0.50f * (float)r / (float)(cnt[b] - 1);
        } else {
            outPans[v] = base->pan[b] * 0.70f
                       + (-0.30f + 0.60f * (float)r / (float)(cnt[b] - 1));
        }
    }
    return nOut;
}

/* WP-46 Schritt 3/5: Audioblock fuer die gehaltene Poly-Stimme (FREE und
 * REFERENCE).
 *
 * Es gibt keine Event-Segmentierung: beide Modi sind nicht MIDI-getrieben,
 * die gehaltene Stimme klingt ueber den ganzen Block. Der Kanalpfad entspricht
 * dem des Poly-Zweigs (Dry/Wet, Gate und Limiter liegen in der PL_Mix-Instanz
 * der Poly-Engine); die intern monophone Engine dupliziert in[0] bei Bedarf
 * selbst auf beide Kanaele. Keine Allokation, kein Lock. */
static void run_held_poly_block(PL_Instance* s, const float* const* in,
                                float* const* out, int nOut, int nSamples)
{
    const int effCh = pl_min(nOut, s->polyChannels);
    const float* segIn[2] = { NULL, NULL };
    float* segOut[2] = { NULL, NULL };
    int ch, i;

    if (s == NULL || s->polySwap == NULL || in == NULL || out == NULL
        || in[0] == NULL || nSamples <= 0)
        return;

    /* WP-114: Der Motor erhaelt den Freeze-Ausgang (bzw. bei Freeze = Off
     * den bit-identischen Live-Eingang). Der Puffer ist nicht mit `out`
     * aliast, ein In-Place-Schutz-Copy ist daher nicht noetig. */
    if (s->blockMonoIn != NULL) {
        segIn[0] = s->blockMonoIn;
    } else if (s->monoScratch != NULL && s->monoScratchCap >= nSamples) {
        for (i = 0; i < nSamples; ++i)
            s->monoScratch[i] = in[0][i];
        segIn[0] = s->monoScratch;
    } else {
        segIn[0] = in[0];
    }
    for (ch = 0; ch < effCh; ++ch) {
        segIn[ch]  = (ch == 0) ? segIn[0] : NULL;
        segOut[ch] = out[ch];
    }

    if (s->blockFreezeActive != 0 && s->liveDryScratch != NULL
        && s->liveDryScratchCap >= nSamples) {
        pl_poly_swap_set_dry_override(s->polySwap, s->liveDryScratch,
                                      nSamples);
    }
    engine_process(s, (const float* const*)segIn, segOut,
                   effCh, nSamples);

    for (ch = effCh; ch < nOut; ++ch)
        if (out[ch] != NULL)
            memset(out[ch], 0, (size_t)nSamples * sizeof(float));
}

/* ------------------------------------------------------------------ */
/*               WP-114b: Freeze / Sustain Routing                    */
/* ------------------------------------------------------------------ */

static void freeze_capture_reset_accum(PL_Instance* s)
{
    s->freezeRecLogF0Sum = 0.0f;
    s->freezeRecLogF0Weight = 0.0f;
}

static void freeze_capture_finalize(PL_Instance* s)
{
    float f0;
    if (s->freezeRecLogF0Weight > 1.0e-6f) {
        const float avgLog = s->freezeRecLogF0Sum / s->freezeRecLogF0Weight;
        f0 = (isfinite(avgLog)) ? powf(2.0f, avgLog) : 0.0f;
    } else {
        f0 = s->freezeLastDetF0;
    }
    if (!isfinite(f0) || f0 <= 20.0f)
        f0 = 220.0f;
    s->freezeCapturedF0 = f0;
    s->freezeLiveLastF0 = f0;
    freeze_capture_reset_accum(s);
}

/* Processes all four momentary sources (DAW parameter, UI hold, CC64 when
 * sustainMode == Freeze, dedicated Freeze MIDI CC) with OR semantics and
 * drives the unified Hold-to-Sample edge state machine. CC64 is consumed when
 * routed to Freeze so it never sustains MIDI notes. */
static void instance_handle_freeze_triggers(PL_Instance* s,
                                            PL_MidiInEvent* sel, int* nSelPtr,
                                            int sustainMode, int freezeMidiCc,
                                            int* releaseSustainedOut)
{
    int k, outN = 0;
    const int nSel = (nSelPtr != NULL) ? *nSelPtr : 0;

    if (s == NULL)
        return;
    if (releaseSustainedOut != NULL)
        *releaseSustainedOut = 0;
    /* Audit D1: CC64 routing change must also release the chord detector's
     * sustain state (HARMONY_CHORD tracks it in PL_ChordDetect, not in the
     * poly key mirror). */
    if ((s->polySustainDown != 0 || s->chordDetect.sustainPedal != 0)
        && (sustainMode != 0 || s->prevSustainMode != 0)) {
        if (releaseSustainedOut != NULL)
            *releaseSustainedOut = 1;
    }

    if (s->freeze != NULL
        && atomic_exchange_explicit(&s->freezeUiClear, 0,
                                    memory_order_relaxed) != 0) {
        pl_freeze_unfreeze(s->freeze);
    }

    if (freezeMidiCc != s->freezeCcTracked) {
        s->freezeCcTracked = freezeMidiCc;
        s->freezeCcDown = 0;
    }

    if (s->freeze != NULL && sel != NULL) {
        for (k = 0; k < nSel; ++k) {
            PL_MidiInEvent ev = sel[k];
            if (ev.type == PL_MIDIIN_SUSTAIN) {
                s->freezePedalDown = (ev.value >= 64) ? 1 : 0;
                if (sustainMode != 0)
                    continue;   /* CC64 an Freeze geroutet: konsumieren */
                sel[outN++] = ev;
            } else if (ev.type == PL_MIDIIN_CC) {
                if (freezeMidiCc >= 1 && freezeMidiCc <= 119
                    && ev.note == freezeMidiCc) {
                    s->freezeCcDown = (ev.value >= 64) ? 1 : 0;
                }
                sel[outN++] = ev;
            } else {
                sel[outN++] = ev;
            }
        }
        if (nSelPtr != NULL)
            *nSelPtr = outN;
    }

    if (s->freeze != NULL) {
        const int paramDown =
            bget(s, PL_PARAM_FREEZE_ACTIVE) > 0.5f ? 1 : 0;
        const int uiDown =
            atomic_load_explicit(&s->freezeUiHold, memory_order_relaxed)
                ? 1 : 0;
        const int cc64Down = (sustainMode == 1) ? s->freezePedalDown : 0;
        const int ccDown = (freezeMidiCc >= 1 && freezeMidiCc <= 119)
            ? s->freezeCcDown : 0;
        const int anyHold =
            (paramDown || uiDown || cc64Down || ccDown) ? 1 : 0;
        if (anyHold != s->freezeHoldAnyPrev) {
            pl_freeze_trigger_edge(s->freeze, anyHold);
            s->freezeHoldAnyPrev = anyHold;
        }
    }
    s->prevSustainMode = sustainMode;
}

/* Gibt alle noch per Sustain gehaltenen, aber nicht mehr gedrueckten Noten
 * frei (Sicherheitsnetz beim Umschalten von CC64-Routing). */
static void instance_release_sustained_only(PL_Instance* s)
{
    int n;
    const int hadMono = (s->monoStackActivePrev != 0);
    /* Audit D1: Beim Wechsel CC64 Hold -> Freeze darf der Akkorddetektor
     * keinen haengenden Sustain mehr behalten. */
    pl_chord_detect_sustain(&s->chordDetect, 0);
    for (n = 0; n < 128; ++n) {
        if (!s->polySustained[n])
            continue;
        s->polySustained[n] = 0;
        if (!s->polyKeyDown[n]) {
            mono_stack_remove(s, n);
            if (s->polySounding > 0)
                s->polySounding--;
            if (s->polySwap != NULL)
                pl_poly_swap_note_off(s->polySwap, n);
        }
    }
    s->polySustainDown = 0;
    if (hadMono && s->monoStackCount > 0)
        mono_stack_apply(s, 100);
}

void pl_instance_freeze_ui_hold(PL_Instance* inst, int down)
{
    if (inst == NULL)
        return;
    atomic_store_explicit(&inst->freezeUiHold, down ? 1 : 0,
                          memory_order_relaxed);
}

void pl_instance_freeze_ui_clear(PL_Instance* inst)
{
    if (inst == NULL)
        return;
    atomic_store_explicit(&inst->freezeUiClear, 1, memory_order_relaxed);
}

static void add_out_event(PL_MidiOutEvent* arr, int max, int* count,
                          int nSamples, int offset, const PL_MidiEvent* e)
{
    if (arr == NULL || count == NULL || e == NULL)
        return;
    if (*count >= max)
        return;
    arr[*count].sampleOffset = pl_clamp(offset, 0, pl_max(0, nSamples - 1));
    arr[*count].event = *e;
    (*count)++;
}

static int instance_process_chunk(PL_Instance* s,
                                  const float* const* in, float* const* out,
                                  int nIn, int nOut, int nSamples,
                                  const PL_MidiInEvent* inEvents, int nInEvents,
                                  PL_MidiOutEvent* outEvents, int maxOutEvents,
                                  int* nOutEvents)
{
    int doPanic;
    int panicClearsChord;
    int freeMode;
    int refPolyMode;
    int polyMode;
    int monoPolyMode;
    int harmonyScaleMode;
    int harmonyChordMode;
    int fixedStackMode;
    int srcBlock;
    int detOnset = 0;
    int nSel = 0;
    int evDropped = 0;
    int freezeActiveNow = 0;
    int sustainReleaseNeeded = 0;
    int freezeStateNow = PL_FREEZE_STATE_LIVE;
    int freezeFollowLive = 0;
    int detFramesProduced = 0;
    float freezeFollowComp = 1.0f;
    float freezeFollowSemis = 0.0f;
    const float* engMonoIn = NULL;
    uint16_t harmonyMaskNow = 0;
    int harmonyRootNow = 0;
    uint8_t harmonyRolesNow[PL_MAX_VOICES] = { 0 };
    int chordRootNow = -1;
    int chordBassNow = -1;
    int chordQualityNow = PL_CHORD_NONE;
    int chordHeldNow = 0;
    uint32_t uiSeq0;
    PL_MidiInEvent sel[PL_INSTANCE_MAX_IN_EVENTS];

    if (nOutEvents != NULL)
        *nOutEvents = 0;
    if (s == NULL || out == NULL || in == NULL)
        return 0;
    if (inEvents == NULL)
        nInEvents = 0;

    /* WP-30.2: Alle blocklokalen Entscheidungswerte ausschliesslich aus dem
     * von begin_block() kopierten Snapshot:
     *   pitchSource     -> Modus-Dispatch (alle vier Modi: Poly-Motor) + Gate
     *   pitchSemitones  -> FREE-/Poly-Faktor (weiter unten)
     *   midiOutEnabled  -> MIDI-Out-Gate (weiter unten)
     *   dryWet          -> Mischziel der Poly-Engine (einziger Mischer) */
    srcBlock = (int)(bget(s, PL_PARAM_PITCH_SOURCE) + 0.5f);

    /* WP-43 / P3.1: Ausfuehrungsplan direkt aus dem blocklokalen pitchSource.
     * Kompakte Zuordnungstabelle (O(1)), unbekannte Modi -> FREE.
     * Kein Log, keine Allokation. */
    pl_router_plan_for_source(srcBlock, &s->blockPlan);

    /* WP-40: Analyse-Transport und blocklokale Quellkonfiguration GENAU
     * EINMAL pro Block aus dem Block-Snapshot. Die Faktor-Quellen lesen diese
     * Werte ausschliesslich aus PL_AnalysisFrame; es gibt keinen zweiten
     * Resolver-Konfigurationspfad mehr. Noten/Detektion bleiben sample-genau,
     * weil update_factor_value() nach jedem Event erneut aufgerufen wird. */
    s->frame.blockIndex = ++s->blockCounter;
    s->frame.produced = 0;
    s->frame.reference = (int)(bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f);
    s->frame.a4 = bget(s, PL_PARAM_A4);
    s->frame.fixedReferenceNote =
        (int)(bget(s, PL_PARAM_FIXED_REFERENCE_NOTE) + 0.5f);

    /* ---- Panik-Ausloeser: anstehende Anforderung (Adapter meldet
       Transport-/Bypass-Flanken ueber request_panic). ---- */
    doPanic = (s->midiOut != NULL)
              ? (pl_midi_out_take_panic(s->midiOut) != 0) : 0;
    panicClearsChord = (int)atomic_exchange_explicit(&s->panicClearsChord, 0,
                                                     memory_order_relaxed);

    /* WP-34: Deterministische Event-Auswahl bei Ueberlauf des Eingangspuffers.
     * Regulaer (nInEvents <= Kapazitaet) bleibt die Reihenfolge unveraendert -
     * der Normalpfad ist damit unveraendert. Nur bei Ueberlauf greift eine
     * definierte Prioritaet: Noten-/Panik-Events (Note-On/Off, All-Notes-Off,
     * Sustain) VOR Bend-/CC-Events; innerhalb einer Klasse bleibt die
     * Reihenfolge erhalten. Verworfene Events werden gezaehlt und loesen am
     * Blockende eine Panik aus, damit keine Note haengen bleibt. */
    if (nInEvents <= PL_INSTANCE_MAX_IN_EVENTS) {
        int k;
        for (k = 0; k < nInEvents; ++k)
            sel[k] = inEvents[k];
        nSel = nInEvents;
    } else {
        int k;
        for (k = 0; k < nInEvents && nSel < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
            const int tp = inEvents[k].type;
            if (tp != PL_MIDIIN_PITCH_BEND && tp != PL_MIDIIN_MOD_WHEEL
                && tp != PL_MIDIIN_CHANNEL_PRESSURE
                && tp != PL_MIDIIN_POLY_AFTERTOUCH)
                sel[nSel++] = inEvents[k];
        }
        for (k = 0; k < nInEvents && nSel < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
            const int tp = inEvents[k].type;
            if (tp == PL_MIDIIN_PITCH_BEND || tp == PL_MIDIIN_MOD_WHEEL
                || tp == PL_MIDIIN_CHANNEL_PRESSURE
                || tp == PL_MIDIIN_POLY_AFTERTOUCH)
                sel[nSel++] = inEvents[k];
        }
        evDropped = nInEvents - nSel;
        if (evDropped > 0) {
            atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_IN],
                (unsigned long long)evDropped, memory_order_relaxed);
            doPanic = 1;
        }
    }

    /* WP-DPF-UI: MIDI-In-Live-Monitor spiegeln (reine Anzeige, keine
     * Verhaltensaenderung). Die zuletzt gueltigen Werte bleiben stehen. */
    {
        int k;
        for (k = 0; k < nSel; ++k) {
            const PL_MidiInEvent* e = &sel[k];
            if (e->type == PL_MIDIIN_MOD_WHEEL) {
                atomic_store_explicit(&s->uiModWheelIn,
                    (float)pl_clamp(e->value, 0, 127) / 127.0f,
                    memory_order_relaxed);
            } else if (e->type == PL_MIDIIN_PITCH_BEND) {
                atomic_store_explicit(&s->uiPitchWheelIn,
                    ((float)pl_clamp(e->value, 0, 16383) - 8192.0f) / 8192.0f,
                    memory_order_relaxed);
            } else if (e->type == PL_MIDIIN_CHANNEL_PRESSURE
                       || e->type == PL_MIDIIN_POLY_AFTERTOUCH) {
                atomic_store_explicit(&s->uiAftertouchIn,
                    (float)pl_clamp(e->value, 0, 127) / 127.0f,
                    memory_order_relaxed);
            } else if (e->type == PL_MIDIIN_SUSTAIN) {
                atomic_store_explicit(&s->uiSustainIn,
                    (e->value >= 64) ? 1 : 0, memory_order_relaxed);
            }
        }
    }

    /* WP-114: ADSR blocklokal aus dem Snapshot nachziehen (live, kein
     * Rebuild; Defaults bleiben bit-identisch). */
    if (s->polySwap != NULL) {
        pl_poly_swap_set_env_adsr(
            s->polySwap,
            pl_clampf(bget(s, PL_PARAM_ENV_ATTACK_MS), 0.0f, 2000.0f),
            pl_clampf(bget(s, PL_PARAM_ENV_DECAY_MS), 0.0f, 2000.0f),
            pl_clampf(bget(s, PL_PARAM_ENV_SUSTAIN_PCT), 0.0f, 100.0f),
            pl_clampf(bget(s, PL_PARAM_ENV_RELEASE_MS), 20.0f, 4000.0f));
    }

    /* WP-114b: Freeze-Konfiguration, Trigger-Flaechen (Param/CC64/CC/UI) und
     * Sustain-Routing. CC64 wird bei Freeze-Rolle konsumiert, bevor die
     * Noten-Logik sie sieht. */
    {
        const int sustainMode = pl_clamp(
            (int)(bget(s, PL_PARAM_SUSTAIN_MODE) + 0.5f), 0, 1);
        const int freezeMidiCc = pl_clamp(
            (int)(bget(s, PL_PARAM_FREEZE_MIDI_CC) + 0.5f), 0, 119);
        const int freezeMode = pl_clamp(
            (int)(bget(s, PL_PARAM_FREEZE_MODE) + 0.5f), 0,
            PL_FREEZE_MODE_COUNT - 1);
        if (s->freeze != NULL) {
            pl_freeze_set_mode(s->freeze, freezeMode);
            pl_freeze_set_xfade_pct(s->freeze,
                                    bget(s, PL_PARAM_FREEZE_XFADE_PCT));
            pl_freeze_set_auto_level(s->freeze,
                bget(s, PL_PARAM_FREEZE_AUTO_LEVEL) > 0.5f ? 1 : 0);
        }
        instance_handle_freeze_triggers(s, sel, &nSel, sustainMode,
                                        freezeMidiCc,
                                        &sustainReleaseNeeded);
    }

    /* WP-114b Pipeline-Stufe 1-3: Live-Eingang saeubern, Freeze vor der
     * Detection/Motor-Kette ausfuehren, Detektor mit dem Freeze-Ausgang
     * speisen. Bei Freeze = Off ist freezeScratch bit-identisch zu live. */
    {
        int fiCap = 0;
        if (s->liveDryScratch != NULL && s->freezeScratch != NULL)
            fiCap = pl_min(s->liveDryScratchCap, s->freezeScratchCap);
        if (s->freeze != NULL && in[0] != NULL && fiCap > 0) {
            const int procN = pl_min(nSamples, fiCap);
            int fi;
            for (fi = 0; fi < procN; ++fi)
                s->liveDryScratch[fi] = pl_audio_sanitize(in[0][fi]);
            freezeActiveNow = pl_freeze_process(s->freeze,
                                                s->liveDryScratch,
                                                s->freezeScratch, procN);
            engMonoIn = s->freezeScratch;
        } else {
            engMonoIn = in[0];
        }
        s->blockMonoIn = engMonoIn;
        s->blockFreezeActive = freezeActiveNow;
    }

    /* WP-114b: Capture-f0-Abschluss, Laufzeit-Reset und Pitch-Follow-Modus.
     * Der Uebergang RECORDING -> FROZEN tritt entweder durch das Loslassen
     * (oben in den Triggern) oder durch Auto-Commit nach 8 s (in
     * pl_freeze_process) ein. */
    if (s->freeze != NULL) {
        freezeStateNow = pl_freeze_get_state(s->freeze);
        if (freezeStateNow == PL_FREEZE_STATE_RECORDING
            && s->prevFreezeState != PL_FREEZE_STATE_RECORDING) {
            freeze_capture_reset_accum(s);
        } else if (s->prevFreezeState == PL_FREEZE_STATE_RECORDING
                   && freezeStateNow == PL_FREEZE_STATE_FROZEN) {
            freeze_capture_finalize(s);
        } else if (freezeStateNow == PL_FREEZE_STATE_LIVE) {
            s->freezeCapturedF0 = 0.0f;
            s->freezeLiveLastF0 = 0.0f;
            freeze_capture_reset_accum(s);
        }
    } else {
        freezeStateNow = PL_FREEZE_STATE_LIVE;
    }
    {
        const int pitchFollow =
            bget(s, PL_PARAM_FREEZE_PITCH_FOLLOW) > 0.5f ? 1 : 0;
        freezeFollowLive = (s->freeze != NULL && pitchFollow
                            && freezeActiveNow
                            && freezeStateNow == PL_FREEZE_STATE_FROZEN
                            && s->freezeCapturedF0 > 20.0f) ? 1 : 0;
        if (freezeFollowLive) {
            float liveF0 = s->freezeLiveLastF0;
            float ratio;
            if (!(liveF0 > 20.0f) || !isfinite(liveF0))
                liveF0 = s->freezeCapturedF0;
            ratio = pl_clampf(liveF0 / s->freezeCapturedF0,
                              0.125f, 16.0f);
            freezeFollowComp = ratio;
            freezeFollowSemis = 12.0f * log2f(ratio);
        } else {
            freezeFollowComp = 1.0f;
            freezeFollowSemis = 0.0f;
        }
    }

    /* WP-33/WP-46 Schritt 6: Der Audio-Thread FORDERT nur an (atomar,
     * allokationsfrei) - er baut nichts. Ein Kanalwunsch bleibt im Poly-Pfad
     * latent; die aktive Engine laeuft unveraendert weiter. */
    pl_instance_request_channels(s, pl_clamp(nIn, 1, PL_INSTANCE_MAX_CHANNELS));

    /* ---- P3 / Dual-Input: Detection input_1, Referenz auf input_2 ----
     * Router-Plan (WP-43) wird hier DURCHGESETZT: der Audio-Thread fuehrt nur
     * die Analysezweige aus, die der Plan nutzt.
     *   det1_used -> Detektor 1 (input_1)          (alle vier Altmodi: 1)
     *   det2_used -> Detektor 2 (input_2)          (nur REFERENCE)
     *   reft_used -> Reference-Tracking            (nur REFERENCE)
     * In FREE/MIDI_MONO/MIDI_POLY laufen Detektor 2 und Reference-Tracking
     * damit nicht mehr ungenutzt mit (Leerlauf-CPU). Die Altmodi bleiben
     * bit-identisch, weil ihre Ergebnisse dort nie gelesen wurden. */
    if (s->detector != NULL && s->monoScratch != NULL
        && in[0] != NULL && s->blockPlan.det1_used) {
        const int procN = pl_min(nSamples, s->monoScratchCap);
        const int det2On = (s->blockPlan.det2_used != 0)
                           && s->refDetector != NULL && s->refScratch != NULL;
        const int reftOn = (s->blockPlan.reft_used != 0) && s->refTrack != NULL;
        const float* c1 = (nIn > 1) ? in[1] : NULL;
        int refActive = 0;
        PL_PitchResult res;
        int framePos = procN;
        int produced;
        int i;

        /* Zustandsreste: sobald ein Zweig weggeschaltet wird, seinen Zustand
         * einmalig verwerfen, damit ein spaeterer Moduswechsel nichts
         * Veraltetes als "aktuell" anzeigt. Rein allokations-/lockfrei. */
        if (!det2On && s->routeDet2Prev && s->refDetector != NULL)
            pl_pitch_detect_reset(s->refDetector);
        if (!reftOn && s->routeReftPrev && s->refTrack != NULL)
            pl_reference_track_reset(s->refTrack);
        s->routeDet2Prev = det2On;
        s->routeReftPrev = reftOn;

        if (reftOn)
            refActive = pl_reference_track_update_activity(s->refTrack, c1,
                                                          procN);

        {
            const float* detIn = engMonoIn;
            const int detLive = (freezeStateNow == PL_FREEZE_STATE_RECORDING)
                                || (freezeFollowLive != 0);
            if (detLive && s->liveDryScratch != NULL
                && s->liveDryScratchCap >= procN) {
                detIn = s->liveDryScratch;
            }
            if (detIn == NULL || s->freezeScratchCap < procN) {
                const float* c0 = in[0];
                for (i = 0; i < procN; ++i)
                    s->monoScratch[i] = pl_audio_sanitize(c0[i]);
                detIn = s->monoScratch;
            }
            produced = pl_pitch_detect_process(s->detector, detIn,
                                                procN, &res, &framePos);
            detFramesProduced = produced;
        }

        if (det2On) {
            const int refN = pl_min(nSamples, s->refScratchCap);
            if (c1 != NULL) {
                for (i = 0; i < refN; ++i)
                    s->refScratch[i] = pl_audio_sanitize(c1[i]);
            } else {
                for (i = 0; i < refN; ++i)
                    s->refScratch[i] = 0.0f;
            }
            pl_pitch_detect_process(s->refDetector, s->refScratch, refN,
                                    NULL, NULL);
            atomic_fetch_add_explicit(&s->det2Runs, 1ull, memory_order_relaxed);
        }

        if (reftOn) {
            const PL_PitchResult* mres = pl_pitch_detect_last(s->detector);
            const PL_PitchResult* rres = det2On
                ? pl_pitch_detect_last(s->refDetector) : NULL;
            float mainF0 = (mres != NULL) ? mres->f0Fast : 0.0f;
            int mainVoiced = (mres != NULL) ? mres->voiced : 0;
            /* WP-114b: Sidechain follows Input 2 against the frozen source
             * f0 while Pitch Follow = Live Input feeds the live mic to the
             * main detector. */
            if (freezeFollowLive && srcBlock == PL_SRC_REFERENCE
                && s->freezeCapturedF0 > 20.0f) {
                mainF0 = s->freezeCapturedF0;
                mainVoiced = 1;
            }
            pl_reference_track_set_f0(s->refTrack,
                mainF0, mainVoiced,
                (rres != NULL) ? rres->f0Fast : 0.0f,
                (rres != NULL) ? rres->voiced : 0);
            /* WP-40: Referenz-Tracking-Ergebnis geht in den Frame, nicht
             * mehr als versteckter Resolver-Zustand. */
            s->frame.refFactor = pl_reference_track_get_factor(s->refTrack);
            s->frame.refEverValid =
                pl_reference_track_factor_ever_valid(s->refTrack);

            atomic_store_explicit(&s->uiRefActive, refActive,
                                  memory_order_relaxed);
            atomic_store_explicit(&s->uiRefValid,
                pl_reference_track_factor_valid(s->refTrack),
                memory_order_relaxed);
            atomic_store_explicit(&s->uiRefEver,
                pl_reference_track_factor_ever_valid(s->refTrack),
                memory_order_relaxed);
            if (rres != NULL) {
                atomic_store_explicit(&s->uiRefF0, rres->f0, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefNote, rres->midiNote, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefCents, rres->cents, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefVoiced, rres->voiced, memory_order_relaxed);
            } else {
                atomic_store_explicit(&s->uiRefF0, 0.0f, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefNote, -1, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefCents, 0.0f, memory_order_relaxed);
                atomic_store_explicit(&s->uiRefVoiced, 0, memory_order_relaxed);
            }
            atomic_fetch_add_explicit(&s->reftRuns, 1ull, memory_order_relaxed);
        } else {
            /* Kein Reference-Zweig (FREE/MIDI_*): Frame-Transport und
             * UI-Atome auf einen definierten Ruhezustand setzen. Folge:
             * uiRefF0/uiRefValid/uiRefEver sind dort 0/0/0; die UI zeigt
             * "Ref: -- (no input)". Kein Zweig liest diese Werte. */
            s->frame.refFactor = 1.0f;
            s->frame.refEverValid = 0;
            atomic_store_explicit(&s->uiRefActive, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefValid, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefEver, 0, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefF0, 0.0f, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefNote, -1, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefCents, 0.0f, memory_order_relaxed);
            atomic_store_explicit(&s->uiRefVoiced, 0, memory_order_relaxed);
        }

        if (produced) {
            /* WP-118b: die Detektor-UI-Atome werden erst am Blockende
             * gemeinsam mit uiVoiceFactor[] veroeffentlicht. */

            /* WP-40: Analyse-Ergebnis ausschliesslich in den Frame. */
            s->frame.f0 = res.f0;
            s->frame.f0Fast = res.f0Fast;
            s->frame.confidence = res.confidence;
            s->frame.rms = res.rms;
            s->frame.cents = res.cents;
            s->frame.voiced = res.voiced ? 1 : 0;
            s->frame.midiNote = res.midiNote;
            s->frame.framePos = framePos;
            s->frame.produced = 1;
            detOnset = res.onset ? 1 : 0;

            /* WP-114b: capture source f0 during sampling and keep the live
             * follow f0 anchored to the last valid voiced frame. */
            if (res.voiced && isfinite(res.f0) && res.f0 > 20.0f) {
                s->freezeLastDetF0 = res.f0;
                s->freezeLiveLastF0 = res.f0;
                if (freezeStateNow == PL_FREEZE_STATE_RECORDING
                    && res.rms > 0.0f) {
                    s->freezeRecLogF0Sum += log2f(res.f0) * res.rms;
                    s->freezeRecLogF0Weight += res.rms;
                }
            }

            if (s->midiOut != NULL && !doPanic) {
                const int enabled =
                    bget(s, PL_PARAM_MIDI_OUT_ENABLED) > 0.5f;
                PL_PitchResult mio = res;
                PL_MidiEvent mevs[8];
                int cnt;

                if (!enabled) {
                    mio.voiced = 0;
                    mio.midiNote = -1;
                }
                cnt = pl_midi_out_process(s->midiOut, &mio,
                        pl_pitch_detect_get_hop_seconds(s->detector), mevs, 8);
                /* WP-34: MIDI-Out-Puffer (8) ist bei max. 3 Events/Hop nicht
                 * erreichbar; ein Treffer wird dennoch als Verlust gezaehlt. */
                if (cnt >= 8)
                    atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_OUT],
                        1ull, memory_order_relaxed);

                if (s->midiDelay != NULL) {
                    const long long emitSample = s->absSample + framePos;
                    int k;
                    for (k = 0; k < cnt; ++k)
                        if (!pl_midi_delay_push(s->midiDelay, emitSample,
                                                &mevs[k]))
                            atomic_fetch_add_explicit(
                                &s->dropped[PL_EVENT_DELAY],
                                1ull, memory_order_relaxed);
                }
                atomic_store_explicit(&s->uiMidiNote,
                    pl_midi_out_getActiveNote(s->midiOut), memory_order_relaxed);
                atomic_store_explicit(&s->uiBend14,
                    pl_midi_out_getBend14(s->midiOut), memory_order_relaxed);
            }
        }
    }

    /* WP-114b: refresh the live/captured pitch ratio after this block's
     * detector frame (silence holds the last valid live pitch). */
    if (freezeFollowLive) {
        float liveF0 = s->freezeLiveLastF0;
        float ratio;
        if (!(liveF0 > 20.0f) || !isfinite(liveF0))
            liveF0 = s->freezeCapturedF0;
        ratio = pl_clampf(liveF0 / s->freezeCapturedF0, 0.125f, 16.0f);
        freezeFollowComp = ratio;
        freezeFollowSemis = 12.0f * log2f(ratio);
    }

    /* WP-96 Teil B: Wet Attack Swell wirkt nur dort, wo die Stimmen-Faktoren
     * vom Detektor abhaengen: Scale, MIDI Chord und MIDI Mono/Poly ohne
     * Fixed Root. Free/Sidechain und Fixed-Root bleiben unberuehrt. */
    if (s->polySwap != NULL) {
        const int refBlock = s->frame.reference;
        const int detDriven =
            (srcBlock == PL_SRC_HARMONY_SCALE
             || srcBlock == PL_SRC_HARMONY_CHORD
             || ((srcBlock == PL_SRC_MIDI_MONO || srcBlock == PL_SRC_MIDI_POLY)
                 && refBlock != PL_REF_FIXED_A4)) ? 1 : 0;
        float polyDetF0 = s->frame.f0;
        int polyDetVoiced = s->frame.voiced ? 1 : 0;
        if (freezeFollowLive) {
            /* Der Motor erhaelt immer den durchgehend stimmhaften
             * Freeze-Loop bei der erfassten Quell-f0 - auch bei stillem
             * Live-Mikrofon (kein Voiced-Einbruch im Swell/Motor). */
            polyDetF0 = s->freezeCapturedF0;
            polyDetVoiced = 1;
        }
        pl_poly_swap_set_detector_driven(s->polySwap, detDriven);
        /* Option O2: den Motor je echtem Detektor-Frame speisen (nicht je
         * Host-Block), damit Oktavschutz und Pausen-Reset ueber alle
         * Blockgroessen dieselbe Zeitbasis sehen. Der Freeze-Loop wird beim
         * Uebergang einmalig verankert. */
        {
            int reps = detFramesProduced;
            if (reps > 4)
                reps = 4;
            if (reps == 0 && freezeFollowLive != 0
                && !s->freezeFollowDetSent)
                reps = 1;
            if (reps > 0) {
                int k;
                for (k = 0; k < reps; ++k)
                    pl_poly_swap_set_detected_f0_ex(s->polySwap, polyDetF0,
                                                    polyDetVoiced, detOnset);
                if (freezeFollowLive != 0)
                    s->freezeFollowDetSent = 1;
            }
        }
        if (!freezeFollowLive)
            s->freezeFollowDetSent = 0;
    }

    /* WP-30.2: Modus-Dispatch ausschliesslich aus dem Block-Snapshot. Der
     * AKTIVE Modus (WP-33, pl_instance_active_mode) ist nur fuer
     * Latenz/Service/Diagnose (Message-Thread) relevant. */
    /* WP-43: Die Entscheidung "laeuft eine Engine und auf welchem Pfad" kommt
     * aus dem Plan (engine_used).
     * WP-46 Schritt 3/4/5/6: ALLE vier Modi laufen ueber den Poly-Motor (FREE,
     * REFERENCE, MIDI_MONO je eine wirksame Stimme; MIDI_POLY unveraendert).
     * Es gibt keinen Mono-Codec-Zweig mehr. Ist der Pool nicht bereit
     * (polySwap == NULL oder nicht vorbereitet), greift run_dry_fallback(). */
    freeMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_FREE)
               && s->polySwap != NULL && s->polyPrepared;
    refPolyMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_REFERENCE)
                  && s->polySwap != NULL && s->polyPrepared;
    polyMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_MIDI_POLY)
               && s->polySwap != NULL && s->polyPrepared;
    monoPolyMode = s->blockPlan.engine_used && (srcBlock == PL_SRC_MIDI_MONO)
                   && s->polySwap != NULL && s->polyPrepared;
    harmonyScaleMode = s->blockPlan.engine_used
                       && (srcBlock == PL_SRC_HARMONY_SCALE)
                       && s->polySwap != NULL && s->polyPrepared;
    harmonyChordMode = s->blockPlan.engine_used
                       && (srcBlock == PL_SRC_HARMONY_CHORD)
                       && s->polySwap != NULL && s->polyPrepared;
    fixedStackMode = s->blockPlan.engine_used
                     && (srcBlock == PL_SRC_FIXED_STACK)
                     && s->polySwap != NULL && s->polyPrepared;
    /* WP-114d: Per-Voice-ADSR gilt in MIDI Chord und Scale. */
    if (s->polySwap != NULL)
        pl_poly_swap_set_harmony_env_enabled(s->polySwap,
            (harmonyChordMode || harmonyScaleMode) ? 1 : 0);
    /* WP-114: Beim Verlassen einer CC64-Freeze-Rolle keine per Sustain
     * haengenden Noten stehen lassen. */
    if (sustainReleaseNeeded) {
        instance_release_sustained_only(s);
        sustainReleaseNeeded = 0;
    }
    /* WP-100: Voice Unison blocklokal aus dem Snapshot (keine Allokation,
     * kein Lock). */
    {
        const int unisonMode = pl_clamp(
            (int)(bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
            PL_UNISON_OFF, PL_UNISON_MAX);
        if (s->polySwap != NULL) {
            /* Nur die Modi, die die Poly-Engine selbst betreiben, nutzen
             * Unison; Fixed Stack behaelt seinen eigenen Fill-Schalter. */
            pl_poly_swap_set_unison_mode(
                s->polySwap,
                (polyMode || monoPolyMode) ? unisonMode : PL_UNISON_OFF,
                monoPolyMode ? 1 : 0);
            if (monoPolyMode) {
                if (unisonMode != PL_UNISON_OFF) {
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 0);
                } else if (pl_poly_swap_active_voices(s->polySwap) <= 1) {
                    /* Erst wenn die Kopien sauber ausgeblendet sind, kehrt die
                     * Ein-Stimmen-Grenze zurueck (kein harter Klick). */
                    pl_poly_swap_set_voice_ceiling(s->polySwap, 1);
                }
            }
        }
    }

    /* WP-81b: Moduswechsel in/aus MIDI Chord verwirft den Event-Zustand des
     * Detektors, damit keine Tasten aus einem frueheren Take nachklingen. */
    if (harmonyChordMode && !s->harmonyChordActive) {
        pl_chord_detect_reset(&s->chordDetect);
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
    } else if (!harmonyChordMode && s->harmonyChordActive) {
        pl_chord_detect_reset(&s->chordDetect);
    }
    s->harmonyChordActive = harmonyChordMode;
    /* WP-114d: Verlassen der Harmony-Modi verwirft den Vorzustand. */
    if (!harmonyScaleMode && !harmonyChordMode) {
        int pv;
        s->prevHarmonyCount = 0;
        for (pv = 0; pv < PL_MAX_VOICES; ++pv)
            s->prevHarmonyNotes[pv] = -1;
    }
    /* Audit D1: Nach dem Verlassen von MIDI Chord/Scale stets den Nutzer-
     * Glide wiederherstellen - unabhaengig davon, ob ein Akkord/eine Skala
     * gehalten wurde (sonst bleibt glideMs nach einem Besuch dauerhaft 0). */
    if (s->prevHarmonyGlideActive
        && !(harmonyScaleMode || harmonyChordMode)) {
        if (s->polySwap != NULL)
            pl_poly_swap_set_glide_ms(s->polySwap,
                                      bget(s, PL_PARAM_GLIDE_MS));
    }
    s->prevHarmonyGlideActive = (harmonyScaleMode || harmonyChordMode) ? 1 : 0;

    /* Audit D1: Beim Verlassen von {MIDI_MONO, MIDI_POLY} duerfen weder
     * gedrueckte/gesustainete Tasten noch klingende Stimmen in einen anderen
     * Modus lecken. Direkter Wechsel MIDI_MONO <-> MIDI_POLY bleibt nahtlos. */
    if (s->prevPolyMidiActive && !(polyMode || monoPolyMode)) {
        if (s->polySwap != NULL)
            pl_poly_swap_all_notes_off(s->polySwap);
        instance_clear_poly_keys(s);
        mono_stack_clear(s);
        s->monoPolyPlayedNote = -1;
    }
    s->prevPolyMidiActive = (polyMode || monoPolyMode) ? 1 : 0;

    /* WP-99: Uebergang zwischen Fixed Stack und den Harmonizer-Modi sauber
     * trennen. Bei einem Wechsel werden die alten Rollen-/Stapel-Stimmen und
     * Pan-Positionen sofort freigegeben; der Zielzweig baut denselben Block
     * frisch auf. So bleibt weder eine Haltenote noch eine veraltete
     * Stereo-Position stehen. */
    if (fixedStackMode != s->prevFixedStack && s->harmonyHeld) {
        if (s->polySwap != NULL) {
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
        }
        pl_harmony_reset(&s->harmonyState);
        pl_chord_detect_reset(&s->chordDetect);
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        s->harmonyHeld = 0;
        instance_reset_harmony_prev(s);
    }
    s->prevFixedStack = fixedStackMode;

    /* WP-81a/WP-81b/WP-99: Harmonizer/Stack verlassen -> Rollen freigeben,
     * beide Gitter-Zustaende loeschen und den Nutzer-Glide wiederherstellen. */
    if (!harmonyScaleMode && !harmonyChordMode && !fixedStackMode
        && s->harmonyHeld) {
        if (s->polySwap != NULL) {
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
            /* Smooth-Fix: der 22-ms-Mindest-Glide gilt ausschliesslich in
             * den Harmonizer-Modi. Alle anderen Modi erhalten hier sofort
             * wieder exakt den Nutzer-Glide (bit-identisches Altverhalten). */
            pl_poly_swap_set_glide_ms(s->polySwap,
                                      bget(s, PL_PARAM_GLIDE_MS));
        }
        pl_harmony_reset(&s->harmonyState);
        pl_chord_detect_reset(&s->chordDetect);
        memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
        s->harmonyHeld = 0;
        instance_reset_harmony_prev(s);
    }

    /* FREE/REFERENCE verlassen: Haltenote loesen und die Referenz-Semantik des
     * Poly-Pfads wieder auf den (unveraenderten) Parameter stellen. Ohne
     * diesen Schritt bliebe die Haltenote in MIDI_POLY haengen bzw. der
     * FIXED-A4-Modus stehen. */
    if (!freeMode && !refPolyMode && s->freeHeld) {
        if (s->polySwap != NULL) {
            pl_poly_swap_release_hold(s->polySwap, s->freeHeldNote);
            /* Referenz-Semantik und Halbton-Offset auf den Parameterzustand
             * zurueckstellen, damit ein spaeterer Build nicht die
             * FREE-Kompensation (12*log2(a4/440)) erbt. */
            pl_poly_swap_set_reference(s->polySwap,
                (int)(bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f));
            pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                                    block_semitones(s));
        }
        s->freeHeld = 0;
        s->freeHeldNote = -1;
    }

    /* WP-49: Notenstapel nur im Ein-Stimmen-Modus fuehren.
     *  - Eintritt: Stapel aus den aktuell gehaltenen Tasten aufbauen, damit
     *    kein Ton verloren geht und keine Note haengen bleibt; der oberste Ton
     *    klingt (Uebernahme der laufenden Stimme).
     *  - Austritt: Stapel leeren. Die klingende Note bleibt stehen - ein
     *    Moduswechsel MIDI_MONO <-> MIDI_POLY erzeugt keinen Aussetzer.
     * Nur Audio-Thread, kein Alloc, kein Lock. */
    if (monoPolyMode && !s->monoStackActivePrev) {
        int n;
        mono_stack_clear(s);
        for (n = 0; n < 128; ++n)
            if (s->polyKeyDown[n] || s->polySustained[n])
                mono_stack_push(s, n);
        mono_stack_apply(s, 100);
    } else if (!monoPolyMode && s->monoStackActivePrev) {
        mono_stack_clear(s);
    }
    s->monoStackActivePrev = monoPolyMode;

    if (monoPolyMode) {
        /* WP-46 Schritt 4: MIDI_MONO = "MIDI_POLY mit genau einer Stimme".
         *
         * Anders als FREE wird hier KEINE feste Referenznote erzwungen: die
         * Referenz-Semantik kommt unveraendert aus dem Parameter
         * (Snap-to-note / Follow-input / Fixed-A4) und a4/Referenznote aus dem
         * Block-Snapshot. Genau diese Formeln bildet die Poly-Notenmathematik
         * (pl_poly_engine note_factor) identisch ab, sodass derselbe Notenwert
         * denselben Faktor ergibt wie im bisherigen Mono-Weg. Der Halbton- und
         * Bend-Offset wird im gemeinsamen Poly-Zweig gesetzt.
         *
         * Panik/All-Notes-Off: Es gilt exakt das Verhalten des Poly-Zweigs.
         * Ein eingehendes All-Notes-Off beendet alle Stimmen (keine haengende
         * Note); eine Adapter-Panik (Transport-/Bypass-Flanke) setzt wie bei
         * MIDI_POLY nur MIDI-Out/Bend zurueck und laesst klingende Stimmen
         * stehen, damit ein Moduswechsel MIDI_MONO <-> MIDI_POLY keinen
         * kuenstlichen Aussetzer erzeugt (kein Motortausch, kein Priming). */
        pl_poly_swap_set_reference(s->polySwap,
            (int)(bget(s, PL_PARAM_PITCH_REFERENCE) + 0.5f));
        pl_poly_swap_set_a4(s->polySwap, bget(s, PL_PARAM_A4));
        pl_poly_swap_set_fixed_reference_note(s->polySwap,
            (int)(bget(s, PL_PARAM_FIXED_REFERENCE_NOTE) + 0.5f));
        /* WP-46 Schritt 5: MIDI_MONO nutzt die Notenmathematik; ein etwaiger
         * REFERENCE-Override muss neutral sein. */
        pl_poly_swap_set_voice_factor_override(s->polySwap, 0, 1.0f, 0);
    }

    /* Paket M: Expressivitaet & Pitch-Wheel-Range blocklokal aus Snapshot
     * uebernehmen und Pitch-Wheel in ALLEN 4 Modi auswerten. */
    pl_bend_set_range(&s->bend,
                      (int)(bget(s, PL_PARAM_PITCH_WHEEL_RANGE) + 0.5f));
    if (s->polySwap != NULL) {
        pl_poly_swap_set_velocity_depth(s->polySwap,
            bget(s, PL_PARAM_VELOCITY_DEPTH) * 0.01f);
        pl_poly_swap_set_mod_depth_cents(s->polySwap,
            bget(s, PL_PARAM_MOD_DEPTH_CENTS));
        pl_poly_swap_set_aftertouch_mode(s->polySwap,
            (int)(bget(s, PL_PARAM_AFTERTOUCH_MODE) + 0.5f));
        pl_poly_swap_set_multires_split_hz(s->polySwap,
            bget(s, PL_PARAM_MULTIRES_SPLIT_HZ));
    }
    {
        int k;
        int bend14 = -1;
        if (doPanic)
            pl_bend_reset(&s->bend);
        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF) {
                pl_bend_reset(&s->bend);
                bend14 = -1;
            } else if (sel[k].type == PL_MIDIIN_PITCH_BEND) {
                bend14 = sel[k].value;
            }
        }
        if (bend14 >= 0)
            pl_bend_set_bend14(&s->bend, bend14);
        pl_bend_advance(&s->bend, nSamples);
    }

    if (freeMode) {
        /* WP-46 Schritt 3: FREE ueber den Poly-Motor.
         *
         * Faktor-Exaktheit: Die Poly-Notenmathematik bildet im Modus
         * PL_POLY_REF_FIXED_A4
         *     f = (440/a4) * 2^((note - fixedRefNote)/12) * 2^(offset/12).
         * Mit note == fixedRefNote bleibt der A4-Anteil 440/a4. Er wird ueber
         * den eingespeisten Halbton-Aufschlag neutralisiert:
         *     offset = pitchSemitones + bendSemis + 12*log2(a4/440)
         * => f = 2^((pitchSemitones + bendSemis)/12), unabhaengig von a4
         *    und von der Tonhoehenerkennung. */
        const int   refNote = (int)(bget(s, PL_PARAM_FIXED_REFERENCE_NOTE)
                                    + 0.5f);
        const float a4       = bget(s, PL_PARAM_A4);
        const float semis    = block_semitones(s) + pl_bend_get_semis(&s->bend)
                             + (freezeFollowLive ? freezeFollowSemis : 0.0f);
        const double a4Comp  = (a4 > 0.0f)
            ? 12.0 * log2((double)a4 / 440.0) : 0.0;
        int k;
        int freeReset = doPanic;

        /* Dry/Wet blocklokal (wie im Poly-Zweig; die Mischung liegt in der
         * PL_Mix-Instanz der Poly-Engine). */
        pl_poly_swap_set_dry_wet(s->polySwap,
                                 bget(s, PL_PARAM_DRY_WET) * 0.01f);

        /* Feste Referenznote + A4-neutralisierter Halbton-Aufschlag. Die
         * Setter spiegeln fuer kuenftige Builds; a4/Referenznote werden von
         * pl_poly_swap_process zusaetzlich blocklokal auf die aktive Engine
         * angewendet. */
        pl_poly_swap_set_reference(s->polySwap, PL_POLY_REF_FIXED_A4);
        pl_poly_swap_set_a4(s->polySwap, a4);
        pl_poly_swap_set_fixed_reference_note(s->polySwap, refNote);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap,
                                                semis + (float)a4Comp);
        /* WP-46 Schritt 5: FREE nutzt die Notenmathematik; ein etwaiger
         * REFERENCE-Override muss neutral sein. */
        pl_poly_swap_set_voice_factor_override(s->polySwap, 0, 1.0f, 0);

        /* Panik/All-Notes-Off + Mod-Wheel/Aftertouch im FREE-Pfad. */
        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
                freeReset = 1;
            else if (instance_forward_midi_expr(s, &sel[k])) {
                /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
            }
        }
        if (freeReset) {
            pl_poly_swap_all_notes_off(s->polySwap);
        }
        /* Dauerhaft gehaltene Note: idempotent; setzt sie nach einem Reset
         * (oder beim Eintritt in FREE) neu. Kein Alloc, kein Lock. */
        pl_poly_swap_hold_note(s->polySwap, refNote);
        if (pl_bend_is_active(&s->bend))
            pl_poly_swap_snap_factors(s->polySwap);
        s->freeHeld     = 1;
        s->freeHeldNote = refNote;

        run_held_poly_block(s, in, out, nOut, nSamples);
    } else if (refPolyMode) {
        /* WP-46 Schritt 5: REFERENCE ueber den Poly-Motor. */
        const int   holdNote = 69;   /* A4; nur Traeger der Stimme */
        const float semis    = block_semitones(s) + pl_bend_get_semis(&s->bend);
        const float refF     = (s->frame.refEverValid
                                && isfinite(s->frame.refFactor)
                                && s->frame.refFactor > 0.0f)
                               ? s->frame.refFactor : 1.0f;
        int k;
        int refReset = doPanic || (s->freeHeld == 0);

        pl_poly_swap_set_dry_wet(s->polySwap,
                                 bget(s, PL_PARAM_DRY_WET) * 0.01f);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);

        /* Referenzfaktor direkt in Stimme 0 (gueltig, auch 1.0 bei "nie eine
         * Referenz" - so kann keine Notenmathematik/A4 hineinspielen). */
        pl_poly_swap_set_voice_factor_override(s->polySwap, 0, refF, 1);

        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
                refReset = 1;
            else if (instance_forward_midi_expr(s, &sel[k])) {
                /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
            }
        }
        if (refReset) {
            pl_poly_swap_all_notes_off(s->polySwap);
        }
        pl_poly_swap_hold_note(s->polySwap, holdNote);
        s->freeHeld     = 1;
        s->freeHeldNote = holdNote;

        /* Start-/Erstton-Snap: bei Moduseintritt (refSnapPending) oder nach
         * einem Reset sofort auf den Referenzfaktor springen; bei aktivem
         * Bend ebenfalls snappen (10-ms-Bend-Glaettung ohne 80-ms-Glide). */
        if (refReset
            || (atomic_load_explicit(&s->refSnapPending,
                                     memory_order_relaxed) != 0
                && s->frame.refEverValid)) {
            pl_poly_swap_snap_factors(s->polySwap);
            atomic_store_explicit(&s->refSnapPending, 0,
                                  memory_order_relaxed);
        } else if (pl_bend_is_active(&s->bend)) {
            pl_poly_swap_snap_factors(s->polySwap);
        }

        run_held_poly_block(s, in, out, nOut, nSamples);
    } else if (harmonyChordMode) {
        /* WP-81b: akkordbewusster MIDI-Harmonizer.
         *
         * Die MIDI-Noten laufen ausschliesslich in den Akkorddetektor; die
         * Harmonierollen bilden echte Akkordtoene um die gesungene Melodie.
         * Ohne gueltigen Akkord werden die Rollen klickfrei freigegeben, der
         * Dry-Pfad laeuft normal weiter. */
        const int   voicing  = pl_clamp((int)(bget(s, PL_PARAM_HARMONY_VOICING)
                                              + 0.5f), 0,
                                        PL_HVOICE_COUNT - 1);
        const float snapPct  = pl_clampf(bget(s, PL_PARAM_HARMONY_TRACK),
                                         0.0f, 100.0f);
        const float pullSec  = pl_clampf(bget(s, PL_PARAM_HARMONY_PULL_SEC),
                                         0.0f, 4.0f);
        const int   avoidLead = bget(s, PL_PARAM_HARMONY_AVOID_LEAD) > 0.5f;
        const int   maxVoices = pl_clamp((int)(bget(s, PL_PARAM_MAX_VOICES)
                                              + 0.5f), 1, PL_MAX_VOICES);
        const float motionPct = pl_clampf(bget(s, PL_PARAM_HARMONY_MOTION),
                                          0.0f, 100.0f);
        const int   chordHold = bget(s, PL_PARAM_HARMONY_CHORD_HOLD) > 0.5f;
        const float a4 = (bget(s, PL_PARAM_A4) > 0.0f)
                       ? bget(s, PL_PARAM_A4) : 440.0f;
        const float semis = block_semitones(s) + pl_bend_get_semis(&s->bend);
        uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS];
        PL_HarmonyConfig hcfg;
        int k, v, nApply;
        int harmonyReset = doPanic;
        int explicitChordReset = 0;
        float dtMs;
        int voicedNow;
        float inputMidiF;
        PL_ChordInfo chordInfo;

        for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k) {
            slots[k] = (uint8_t)pl_clamp(
                (int)(bget(s, pl_params_harmony_slot_id(k))
                      + 0.5f), 0, PL_HSLOT_COUNT - 1);
        }

        pl_poly_swap_set_dry_wet(s->polySwap,
                                 bget(s, PL_PARAM_DRY_WET) * 0.01f);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);

        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_NOTE_ON)
                pl_chord_detect_note_on(&s->chordDetect, sel[k].note);
            else if (sel[k].type == PL_MIDIIN_NOTE_OFF)
                pl_chord_detect_note_off(&s->chordDetect, sel[k].note);
            else if (sel[k].type == PL_MIDIIN_SUSTAIN)
                pl_chord_detect_sustain(&s->chordDetect,
                                        sel[k].value >= 64 ? 1 : 0);
            else if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF) {
                harmonyReset = 1;
                explicitChordReset = 1;
            }
            else if (instance_forward_midi_expr(s, &sel[k])) {
                /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
            }
        }
        if (harmonyReset) {
            /* WP-81f: Nur ein explizites All-Notes-Off, ein externer Panic-
             * Wunsch oder Chord Hold = Off verwirft den gehaltenen Akkord.
             * Ein reconfig-bedingter Panic (Motor/Fenster/prepare) laesst ihn
             * stehen; die Stimmen werden trotzdem neu aufgebaut. */
            if (panicClearsChord || explicitChordReset || !chordHold)
                pl_chord_detect_reset(&s->chordDetect);
            else if (s->chordDetect.committed.valid
                     && s->chordDetect.committed.pcMask != 0)
                pl_chord_detect_reset_keep_held(&s->chordDetect, 1);
            else
                pl_chord_detect_reset(&s->chordDetect);
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
            pl_harmony_reset(&s->harmonyState);
            memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
            s->harmonyHeld = 0;
            instance_reset_harmony_prev(s);
        }

        /* WP-81e/WP-92b: Der Engine-Glide steht im Harmony-Modus auf 0, weil
         * der Glide (Dauer = `glideMs`, gesteuert von `portamentoMode`) auf
         * der ZIELHoehe in pl_harmony laeuft. So folgt der Faktor der
         * LIVE-Stimme ohne Zacken, und der Wechsel zwischen zwei Chornoten
         * gleitet mit exakt der Nutzer-Zeitkonstante. */
        pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);

        dtMs = (s->sampleRate > 0.0)
            ? (1000.0f * (float)nSamples / (float)s->sampleRate) : 2.67f;
        voicedNow = (s->frame.voiced && s->frame.f0 > 0.0f
                     && isfinite(s->frame.f0)) ? 1 : 0;
        if (!voicedNow && freezeFollowLive != 0) {
            float fallbackF0 = s->freezeLiveLastF0;
            if (!(fallbackF0 > 20.0f) || !isfinite(fallbackF0))
                fallbackF0 = s->freezeCapturedF0;
            inputMidiF = 69.0f + 12.0f * log2f(fallbackF0 / a4);
            voicedNow = 1;
        } else if (voicedNow) {
            inputMidiF = 69.0f + 12.0f * log2f(s->frame.f0 / a4);
        } else if (s->harmonyState.initialized) {
            inputMidiF = (float)s->harmonyState.lockedMidi;
        } else {
            inputMidiF = 60.0f;
        }

        pl_chord_detect_tick(&s->chordDetect, dtMs, chordHold, &chordInfo);

        if (chordInfo.valid && chordInfo.pcMask != 0) {
            memset(&hcfg, 0, sizeof(hcfg));
            hcfg.gridMask = chordInfo.pcMask;
            hcfg.rootPc = chordInfo.rootPc;
            hcfg.bassPc = chordInfo.bassPc;
            hcfg.isChordGrid = 1;
            hcfg.voicing = (PL_HarmonyVoicing)voicing;
            /* WP-102: Qualitaet und expliziter Bass fuer das DP-Voice-Leading. */
            hcfg.chordQuality = (int)chordInfo.quality;
            hcfg.explicitBass = chordInfo.explicitBass;
            memcpy(hcfg.customSlots, slots, sizeof(slots));
            hcfg.snapPct = snapPct;
            hcfg.pullSec = pullSec;
            hcfg.avoidLead = avoidLead;
            hcfg.glideMs = bget(s, PL_PARAM_GLIDE_MS);
            /* WP-92b/WP-100c: Portamento gilt auch fuer Scale/MIDI Chord.
             * floorf wegen negativem Off-Wert (-1). */
            hcfg.portamentoMode =
                (int)floorf(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);
            hcfg.motionPct = motionPct;
            hcfg.maxVoices = maxVoices;
            pl_harmony_resolve_ex(&s->harmonyState, inputMidiF, &hcfg,
                                  dtMs, voicedNow, &s->lastHarmony);

            if (!s->harmonyState.initialized) {
                int nslot = pl_harmony_voicing_voice_count_ex(
                                (PL_HarmonyVoicing)voicing, slots);
                if (nslot > maxVoices) nslot = maxVoices;
                if (nslot > PL_MAX_VOICES) nslot = PL_MAX_VOICES;
                memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
                s->lastHarmony.nVoices = nslot;
                s->lastHarmony.activeMask = chordInfo.pcMask;
                for (v = 0; v < nslot; ++v) {
                    s->lastHarmony.targetMidi[v] = 69;
                    s->lastHarmony.factor[v] = 1.0f;
                    s->lastHarmony.role[v] = PL_HROLE_NONE;
                }
            }

            {
                int uNotes[PL_MAX_VOICES];
                float uFactors[PL_MAX_VOICES];
                float uPans[PL_MAX_VOICES];
                uint8_t uRoles[PL_MAX_VOICES];
                const int uMode = pl_clamp(
                    (int)(bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
                    PL_UNISON_OFF, PL_UNISON_MAX);
                nApply = expand_harmony_unison(&s->lastHarmony, uMode,
                                               maxVoices, uNotes, uFactors,
                                               uPans, uRoles);
                if (nApply > maxVoices) nApply = maxVoices;
                if (nApply > PL_MAX_VOICES) nApply = PL_MAX_VOICES;
                if (freezeFollowLive) {
                    int fv;
                    for (fv = 0; fv < nApply; ++fv) {
                        uFactors[fv] = pl_clampf(uFactors[fv]
                                                 * freezeFollowComp,
                                                 PL_FACTOR_MIN, PL_FACTOR_MAX);
                    }
                }
                pl_poly_swap_set_harmony_voices(s->polySwap, nApply,
                                                uNotes, uFactors);
                /* WP-114d: Reiner Pro-Stimme-ADSR-Re-Attack: nur bereits
                 * aktive Slots, deren Zielnote sich aendert (Akkordwechsel,
                 * Live Input / Choir Motion), triggern neu. Gehaltene oder
                 * gerollt angeschlagene Toene laufen ruhig durch. */
                {
                    uint16_t retriggerMask = 0u;
                    int rv;
                    for (rv = 0; rv < nApply; ++rv) {
                        if (rv < s->prevHarmonyCount
                            && s->prevHarmonyNotes[rv] >= 0
                            && uNotes[rv] != s->prevHarmonyNotes[rv])
                            retriggerMask |= (uint16_t)(1u << rv);
                    }
                    if (retriggerMask != 0u)
                        pl_poly_swap_retrigger_harmony_slots(s->polySwap,
                                                             retriggerMask);
                    s->prevHarmonyCount = nApply;
                    for (rv = 0; rv < PL_MAX_VOICES; ++rv)
                        s->prevHarmonyNotes[rv] =
                            (rv < nApply) ? uNotes[rv] : -1;
                }
                pl_poly_swap_set_harmony_pans(s->polySwap, nApply, uPans);
                s->harmonyHeld = 1;
                for (v = 0; v < PL_MAX_VOICES; ++v) {
                    harmonyRolesNow[v] = (v < nApply)
                        ? uRoles[v] : (uint8_t)PL_HROLE_NONE;
                }
            }

            harmonyMaskNow = chordInfo.pcMask;
            harmonyRootNow = chordInfo.rootPc;
            chordRootNow = chordInfo.rootPc;
            chordBassNow = chordInfo.bassPc;
            chordQualityNow = (int)chordInfo.quality;
            chordHeldNow = chordInfo.held;
        } else {
            /* Kein aktiver/gehaltener Akkord: Rollen klickfrei freigeben.
             * Der Dry-Pfad laeuft ueber den normalen Poly-Block weiter.
             * WP-100c: Die Akkord-Pause zaehlt wie eine Stimmpause - nach
             * Ueberschreiten des Legato-Fensters snappt der naechste Akkord. */
            pl_harmony_notify_chord_gap(&s->harmonyState, dtMs,
                (int)floorf(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f));
            if (s->harmonyHeld) {
                pl_poly_swap_clear_harmony_voices(s->polySwap);
                s->harmonyHeld = 0;
            }
            memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
            instance_reset_harmony_prev(s);
        }

        run_held_poly_block(s, in, out, nOut, nSamples);
    } else if (harmonyScaleMode) {
        /* WP-81a: diatonischer Skalen-Harmonizer.
         *
         * Die Stimmen folgen der erkannten Eingangstonhoehe; beim kurzen
         * Verlust der Stimme (Konsonant/Pause) bleibt die letzte Rastung
         * stehen, damit die Harmonien nicht springen. CC1/Aftertouch wirken
         * wie in FREE/REFERENCE auf alle Rollen. */
        const int   key      = pl_clamp((int)(bget(s, PL_PARAM_HARMONY_KEY)
                                              + 0.5f), 0, 11);
        const int   scaleIdx = pl_clamp((int)(bget(s, PL_PARAM_HARMONY_SCALE)
                                              + 0.5f), 0, 11);
        const int   voicing  = pl_clamp((int)(bget(s, PL_PARAM_HARMONY_VOICING)
                                              + 0.5f), 0,
                                        PL_HVOICE_COUNT - 1);
        const float snapPct  = pl_clampf(bget(s, PL_PARAM_HARMONY_TRACK),
                                         0.0f, 100.0f);
        const float pullSec  = pl_clampf(bget(s, PL_PARAM_HARMONY_PULL_SEC),
                                         0.0f, 4.0f);
        const int   avoidLead = bget(s, PL_PARAM_HARMONY_AVOID_LEAD) > 0.5f;
        const int   maxVoices = pl_clamp((int)(bget(s, PL_PARAM_MAX_VOICES)
                                              + 0.5f), 1, PL_MAX_VOICES);
        const float motionPct = pl_clampf(bget(s, PL_PARAM_HARMONY_MOTION),
                                          0.0f, 100.0f);
        const float a4 = (bget(s, PL_PARAM_A4) > 0.0f)
                       ? bget(s, PL_PARAM_A4) : 440.0f;
        const float semis = block_semitones(s) + pl_bend_get_semis(&s->bend);
        const uint16_t mask = pl_harmony_scale_mask(key,
                                (PL_HarmonyScale)scaleIdx);
        uint8_t slots[PL_HARMONY_MAX_CUSTOM_SLOTS];
        PL_HarmonyConfig hcfg;
        int k, v, nApply;
        int harmonyReset = doPanic;
        float dtMs;
        int voicedNow;
        float inputMidiF;

        for (k = 0; k < PL_HARMONY_MAX_CUSTOM_SLOTS; ++k) {
            slots[k] = (uint8_t)pl_clamp(
                (int)(bget(s, pl_params_harmony_slot_id(k))
                      + 0.5f), 0, PL_HSLOT_COUNT - 1);
        }

        pl_poly_swap_set_dry_wet(s->polySwap,
                                 bget(s, PL_PARAM_DRY_WET) * 0.01f);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);

        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
                harmonyReset = 1;
            else if (instance_forward_midi_expr(s, &sel[k])) {
                /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
            }
        }
        if (harmonyReset) {
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
            pl_harmony_reset(&s->harmonyState);
            memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
            instance_reset_harmony_prev(s);
        }

        /* WP-81e/WP-92b: kein Engine-Faktor-Glide im Harmony-Modus. Der
         * Glide (Dauer = `glideMs`, 0 = sofort; gesteuert von
         * `portamentoMode`) laeuft auf der Zieltonhoehe in pl_harmony; die
         * Faktoren folgen der LIVE-Stimme blockweise ohne Zacken. Beim
         * Verlassen des Modus wird der Nutzer-Glide wiederhergestellt
         * (Cleanup oben), damit die Altmodi 0..3 bit-identisch bleiben. */
        pl_poly_swap_set_glide_ms(s->polySwap, 0.0f);

        /* Blockdauer (ms) und Stimmlage fuer die Noten-Entprellung. */
        dtMs = (s->sampleRate > 0.0)
            ? (1000.0f * (float)nSamples / (float)s->sampleRate) : 2.67f;
        voicedNow = (s->frame.voiced && s->frame.f0 > 0.0f
                     && isfinite(s->frame.f0)) ? 1 : 0;
        if (!voicedNow && freezeFollowLive != 0) {
            float fallbackF0 = s->freezeLiveLastF0;
            if (!(fallbackF0 > 20.0f) || !isfinite(fallbackF0))
                fallbackF0 = s->freezeCapturedF0;
            inputMidiF = 69.0f + 12.0f * log2f(fallbackF0 / a4);
            voicedNow = 1;
        } else if (voicedNow) {
            inputMidiF = 69.0f + 12.0f * log2f(s->frame.f0 / a4);
        } else if (s->harmonyState.initialized) {
            inputMidiF = (float)s->harmonyState.lockedMidi;
        } else {
            inputMidiF = 60.0f;
        }

        memset(&hcfg, 0, sizeof(hcfg));
        hcfg.gridMask = mask;
        hcfg.rootPc = key;
        hcfg.bassPc = -1;
        hcfg.isChordGrid = 0;
        hcfg.voicing = (PL_HarmonyVoicing)voicing;
        memcpy(hcfg.customSlots, slots, sizeof(slots));
        hcfg.snapPct = snapPct;
        hcfg.pullSec = pullSec;
        hcfg.avoidLead = avoidLead;
        hcfg.glideMs = bget(s, PL_PARAM_GLIDE_MS);
        /* WP-92b/WP-100c: Portamento gilt auch fuer Scale/MIDI Chord.
         * floorf wegen negativem Off-Wert (-1). */
        hcfg.portamentoMode =
            (int)floorf(bget(s, PL_PARAM_PORTAMENTO_MODE) + 0.5f);
        hcfg.motionPct = motionPct;
        hcfg.maxVoices = maxVoices;
        pl_harmony_resolve_ex(&s->harmonyState, inputMidiF, &hcfg, dtMs,
                              voicedNow, &s->lastHarmony);

        if (!s->harmonyState.initialized) {
            /* Noch keine stabile Note (Onset-Entprellung ~24 ms): neutrale
             * 1.0-Faktoren auf den Rollen-Slots, damit die Anzeige steht und
             * die Stimmen beim ersten Ton ohne Sprung uebernehmen. */
            int nslot = pl_harmony_voicing_voice_count_ex(
                            (PL_HarmonyVoicing)voicing, slots);
            if (nslot > maxVoices) nslot = maxVoices;
            if (nslot > PL_MAX_VOICES) nslot = PL_MAX_VOICES;
            memset(&s->lastHarmony, 0, sizeof(s->lastHarmony));
            s->lastHarmony.nVoices = nslot;
            s->lastHarmony.activeMask = mask;
            for (v = 0; v < nslot; ++v) {
                s->lastHarmony.targetMidi[v] = 69;
                s->lastHarmony.factor[v] = 1.0f;
                s->lastHarmony.role[v] = PL_HROLE_NONE;
            }
        }

        {
            int uNotes[PL_MAX_VOICES];
            float uFactors[PL_MAX_VOICES];
            float uPans[PL_MAX_VOICES];
            uint8_t uRoles[PL_MAX_VOICES];
            const int uMode = pl_clamp(
                (int)(bget(s, PL_PARAM_VOICE_UNISON) + 0.5f),
                PL_UNISON_OFF, PL_UNISON_MAX);
            nApply = expand_harmony_unison(&s->lastHarmony, uMode,
                                           maxVoices, uNotes, uFactors,
                                           uPans, uRoles);
            if (nApply > maxVoices) nApply = maxVoices;
            if (nApply > PL_MAX_VOICES) nApply = PL_MAX_VOICES;
            if (freezeFollowLive) {
                int fv;
                for (fv = 0; fv < nApply; ++fv) {
                    uFactors[fv] = pl_clampf(uFactors[fv]
                                             * freezeFollowComp,
                                             PL_FACTOR_MIN, PL_FACTOR_MAX);
                }
            }
            pl_poly_swap_set_harmony_voices(s->polySwap, nApply,
                                            uNotes, uFactors);
            /* WP-114d: ADSR-Re-Attack nur fuer bereits aktive Slots, deren
             * Zielnote sich geaendert hat (Live Input / Choir Motion). */
            {
                uint16_t retriggerMask = 0u;
                int rv;
                if (s->harmonyState.initialized != 0) {
                    for (rv = 0; rv < nApply; ++rv) {
                        if (rv < s->prevHarmonyCount
                            && s->prevHarmonyNotes[rv] >= 0
                            && uNotes[rv] != s->prevHarmonyNotes[rv])
                            retriggerMask |= (uint16_t)(1u << rv);
                    }
                }
                if (retriggerMask != 0u)
                    pl_poly_swap_retrigger_harmony_slots(s->polySwap,
                                                         retriggerMask);
                s->prevHarmonyCount = nApply;
                for (rv = 0; rv < PL_MAX_VOICES; ++rv)
                    s->prevHarmonyNotes[rv] =
                        (rv < nApply) ? uNotes[rv] : -1;
            }
            pl_poly_swap_set_harmony_pans(s->polySwap, nApply, uPans);
            s->harmonyHeld = 1;
            for (v = 0; v < PL_MAX_VOICES; ++v) {
                harmonyRolesNow[v] = (v < nApply)
                    ? uRoles[v] : (uint8_t)PL_HROLE_NONE;
            }
        }

        harmonyMaskNow = mask;
        harmonyRootNow = key;

        run_held_poly_block(s, in, out, nOut, nSamples);
    } else if (fixedStackMode) {
        /* WP-99: Fixed Stack - freier Stimmenstapel mit festen Halbton-
         * Offsets, audio-getrieben wie FREE und ohne jeden Bezug zur
         * Tonhoehenerkennung. Master-Pitch und Pitch-Bend transponieren
         * alle Stimmen gemeinsam; Glide wirkt auf den Master-Offset. */
        const int maxVoices = pl_clamp((int)(bget(s, PL_PARAM_MAX_VOICES)
                                             + 0.5f), 1, PL_MAX_VOICES);
        const int fillToMax = bget(s, PL_PARAM_STACK_FILL) > 0.5f;
        const float semis = block_semitones(s) + pl_bend_get_semis(&s->bend)
                          + (freezeFollowLive ? freezeFollowSemis : 0.0f);
        int slots8[PL_STACK_MAX_SLOTS];
        int stackOffsets[PL_MAX_VOICES];
        int stackNotes[PL_MAX_VOICES];
        float stackFactors[PL_MAX_VOICES];
        float stackPans[PL_MAX_VOICES];
        int k, nApply;
        int stackReset = doPanic;

        /* Negative Offsets brauchen echtes Runden: (int)(-25 + 0.5) waere
         * in C -24 (Trunkierung Richtung Null) und wuerde "Off" aktiv machen. */
        for (k = 0; k < PL_STACK_MAX_SLOTS; ++k)
            slots8[k] = (int)floorf(
                bget(s, (PL_ParamId)(PL_PARAM_STACK_SLOT_1 + k)) + 0.5f);

        pl_poly_swap_set_dry_wet(s->polySwap,
                                 bget(s, PL_PARAM_DRY_WET) * 0.01f);
        pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);
        pl_poly_swap_set_glide_ms(s->polySwap, bget(s, PL_PARAM_GLIDE_MS));

        /* Panik/All-Notes-Off + Mod-Wheel/Aftertouch wie in FREE. */
        for (k = 0; k < nSel; ++k) {
            if (sel[k].type == PL_MIDIIN_ALL_NOTES_OFF)
                stackReset = 1;
            else if (instance_forward_midi_expr(s, &sel[k])) {
                /* Mod-Wheel/Aftertouch an die Stimmen weitergegeben. */
            }
        }
        if (stackReset) {
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
            s->harmonyHeld = 0;
        }

        nApply = resolve_fixed_stack(slots8, fillToMax, maxVoices,
                                     stackOffsets, stackNotes,
                                     stackFactors, stackPans);
        if (nApply > 0) {
            pl_poly_swap_set_harmony_voices(s->polySwap, nApply,
                                            stackNotes, stackFactors);
            pl_poly_swap_set_harmony_pans(s->polySwap, nApply, stackPans);
            if (pl_bend_is_active(&s->bend))
                pl_poly_swap_snap_factors(s->polySwap);
            s->harmonyHeld = 1;
        } else if (s->harmonyHeld) {
            /* Alle acht Slots Off: Wet-Bus sauber verstummen lassen. */
            pl_poly_swap_clear_harmony_voices(s->polySwap);
            pl_poly_swap_clear_harmony_pans(s->polySwap);
            s->harmonyHeld = 0;
        }

        run_held_poly_block(s, in, out, nOut, nSamples);
    } else if (polyMode || monoPolyMode) {
        struct PolyEv { int off; int type; int note; int vel; };
        struct PolyEv pev[PL_INSTANCE_MAX_IN_EVENTS];
        int npev = 0;
        const int lastOff = pl_max(0, nSamples - 1);
        int k;

        /* WP-30.2: Dry/Wet blocklokal vorrangig an die Poly-Mischung.
         * WP-118: Pitch Snap/Pull blocklokal an die Engine (MIDI Mono/Poly). */
        if (s->polySwap != NULL) {
            pl_poly_swap_set_dry_wet(s->polySwap,
                                     bget(s, PL_PARAM_DRY_WET) * 0.01f);
            pl_poly_swap_set_pitch_snap(s->polySwap,
                                        bget(s, PL_PARAM_HARMONY_TRACK));
            pl_poly_swap_set_pitch_pull(s->polySwap,
                                        bget(s, PL_PARAM_HARMONY_PULL_SEC));
        }

        for (k = 0; k < nSel && npev < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
            const PL_MidiInEvent* e = &sel[k];
            int off = pl_clamp(e->sampleOffset, 0, lastOff);
            if (e->type == PL_MIDIIN_NOTE_ON) {
                pev[npev].off = off; pev[npev].type = 1;
                pev[npev].note = e->note; pev[npev].vel = e->velocity; ++npev;
            } else if (e->type == PL_MIDIIN_NOTE_OFF) {
                pev[npev].off = off; pev[npev].type = 2;
                pev[npev].note = e->note; pev[npev].vel = 0; ++npev;
            } else if (e->type == PL_MIDIIN_ALL_NOTES_OFF) {
                pev[npev].off = off; pev[npev].type = 3;
                pev[npev].note = -1; pev[npev].vel = 0; ++npev;
            } else if (e->type == PL_MIDIIN_SUSTAIN) {
                pev[npev].off = off; pev[npev].type = 4;
                pev[npev].note = -1;
                pev[npev].vel = (e->value >= 64) ? 127 : 0; ++npev;
            } else if (e->type == PL_MIDIIN_MOD_WHEEL) {
                pev[npev].off = off; pev[npev].type = 5;
                pev[npev].note = -1;
                pev[npev].vel = pl_clamp(e->value, 0, 127); ++npev;
            } else if (e->type == PL_MIDIIN_CHANNEL_PRESSURE) {
                pev[npev].off = off; pev[npev].type = 6;
                pev[npev].note = -1;
                pev[npev].vel = pl_clamp(e->value, 0, 127); ++npev;
            } else if (e->type == PL_MIDIIN_POLY_AFTERTOUCH) {
                pev[npev].off = off; pev[npev].type = 7;
                pev[npev].note = e->note;
                pev[npev].vel = pl_clamp(e->value, 0, 127); ++npev;
            }
        }

        {
            const float snapPct = pl_clampf(bget(s, PL_PARAM_HARMONY_TRACK),
                                            0.0f, 100.0f);
            const float liveFollowWeight = (freezeFollowLive
                                            && s->frame.reference == PL_REF_SNAP_TO_NOTE
                                            && snapPct < 99.5f)
                                           ? (1.0f - snapPct * 0.01f) : 0.0f;
            const float semis = block_semitones(s)
                              + pl_bend_get_semis(&s->bend)
                              + liveFollowWeight * freezeFollowSemis;
            pl_poly_swap_set_pitch_offset_semitones(s->polySwap, semis);
            if (pl_bend_is_active(&s->bend))
                pl_poly_swap_snap_factors(s->polySwap);
        }

        {
            const int effCh = pl_min(nOut, s->polyChannels);
            const float* segIn[2]  = { NULL, NULL };
            float* segOut[2] = { NULL, NULL };
            int pos = 0;
            int e;
            const float* monoIn = engMonoIn;

            if (monoIn == NULL) {
                if (s->monoScratch != NULL && s->monoScratchCap >= nSamples) {
                    int i;
                    for (i = 0; i < nSamples; ++i)
                        s->monoScratch[i] = in[0][i];
                    monoIn = s->monoScratch;
                } else {
                    monoIn = in[0];
                }
            }

            for (e = 0; e < npev; ++e) {
                const int off = pev[e].off;
                int len, ch;

                if (off > pos) {
                    len = off - pos;
                    for (ch = 0; ch < effCh; ++ch) {
                        segIn[ch]  = (ch == 0) ? (monoIn + pos) : NULL;
                        segOut[ch] = out[ch] + pos;
                    }
                    if (effCh > 1)
                        segIn[1] = NULL;
                    if (freezeActiveNow != 0 && s->polySwap != NULL
                        && s->liveDryScratch != NULL
                        && s->liveDryScratchCap >= nSamples) {
                        pl_poly_swap_set_dry_override(s->polySwap,
                            s->liveDryScratch + pos, len);
                    }
                    engine_process(s,
                        (const float* const*)segIn, segOut, effCh, len);
                    pos = off;
                }
                if (pev[e].type == 5) {
                    pl_poly_swap_set_mod_wheel(s->polySwap,
                        (float)pev[e].vel / 127.0f);
                } else if (pev[e].type == 6) {
                    pl_poly_swap_set_channel_pressure(s->polySwap,
                        (float)pev[e].vel / 127.0f);
                } else if (pev[e].type == 7) {
                    pl_poly_swap_set_poly_aftertouch(s->polySwap, pev[e].note,
                        (float)pev[e].vel / 127.0f);
                } else if (monoPolyMode) {
                    /* WP-49: Ein-Stimmen-Spielverhalten mit Notenstapel.
                     * Note-On legt die Note oben auf den Stapel, Note-Off
                     * entfernt sie wieder. Der oberste noch gehaltene Ton
                     * klingt; ein Wechsel stimmt die LAUFENDE Stimme um
                     * (keine neue Stimme, keine 20-ms-Verdraengungsblende,
                     * kein erneutes 85-ms-Einschwingen) - die Schnelligkeit
                     * bestimmt die Glide-Glaettung (glideMs). */
                    if (pev[e].type == 1) {
                        const int n = pev[e].note;
                        if (n >= 0 && n < 128) {
                            if (s->polySustained[n])
                                s->polySustained[n] = 0;
                            s->polyKeyDown[n] = 1;
                            mono_stack_push(s, n);
                            mono_stack_apply(s, pev[e].vel);
                        }
                    } else if (pev[e].type == 2) {
                        const int n = pev[e].note;
                        if (n >= 0 && n < 128) {
                            if (s->polySustainDown) {
                                /* Pedal: Note bleibt im Stapel, nur die Taste
                                 * ist losgelassen. */
                                if (s->polyKeyDown[n]) {
                                    s->polyKeyDown[n] = 0;
                                    s->polySustained[n] = 1;
                                }
                            } else {
                                s->polyKeyDown[n] = 0;
                                s->polySustained[n] = 0;
                                /* Note-Off einer NICHT oben liegenden Note
                                 * entfernt sie nur aus dem Stapel; der Klang
                                 * bleibt unveraendert. */
                                mono_stack_remove(s, n);
                                mono_stack_apply(s, 100);
                            }
                        }
                    } else if (pev[e].type == 4) {
                        const int on = (pev[e].vel >= 64) ? 1 : 0;
                        if (s->polySustainDown && !on) {
                            int n;
                            for (n = 0; n < 128; ++n) {
                                if (s->polySustained[n]) {
                                    s->polySustained[n] = 0;
                                    mono_stack_remove(s, n);
                                }
                            }
                            mono_stack_apply(s, 100);
                        }
                        s->polySustainDown = on;
                    } else {
                        /* Panik/All-Notes-Off: Stapel leeren, Stimme stumm -
                         * der naechste Ton ist danach wieder spielbar. */
                        pl_poly_swap_all_notes_off(s->polySwap);
                        pl_bend_reset(&s->bend);
                        instance_clear_poly_keys(s);
                        mono_stack_clear(s);
                        s->monoPolyPlayedNote = -1;
                    }
                } else if (pev[e].type == 1) {
                    const int n = pev[e].note;
                    if (n >= 0 && n < 128 && !s->polyKeyDown[n]) {
                        s->polyKeyDown[n] = 1;
                        if (s->polySustained[n])
                            s->polySustained[n] = 0;
                        else
                            s->polySounding++;
                    }
                    pl_poly_swap_note_on(s->polySwap, n, pev[e].vel);
                } else if (pev[e].type == 2) {
                    const int n = pev[e].note;
                    if (n >= 0 && n < 128) {
                        if (s->polySustainDown) {
                            if (s->polyKeyDown[n]) {
                                s->polyKeyDown[n] = 0;
                                s->polySustained[n] = 1;
                            }
                        } else {
                            if (s->polyKeyDown[n]) {
                                s->polyKeyDown[n] = 0;
                                s->polySounding--;
                            } else if (s->polySustained[n]) {
                                s->polySustained[n] = 0;
                                s->polySounding--;
                            }
                            pl_poly_swap_note_off(s->polySwap, n);
                        }
                    }
                } else if (pev[e].type == 4) {
                    const int on = (pev[e].vel >= 64) ? 1 : 0;
                    if (s->polySustainDown && !on) {
                        int n;
                        for (n = 0; n < 128; ++n) {
                            if (s->polySustained[n]) {
                                s->polySustained[n] = 0;
                                if (s->polySounding > 0)
                                    s->polySounding--;
                                pl_poly_swap_note_off(s->polySwap, n);
                            }
                        }
                    }
                    s->polySustainDown = on;
                } else {
                    pl_poly_swap_all_notes_off(s->polySwap);
                    pl_bend_reset(&s->bend);
                    instance_clear_poly_keys(s);
                    s->polySounding = 0;
                }
            }
            if (pos < nSamples) {
                int len = nSamples - pos;
                int ch;
                for (ch = 0; ch < effCh; ++ch) {
                    segIn[ch]  = (ch == 0) ? (monoIn + pos) : NULL;
                    segOut[ch] = out[ch] + pos;
                }
                if (effCh > 1)
                    segIn[1] = NULL;
                if (freezeActiveNow != 0 && s->polySwap != NULL
                    && s->liveDryScratch != NULL
                    && s->liveDryScratchCap >= nSamples) {
                    pl_poly_swap_set_dry_override(s->polySwap,
                        s->liveDryScratch + pos, len);
                }
                engine_process(s,
                    (const float* const*)segIn, segOut, effCh, len);
            }

            {
                int ch;
                for (ch = effCh; ch < nOut; ++ch)
                    if (out[ch] != NULL)
                        memset(out[ch], 0, (size_t)nSamples * sizeof(float));
            }
        }
    } else {
        /* WP-46 Schritt 6: Der Poly-Pool ist nicht bereit (vor prepare() oder
         * nach einem fehlgeschlagenen Aufbau). Es gibt keinen Codec-
         * Ersatzpfad mehr: gesaeuberter Dry-Durchgriff (run_dry_fallback).
         * Kein NaN, kein Absturz, keine Allokation, kein Lock. Ereignisse
         * werden in diesem Zustand nicht interpretiert. */
        run_dry_fallback(in, out, nIn, nOut, nSamples);
    }

    /* ---- P4: Latenz-kompensierte MIDI-Events in den Ausgang ---- */
    if (doPanic && s->midiOut != NULL) {
        PL_MidiEvent pev[8];
        const int np = pl_midi_out_panic(s->midiOut, pev, 8);
        int k;
        if (s->midiDelay != NULL)
            pl_midi_delay_reset(s->midiDelay);
        for (k = 0; k < np; ++k)
            add_out_event(outEvents, maxOutEvents, nOutEvents,
                          nSamples, 0, &pev[k]);
        atomic_store_explicit(&s->uiMidiNote, -1, memory_order_relaxed);
        atomic_store_explicit(&s->uiBend14, 8192, memory_order_relaxed);
    }

    /* WP-114/WP-114b: Freeze-Telemetrie fuer die UI spiegeln (entspannte
     * Atomics; Wellenform nur bei Aufnahme oder Zustandswechsel, mit
     * monotonic waveSeq als Snapshot-Guard). */
    if (s->freeze != NULL) {
        const int stNow = pl_freeze_get_state(s->freeze);
        atomic_store_explicit(&s->uiFreezeState, stNow,
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezeLoopSec,
                              pl_freeze_get_loop_sec(s->freeze),
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezePlayPos01,
                              pl_freeze_get_play_pos01(s->freeze),
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezePlayPos2,
                              pl_freeze_get_play_pos2(s->freeze),
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezeNormGain,
                              pl_freeze_get_norm_gain(s->freeze),
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezeXfadeEffMs,
                              pl_freeze_get_xfade_eff_ms(s->freeze),
                              memory_order_relaxed);
        atomic_store_explicit(&s->uiFreezeCapturedF0,
                              s->freezeCapturedF0, memory_order_relaxed);

        if (stNow == PL_FREEZE_STATE_RECORDING
            || stNow != s->prevFreezeState) {
            float wmin[PL_FREEZE_WAVE_BINS];
            float wmax[PL_FREEZE_WAVE_BINS];
            uint32_t seq;
            int wi;
            (void)pl_freeze_get_waveform(s->freeze, wmin, wmax,
                                         PL_FREEZE_WAVE_BINS);
            seq = atomic_load_explicit(&s->uiWaveSeq, memory_order_relaxed);
            atomic_store_explicit(&s->uiWaveSeq, seq + 1u,
                                  memory_order_release);
            PL_FENCE_RELEASE();
            for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
                atomic_store_explicit(&s->uiFreezeWaveMin[wi], wmin[wi],
                                      memory_order_relaxed);
                atomic_store_explicit(&s->uiFreezeWaveMax[wi], wmax[wi],
                                      memory_order_relaxed);
            }
            PL_FENCE_RELEASE();
            atomic_store_explicit(&s->uiWaveSeq, seq + 2u,
                                  memory_order_release);
        }
        s->prevFreezeState = stNow;
    } else {
        s->prevFreezeState = PL_FREEZE_STATE_LIVE;
    }

    /* WP-34: Bei Event-Verlust (Eingangspuffer-Ueberlauf) zusaetzlich die
     * Poly-Stimmen und den Bend hart zuruecksetzen. Die Panik oben beendet nur
     * die MIDI-Out-Note; ohne diesen Schritt koennten im Poly-Modus Stimmen
     * klingen, deren Note-On/Off verworfen wurde. */
    if (evDropped > 0 && s->polySwap != NULL) {
        pl_poly_swap_all_notes_off(s->polySwap);
        pl_bend_reset(&s->bend);
        instance_clear_poly_keys(s);
        s->polySounding = 0;
        s->polySustainDown = 0;
        /* WP-49: Bei Event-Verlust ist der Notenstapel des Ein-Stimmen-Modus
         * nicht mehr vertrauenswuerdig - leeren, damit keine Geister-Note
         * weiterklingt. */
        if (monoPolyMode) {
            mono_stack_clear(s);
            s->monoPolyPlayedNote = -1;
        }
        /* FREE/REFERENCE duerfen nach einem Event-Ueberlauf nicht verstummen:
         * die Haltenote wird sofort wieder gesetzt (kein Block Aussetzer). */
        if ((freeMode || refPolyMode) && s->freeHeld)
            pl_poly_swap_hold_note(s->polySwap, s->freeHeldNote);
    }

    if (s->midiDelay != NULL) {
        PL_MidiEvent outEvs[64];
        int offsets[64];
        const int nDel = pl_midi_delay_pop(s->midiDelay, s->absSample,
                                           nSamples, outEvs, offsets, 64);
        int k;
        for (k = 0; k < nDel; ++k)
            add_out_event(outEvents, maxOutEvents, nOutEvents,
                          nSamples, offsets[k], &outEvs[k]);
    }

    s->absSample += nSamples;

    /* ---- P5/P6: UI-Anzeige ---- */
    /* WP-118b: Detektor-f0 und Stimmen-Faktoren werden im selben
     * Seqlock-Schnappschuss veroeffentlicht, damit die UI nie neues uiF0 mit
     * dem uiVoiceFactor des Vorgaengerblocks kombiniert. */
    uiSeq0 = atomic_load_explicit(&s->uiSeq, memory_order_relaxed);
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 1u, memory_order_relaxed);
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiF0, s->frame.f0, memory_order_relaxed);
    atomic_store_explicit(&s->uiConfidence, s->frame.confidence,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiDetectedNote, s->frame.midiNote,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiCents, s->frame.cents,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiVoiced, s->frame.voiced ? 1 : 0,
                          memory_order_relaxed);
    if (polyMode || freeMode || refPolyMode || monoPolyMode
        || harmonyScaleMode || harmonyChordMode || fixedStackMode) {
        int v;
        /* MIDI_POLY meldet wie bisher 1.0 (der Faktor steckt in den Stimmen).
         * FREE, REFERENCE und MIDI_MONO melden den tatsaechlich geglaetteten
         * Faktor der einen wirksamen Stimme - das ist der Wert, den der
         * Hoerer als Verschiebung hoert. */
        atomic_store_explicit(&s->uiEffectiveFactor,
            (freeMode || refPolyMode || monoPolyMode || harmonyScaleMode
             || harmonyChordMode || fixedStackMode)
                ? pl_poly_swap_voice_smoothed_factor(s->polySwap, 0)
                : 1.0f,
            memory_order_relaxed);
        atomic_store_explicit(&s->uiActiveVoices,
            pl_poly_swap_active_voices(s->polySwap), memory_order_relaxed);
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            atomic_store_explicit(&s->uiVoiceNote[v],
                pl_poly_swap_voice_note(s->polySwap, v), memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceState[v],
                pl_poly_swap_voice_state(s->polySwap, v), memory_order_relaxed);
            atomic_store_explicit(&s->uiVoiceFactor[v],
                pl_poly_swap_voice_factor(s->polySwap, v), memory_order_relaxed);
        }
        /* WP-82/WP-99d: Humanize-Telemetrie je Stimme (reine Anzeige). */
        {
            float humCents[PL_HUMANIZE_MAX_VOICES];
            float humDelay[PL_HUMANIZE_MAX_VOICES];
            float humFormant[PL_HUMANIZE_MAX_VOICES];
            float humGain[PL_HUMANIZE_MAX_VOICES];
            pl_poly_swap_get_humanize_telemetry(s->polySwap, humCents, humDelay,
                                                humFormant, humGain);
            for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
                atomic_store_explicit(&s->uiVoiceHumCents[v], humCents[v],
                                      memory_order_relaxed);
                atomic_store_explicit(&s->uiVoiceHumDelayMs[v], humDelay[v],
                                      memory_order_relaxed);
                atomic_store_explicit(&s->uiVoiceHumFormantPct[v],
                                      humFormant[v], memory_order_relaxed);
                atomic_store_explicit(&s->uiVoiceHumGain[v], humGain[v],
                                      memory_order_relaxed);
            }
        }
        /* WP-DPF-UI: X-Ray-Telemetrie (nur Anzeige). */
        atomic_store_explicit(&s->uiBbHarmRms,
            pl_poly_swap_bb_harm_rms(s->polySwap), memory_order_relaxed);
        atomic_store_explicit(&s->uiBbPercRms,
            pl_poly_swap_bb_perc_rms(s->polySwap), memory_order_relaxed);
        atomic_store_explicit(&s->uiLpcBurstGain,
            pl_poly_swap_voice_burst_gain(s->polySwap, 0), memory_order_relaxed);
        atomic_store_explicit(&s->uiAgcGain,
            pl_poly_swap_agc_gain(s->polySwap), memory_order_relaxed);
        atomic_store_explicit(&s->uiTransientEnv,
            pl_poly_swap_tb_env_peak(s->polySwap), memory_order_relaxed);
        /* MIDI_MONO behaelt seine UI-Notenanziege (zuletzt gespielte Note);
         * MIDI_POLY bleibt wie bisher -1 (Anzeige kommt aus den Stimmen). */
        atomic_store_explicit(&s->uiPlayedNote,
            monoPolyMode ? s->monoPolyPlayedNote : -1,
            memory_order_relaxed);
    } else {
        /* Pool nicht bereit (Dry-Fallback): neutraler Faktor, keine Note. */
        atomic_store_explicit(&s->uiEffectiveFactor, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&s->uiPlayedNote, -1, memory_order_relaxed);
        atomic_store_explicit(&s->uiBbHarmRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&s->uiBbPercRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&s->uiLpcBurstGain, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&s->uiAgcGain, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&s->uiTransientEnv, 0.0f, memory_order_relaxed);
        instance_reset_ui_humanize_atomics(s);
    }
    PL_FENCE_RELEASE();
    atomic_store_explicit(&s->uiSeq, uiSeq0 + 2u, memory_order_relaxed);

    /* WP-81a: Skalen-/Rollen-Telemetrie (entspannte Atomics, reine Anzeige).
     * Ausserhalb des Scale-Modus bleiben Maske und Rollen null. */
    atomic_store_explicit(&s->uiHarmonyMask, (int)harmonyMaskNow,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiHarmonyRoot, harmonyRootNow,
                          memory_order_relaxed);
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; ++v)
            atomic_store_explicit(&s->uiHarmonyRole[v],
                                  (int)harmonyRolesNow[v],
                                  memory_order_relaxed);
    }
    /* WP-81b: Akkord-Telemetrie (nur MIDI-Chord-Modus, sonst -1/0). */
    atomic_store_explicit(&s->uiChordRootPc, chordRootNow,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiChordBassPc, chordBassNow,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiChordQuality, chordQualityNow,
                          memory_order_relaxed);
    atomic_store_explicit(&s->uiChordHeld, chordHeldNow,
                          memory_order_relaxed);

    return 0;
}

/* Audio-Thread: uebernimmt einen parallel erfolgten resync/state_load aus den
 * atomaren param[]-Spiegeln, falls seit dem letzten begin_block() ein
 * Resync-Zaehler gestiegen ist. Kein Lock, keine Allokation. */
static void sync_block_from_resync(PL_Instance* s)
{
    uint32_t seq = atomic_load_explicit(&s->resyncSeq, memory_order_acquire);
    int i;
    if (seq == s->seenResyncSeq)
        return;
    for (i = 0; i < PL_PARAM_COUNT; ++i)
        s->block.value[i] = atomic_load_explicit(&s->param[i],
                                                 memory_order_relaxed);
    s->seenResyncSeq = seq;
}

/* Oeffentlicher Audio-Einstieg. Regulaere Host-Bloecke (nSamples <=
 * maxBlock/Scratch-Limit) laufen ohne Zusatzaufwand durch den bisherigen
 * Pfad (bit-identisch). Groessere Bloeke eines direkten C-Aufrufers werden
 * in sichere Teilstuecke zerlegt, damit kein Scratch-Puffer ueberlesen oder
 * ueberschrieben wird. Keine Allokation, nur feste Stack-Arrays. */
int pl_instance_process(PL_Instance* s,
                        const float* const* in, float* const* out,
                        int nIn, int nOut, int nSamples,
                        const PL_MidiInEvent* inEvents, int nInEvents,
                        PL_MidiOutEvent* outEvents, int maxOutEvents,
                        int* nOutEvents)
{
    int chunkCap;
    int pos;
    int nOutTotal = 0;

    if (nOutEvents != NULL)
        *nOutEvents = 0;

    if (s == NULL || nSamples <= 0 || in == NULL || out == NULL)
        return instance_process_chunk(s, in, out, nIn, nOut, nSamples,
                                      inEvents, nInEvents, outEvents,
                                      maxOutEvents, nOutEvents);
    if (inEvents == NULL)
        nInEvents = 0;

    sync_block_from_resync(s);

    /* Kleinstes internes Pufferlimit: maxBlock und alle Scratch-Puffer. */
    chunkCap = s->maxBlock;
    if (chunkCap > 0) {
        if (s->monoScratchCap > 0 && s->monoScratchCap < chunkCap)
            chunkCap = s->monoScratchCap;
        if (s->freezeScratchCap > 0 && s->freezeScratchCap < chunkCap)
            chunkCap = s->freezeScratchCap;
        if (s->liveDryScratchCap > 0 && s->liveDryScratchCap < chunkCap)
            chunkCap = s->liveDryScratchCap;
    }
    if (chunkCap <= 0 || nSamples <= chunkCap)
        return instance_process_chunk(s, in, out, nIn, nOut, nSamples,
                                      inEvents, nInEvents, outEvents,
                                      maxOutEvents, nOutEvents);

    pos = 0;
    while (pos < nSamples) {
        const int chunk = (nSamples - pos < chunkCap)
                        ? (nSamples - pos) : chunkCap;
        const float* inChunk[PL_INSTANCE_MAX_CHANNELS];
        float* outChunk[PL_INSTANCE_MAX_CHANNELS];
        PL_MidiInEvent chunkIn[PL_INSTANCE_MAX_IN_EVENTS];
        PL_MidiOutEvent chunkOut[PL_INSTANCE_MAX_OUT_EVENTS];
        int nChunkIn = 0;
        int nChunkOut = 0;
        int maxChunkOut;
        int chIn, chOut, ch, k;

        chIn = (nIn > PL_INSTANCE_MAX_CHANNELS)
             ? PL_INSTANCE_MAX_CHANNELS : ((nIn > 0) ? nIn : 0);
        chOut = (nOut > PL_INSTANCE_MAX_CHANNELS)
              ? PL_INSTANCE_MAX_CHANNELS : ((nOut > 0) ? nOut : 0);
        for (ch = 0; ch < PL_INSTANCE_MAX_CHANNELS; ++ch) {
            inChunk[ch] = NULL;
            outChunk[ch] = NULL;
        }
        for (ch = 0; ch < chIn; ++ch) {
            if (in[ch] != NULL)
                inChunk[ch] = in[ch] + pos;
        }
        for (ch = 0; ch < chOut; ++ch) {
            if (out[ch] != NULL)
                outChunk[ch] = out[ch] + pos;
        }

        for (k = 0; k < nInEvents
                    && nChunkIn < PL_INSTANCE_MAX_IN_EVENTS; ++k) {
            int so = inEvents[k].sampleOffset;
            if (so < 0) so = 0;
            if (so >= nSamples) so = nSamples - 1;
            if (so >= pos && so < pos + chunk) {
                int rel = so - pos;
                if (rel < 0) rel = 0;
                if (rel >= chunk) rel = chunk - 1;
                chunkIn[nChunkIn] = inEvents[k];
                chunkIn[nChunkIn].sampleOffset = rel;
                ++nChunkIn;
            }
        }

        maxChunkOut = (outEvents != NULL) ? (maxOutEvents - nOutTotal) : 0;
        if (maxChunkOut < 0)
            maxChunkOut = 0;
        if (maxChunkOut > PL_INSTANCE_MAX_OUT_EVENTS)
            maxChunkOut = PL_INSTANCE_MAX_OUT_EVENTS;

        instance_process_chunk(s, (const float* const*)inChunk, outChunk,
                               nIn, nOut, chunk,
                               (nChunkIn > 0) ? chunkIn : NULL, nChunkIn,
                               (outEvents != NULL) ? chunkOut : NULL,
                               maxChunkOut, &nChunkOut);

        for (k = 0; k < nChunkOut && nOutTotal < maxOutEvents; ++k) {
            chunkOut[k].sampleOffset += pos;
            outEvents[nOutTotal++] = chunkOut[k];
        }

        pos += chunk;
    }

    if (nOutEvents != NULL)
        *nOutEvents = nOutTotal;
    return 0;
}

/* ------------------------------------------------------------------ */
/*                        Service und Auslese                          */
/* ------------------------------------------------------------------ */

void pl_instance_service(PL_Instance* s)
{
    int lat;
    if (s == NULL)
        return;

    /* 0. WP-33: vereinigte Anforderungen anwenden - je Kategorie hoechstens
     *    EINE Anwendung pro Aufruf, "letzter Wunsch gewinnt". Dies ist die
     *    EINZIGE Stelle, an der eine Strukturaenderung ausgefuehrt wird. */
    apply_requests(s);
    atomic_fetch_add_explicit(&s->serviceRuns, 1u, memory_order_relaxed);

    /* 1. Poly-GC (destroy der ausgemusterten Instanz) + Build-Schleife.
     *    collect_garbage baut hoechstens EINE neue Engine pro Aufruf. */
    if (s->polySwap != NULL)
        pl_poly_swap_collect_garbage(s->polySwap);

    /* 2. Latenz aus der AKTIVEN Konfiguration; MIDI-Delay angleichen und
     *    bei Aenderung eine Panik anfordern (Noten duerfen nicht mit alter
     *    Latenz haengen bleiben). Der Dry-Tap der Poly-Engine folgt dem
     *    Swap selbst; ein separater Codec-/Mix-Abgleich entfaellt. */
    lat = compute_latency(s);

    if (s->midiDelay != NULL) {
        if (lat != pl_midi_delay_get_delay(s->midiDelay)) {
            pl_midi_delay_set_delay(s->midiDelay, lat);
            if (s->midiOut != NULL)
                pl_midi_out_request_panic(s->midiOut);
        }
    }
}

int pl_instance_latency(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    if (!s->prepared)
        return atomic_load_explicit(&s->uiLatency, memory_order_relaxed);
    /* Latenz-Hoheit (WP-33): ausschliesslich aus der AKTIVEN Konfiguration.
     * Ein anstehender Wunsch aendert diesen Wert nicht. */
    return latency_from_active(s);
}

/* ------------------------------------------------------------------ */
/*        Reconfig-Zustand und Diagnose (WP-33)                       */
/* ------------------------------------------------------------------ */

int pl_instance_active_channels(const PL_Instance* s)
{
    if (s == NULL || !s->prepared)
        return 0;
    /* WP-46 Schritt 6: einziger Motor ist die Poly-Engine; ihre Aufbau-
     * Kanalzahl ist die aktive Kanalzahl. */
    return s->polyChannels;
}

int pl_instance_active_max_voices(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    return atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].activeA,
                                memory_order_relaxed);
}

int pl_instance_active_mode(const PL_Instance* s)
{
    if (s == NULL)
        return PL_SRC_FREE;
    return atomic_load_explicit(&s->req[PL_RQ_MODE].activeA,
                                memory_order_relaxed);
}

void pl_instance_route_plan(const PL_Instance* s, PL_RoutePlan* out)
{
    const int mode = (s != NULL) ? pl_instance_active_mode(s) : PL_SRC_FREE;
    pl_router_plan_for_source(mode, out);
}

int pl_instance_pending_engine(const PL_Instance* s)
{
    if (s == NULL || !s->prepared)
        return 0;
    if (req_pending(s, PL_RQ_ENGINE))
        return 1;
    /* WP-46 Schritt 6: nur die Swap-Engine kann einen Engine-Wunsch offen
     * halten; einen zweiten (Codec-)Pfad gibt es nicht mehr. */
    if (s->polySwap == NULL)
        return 0;
    if (pl_poly_swap_pending(s->polySwap))
        return 1;
    if (pl_poly_swap_active_fft(s->polySwap)
            != pl_poly_swap_desired_fft(s->polySwap))
        return 1;
    if (pl_poly_swap_active_osamp(s->polySwap)
            != pl_poly_swap_desired_osamp(s->polySwap))
        return 1;
    return 0;
}

int pl_instance_pending_channels(const PL_Instance* s)
{
    (void)s;
    /* WP-46: Alle Modi laufen ueber den Poly-Motor; ein Kanalwunsch bleibt
     * dort latent (kein Mono-Codec mehr, der umgebaut werden muesste). */
    return 0;
}

int pl_instance_pending_max_voices(const PL_Instance* s)
{
    int wish;
    if (s == NULL || !s->prepared)
        return 0;
    if (req_pending(s, PL_RQ_MAX_VOICES))
        return 1;
    wish = atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].a,
                                memory_order_relaxed);
    return (wish >= 1 && wish != pl_instance_active_max_voices(s)) ? 1 : 0;
}

int pl_instance_pending_mode(const PL_Instance* s)
{
    int wish;
    if (s == NULL || !s->prepared)
        return 0;
    if (req_pending(s, PL_RQ_MODE))
        return 1;
    wish = atomic_load_explicit(&s->req[PL_RQ_MODE].a, memory_order_relaxed);
    if (wish < 0)
        return 0;                       /* noch kein gueltiger Wunsch */
    return (wish != pl_instance_active_mode(s)) ? 1 : 0;
}

int pl_instance_reconfigure_pending(const PL_Instance* s)
{
    if (s == NULL)
        return 0;
    if (pl_instance_pending_engine(s))      return 1;
    if (pl_instance_pending_channels(s))    return 1;
    if (pl_instance_pending_max_voices(s))  return 1;
    if (pl_instance_pending_mode(s))        return 1;
    return 0;
}

void pl_instance_request_stats(const PL_Instance* s, PL_RequestStats* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    out->serviceRuns    = atomic_load_explicit(&s->serviceRuns,
                                              memory_order_relaxed);
    out->engineApplies  = atomic_load_explicit(&s->req[PL_RQ_ENGINE].applies,
                                              memory_order_relaxed);
    out->channelApplies = atomic_load_explicit(&s->req[PL_RQ_CHANNELS].applies,
                                              memory_order_relaxed);
    out->voiceApplies   = atomic_load_explicit(&s->req[PL_RQ_MAX_VOICES].applies,
                                              memory_order_relaxed);
    out->modeApplies    = atomic_load_explicit(&s->req[PL_RQ_MODE].applies,
                                              memory_order_relaxed);
}

void pl_instance_analysis_stats(const PL_Instance* s,
                                PL_InstanceAnalysisStats* out)
{
    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    out->det2Runs = atomic_load_explicit(&s->det2Runs, memory_order_relaxed);
    out->reftRuns = atomic_load_explicit(&s->reftRuns, memory_order_relaxed);
    if (s->polySwap != NULL) {
        PL_PolyVoiceCounters pc;
        pl_poly_swap_get_counters(s->polySwap, &pc);
        out->voicesProcessed   = pc.voicesProcessed;
        out->voicesSkippedIdle = pc.voicesSkippedIdle;
        out->voicePrimeBlocks  = pc.voicePrimeBlocks;
        out->voiceFrames       = pc.voiceFrames;
    }
}

int pl_instance_get_formant_diag(const PL_Instance* inst, float* srcK,
                                 float* nnK, int maxK, float* factorOut)
{
    if (inst == NULL || inst->polySwap == NULL)
        return 0;
    return pl_poly_swap_get_formant_diag(inst->polySwap, srcK, nnK, maxK,
                                         factorOut);
}

int pl_instance_get_formant_src_diag(const PL_Instance* inst, float* srcK,
                                     int maxK, float* factorOut,
                                     long long* timeOut, int* activeOut)
{
    if (inst == NULL || inst->polySwap == NULL) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    return pl_poly_swap_get_formant_src_diag(inst->polySwap, srcK, maxK,
                                             factorOut, timeOut, activeOut);
}

int pl_instance_compute_formant_nn_diag(const PL_Instance* inst,
                                        const float* srcK, int nSrcK,
                                        float factor, long long lpcTime,
                                        int lpcActive, float* nnK, int maxNnK)
{
    if (inst == NULL || inst->polySwap == NULL)
        return 0;
    return pl_poly_swap_compute_formant_nn_diag(inst->polySwap, srcK, nSrcK,
                                                factor, lpcTime, lpcActive,
                                                nnK, maxNnK);
}

void pl_instance_get_ui(const PL_Instance* s, PL_UiState* out)
{
    int v;
    int attempt;
    if (s == NULL || out == NULL)
        return;

    /* WP-118b: begrenzte Seqlock-Wiederholung (max. 8 Versuche), damit die UI
     * einen konsistenten Schnappschuss aus Detektor-f0 und Stimmen-Faktoren
     * liest und nie unendlich lange haengen bleibt. Alle Nutzfelder sind
     * atomar (relaxed), die Ordnung liefern uiSeq + Fences. */
    for (attempt = 0; attempt < 8; ++attempt) {
        uint32_t s1 = atomic_load_explicit(&s->uiSeq, memory_order_acquire);
        uint32_t s2;
        if ((s1 & 1u) != 0u)
            continue;

        out->f0              = atomic_load_explicit(&s->uiF0, memory_order_relaxed);
        out->confidence      = atomic_load_explicit(&s->uiConfidence, memory_order_relaxed);
        out->cents           = atomic_load_explicit(&s->uiCents, memory_order_relaxed);
        out->note            = atomic_load_explicit(&s->uiDetectedNote, memory_order_relaxed);
        out->voiced          = atomic_load_explicit(&s->uiVoiced, memory_order_relaxed);
        out->refF0           = atomic_load_explicit(&s->uiRefF0, memory_order_relaxed);
        out->refCents        = atomic_load_explicit(&s->uiRefCents, memory_order_relaxed);
        out->refNote         = atomic_load_explicit(&s->uiRefNote, memory_order_relaxed);
        out->refActive       = atomic_load_explicit(&s->uiRefActive, memory_order_relaxed);
        out->refVoiced       = atomic_load_explicit(&s->uiRefVoiced, memory_order_relaxed);
        out->refValid        = atomic_load_explicit(&s->uiRefValid, memory_order_relaxed);
        out->refEver         = atomic_load_explicit(&s->uiRefEver, memory_order_relaxed);
        out->midiNote        = atomic_load_explicit(&s->uiMidiNote, memory_order_relaxed);
        out->bend14          = atomic_load_explicit(&s->uiBend14, memory_order_relaxed);
        out->playedNote      = atomic_load_explicit(&s->uiPlayedNote, memory_order_relaxed);
        out->effectiveFactor = atomic_load_explicit(&s->uiEffectiveFactor, memory_order_relaxed);
        out->activeVoices    = atomic_load_explicit(&s->uiActiveVoices, memory_order_relaxed);
        for (v = 0; v < PL_MAX_VOICES; ++v) {
            out->voiceNote[v]  = atomic_load_explicit(&s->uiVoiceNote[v], memory_order_relaxed);
            out->voiceState[v] = atomic_load_explicit(&s->uiVoiceState[v], memory_order_relaxed);
            out->voiceFactor[v] = atomic_load_explicit(&s->uiVoiceFactor[v], memory_order_relaxed);
        }
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            out->voiceHumCents[v] = atomic_load_explicit(
                &s->uiVoiceHumCents[v], memory_order_relaxed);
            out->voiceHumDelayMs[v] = atomic_load_explicit(
                &s->uiVoiceHumDelayMs[v], memory_order_relaxed);
            out->voiceHumFormantPct[v] = atomic_load_explicit(
                &s->uiVoiceHumFormantPct[v], memory_order_relaxed);
            out->voiceHumGain[v] = atomic_load_explicit(
                &s->uiVoiceHumGain[v], memory_order_relaxed);
        }
        out->bbHarmRms         = atomic_load_explicit(&s->uiBbHarmRms, memory_order_relaxed);
        out->bbPercRms         = atomic_load_explicit(&s->uiBbPercRms, memory_order_relaxed);
        out->lpcBurstGain      = atomic_load_explicit(&s->uiLpcBurstGain, memory_order_relaxed);
        out->agcGain           = atomic_load_explicit(&s->uiAgcGain, memory_order_relaxed);
        out->transientBypassEnv= atomic_load_explicit(&s->uiTransientEnv, memory_order_relaxed);
        out->modWheelIn        = atomic_load_explicit(&s->uiModWheelIn, memory_order_relaxed);
        out->pitchWheelIn      = atomic_load_explicit(&s->uiPitchWheelIn, memory_order_relaxed);
        out->aftertouchIn      = atomic_load_explicit(&s->uiAftertouchIn, memory_order_relaxed);
        out->sustainIn         = atomic_load_explicit(&s->uiSustainIn, memory_order_relaxed);
        out->harmonyMask       = (uint16_t)atomic_load_explicit(
                                     &s->uiHarmonyMask, memory_order_relaxed);
        out->harmonyRoot       = (uint8_t)atomic_load_explicit(
                                     &s->uiHarmonyRoot, memory_order_relaxed);
        for (v = 0; v < PL_MAX_VOICES; ++v)
            out->harmonyRole[v] = (uint8_t)atomic_load_explicit(
                                     &s->uiHarmonyRole[v], memory_order_relaxed);
        out->chordRootPc       = atomic_load_explicit(&s->uiChordRootPc,
                                                      memory_order_relaxed);
        out->chordBassPc       = atomic_load_explicit(&s->uiChordBassPc,
                                                      memory_order_relaxed);
        out->chordQuality      = atomic_load_explicit(&s->uiChordQuality,
                                                      memory_order_relaxed);
        out->chordHeld         = atomic_load_explicit(&s->uiChordHeld,
                                                      memory_order_relaxed);
        out->freezeState       = atomic_load_explicit(&s->uiFreezeState,
                                                      memory_order_relaxed);
        out->freezeLoopSec     = atomic_load_explicit(&s->uiFreezeLoopSec,
                                                      memory_order_relaxed);
        out->freezePlayPos01   = atomic_load_explicit(&s->uiFreezePlayPos01,
                                                      memory_order_relaxed);
        out->freezePlayPos2    = atomic_load_explicit(&s->uiFreezePlayPos2,
                                                      memory_order_relaxed);
        out->freezeNormGain    = atomic_load_explicit(&s->uiFreezeNormGain,
                                                      memory_order_relaxed);
        out->freezeXfadeEffMs  = atomic_load_explicit(&s->uiFreezeXfadeEffMs,
                                                      memory_order_relaxed);
        out->freezeCapturedF0  = atomic_load_explicit(&s->uiFreezeCapturedF0,
                                                      memory_order_relaxed);

        PL_FENCE_ACQUIRE();
        s2 = atomic_load_explicit(&s->uiSeq, memory_order_acquire);
        if (s1 == s2)
            break;
    }
    {
        int wi, waveAttempt;
        for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
            out->freezeWaveMin[wi] = 0.0f;
            out->freezeWaveMax[wi] = 0.0f;
        }
        for (waveAttempt = 0; waveAttempt < 8; ++waveAttempt) {
            uint32_t seq1 = atomic_load_explicit(&s->uiWaveSeq,
                                                 memory_order_acquire);
            uint32_t seq2;
            if ((seq1 & 1u) != 0u)
                continue;
            for (wi = 0; wi < PL_FREEZE_WAVE_BINS; ++wi) {
                out->freezeWaveMin[wi] = atomic_load_explicit(
                    &s->uiFreezeWaveMin[wi], memory_order_relaxed);
                out->freezeWaveMax[wi] = atomic_load_explicit(
                    &s->uiFreezeWaveMax[wi], memory_order_relaxed);
            }
            PL_FENCE_ACQUIRE();
            seq2 = atomic_load_explicit(&s->uiWaveSeq,
                                        memory_order_acquire);
            if (seq1 == seq2)
                break;
        }
    }
}

int pl_instance_state_get(const PL_Instance* s, PL_InstanceState* out)
{
    int i;
    int activeFft = 0, activeOs = 0;

    if (s == NULL || out == NULL)
        return -1;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        out->param[i] = atomic_load_explicit(&s->param[i], memory_order_relaxed);
    /* WP-33: der AKTIVE Modus (nicht der Wunsch) - Grundlage der Latenz. */
    out->source = pl_instance_active_mode(s);

    if (s->prepared && s->polySwap != NULL) {
        /* AKTIVE Konfiguration ist ausschliesslich die aktivierte
         * Swap-Engine (WP-46 Schritt 6: kein Codec-Zweig mehr). */
        activeFft = pl_poly_swap_active_fft(s->polySwap);
        activeOs  = pl_poly_swap_active_osamp(s->polySwap);
    }

    out->activeFft = activeFft;
    out->activeOsamp = activeOs;
    out->latencySamples = atomic_load_explicit(&s->uiLatency, memory_order_relaxed);
    /* Ein Wunsch gilt erst als erledigt, wenn er AKTIV ist (Wunsch-Sequenz
     * uebernommen UND aktiv != Ziel, z. B. waehrend Priming/Fade). */
    out->reconfigurePending = pl_instance_reconfigure_pending(s);
    out->polyPrepared = s->polyPrepared;
    out->polyBuildCount = (s->polySwap != NULL)
        ? (int)pl_poly_swap_build_count(s->polySwap) : 0;
    /* WP-34: kumulative Verlustzaehler je Event-Kategorie. */
    for (i = 0; i < (int)PL_EVENT_COUNT; ++i)
        out->droppedEvents[i] = pl_instance_dropped_events(s, (PL_EventKind)i);
    return 0;
}

unsigned long long pl_instance_dropped_events(const PL_Instance* s,
                                              PL_EventKind kind)
{
    unsigned long long v;
    if (s == NULL || (int)kind < 0 || (int)kind >= (int)PL_EVENT_COUNT)
        return 0ull;
    v = atomic_load_explicit(&s->dropped[kind], memory_order_relaxed);
    /* WP-34: Die Delay-Kategorie summiert zusaetzlich die im Ring
     * verdraengten Events (eigener Zaehler im Delay-Modul). */
    if (kind == PL_EVENT_DELAY && s->midiDelay != NULL)
        v += (unsigned long long)pl_midi_delay_dropped_events(s->midiDelay);
    return v;
}

void pl_instance_note_midi_in_dropped(PL_Instance* s,
                                      unsigned long long count)
{
    if (s == NULL || count == 0ull)
        return;
    atomic_fetch_add_explicit(&s->dropped[PL_EVENT_MIDI_IN], count,
                              memory_order_relaxed);
}

/* ------------------------------------------------------------------ */
/*              Zustandsschema (WP-31, host-neutral)                  */
/* ------------------------------------------------------------------ */

#define PL_STATE_VERSION    ( 2u )
#define PL_STATE_HEADER     ( 12u )
#define PL_REC_PARAMS       ( 1u )
#define PL_REC_ENGINE       ( 2u )
#define PL_ENGINE_PAYLOAD   ( 6u )

/* Legacy-Leser (PLST v1): little-endian, deterministisch. */
static unsigned st_rd_u16(const unsigned char* p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static uint32_t st_rd_u32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static float st_rd_f32(const unsigned char* p)
{
    const uint32_t bits = st_rd_u32(p);
    float f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

unsigned pl_instance_state_version(void)
{
    return PL_STATE_VERSION;
}

/* ------------------------------------------------------------------ */
/*       JSON-v2-Writer (deterministisch, 0 Heap, locale-unabhaengig) */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char* dst;   /* NULL = nur Zaehlpass */
    size_t cap;
    size_t len;
} StJsonOut;

static int st_jo_bytes(StJsonOut* o, const void* data, size_t n)
{
    if (o->dst != NULL) {
        if (o->len > o->cap || n > o->cap - o->len)
            return 0;
        memcpy(o->dst + o->len, data, n);
    }
    o->len += n;
    return 1;
}

static int st_jo_cstr(StJsonOut* o, const char* s)
{
    return st_jo_bytes(o, s, strlen(s));
}

static int st_jo_char(StJsonOut* o, char c)
{
    return st_jo_bytes(o, &c, 1u);
}

/* Locale-unabhaengige Float-Ausgabe: %.9g, Komma -> Punkt, -0 -> 0. */
static void st_json_float(char* buf, size_t cap, float value, double fallback)
{
    double v = (double)value;
    int n, i;

    if (!isfinite(v))
        v = fallback;
    if (!isfinite(v))
        v = 0.0;
    if (v == 0.0)
        v = 0.0;
    n = snprintf(buf, cap, "%.9g", v);
    if (n < 0) {
        if (cap > 0) {
            buf[0] = '0';
            if (cap > 1)
                buf[1] = '\0';
        }
        return;
    }
    if ((size_t)n >= cap) {
        n = (int)cap - 1;
        buf[n] = '\0';
    }
    for (i = 0; i < n; ++i)
        if (buf[i] == ',')
            buf[i] = '.';
}

static int st_write_state_json(const PL_Instance* inst, StJsonOut* o)
{
    char num[64];
    int i;

    if (!st_jo_cstr(o, "{\"schemaVersion\":2,\"params\":{"))
        return 0;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        float v;
        if (d == NULL)
            return 0;
        if (i > 0 && !st_jo_char(o, ','))
            return 0;
        if (!st_jo_char(o, '"') || !st_jo_cstr(o, d->id)
            || !st_jo_cstr(o, "\":"))
            return 0;
        v = atomic_load_explicit(&inst->param[i], memory_order_relaxed);
        st_json_float(num, sizeof(num), v, d->def);
        if (!st_jo_cstr(o, num))
            return 0;
    }
    if (!st_jo_cstr(o, "}}"))
        return 0;
    return 1;
}

size_t pl_instance_state_save(const PL_Instance* inst, void* dst, size_t cap)
{
    StJsonOut o;
    StJsonOut w;

    if (inst == NULL || dst == NULL)
        return 0;

    o.dst = NULL;
    o.cap = 0;
    o.len = 0;
    if (!st_write_state_json(inst, &o))
        return 0;
    if (cap < o.len)
        return 0;

    w.dst = (unsigned char*)dst;
    w.cap = cap;
    w.len = 0;
    if (!st_write_state_json(inst, &w))
        return 0;
    return w.len;
}

/* ------------------------------------------------------------------ */
/*      JSON-v2-Parser (bounded, 0 Heap, locale-unabhaengig)          */
/* ------------------------------------------------------------------ */

typedef struct {
    const unsigned char* p;
    size_t n;
    size_t pos;
    PL_StateResult err;
} StJson;

static void st_j_ws(StJson* j)
{
    while (j->pos < j->n) {
        const unsigned char c = j->p[j->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            j->pos++;
        else
            break;
    }
}

static int st_j_fail(StJson* j, PL_StateResult e)
{
    if (j->err == PL_STATE_OK)
        j->err = e;
    return 0;
}

static int st_j_expect(StJson* j, char c)
{
    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] != (unsigned char)c)
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    j->pos++;
    return 1;
}

static int st_j_hex4(StJson* j, unsigned* out)
{
    unsigned v = 0;
    int i;
    if (j->pos + 4u > j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    for (i = 0; i < 4; ++i) {
        const unsigned char c = j->p[j->pos + (size_t)i];
        unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10u;
        else
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        v = (v << 4) | d;
    }
    j->pos += 4u;
    *out = v;
    return 1;
}

static void st_j_put(char* out, size_t cap, size_t* len, char c)
{
    if (out != NULL && cap > 0 && *len + 1u < cap)
        out[*len] = c;
    (*len)++;
}

static void st_j_put_utf8(char* out, size_t cap, size_t* len, unsigned cp)
{
    if (cp <= 0x7Fu) {
        st_j_put(out, cap, len, (char)cp);
    } else if (cp <= 0x7FFu) {
        st_j_put(out, cap, len, (char)(0xC0u | (cp >> 6)));
        st_j_put(out, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    } else {
        st_j_put(out, cap, len, (char)(0xE0u | (cp >> 12)));
        st_j_put(out, cap, len, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        st_j_put(out, cap, len, (char)(0x80u | (cp & 0x3Fu)));
    }
}

static int st_j_string(StJson* j, char* out, size_t cap)
{
    size_t len = 0;

    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] != (unsigned char)'"')
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    j->pos++;

    while (j->pos < j->n) {
        const unsigned char c = j->p[j->pos++];
        if (c == (unsigned char)'"') {
            if (out != NULL && cap > 0)
                out[(len < cap) ? len : (cap - 1u)] = '\0';
            return 1;
        }
        if (c < 0x20u)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        if (c != (unsigned char)'\\') {
            st_j_put(out, cap, &len, (char)c);
            continue;
        }
        if (j->pos >= j->n)
            return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
        {
            const unsigned char esc = j->p[j->pos++];
            char ch = 0;
            int haveCh = 1;
            switch (esc) {
            case '"':  ch = '"';  break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/';  break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            case 'u': {
                unsigned cp;
                if (!st_j_hex4(j, &cp))
                    return 0;
                st_j_put_utf8(out, cap, &len, cp);
                haveCh = 0;
                break;
            }
            default:
                return st_j_fail(j, PL_STATE_ERR_CORRUPT);
            }
            if (haveCh)
                st_j_put(out, cap, &len, ch);
        }
    }
    return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
}

/* Locale-unabhaengiger JSON-Zahlenparser (kein strtod). */
static int st_j_number(StJson* j, double* out)
{
    double sign = 1.0;
    double intPart = 0.0;
    double fracPart = 0.0;
    double scale = 0.1;
    long exp = 0;
    int negExp = 0;
    double v;

    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] == '-') {
        sign = -1.0;
        j->pos++;
    }
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    if (j->p[j->pos] < '0' || j->p[j->pos] > '9')
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    if (j->p[j->pos] == '0') {
        j->pos++;
        if (j->pos < j->n && j->p[j->pos] >= '0' && j->p[j->pos] <= '9')
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    } else {
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            intPart = intPart * 10.0 + (double)(j->p[j->pos] - '0');
            j->pos++;
        }
    }
    if (j->pos < j->n && j->p[j->pos] == '.') {
        j->pos++;
        if (j->pos >= j->n || j->p[j->pos] < '0' || j->p[j->pos] > '9')
            return st_j_fail(j, (j->pos >= j->n)
                             ? PL_STATE_ERR_TRUNCATED
                             : PL_STATE_ERR_CORRUPT);
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            fracPart += (double)(j->p[j->pos] - '0') * scale;
            scale *= 0.1;
            j->pos++;
        }
    }
    if (j->pos < j->n && (j->p[j->pos] == 'e' || j->p[j->pos] == 'E')) {
        j->pos++;
        if (j->pos < j->n && (j->p[j->pos] == '+' || j->p[j->pos] == '-')) {
            negExp = (j->p[j->pos] == '-') ? 1 : 0;
            j->pos++;
        }
        if (j->pos >= j->n || j->p[j->pos] < '0' || j->p[j->pos] > '9')
            return st_j_fail(j, (j->pos >= j->n)
                             ? PL_STATE_ERR_TRUNCATED
                             : PL_STATE_ERR_CORRUPT);
        while (j->pos < j->n && j->p[j->pos] >= '0'
               && j->p[j->pos] <= '9') {
            if (exp < 10000)
                exp = exp * 10 + (long)(j->p[j->pos] - '0');
            j->pos++;
        }
    }

    v = intPart + fracPart;
    if (exp != 0) {
        const double p10 = pow(10.0, (double)exp);
        if (!isfinite(p10) || p10 <= 0.0)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        if (negExp)
            v /= p10;
        else
            v *= p10;
    }
    v *= sign;
    if (!isfinite(v))
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    if (out != NULL)
        *out = v;
    return 1;
}

static int st_j_bool(StJson* j, int* out)
{
    const size_t rem = j->n - j->pos;
    if (j->pos + 4u <= j->n && memcmp(j->p + j->pos, "true", 4u) == 0) {
        j->pos += 4u;
        if (out != NULL) *out = 1;
        return 1;
    }
    if (j->pos + 5u <= j->n && memcmp(j->p + j->pos, "false", 5u) == 0) {
        j->pos += 5u;
        if (out != NULL) *out = 0;
        return 1;
    }
    if (rem < 5u
        && ((rem <= 4u && memcmp(j->p + j->pos, "true", rem) == 0)
            || memcmp(j->p + j->pos, "false", rem) == 0))
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    return st_j_fail(j, PL_STATE_ERR_CORRUPT);
}

static int st_j_skip_value(StJson* j, int depth)
{
    unsigned char c;

    if (depth > 16)
        return st_j_fail(j, PL_STATE_ERR_CORRUPT);
    st_j_ws(j);
    if (j->pos >= j->n)
        return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
    c = j->p[j->pos];
    if (c == (unsigned char)'"')
        return st_j_string(j, NULL, 0);
    if (c == (unsigned char)'{') {
        j->pos++;
        st_j_ws(j);
        if (j->pos < j->n && j->p[j->pos] == (unsigned char)'}') {
            j->pos++;
            return 1;
        }
        for (;;) {
            st_j_ws(j);
            if (!st_j_string(j, NULL, 0))
                return 0;
            if (!st_j_expect(j, ':'))
                return 0;
            if (!st_j_skip_value(j, depth + 1))
                return 0;
            st_j_ws(j);
            if (j->pos >= j->n)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            if (j->p[j->pos] == (unsigned char)',') {
                j->pos++;
                continue;
            }
            if (j->p[j->pos] == (unsigned char)'}') {
                j->pos++;
                return 1;
            }
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
    }
    if (c == (unsigned char)'[') {
        j->pos++;
        st_j_ws(j);
        if (j->pos < j->n && j->p[j->pos] == (unsigned char)']') {
            j->pos++;
            return 1;
        }
        for (;;) {
            if (!st_j_skip_value(j, depth + 1))
                return 0;
            st_j_ws(j);
            if (j->pos >= j->n)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            if (j->p[j->pos] == (unsigned char)',') {
                j->pos++;
                continue;
            }
            if (j->p[j->pos] == (unsigned char)']') {
                j->pos++;
                return 1;
            }
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
    }
    if (c == (unsigned char)'t' || c == (unsigned char)'f') {
        int b;
        return st_j_bool(j, &b);
    }
    if (c == (unsigned char)'n') {
        const size_t rem = j->n - j->pos;
        if (rem < 4u) {
            if (memcmp(j->p + j->pos, "null", rem) == 0)
                return st_j_fail(j, PL_STATE_ERR_TRUNCATED);
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        }
        if (memcmp(j->p + j->pos, "null", 4u) != 0)
            return st_j_fail(j, PL_STATE_ERR_CORRUPT);
        j->pos += 4u;
        return 1;
    }
    if (c == (unsigned char)'-' || (c >= '0' && c <= '9'))
        return st_j_number(j, NULL);
    return st_j_fail(j, PL_STATE_ERR_CORRUPT);
}

/* Erster Durchlauf: Syntax pruefen, schemaVersion finden, params vorhanden. */
static PL_StateResult st_json_scan(const unsigned char* p, size_t n,
                                   size_t start, int* schemaOut,
                                   int* hasParamsOut)
{
    StJson j;
    int schema = -1;
    int hasParams = 0;

    j.p = p;
    j.n = n;
    j.pos = start;
    j.err = PL_STATE_OK;

    if (!st_j_expect(&j, '{'))
        return j.err;
    st_j_ws(&j);
    if (j.pos < n && p[j.pos] == (unsigned char)'}') {
        j.pos++;
        st_j_ws(&j);
        return (j.pos == n) ? PL_STATE_ERR_CORRUPT : PL_STATE_ERR_CORRUPT;
    }
    for (;;) {
        char key[64];
        st_j_ws(&j);
        if (!st_j_string(&j, key, sizeof(key)))
            return j.err;
        if (!st_j_expect(&j, ':'))
            return j.err;
        if (strcmp(key, "schemaVersion") == 0) {
            double dv;
            st_j_ws(&j);
            if (j.pos >= n)
                return PL_STATE_ERR_TRUNCATED;
            if (p[j.pos] != (unsigned char)'-'
                && (p[j.pos] < '0' || p[j.pos] > '9')) {
                if (!st_j_skip_value(&j, 1))
                    return j.err;
                return PL_STATE_ERR_VERSION;
            }
            if (!st_j_number(&j, &dv))
                return j.err;
            if (dv < 1.0 || dv > 2.0 || dv != floor(dv))
                return PL_STATE_ERR_VERSION;
            schema = (int)dv;
        } else {
            if (strcmp(key, "params") == 0) {
                st_j_ws(&j);
                if (j.pos >= n)
                    return PL_STATE_ERR_TRUNCATED;
                if (p[j.pos] != (unsigned char)'{')
                    return PL_STATE_ERR_CORRUPT;
                hasParams = 1;
            }
            if (!st_j_skip_value(&j, 1))
                return j.err;
        }
        st_j_ws(&j);
        if (j.pos >= n)
            return PL_STATE_ERR_TRUNCATED;
        if (p[j.pos] == (unsigned char)',') {
            j.pos++;
            continue;
        }
        if (p[j.pos] == (unsigned char)'}') {
            j.pos++;
            break;
        }
        return PL_STATE_ERR_CORRUPT;
    }
    st_j_ws(&j);
    if (j.pos != n)
        return PL_STATE_ERR_CORRUPT;
    if (schema != 1 && schema != 2)
        return PL_STATE_ERR_CORRUPT;
    *schemaOut = schema;
    *hasParamsOut = hasParams;
    return PL_STATE_OK;
}

static PL_StateResult st_json_parse_params(const unsigned char* p, size_t n,
                                           size_t start, int schemaVersion,
                                           float* vals)
{
    StJson j;
    int haveParams = 0;

    j.p = p;
    j.n = n;
    j.pos = start;
    j.err = PL_STATE_OK;

    if (!st_j_expect(&j, '{'))
        return j.err;
    for (;;) {
        char key[64];
        st_j_ws(&j);
        if (!st_j_string(&j, key, sizeof(key)))
            return j.err;
        if (!st_j_expect(&j, ':'))
            return j.err;
        if (strcmp(key, "params") == 0) {
            haveParams = 1;
            st_j_ws(&j);
            if (j.pos >= n)
                return PL_STATE_ERR_TRUNCATED;
            if (p[j.pos] != (unsigned char)'{')
                return PL_STATE_ERR_CORRUPT;
            j.pos++;
            st_j_ws(&j);
            if (j.pos < n && p[j.pos] == (unsigned char)'}') {
                j.pos++;
            } else {
                for (;;) {
                    char pkey[64];
                    int idx;
                    st_j_ws(&j);
                    if (!st_j_string(&j, pkey, sizeof(pkey)))
                        return j.err;
                    if (!st_j_expect(&j, ':'))
                        return j.err;
                    idx = pl_params_index_of(pkey);
                    if (idx < 0) {
                        if (!st_j_skip_value(&j, 2))
                            return j.err;
                    } else {
                        double dv = 0.0;
                        int isBool = 0;
                        const PL_ParamDesc* d = pl_params_at(idx);
                        if (d == NULL)
                            return PL_STATE_ERR_CORRUPT;
                        st_j_ws(&j);
                        if (j.pos >= n)
                            return PL_STATE_ERR_TRUNCATED;
                        if (p[j.pos] == (unsigned char)'t'
                            || p[j.pos] == (unsigned char)'f') {
                            int bv = 0;
                            if (!st_j_bool(&j, &bv))
                                return j.err;
                            dv = bv ? 1.0 : 0.0;
                            isBool = 1;
                        } else if (p[j.pos] == (unsigned char)'"'
                                   || p[j.pos] == (unsigned char)'{'
                                   || p[j.pos] == (unsigned char)'['
                                   || p[j.pos] == (unsigned char)'n') {
                            return PL_STATE_ERR_CORRUPT;
                        } else {
                            if (!st_j_number(&j, &dv))
                                return j.err;
                        }
                        if (isBool) {
                            if (d->type != PL_PARAM_BOOL)
                                return PL_STATE_ERR_CORRUPT;
                        } else if (!isfinite(dv)) {
                            return PL_STATE_ERR_CORRUPT;
                        }
                        if (schemaVersion == 1
                            && idx == (int)PL_PARAM_PORTAMENTO_MODE) {
                            if (dv < 0.5)
                                dv = -1.0;
                            else if (dv < 1.5)
                                dv = 150.0;
                            else
                                dv = 501.0;
                        }
                        if (dv < d->min) dv = d->min;
                        if (dv > d->max) dv = d->max;
                        vals[idx] = (float)dv;
                    }
                    st_j_ws(&j);
                    if (j.pos >= n)
                        return PL_STATE_ERR_TRUNCATED;
                    if (p[j.pos] == (unsigned char)',') {
                        j.pos++;
                        continue;
                    }
                    if (p[j.pos] == (unsigned char)'}') {
                        j.pos++;
                        break;
                    }
                    return PL_STATE_ERR_CORRUPT;
                }
            }
        } else {
            if (!st_j_skip_value(&j, 1))
                return j.err;
        }
        st_j_ws(&j);
        if (j.pos >= n)
            return PL_STATE_ERR_TRUNCATED;
        if (p[j.pos] == (unsigned char)',') {
            j.pos++;
            continue;
        }
        if (p[j.pos] == (unsigned char)'}') {
            j.pos++;
            break;
        }
        return PL_STATE_ERR_CORRUPT;
    }
    st_j_ws(&j);
    if (j.pos != n)
        return PL_STATE_ERR_CORRUPT;
    if (!haveParams)
        return PL_STATE_ERR_CORRUPT;
    return PL_STATE_OK;
}

/* Legacy-Binary PLST v1: laengentolerant (Default-Fill, Extra-Parameter
 * werden validiert und verworfen). */
static PL_StateResult st_load_legacy_plst(PL_Instance* inst,
                                          const unsigned char* p, size_t n,
                                          float* vals)
{
    PL_ParamBlock block;
    size_t pos;
    uint32_t total;
    unsigned ver, paramCount;
    int haveParams = 0, haveEngine = 0;
    unsigned engFft = 0, engOs = 0, engSrc = 0;
    int i;

    if (n < PL_STATE_HEADER)
        return PL_STATE_ERR_TRUNCATED;
    ver = st_rd_u16(p + 4);
    if (ver != 1u)
        return PL_STATE_ERR_VERSION;
    paramCount = st_rd_u16(p + 6);
    if (paramCount == 0u)
        return PL_STATE_ERR_CORRUPT;
    total = st_rd_u32(p + 8);
    if (total < PL_STATE_HEADER)
        return PL_STATE_ERR_CORRUPT;
    if (total > n)
        return PL_STATE_ERR_TRUNCATED;
    if (total < n)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        vals[i] = (d != NULL) ? (float)d->def : 0.0f;
    }

    pos = PL_STATE_HEADER;
    while (pos < total) {
        unsigned type, len;
        if (pos + 4u > total)
            return PL_STATE_ERR_TRUNCATED;
        type = st_rd_u16(p + pos);
        len  = st_rd_u16(p + pos + 2u);
        if ((size_t)len > total - pos - 4u)
            return PL_STATE_ERR_TRUNCATED;

        if (type == PL_REC_PARAMS) {
            if ((size_t)len != (size_t)paramCount * 4u)
                return PL_STATE_ERR_CORRUPT;
            for (i = 0; i < (int)paramCount; ++i) {
                const float v = st_rd_f32(p + pos + 4u + (size_t)i * 4u);
                if (!isfinite(v))
                    return PL_STATE_ERR_CORRUPT;
                if (i < PL_PARAM_COUNT) {
                    const PL_ParamDesc* d = pl_params_at(i);
                    float cv = v;
                    if (d != NULL) {
                        if (cv < (float)d->min) cv = (float)d->min;
                        if (cv > (float)d->max) cv = (float)d->max;
                    }
                    vals[i] = cv;
                }
            }
            haveParams = 1;
        } else if (type == PL_REC_ENGINE) {
            if (len < PL_ENGINE_PAYLOAD)
                return PL_STATE_ERR_CORRUPT;
            engFft = st_rd_u16(p + pos + 4u);
            engOs  = st_rd_u16(p + pos + 6u);
            engSrc = st_rd_u16(p + pos + 8u);
            haveEngine = 1;
        }
        /* ROUTING und unbekannte Typen: ueberspringen (vorwaertskompatibel). */
        pos += 4u + (size_t)len;
    }
    if (!haveParams)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        block.value[i] = vals[i];
    block.generation = 0;
    if (haveEngine) {
        if (engFft > 3u || engOs > 1u || engSrc > (unsigned)PL_SRC_FIXED_STACK)
            return PL_STATE_ERR_CORRUPT;
        block.value[PL_PARAM_FFT_SIZE]     = (float)engFft;
        block.value[PL_PARAM_OVERSAMPLING] = (float)engOs;
        block.value[PL_PARAM_PITCH_SOURCE] = (float)engSrc;
    }
    pl_instance_resync(inst, &block);
    pl_instance_request_panic(inst);
    return PL_STATE_OK;
}

PL_StateResult pl_instance_state_load(PL_Instance* inst,
                                      const void* src, size_t n)
{
    const unsigned char* p = (const unsigned char*)src;
    float vals[PL_PARAM_COUNT];
    PL_ParamBlock block;
    size_t start = 0;
    int schemaVersion = 0;
    int hasParams = 0;
    PL_StateResult rc;
    int i;

    if (inst == NULL || src == NULL)
        return PL_STATE_ERR_MAGIC;
    if (n < 4u)
        return PL_STATE_ERR_TRUNCATED;

    if (p[0] == 'P' && p[1] == 'L' && p[2] == 'S' && p[3] == 'T')
        return st_load_legacy_plst(inst, p, n, vals);

    if (n >= 3u && p[0] == 0xEFu && p[1] == 0xBBu && p[2] == 0xBFu)
        start = 3u;
    while (start < n && (p[start] == ' ' || p[start] == '\t'
                         || p[start] == '\n' || p[start] == '\r'))
        start++;
    if (start >= n || p[start] != (unsigned char)'{')
        return PL_STATE_ERR_MAGIC;

    rc = st_json_scan(p, n, start, &schemaVersion, &hasParams);
    if (rc != PL_STATE_OK)
        return rc;
    if (!hasParams)
        return PL_STATE_ERR_CORRUPT;

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        vals[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    rc = st_json_parse_params(p, n, start, schemaVersion, vals);
    if (rc != PL_STATE_OK)
        return rc;

    for (i = 0; i < PL_PARAM_COUNT; ++i)
        block.value[i] = vals[i];
    block.generation = 0;
    pl_instance_resync(inst, &block);
    pl_instance_request_panic(inst);
    return PL_STATE_OK;
}
