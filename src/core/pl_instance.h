/*
 * PitchLab - host-neutrales Instanz-Modul (WP-30.1)
 *
 * Uebernimmt die Orchestrierung aus PluginProcessor.cpp: Parameter-Anwendung,
 * Moduslogik, Detection/MIDI, Poly-Audiopfad (ein Motor, ein Mischer), Latenz
 * und Service. Der JUCE-Adapter wird zum reinen Uebersetzer (Buffer, MIDI,
 * Parameter-Snapshot). Der Mono-Codec ist KEIN Produktivpfad mehr; er bleibt
 * nur als Offline-/Referenzbaustein im DSP-Modul erhalten.
 *
 * Reines C11, keine JUCE-/DPF-/Host-Includes. Keine Allokation, kein Locking
 * und kein Logging in process()/begin_block()/set_param().
 *
 * Thread-Vertrag:
 *   create/destroy/prepare : Control-Thread
 *   set_param/resync/request_* : jeder Thread, allokationsfrei
 *   begin_block/process    : Audio-Thread, allokations-/lockfrei
 *   service                : GENAU EIN Control-Thread (z. B. JUCE-Timer).
 *                            NIEMALS aus process()/begin_block() aufrufen -
 *                            hier laufen Allokation (Poly-Build), GC (destroy)
 *                            und Latenz-/Delay-Abgleich.
 *   latency/get_ui/state_get : beliebig, atomar
 *
 * WP-30.2: PL_ParamBlock ist der alleinige Parameter-Lesepfad im
 * Audio-Thread. begin_block() kopiert den vollstaendigen Block (Werte +
 * generation); process() liest ausschliesslich daraus. Die atomare
 * param[]-Bruecke bleibt nur noch als Ziel der Modul-Setter und fuer
 * Diagnose/State - sie ist KEIN Lesepfad mehr.
 *
 * Aufteilung (verbindlich):
 *   PRO BLOCK aus dem Snapshot gelesen (blocklokal):
 *     - pitchSource     : Modus-Dispatch (alle vier Modi: Poly-Motor) und Gate
 *     - pitchSemitones  : FREE-/Poly-Pitch-Faktor
 *     - midiOutEnabled  : MIDI-Out-Gate
 *     - dryWet          : Mischziel (Mix/Swap), blocklokal vorrangig
 *     - fftSize/oversampling : NUR configuration-time (Request/Diagnose),
 *                         nie pro Sample.
 *   CONFIGURATION-TIME (Modulzustand ueber die Setter, nicht pro process()
 *   gelesen): bendRange, glideMs, maxVoices, voiceMix, spread,
 *   velocityFloor/Ceiling, a4, fixedReferenceNote, confidenceGate,
 *   pitchThreshold, pitchReference. Diese sind eng an Engine-/Detektor-Aufbau
 *   gekoppelt und werden auf dem Message-Thread angewendet.
 *
 * Konfliktregel: Setter setzen Modulzustand sofort (Message-Thread),
 * Blockwerte gelten fuer den naechsten process(). Bei Konflikt gilt der
 * Blockwert fuer blocklokale Entscheidungen (Modus-Dispatch, Gate,
 * Dry/Wet-Anwendung), der Modulzustand fuer eng gekoppelte Engine-Parameter.
 *
 * WP-32b (Option B, blockgranulare Quellkonfiguration):
 *   Die Quellkonfiguration (pitchSource, pitchReference, a4,
 *   fixedReferenceNote, freeFactor) wird im Audio-Thread GENAU EINMAL pro
 *   Block aus dem Block-Snapshot in PL_AnalysisFrame uebernommen. Eine
 *   Parameteraenderung an diesen Werten wirkt daher spaetestens im NAECHSTEN
 *   Block (5,3 ms bei 256 Samples @ 48 kHz), nicht mehr mitten im laufenden
 *   Block. Noten (Note-On/Off, Bend, Sustain), die Pitch-Detection und der
 *   Referenz-Tracker bleiben davon unberuehrt und laufen sample-genau im
 *   Audio-Thread. Kein Seqlock, kein Mutex im Rechenpfad.
 *
 * WP-33 (Reconfig-Anforderungen, "letzter Wunsch gewinnt"):
 *   Jede STRUKTURAENDERUNG ist eine Anforderung (request_*), niemals eine
 *   direkte Aenderung. Es gibt vier Kategorien:
 *     ENGINE     : FFT-Groesse + Oversampling
 *     CHANNELS   : Kanalzahl 1..PL_INSTANCE_MAX_CHANNELS
 *     MAX_VOICES : Stimmenzahl der Poly-Engine
 *     MODE       : Quellmodus (FREE/REFERENCE/MIDI_MONO/MIDI_POLY)
 *   Je Kategorie existiert genau EIN Wunsch mit eigener Sequenz; mehrere
 *   Anforderungen in kurzer Folge koalescieren, der ZULETZT gesetzte Wert
 *   gewinnt (kein FIFO-Aufstau). pending := Wunsch != aktiv.
 *
 *   Setter (request_*, set_param) sind aus JEDEM Thread erlaubt: atomar,
 *   allokationsfrei, ohne Lock, ohne Build.
 *   Angewendet wird ausschliesslich in pl_instance_service() (GENAU EIN
 *   Control-Thread) bzw. im Aufbau (prepare/resync) auf demselben Thread:
 *   dort wird gebaut, umgebaut, aufgeraeumt (GC), die Latenz nachgefuehrt und
 *   der Dry-Tap umgestellt - hoechstens EINE Anwendung je Kategorie pro
 *   Aufruf. Der Audio-Thread baut NIE: er sieht entweder die alte oder die
 *   vollstaendig aktivierte neue Konfiguration (kein halbfertiger Zustand).
 *
 *   Insbesondere meldet der Audio-Pfad eine geaenderte Kanalzahl nur noch als
 *   Anforderung (pl_instance_request_channels); bis zur Aktivierung arbeitet
 *   die Engine unveraendert mit der alten Kanalzahl (keine Allokation, max.
 *   PL_INSTANCE_MAX_CHANNELS Kanaele).
 *
 *   Latenz-Hoheit: pl_instance_latency() liefert IMMER die Latenz der AKTIVEN
 *   Konfiguration. Sie aendert sich erst, wenn die neue Konfiguration wirklich
 *   aktiv wird (Swap-Aktivierung der Poly-Engine), niemals schon beim Wunsch
 *   oder beim Build.
 */
