/*
 * Copyright 2020 Leo McCormack
 *
 * Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH
 * REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY
 * AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT,
 * INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM
 * LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR
 * OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * @file pitch_shifter_codec.c
 * @brief Plugin-lokaler Codec-Wrapper um die Pitch-Shift-Engine
 *
 * Zusammenfuehrung von `pitch_shifter.c` und `pitch_shifter_internal.c`
 * (plugin-lokal, SAF-Submodul unveraendert).
 *
 * Thread-Safety (Plan-Schritt 7 / RC-6)
 * -------------------------------------
 * - Ein `atomic_flag`-Spinlock (`stateLock`) schuetzt den gesamten Codec-Zustand
 *   (Engine-Handles, aktive/pending Konfiguration, Progress-Text, FIFOs).
 * - Der AUDIO-PFAD (`pitch_shifter_process`) verwendet ausschliesslich
 *   `try_lock`. Schlaegt das fehl, wird der Block mit Stille uebersprungen und
 *   NIE blockiert. Es gibt also keinen Wartezustand im Audio-Callback.
 * - Der NICHT-AUDIO-PFAD (Init/Re-Init, Destroy, GUI-Getter) verwendet ein
 *   blockierendes `lock`. Da der Audio-Thread niemals blockiert, kann daraus
 *   keine Prioritaetsinversion / kein Deadlock entstehen.
 * - Die Re-Init-Anfrage (`reinitRequested`) wird von den Settern (die u.U. im
 *   Audio-Thread laufen) nur gesetzt. Die eigentliche, allokierende Init-Arbeit
 *   laeuft im Message-Thread (Timer) bzw. in `prepareToPlay`. Die teure
 *   Allocation passiert AUSSERHALB des Locks; nur der Handle-Tausch ist eine
 *   kurze kritische Sektion.
 * - Uebergang ohne Knacksen: Der alte Zustand laeuft weiter, waehrend die neue
 *   Engine gebaut wird. Nach dem Bau wird ein Fade-out der alten Engine
 *   (ueber den OLA-Ausgabestrom) gestartet, dann auf die neue Engine
 *   umgeschaltet und diese eingeblendet. Es wird NIE im Audio-Callback
 *   allokiert oder ein Mutex genommen.
 */

/* POSIX-Feature-Makro vor allen Includes setzen, damit `nanosleep` (via
   SAF_SLEEP) auch unter striktem -std=c11 sichtbar ist. */
#if !defined(_POSIX_C_SOURCE)
# define _POSIX_C_SOURCE 200809L
#endif

#include <stdlib.h>
#include <string.h>
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
# include <stdatomic.h>
# define PITCH_SHIFTER_HAVE_ATOMICS 1
#endif

#include "pitch_shifter_codec.h"
#include "sparta_pitch_shift.h"
#include "pl_latency.h"

/* ========================================================================== */
/*                            Internal Parameters                             */
/* ========================================================================== */

#ifndef PITCH_SHIFTER_FRAME_SIZE
# if defined(FRAME_SIZE) /* Use the global framesize if it is specified: */
#  define PITCH_SHIFTER_FRAME_SIZE ( FRAME_SIZE )  /**< Framesize, in time-domain samples */
# else /* Otherwise, the default framesize for this example is: */
#  define PITCH_SHIFTER_FRAME_SIZE ( 128 )         /**< Framesize, in time-domain samples */
# endif
#endif

/* Der Codec-Frame ist der feste Latenzanteil PL_LATENCY_FRAME. Weicht er
 * (ueber FRAME_SIZE) ab, ist die zentrale Latenzformel falsch -> Build-Fehler. */
#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(PITCH_SHIFTER_FRAME_SIZE == PL_LATENCY_FRAME,
               "Codec-Frame muss PL_LATENCY_FRAME entsprechen");
#endif

/** Laenge des Re-Init-Crossfades, in Samples (ca. 10,7 ms bei 48 kHz) */
#define PITCH_SHIFTER_FADE_LEN_SAMPLES ( 512 )

/** Re-Init-Uebergangszustaende (alle nur unter `stateLock` geschrieben) */
#define PITCH_SHIFTER_SWAP_NONE     ( 0 ) /**< kein Uebergang aktiv */
#define PITCH_SHIFTER_SWAP_FADE_OUT ( 1 ) /**< alter Zustand wird ausgeblendet */
#define PITCH_SHIFTER_SWAP_FADE_IN  ( 2 ) /**< neuer Zustand wird eingeblendet */

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) && !defined(__STDC_NO_ATOMICS__)
  typedef _Atomic PITCH_SHIFTER_FFTSIZE_OPTIONS _Atomic_PITCH_SHIFTER_FFTSIZE_OPTIONS;
  typedef _Atomic PITCH_SHIFTER_OSAMP_OPTIONS _Atomic_PITCH_SHIFTER_OSAMP_OPTIONS;
#else
  typedef PITCH_SHIFTER_FFTSIZE_OPTIONS _Atomic_PITCH_SHIFTER_FFTSIZE_OPTIONS;
  typedef PITCH_SHIFTER_OSAMP_OPTIONS _Atomic_PITCH_SHIFTER_OSAMP_OPTIONS;
#endif

/* ========================================================================== */
/*                                 Structures                                 */
/* ========================================================================== */

