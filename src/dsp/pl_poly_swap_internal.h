/*
 * PitchLab - Poly-Swap internal shared header (WP-121 Stage 2).
 *
 * Included exclusively by src/dsp/pl_poly_swap*.c. Not part of the public API.
 */

#ifndef PL_POLY_SWAP_INTERNAL_H_INCLUDED
#define PL_POLY_SWAP_INTERNAL_H_INCLUDED

#include "pl_poly_swap.h"
#include "pl_engine_params.h"
#include "pl_beatbox_sep.h"
#include "pl_mix.h"
#include "pl_latency.h"
#include "pl_lpc.h"
#include "pl_multires.h"
#include "sparta_pitch_shift.h"

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"
#else
#include "pl_formant_weights.h"
#endif

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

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

/* Klasse-2-Atomik (WP-32a): Parameter-Spiegel, die der Control-Thread setzt
 * und die der Build/Apply-Pfad liest; `enabled` zusaetzlich vom Audio-Thread
 * (hist_push). Relaxed genuegt. */
#define PL_POLY_LOAD_RLX(p)       atomic_load_explicit((p), memory_order_relaxed)
#define PL_POLY_STORE_RLX(p, v)   atomic_store_explicit((p), (v), memory_order_relaxed)

/* WP-32b: atomarer `active`-Engine-Zeiger. Audio-Thread veroeffentlicht mit
 * Release, alle Leser (inkl. Control-Thread-Setter) laden mit Acquire. */
#define PL_POLY_ACTIVE_LOAD(s)     atomic_load_explicit(&(s)->active, memory_order_acquire)
#define PL_POLY_ACTIVE_STORE(s, v) atomic_store_explicit(&(s)->active, (v), memory_order_release)

/* Crossfade-Laenge: 15 ms (Vorgabe ~10-20 ms). */
#define PL_SWAP_FADE_MS      ( 15.0f )

/* Historie-Puffer wird in prepare() dynamisch nach sampleRate + Maximallatenz
 * bemessen (historisch fix 16640; bei 96 kHz mit 16384-FFT zu klein). */

/* Ausgemusterte Engines: lock-freier SPSC-Ring statt Einzel-Slot, damit
 * schnelle Swaps keine Engine mehr ueberschreiben/leaken. */
#define PL_SWAP_RETIRED_CAP  ( 8 )

/* Anzahl der k-Vektoren der NN-Diagnose (volle 64er-Analyse). */
#define PL_PS_NN_K_COUNT     ( 64 )

/* Seqlock-Snapshot aller UI-/Diagnose-Telemetrie. Alle Nutzfelder sind atomar
 * (relaxed unter seq acquire/release + Fence) -> TSan-clean. */
typedef struct {
    _Atomic uint32_t seq;
    _Atomic int activeVoices;
    _Atomic int voiceNote[PL_MAX_VOICES];
    _Atomic int voiceState[PL_MAX_VOICES];
    _Atomic float voiceFactor[PL_MAX_VOICES];
    _Atomic float voiceSmoothedFactor[PL_MAX_VOICES];
    _Atomic float voiceBurstGain[PL_MAX_VOICES];
    _Atomic float lastWetRms;
    _Atomic float bbHarmRms;
    _Atomic float bbPercRms;
    _Atomic float agcGain;
    _Atomic float tbEnvPeak;
    _Atomic float humCents[PL_HUMANIZE_MAX_VOICES];
    _Atomic float humDelayMs[PL_HUMANIZE_MAX_VOICES];
    _Atomic float humFormantPct[PL_HUMANIZE_MAX_VOICES];
    _Atomic float humGain[PL_HUMANIZE_MAX_VOICES];
    _Atomic unsigned long long voicesProcessed;
    _Atomic unsigned long long voicesSkippedIdle;
    _Atomic unsigned long long voicePrimeBlocks;
    _Atomic unsigned long long voiceFrames;
    _Atomic float srcK[PL_LPC_ORDER];
    _Atomic int nSrcK;
    _Atomic float formantFactor;
    _Atomic long long lpcTime;
    _Atomic int lpcActive;
    _Atomic int formantModel;
    _Atomic int diagNnVoiced;
    _Atomic double sampleRate;
} PL_PolySwapDiag;

struct PL_PolySwap {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    _Atomic int enabled;
    /* Laufzeit-Parameter-Generation: Setter schreiben nur Spiegel + Gen;
     * der Audio-Thread wendet geaenderte Spiegel einmal an (Leerlauf ~0). */
    _Atomic uint32_t paramGen;
    uint32_t activeSeenGen;
    uint32_t fadingSeenGen;
    uint32_t primingSeenGen;
    /* Latenz der AKTIVEN Engine (ohne Fremd-Thread-Zugriff auf active). */
    _Atomic int cachedLatency;