#ifndef PL_INSTANCE_H_INCLUDED
#define PL_INSTANCE_H_INCLUDED

#include <stddef.h>

#include "pl_freeze.h"
#include "pl_params.h"
#include "pl_router.h"
#include "pl_midi_out.h"
#include "pl_mpe_out.h"
#include "pl_midi_types.h"
#include "pl_voice_pool.h"
#include "pl_harmony.h"
#include "pl_humanize.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(PL_ENABLE_RTSAN) && defined(__clang__) && defined(__has_attribute)
#if __has_attribute(nonblocking)
#define PL_RT_NONBLOCKING __attribute__((nonblocking))
#endif
#endif
#ifndef PL_RT_NONBLOCKING
#define PL_RT_NONBLOCKING
#endif

#define PL_INSTANCE_MAX_CHANNELS   (2)
#define PL_INSTANCE_MAX_IN_EVENTS (512)
#define PL_INSTANCE_MAX_OUT_EVENTS (256)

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

/* Analyse-Ergebnis eines Blocks.
 *
 * WP-40: PL_AnalysisFrame ist jetzt der EINZIGE Transport zwischen Analyse,
 * Referenz-Tracking und blocklokaler Quellkonfiguration. Die Definition
 * (inkl. refFactor/refEverValid/playedNote/reference/a4/
 * fixedReferenceNote/blockIndex) liegt in pl_midi_types.h; hier wird sie
 * ueber den Include bereitgestellt. Der frueher verstreute Member-Zustand
 * (lastDetF0/lastDetVoiced) ist entfallen. */