/** Main struct for the (plugin-lokalen) pitch_shifter */
typedef struct _pitch_shifter
{
    /* FIFO buffers */
    int FIFO_idx;                   /**< FIFO buffer index */
    float** inFIFO;                 /**< Input FIFO buffer */
    float** outFIFO;                /**< Output FIFO buffer */

    /* Engine handles: genau einer ist "aktiv", einer kann "pending" sein
       (gebaut, wartet auf das Ende des Fade-outs) und einer "reap" (im
       Audio-Thread ausgemustert, wird vom Nicht-Audio-Thread freigegeben). */
    void* hSmb;                     /**< aktive Engine */
    void* hSmbPending;              /**< fertig gebaute, noch nicht aktive Engine */
    void* hSmbReap;                 /**< ausgemusterte Engine (Freigabe durch Nicht-Audio-Thread) */

    /* Re-Init-Uebergang */
    int swapState;                  /**< see PITCH_SHIFTER_SWAP_* */
    float fadeGain;                 /**< aktueller Crossfade-Gain [0,1] */

    /* Zustands-Sperre (try_lock im Audio-Pfad, lock im Nicht-Audio-Pfad) */
#if defined(PITCH_SHIFTER_HAVE_ATOMICS)
    atomic_flag stateLock;
#endif

    /* internal */
    _Atomic_CODEC_STATUS codecStatus;  /**< see #CODEC_STATUS */
    _Atomic_FLOAT32 progressBar0_1; /**< Current (re)initialisation progress, between [0..1] */
    char* progressBarText;          /**< Current (re)initialisation step, string (unter Lock) */
    _Atomic_PROC_STATUS procStatus; /**< see #PROC_STATUS (nur informativ) */
    float sampleRate;               /**< Host sampling rate, in Hz */
    int firstInit;                  /**< flag, 1: `_init()` function has never been called */
    float inputFrame[MAX_NUM_CHANNELS][PITCH_SHIFTER_FRAME_SIZE];  /**< Current input frame */
    float outputFrame[MAX_NUM_CHANNELS][PITCH_SHIFTER_FRAME_SIZE]; /**< Current output frame */
    _Atomic_INT32 new_nChannels;    /**< (current value will be replaced by this after next re-init) */
    int fftFrameSize;               /**< FFT size der aktiven Engine */
    int stepsize;                   /**< Hop size der aktiven Engine, in Samples */

    /* angefragte (pending) Konfiguration */
    int pending_nChannels;          /**< Kanaele der gebauten Engine */
    int pending_fftFrameSize;       /**< FFT-Groesse der gebauten Engine */
    int pending_stepsize;           /**< Hop-Groesse der gebauten Engine */
    int pending_fftOption;          /**< FFT-Option der gebauten Engine (1-basiert) */
    int pending_osampOption;        /**< Osamp-Option der gebauten Engine (1-basiert) */

    /* aktive Konfiguration (fuer Rollback bei Allokationsfehler) */
    int active_nChannels;           /**< Kanaele der aktiven Engine */
    int active_fftOption;           /**< aktive FFT-Option (1-basiert) */
    int active_osampOption;         /**< aktive Osamp-Option (1-basiert) */

    /* user parameters */
    _Atomic_INT32 nChannels;        /**< Current number of input/output channels */
    _Atomic_INT32 reinitRequested;  /**< 1: Re-Init angefordert (atomar, nie blockierend) */
    _Atomic_FLOAT32 factorTarget;   /**< Ziel-Pitch-Faktor (1: neutral) */
    _Atomic_FLOAT32 factorSmoothed; /**< zuletzt von der Engine angewandter Faktor (GUI) */
    _Atomic_INT32 factorResetReq;   /**< 1: Faktor-Snap auf factorResetVal ausstehend */
    _Atomic_FLOAT32 factorResetVal; /**< Ziel-Faktor des ausstehenden Snaps */
    _Atomic_FLOAT32 smoothingTauMs; /**< Glättungszeit in ms; 0 = aus */
    _Atomic_INT32 binAxisInterp;    /**< 1: Faktor ueber die Bin-Achse interpolieren */
    _Atomic_INT32 phaseLock;        /**< WP-45/E.3-Modus: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    _Atomic_INT32 formantMode;      /**< WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    _Atomic_FLOAT32 outputTrimDb;   /**< Ausgangstrimm in dB */
    _Atomic_PITCH_SHIFTER_FFTSIZE_OPTIONS fftsize_option; /**< angefragte FFT-Option */
    _Atomic_PITCH_SHIFTER_OSAMP_OPTIONS osamp_option;     /**< angefragte Osamp-Option */

} pitch_shifter_data;

/* ========================================================================== */
/*                                Lock Helpers                                */
/* ========================================================================== */

#if defined(PITCH_SHIFTER_HAVE_ATOMICS)
/** Blockierendes Lock (NUR im Nicht-Audio-Pfad!). Audio waehlt try_lock. */
static void pitch_shifter_lock(pitch_shifter_data* pData)
{
    while (atomic_flag_test_and_set_explicit(&pData->stateLock, memory_order_acquire))
        SAF_SLEEP(1);
}

/** try_lock (Audio-Pfad). Rueckgabe 1 = Sperre erhalten, 0 = belegt. */
static int pitch_shifter_trylock(pitch_shifter_data* pData)
{
    return atomic_flag_test_and_set_explicit(&pData->stateLock, memory_order_acquire) ? 0 : 1;
}

