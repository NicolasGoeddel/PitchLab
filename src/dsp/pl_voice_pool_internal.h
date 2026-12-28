/*
 * PitchLab - Voice-Pool internal shared header (WP-121 Stage 3).
 *
 * Included exclusively by src/dsp/pl_voice_pool*.c. Not part of the public API.
 */

#ifndef PL_VOICE_POOL_INTERNAL_H_INCLUDED
#define PL_VOICE_POOL_INTERNAL_H_INCLUDED

#include "pl_voice_pool.h"
#include "sparta_pitch_shift.h"
#include "pl_latency.h"
#include "pl_psync.h"
#include "pl_lpc.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"
#else
#include "pl_formant_weights.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* WP-75: Anzahl der k, die das Netz verarbeitet (k1..k12). Lokal definiert,
 * damit die Diagnose auch ohne NN-Build uebersetzt. */
/* WP-75: Das Netz liefert seit dem Umbau den vollen 64er-Vektor. */
#define PL_VP_NN_K_COUNT ( 64 )

/* WP-100: kleiner Integer-Vergleich fuer die Unison-Verteilung. */
#define PL_VP_MIN(a, b) (((a) < (b)) ? (a) : (b))

/* Klasse-2-Atomik (WP-32a): `maxVoices` wird vom Control-Thread gesetzt und
 * im Audio-Thread als Schleifengrenze gelesen. Relaxed genuegt. Jede
 * Audio-Funktion laedt den Wert EINMAL in eine lokale Kopie (konsistente
 * Grenzen innerhalb der Funktion, Wirkzeitpunkt unveraendert). */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PL_ATOMIC_INT            _Atomic int
# define PL_ATOMIC_FLOAT          _Atomic float
# define PL_ATOMIC_LOAD_RLX(p)    atomic_load_explicit((p), memory_order_relaxed)
# define PL_ATOMIC_STORE_RLX(p, v) atomic_store_explicit((p), (v), memory_order_relaxed)
# define PL_ATOMIC_ADD_RLX(p, v)  atomic_fetch_add_explicit((p), (v), memory_order_relaxed)
#else
# define PL_ATOMIC_INT            int
# define PL_ATOMIC_FLOAT          float
# define PL_ATOMIC_LOAD_RLX(p)    (*(p))
# define PL_ATOMIC_STORE_RLX(p, v) (*(p) = (v))
# define PL_ATOMIC_ADD_RLX(p, v)  ((*(p)) += (v))
#endif

#define PL_AT_SMOOTH_MS    ( 20.0f )
#define PL_EXPR_SMOOTH_MS  ( 18.0f )
#define PL_AT_VOL_BOOST    ( 1.41421356f )
/* WP-87b: time constant of the per-voice tuning smoother (frame rate). */
#define PL_EXPR_TUNE_SMOOTH_MS (5.0f)