/* UI-Zustand (atomar aus den internen Atomics gefuellt).
 *
 * WP-DPF-UI: Die letzten neun Felder sind rein additive Live-Telemetrie fuer
 * den Engine X-Ray (Beatbox-Pegel, Schutz-/AGC-Anzeigen, MIDI-In-Monitor).
 * Sie werden ausschliesslich als entspannte Atomics geschrieben; es gibt
 * keine Verhaltensaenderung am DSP und keine neuen Parameter. */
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
    /* Paket I.4: tatsaechlich an die Pitch-Engine gegebener Faktor je Stimme
     * (inkl. Modulation), 0 = IDLE/PRIMING. Reine Live-Telemetrie. */
    float voiceFactor[PL_MAX_VOICES];
    /* X-Ray-Telemetrie (0 = inaktiv/kein Eingriff). */
    float bbHarmRms, bbPercRms;      /* Beatbox-Separation, linearer RMS */
    float lpcBurstGain;              /* Attack-Guard 0.02..1.0 (1 = neutral) */
    float agcGain;                   /* AUTO_AGC-Regelwert (linear) */
    float transientBypassEnv;        /* Peak der TransientBypass-Huelle */
    float modWheelIn, pitchWheelIn;  /* CC1 0..1, Pitch-Wheel -1..+1 */
    float aftertouchIn;              /* Channel/Poly-Aftertouch 0..1 */
    int   sustainIn;                 /* CC64: 0/1 */
    /* WP-81a: Live-Anzeige des Skalen-Harmonizers. `harmonyMask` ist das
     * aktive 12-Bit-Pitch-Class-Gitter (0 = kein Scale-/Chord-Modus),
     * `harmonyRoot` die Grundton-Pitch-Class, `harmonyRole[v]` die feste
     * Rolle je Slot. Rein additive Telemetrie (entspannte Atomics). */
    uint16_t harmonyMask;
    uint8_t  harmonyRoot;
    uint8_t  harmonyRole[PL_MAX_VOICES];
    /* WP-81b: Live-Anzeige des MIDI-Akkords (nur Pitch Mode = MIDI Chord).
     * `chordRootPc`/`chordBassPc` = -1 wenn kein Akkord; `chordQuality` ist
     * ein PL_ChordQuality-Wert, `chordHeld` = 1 bei Chord Hold. */
    int      chordRootPc;
    int      chordBassPc;
    int      chordQuality;
    int      chordHeld;
    /* WP-82: Live-Telemetrie des Voice-Humanizers je Stimme (0..7):
     * aktuelle Pitch-Abweichung in Cents und Mikro-Timing in ms. */
    float    voiceHumCents[PL_HUMANIZE_MAX_VOICES];
    float    voiceHumDelayMs[PL_HUMANIZE_MAX_VOICES];
    /* WP-98: Formant-Versatz je Stimme in % (0.0 = aus). */
    float    voiceHumFormantPct[PL_HUMANIZE_MAX_VOICES];
    /* WP-99d: Voice-Dynamics-Gain je Stimme (exakt 1.0 bei Bypass). */
    float    voiceHumGain[PL_HUMANIZE_MAX_VOICES];
    /* WP-114/WP-114b: Audio-Freeze-Telemetrie (reine Anzeige). */
    int      freezeState;       /* 0 = Live, 1 = Recording, 2 = Frozen */
    float    freezeLoopSec;     /* aktive Loop- oder Record-Laenge in s */
    float    freezePlayPos01;   /* normierter Playhead 0..1 */
    float    freezePlayPos2;    /* zweiter Cursor (Smooth Pad), sonst -1 */
    float    freezeNormGain;    /* angewendeter Auto-Level-Gain (linear) */
    float    freezeXfadeEffMs;  /* wirksames Crossfade-Fenster in ms */
    float    freezeCapturedF0;  /* waehrend der Aufnahme erfasste Quell-f0 */
    float    freezeWaveMin[PL_FREEZE_WAVE_BINS];
    float    freezeWaveMax[PL_FREEZE_WAVE_BINS];
    /* WP-87a: Multi-voice / MPE MIDI-Out live telemetry (relaxed atomics). */
    int midiOutActiveVoices; /* 0..16 currently sounding MIDI-Out voices */
    int midiOutClippedVoices; /* >0 when MPE 15-channel limit clips upper voices */
    /* WP-87b: MIDI/MPE/CLAP input voice count & Max-Voices overflow telemetry. */
    int midiInHeldVoices; /* 0..32 currently held/sustained notes in MIDI Poly */
    int voiceLimitOverflow; /* >0 when held voices exceed Max Voices (held ~1.5 s) */
    int mpeInZoneActive; /* 1 = MPE MIDI zone active (MCM or forced mode) */
} PL_UiState;