static void pitch_shifter_unlock(pitch_shifter_data* pData)
{
    atomic_flag_clear_explicit(&pData->stateLock, memory_order_release);
}
#else /* ohne C11-Atomics: kein echter Schutz moeglich, aber buildbar halten */
static void pitch_shifter_lock(pitch_shifter_data* pData)   { (void)pData; }
static int  pitch_shifter_trylock(pitch_shifter_data* pData){ (void)pData; return 1; }
static void pitch_shifter_unlock(pitch_shifter_data* pData) { (void)pData; }
#endif

/* ========================================================================== */
/*                             Internal Functions                             */
/* ========================================================================== */

/** Kopiert einen String der Laenge nach in den festen Progress-Text-Puffer. */
static void pitch_shifter_copyText(char* dst, const char* src)
{
    size_t i = 0;
    if (dst == NULL)
        return;
    if (src != NULL) {
        for (; (i + 1) < PROGRESSBARTEXT_CHAR_LENGTH && src[i] != '\0'; i++)
            dst[i] = src[i];
    }
    dst[i] = '\0';
}

/** FFT-Groesse aus der (1-basierten) Option. */
static int pitch_shifter_fftSizeFromOption(PITCH_SHIFTER_FFTSIZE_OPTIONS option)
{
    switch (option) {
        default:
            /* fall through */
        case PITCH_SHIFTER_FFTSIZE_512:   return 512;
        case PITCH_SHIFTER_FFTSIZE_1024:  return 1024;
        case PITCH_SHIFTER_FFTSIZE_2048:  return 2048;
        case PITCH_SHIFTER_FFTSIZE_4096:  return 4096;
        case PITCH_SHIFTER_FFTSIZE_8192:  return 8192;
        case PITCH_SHIFTER_FFTSIZE_16384: return 16384;
    }
}

/** Osamp-Faktor aus der (1-basierten) Option. */
static int pitch_shifter_osampFromOption(PITCH_SHIFTER_OSAMP_OPTIONS option)
{
    switch (option) {
        default:
            /* fall through */
        case PITCH_SHIFTER_OSAMP_2:  return 2;
        case PITCH_SHIFTER_OSAMP_4:  return 4;
        case PITCH_SHIFTER_OSAMP_8:  return 8;
        case PITCH_SHIFTER_OSAMP_16: return 16;
        case PITCH_SHIFTER_OSAMP_32: return 32;
    }
}

/** Begrenzt die Glättungszeit auf 0 (=aus) oder [20, 300] ms */
static float pitch_shifter_clampSmoothingMs(float ms)
{
    if (!(ms > 0.0f))
        return 0.0f;
    if (ms < PITCH_SHIFTER_MIN_SMOOTHING_MS)
        return PITCH_SHIFTER_MIN_SMOOTHING_MS;
    if (ms > PITCH_SHIFTER_MAX_SMOOTHING_MS)
        return PITCH_SHIFTER_MAX_SMOOTHING_MS;
    return ms;
}

/** Reicht Glättungs-/Mapping-Parameter an eine Engine weiter (nicht im Audio-Pfad). */
static void pitch_shifter_configureEngine(pitch_shifter_data* pData, void* hSmb)
{
    if (hSmb == NULL)
        return;
    sparta_pitchShift_setSmoothingTimeSec(hSmb, (double)pData->smoothingTauMs * 0.001);
    sparta_pitchShift_setBinAxisInterpolation(hSmb, (int)pData->binAxisInterp);
    sparta_pitchShift_setPhaseLockMode(hSmb, (int)pData->phaseLock);
    sparta_pitchShift_setFormantMode(hSmb, (int)pData->formantMode);
    sparta_pitchShift_setOutputTrimDb(hSmb, (float)pData->outputTrimDb);
}

/** Schaltet aktiv -> pending um (nur unter Lock; Audio-Pfad aufrufend). */
static void pitch_shifter_performSwap(pitch_shifter_data* pData)
{
    if (pData->hSmbPending == NULL)
        return;

    /* Die bisher aktive Engine ausmustern; sie wird nach dem Fade-out nicht
       mehr benutzt und kann vom Nicht-Audio-Thread freigegeben werden. */
    pData->hSmbReap = pData->hSmb; /* kann beim allerersten Init NULL sein */
    pData->hSmb = pData->hSmbPending;
    pData->hSmbPending = NULL;
    pData->nChannels = pData->pending_nChannels;
    pData->fftFrameSize = pData->pending_fftFrameSize;
    pData->stepsize = pData->pending_stepsize;
    pData->active_nChannels = pData->pending_nChannels;
    pData->active_fftOption = pData->pending_fftOption;
    pData->active_osampOption = pData->pending_osampOption;
    pData->codecStatus = CODEC_STATUS_INITIALISED;
}

/**
 * Wendet den Re-Init-Crossfade auf `outputFrame` an (nur im Audio-Pfad,
 * unter Lock). Arbeitet ausschliesslich auf dem bereits berechneten Frame,
 * allokiert nichts und blockiert nicht.
 */