struct PL_VoicePool {
    double sampleRate;
    int    nChannels;
    PL_ATOMIC_INT maxVoices;       /* 1..PL_MAX_VOICES (Anzahl klingender Noten) */
    PL_ATOMIC_INT voiceCeiling;    /* WP-46: wirksame Obergrenze, 0 = neutral */
    int    fftSize;                /* Engine-FFT der Stimmen (Default 4096) */
    int    osamp;                  /* Engine-Oversampling (Default 4) */
    int    motor;                  /* WP-48b: 0=Vocoder, 1=PSOLA, 2=PSYNC */
    int    psyncWindowMs;          /* dritter Motor: Fensterobergrenze in ms */
    int    multiResShortFft;       /* Paket F.1c: 0=Auto, 1=512, 2=1024, 3=2048 */
    float  multiResSplitHz;        /* Paket F.1c: Uebergangsfrequenz in Hz */
    int    primeSamples;           /* Grupppenlaufzeit (FRAME + FFT), die eine
                                    * reaktivierte Stimme stumm durchlaufen
                                    * muss, bevor ihr Ausgang hoerbar wird. */
    float  glideMs;
    /* WP-92: Portamento. Off = Bestandsverhalten (neue Noten snappen).
     * Die Recent-History ist eine feste Tabelle, keine Allokation. */
    int    portamentoMode;         /* PL_PORTAMENTO_* */
    PL_RecentNote recent[PL_MAX_VOICES];
    unsigned int usedActiveMask;   /* in diesem Cluster gepaarte Stimmen */
    float  chordClusterAgeMs;      /* ms seit dem letzten Note-On */
    float  spread;
    int    phaseLock;              /* WP-45/E.3-Modus: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    int    formantMode;            /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    int    formantModel;           /* Paket H: 0=Nativ, >=1=NN-Modell       */
    int    formantLookahead;       /* WP-111: optionaler +6,7-ms-Lookahead  */
    double formantShift;           /* WP-62: 1.0=Erhalt, 0.0=wandert mit */
    double formantMix;             /* WP-70a: Praegestaerke 0..1          */
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    /* WP-75: eigener, FORTLAUFENDER Netz-Zustand nur fuer die Anzeige. Damit
     * zeigt die NN-Kurve in jedem formantMode dieselbe (geglaettete)
     * Vorhersage. Vorher rechnete "bewahren" sie bei jeder Abfrage zustandslos
     * mit einem frischen Netz neu - deshalb sah sie dort anders aus (springend
     * statt geglaettet) und blieb bei Stille oben stehen. */
    PL_FormantNN diagNn;
    int          diagNnInit;
    long long    diagNnTime;       /* Analysezeit des letzten Diag-Aufrufs  */
    float        diagNnBlend;      /* Paket D.3: weiche Voiced-Blende 0..1  */
#endif
    PL_ATOMIC_INT diagNnVoiced;    /* Paket D.3: atomarer Voiced-Status     */
    int    lpcOrder;               /* WP-62-Rest: LPC-Ordnung 4..64       */
    /* Gemeinsame Koeffizientenschaetzung (einmal statt je Stimme). Alle
     * Stimmen haengen daran; die faktorabhaengige Nachbearbeitung bleibt je
     * Stimme. In prepare() vorallokiert. */
    PL_LpcShared* lpcShared;
    float  panCoef;                /* 1-Pol-Koeffizient der Pan-Glaettung */
    float  primeFadeInc;           /* Gain-Rampe des Anticlick-Fades nach Priming */
    /* WP-100: Unison-Betriebsart und Entprell-Zustand des Reconcilers. Nur
     * Audio-Thread schreibt die Zusatzfelder; unisonMode ist ein atomarer
     * Spiegel (Control-Thread setzt, Audio-Thread liest einmal pro Block). */
    PL_ATOMIC_INT unisonMode;      /* PL_UNISON_OFF..PL_UNISON_FILL */
    int    lastReconcileMode;      /* erkennt Live-Wechsel von unisonMode */
    int    lastReconcileMaxV;      /* erkennt Live-Wechsel von maxVoices  */
    float  unisonFillTimerMs;      /* Entprell-Timer seit letztem Note-Event */
    int    unisonFillPending;      /* 1 = nach Ablauf der Entprellzeit abgleichen */
    /* Paket M: Expressivitaet (Velocity, Aftertouch) */
    PL_ATOMIC_FLOAT velocityDepth; /* 0..1 */
    PL_ATOMIC_INT   aftertouchMode;/* PL_AftertouchMode */
    PL_ATOMIC_FLOAT channelPressure;/* 0..1 */
    float  atCoef;                 /* 1-Pol-Koeffizient Aftertouch (~20 ms) */
    float  exprCoef;               /* 1-Pol-Koeffizient Gain (~18 ms) */
    float exprTuneCoef; /* WP-87b: 1-Pol-Koeffizient Tuning (5 ms) */
    /* WP-114: Per-Voice-ADSR (atomare Spiegel + Audio-Thread-Cache). */
    PL_ATOMIC_FLOAT envAttackMs;
    PL_ATOMIC_FLOAT envDecayMs;
    PL_ATOMIC_FLOAT envSustainPct;
    PL_ATOMIC_FLOAT envReleaseMs;
    PL_ATOMIC_INT   envGen;
    PL_ATOMIC_INT   harmonyEnvEnabled;
    unsigned        envSeenGen;
    int             envIsDefault;
    float           envCachedA, envCachedD, envCachedS, envCachedR;
    float           envAttackInc;
    float           envDecayCoef;
    float           envSustainCoef;
    float           envReleaseCoef;
    float           envSustain01;
    /* Carbon 2 (T2-2): Voice-0 allpass bypass in mono modes (voiceCeiling == 1).
     * 0.0 = exact bypass, 1.0 = exact legacy allpass (100 % bit-identical for
     * polyphonic modes). Linear 10 ms ramp handles live MIDI Mono Unison toggles
     * without clicks; snaps immediately on cold start or while Voice 0 is IDLE. */
    float           v0ApBlend;
    float           v0ApStep;
    int             v0ApInit;
    unsigned long long orderCounter;
    PL_Voice voices[PL_MAX_VOICES];
};