/* WP-34: Kategorien verworfener Events (deterministischer Ueberlauf).
 *
 * Feste Event-Puffer im Audio-Thread (Eingang/Poly = PL_INSTANCE_MAX_IN_EVENTS,
 * MIDI-Out = 8, MIDI-Delay-Ring) sind begrenzt. Wird mehr geliefert, verfaellt
 * der Ueberschuss nach einer definierten Regel (siehe pl_instance_process()).
 * Die Zaehler sind monoton und werden NIE im Audio-Thread geloggt; sie sind
 * ueber pl_instance_state_get() / pl_instance_dropped_events() abrufbar. */
typedef enum {
    PL_EVENT_MIDI_IN = 0,   /* Eingangs-/Poly-Event-Puffer voll         */
    PL_EVENT_MIDI_OUT,      /* MIDI-Out-Puffer voll                     */
    PL_EVENT_DELAY,         /* MIDI-Delay-Ring voll / verdraengt        */
    PL_EVENT_COUNT
} PL_EventKind;

/* Diagnose-/Zustandsanzeige (atomar aus den internen Atomen gefuellt).
 *
 *  - activeFft/activeOsamp : AKTIVE Konfiguration (Swap-FFT der Poly-Engine).
 *                            activeOsamp ist der tatsaechliche
 *                            Ueberabtastfaktor (4/8), nicht der Choice-Index.
 *  - latencySamples        : gemeldete Latenz der aktiven Konfiguration.
 *  - source                : AKTIVER Quellmodus (WP-33; nicht der Wunsch).
 *  - reconfigurePending    : 1, solange irgendeine Kategorie noch nicht AKTIV
 *                            ist (Wunsch offen oder aktiv != Ziel).
 *  - polyBuildCount        : Anzahl der tatsaechlich gestarteten Poly-Builds
 *                            (Nachweis "hoechstens ein Build pro service()"). */
typedef struct {
    float param[PL_PARAM_COUNT];
    int source, activeFft, activeOsamp, latencySamples;
    int reconfigurePending, polyPrepared, polyBuildCount;
    /* WP-34: kumulative Zaehler verworfener Events je Kategorie. */
    unsigned long long droppedEvents[PL_EVENT_COUNT];
} PL_InstanceState;

/* Zaehler fuer Diagnose/Tests (WP-33). Alle Werte sind monoton; ein Test
 * bildet Deltas ueber einen service()-Aufruf und weist damit nach, dass je
 * Kategorie hoechstens EINE Anwendung pro Service stattfindet. */
typedef struct {
    unsigned serviceRuns;
    unsigned engineApplies;
    unsigned channelApplies;
    unsigned voiceApplies;
    unsigned modeApplies;
} PL_RequestStats;

PL_Instance* pl_instance_create(void);
void pl_instance_destroy(PL_Instance** inst);

/* Konfiguration + Vorallokation (Control-Thread). `initial` darf NULL sein;
 * dann gelten die Deskriptor-Defaults. Rueckgabe 0 = Erfolg, <0 = Fehler. */
int  pl_instance_prepare(PL_Instance* inst, double sampleRate, int maxBlock,
                         int nIn, int nOut, const PL_ParamBlock* initial);
void pl_instance_release(PL_Instance* inst);

/* WP-87a CLAP: native polyphonic-expression host mode for Voices (MPE).
 * Not a host parameter. 0 = standard MPE Lower Zone (Ch 1 master, Ch 2..16,
 * max 15 voices); 1 = 16 voices on channels 1..16 without MCM/RPN CCs
 * (host translates channels to note_id-based expressions, e.g. CLAP).
 * Default 0 keeps VST3/LV2/AU/JACK/tests bit-identical. */
void pl_instance_set_midi_out_poly_expr_16(PL_Instance* inst, int enable);
int pl_instance_get_midi_out_poly_expr_16(const PL_Instance* inst);

/* Live-Parameter (jeder Thread, allokationsfrei): spiegelt den Wert und
 * wendet die Modul-Setter sofort an (LIVE-Pfad inkl. Reconfigure/Panik). */
void pl_instance_set_param(PL_Instance* inst, PL_ParamId id, double value);