static void pitch_shifter_applyFade(pitch_shifter_data* pData)
{
    const float step = 1.0f / (float)PITCH_SHIFTER_FADE_LEN_SAMPLES;
    int ch, i, nCh;

    if (pData->swapState == PITCH_SHIFTER_SWAP_FADE_OUT) {
        nCh = (int)pData->nChannels;
        for (i = 0; i < PITCH_SHIFTER_FRAME_SIZE; i++) {
            const float g = pData->fadeGain;
            for (ch = 0; ch < nCh; ch++)
                pData->outputFrame[ch][i] *= g;
            pData->fadeGain -= step;
        }
        if (pData->fadeGain <= 0.0f) {
            pData->fadeGain = 0.0f;
            pitch_shifter_performSwap(pData);
            /* Fade-in startet erst im naechsten Frame, damit nicht das bereits
               ausgeblendete (alte) Ausgangsframe erneut skaliert wird. */
            pData->swapState = PITCH_SHIFTER_SWAP_FADE_IN;
        }
    }
    else if (pData->swapState == PITCH_SHIFTER_SWAP_FADE_IN) {
        nCh = (int)pData->nChannels;
        for (i = 0; i < PITCH_SHIFTER_FRAME_SIZE; i++) {
            const float g = pData->fadeGain;
            for (ch = 0; ch < nCh; ch++)
                pData->outputFrame[ch][i] *= g;
            pData->fadeGain += step;
            if (pData->fadeGain > 1.0f)
                pData->fadeGain = 1.0f;
        }
        if (pData->fadeGain >= 1.0f) {
            pData->fadeGain = 1.0f;
            pData->swapState = PITCH_SHIFTER_SWAP_NONE;
        }
    }
}

/**
 * Gibt eine vom Audio-Thread ausgemusterte Engine frei (Nicht-Audio-Pfad).
 *
 * Der Zeiger wird unter Lock entnommen; da der Audio-Thread nach dem Swap
 * nicht mehr auf die alte Engine zugreift und jeder Block unter Lock laeuft,
 * ist die Freigabe ausserhalb des Locks sicher.
 */
static void pitch_shifter_reapRetired(pitch_shifter_data* pData)
{
    void* dead = NULL;

    if (pData == NULL)
        return;

    pitch_shifter_lock(pData);
    if (pData->hSmbReap != NULL) {
        dead = pData->hSmbReap;
        pData->hSmbReap = NULL;
    }
    pitch_shifter_unlock(pData);

    if (dead != NULL)
        sparta_pitchShift_destroy(&dead);
}

/* ========================================================================== */
/*                               Main Functions                               */
/* ========================================================================== */

void pitch_shifter_create
(
    void ** const phPS
)
{
    pitch_shifter_data* pData;

    if (phPS == NULL)
        return;
    *phPS = NULL;

    pData = (pitch_shifter_data*)calloc(1, sizeof(pitch_shifter_data));
    if (pData == NULL)
        return; /* Allokationsfehler: Handle bleibt NULL */

    /* Zustands-Sperre initialisieren (calloc garantiert nicht formal den
       "clear"-Zustand eines atomic_flag). */
#if defined(PITCH_SHIFTER_HAVE_ATOMICS)
    atomic_flag_clear(&pData->stateLock);
#endif

    /* Default user parameters */
    pData->new_nChannels = pData->nChannels = 1;
    pData->pending_nChannels = pData->active_nChannels = 1;
    pData->factorTarget = 1.0f;
    pData->factorSmoothed = 1.0f;
    pData->factorResetReq = 0;
    pData->factorResetVal = 1.0f;
    pData->smoothingTauMs = PITCH_SHIFTER_DEFAULT_SMOOTHING_MS;
    pData->binAxisInterp = 1;
    pData->phaseLock = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    pData->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    pData->outputTrimDb = 0.0f;
    pData->osamp_option = PITCH_SHIFTER_OSAMP_4;
    pData->fftsize_option = PITCH_SHIFTER_FFTSIZE_4096;
    pData->active_fftOption = (int)PITCH_SHIFTER_FFTSIZE_4096;
    pData->active_osampOption = (int)PITCH_SHIFTER_OSAMP_4;

    /* internals */
    pData->hSmb = NULL;
    pData->hSmbPending = NULL;
    pData->hSmbReap = NULL;
    pData->swapState = PITCH_SHIFTER_SWAP_NONE;
    pData->fadeGain = 1.0f;

    pData->progressBar0_1 = 0.0f;
    pData->progressBarText = (char*)malloc1d(PROGRESSBARTEXT_CHAR_LENGTH*sizeof(char));
    pData->sampleRate = 0.0f;
    pData->fftFrameSize = 4096; /* Not important to get right, overwritten upon init */
    pData->stepsize = 1024;     /* same here */
    pData->pending_fftFrameSize = 4096;
    pData->pending_stepsize = 1024;
    pData->pending_fftOption = (int)PITCH_SHIFTER_FFTSIZE_4096;
    pData->pending_osampOption = (int)PITCH_SHIFTER_OSAMP_4;

    /* flags */
    pData->procStatus = PROC_STATUS_NOT_ONGOING;
    pData->codecStatus = CODEC_STATUS_NOT_INITIALISED;
    /* Erst-Init wird nicht hier angefordert, sondern durch `pitch_shifter_init`
       (aus `prepareToPlay`) bzw. durch Parameter-/Option-Setter. So baut der
       Timer vor dem ersten `prepareToPlay` keine unnoetige Engine. */
    pData->reinitRequested = 0;

    /* set FIFO buffers */
    pData->sampleRate = 48000.0f;
    pData->firstInit = 1;
    pData->FIFO_idx = 0;
    pData->inFIFO = (float**)calloc2d(MAX_NUM_CHANNELS, PITCH_SHIFTER_FRAME_SIZE, sizeof(float));
    pData->outFIFO = (float**)calloc2d(MAX_NUM_CHANNELS, PITCH_SHIFTER_FRAME_SIZE, sizeof(float));

    if (pData->progressBarText == NULL || pData->inFIFO == NULL || pData->outFIFO == NULL) {
        /* Allokationsfehler: alles sauber zurueckrollen, Handle bleibt NULL. */
        free(pData->progressBarText);
        free(pData->inFIFO);
        free(pData->outFIFO);
        free(pData);
        return;
    }
    pitch_shifter_copyText(pData->progressBarText, "");

    *phPS = (void*)pData;
}