/* WP-114: ADSR-Bypass-Check (exakt die Legacy-Defaults). */

/* Internal cross-TU helpers (pl_vp_* prefix). */
int pl_vp_env_is_default(const PL_VoicePool* pool);
void pl_vp_env_refresh(PL_VoicePool* pool);
void pl_vp_env_active_step(PL_VoicePool* pool, PL_Voice* vo);
void pl_vp_begin_release(PL_VoicePool* pool, PL_Voice* vo);
int pl_vp_reattach_max_samples(const PL_VoicePool* pool);
int pl_vp_can_reattach_same_note(const PL_VoicePool* pool, const PL_Voice* vo, int note, int maxRelSamples);
void pl_vp_reattach_releasing(PL_VoicePool* pool, PL_Voice* vo, int vel, float factor);
void pl_vp_trigger_harmony_reattack(const PL_VoicePool* pool, PL_Voice* vo);
int pl_vp_effective_max(const PL_VoicePool* pool);
int pl_vp_is_nn_model(int modelIdx);
float pl_vp_compute_vel_gain(int velocity, float depth01);
void pl_vp_reset_all_factors(PL_Voice* vo, float factor);
void pl_vp_init_formant_path(const PL_VoicePool* pool, PL_Voice* vo);
void pl_vp_reset_dsp_state(const PL_VoicePool* pool, PL_Voice* vo, float factor);
float pl_vp_voice_current_factor(const PL_VoicePool* pool, int v);
void pl_vp_recent_record(PL_VoicePool* pool, int note, float curMidi, float factor);
void pl_vp_recent_invalidate_note(PL_VoicePool* pool, int note);
void pl_vp_recent_new_cluster(PL_VoicePool* pool);
float pl_vp_find_portamento_start_factor(PL_VoicePool* pool, int newNote, float targetFactor, float* srcMidiOut);
int pl_vp_note_on_vel_ex(PL_VoicePool* pool, int note, int velocity, float factor, int* reusedOut);
int pl_vp_note_on_vel_id_ex(PL_VoicePool* pool, int note, int velocity, float factor, int channel,
                            int32_t noteId, float initTuneSemis, int* reusedOut);
void pl_vp_clear_voice_identity(PL_Voice* vo);
int pl_vp_voice_matches_id(const PL_Voice* vo, int note, int channel, int32_t noteId);
int pl_vp_voice_pending_matches_id(const PL_Voice* vo, int note, int channel, int32_t noteId);

#endif /* PL_VOICE_POOL_INTERNAL_H_INCLUDED */