/* WP-114b: UI hold-to-sample trigger. Relaxed atomic store; the audio thread
 * edge-detects and drives PL_Freeze's unified hold state machine. */
void pl_instance_freeze_ui_hold(PL_Instance* inst, int down);
/* WP-114b: explicit UI clear request (the × button). Relaxed atomic request;
 * the audio thread cancels the current loop/recording immediately. */
void pl_instance_freeze_ui_clear(PL_Instance* inst);

/* State-Restore: alle Werte spiegeln (RESYNC, ohne Reconfigure) und die
 * Poly-Engine auf die Zielkonfiguration bringen. */
void pl_instance_resync(PL_Instance* inst, const PL_ParamBlock* values);

/* Block-Snapshot speichern (Audio-Thread, allokationsfrei): kopiert den
 * vollstaendigen PL_ParamBlock (Werte + generation) in den internen
 * Blockzustand. Dies ist der einzige Schreiber des Blockzustands; process()
 * liest alle blocklokalen Parameter ausschliesslich hier. Die Atomik-Bruecke
 * param[] wird hier bewusst NICHT gespiegelt (nur noch Setter-Ziel). */
PL_RT_NONBLOCKING void pl_instance_begin_block(PL_Instance* inst, const PL_ParamBlock* values);

/* Audio-Pfad. Rueckgabe 0. outEvents wird bis maxOutEvents gefuellt;
 * *nOutEvents erhaelt die Anzahl. */
PL_RT_NONBLOCKING int pl_instance_process(PL_Instance* inst, const float* const* in,
                                          float* const* out, int nIn, int nOut, int nSamples,
                                          const PL_MidiInEvent* inEvents, int nInEvents,
                                          PL_MidiOutEvent* outEvents, int maxOutEvents,
                                          int* nOutEvents);

/* Reconfigure-/Panik-Wuensche (jeder Thread, allokationsfrei).
 *
 * Semantik je Kategorie (WP-33): der zuletzt gesetzte Wunsch gewinnt, keine
 * Queue. Angewendet wird ausschliesslich in pl_instance_service(). */
void pl_instance_request_engine(PL_Instance* inst, int fftSize, int osamp);
/* Kompatibilitaets-Alias auf pl_instance_request_engine(). */
void pl_instance_request_reconfigure(PL_Instance* inst, int fftSize, int osamp);
/* Kanalzahl 1..PL_INSTANCE_MAX_CHANNELS; wird auf den gueltigen Bereich
 * begrenzt. Aus process() nur als Anforderung aufrufen (kein Umbau dort). */
void pl_instance_request_channels(PL_Instance* inst, int channels);
/* Stimmenzahl 1..PL_MAX_VOICES der Poly-Engine. */
void pl_instance_request_max_voices(PL_Instance* inst, int maxVoices);
/* Quellmodus (PL_PitchSource); steuert Poly-Aktivierung und Latenz-Pfad. */
void pl_instance_request_mode(PL_Instance* inst, int source);

/* WP-45 / Paket E.3 (NICHT Teil des Parameter-/State-Schemas):
 * Betriebsart des Phase-Lock/Abbildung der Synthese fuer den
 * Poly-Pfad: 0 = Aus, 1 = Phase-Lock, 2 = Gebiet
 * (ausserhalb 0..2 wird begrenzt).
 *
 * Thread-Sicherheit wie die uebrigen Wuensche: der Aufruf setzt nur einen
 * atomaren Wunsch (jeder Thread, allokationsfrei, kein Lock). Angewendet wird
 * er ausschliesslich im Control-Thread (service()/prepare/resync), ein Ort,
 * keine Sperre im Audio-Pfad. Kein Preset-/State-Einfluss, keine
 * Automatisierung, keine Parameter-ID; der Schalter wird nach der
 * A/B-Entscheidung wieder entfernt. */
void pl_instance_set_phase_lock(PL_Instance* inst, int mode);
/* Liefert den zuletzt gesetzten Modus (atomar, jeder Thread). Default VOLL. */
int  pl_instance_get_phase_lock(const PL_Instance* inst);