void pitch_shifter_destroy
(
    void ** const phPS
)
{
    pitch_shifter_data* pData;
    void* h1;
    void* h2;
    void* h3;

    if (phPS == NULL || *phPS == NULL)
        return; /* Schutz gegen doppeltes destroy / bereits freigegeben */

    pData = (pitch_shifter_data*)(*phPS);

    /* Host-Vertrag: `releaseResources()` ist bereits gelaufen, es startet kein
       neuer `process`-Aufruf. Das Lock stellt zusaetzlich sicher, dass ein
       gerade laufender Audio-Block beendet ist (Audio blockiert nie, sondern
       nutzt try_lock). */
    pitch_shifter_lock(pData);

    h1 = pData->hSmb;
    h2 = pData->hSmbPending;
    h3 = pData->hSmbReap;
    pData->hSmb = NULL;
    pData->hSmbPending = NULL;
    pData->hSmbReap = NULL;

    if (h1 != NULL)
        sparta_pitchShift_destroy(&h1);
    if (h2 != NULL)
        sparta_pitchShift_destroy(&h2);
    if (h3 != NULL)
        sparta_pitchShift_destroy(&h3);

    free(pData->inFIFO);
    free(pData->outFIFO);
    free(pData->progressBarText);
    free(pData);

    /* Bewusst kein `pitch_shifter_unlock()`: das Lock liegt in `pData` und
       wird mit diesem freigegeben. Kein anderer Thread greift nach diesem
       Punkt mehr darauf zu (Host-Vertrag). */
    *phPS = NULL;
}

void pitch_shifter_init
(
    void * const hPS,
    int          sampleRate
)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);

    if (pData == NULL)
        return;

    if (pData->sampleRate != (float)sampleRate || pData->firstInit) {
        pData->sampleRate = (float)sampleRate;
        pData->firstInit = 0;
        /* Re-Init nur anfordern; die Arbeit macht der Nicht-Audio-Pfad. */
        pData->reinitRequested = 1;
    }
}

int pitch_shifter_initCodec
(
    void* const hPS
)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    void* newHandle = NULL;
    void* deadPending = NULL;
    int nChannels, fftSize, osamp, firstEngine;

    if (pData == NULL)
        return 0;

    /* Ausgemusterte Engine freigeben (Nicht-Audio-Pfad). */
    pitch_shifter_reapRetired(pData);

    if (!pData->reinitRequested)
        return 0; /* keine Re-Init angefordert */

    /* Angefragte Konfiguration einlesen (atomar). */
    nChannels = (int)pData->new_nChannels;
    fftSize = pitch_shifter_fftSizeFromOption((PITCH_SHIFTER_FFTSIZE_OPTIONS)pData->fftsize_option);
    osamp = pitch_shifter_osampFromOption((PITCH_SHIFTER_OSAMP_OPTIONS)pData->osamp_option);

    /* Neue Engine AUSSERHALB des Locks bauen: die Allocation darf den
       Audio-Thread nicht blockieren. */
    sparta_pitchShift_create(&newHandle, nChannels, fftSize, osamp, pData->sampleRate);
    if (newHandle == NULL) {
        /* Allokationsfehler: auf den vorherigen Zustand zurueckfallen und die
           angefragten Optionen auf die aktiven zuruecksetzen, damit Latenz und
           Status konsistent bleiben. */
        pitch_shifter_lock(pData);
        pData->fftsize_option = (PITCH_SHIFTER_FFTSIZE_OPTIONS)pData->active_fftOption;
        pData->osamp_option = (PITCH_SHIFTER_OSAMP_OPTIONS)pData->active_osampOption;
        pData->new_nChannels = pData->active_nChannels;
        pData->reinitRequested = 0;
        if (pData->hSmb == NULL)
            pData->codecStatus = CODEC_STATUS_NOT_INITIALISED;
        pitch_shifter_unlock(pData);
        return 0;
    }

    /* Parameter auf die neue Engine anwenden (privater Handle, kein Lock). */
    pitch_shifter_configureEngine(pData, newHandle);
    sparta_pitchShift_resetFactor(newHandle, (float)pData->factorTarget);

    /* Kurze kritische Sektion: Handle veroeffentlichen / Uebergang starten. */
    pitch_shifter_lock(pData);

    firstEngine = (pData->hSmb == NULL);

    pData->progressBar0_1 = 0.0f;
    pitch_shifter_copyText(pData->progressBarText, "Initialising pitch shifter");

    if (firstEngine) {
        /* Erste Engine: direkt aktivieren (kein Crossfade noetig). */
        pData->hSmb = newHandle;
        pData->nChannels = nChannels;
        pData->fftFrameSize = fftSize;
        pData->stepsize = fftSize / osamp;
        pData->active_nChannels = nChannels;
        pData->active_fftOption = (int)pData->fftsize_option;
        pData->active_osampOption = (int)pData->osamp_option;
        pData->swapState = PITCH_SHIFTER_SWAP_NONE;
        pData->fadeGain = 1.0f;
        pData->codecStatus = CODEC_STATUS_INITIALISED;
    }
    else {
        /* Laufende Re-Init: alte Engine bleibt aktiv, die neue wird "pending".
           Eine evtl. noch nicht umgeschaltete Vorgaenger-Engine wird verworfen
           und nach dem Freigeben des Locks zerstoert. */
        if (pData->hSmbPending != NULL)
            deadPending = pData->hSmbPending;
        pData->hSmbPending = newHandle;
        pData->pending_nChannels = nChannels;
        pData->pending_fftFrameSize = fftSize;
        pData->pending_stepsize = fftSize / osamp;
        pData->pending_fftOption = (int)pData->fftsize_option;
        pData->pending_osampOption = (int)pData->osamp_option;
        /* Fade-out der aktiven Engine starten, danach Umschalten + Fade-in.
           Laeuft bereits ein Fade-out, wird der Gain NICHT auf 1 zurueck-
           gesetzt (das waere ein Sprung/Klick); der Fade laeuft von seinem
           aktuellen Wert weiter. */
        if (pData->swapState != PITCH_SHIFTER_SWAP_FADE_OUT) {
            pData->swapState = PITCH_SHIFTER_SWAP_FADE_OUT;
            pData->fadeGain = 1.0f;
        }
    }

    pData->progressBar0_1 = 1.0f;
    pitch_shifter_copyText(pData->progressBarText, "Done!");
    pData->reinitRequested = 0;

    pitch_shifter_unlock(pData);

    if (deadPending != NULL)
        sparta_pitchShift_destroy(&deadPending);

    return 1;
}