    /* Konfigurations-Spiegel (Quelle fuer den Aufbau neuer Engines). */
    int    fftSize;         /* zuletzt akzeptierte/gebaute FFT (Message-Thread) */
    int    osamp;           /* zuletzt akzeptiertes/gebautes Oversampling */
    int    targetFft;       /* zuletzt gebaute FFT (Build-Spiegel, intern) */
    int    targetOsamp;     /* zuletzt gebautes Oversampling (Build-Spiegel) */

    /* Unified live parameter atomic mirror (WP-121 Stage 2 / Audit P1.1). */
    PL_EngineLiveAtomic liveMirror;

    const float*   dryOverride;
    int            dryOverrideLen;
    _Atomic int    voiceIsClone[PL_MAX_VOICES];
    _Atomic float  detF0;   /* vom Audio-Thread geschrieben, beim Build gelesen */
    _Atomic int    detVoiced;

    /* Audio-Thread besitzt diese Zeiger. */
    _Atomic(PL_PolyEngine*) active;
    PL_PolyEngine* fading;
    int    fadePos;
    int    fadeLen;
    int    fadeSamples;

    /* Budgetiertes Catch-Up-Priming (Audio-Thread, 2x Block Budget). */
    PL_PolyEngine* priming;
    int    primeNeed;
    _Atomic int primeRemaining;
    int    primeFed;
    long long primeCursorAbs;
    int    primingFft;
    int    primingOsamp;
    int    primingMotor;
    long long histAbs;
    _Atomic int lastPrimeChunk;

    /* Message -> Audio: pending. Audio -> Message: lock-free retired ring. */
    _Atomic(PL_PolyEngine*) pending;
    _Atomic(PL_PolyEngine*) retiredRing[PL_SWAP_RETIRED_CAP];
    _Atomic uint32_t retiredHead;
    _Atomic uint32_t retiredTail;
    _Atomic int fadingFlag;

    /* Gemeldete/aktivierte Konfiguration. */
    _Atomic int activeFft;
    _Atomic int activeOsamp;
    _Atomic int pendingFft;
    _Atomic int pendingOsamp;
    _Atomic int activeMotor;
    _Atomic int pendingMotor;
    _Atomic int desiredMotor;
    _Atomic int psyncWindowMs;
    _Atomic float detectorSyncMs;
    _Atomic int   detectorSyncMode;
    _Atomic float detectorSyncAutoMs;
    _Atomic int   syncActiveForMode;
    _Atomic int   multiResShortFft;
    _Atomic int   beatboxBypass;
    _Atomic int   activeBeatboxBypass;
    _Atomic int   pendingBeatboxBypass;
    int           primingBeatboxBypass;
    _Atomic int   formantLookahead;
    _Atomic int   activeFormantLookahead;

    /* Wunsch-Zustand vs. gebauter Zustand. */
    _Atomic int      desiredFft;
    _Atomic int      desiredOsamp;
    _Atomic unsigned desiredSeq;
    _Atomic unsigned builtSeq;

    /* Test-/Diagnose (nur Message-Thread). */
    int      testFailBuilds;
    unsigned buildCount;

    /* Noten-Spiegel (Audio schreibt, Message liest beim Neu-Trigger). */
    _Atomic int voiceNote[PL_MAX_VOICES];
    _Atomic int voiceVelocity[PL_MAX_VOICES];

    /* Puffer (nur Message-Thread allokiert). */
    float* scratchA[PL_MAX_CHANNELS];
    float* scratchB[PL_MAX_CHANNELS];
    float* hist[PL_MAX_CHANNELS];
    int    histPos;
    int    histCount;
    int    histLen;

    /* Seqlock-Diagnose. */
    PL_PolySwapDiag diag;

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    PL_FormantNN diagNn;
    int          diagNnInit;
    int          diagNnModel;
    long long    diagNnTime;
    float        diagNnBlend;
#endif
    _Atomic int    diagBusy;
};

/* Internal cross-TU helpers (pl_ps_* prefix). */
int  pl_ps_clamp_fft(int fft);
int  pl_ps_clamp_osamp(int os);
int  pl_ps_param_store_i(PL_PolySwap* s, _Atomic int* p, int v);
int  pl_ps_param_store_f(PL_PolySwap* s, _Atomic float* p, float v);
int  pl_ps_param_store_d(PL_PolySwap* s, _Atomic double* p, double v);
void pl_ps_param_commit(PL_PolySwap* s, int changed);
void pl_ps_apply_params(PL_PolySwap* s, PL_PolyEngine* e);
void pl_ps_sync_params(PL_PolySwap* s, PL_PolyEngine* e,
                       uint32_t* seenGen, int force);
void pl_ps_sync_voice_mirror(PL_PolySwap* s, const PL_PolyEngine* a);

void pl_ps_diag_init_defaults(PL_PolySwap* s);
void pl_ps_diag_publish(PL_PolySwap* s);
void pl_ps_diag_get_humanize(const PL_PolySwap* s,
                             float* outCents8,
                             float* outDelayMs8,
                             float* outFormantPct,
                             float* outGain);

#endif /* PL_POLY_SWAP_INTERNAL_H_INCLUDED */