/* WP-60 (experimentell, NICHT Teil des Parameter-/State-Schemas):
 * Betriebsart der Formant-Stufe fuer den Poly-Pfad:
 * 0 = Ignore (Default, bit-identisch), 1 = Preserve, 2 = Remove
 * (ausserhalb 0..2 wird begrenzt).
 *
 * Thread-Sicherheit wie die uebrigen Wuensche: der Aufruf setzt nur einen
 * atomaren Wunsch (jeder Thread, allokationsfrei, kein Lock). Angewendet wird
 * er ausschliesslich im Control-Thread (service()/prepare/resync), ein Ort,
 * keine Sperre im Audio-Pfad. Kein Preset-/State-Einfluss, keine
 * Automatisierung, keine Parameter-ID. */
void pl_instance_set_formant_mode(PL_Instance* inst, int mode);

/* WP-62: Formant-Shift-Ratio 0..1 im LPC-Pfad (1.0 = Huelle bleibt stehen,
 * 0.0 = sie wandert mit der Tonhoehe). */
void   pl_instance_set_formant_shift(PL_Instance* inst, double ratio);
double pl_instance_get_formant_shift(const PL_Instance* inst);

/* WP-70a: Praegestaerke der Formant-Stufe 0..1 (1.0 = voller Erhalt,
 * 0.0 = neutral). Wirkt als Pol-Daempfung im LPC-Pfad, nicht als Dry/Wet. */
void   pl_instance_set_formant_mix(PL_Instance* inst, double mix);
double pl_instance_get_formant_mix(const PL_Instance* inst);
/* Liefert den zuletzt gesetzten Modus (atomar, jeder Thread). Default Ignore. */
int  pl_instance_get_formant_mode(const PL_Instance* inst);

/* WP-48b: waehlbarer Stimmen-Motor. 0 = Vocoder (Default), 1 = PSOLA.
 * Gespeist aus dem Parameter `engineMotor` (Choice 0/1, nicht automatisierbar);
 * der direkte Aufruf bleibt fuer Tests und Adapter erhalten. Der Aufruf setzt
 * nur einen atomaren Wunsch (jeder Thread, allokationsfrei, kein Lock);
 * angewendet wird er im Control-Thread als Swap-Reconfigure. Der Wechsel baut
 * die neue Engine, primt sie und tauscht klickfrei; die gemeldete Latenz folgt
 * der AKTIVEN Engine (Vocoder = 128 + FFT, PSOLA = 2 Perioden). */
void pl_instance_set_motor(PL_Instance* inst, int motor);
/* Aktiver Motor (0/1), atomar, jeder Thread. */
int  pl_instance_get_motor(const PL_Instance* inst);

void pl_instance_request_panic(PL_Instance* inst);

/* Control-Thread (GENAU EINER, siehe Thread-Vertrag): besitzt saemtliche
 * Rekonfigurations- und Latenz-Hoheit:
 *   1. Poly-GC + Build-Schleife (hoechstens EIN Build pro Aufruf),
 *   2. Latenzberechnung aus der AKTIVEN Konfiguration,
 *   3. pl_midi_delay_set_delay und Panik bei Latenzaenderung.
 * Der Dry-Tap folgt dem Swap der Poly-Engine; einen Codec-Abgleich gibt es
 * nicht mehr. Der Adapter ruft ausschliesslich dies und meldet das Ergebnis
 * an den Host. */
void pl_instance_service(PL_Instance* inst);

/* Gemeldete Latenz (beliebiger Thread). Liefert jederzeit die zur AKTIVEN
 * Konfiguration passende Latenz der Poly-Engine (pl_poly_swap_get_latency).
 * Vor prepare() 0. Ein anstehender Wunsch aendert den Wert NICHT; das ist die
 * Latenz-Hoheit von WP-33. */
int  pl_instance_latency(const PL_Instance* inst);

/* ------------------------------------------------------------------ */
/*        Reconfig-Zustand: Wunsch vs. aktiv je Kategorie (WP-33)     */
/* ------------------------------------------------------------------ */

/* 1, solange irgendeine Kategorie noch nicht aktiv ist. */
int pl_instance_reconfigure_pending(const PL_Instance* inst);

/* Kanalzahl der AKTIVEN Engine (Aufbau-Kanaele der Poly-Engine).
 * 0 vor prepare(). */