void pitch_shifter_process
(
    void        *  const hPS,
    const float *const * inputs,
    float* const*  const outputs,
    int                  nInputs,
    int                  nOutputs,
    int                  nSamples
)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    int s, ch, nChannels;

    if (pData == NULL) {
        for (ch = 0; ch < nOutputs; ch++)
            if (outputs[ch] != NULL)
                memset(outputs[ch], 0, (size_t)nSamples*sizeof(float));
        return;
    }

    /* FIFOs und `nChannels` werden ausschliesslich im Audio-Thread beschrieben;
       ein evtl. Handle-Swap (`performSwap`) laeuft ebenfalls im Audio-Thread.
       Daher wird die Synchronisation nur um die eigentliche Frame-Verarbeitung
       benoetigt — nicht ueber den gesamten Block. So bleibt die kritische
       Sektion kurz und der Message-Thread (Init/Reap) wird nicht durch lange
       Host-Bloecke blockiert. */
    nChannels = (int)pData->nChannels;
    pData->procStatus = PROC_STATUS_ONGOING;

    /* Loop over all samples */
    for (s = 0; s < nSamples; s++) {
        /* Load input signals into inFIFO buffer */
        for (ch = 0; ch < SAF_MIN(nInputs, nChannels); ch++)
            pData->inFIFO[ch][pData->FIFO_idx] = inputs[ch][s];
        for (; ch < nChannels; ch++) /* Zero any channels that were not given */
            pData->inFIFO[ch][pData->FIFO_idx] = 0.0f;

        /* Pull output signals from outFIFO buffer */
        for (ch = 0; ch < SAF_MIN(nOutputs, nChannels); ch++)
            outputs[ch][s] = pData->outFIFO[ch][pData->FIFO_idx];
        for (; ch < nOutputs; ch++) /* Zero any extra channels */
            outputs[ch][s] = 0.0f;

        /* Increment buffer index (zyklisch, waechst nie unbeschraenkt) */
        pData->FIFO_idx++;

        /* Process frame if inFIFO is full */
        if (pData->FIFO_idx >= PITCH_SHIFTER_FRAME_SIZE) {
            pData->FIFO_idx = 0;

            /* Audio-Pfad: niemals blockieren. Ist die Sperre belegt (kurzer
               Handle-Tausch im Non-Audio-Pfad), wird dieser Frame mit Stille
               uebersprungen. */
            if (!pitch_shifter_trylock(pData)) {
                memset(FLATTEN2D(pData->outFIFO), 0,
                       MAX_NUM_CHANNELS*PITCH_SHIFTER_FRAME_SIZE*sizeof(float));
                continue;
            }

            if (pData->hSmb != NULL) {
                /* Anzahl der Kanaele, fuer die die aktive Engine gerade
                   konfiguriert ist (kann sich durch einen Swap in diesem Frame
                   aendern). */
                const int engCh = nChannels;

                /* Ausstehender Faktor-Snap (Note-On): jetzt, unter der Sperre,
                   sprungfrei auf die Engine setzen (keine Glide). */
                if ((int)pData->factorResetReq) {
                    sparta_pitchShift_resetFactor(pData->hSmb,
                                                  (float)pData->factorResetVal);
                    pData->factorResetReq = 0;
                }

                /* load input */
                for (ch = 0; ch < engCh; ch++)
                    memcpy(pData->inputFrame[ch], pData->inFIFO[ch],
                           PITCH_SHIFTER_FRAME_SIZE*sizeof(float));

                /* Apply pitch shifting; nur der Zielwert geht hinein, die Engine
                   glaettet intern pro Analyse-Frame */
                sparta_pitchShift_apply(pData->hSmb, (float)pData->factorTarget,
                                        PITCH_SHIFTER_FRAME_SIZE,
                                        (float*)pData->inputFrame,
                                        (float*)pData->outputFrame);

                /* Ist-Wert fuer die GUI mitschreiben (atomarer Store) */
                pData->factorSmoothed = sparta_pitchShift_getSmoothedFactor(pData->hSmb);

                /* Re-Init-Crossfade (Fade-out -> Swap -> Fade-in). */
                pitch_shifter_applyFade(pData);

                /* Copy to output (nChannels kann sich durch den Swap gerade
                   geaendert haben; daher erneut lesen) */
                nChannels = (int)pData->nChannels;
                /* Neu aktive Kanaele, die in diesem Frame nicht berechnet
                   wurden, mit Null belegen, damit keine Altdaten aus dem
                   vorherigen Frame durchschlagen. */
                for (ch = engCh; ch < nChannels && ch < MAX_NUM_CHANNELS; ch++)
                    memset(pData->outputFrame[ch], 0,
                           PITCH_SHIFTER_FRAME_SIZE*sizeof(float));
                for (ch = 0; ch < nChannels; ch++)
                    memcpy(pData->outFIFO[ch], pData->outputFrame[ch],
                           PITCH_SHIFTER_FRAME_SIZE*sizeof(float));
            }
            else {
                /* Noch keine Engine: stiller Frame. */
                memset(FLATTEN2D(pData->outFIFO), 0,
                       MAX_NUM_CHANNELS*PITCH_SHIFTER_FRAME_SIZE*sizeof(float));
            }

            pitch_shifter_unlock(pData);
        }
    }

    pData->procStatus = PROC_STATUS_NOT_ONGOING;
}

