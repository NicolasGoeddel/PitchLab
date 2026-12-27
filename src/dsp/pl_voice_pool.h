/*
 * PitchLab - Voice-Pool (Meilenstein P6, Polyphonie/Harmonisierung)
 *
 * Verwaltet bis zu PL_MAX_VOICES unabhaengige Pitch-Shift-Engines
 * (sparta_pitchShift). Alle Engines werden in `prepare` vollstaendig
 * vorallokiert. Im Audio-Pfad wird NICHT allokiert, gelockt oder geloggt.
 *
 * Architektur (Spezifikation D.2/D.3):
 *  - Ein gemeinsamer 128-Sample-FIFO/Hop speist ALLE Stimmen mit demselben
 *    Frame -> sample-genaue Synchronitaet und identische Latenz
 *    (Quelle: pl_latency_samples(); siehe pl_latency.h).
 *  - Es gibt KEINE Carrier-Stimme mehr: jede Stimme traegt eine gespielte
 *    MIDI-Note. Ohne Note ist der Pool still.
 *  - maxVoices ist die Anzahl klingender Noten (1..PL_MAX_VOICES); die
 *    belegten Indizes sind 0..maxVoices-1.
 *
 * Kaltstart/Stealing: Neue Stimmen werden mit einer 85-ms-Warmup-Blende
 * eingeblendet, gestohlene Stimmen mit einer 20-ms-Fade-out-Blende
 * ausgeblendet, danach uebernimmt die neue Note. Das geschieht per
 * Sample-Envelope und ist damit klickfrei.
 *
 * Reines C, ohne JUCE/SAF.
 */

#ifndef PL_VOICE_POOL_H_INCLUDED
#define PL_VOICE_POOL_H_INCLUDED

#include "pl_psola.h"   /* WP-48b: alternativer Voice-Motor */
#include "pl_wsola.h"   /* Paket D: WSOLA-Voice-Motor */
#include "pl_multires.h"/* Paket F: 2-Band Multi-Resolution FFT */
#include "pl_lpc.h"     /* gemeinsame LPC-Analyse (PL_LpcShared) */
#include <stdint.h>     /* WP-100: uint16_t Trigger-Masken */