int pl_instance_active_channels(const PL_Instance* inst);
int pl_instance_active_max_voices(const PL_Instance* inst);
/* Aktiver Quellmodus (PL_PitchSource), erst nach Aktivierung im Service. */
int pl_instance_active_mode(const PL_Instance* inst);

/* ------------------------------------------------------------------ */
/*        Routing-Maske und -Plan (WP-43, UI/Diagnose)                */
/* ------------------------------------------------------------------ */
/* Der Plan wird ausschliesslich aus dem aktiven pitchSource abgeleitet
 * (pl_router_plan_for_source). Unbekannte Modi fallen auf FREE zurueck.
 * Kein Log, keine Allokation; aus jedem Thread lesbar. `out` wird immer
 * geschrieben. */
void pl_instance_route_plan(const PL_Instance* inst, PL_RoutePlan* out);

/* 1, wenn die jeweilige Kategorie noch nicht aktiv ist (fuer "Umschaltung
 * laeuft" in der UI; die UI selbst ist WP-52). */
int pl_instance_pending_engine(const PL_Instance* inst);
int pl_instance_pending_channels(const PL_Instance* inst);
int pl_instance_pending_max_voices(const PL_Instance* inst);
int pl_instance_pending_mode(const PL_Instance* inst);

/* Diagnose: kumulative Anwendungszaehler je Kategorie (WP-33). */
void pl_instance_request_stats(const PL_Instance* inst, PL_RequestStats* out);

/* Diagnose: Laufzaehler des Analyseblocks (allokationsfrei, atomar, aus jedem
 * Thread lesbar). Der Analyseblock setzt den Router-Plan durch:
 *   det2Runs : Bloecke, in denen der zweite Detektor (input_2) tatsaechlich
 *              lief  -> nur wenn blockPlan.det2_used (REFERENCE).
 *   reftRuns : Bloecke mit ausgefuehrtem Reference-Tracking
 *              -> nur wenn blockPlan.reft_used (REFERENCE).
 * In FREE/MIDI_MONO/MIDI_POLY bleiben beide 0 (kein ungenutzter Analysepfad). */
typedef struct {
    unsigned long long det2Runs;
    unsigned long long reftRuns;
    /* Poly-Stimmen-Laufzaehler (Idle-Skip/Priming, WP: Stille-Optimierung).
     * Nur im MIDI_POLY-Pfad sinnvoll; in anderen Modi 0. */
    unsigned long long voicesProcessed;
    unsigned long long voicesSkippedIdle;
    unsigned long long voicePrimeBlocks;
    unsigned long long voiceFrames;
} PL_InstanceAnalysisStats;

void pl_instance_analysis_stats(const PL_Instance* inst,
                                PL_InstanceAnalysisStats* out);

/* UI-/Diagnose-Auslese (atomar). */
void pl_instance_get_ui(const PL_Instance* inst, PL_UiState* out);

/* WP-75 (UI-Diagnose): Quell-k, NN-k und wirksamer Faktor der aktiven
 * Poly-Engine. `srcK`/`nnK` erhalten je `maxK` Werte (k1 zuerst); nnK ist 0,
 * wenn der Build ohne PL_ENABLE_FORMANT_NN gebaut wurde. Rueckgabe = Anzahl
 * gueltiger k. Nur lesend, allokationsfrei; fuer den Message-Thread. */
int pl_instance_get_formant_diag(const PL_Instance* inst, float* srcK,
                                 float* nnK, int maxK, float* factorOut);
/* Audio-Thread-Diagnose: kopiert nur Quell-k, Faktor, Zeitstempel und
 * Aktivitaet ohne NN-Inferenz. */
int pl_instance_get_formant_src_diag(const PL_Instance* inst, float* srcK,
                                     int maxK, float* factorOut,
                                     long long* timeOut, int* activeOut);
/* UI-/Message-Thread-Diagnose: berechnet NN-k aus dem Seqlock-Snapshot. */
int pl_instance_compute_formant_nn_diag(const PL_Instance* inst,
                                        const float* srcK, int nSrcK,
                                        float factor, long long lpcTime,
                                        int lpcActive, float* nnK, int maxNnK);
int  pl_instance_state_get(const PL_Instance* inst, PL_InstanceState* out);

/* WP-34: Anzahl der bisher verworfenen Events einer Kategorie (monoton,
 * allokationsfrei, aus jedem Thread lesbar). Unbekannte Kategorie -> 0. */