/* ========================================================================== */
/*                                Set Functions                               */
/* ========================================================================== */

void pitch_shifter_refreshParams(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;
    pData->reinitRequested = 1;
}

void pitch_shifter_setPitchShiftFactor(void* const hPS, float newValue)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    float f;
    if (pData == NULL)
        return;
    /* P5: Faktor auf den erweiterten Codec-Bereich 0.25..4.0 begrenzen.
       Der Wert wird nur als Zielwert gespeichert (kein Reset, keine Re-Init,
       RC-2); die Glättung/Mapping-Logik bleibt unveraendert. */
    f = newValue;
    if (!isfinite(f) || f <= 0.0f)
        f = 1.0f;
    if (f < PITCH_SHIFTER_MIN_SHIFT_FACTOR)
        f = PITCH_SHIFTER_MIN_SHIFT_FACTOR;
    if (f > PITCH_SHIFTER_MAX_SHIFT_FACTOR)
        f = PITCH_SHIFTER_MAX_SHIFT_FACTOR;
    pData->factorTarget = f;
}

void pitch_shifter_resetPitchShiftFactor(void* const hPS, float newValue)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    float f;

    if (pData == NULL)
        return;

    /* Wie setPitchShiftFactor begrenzen; zusaetzlich den Glaettungszustand der
       Engine sprungfrei setzen (Snap). */
    f = newValue;
    if (!isfinite(f) || f <= 0.0f)
        f = 1.0f;
    if (f < PITCH_SHIFTER_MIN_SHIFT_FACTOR)
        f = PITCH_SHIFTER_MIN_SHIFT_FACTOR;
    if (f > PITCH_SHIFTER_MAX_SHIFT_FACTOR)
        f = PITCH_SHIFTER_MAX_SHIFT_FACTOR;

    pData->factorTarget = f;

    /* Audio-Pfad: niemals blockieren. Ist die Sperre belegt, wird der Snap auf
       den naechsten Audio-Frame verschoben (siehe pitch_shifter_process). */
    if (pitch_shifter_trylock(pData)) {
        if (pData->hSmb != NULL)
            sparta_pitchShift_resetFactor(pData->hSmb, f);
        pData->factorResetReq = 0;
        pitch_shifter_unlock(pData);
    }
    else {
        pData->factorResetVal = f;
        pData->factorResetReq = 1;
    }
}

void pitch_shifter_setNumChannels(void* const hPS, int newValue)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;
    pData->new_nChannels = newValue;
    pData->reinitRequested = 1;
}

void pitch_shifter_setFFTSizeOption
(
    void* const hPS,
    PITCH_SHIFTER_FFTSIZE_OPTIONS newOption
)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;
    pData->fftsize_option = newOption;
    pData->reinitRequested = 1;
}

void pitch_shifter_setOSampOption
(
    void* const hPS,
    PITCH_SHIFTER_OSAMP_OPTIONS newOption
)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;
    pData->osamp_option = newOption;
    pData->reinitRequested = 1;
}

void pitch_shifter_setSmoothingTimeMs(void* const hPS, float ms)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    float clamped;

    if (pData == NULL)
        return;

    clamped = pitch_shifter_clampSmoothingMs(ms);
    pData->smoothingTauMs = clamped;

    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        sparta_pitchShift_setSmoothingTimeSec(pData->hSmb, (double)clamped * 0.001);
    if (pData->hSmbPending != NULL)
        sparta_pitchShift_setSmoothingTimeSec(pData->hSmbPending, (double)clamped * 0.001);
    pitch_shifter_unlock(pData);
}

void pitch_shifter_setBinAxisInterpolation(void* const hPS, int enable)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;

    pData->binAxisInterp = enable ? 1 : 0;

    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        sparta_pitchShift_setBinAxisInterpolation(pData->hSmb, (int)pData->binAxisInterp);
    if (pData->hSmbPending != NULL)
        sparta_pitchShift_setBinAxisInterpolation(pData->hSmbPending, (int)pData->binAxisInterp);
    pitch_shifter_unlock(pData);
}