#ifdef __cplusplus
extern "C" {
#endif

/** Harte Obergrenze der Stimmen (Anzahl klingender Noten), Spez. D.5/G.4 / Paket M. */
#define PL_MAX_VOICES        ( 16 )

/** Gemeinsame Frame-/Hop-Groesse (128 Samples), wie der Codec. */
#define PL_POLY_FRAME_SIZE   ( 128 )

/** FFT-Groesse der Poly-Engines (Default-Konfiguration; Latenz ueber
 *  pl_latency_samples(), siehe pl_latency.h). */
#define PL_POLY_FFT_SIZE     ( 4096 )

/** Oversampling der Poly-Engines. */
#define PL_POLY_OSAMP        ( 4 )

/** Warmup-Blende neuer Stimmen: 85 ms. */
#define PL_WARMUP_MS         ( 85.0f )

/** Anticlick-Fade am Ende des Primings: 10 ms. Eine reaktivierte Stimme
 *  blendet nach Durchlaufen der Latenz mit dieser kurzen Rampe ein, damit der
 *  Uebergang von "stumm" auf "Signal" klickfrei ist (ohne die volle
 *  85-ms-Kaltstart-Blende und ohne zusaetzliche hoerbare Ansprache). */
#define PL_PRIME_FADE_MS     ( 10.0f )

/** WP-101b: kurze Eingangs-Einblendung (4 ms Halbkosinus) fuer jede frisch
 *  gestartete oder zurueckgesetzte Stimme. Verhindert die harte Sprungkante
 *  0 -> Live-Signal in frisch genullten Motor-Puffern/AA-Filtern (0 ms
 *  Zusatzlatenz, motor- und formantunabhaengig). */
#define PL_VOICE_IN_FADE_MS  ( 4.0f )

/** Steal-/Release-Blende: 20 ms. */
#define PL_STEAL_MS          ( 20.0f )

/** WP-119: Nahtlose Wiederaufnahme derselben Note (Note-Off -> Note-On).
 *  Liegt das Note-Off hoechstens so viele ms zurueck und klingt die alte
 *  Stimme noch in PL_VOICE_RELEASING aus, wird exakt derselbe Slot ohne
 *  DSP-Reset, Priming oder Humanizer-Retrigger fortgefuehrt (auch bei
 *  aktivem Per-Voice-ADSR). */
#define PL_SAME_NOTE_REATTACH_MS (15.0f)

/** WP-92 / WP-100c: Portamento-Parameter (`portamentoMode`, Ganzzahl -1..501):
 *   -1       = Off (Default: neue Noten snappen sofort, bit-identischer Bestand)
 *    0       = Overlap (0 ms Luecke: gleitet nur bei echt ueberlappenden Tasten)
 *    1..500  = Legato-Lueckentoleranz in ms (Note-Off -> Note-On bzw. Pause)
 *   501      = Always (gleitet auch nach beliebig langen Pausen) */
#define PL_PORTAMENTO_OFF         ( -1 )
#define PL_PORTAMENTO_OVERLAP     ( 0 )
#define PL_PORTAMENTO_LEGATO_MAX  ( 500 )
#define PL_PORTAMENTO_ALWAYS      ( 501 )

/** Standard-Legato-Fenster (150 ms) - zugleich Komfort-Alias fuer Presets/Tests. */
#define PL_PORTAMENTO_LEGATO      ( 150 )
#define PL_PORTAMENTO_LEGATO_MS   ( 150.0f )

/** Akkord-Anschlag-Cluster (40 ms): Toene innerhalb dieses Fensters gelten als
 *  Geschwister desselben Akkords (keine Portamento-Quelle fuereinander). */
#define PL_PORTAMENTO_CLUSTER_MS  ( 40.0f )

/* WP-100: Voice-Unison-Betriebsarten (Vertrag = Choice-Indizes von
 * PL_PARAM_VOICE_UNISON). */
#define PL_UNISON_OFF   ( 0 ) /* Default: 1x, 100 % bit-identischer Bestand */
#define PL_UNISON_2X    ( 1 ) /* Fester Faktor 2x pro Note / Harmoniestimme */
#define PL_UNISON_3X    ( 2 ) /* Fester Faktor 3x pro Note / Harmoniestimme */
#define PL_UNISON_4X    ( 3 ) /* Fester Faktor 4x pro Note / Harmoniestimme */
#define PL_UNISON_FILL  ( 4 ) /* Adaptives Auffuellen bis Max Voices        */
#define PL_UNISON_MAX   ( 4 )

/* Entprellzeit (ms) fuer adaptives Voice-Fill / Nachfuellen in MIDI Poly. */
#define PL_UNISON_FILL_DEBOUNCE_MS ( 40.0f )

/** Zeitkonstante der Pan-Positions-Glaettung: ~100 ms (kein Springen beim
 *  Hinzukommen/Wegfallen eines Tons). */
#define PL_PAN_SMOOTH_MS     ( 100.0f )

/** Max. Kanaele (mono/stereo). */
#ifndef PL_MAX_CHANNELS
# define PL_MAX_CHANNELS     ( 2 )
#endif

/** WP-48b: waehlbarer Motor je Stimme. Default ist der Vocoder; PSOLA und die
 *  pitch-synchrone FFT sind waehlbar und werden ueber den Swap-Rekonfigurations-
 *  pfad gebaut. Die Indizes 0/1 bleiben stabil. */
typedef enum {
    PL_VOICE_MOTOR_VOCODER  = 0,
    PL_VOICE_MOTOR_PSOLA    = 1,
    PL_VOICE_MOTOR_PSYNC    = 2,
    PL_VOICE_MOTOR_WSOLA    = 3,
    PL_VOICE_MOTOR_MULTIRES = 4
} PL_VoiceMotor;

/** Paket M: Betriebsarten fuer Aftertouch (Channel Pressure & Poly Aftertouch). */
typedef enum {
    PL_AFTERTOUCH_OFF     = 0,
    PL_AFTERTOUCH_VOLUME  = 1,
    PL_AFTERTOUCH_VIBRATO = 2
} PL_AftertouchMode;

/** Stimmen-Zustand. */
typedef enum {
    PL_VOICE_IDLE      = 0,  /* geparkt, kein Signal -> wird uebersprungen */
    PL_VOICE_ACTIVE    = 1,  /* klingt (Attack/Sustain) */
    PL_VOICE_RELEASING = 2,  /* Note-Off, fadet aus */
    PL_VOICE_STEALING  = 3,  /* wird gestohlen, fadet aus, dann neue Note */
    PL_VOICE_PRIMING   = 4   /* gerade aktiviert: Engine laeuft mit dem
                              * aktuellen Eingang, Ausgang bleibt stumm, bis
                              * die Latenz (pl_latency_samples) durchgelaufen
                              * ist. Danach -> ACTIVE. */
} PL_VoiceState;

/** WP-114: Per-Voice-ADSR-Stadium (nur fuer MIDI-Noten aktiv). */
typedef enum {
    PL_ENV_LEGACY  = 0,
    PL_ENV_ATTACK  = 1,
    PL_ENV_DECAY   = 2,
    PL_ENV_SUSTAIN = 3,
    PL_ENV_RELEASE = 4,
    /* WP-114d: 15-ms-Klickfrei-Dip vor erneutem Attack bei Noten-/Akkord-
     * Wechsel (nur MIDI Chord/Scale mit aktivem ADSR). */
    PL_ENV_RETRIGGER_DIP = 5
} PL_EnvStage;

/** WP-92: zuletzt gespielte/losgelassene Note als Glide-Quelle.
 *  Feste Tabelle in der Groesse des Stimmen-Pools, keine Allokation. */
typedef struct {
    int   valid;     /* 1 = Eintrag belegt */
    int   note;      /* MIDI-Note 0..127 (Ziel der losgelassenen Stimme) */
    float curMidi;   /* tatsaechlich gehoerte, gebrochene MIDI-Lage beim
                      * Loslassen (mitten im Glide: der aktuelle Zwischenwert) */
    float factor;    /* zuletzt geglaetteter Faktor beim Loslassen */
    float ageMs;     /* 0 beim Loslassen, waechst danach */
    int   consumed;  /* 1 = in diesem Akkord-Cluster schon gepaart */
} PL_RecentNote;

/** Eine Stimme. */
typedef struct {
    void*  engine;                          /* sparta_pitchShift-Handle */
    void*  psync;                           /* PL_Psync* (pitch-synchrone FFT;
                                             * dritter Motor, parallel
                                             * vorallokiert) */
    /* WP-71: zweite pitch-synchrone FFT NUR fuer den LPC-/Formant-Pfad
     * P(Residuum). Der Direktpfad (psync) laeuft immer auf dem Rohsignal, der
     * Formantpfad auf dem gedämpften/weißgefilterten Residuum; die Ausgaenge
     * werden mit derselben 20-ms-Blende gemischt wie bei PSOLA. Nur beim
     * PSYNC-Motor erzeugt (sonst NULL). */
    void*  psyncLpc;                        /* PL_Psync* (nur PSYNC-Motor) */
    PL_PsolaVoice* psola;                   /* WP-48b: PSOLA-Voice (parallel
                                             * vorallokiert; der Motor waehlt
                                             * zur Laufzeit den Pfad). Fix
                                             * WP-48: rechnet IMMER den
                                             * Direktpfad (P(x)) und bleibt
                                             * dadurch fuer das Zurueckschalten
                                             * warm. */
    /* Fix (WP-48): eigene PSOLA-Voice fuer den LPC-Pfad (P(Residuum)). Nur
     * aktiv bei PRESERVE bzw. waehrend des Umschalt-Vorlaufs. Getrennt, weil
     * PSOLA nicht gleichzeitig P(x) und P(e) liefern kann und das
     * Forward-Filter auf dem Direktsignal die Formanten ueberhoehen wuerde. */
    PL_PsolaVoice* psolaLpc;
    /* Paket D: WSOLA-Direktpfad und WSOLA-LPC-Pfad (nur beim WSOLA-Motor
     * vorallokiert, sonst NULL). */
    PL_WsolaVoice* wsola;
    PL_WsolaVoice* wsolaLpc;
    /* Paket F: 2-Band Multi-Res FFT Direkt- und LPC-Pfad (nur bei
     * PL_VOICE_MOTOR_MULTIRES vorallokiert, sonst NULL). */
    PL_MultiresVoice* multires;
    PL_MultiresVoice* multiresLpc;
    /* WP-61: LPC-Kette (Anregung/Klangkoerper) fuer den PSOLA-Motor. Nur
     * aktiv, wenn formantMode == PRESERVE; sonst ungenutzt. */
    void*  lpc;                             /* PL_Lpc* */
    float  lpcResid[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    float  lpcOut[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    float  outFIFO[PL_MAX_CHANNELS][PL_POLY_FRAME_SIZE];
    int    note;                            /* klingende Note (-1 = leer) */
    int    pendingNote;                     /* Note nach Steal-Fade (-1 = keine) */
    float  factor;                          /* aktuell angewandter Ziel-Faktor */
    float  pendingFactor;                   /* Faktor fuer pendingNote */
    /* WP-92: Startfaktor eines Portamento-Glides. Die DSP-Engine beginnt bei
     * diesem Faktor und laeuft dann auf `factor` (Ziel). Beim Priming wird
     * der Start erst am Ende des Primings gesetzt, damit die Stimme nicht
     * schon waehrend des stummen Vorlaufs einen Teil des Glides verliert. */
    float  startFactor;
    float  pendingStartFactor;              /* Startfaktor fuer pendingNote */
    /* WP-92 (Follow-up): EINE Basis-Glide vor Humanize/Vibrato. `glideCurMidi`
     * ist die gebrochene MIDI-Lage der Stimme (-1 = kein Portamento aktiv);
     * der Poly-Engine-Prozessor schiebt sie pro Frame Richtung `note` und
     * berechnet daraus den Basis-Faktor. `glideCurFactor` haelt den zuletzt
     * ausgegebenen Basis-Faktor (fuer FREE/Non-MIDI-Glide und als Haltewert,
     * wenn die Detection kurz aussetzt). */
    float  glideCurMidi;
    float  glideCurFactor;
    float  pendingGlideCurMidi;             /* Start-MIDI fuer pendingNote */
    /* Paket I.4: exakt der zuletzt in die aktive Pitch-Engine geschriebene
     * Faktor (inkl. Pitch Mode, MIDI Tracking, Offset, Glide, Pitch-Wheel und
     * Pro-Stimme-Vibrato). Reine Telemetrie fuer die UI - kein Einfluss auf
     * den Klang. Default 1.0; im Idle/Priming von aussen als 0 gemeldet. */
    float  appliedFactor;
    /* WP-46 Schritt 5: externer Faktor-Override. Ist valid != 0, verwendet
     * die Poly-Engine diesen Wert (plus globalen Halbton-Offset) statt der
     * Notenmathematik - REFERENCE schreibt so den Referenzfaktor direkt in
     * die Stimme. Default valid == 0 -> bisheriges Verhalten (neutral).
     * Reine Datenfelder: keine Allokation, kein Lock, kein zusaetzlicher
     * Zustand im Sample-Pfad. */
    float  factorOverride;
    int    factorOverrideValid;
    int    state;                           /* PL_VoiceState */
    int    primeRemaining;                  /* Priming-Restsamples (0 = kein
                                             * Priming; >0 = Ausgang stumm) */
    int    ranSinceReset;                   /* 1, sobald die Engine seit dem
                                             * letzten Reset einmal lief ->
                                             * eine spaetere Reaktivierung
                                             * braucht Priming. Eine frische
                                             * (nie gelaufene) Stimme startet
                                             * direkt ACTIVE (kein Priming). */
    float  gain;                            /* aktueller Mix-Gain 0..1 */
    float  gainInc;                         /* aktuell benutzte Gain-Rampe
                                             * (Kaltstart 85 ms bzw. kurzer
                                             * Anticlick-Fade nach Priming) */
    float  attackInc;                       /* Gain-Inkrement pro Sample */
    float  releaseInc;                      /* Gain-Dekrement pro Sample */
    /* WP-114: Per-Voice-ADSR. Default (A=0/D=0/S=100/R=20 ms) UND
     * isHeldVoice != 0 laufen exakt ueber die bisherige Legacy-Logik. */
    int    envStage;                        /* PL_EnvStage */
    int    isHeldVoice;                     /* 1 = hold_note/activate_slot */
    int    pendingIsHeldVoice;              /* Ziel-Flag beim Steal */
    float  envRelStart;                     /* Gain beim Release-Beginn */
    float  envRelStep;                      /* linearer Floor pro Sample */
    unsigned long long startOrder;          /* fuer Oldest-Steal */
    /* WP-100: Unison-Doubling & Clone-First Stealing.
     *   isClone    : 0 = Primaerstimme (echte gedrueckte Taste), 1 = Unison-Kopie.
     *   unisonRank : 0 = Primaerstimme, 1..PL_MAX_VOICES-1 = Kopien-Rang innerhalb
     *                derselben MIDI-Note (fuer symmetrisches Panning & Steal-Folge). */
    int    isClone;
    int    pendingIsClone;
    int    unisonRank;
    int    pendingUnisonRank;
    /* deterministische Dekorrelation: 1. Ordnung Allpass (kein Latenzversatz) */
    float  apCoef;
    float  apX1[PL_MAX_CHANNELS];
    float  apY1[PL_MAX_CHANNELS];
    float  panGain[PL_MAX_CHANNELS];        /* geglaetteter Equal-Power-Pan (1.0 bei mono) */
    float  panTargetGain[PL_MAX_CHANNELS];  /* Ziel-Pan (aus Tonhoehe) vor der Glaettung */
    /* Fix (WP-48): Umschaltblende Formant-Stufe <-> Direktpfad.
     * 1.0 = reiner Direktpfad, 0.0 = volle LPC/Formantstufe. Wird im
     * Audio-Pfad sampleweise linear ueber PL_POLY_FORMANT_BLEND_MS gefahren,
     * damit der Wechsel IGNORE <-> PRESERVE nicht hart umschaltet (Klick,
      * Pegel-Burst). Ein einziger Skalar, keine Allokation. */
     float  formantBlend;
     /* Fix (WP-48): Vorlauf des Forward-Filters vor dem Einblenden, in Samples.
      * Beim Wechsel auf PRESERVE wird die LPC-Synthese zunaechst bei
      * Ausgabe-Gewicht 0 gespeist, damit De-Emphasis/Hochpass/Forward-Filter
      * ihre Kaltstart-Transiente abbauen, BEVOR sie hoerbar eingeblendet werden.
      * Kein "Kette laeuft immer": nur rund um den Wechsel. Kein Alloc. */
     int    formantWarm;
     /* Fix (WP-72): Pegel-Einmessung waehrend des Vorlaufs. Direktpfad- und
      * LPC-Pfad-RMS schwanken mit dem Korn-Raster, deshalb werden sie als
      * gleitender Mittelwert ueber den ganzen Vorlauf gefuehrt und am Ende
      * einmal als Referenz uebernommen (Blende startet pegelgleich).
      * Nur waehrend formantWarm > 0 gepflegt, sonst unbenutzt. Kein Alloc. */
     float  warmInRms;
     float  warmPathRms;
     /* WP-75: laufender Pegelausgleich fuer "entfernen" (EMA aus
      * Direkt-RMS / P(e)-RMS). 0 = noch nicht eingemessen. */
     float  removeGain;
     /* Fix (WP-48): Lauf-/Reset-Buchhaltung der LPC-PSOLA. Sie wird ab dem
      * ersten PRESERVE-Frame gespeist (deterministischer Korn-Anker), laeuft bei
      * reinem IGNORE nicht und wird nur bei echter Wieder-Aktivierung nach IGNORE
      * zurueckgesetzt (verhindert veraltete Puffer, haelt den Anker stabil). */
     int    lpcWasRun;
     int    lpcHasRun;
     /* Paket A (Schritt 3): Pausieren des Direktpfads im eingeschwungenen
      * Formant-Modus. directWarm haelt beim Zurueckschalten auf IGNORE die
      * Blende solange auf LPC, bis der frisch gesetzte Direktpfad seine
      * Latenz durchlaufen hat. */
     int    directWarm;
     int    directWasRun;
     int    directHasRun;
     int    lastActiveFormant; /* letzter aktiver Formant-Modus fuer weiches Ausblenden */
     /* Paket M: Pro-Stimme-Expressivitaet (Velocity, Aftertouch, geglaettetes
      * Gain). Im Default neutral (velocity=127, depth=0, aftertouch=0 ->
      * exprGainCur == 1.0f -> 100 % bit-identisch). */
     int    velocity;          /* 1..127 (Default 127) */
     int    pendingVelocity;   /* Velocity fuer pendingNote beim Steal */
     float  polyAftertouch;    /* 0..1 Polyphonic Key Pressure */
     float  voiceAtCur;        /* 0..1 geglaetteter Aftertouch (tau ~20 ms) */
     float  exprGainCur;       /* geglaetteter Ausdrucks-Gain (tau ~18 ms) */
     /* WP-100c: Alter der aktiven Stimme (ms seit Note-On/Steal-Uebernahme)
      * fuer den Akkord-Geschwister-Schutz (< 40 ms = gleicher Akkord, keine
      * Portamento-Quelle), sowie Zeit seit Eintritt in PL_VOICE_RELEASING (ms)
      * fuer exakte Overlap-/Kurz-Luecken-Pruefung bei MIDI-Mono-Takeover. */
     float  activeAgeMs;
     float  releaseAgeMs;
     /* WP-119: sample-genaues Release-Alter fuer blockgroessen-unabhaengiges
      * Same-Note Re-Attach (auch in direkten Voice-Pool-Tests ohne tick_recent)
      * sowie gemerkte ADSR-Stufe vor dem Eintritt in PL_ENV_RELEASE. */
     int releaseSamples;
     int envPreRelStage;
     /* WP-101b: Eingangs-Einblendzaehler (0..inFadeLen Samples; inFadePos >=
      * inFadeLen = durchgelaufen, 0 % Dauer-CPU). */
     int    inFadePos;
     int    inFadeLen;
     /* WP-87b: Per-voice MPE / CLAP Note Expression identity & tuning.
      *   voiceChannel : 0 = legacy MIDI (match by note only), 1..16 = MPE/CLAP ch.
      *   voiceNoteId  : 0 = none, >0 = CLAP note_id + 1 (unique per note instance).
      *   exprTuneTarget / exprTuneCur : per-voice pitch offset in semitones
      *     (0.0f = exact legacy bypass, bit-identical). Snaps on Note-On, ~5 ms
      *     1-pole smoothing on live updates so 5 ms stepped bends stay smooth. */
     int voiceChannel;
     int32_t voiceNoteId;
     float exprTuneTarget;
     float exprTuneCur;
     int pendingVoiceChannel;
     int32_t pendingVoiceNoteId;
     float pendingExprTune;
 } PL_Voice;

typedef struct PL_VoicePool PL_VoicePool;

PL_VoicePool* pl_voice_pool_create(void);
void          pl_voice_pool_destroy(PL_VoicePool** pool);

/* (Re-)Konfiguration, ausschliesslich im Nicht-Audio-Thread aufrufen.
 * Allokiert alle Engines vorab. */
void pl_voice_pool_prepare(PL_VoicePool* pool, double sampleRate, int nChannels);

/* WP-48b: Motor der Stimmen. Vor prepare() setzen; der Wert wird beim Aufbau
 * in die Stimmen uebernommen. 0 = Vocoder (Default), 1 = PSOLA,
 * 2 = pitch-synchrone FFT. */
void pl_voice_pool_set_motor(PL_VoicePool* pool, int motor);
int  pl_voice_pool_get_motor(const PL_VoicePool* pool);

/* Pitch-synchrone FFT: Obergrenze der Fensterlaenge in ms. Vor prepare()
 * setzen; sie legt Latenz und FFT-Groesse fest. Keine Allokation im Aufruf. */
void pl_voice_pool_set_psync_window_ms(PL_VoicePool* pool, int windowMs);
int  pl_voice_pool_get_psync_window_ms(const PL_VoicePool* pool);

/* Multi-Res FFT (Paket F.1c): Wahl der kurzen Hochband-FFT (vor prepare(),
 * 0=Auto, 1=512, 2=1024, 3=2048) und Uebergangsfrequenz in Hz (400..4000,
 * live im Audio-Pfad ohne Rebuild aenderbar). */
void  pl_voice_pool_set_multires_short_fft(PL_VoicePool* pool, int shortChoice);
int   pl_voice_pool_get_multires_short_fft(const PL_VoicePool* pool);
void  pl_voice_pool_set_multires_split_hz(PL_VoicePool* pool, float splitHz);
float pl_voice_pool_get_multires_split_hz(const PL_VoicePool* pool);

/* Stellt FFT-Groesse/Oversampling der Stimmen-Engines ein (Nicht-Audio-Thread,
 * vor dem naechsten prepare wirksam). Default: PL_POLY_FFT_SIZE/PL_POLY_OSAMP. */
void pl_voice_pool_set_engine_config(PL_VoicePool* pool, int fftSize, int osamp);

/* Setzt alle Stimmen zurueck (Gains 0, Faktoren 1.0). Kein Alloc. */
void pl_voice_pool_reset(PL_VoicePool* pool);

/* Maximale Anzahl gleichzeitig klingender Noten 1..PL_MAX_VOICES. Keine Alloc. */
void pl_voice_pool_set_max_voices(PL_VoicePool* pool, int maxVoices);
int  pl_voice_pool_get_max_voices(const PL_VoicePool* pool);

/* WP-114: Per-Voice-ADSR fuer MIDI-Noten. Default 0/0/100/20 ms haelt den
 * Audio-Pfad und alle gehaltenen Voices (Free/Scale/Chord/Fixed Stack)
 * bit-identisch. Allokations- und lockfrei. */
void pl_voice_pool_set_env_adsr(PL_VoicePool* pool, float attackMs,
                                float decayMs, float sustainPct,
                                float releaseMs);

/* WP-114c/WP-114d: erlaubt die Per-Voice-ADSR fuer Harmony-Slots
 * (MIDI Chord und Scale). Default 0 (Fixed Stack/Free/Sidechain bleiben
 * unveraendert). */
void pl_voice_pool_set_harmony_env_enabled(PL_VoicePool* pool, int enabled);

/* WP-114d: startet fuer die in `slotMask` markierten, bereits klingenden
 * Harmony-Slots einen klickfreien Re-Attack (15-ms-Dip, dann Attack) oder bei
 * sehr kurzem Attack einen 5-ms-Anticlick. Bei Default-ADSR oder deaktiviertem
 * Harmony-Env ein sofortiger No-Op (bit-identisch). Kein Alloc, kein Lock. */
void pl_voice_pool_retrigger_harmony_slots(PL_VoicePool* pool,
                                           uint16_t slotMask);

/* Paket M: Velocity-Tiefe (0..1), Aftertouch-Modus (PL_AftertouchMode),
 * Channel Pressure (0..1) und Polyphonic Aftertouch (note, 0..1). Alle
 * Setter sind allokations- und lockfrei. */
void  pl_voice_pool_set_velocity_depth(PL_VoicePool* pool, float depth01);
void  pl_voice_pool_set_aftertouch_mode(PL_VoicePool* pool, int mode);
void  pl_voice_pool_set_channel_pressure(PL_VoicePool* pool, float pressure01);
void  pl_voice_pool_set_poly_aftertouch(PL_VoicePool* pool, int note, float pressure01);
float pl_voice_pool_get_voice_at(const PL_VoicePool* pool, int voice);

/* Wirksame Obergrenze (WP-46 Schritt 2). maxVoices bleibt der GEWUENSCHTE
 * Parameterwert; die Obergrenze begrenzt zusaetzlich, wie viele Stimmen
 * tatsaechlich betrieben werden:
 *   0              = neutral (nur maxVoices gilt, heutiges Verhalten)
 *   1..PL_MAX_VOICES = harte Obergrenze (fuer die Ein-Stimmen-Modi: 1)
 *
 * Default ist 0, also neutral. Die Reduktion schneidet HART ab: Stimmen
 * jenseits der Grenze werden im naechsten tick() sofort stumm geschaltet
 * (kein Fade) - Entscheidung des Nutzers, weil maxVoices ohnehin auf Maximum
 * gestellt und dort belassen wird. Kein Lock, keine Allokation; der Wert wird
 * als atomarer Spiegel gelesen. Abfrage der WIRKSAMEN Zahl getrennt vom
 * gewuenschten Parameterwert ueber pl_voice_pool_get_effective_max_voices(). */
void pl_voice_pool_set_voice_ceiling(PL_VoicePool* pool, int ceiling);
int  pl_voice_pool_get_voice_ceiling(const PL_VoicePool* pool);

/* min(maxVoices, ceiling) bzw. nur maxVoices bei ceiling == 0. Immer >= 1. */
int  pl_voice_pool_get_effective_max_voices(const PL_VoicePool* pool);

/* Glide-Zeit (ms) an die Engine-Smoothing weiterreichen (Nicht-Audio-Pfad). */
void pl_voice_pool_set_glide_ms(PL_VoicePool* pool, float ms);

/* WP-92: Portamento-Betriebsart (PL_PORTAMENTO_OFF/LEGATO/ALWAYS). Der Wert
 * wird geklemmt und gespiegelt; keine Allokation, kein Lock. Default OFF
 * laesst das Bestandsverhalten (neue Noten snappen) bit-identisch. */
void pl_voice_pool_set_portamento_mode(PL_VoicePool* pool, int mode);
int  pl_voice_pool_get_portamento_mode(const PL_VoicePool* pool);

/* WP-92: Alter der Recent-Note-History fortschreiben. Der Audio-Thread ruft
 * dies einmal pro Block mit der Blockdauer in ms auf. Allokations-/lockfrei. */
void pl_voice_pool_tick_recent(PL_VoicePool* pool, float dtMs);

/* WP-92 (Follow-up): Faktor der DSP-Engines einer Stimme SOFORT auf `factor`
 * setzen, OHNE `vo->factor` (das Ziel der Notenmathematik) oder Note/State zu
 * aendern. Damit kann die Poly-Engine den bereits geglaetteten Basis-Faktor
 * pro Frame durchreichen, waehrend die Motor-interne Glaettung umgangen wird.
 * Setzt auch `appliedFactor` (Telemetrie). Kein Alloc, kein Lock. */
void pl_voice_pool_snap_dsp_factor(PL_VoicePool* pool, int voice, float factor);

/* Experimentelle Betriebsart (WP-45): Identity Phase Locking aller
 * vorallokierten Stimmen-Engines: 0 = Aus, 1 = Phase-Lock, 2 = Gebiet
 * (ausserhalb 0..2 wird begrenzt). Der Wert wird gespiegelt, damit
 * jede spaeter in prepare() gebaute Engine ihn erbt. Nur Control-Thread
 * (service()/prepare); keine Allokation, kein Lock im Audio-Pfad. */
void pl_voice_pool_set_phase_lock_mode(PL_VoicePool* pool, int mode);

/* Experimentelle Betriebsart der Formant-Stufe (WP-60): 0 = Ignore,
 * 1 = Preserve, 2 = Remove (ausserhalb 0..2 wird begrenzt). Der Wert wird
 * gespiegelt, damit jede spaeter in prepare() gebaute Engine ihn erbt.
 * Nur Control-Thread (service()/prepare); keine Allokation im Audio-Pfad. */
void pl_voice_pool_set_formant_mode(PL_VoicePool* pool, int mode);

/* Paket H / WP-103: Formant-Modellwahl (0 = Classic LPC, 1..N = NN-Modelle,
 * N + 1 = Cepstrum LPC). Reine Zeiger-/Indexoperation auf allen Stimmen und
 * der Diagnose-Kurve; keine Allokation, kein Rebuild. Nur Control-Thread. */
void pl_voice_pool_set_formant_model(PL_VoicePool* pool, int modelIndex);
int  pl_voice_pool_get_formant_model(const PL_VoicePool* pool);
int  pl_voice_pool_formant_cepstrum_index(void);

/* WP-111: optionaler zentrierter LPC-Lookahead (+6,7 ms). Reine
 * Konfiguration, allokationsfrei; wirkt auf die gemeinsame Analyse und alle
 * Stimmen-LPC-Instanzen. Ueberlebt prepare(). */
void pl_voice_pool_set_formant_lookahead(PL_VoicePool* pool, int enabled);
int  pl_voice_pool_get_formant_lookahead(const PL_VoicePool* pool);

/* WP-62: Formant-Shift-Ratio 0..1 (1.0 = Huelle bleibt stehen, 0.0 = sie
 * wandert mit der Tonhoehe). Wirkt nur im LPC-Pfad (formantMode PRESERVE). */
void pl_voice_pool_set_formant_shift(PL_VoicePool* pool, double ratio);

/* WP-70a: Praegestaerke der Formant-Stufe 0..1 (1.0 = Erhalt, 0.0 = neutral). */
void pl_voice_pool_set_formant_mix(PL_VoicePool* pool, double mix);

/* WP-98: Pro-Stimme-Formant-Skalierung (1.0 = neutral). Wirkt auf Vocoder
 * (Cepstrum) und alle LPC-Motoren (PSOLA/PSYNC/WSOLA/MULTIRES). Bereich
 * [0.5, 2.0]; allokationsfrei, Audio-Thread-tauglich. */
void pl_voice_pool_set_voice_formant_scale(PL_VoicePool* pool, int voice,
                                           float scale);

/* WP-62-Rest: LPC-Ordnung (4..64, Default 64). Wirkt nur im LPC-Pfad. Kein
 * Umbau/keine Allokation - die LPC-Puffer sind auf die Maximalordnung
 * dimensioniert, `order` begrenzt nur die Schleifen. Nur Control-Thread. */
void pl_voice_pool_set_lpc_order(PL_VoicePool* pool, int order);

/* Gemeinsame Koeffizientenschaetzung dieses Verbunds. Sie laeuft einmal pro
 * Frame/Kanal (statt je Stimme), sobald mindestens eine Stimme sie braucht.
 * Der Audio-Pfad ruft pl_lpc_shared_process() hoechstens einmal je Frame auf.
 * Rueckgabe NULL, wenn nicht aufgebaut (dann schaetzen die Stimmen selbst). */
PL_LpcShared* pl_voice_pool_get_lpc_shared(PL_VoicePool* pool);

/* Stereo-Spread 0..1 (0 = alle mittig). Deterministisch, nur Pan-Gains.
 * Der Spread-Wert wird gespeichert; die eigentliche Positionsberechnung
 * (nach Tonhoehe) erfolgt in der Poly-Engine pro Block. */
void pl_voice_pool_set_spread(PL_VoicePool* pool, float spread01);

/* Setzt die ZIEL-Pan-Position einer Stimme (-1 = links .. +1 = rechts).
 * Die Engine berechnet die Position aus der Tonhoehe; der Pool glaettet sie
 * per `tick` (~100 ms) und leitet die Equal-Power-Gains ab. */
void pl_voice_pool_set_pan_position(PL_VoicePool* pool, int voice, float pos);

/* Liefert den aktuell geglaetteten Faktor der Engine einer Stimme (Diagnose/
 * Test: Nachweis, dass der Start sofort auf dem Zielwert steht). */
float pl_voice_pool_get_smoothed_factor(const PL_VoicePool* pool, int voice);

/* Note-On: Allokation nach (identische Note) -> frei -> quietest -> oldest.
 * Rueckgabe: Stimmen-Index oder -1. */
int pl_voice_pool_note_on(PL_VoicePool* pool, int note, float factor);
int pl_voice_pool_note_on_vel(PL_VoicePool* pool, int note, int velocity, float factor);

/* WP-87b: Channel/noteId-scoped note & expression APIs.
 *   channel = 0 && noteId == 0 : legacy note-only matching (bit-identical).
 *   noteId > 0                 : matches strictly by voiceNoteId.
 *   channel > 0 && noteId == 0 : matches strictly by (voiceChannel, note). */
int pl_voice_pool_note_on_expr(PL_VoicePool* pool, int note, int velocity, float factor,
                               int channel, int32_t noteId, float initTuneSemis);
/* Extended unison note-on carrying per-voice identity (used by
 * pl_poly_engine_note_on_expr). Legacy note_on_unison forwards with zeros. */
int pl_voice_pool_note_on_unison_expr(PL_VoicePool* pool, int note, int velocity, float factor,
                                      int monoMode, int channel, int32_t noteId,
                                      float initTuneSemis, uint16_t* triggeredMaskOut);
void pl_voice_pool_note_off_expr(PL_VoicePool* pool, int note, int channel, int32_t noteId);
void pl_voice_pool_set_voice_tuning_expr(PL_VoicePool* pool, int note, int channel, int32_t noteId,
                                         float tuneSemis, int snapNow);
void pl_voice_pool_set_voice_pressure_expr(PL_VoicePool* pool, int note, int channel,
                                           int32_t noteId, float pressure01);
/* WP-87b: frame-rate 1-pole coefficient of the per-voice tuning smoother
 * (5 ms time constant at PL_POLY_FRAME_SIZE). Read by the poly engine. */
float pl_voice_pool_get_expr_tune_coef(const PL_VoicePool* pool);

/* Dauerhaft gehaltene Note (WP-46 Schritt 3, FREE-Pfad).
 *
 * Wie note_on, aber fuer eine Note, die NICHT von einem eingehenden
 * MIDI-Ereignis stammt: sie wird vom Audio-Thread einfach wieder gesetzt, wenn
 * sie fehlt (Panik/All-Notes-Off/Event-Ueberlauf). Anders als note_on
 * ueberspringt sie die 20-ms-Steal-Blende, wenn die Ziel-Stimme noch
 * ausklingt: Note und Faktor werden uebernommen, der aktuelle Gain bleibt
 * stehen (kein Aussetzer, kein Klick). Nur bei einer wirklich freien Stimme
 * startet die 85-ms-Einblendung wie bei note_on. Kein Alloc, kein Lock.
 * Rueckgabe: Stimmen-Index oder -1. */
int pl_voice_pool_hold_note(PL_VoicePool* pool, int note, float factor);

/* WP-81a: slot-genaue Aktivierung fuer den Skalen-Harmonizer.
 *
 * Anders als note_on wird NICHT der naechste freie Slot gewaehlt, sondern
 * genau `voice` (feste Rollen-Slots). Eine freie Stimme startet mit der
 * vorhandenen Einblend-/Priming-Logik; eine ausklingende Stimme wird ohne
 * neue Blende uebernommen (Gain bleibt stehen). Der Ziel-Faktor folgt bei
 * einer Uebernahme der normalen Glide-Glaettung.
 * Kein Alloc, kein Lock. Rueckgabe: Stimmen-Index oder -1. */
int pl_voice_pool_activate_slot(PL_VoicePool* pool, int voice, int note,
                                int velocity, float factor);

/* WP-81a: eine einzelne Rolle in die 20-ms-Release-Blende schicken. */
void pl_voice_pool_release_slot(PL_VoicePool* pool, int voice);

/* Stimmen-Uebernahme ohne neue Stimme (WP-49, Ein-Stimmen-Modi).
 *
 * Anders als note_on startet dies KEINE neue Stimme und blendet NICHT ein:
 * eine laufende (ACTIVE/PRIMING) oder ausklingende (RELEASING/STEALING)
 * Stimme bekommt ausschliesslich die neue Note und den neuen Ziel-Faktor.
 * Der aktuelle Gain bleibt stehen (bei RELEASING/STEALING wird die Stimme
 * wieder ACTIVE und laeuft von ihrem aktuellen Gain aus weiter), es gibt
 * weder die 20-ms-Verdraengungsblende noch ein neues 85-ms-Einschwingen.
 * Die Tonhoehe folgt ueber die vorhandene Glide-Glaettung (glideMs); bei
 * glideMs == 0 steht der Ziel-Faktor sofort.
 *
 * Ist KEINE Stimme vorhanden (alle IDLE, also der erste Ton aus der Stille),
 * liefert die Funktion -1 - der Aufrufer startet dann regulaer per note_on,
 * damit die Einblendung als Schutz gegen Knackser erhalten bleibt.
 *
 * Kein Alloc, kein Lock. Rueckgabe: Stimmen-Index oder -1. */
int pl_voice_pool_takeover_note(PL_VoicePool* pool, int note, float factor);
int pl_voice_pool_takeover_note_vel(PL_VoicePool* pool, int note, int velocity,
                                    float factor);

/* Note-Off: zugehoerige Stimme in die Release-Blende. */
void pl_voice_pool_note_off(PL_VoicePool* pool, int note);

/* ------------------------------------------------------------------------- */
/* WP-100: Unison-Doubling & adaptives Voice-Fill                            */
/* ------------------------------------------------------------------------- */
/* Betriebsart 0..PL_UNISON_MAX; geklemmt, allokations-/lockfrei. */
void pl_voice_pool_set_unison_mode(PL_VoicePool* pool, int mode);
int  pl_voice_pool_get_unison_mode(const PL_VoicePool* pool);

/* Note-On mit optionalem Unison-Doubling. Im Modus PL_UNISON_OFF exakt
 * pl_voice_pool_note_on_vel(); `triggeredMaskOut` erhaelt dann nur das Bit der
 * Primaerstimme. Sonst werden bis zu K Stimmen (Primaer + K-1 Kopien) gestartet
 * (MIDI Mono sofort; MIDI Poly fix sofort, Fill erst nach der Entprellung). */
int  pl_voice_pool_note_on_unison(PL_VoicePool* pool, int note, int velocity,
                                  float factor, int monoMode,
                                  uint16_t* triggeredMaskOut);

/* Uebernahme (MIDI-Mono-Legato) fuer alle aktiven Unison-Stimmen. Im Modus
 * PL_UNISON_OFF exakt pl_voice_pool_takeover_note_vel(). */
int  pl_voice_pool_takeover_unison_vel(PL_VoicePool* pool, int note,
                                       int velocity, float factor,
                                       uint16_t* triggeredMaskOut);

/* Gleicht die Stimmenverteilung an die aktuelle Betriebsart an (Fill bzw.
 * 2x..4x). Laeuft einmal pro Block; O(1) im Ruhezustand und in Off (1x).
 * Rueckgabe: Bitmaske neu gestarteter Stimmen (0 = nichts passiert). */
uint16_t pl_voice_pool_reconcile_unison(PL_VoicePool* pool, float dtMs,
                                        int monoMode, int forceNow);

/* Alle Noten aus (Pool wird still). */
void pl_voice_pool_all_off(PL_VoicePool* pool);

/* Externer Faktor-Override einer Stimme (WP-46 Schritt 5, REFERENCE).
 *
 * valid != 0: die Poly-Engine setzt die Stimme auf factor (plus globalen
 * Halbton-Offset) statt sie aus der Note zu berechnen.
 * valid == 0: neutral, bisheriges Verhalten (Default).
 *
 * Schreibt ausschliesslich zwei Felder der Stimme; kein Alloc, kein Lock.
 * Aufruf im Audio-Pfad ist zulaessig (der Swap-Layer wendet den Spiegel
 * ohnehin einmal pro Block im Audio-Thread an). */
void  pl_voice_pool_set_factor_override(PL_VoicePool* pool, int voice,
                                        float factor, int valid);
int   pl_voice_pool_get_factor_override_valid(const PL_VoicePool* pool,
                                              int voice);
float pl_voice_pool_get_factor_override(const PL_VoicePool* pool, int voice);

/* Ziel-Faktor einer klingenden Note nachziehen (fuer RELATIVE_INPUT). */
void pl_voice_pool_set_voice_factor(PL_VoicePool* pool, int voice, float factor);

/* Ziel-Faktor SOFORT setzen (Snap, ohne Glide). Wird beim Attack
 * (unvoiced -> voiced) benutzt, damit die Stimme nicht vom alten Faktor
 * hochgleitet. Amplitude/Warmup bleibt unberuehrt. */
void pl_voice_pool_snap_voice_factor(PL_VoicePool* pool, int voice, float factor);

/* Periode im PSOLA-Pfad sofort setzen (Snap ohne 60-ms-Periodenglaettung). */
void pl_voice_pool_snap_voice_period(PL_VoicePool* pool, int voice,
                                     float periodSamples);

/* Zugriff fuer den Poly-Engine-Prozessor. */
PL_Voice* pl_voice_pool_get_voice(PL_VoicePool* pool, int voice);
int       pl_voice_pool_get_nvoice(const PL_VoicePool* pool);

/* WP-75 (Diagnose/UI): aktuelle k1..k12 der Quell- und der NN-Huelle.
 * `srcK` erhaelt die ersten `maxK` k der geteilten Analyse (k1 zuerst),
 * `nnK` die geglaetteten Ziel-k der ersten Stimme mit gelaufener Inferenz.
 * Rueckgabe = Anzahl gueltiger Werte (0 = keine Daten). Nur fuer UI/Tests;
 * NICHT im Audio-Pfad aufrufen. */
/* Paket D.3: Voiced-Status fuer die NN-Diagnosekurve (atomar, Audio-Thread). */
void pl_voice_pool_set_nn_voiced(PL_VoicePool* pool, int voiced);

int pl_voice_pool_get_formant_diag(PL_VoicePool* pool, float* srcK,
                                   float* nnK, int maxK, float* factorOut);

/* Leichtgewichtige reine Kopier-Diagnose fuer den Audio-Thread (keine
 * NN-Inferenz, kein Schreiben auf diagNn). */
int pl_voice_pool_get_formant_src_diag(const PL_VoicePool* pool, float* srcK,
                                       int maxK, float* factorOut,
                                       long long* timeOut, int* activeOut);

/* UI-/Message-Thread-Helfer: berechnet NN-k aus einem Seqlock-Snapshot,
 * damit pl_formant_nn_predict() niemals auf dem Audio-Thread laeuft. */
int pl_voice_pool_compute_formant_nn_diag(PL_VoicePool* pool, const float* srcK,
                                          int nSrcK, float factor,
                                          long long lpcTime, int lpcActive,
                                          float* nnK, int maxNnK);

/* Envelope aller Stimmen um EIN Sample fortschreiben (im Sample-Loop). */
void pl_voice_pool_tick(PL_VoicePool* pool);

/* Ein Ausgangssample einer Stimme: Allpass-Dekorrelation + Gain + Pan. */
float pl_voice_pool_voice_sample(PL_VoicePool* pool, int voice, int ch, float raw);

/* Summe der Mix-Gains der klingenden Noten (fuer die Normalisierung). */
float pl_voice_pool_gain_sum(const PL_VoicePool* pool);

/* Anzahl aktiver Stimmen (Zustand != IDLE) fuer UI/Diagnose. */
int pl_voice_pool_active_count(const PL_VoicePool* pool);

/* Audit Paket D (D1): Verarbeitungs-/Mischgrenze inklusive Stimmen jenseits
 * von maxVoices, die nach einer Reduktion noch klickfrei ausblenden.
 * Ohne solche Stimmen exakt maxVoices (kein Dauer-Overhead). */
int pl_voice_pool_process_limit(const PL_VoicePool* pool);

/* 1, wenn die Stimme im aktuellen Zustand verarbeitet werden muss
 * (jede Nicht-IDLE-Stimme inkl. PRIMING). Reine IDLE-Stimmen ohne Note
 * liefern 0 -> sie werden im Audio-Pfad vollstaendig uebersprungen (kein
 * Tick, kein Gain, keine Pan-Aktualisierung, kein FFT-Frame). */
int pl_voice_pool_voice_needs_process(const PL_VoicePool* pool, int voice);

/* Restliche Priming-Samples einer Stimme (0 = kein Priming aktiv). */
int pl_voice_pool_voice_prime_remaining(const PL_VoicePool* pool, int voice);

#ifdef __cplusplus
}
#endif

#endif /* PL_VOICE_POOL_H_INCLUDED */