unsigned long long pl_instance_dropped_events(const PL_Instance* inst,
                                              PL_EventKind kind);

/* Audit Paket D (D2): Adapter meldet hier vorab verworfene MIDI-In-Events
 * (z. B. wenn die 256-Slot-Staging-Buffer-Grenze im Host-Adapter erreicht
 * ist), damit kein Verlust ungezaehlt bleibt. Lock-frei, atomar. */
void pl_instance_note_midi_in_dropped(PL_Instance* inst,
                                      unsigned long long count);

/* ------------------------------------------------------------------ */
/*              Zustandsschema (WP-31, host-neutral)                  */
/* ------------------------------------------------------------------ */
/*
 * Deterministisches, hostneutrales Preset-/Session-Format (Schema 2).
 * Der Zustand gehoert dem Kern; Adapter uebersetzen nur noch.
 *
 * Geschrieben wird kompaktes, sortiertes UTF-8-JSON:
 *   {"schemaVersion":2,"params":{"pitchSemitones":0,"fftSize":2,...}}
 * - Schluessel sind die kanonischen Parameter-IDs; Werte sind Zahlen
 *   (Bool-Parameter auch als true/false akzeptiert). Float-Ausgabe ist
 *   locale-unabhaengig (Dezimalpunkt, keine -0), deterministisch und ohne Heap.
 *
 * gelesen werden:
 *  - UTF-8-JSON, schemaVersion 1 oder 2. Fehlende Parameter werden mit ihren
 *    Deskriptor-Defaults gefuellt; unbekannte Schluessel (z. B. kuenftige
 *    Parameter 96+) werden uebersprungen. In schemaVersion 1 wird der alte
 *    Choice-Wert von portamentoMode (0/1/2) auf -1/150/501 migriert.
 *  - Legacy-Binary "PLST" v1 (Little-Endian, TLV-Records): laengentolerant -
 *    fehlende hintere Parameter werden default-aufgefuellt, ueberzaehlige
 *    sichere, aber ungueltige Werte (NaN/Inf) abgelehnt.
 *  - Unbekannte Formatversionen => PL_STATE_ERR_VERSION.
 *  - Abgeschnittene Daten => PL_STATE_ERR_TRUNCATED.
 *  - Unplausible Struktur/Laengen => PL_STATE_ERR_CORRUPT.
 *
 * Es werden NUR audiorelevante Werte gespeichert. Laufzeit-/Pending-Zustand
 * (z. B. reconfigurePending, Build-/Fade-Zaehler) ist NICHT Teil des Formats.
 */
typedef enum {
    PL_STATE_OK = 0,
    PL_STATE_ERR_CAPACITY,    /* Zielpuffer zu klein */
    PL_STATE_ERR_MAGIC,       /* kein PitchLab-Zustand */
    PL_STATE_ERR_VERSION,     /* unbekannte Version */
    PL_STATE_ERR_TRUNCATED,   /* Daten enden mitten in einem Record */
    PL_STATE_ERR_CORRUPT      /* Record-Laenge/Struktur unplausibel */
} PL_StateResult;

/* Schreibt den aktuellen Zustand in dst. Reicht cap nicht, wird NICHTS
 * geschrieben und 0 zurueckgegeben. Sonst die geschriebene Groesse (Bytes).
 * Zwei Aufrufe mit identischem Zustand liefern byte-identische Ausgabe. */
size_t pl_instance_state_save(const PL_Instance* inst, void* dst, size_t cap);

/* Validiert VOLLSTAENDIG, bevor der Instanzzustand geaendert wird. Bei Erfolg:
 * Parameter spiegeln (resync-Semantik), Reconfigure-Wunsch setzen und eine
 * Panik anfordern - alles Message-Thread-/allokationsfrei, ohne Audio-Arbeit.
 * Bei Fehler bleibt die Instanz unveraendert. */
PL_StateResult pl_instance_state_load(PL_Instance* inst,
                                      const void* src, size_t n);

/* Formatversion des Zustandsschemas (aktuell 2; JSON). */
unsigned pl_instance_state_version(void);

#ifdef __cplusplus
}
#endif

#endif /* PL_INSTANCE_H_INCLUDED */