void pitch_shifter_setFormantMode(void* const hPS, int mode)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;

    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    pData->formantMode = mode;

    /* Aktive und bereits gebaute (wartende) Engine sofort mitziehen; spaeter
       gebaute Engines erben den Spiegel ueber pitch_shifter_configureEngine(). */
    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        sparta_pitchShift_setFormantMode(pData->hSmb, (int)pData->formantMode);
    if (pData->hSmbPending != NULL)
        sparta_pitchShift_setFormantMode(pData->hSmbPending,
                                         (int)pData->formantMode);
    pitch_shifter_unlock(pData);
}

void pitch_shifter_setPhaseLockMode(void* const hPS, int mode)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;

    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    pData->phaseLock = mode;

    /* Aktive und bereits gebaute (wartende) Engine sofort mitziehen; spaeter
       gebaute Engines erben den Spiegel ueber pitch_shifter_configureEngine(). */
    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        sparta_pitchShift_setPhaseLockMode(pData->hSmb, (int)pData->phaseLock);
    if (pData->hSmbPending != NULL)
        sparta_pitchShift_setPhaseLockMode(pData->hSmbPending,
                                           (int)pData->phaseLock);
    pitch_shifter_unlock(pData);
}

void pitch_shifter_setOutputTrimDb(void* const hPS, float trimDb)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return;

    pData->outputTrimDb = trimDb;

    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        sparta_pitchShift_setOutputTrimDb(pData->hSmb, trimDb);
    if (pData->hSmbPending != NULL)
        sparta_pitchShift_setOutputTrimDb(pData->hSmbPending, trimDb);
    pitch_shifter_unlock(pData);
}


/* ========================================================================== */
/*                                Get Functions                               */
/* ========================================================================== */

int pitch_shifter_getFrameSize(void)
{
    return PITCH_SHIFTER_FRAME_SIZE;
}

CODEC_STATUS pitch_shifter_getCodecStatus(void* const hBin)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hBin);
    if (pData == NULL)
        return CODEC_STATUS_NOT_INITIALISED;
    return pData->codecStatus;
}

int pitch_shifter_needsInit(void* const hBin)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hBin);
    if (pData == NULL)
        return 0;
    return (int)pData->reinitRequested;
}

float pitch_shifter_getProgressBar0_1(void* const hBin)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hBin);
    if (pData == NULL)
        return 1.0f;
    return pData->progressBar0_1;
}

void pitch_shifter_getProgressBarText(void* const hBin, char* text)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hBin);

    if (text == NULL)
        return;
    if (pData == NULL || pData->progressBarText == NULL) {
        text[0] = '\0';
        return;
    }

    /* Progress-Text nur unter Sperre kopieren (kein strcpy/printf im Audio-Pfad;
       dieser Getter wird vom GUI-Thread aufgerufen). */
    pitch_shifter_lock(pData);
    memcpy(text, pData->progressBarText, PROGRESSBARTEXT_CHAR_LENGTH*sizeof(char));
    pitch_shifter_unlock(pData);
}

float pitch_shifter_getPitchShiftFactor(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return 1.0f;
    return (float)pData->factorTarget;
}

float pitch_shifter_getSmoothedPitchShiftFactor(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return 1.0f;
    return (float)pData->factorSmoothed;
}

PITCH_SHIFTER_FFTSIZE_OPTIONS pitch_shifter_getFFTSizeOption(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return PITCH_SHIFTER_FFTSIZE_4096;
    return (PITCH_SHIFTER_FFTSIZE_OPTIONS)pData->fftsize_option;
}

PITCH_SHIFTER_OSAMP_OPTIONS pitch_shifter_getOSampOption(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return PITCH_SHIFTER_OSAMP_4;
    return (PITCH_SHIFTER_OSAMP_OPTIONS)pData->osamp_option;
}

int pitch_shifter_getNCHrequired(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    if (pData == NULL)
        return 1;
    return (int)pData->new_nChannels;
}

int pitch_shifter_getProcessingDelay(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    int fftSize;

    if (pData == NULL)
        return 0;

    /* Latenz aus den ANGEFRAGTEN Optionen berechnen (nicht aus der evtl. noch
       aktiven Engine), damit die gemeldete Latenz nach einem FFT-/Osamp-
       Optionswechsel bereits korrekt ist (RC-6). */
    fftSize = pitch_shifter_fftSizeFromOption((PITCH_SHIFTER_FFTSIZE_OPTIONS)pData->fftsize_option);

    /* Gemeldete Latenz ausschliesslich ueber die zentrale Quelle
       (pl_latency_samples = PL_LATENCY_FRAME + FFT, osamp- und
       kanalunabhaengig). Keine zweite Formel hier. */
    return pl_latency_samples(fftSize);
}

int pitch_shifter_getActiveFFTSize(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    int fft = 0;

    if (pData == NULL)
        return 0;

    /* Lesen unter Lock: der Audio-Thread schreibt fftFrameSize beim Swap
       (performSwap) ebenfalls unter Lock. Nicht-Audio-Pfad -> blockierend. */
    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        fft = pData->fftFrameSize;
    pitch_shifter_unlock(pData);

    return fft;
}

int pitch_shifter_getActiveNChannels(void* const hPS)
{
    pitch_shifter_data *pData = (pitch_shifter_data*)(hPS);
    int nCh = 0;

    if (pData == NULL)
        return 0;

    /* Lesen unter Lock: der Audio-Thread schreibt active_nChannels beim Swap
       (performSwap) ebenfalls unter Lock. Nicht-Audio-Pfad -> blockierend. */
    pitch_shifter_lock(pData);
    if (pData->hSmb != NULL)
        nCh = pData->active_nChannels;
    pitch_shifter_unlock(pData);

    return nCh;
}
