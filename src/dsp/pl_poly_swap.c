/*
 * PitchLab - Poly-Swap (Teil A: FFT-/Oversampling-Anbindung der Poly-Engine)
 *
 * Zwei PL_PolyEngine-Instanzen mit atomarem Handle-Tausch und Crossfade.
 * Siehe pl_poly_swap.h fuer das Thread-Modell.
 *
 * Speicher/Threads:
 *  - `prepare`/`reconfigure`/`collect_garbage` laufen im Message-Thread und
 *    duerfen allokieren/freigeben.
 *  - `process` laeuft im Audio-Thread: KEINE Allokation, KEIN Lock.
 *    Der einzige nennenswerte Zusatzaufwand ist das Mitscheiben der
 *    Eingangs-Historie (fuer das Vorwaerts-Priming der neuen Instanz).
 */

#include "pl_poly_swap.h"
#include "pl_beatbox_sep.h"   /* Paket H: Modellanzahl fuer Beatbox-Modus */
#include "pl_mix.h"           /* WP-92: Choir-Tone-Grenzen (dB) */
#include "pl_latency.h"
#include "pl_lpc.h"               /* WP-62-Rest: PL_LPC_ORDER */
#include "pl_multires.h"          /* Paket F.1c: Short-FFT / Split-Hz Defaults */
#include "sparta_pitch_shift.h"   /* WP-45: Phase-Lock-Default */

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"        /* langlebige NN-Diagnose im Swap */
#else
#include "pl_formant_weights.h"   /* nur PL_FNN_MODEL_COUNT */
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
    _Atomic int    maxVoices;
    _Atomic int    mixMode;
    _Atomic float  dryWet;
    _Atomic float  spread;
    _Atomic int    refMode;
    _Atomic float  pitchSnapPct;  /* WP-118: 0..100 %, default 100.0f */
    _Atomic float  pitchPullSec;  /* WP-118: 0..4 s,   default 0.0f   */
    _Atomic float  a4;
    _Atomic int    fixedReferenceNote;
    _Atomic float  glideMs;
    /* WP-92: Choir Tone (dB) und Portamento-Modus. */
    _Atomic float  choirBassDb;
    _Atomic float  choirAirDb;
    _Atomic int    portamentoMode;
    _Atomic int    phaseLock;   /* WP-45/E.3-Modus: 0=Aus, 1=Phase-Lock, 2=Gebiet */
    _Atomic int    formantMode; /* WP-60: 0=Ignore, 1=Preserve, 2=Remove */
    _Atomic int    formantModel; /* Paket H: 0=Nativ, >=1=NN-Modell     */
    _Atomic double formantShift; /* WP-62: 1.0=Erhalt, 0.0=wandert mit */
    _Atomic double formantMix;   /* WP-70a: Praegestaerke 0..1          */
    _Atomic int    lpcOrder;     /* WP-62-Rest: LPC-Ordnung 4..64       */
    /* WP-82/WP-99c: Voice-Humanizing-Spiegel fuer die aktive Engine und jeden
     * Reconfigure-Build. */
    _Atomic float  humAmount;
    _Atomic float  humTimingMs;
    _Atomic float  humDetuneCents;
    _Atomic float  humScoop;
    _Atomic float  humDynamics;
    _Atomic float  humFormantSpreadPct;
    _Atomic float  humRetriggerMs;
    /* WP-110b: Voice Character laeuft ueber den Humanizer-Spiegel. */
    _Atomic float  humVoiceCharPct;
    _Atomic float  pitchOffsetSemis;
    /* Paket M: MIDI-Expressivitaet (atomare Spiegel fuer aktive & neue Engines) */
    _Atomic float  velocityDepth;
    _Atomic float  modDepthCents;
    _Atomic int    aftertouchMode;
    _Atomic float  modWheel;
    _Atomic float  channelPressure;
    /* WP-114: per-voice ADSR mirror + per-call Dry override. */
    _Atomic float  envAttackMs;
    _Atomic float  envDecayMs;
    _Atomic float  envSustainPct;
    _Atomic float  envReleaseMs;
    _Atomic int    harmonyEnvEnabled;
    const float*   dryOverride;
    int            dryOverrideLen;
    /* WP-46 Schritt 2/3: Gate-Wunsch und wirksame Stimmen-Obergrenze als
     * Spiegel, damit jede neu gebaute Engine sie erbt. */
    _Atomic int    gateOverride;
    _Atomic int    voiceCeiling;
    /* WP-46 Schritt 5: externer Faktor-Override je Stimme (Spiegel fuer die
     * aktive Engine und fuer jeden Reconfigure-Build). Default: ungueltig. */
    _Atomic int    ovrValid[PL_MAX_VOICES];
    _Atomic float  ovrFactor[PL_MAX_VOICES];
    /* WP-81d: Chor-Panning-Spiegel fuer Scale / MIDI Chord. */
    _Atomic int    harmonyPanActive;
    _Atomic float  harmonyPan[PL_MAX_VOICES];
    /* WP-100: Unison-Spiegel und Clone-Kennung je Stimme (nur fuer die
     * Notenwiederherstellung beim Reconfigure-Neuaufbau). */
    _Atomic int    unisonMode;
    _Atomic int    unisonMonoMode;
    _Atomic int    voiceIsClone[PL_MAX_VOICES];
    _Atomic float  detF0;   /* vom Audio-Thread geschrieben, beim Build gelesen */
    _Atomic int    detVoiced;

    /* Audio-Thread besitzt diese Zeiger.
     * WP-32b: `active` ist ein atomarer Zeiger (Release-Store im Audio-Thread,
     * Acquire-Load ueberall), damit die Veroeffentlichung beim Swap kein
     * struktureller data race gegen die Control-Thread-Setter/Diagnose ist.
     * Lebensdauer/GC bleiben unveraendert (fading/priming sind audio-thread-
     * eigen; das Freigeben macht weiterhin collect_garbage). */
    _Atomic(PL_PolyEngine*) active;
    PL_PolyEngine* fading;
    int    fadePos;
    int    fadeLen;
    int    fadeSamples;

    /* Budgetiertes Catch-Up-Priming (Audio-Thread, 2x Block Budget): die neue
     * Engine holt bis exakt zum Stand VOR dem aktuellen Block auf (Rueckstand
     * 0 Samples), erst dann Aktivierung + Crossfade. */
    PL_PolyEngine* priming;
    int    primeNeed;       /* Gesamtbedarf des laufenden Primings */
    _Atomic int primeRemaining;  /* noch zu primerende Samples */
    int    primeFed;        /* bereits geprimte Samples */
    long long primeCursorAbs; /* naechster zu primerender absoluter Index */
    int    primingFft;      /* FFT der Engine im Priming (fuer Aktivierung) */
    int    primingOsamp;    /* Oversampling der Engine im Priming */
    int    primingMotor;    /* WP-48b: Motor der Engine im Priming */
    long long histAbs;      /* Anzahl je in die Historie geschriebener Samples */
    _Atomic int lastPrimeChunk;  /* Samples im letzten process()-Call */

    /* Message -> Audio: neue Instanz.  Audio -> Message: ausgemusterte Instanz
     * in einem lock-freien SPSC-Ring (Audio schreibt head, Service tail). */
    _Atomic(PL_PolyEngine*) pending;
    _Atomic(PL_PolyEngine*) retiredRing[PL_SWAP_RETIRED_CAP];
    _Atomic uint32_t retiredHead;
    _Atomic uint32_t retiredTail;
    _Atomic int fadingFlag;

    /* Gemeldete/aktivierte Konfiguration: wird AUSSCHLIESSLICH bei der
     * Aktivierung (Swap im Audio-Thread) fortgeschrieben, nie beim Build.
     * pendingFft/pendingOsamp werden vom Service beim Build gesetzt und beim
     * Aktivieren uebernommen. */
    _Atomic int activeFft;
    _Atomic int activeOsamp;
    _Atomic int pendingFft;
    _Atomic int pendingOsamp;
    /* WP-48b: waehlbarer Motor (0=Vocoder, 1=PSOLA, 2=PSYNC). Der Motorwechsel
     * ist ein Reconfigure-Wunsch; die Latenz folgt der AKTIVEN Engine. */
    _Atomic int activeMotor;
    _Atomic int pendingMotor;
    _Atomic int desiredMotor;
    /* Dritter Motor: Fensterobergrenze (ms). Aenderung ist ebenfalls ein
     * Reconfigure-Wunsch, weil sie FFT-Groesse und Latenz festlegt. */
    _Atomic int psyncWindowMs;
    /* WP-96 Teil A: Detector Sync (Ziel-Latenz-Lookahead). Latenzaenderung,
     * daher Reconfigure-Wunsch. */
    _Atomic float detectorSyncMs;
    /* WP-96b: Modus, Auto-Ziel und Freigabe fuer den aktiven Modus. */
    _Atomic int   detectorSyncMode;
    _Atomic float detectorSyncAutoMs;
    _Atomic int   syncActiveForMode;
    /* WP-96 Teil B: live-atomare Spiegel (kein Rebuild, keine Latenz). */
    _Atomic float wetAttackSwellMs;
    _Atomic int   detectorDriven;
    /* Paket F.1c: Multi-Res Short-FFT-Wahl (Reconfigure bei aktivem
     * Multi-Res-Motor) & Live-Split-Hz (ohne Rebuild). */
    _Atomic int   multiResShortFft;
    _Atomic float multiResSplitHz;
    /* Paket G: Beatbox Bypass (0 = Aus, 1 = An). Aenderung triggert Rebuild. */
    _Atomic int   beatboxBypass;
    _Atomic int   activeBeatboxBypass;
    _Atomic int   pendingBeatboxBypass;
    int           primingBeatboxBypass;
    /* WP-111: optionaler LPC-Lookahead (Latenzaenderung -> Rebuild). */
    _Atomic int   formantLookahead;
    _Atomic int   activeFormantLookahead;

    /* Wunsch-Zustand (thread-sicher) vs. gebauter Zustand (Message-Thread).
     * desiredSeq waechst monoton; pending == (desiredSeq != builtSeq).
     * reconfigure() schreibt ausschliesslich diese Felder; der Service baut,
     * bis Soll == Ist. Der Vergleich ist reine Gleichheit (kein Ueberlauf-
     * Problem), damit "pending" nie dauerhaft haengen bleibt. */
    _Atomic int      desiredFft;
    _Atomic int      desiredOsamp;
    _Atomic unsigned desiredSeq;
    _Atomic unsigned builtSeq;

    /* Test-/Diagnose (nur Message-Thread). */
    int      testFailBuilds;   /* >0: naechste Builds zwangsweise fehlschlagen */
    unsigned buildCount;       /* Anzahl tatsaechlich gestarteter Builds */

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

    /* Seqlock-Diagnose (Audio schreibt, UI/Diagnose liest ohne active-Zugriff). */
    PL_PolySwapDiag diag;

    /* Formant-NN-Diagnose: lebt im langlebigen PL_PolySwap, unabhaengig von
     * Engine-Swaps/prepare(); nur UI-/Diagnose-Threads beruehren sie. */
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    PL_FormantNN diagNn;
    int          diagNnInit;
    int          diagNnModel;
    long long    diagNnTime;
    float        diagNnBlend;
#endif
    _Atomic int    diagBusy;
};

/* ------------------------------------------------------------------------- */
/*                              Helfer                                       */
/* ------------------------------------------------------------------------- */

static int clamp_fft(int fft)
{
    if (fft < 512)   return 512;
    if (fft > 16384) return 16384;
    return fft;
}

static int clamp_osamp(int os)
{
    if (os < 2)  return 2;
    if (os > 32) return 32;
    return os;
}

static void poly_swap_diag_publish(PL_PolySwap* s);
static void poly_swap_diag_get_humanize(const PL_PolySwap* s,
                                        float* outCents8,
                                        float* outDelayMs8,
                                        float* outFormantPct,
                                        float* outGain);

/* Atomare Spiegel-Setter mit Change-Erkennung: nur bei echter Aenderung wird
 * paramGen erhoeht (Steady-State bleibt 1 atomarer Load). */
static int param_store_i(PL_PolySwap* s, _Atomic int* p, int v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

static int param_store_f(PL_PolySwap* s, _Atomic float* p, float v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

static int param_store_d(PL_PolySwap* s, _Atomic double* p, double v)
{
    (void)s;
    if (atomic_load_explicit(p, memory_order_relaxed) == v)
        return 0;
    atomic_store_explicit(p, v, memory_order_relaxed);
    return 1;
}

static void param_commit(PL_PolySwap* s, int changed)
{
    if (changed)
        atomic_fetch_add_explicit(&s->paramGen, 1u, memory_order_release);
}

/* Alle gespiegelten Parameter auf eine Engine anwenden. Detected-f0 wird
 * bewusst NICHT hier angewandt (eigener Trigger in set_detected_f0_ex bzw.
 * beim Build), damit Parameterwechsel die Detektor-Zaehler nicht beruehren. */
static void apply_params(PL_PolySwap* s, PL_PolyEngine* e)
{
    if (e == NULL)
        return;
    pl_poly_engine_set_max_voices(e, PL_POLY_LOAD_RLX(&s->maxVoices));
    pl_poly_engine_set_mix_mode(e, PL_POLY_LOAD_RLX(&s->mixMode));
    pl_poly_engine_set_dry_wet(e, PL_POLY_LOAD_RLX(&s->dryWet));
    pl_poly_engine_set_spread(e, PL_POLY_LOAD_RLX(&s->spread));
    pl_poly_engine_set_reference(e, PL_POLY_LOAD_RLX(&s->refMode));
    pl_poly_engine_set_pitch_snap(e, PL_POLY_LOAD_RLX(&s->pitchSnapPct));
    pl_poly_engine_set_pitch_pull(e, PL_POLY_LOAD_RLX(&s->pitchPullSec));
    pl_poly_engine_set_a4(e, PL_POLY_LOAD_RLX(&s->a4));
    pl_poly_engine_set_fixed_reference_note(e, PL_POLY_LOAD_RLX(&s->fixedReferenceNote));
    pl_poly_engine_set_glide_ms(e, PL_POLY_LOAD_RLX(&s->glideMs));
    /* WP-92: Choir Tone und Portamento an jede neu gebaute Engine vererben. */
    pl_poly_engine_set_choir_bass_db(e, PL_POLY_LOAD_RLX(&s->choirBassDb));
    pl_poly_engine_set_choir_air_db(e, PL_POLY_LOAD_RLX(&s->choirAirDb));
    /* WP-96 Teil B: live-atomare Spiegel erben (kein Rebuild). */
    pl_poly_engine_set_wet_attack_swell_ms(
        e, PL_POLY_LOAD_RLX(&s->wetAttackSwellMs));
    pl_poly_engine_set_detector_driven(
        e, PL_POLY_LOAD_RLX(&s->detectorDriven));
    pl_poly_engine_set_portamento_mode(e,
                                       PL_POLY_LOAD_RLX(&s->portamentoMode));
    /* WP-45: frisch gebaute Engine erbt den Phase-Lock-Modus. */
    pl_poly_engine_set_phase_lock_mode(e, PL_POLY_LOAD_RLX(&s->phaseLock));
    /* WP-60: Formant-Betriebsart ebenfalls vererben. */
    pl_poly_engine_set_formant_mode(e, PL_POLY_LOAD_RLX(&s->formantMode));
    /* Paket H: gewaehltes Formant-Modell vererben. */
    pl_poly_engine_set_formant_model(e, PL_POLY_LOAD_RLX(&s->formantModel));
    /* WP-62: Formant-Shift-Ratio ebenfalls vererben. */
    pl_poly_engine_set_formant_shift(e, PL_POLY_LOAD_RLX(&s->formantShift));
    /* WP-70a: Praegestaerke ebenfalls vererben. */
    pl_poly_engine_set_formant_mix(e, PL_POLY_LOAD_RLX(&s->formantMix));
    /* WP-82/WP-99c/WP-110b: Humanizing-Einstellungen vererben. */
    {
        PL_HumanizeParams hp;
        hp.amount      = PL_POLY_LOAD_RLX(&s->humAmount);
        hp.timingMs    = PL_POLY_LOAD_RLX(&s->humTimingMs);
        hp.detuneCents = PL_POLY_LOAD_RLX(&s->humDetuneCents);
        hp.scoop       = PL_POLY_LOAD_RLX(&s->humScoop);
        hp.dynamics    = PL_POLY_LOAD_RLX(&s->humDynamics);
        hp.formantSpreadPct =
            PL_POLY_LOAD_RLX(&s->humFormantSpreadPct);
        hp.retriggerMs = PL_POLY_LOAD_RLX(&s->humRetriggerMs);
        hp.voiceCharacterPct =
            PL_POLY_LOAD_RLX(&s->humVoiceCharPct);
        pl_poly_engine_set_humanize(e, &hp);
    }
    /* WP-62-Rest: LPC-Ordnung ebenfalls vererben. */
    pl_poly_engine_set_lpc_order(e, PL_POLY_LOAD_RLX(&s->lpcOrder));
    pl_poly_engine_set_pitch_offset_semitones(e, PL_POLY_LOAD_RLX(&s->pitchOffsetSemis));
    pl_poly_engine_set_velocity_depth(e, PL_POLY_LOAD_RLX(&s->velocityDepth));
    pl_poly_engine_set_mod_depth_cents(e, PL_POLY_LOAD_RLX(&s->modDepthCents));
    pl_poly_engine_set_aftertouch_mode(e, PL_POLY_LOAD_RLX(&s->aftertouchMode));
    pl_poly_engine_set_mod_wheel(e, PL_POLY_LOAD_RLX(&s->modWheel));
    pl_poly_engine_set_channel_pressure(e, PL_POLY_LOAD_RLX(&s->channelPressure));
    pl_poly_engine_set_env_adsr(e,
        PL_POLY_LOAD_RLX(&s->envAttackMs),
        PL_POLY_LOAD_RLX(&s->envDecayMs),
        PL_POLY_LOAD_RLX(&s->envSustainPct),
        PL_POLY_LOAD_RLX(&s->envReleaseMs));
    pl_poly_engine_set_harmony_env_enabled(
        e, PL_POLY_LOAD_RLX(&s->harmonyEnvEnabled));
    /* WP-46 Schritt 2/3: Gate-Wunsch und Stimmen-Obergrenze vererben. */
    pl_poly_engine_set_gate_override(e, PL_POLY_LOAD_RLX(&s->gateOverride));
    pl_poly_engine_set_voice_ceiling(e, PL_POLY_LOAD_RLX(&s->voiceCeiling));
    /* WP-46 Schritt 5: externe Faktor-Overrides erben (REFERENCE). */
    {
        int v;
        for (v = 0; v < PL_MAX_VOICES; v++)
            pl_poly_engine_set_voice_factor_override(e, v,
                PL_POLY_LOAD_RLX(&s->ovrFactor[v]),
                PL_POLY_LOAD_RLX(&s->ovrValid[v]));
    }
    /* WP-81d: Chor-Panning erben (Scale / MIDI Chord). */
    {
        int v;
        float pans[PL_MAX_VOICES];
        for (v = 0; v < PL_MAX_VOICES; ++v)
            pans[v] = PL_POLY_LOAD_RLX(&s->harmonyPan[v]);
        if (PL_POLY_LOAD_RLX(&s->harmonyPanActive) != 0)
            pl_poly_engine_set_harmony_pans(e, PL_MAX_VOICES, pans);
        else
            pl_poly_engine_clear_harmony_pans(e);
    }
    /* WP-100: Unison-Betriebsart an jede neu gebaute Engine vererben. */
    pl_poly_engine_set_unison_mode(e, PL_POLY_LOAD_RLX(&s->unisonMode),
                                   PL_POLY_LOAD_RLX(&s->unisonMonoMode));
    pl_poly_engine_set_multires_split_hz(e,
        PL_POLY_LOAD_RLX(&s->multiResSplitHz));
}

/* Parameter-Sync im Audio-Thread: wendet die Spiegel nur an, wenn sich seit
 * dem letzten Sync die Generation geaendert hat (oder force gesetzt ist). */
static void swap_sync_params(PL_PolySwap* s, PL_PolyEngine* e,
                             uint32_t* seenGen, int force)
{
    uint32_t gen;
    if (s == NULL || e == NULL)
        return;
    gen = atomic_load_explicit(&s->paramGen, memory_order_acquire);
    if (!force && gen == *seenGen)
        return;
    apply_params(s, e);
    *seenGen = gen;
}

/* Neue Engine vollstaendig bauen (Message-Thread, Allokation erlaubt).
 * Uebernimmt den Noten-Zustand durch Neu-Trigger in Stimmen-Reihenfolge, damit
 * die Zuordnung Note<->Stimme (und damit das Panning) erhalten bleibt. */
static PL_PolyEngine* build_engine(PL_PolySwap* s, int fft, int osamp,
                                  int motor)
{
    PL_PolyEngine* e;
    int v;

    /* Test-Hook: erzwungener Fehlschlag (Verifikation des Fehlerpfads). */
    if (s->testFailBuilds > 0) {
        s->testFailBuilds--;
        return NULL;
    }

    s->buildCount++;
    e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;

    pl_poly_engine_set_fft_size(e, fft, osamp);
    /* WP-48b: Motor VOR prepare setzen (er bestimmt Voice-Pool, Latenz und
     * Dry/Wet-Ring). */
    pl_poly_engine_set_motor(e, motor);
    /* Dritter Motor: Fensterobergrenze ebenfalls vor prepare. */
    pl_poly_engine_set_psync_window_ms(e,
        atomic_load_explicit(&s->psyncWindowMs, memory_order_relaxed));
    pl_poly_engine_set_multires_short_fft(e,
        atomic_load_explicit(&s->multiResShortFft, memory_order_relaxed));
    pl_poly_engine_set_multires_split_hz(e,
        PL_POLY_LOAD_RLX(&s->multiResSplitHz));
    pl_poly_engine_set_beatbox_bypass(e,
        atomic_load_explicit(&s->beatboxBypass, memory_order_relaxed));
    /* WP-111: Lookahead VOR prepare setzen (Delay-Ring + Latenz). */
    pl_poly_engine_set_formant_lookahead(e,
        atomic_load_explicit(&s->formantLookahead, memory_order_relaxed));
    /* WP-96 Teil A/B: Detector Sync VOR prepare setzen (Betriebsart, Ziel und
     * Modusfreigabe legen den syncRing-Lookahead und die gemeldete Latenz der
     * neuen Engine fest). */
    pl_poly_engine_set_detector_sync_ms(e,
        atomic_load_explicit(&s->detectorSyncMs, memory_order_relaxed));
    pl_poly_engine_set_detector_sync_mode(e,
        atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed));
    pl_poly_engine_set_detector_sync_auto_ms(e,
        atomic_load_explicit(&s->detectorSyncAutoMs, memory_order_relaxed));
    pl_poly_engine_set_sync_active_for_mode(e,
        atomic_load_explicit(&s->syncActiveForMode, memory_order_relaxed));
    pl_poly_engine_prepare(e, s->sampleRate, s->nChannels, s->maxBlock);
    apply_params(s, e);          /* vor dem Noten-Trigger (Faktoren korrekt) */
    pl_poly_engine_set_detected_f0(e, PL_POLY_LOAD_RLX(&s->detF0),
                                   PL_POLY_LOAD_RLX(&s->detVoiced));

    {
        int mode = PL_POLY_LOAD_RLX(&s->unisonMode);
        int maxV = PL_POLY_LOAD_RLX(&s->maxVoices);
        if (mode == PL_UNISON_OFF) {
            /* Exakt der Bestandsweg (1x). */
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                if (note >= 0)
                    pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
        } else {
            /* WP-100: nur Primaernoten deduplizieren; der Reconciler baut die
             * Kopien sofort passend zur Betriebsart auf. */
            uint8_t seen[128];
            memset(seen, 0, sizeof(seen));
            for (v = 0; v < maxV && v < PL_MAX_VOICES; v++) {
                int note = atomic_load_explicit(&s->voiceNote[v],
                                                memory_order_relaxed);
                int vel  = atomic_load_explicit(&s->voiceVelocity[v],
                                                memory_order_relaxed);
                int clone = atomic_load_explicit(&s->voiceIsClone[v],
                                                 memory_order_relaxed);
                if (note < 0 || clone)
                    continue;
                if (seen[note & 127])
                    continue;
                seen[note & 127] = 1;
                pl_poly_engine_note_on(e, note, vel > 0 ? vel : 100);
            }
            pl_poly_engine_reconcile_unison_now(e);
        }
    }
    return e;
}

/* Letztes Eingangssample `back` Schritte vor "jetzt" (0 = juengstes). */
static float hist_get(const PL_PolySwap* s, int ch, int back)
{
    int idx;
    if (s->histLen <= 0 || back < 0 || back >= s->histCount
        || s->hist[ch] == NULL)
        return 0.0f;
    idx = s->histPos - 1 - back;
    while (idx < 0)
        idx += s->histLen;
    return s->hist[ch][idx];
}

/* Roh-Eingang in den Historie-Ring schreiben (VOR einem In-Place-Write). */
static void hist_push(PL_PolySwap* s, const float* const* in, int nCh, int n)
{
    int i, ch;
    if (!PL_POLY_LOAD_RLX(&s->enabled) || s->hist[0] == NULL
        || s->histLen <= 0)
        return;
    for (i = 0; i < n; i++) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            const float* src = (ch < nCh && in[ch] != NULL) ? in[ch]
                              : (in[0] != NULL ? in[0] : NULL);
            s->hist[ch][s->histPos] = (src != NULL) ? src[i] : 0.0f;
        }
        s->histPos++;
        if (s->histPos >= s->histLen)
            s->histPos = 0;
        if (s->histCount < s->histLen)
            s->histCount++;
        s->histAbs++;
    }
}

/* Sample mit absolutem Historie-Index `absIdx` (0 = erstes je gepushtes
 * Sample). Liefert 0.0f, wenn der Index nicht (mehr) in der Historie liegt. */
static float hist_get_abs(const PL_PolySwap* s, int ch, long long absIdx)
{
    long long back = (s->histAbs - 1) - absIdx;
    if (back < 0 || back >= (long long)s->histCount)
        return 0.0f;
    return hist_get(s, ch, (int)back);
}

/* Priming-Bedarf fuer eine Engine mit FFT `fft`.
 *
 * Fachlich notwendig ist genau die Gruppenlaufzeit der neuen Engine
 * (FRAME + fft): Nach dem Einspeisen dieser Anzahl Samples liefert die Engine
 * ab dem naechsten Sample ein gueltiges Ausgangssample (die Impulsantwort
 * onsetet bei FRAME+fft, siehe Q1/Latenzmatrix). Das frueher zusaetzlich
 * geprimte zweite FRAME war nicht erforderlich; der Fade startet erst nach
 * vollstaendigem Priming. A/B-Null, Latenzmatrix und Offline-Goldens sind
 * davon nicht beruehrt (sie nutzen pl_poly_swap nicht). */
static int prime_need_for_fft(int fft)
{
    if (fft < 0) fft = 0;
    return PL_POLY_FRAME_SIZE + fft;
}

/* Startet das Catch-Up-Priming fuer die aus `pending` entnommene Engine.
 * Der Cursor beginnt `need` Samples hinter der Gegenwart und holt bis exakt
 * zum Stand VOR dem aktuellen Block auf (Rueckstand 0 Samples). */
static void begin_priming(PL_PolySwap* s, PL_PolyEngine* engine,
                          int fft, int osamp, int motor)
{
    /* WP-48b: Der Priming-Bedarf ist die Latenz der NEUEN Engine. Beim Vocoder
     * ist das FRAME + FFT, bei PSOLA der Synthese-Offset. */
    int need = pl_poly_engine_get_latency(engine);
    if (need <= 0)
        need = prime_need_for_fft(fft);
    if (need > s->histCount)
        need = s->histCount;            /* nicht mehr verfuegbar -> kuerzen */
    if (need < 0)
        need = 0;

    s->priming        = engine;
    s->primingFft     = fft;
    s->primingOsamp   = osamp;
    s->primingMotor   = motor;
    s->primingBeatboxBypass = pl_poly_engine_get_beatbox_bypass(engine);
    s->primeNeed      = need;
    s->primeFed       = 0;
    atomic_store_explicit(&s->primeRemaining, need, memory_order_relaxed);
    s->primeCursorAbs = s->histAbs - need;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);
}

/* Ein Priming-Haeppchen (Audio-Thread, keine Allokation): fuehrt hoechstens
 * `budget` (<= maxBlock) Samples chronologisch in die neue Engine ein.
 * Rueckgabe = tatsaechlich geprimte Samples (0, wenn nichts zu tun). */
static int prime_step(PL_PolySwap* s, int budget)
{
    int n, k, ch;
    long long remaining;

    if (s->priming == NULL)
        return 0;
    remaining = s->histAbs - s->primeCursorAbs;
    if (remaining <= 0) {
        atomic_store_explicit(&s->primeRemaining, 0, memory_order_relaxed);
        return 0;
    }

    n = (int)remaining;
    if (n > budget)
        n = budget;
    if (n > s->maxBlock)               /* Scratch-Groesse nicht ueberschreiten */
        n = s->maxBlock;
    if (n <= 0)
        return 0;

    for (k = 0; k < n; k++) {
        long long absIdx = s->primeCursorAbs + k;
        for (ch = 0; ch < s->nChannels; ch++)
            s->scratchB[ch][k] = hist_get_abs(s, ch, absIdx);
    }
    {
        const float* inPtr[PL_MAX_CHANNELS];
        float* outPtr[PL_MAX_CHANNELS];
        for (ch = 0; ch < s->nChannels; ch++) {
            inPtr[ch]  = s->scratchB[ch];
            outPtr[ch] = s->scratchA[ch];   /* Ausgabe verwerfen */
        }
        pl_poly_engine_process(s->priming, inPtr, outPtr, s->nChannels, n);
    }

    s->primeFed       += n;
    s->primeCursorAbs += n;
    remaining = s->histAbs - s->primeCursorAbs;
    if (remaining < 0)
        remaining = 0;
    atomic_store_explicit(&s->primeRemaining, (int)remaining,
                          memory_order_relaxed);
    return n;
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                   */
/* ------------------------------------------------------------------------- */

static void diag_init_defaults(PL_PolySwap* s)
{
    int i;
    atomic_init(&s->diag.seq, 0u);
    atomic_init(&s->diag.activeVoices, 0);
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        atomic_init(&s->diag.voiceNote[i], -1);
        atomic_init(&s->diag.voiceState[i], PL_VOICE_IDLE);
        atomic_init(&s->diag.voiceFactor[i], 0.0f);
        atomic_init(&s->diag.voiceSmoothedFactor[i], 1.0f);
        atomic_init(&s->diag.voiceBurstGain[i], 1.0f);
    }
    atomic_init(&s->diag.lastWetRms, 0.0f);
    atomic_init(&s->diag.bbHarmRms, 0.0f);
    atomic_init(&s->diag.bbPercRms, 0.0f);
    atomic_init(&s->diag.agcGain, 1.0f);
    atomic_init(&s->diag.tbEnvPeak, 0.0f);
    for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
        atomic_init(&s->diag.humCents[i], 0.0f);
        atomic_init(&s->diag.humDelayMs[i], 0.0f);
        atomic_init(&s->diag.humFormantPct[i], 0.0f);
        atomic_init(&s->diag.humGain[i], 1.0f);
    }
    atomic_init(&s->diag.voicesProcessed, 0ull);
    atomic_init(&s->diag.voicesSkippedIdle, 0ull);
    atomic_init(&s->diag.voicePrimeBlocks, 0ull);
    atomic_init(&s->diag.voiceFrames, 0ull);
    for (i = 0; i < PL_LPC_ORDER; ++i)
        atomic_init(&s->diag.srcK[i], 0.0f);
    atomic_init(&s->diag.nSrcK, 0);
    atomic_init(&s->diag.formantFactor, 1.0f);
    atomic_init(&s->diag.lpcTime, 0);
    atomic_init(&s->diag.lpcActive, 0);
    atomic_init(&s->diag.formantModel, 0);
    atomic_init(&s->diag.diagNnVoiced, 0);
    atomic_init(&s->diag.sampleRate, 48000.0);
}

PL_PolySwap* pl_poly_swap_create(void)
{
    PL_PolySwap* s = (PL_PolySwap*)calloc(1, sizeof(PL_PolySwap));
    int v;

    if (s == NULL)
        return NULL;

    atomic_init(&s->paramGen, 0u);
    s->activeSeenGen = 0u;
    s->fadingSeenGen = 0u;
    atomic_init(&s->cachedLatency, pl_latency_samples(PL_POLY_FFT_SIZE));
    atomic_init(&s->retiredHead, 0u);
    atomic_init(&s->retiredTail, 0u);
    for (v = 0; v < PL_SWAP_RETIRED_CAP; ++v)
        atomic_init(&s->retiredRing[v], NULL);
    atomic_init(&s->diagBusy, 0);
    diag_init_defaults(s);
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    memset(&s->diagNn, 0, sizeof(s->diagNn));
    s->diagNnInit = 0;
    s->diagNnModel = 0;
    s->diagNnTime = 0;
    s->diagNnBlend = 1.0f;
#endif

    s->sampleRate    = 48000.0;
    s->nChannels     = 1;
    s->maxBlock      = PL_POLY_FRAME_SIZE;
    s->fftSize       = PL_POLY_FFT_SIZE;
    s->osamp         = PL_POLY_OSAMP;
    s->targetFft     = PL_POLY_FFT_SIZE;
    s->targetOsamp   = PL_POLY_OSAMP;
    PL_POLY_STORE_RLX(&s->maxVoices, 4);
    PL_POLY_STORE_RLX(&s->mixMode, PL_MIX_SUM_1_OVER_N);
    PL_POLY_STORE_RLX(&s->dryWet, 1.0f);
    PL_POLY_STORE_RLX(&s->spread, 0.35f);
    PL_POLY_STORE_RLX(&s->refMode, PL_POLY_REF_SNAP_TO_NOTE);
    PL_POLY_STORE_RLX(&s->pitchSnapPct, 100.0f);
    PL_POLY_STORE_RLX(&s->pitchPullSec, 0.0f);
    PL_POLY_STORE_RLX(&s->a4, 440.0f);
    PL_POLY_STORE_RLX(&s->fixedReferenceNote, 69);
    PL_POLY_STORE_RLX(&s->glideMs, 80.0f);
    PL_POLY_STORE_RLX(&s->phaseLock, SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT);
    PL_POLY_STORE_RLX(&s->formantMode, SPARTA_PITCH_SHIFT_FORMANT_DEFAULT);
    PL_POLY_STORE_RLX(&s->formantModel, 0);
    PL_POLY_STORE_RLX(&s->formantShift, 1.0);
    PL_POLY_STORE_RLX(&s->formantMix, 1.0);
    PL_POLY_STORE_RLX(&s->lpcOrder, PL_LPC_ORDER);
    /* WP-82/WP-99c/WP-110b: Defaults aus dem Deskriptor (amount = 0 ->
     * bit-identisch, Retrigger 0 ms = Off, Voice Character 0 %). */
    PL_POLY_STORE_RLX(&s->humAmount, 0.0f);
    PL_POLY_STORE_RLX(&s->humTimingMs, 12.0f);
    PL_POLY_STORE_RLX(&s->humDetuneCents, 10.0f);
    PL_POLY_STORE_RLX(&s->humScoop, 0.35f);
    PL_POLY_STORE_RLX(&s->humDynamics, 0.30f);
    PL_POLY_STORE_RLX(&s->humFormantSpreadPct, 0.0f);
    PL_POLY_STORE_RLX(&s->humRetriggerMs, 0.0f);
    PL_POLY_STORE_RLX(&s->humVoiceCharPct, 0.0f);
    PL_POLY_STORE_RLX(&s->pitchOffsetSemis, 0.0f);
    PL_POLY_STORE_RLX(&s->velocityDepth, 0.0f);
    PL_POLY_STORE_RLX(&s->modDepthCents, 50.0f);
    PL_POLY_STORE_RLX(&s->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_POLY_STORE_RLX(&s->modWheel, 0.0f);
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    PL_POLY_STORE_RLX(&s->envAttackMs, 0.0f);
    PL_POLY_STORE_RLX(&s->envDecayMs, 0.0f);
    PL_POLY_STORE_RLX(&s->envSustainPct, 100.0f);
    PL_POLY_STORE_RLX(&s->envReleaseMs, 20.0f);
    PL_POLY_STORE_RLX(&s->harmonyEnvEnabled, 0);
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;
    PL_POLY_STORE_RLX(&s->gateOverride, PL_POLY_GATE_NEUTRAL);
    PL_POLY_STORE_RLX(&s->voiceCeiling, 0);
    PL_POLY_STORE_RLX(&s->detF0, 0.0f);
    PL_POLY_STORE_RLX(&s->detVoiced, 0);

    atomic_init(&s->active, NULL);
    atomic_init(&s->pending, NULL);
    atomic_init(&s->fadingFlag, 0);
    atomic_init(&s->desiredFft, s->targetFft);
    atomic_init(&s->desiredOsamp, s->targetOsamp);
    atomic_init(&s->desiredMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->activeMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->pendingMotor, PL_VOICE_MOTOR_VOCODER);
    atomic_init(&s->psyncWindowMs, 40);
    atomic_init(&s->detectorSyncMs, 0.0f);
    atomic_init(&s->detectorSyncMode, PL_POLY_SYNC_OFF);
    atomic_init(&s->detectorSyncAutoMs, 0.0f);
    /* Direkt genutzte Swaps (Tests) sind freigegeben; PL_Instance setzt den
     * Wert aus (Pitch Mode, Pitch Reference) explizit. */
    atomic_init(&s->syncActiveForMode, 1);
    atomic_init(&s->wetAttackSwellMs, 0.0f);
    atomic_init(&s->detectorDriven, 0);
    atomic_init(&s->multiResShortFft, PL_MULTIRES_SHORT_AUTO);
    atomic_init(&s->multiResSplitHz, PL_MULTIRES_DEFAULT_SPLIT_HZ);
    atomic_init(&s->beatboxBypass, 0);
    atomic_init(&s->activeBeatboxBypass, 0);
    atomic_init(&s->pendingBeatboxBypass, 0);
    atomic_init(&s->formantLookahead, 0);
    atomic_init(&s->activeFormantLookahead, 0);
    atomic_init(&s->desiredSeq, 0u);
    atomic_init(&s->builtSeq, 0u);
    atomic_init(&s->activeFft, s->targetFft);
    atomic_init(&s->activeOsamp, s->targetOsamp);
    atomic_init(&s->pendingFft, s->targetFft);
    atomic_init(&s->pendingOsamp, s->targetOsamp);
    s->priming = NULL;
    s->primeNeed = 0;
    atomic_init(&s->primeRemaining, 0);
    s->primeFed = 0;
    s->primeCursorAbs = 0;
    s->primingFft = s->targetFft;
    s->primingOsamp = s->targetOsamp;
    s->primingMotor = PL_VOICE_MOTOR_VOCODER;
    s->primingBeatboxBypass = 0;
    s->histAbs = 0;
    s->histLen = 0;
    atomic_init(&s->lastPrimeChunk, 0);
    s->testFailBuilds = 0;
    s->buildCount = 0;
    atomic_init(&s->harmonyPanActive, 0);
    atomic_init(&s->unisonMode, PL_UNISON_OFF);
    atomic_init(&s->unisonMonoMode, 0);
    /* WP-100c: Portamento-Default ist Off (-1), NICHT 0 (Overlap). */
    atomic_init(&s->portamentoMode, PL_PORTAMENTO_OFF);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_init(&s->voiceNote[v], -1);
        atomic_init(&s->voiceVelocity[v], 127);
        atomic_init(&s->voiceIsClone[v], 0);
        /* WP-46 Schritt 5: Override startet neutral (ungueltig). */
        atomic_init(&s->ovrValid[v], 0);
        atomic_init(&s->ovrFactor[v], 1.0f);
        atomic_init(&s->harmonyPan[v], 0.0f);
    }

    return s;
}

void pl_poly_swap_destroy(PL_PolySwap** sp)
{
    PL_PolySwap* s;
    PL_PolyEngine* p;
    uint32_t head, tail;
    int ch;

    if (sp == NULL || *sp == NULL)
        return;
    s = *sp;

    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    p = atomic_load(&s->pending);
    if (p != NULL)
        pl_poly_engine_destroy(&p);
    head = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
    tail = atomic_load_explicit(&s->retiredTail, memory_order_acquire);
    while (tail != head) {
        PL_PolyEngine* r = atomic_load_explicit(
            &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
            memory_order_acquire);
        if (r != NULL)
            pl_poly_engine_destroy(&r);
        atomic_store_explicit(&s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                              NULL, memory_order_relaxed);
        tail++;
    }
    atomic_store_explicit(&s->retiredTail, tail, memory_order_release);

    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
    }
    free(s);
    *sp = NULL;
}

void pl_poly_swap_prepare(PL_PolySwap* s, double sampleRate, int nChannels,
                          int maxBlock, int fftSize, int osamp, int maxVoices)
{
    int ch, v;

    if (s == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;
    if (maxBlock < PL_POLY_FRAME_SIZE) maxBlock = PL_POLY_FRAME_SIZE;

    s->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    s->nChannels  = nChannels;
    s->maxBlock   = maxBlock;
    PL_POLY_STORE_RLX(&s->maxVoices, (maxVoices < 1) ? 1
                  : (maxVoices > PL_MAX_VOICES) ? PL_MAX_VOICES : maxVoices);

    s->fadeSamples = (int)(PL_SWAP_FADE_MS * 0.001f * (float)s->sampleRate + 0.5f);
    if (s->fadeSamples < 1) s->fadeSamples = 1;

    /* Dynamische Historie: muss FRAME + 16384-FFT + 100 ms + maxBlock + Reserve
     * fassen (bei 96 kHz mit Sync/Beatbox/Lookahead sonst zu klein). */
    s->histLen = PL_POLY_FRAME_SIZE + 16384
               + (int)(0.10 * s->sampleRate) + maxBlock + 2048;
    if (s->histLen < 16384)
        s->histLen = 16384;

    /* Puffer (neu) allokieren. */
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
        s->scratchA[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->scratchB[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->hist[ch]     = (float*)calloc((size_t)s->histLen, sizeof(float));
    }
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);

    /* Alte Instanzen sicher freigeben (prepare = voller Neustart). */
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_destroy(&a);
    }
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    if (s->priming != NULL)
        pl_poly_engine_destroy(&s->priming);
    s->priming = NULL;
    atomic_store_explicit(&s->primeRemaining, 0, memory_order_relaxed);
    s->primeNeed = 0;
    s->primeFed = 0;
    {
        PL_PolyEngine* p = atomic_exchange(&s->pending, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
        uint32_t head = atomic_load_explicit(&s->retiredHead,
                                             memory_order_acquire);
        uint32_t tail = atomic_load_explicit(&s->retiredTail,
                                             memory_order_acquire);
        while (tail != head) {
            PL_PolyEngine* r = atomic_load_explicit(
                &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                memory_order_acquire);
            if (r != NULL)
                pl_poly_engine_destroy(&r);
            atomic_store_explicit(
                &s->retiredRing[tail & (PL_SWAP_RETIRED_CAP - 1u)],
                NULL, memory_order_relaxed);
            tail++;
        }
        atomic_store_explicit(&s->retiredTail, tail, memory_order_release);
    }
    s->fading = NULL;
    s->fadePos = 0;
    atomic_store(&s->fadingFlag, 0);
    s->activeSeenGen = 0u;
    s->fadingSeenGen = 0u;

    /* Noten-Spiegel leeren, BEVOR die Engine gebaut wird. Der Faktor-Override
     * startet ebenfalls neutral; REFERENCE setzt ihn im ersten Audioblock. */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store(&s->voiceNote[v], -1);
        atomic_store(&s->voiceVelocity[v], 127);
        PL_POLY_STORE_RLX(&s->ovrValid[v], 0);
        PL_POLY_STORE_RLX(&s->ovrFactor[v], 1.0f);
    }

    s->targetFft   = clamp_fft(fftSize);
    s->targetOsamp = clamp_osamp(osamp);
    s->fftSize     = s->targetFft;
    s->osamp       = s->targetOsamp;

    /* WP-48b: Ein vor prepare() gesetzter Motor-Wunsch bleibt erhalten und
     * wird in die Startkonfiguration uebernommen (Instanz wendet die Requests
     * VOR pl_poly_swap_prepare an). */
    {
        const int dm = atomic_load_explicit(&s->desiredMotor,
                                            memory_order_relaxed);
        const int startMotor =
            (dm == PL_VOICE_MOTOR_PSOLA || dm == PL_VOICE_MOTOR_PSYNC
             || dm == PL_VOICE_MOTOR_WSOLA || dm == PL_VOICE_MOTOR_MULTIRES)
                ? dm : PL_VOICE_MOTOR_VOCODER;

        /* Wunsch == gebauter Zustand: kein offener Reconfigure-Wunsch. */
        atomic_store(&s->desiredFft, s->fftSize);
        atomic_store(&s->desiredOsamp, s->osamp);
        atomic_store(&s->desiredMotor, startMotor);
        atomic_store(&s->desiredSeq, 0u);
        atomic_store(&s->builtSeq, 0u);

        /* Initiale Engine ist sofort aktiv -> gemeldete Konfiguration =
         * Startkonfig. */
        atomic_store(&s->activeFft, s->fftSize);
        atomic_store(&s->activeOsamp, s->osamp);
        atomic_store(&s->pendingFft, s->fftSize);
        atomic_store(&s->pendingOsamp, s->osamp);
        atomic_store(&s->activeMotor, startMotor);
        atomic_store(&s->pendingMotor, startMotor);
        {
            const int bb = atomic_load_explicit(&s->beatboxBypass,
                                                memory_order_relaxed) ? 1 : 0;
            atomic_store(&s->activeBeatboxBypass, bb);
            atomic_store(&s->pendingBeatboxBypass, bb);
            atomic_store(&s->activeFormantLookahead,
                atomic_load_explicit(&s->formantLookahead,
                                     memory_order_relaxed) ? 1 : 0);
        }

        {
            PL_PolyEngine* na = build_engine(s, s->fftSize, s->osamp,
                                             startMotor);
            const int lat = (na != NULL)
                ? pl_poly_engine_get_latency(na)
                : pl_latency_samples(s->fftSize);
            PL_POLY_ACTIVE_STORE(s, na);
            s->prepared = (na != NULL);
            s->activeSeenGen = atomic_load_explicit(&s->paramGen,
                                                    memory_order_acquire);
            atomic_store_explicit(&s->cachedLatency, lat,
                                  memory_order_release);
            poly_swap_diag_publish(s);
        }
    }
}

void pl_poly_swap_reset(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    /* Paket F.1a: s->modWheel nicht nullen - das Hardware-Mod-Wheel bleibt ueber
     * Transport-/Audio-Resets hinweg stehen (Initialisierung auf 0 in create()). */
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_reset(a);
    }
    if (s->fading != NULL)
        pl_poly_engine_reset(s->fading);
    s->fadePos = 0;
    s->histPos = 0;
    s->histCount = 0;
    s->histAbs = 0;
    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);
    if (s->hist[0] != NULL && s->histLen > 0) {
        int ch;
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            memset(s->hist[ch], 0, (size_t)s->histLen * sizeof(float));
    }
    poly_swap_diag_publish(s);
}

void pl_poly_swap_set_enabled(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    if (s == NULL)
        return;
    if (PL_POLY_LOAD_RLX(&s->enabled) == on)
        return;
    PL_POLY_STORE_RLX(&s->enabled, on);
    /* Beim Einschalten wird ein bereits hinterlegter Wunsch vom naechsten
     * Service (collect_garbage) abgearbeitet; hier wird nichts gebaut. */
}

/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_set_max_voices(PL_PolySwap* s, int maxVoices)
{
    if (s == NULL) return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    param_commit(s, param_store_i(s, &s->maxVoices, maxVoices));
}

void pl_poly_swap_set_mix_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    param_commit(s, param_store_i(s, &s->mixMode, mode));
}

void pl_poly_swap_set_dry_wet(PL_PolySwap* s, float wet01)
{
    if (s == NULL) return;
    param_commit(s, param_store_f(s, &s->dryWet, wet01));
}

void pl_poly_swap_set_spread(PL_PolySwap* s, float spread01)
{
    if (s == NULL) return;
    param_commit(s, param_store_f(s, &s->spread, spread01));
}

void pl_poly_swap_set_reference(PL_PolySwap* s, int refMode)
{
    if (s == NULL) return;
    param_commit(s, param_store_i(s, &s->refMode, refMode));
}

/* WP-118: Unified Pitch Snap (0..100 %) / Pitch Pull (0..4 s), live-atomar
 * wie Wet Attack Swell: Spiegel fuer Rebuilds, sofort an aktive Engine. */
void pl_poly_swap_set_pitch_snap(PL_PolySwap* s, float snapPct)
{
    if (s == NULL) return;
    if (!isfinite(snapPct)) snapPct = 100.0f;
    if (snapPct < 0.0f) snapPct = 0.0f;
    if (snapPct > 100.0f) snapPct = 100.0f;
    param_commit(s, param_store_f(s, &s->pitchSnapPct, snapPct));
}

float pl_poly_swap_get_pitch_snap(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->pitchSnapPct)
                       : 100.0f;
}

void pl_poly_swap_set_pitch_pull(PL_PolySwap* s, float pullSec)
{
    if (s == NULL) return;
    if (!isfinite(pullSec)) pullSec = 0.0f;
    if (pullSec < 0.0f) pullSec = 0.0f;
    if (pullSec > 4.0f) pullSec = 4.0f;
    param_commit(s, param_store_f(s, &s->pitchPullSec, pullSec));
}

float pl_poly_swap_get_pitch_pull(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->pitchPullSec)
                       : 0.0f;
}

void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz)
{
    if (s == NULL) return;
    param_commit(s, param_store_f(s, &s->a4, a4Hz));
}

void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note)
{
    if (s == NULL) return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    param_commit(s, param_store_i(s, &s->fixedReferenceNote, note));
}

void pl_poly_swap_set_detected_f0_ex(PL_PolySwap* s, float f0,
                                     int voiced, int onset)
{
    int vFlag;
    if (s == NULL) return;
    vFlag = voiced ? 1 : 0;
    PL_POLY_STORE_RLX(&s->detF0, f0);
    PL_POLY_STORE_RLX(&s->detVoiced, vFlag);
    /* Detected-f0 ist ein Audio-Thread-Trigger (kein Fremd-Thread-Setter);
     * der pending-Slot wird nie beruehrt. Neue Engines erben den Spiegel
     * beim Build/bei der Aktivierung. */
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            pl_poly_engine_set_detected_f0_ex(a, f0, vFlag, onset);
    }
}

void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced)
{
    pl_poly_swap_set_detected_f0_ex(s, f0, voiced, 0);
}

void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms)
{
    if (s == NULL) return;
    param_commit(s, param_store_f(s, &s->glideMs, ms));
}

/* --- WP-92: Choir Tone & Portamento --------------------------------------- */

void pl_poly_swap_set_choir_bass_db(PL_PolySwap* s, float db)
{
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    param_commit(s, param_store_f(s, &s->choirBassDb, db));
}

float pl_poly_swap_get_choir_bass_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->choirBassDb)
                       : 0.0f;
}

void pl_poly_swap_set_choir_air_db(PL_PolySwap* s, float db)
{
    if (s == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    param_commit(s, param_store_f(s, &s->choirAirDb, db));
}

float pl_poly_swap_get_choir_air_db(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->choirAirDb)
                       : 0.0f;
}

void pl_poly_swap_set_portamento_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    param_commit(s, param_store_i(s, &s->portamentoMode, mode));
}

int pl_poly_swap_get_portamento_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->portamentoMode)
        : PL_PORTAMENTO_OFF;
}

/* WP-100: Unison-Betriebsart spiegeln und an die aktive Engine weiterreichen. */
void pl_poly_swap_set_unison_mode(PL_PolySwap* s, int mode, int monoMode)
{
    int changed;
    if (s == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    changed = param_store_i(s, &s->unisonMode, mode);
    changed |= param_store_i(s, &s->unisonMonoMode, (monoMode != 0) ? 1 : 0);
    param_commit(s, changed);
}

int pl_poly_swap_get_unison_mode(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->unisonMode)
                       : PL_UNISON_OFF;
}

/* Noten-/Clone-Spiegel fuer den Reconfigure-Neuaufbau. Nur im Unison-Betrieb
 * benutzt; in Off (1x) bleibt exakt das bisherige Spiegelverhalten. */
static void sync_voice_mirror(PL_PolySwap* s, const PL_PolyEngine* a)
{
    int v;
    if (s == NULL || a == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        int note = -1, clone = 0;
        if (pl_poly_engine_voice_state(a, v) == PL_VOICE_ACTIVE
            || pl_poly_engine_voice_state(a, v) == PL_VOICE_PRIMING) {
            note = pl_poly_engine_voice_note(a, v);
            clone = pl_poly_engine_voice_is_clone(a, v);
        }
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceIsClone[v], clone,
                              memory_order_relaxed);
    }
}

void pl_poly_swap_set_formant_shift(PL_PolySwap* s, double ratio)
{
    if (s == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    param_commit(s, param_store_d(s, &s->formantShift, ratio));
}

void pl_poly_swap_set_formant_mix(PL_PolySwap* s, double mix)
{
    if (s == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    param_commit(s, param_store_d(s, &s->formantMix, mix));
}

double pl_poly_swap_get_formant_mix(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantMix);
}

/* --- WP-82/WP-99c: Voice-Humanizing --------------------------------------- */

void pl_poly_swap_set_humanize(PL_PolySwap* s, const PL_HumanizeParams* p)
{
    int changed = 0;
    if (s == NULL || p == NULL)
        return;
    changed |= param_store_f(s, &s->humAmount, p->amount);
    changed |= param_store_f(s, &s->humTimingMs, p->timingMs);
    changed |= param_store_f(s, &s->humDetuneCents, p->detuneCents);
    changed |= param_store_f(s, &s->humScoop, p->scoop);
    changed |= param_store_f(s, &s->humDynamics, p->dynamics);
    changed |= param_store_f(s, &s->humFormantSpreadPct,
                             p->formantSpreadPct);
    changed |= param_store_f(s, &s->humRetriggerMs, p->retriggerMs);
    changed |= param_store_f(s, &s->humVoiceCharPct,
                             p->voiceCharacterPct);
    param_commit(s, changed);
}

void pl_poly_swap_get_humanize_telemetry(const PL_PolySwap* s,
                                         float* outCents8,
                                         float* outDelayMs8,
                                         float* outFormantPct,
                                         float* outGain)
{
    poly_swap_diag_get_humanize(s, outCents8, outDelayMs8, outFormantPct,
                                outGain);
}

void pl_poly_swap_set_formant_model(PL_PolySwap* s, int modelIndex)
{
    if (s == NULL)
        return;
    if (modelIndex < 0)
        modelIndex = 0;
    param_commit(s, param_store_i(s, &s->formantModel, modelIndex));
}

int pl_poly_swap_get_formant_model(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantModel) : 0;
}

/* WP-62-Rest: LPC-Ordnung. Atomarer Spiegel; neu gebaute Engines erben den
 * Wert, die aktive Engine bekommt ihn sofort (nur Schleifengrenzen). */
void pl_poly_swap_set_lpc_order(PL_PolySwap* s, int order)
{
    if (s == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    param_commit(s, param_store_i(s, &s->lpcOrder, order));
}

int pl_poly_swap_get_lpc_order(const PL_PolySwap* s)
{
    if (s == NULL)
        return PL_LPC_ORDER;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->lpcOrder);
}

double pl_poly_swap_get_formant_shift(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0;
    return PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->formantShift);
}

void pl_poly_swap_set_formant_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    param_commit(s, param_store_i(s, &s->formantMode, mode));
}

void pl_poly_swap_set_phase_lock_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    param_commit(s, param_store_i(s, &s->phaseLock, mode));
}

void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones)
{
    if (s == NULL) return;
    param_commit(s, param_store_f(s, &s->pitchOffsetSemis, semitones));
}

void pl_poly_swap_set_velocity_depth(PL_PolySwap* s, float depth01)
{
    if (s == NULL) return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    param_commit(s, param_store_f(s, &s->velocityDepth, depth01));
}

void pl_poly_swap_set_mod_depth_cents(PL_PolySwap* s, float cents)
{
    if (s == NULL) return;
    if (!isfinite(cents) || cents < 0.0f) cents = 0.0f;
    if (cents > 200.0f) cents = 200.0f;
    param_commit(s, param_store_f(s, &s->modDepthCents, cents));
}

void pl_poly_swap_set_aftertouch_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    param_commit(s, param_store_i(s, &s->aftertouchMode, mode));
}

void pl_poly_swap_set_mod_wheel(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    param_commit(s, param_store_f(s, &s->modWheel, val01));
}

void pl_poly_swap_set_channel_pressure(PL_PolySwap* s, float val01)
{
    if (s == NULL) return;
    if (!isfinite(val01) || val01 < 0.0f) val01 = 0.0f;
    if (val01 > 1.0f) val01 = 1.0f;
    param_commit(s, param_store_f(s, &s->channelPressure, val01));
}

void pl_poly_swap_set_poly_aftertouch(PL_PolySwap* s, int note, float val01)
{
    if (s == NULL) return;
    { PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
      if (a != NULL) pl_poly_engine_set_poly_aftertouch(a, note, val01); }
}

void pl_poly_swap_set_env_adsr(PL_PolySwap* s, float attackMs, float decayMs,
                               float sustainPct, float releaseMs)
{
    int changed = 0;
    if (s == NULL)
        return;
    if (!isfinite(attackMs) || attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (!isfinite(decayMs) || decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (!isfinite(sustainPct) || sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (!isfinite(releaseMs) || releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;
    changed |= param_store_f(s, &s->envAttackMs, attackMs);
    changed |= param_store_f(s, &s->envDecayMs, decayMs);
    changed |= param_store_f(s, &s->envSustainPct, sustainPct);
    changed |= param_store_f(s, &s->envReleaseMs, releaseMs);
    param_commit(s, changed);
}

void pl_poly_swap_set_harmony_env_enabled(PL_PolySwap* s, int enabled)
{
    if (s == NULL)
        return;
    enabled = enabled ? 1 : 0;
    param_commit(s, param_store_i(s, &s->harmonyEnvEnabled, enabled));
}

void pl_poly_swap_retrigger_harmony_slots(PL_PolySwap* s, uint16_t slotMask)
{
    PL_PolyEngine* a;
    if (s == NULL || slotMask == 0u)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_retrigger_harmony_slots(a, slotMask);
    }
}

void pl_poly_swap_set_dry_override(PL_PolySwap* s, const float* dryMono,
                                   int nSamples)
{
    if (s == NULL)
        return;
    if (dryMono == NULL || nSamples <= 0) {
        s->dryOverride = NULL;
        s->dryOverrideLen = 0;
    } else {
        s->dryOverride = dryMono;
        s->dryOverrideLen = nSamples;
    }
}

void pl_poly_swap_set_gate_override(PL_PolySwap* s, int wish)
{
    if (s == NULL) return;
    if (wish != PL_POLY_GATE_FORCE_OPEN && wish != PL_POLY_GATE_FORCE_CLOSED
        && wish != PL_POLY_GATE_FROM_VOICED)
        wish = PL_POLY_GATE_NEUTRAL;
    param_commit(s, param_store_i(s, &s->gateOverride, wish));
}

void pl_poly_swap_set_voice_ceiling(PL_PolySwap* s, int ceiling)
{
    if (s == NULL) return;
    if (ceiling < 0) ceiling = 0;
    if (ceiling > PL_MAX_VOICES) ceiling = PL_MAX_VOICES;
    param_commit(s, param_store_i(s, &s->voiceCeiling, ceiling));
}

/* WP-46 Schritt 5: nur der atomare Spiegel. Die aktive Engine wird zu Beginn
 * von pl_poly_swap_process() im Audio-Thread versorgt (kein Schreibzugriff
 * aus dem Control-Thread auf Engine-Felder). */
void pl_poly_swap_set_voice_factor_override(PL_PolySwap* s, int voice,
                                            float factor, int valid)
{
    int changed;
    if (s == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    if (!valid || !isfinite(factor) || factor <= 0.0f) {
        valid  = 0;
        factor = 1.0f;
    }
    changed = param_store_f(s, &s->ovrFactor[voice], factor);
    changed |= param_store_i(s, &s->ovrValid[voice], valid);
    param_commit(s, changed);
}

void pl_poly_swap_set_harmony_voices(PL_PolySwap* s, int nVoices,
                                     const int* targetNotes,
                                     const float* factors)
{
    PL_PolyEngine* a;
    int v, maxV;
    int changed = 0;

    if (s == NULL)
        return;
    if (targetNotes == NULL || factors == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    maxV = PL_POLY_LOAD_RLX(&s->maxVoices);
    if (maxV > PL_MAX_VOICES) maxV = PL_MAX_VOICES;
    if (nVoices > maxV)
        nVoices = maxV;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        if (v < nVoices) {
            const float f = factors[v];
            const int note = (targetNotes[v] >= 0 && targetNotes[v] <= 127)
                           ? targetNotes[v] : -1;
            changed |= param_store_f(s, &s->ovrFactor[v], f);
            changed |= param_store_i(s, &s->ovrValid[v], 1);
            changed |= param_store_i(s, &s->voiceNote[v], note);
            changed |= param_store_i(s, &s->voiceVelocity[v], 127);
        } else {
            changed |= param_store_f(s, &s->ovrFactor[v], 1.0f);
            changed |= param_store_i(s, &s->ovrValid[v], 0);
            changed |= param_store_i(s, &s->voiceNote[v], -1);
            changed |= param_store_i(s, &s->voiceVelocity[v], 127);
        }
    }
    param_commit(s, changed);

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_set_harmony_voices(a, nVoices, targetNotes, factors);
        poly_swap_diag_publish(s);
    }
}

void pl_poly_swap_clear_harmony_voices(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        changed |= param_store_f(s, &s->ovrFactor[v], 1.0f);
        changed |= param_store_i(s, &s->ovrValid[v], 0);
        changed |= param_store_i(s, &s->voiceNote[v], -1);
        changed |= param_store_i(s, &s->voiceVelocity[v], 127);
        changed |= param_store_f(s, &s->harmonyPan[v], 0.0f);
    }
    changed |= param_store_i(s, &s->harmonyPanActive, 0);
    param_commit(s, changed);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_clear_harmony_voices(a);
        pl_poly_engine_clear_harmony_pans(a);
        poly_swap_diag_publish(s);
    }
}

void pl_poly_swap_set_harmony_pans(PL_PolySwap* s, int nVoices,
                                   const float* pans)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    if (pans == NULL)
        nVoices = 0;
    if (nVoices < 0)
        nVoices = 0;
    if (nVoices > PL_MAX_VOICES)
        nVoices = PL_MAX_VOICES;

    for (v = 0; v < PL_MAX_VOICES; ++v) {
        float p = (v < nVoices) ? pans[v] : 0.0f;
        if (!isfinite(p))
            p = 0.0f;
        if (p < -1.0f) p = -1.0f;
        if (p >  1.0f) p =  1.0f;
        changed |= param_store_f(s, &s->harmonyPan[v], p);
    }
    changed |= param_store_i(s, &s->harmonyPanActive,
                             (nVoices > 0) ? 1 : 0);
    param_commit(s, changed);

    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        if (nVoices > 0)
            pl_poly_engine_set_harmony_pans(a, nVoices, pans);
        else
            pl_poly_engine_clear_harmony_pans(a);
    }
}

void pl_poly_swap_clear_harmony_pans(PL_PolySwap* s)
{
    PL_PolyEngine* a;
    int v;
    int changed = 0;

    if (s == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v)
        changed |= param_store_f(s, &s->harmonyPan[v], 0.0f);
    changed |= param_store_i(s, &s->harmonyPanActive, 0);
    param_commit(s, changed);
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_clear_harmony_pans(a);
    }
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity)
{
    int v;
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL)
            swap_sync_params(s, a, &s->activeSeenGen, 0);
        v = (a != NULL)
            ? pl_poly_engine_note_on(a, note, velocity) : -1;
    }
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    poly_swap_diag_publish(s);
}

int pl_poly_swap_note_takeover_vel(PL_PolySwap* s, int note, int velocity)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return -1;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return -1;
    swap_sync_params(s, a, &s->activeSeenGen, 0);
    v = pl_poly_engine_note_takeover_vel(a, note, velocity);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], velocity, memory_order_relaxed);
    }
    poly_swap_diag_publish(s);
    return v;
}

int pl_poly_swap_note_takeover(PL_PolySwap* s, int note)
{
    return pl_poly_swap_note_takeover_vel(s, note, 127);
}

void pl_poly_swap_note_off(PL_PolySwap* s, int note)
{
    int v;
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            swap_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_note_off(a, note);
        }
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note) {
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
            atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
        }
    }
    poly_swap_diag_publish(s);
}

void pl_poly_swap_all_notes_off(PL_PolySwap* s)
{
    int v;
    if (s == NULL)
        return;
    PL_POLY_STORE_RLX(&s->channelPressure, 0.0f);
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            swap_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_all_notes_off(a);
        }
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
    poly_swap_diag_publish(s);
}

void pl_poly_swap_hold_note(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a == NULL)
        return;
    swap_sync_params(s, a, &s->activeSeenGen, 0);
    v = pl_poly_engine_hold_note(a, note);
    if (v >= 0 && v < PL_MAX_VOICES) {
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
        atomic_store_explicit(&s->voiceVelocity[v], 127, memory_order_relaxed);
    }
    poly_swap_diag_publish(s);
}

void pl_poly_swap_release_hold(PL_PolySwap* s, int note)
{
    PL_PolyEngine* a;
    int v;
    if (s == NULL)
        return;
    a = PL_POLY_ACTIVE_LOAD(s);
    if (a != NULL) {
        swap_sync_params(s, a, &s->activeSeenGen, 0);
        pl_poly_engine_release_hold(a, note);
    }
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note)
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
    }
    poly_swap_diag_publish(s);
}

void pl_poly_swap_snap_factors(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    {
        PL_PolyEngine* a = PL_POLY_ACTIVE_LOAD(s);
        if (a != NULL) {
            /* Der Snap muss den aktuellen Override-Spiegel sehen. */
            swap_sync_params(s, a, &s->activeSeenGen, 0);
            pl_poly_engine_snap_factors(a);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*                              Latenz / Swap                                */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_get_latency(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    int lat;
    if (m == NULL)
        return pl_latency_samples(PL_POLY_FFT_SIZE);
    /* Latenz der AKTIVEN Engine ohne Fremd-Thread-Zugriff auf active: der
     * Audio-Thread pflegt cachedLatency bei prepare()/Aktivierung. */
    lat = atomic_load_explicit(&m->cachedLatency, memory_order_acquire);
    if (lat > 0)
        return lat;
    {
        int fft = atomic_load_explicit(&m->activeFft, memory_order_acquire);
        if (fft <= 0)
            fft = PL_POLY_FFT_SIZE;
        return pl_latency_samples(fft);
    }
}

int pl_poly_swap_active_fft(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeFft, memory_order_acquire) : 0;
}

int pl_poly_swap_active_osamp(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    return (m != NULL)
        ? atomic_load_explicit(&m->activeOsamp, memory_order_acquire) : 0;
}

int pl_poly_swap_last_prime_samples(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->lastPrimeChunk,
                               memory_order_relaxed)
        : 0;
}

int pl_poly_swap_prime_remaining(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->primeRemaining,
                               memory_order_relaxed)
        : 0;
}

int pl_poly_swap_is_fading(const PL_PolySwap* s)
{
    return (s != NULL) ? atomic_load(&((PL_PolySwap*)s)->fadingFlag) : 0;
}

int pl_poly_swap_desired_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredFft, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_desired_osamp(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredOsamp, memory_order_relaxed)
        : 0;
}

int pl_poly_swap_pending(const PL_PolySwap* s)
{
    PL_PolySwap* m = (PL_PolySwap*)s;
    unsigned want, done;
    if (m == NULL)
        return 0;
    want = atomic_load_explicit(&m->desiredSeq, memory_order_acquire);
    done = atomic_load_explicit(&m->builtSeq, memory_order_relaxed);
    /* Reine Gleichheit -> auch nach einem Seq-Ueberlauf korrekt (kein
     * "pending forever"). */
    return (want != done) ? 1 : 0;
}

void pl_poly_swap_test_fail_builds(PL_PolySwap* s, int count)
{
    if (s == NULL)
        return;
    s->testFailBuilds = (count > 0) ? count : 0;
}

unsigned pl_poly_swap_build_count(const PL_PolySwap* s)
{
    return (s != NULL) ? s->buildCount : 0u;
}

void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp)
{
    if (s == NULL)
        return;
    fftSize = clamp_fft(fftSize);
    osamp   = clamp_osamp(osamp);

    /* Unveraenderter Wunsch: nichts tun (kein redundanter Build, entspricht dem
     * frueheren Early-Return bei gleicher Konfiguration). */
    if (atomic_load_explicit(&s->desiredFft, memory_order_relaxed) == fftSize
        && atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed) == osamp)
        return;

    /* Ausschliesslich den Wunsch hinterlegen. Kein Build, keine Entscheidung
     * anhand von s->fftSize. Die Reihenfolge (erst Werte, dann Seq mit Release)
     * stellt sicher, dass der Service mit dem neuen Seq auch die neuen Werte
     * sieht. Mehrere Aufrufe in kurzer Folge koalescieren; der zuletzt
     * gesetzte Wert gewinnt. */
    atomic_store_explicit(&s->desiredFft, fftSize, memory_order_relaxed);
    atomic_store_explicit(&s->desiredOsamp, osamp, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_motor(PL_PolySwap* s, int motor)
{
    if (s == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed) == motor)
        return;
    atomic_store_explicit(&s->desiredMotor, motor, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

void pl_poly_swap_set_psync_window_ms(PL_PolySwap* s, int windowMs)
{
    if (s == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    if (atomic_load_explicit(&s->psyncWindowMs, memory_order_relaxed)
            == windowMs)
        return;
    atomic_store_explicit(&s->psyncWindowMs, windowMs, memory_order_relaxed);
    /* Fensterobergrenze bestimmt FFT-Groesse/Latenz -> Reconfigure-Wunsch. */
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

/* WP-96 Teil A: Detector Sync ist eine LATENZAENDERUNG und daher ein
 * Reconfigure-Wunsch (kein Live-Setter). Der Service baut die neue Engine mit
 * dem neuen syncDelaySamples; gemeldet wird die neue Latenz erst nach dem
 * Priming/Crossfade (pl_poly_swap_get_latency liest die AKTIVE Engine). */
void pl_poly_swap_set_detector_sync_ms(PL_PolySwap* s, float syncMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(syncMs) || syncMs < 0.0f)
        syncMs = 0.0f;
    if (syncMs > PL_POLY_SYNC_MAX_MS)
        syncMs = PL_POLY_SYNC_MAX_MS;
    if (syncMs <= 0.5f)
        syncMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncMs, memory_order_relaxed);
    if (fabsf(syncMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncMs, syncMs, memory_order_relaxed);
    /* WP-96b: Der Manual-Regler wirkt nur im Modus MANUAL. In OFF/AUTO nie
     * einen Rebuild ausloesen. */
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_MANUAL)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Betriebsart wechseln. Der Modus bestimmt, ob und welches Ziel
 * wirkt; jede Aenderung kann die wirksame Latenz aendern -> Rebuild. */
void pl_poly_swap_set_detector_sync_mode(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < PL_POLY_SYNC_OFF)
        mode = PL_POLY_SYNC_OFF;
    if (mode > PL_POLY_SYNC_MANUAL)
        mode = PL_POLY_SYNC_MANUAL;
    old = atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->detectorSyncMode, mode, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_detector_sync_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncMode,
                               memory_order_relaxed)
        : PL_POLY_SYNC_OFF;
}

/* WP-96b: Automatisches Ziel. Rebuild nur im AUTO-Modus und nur bei echter
 * Aenderung (> 0.25 ms); reine Profil-/Pitch-Min-Wechsel in OFF/MANUAL bleiben
 * damit rebuild-frei. */
void pl_poly_swap_set_detector_sync_auto_ms(PL_PolySwap* s, float autoMs)
{
    float old;
    if (s == NULL)
        return;
    if (!isfinite(autoMs) || autoMs < 0.0f)
        autoMs = 0.0f;
    if (autoMs > PL_POLY_SYNC_MAX_MS)
        autoMs = PL_POLY_SYNC_MAX_MS;
    if (autoMs <= 0.5f)
        autoMs = 0.0f;
    old = atomic_load_explicit(&s->detectorSyncAutoMs, memory_order_relaxed);
    if (fabsf(autoMs - old) <= 0.25f)
        return;
    atomic_store_explicit(&s->detectorSyncAutoMs, autoMs, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        == PL_POLY_SYNC_AUTO)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

float pl_poly_swap_get_detector_sync_auto_ms(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->detectorSyncAutoMs,
                               memory_order_relaxed)
        : 0.0f;
}

/* WP-96b: Freigabe fuer den aktiven Modus. Nur ein Wechsel ausserhalb von OFF
 * lohnt einen Rebuild; in OFF ist die Verzoegerung ohnehin 0. */
void pl_poly_swap_set_sync_active_for_mode(PL_PolySwap* s, int active)
{
    int old;
    if (s == NULL)
        return;
    active = active ? 1 : 0;
    old = atomic_load_explicit(&s->syncActiveForMode, memory_order_relaxed);
    if (old == active)
        return;
    atomic_store_explicit(&s->syncActiveForMode, active, memory_order_relaxed);
    if (atomic_load_explicit(&s->detectorSyncMode, memory_order_relaxed)
        != PL_POLY_SYNC_OFF)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_sync_active_for_mode(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->syncActiveForMode,
                               memory_order_relaxed)
        : 1;
}

/* WP-96 Teil B: Wet Attack Swell ist live-atomar (kein Rebuild, keine Latenz).
 * Der Spiegel wird von jeder neu gebauten Engine geerbt; die aktive Engine
 * erhaelt den Wert sofort. */
void pl_poly_swap_set_wet_attack_swell_ms(PL_PolySwap* s, float swellMs)
{
    if (s == NULL)
        return;
    if (!isfinite(swellMs) || swellMs < 0.0f)
        swellMs = 0.0f;
    if (swellMs > PL_POLY_SWELL_MAX_MS)
        swellMs = PL_POLY_SWELL_MAX_MS;
    if (swellMs <= 0.5f)
        swellMs = 0.0f;
    param_commit(s, param_store_f(s, &s->wetAttackSwellMs, swellMs));
}

float pl_poly_swap_get_wet_attack_swell_ms(const PL_PolySwap* s)
{
    return (s != NULL) ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->wetAttackSwellMs)
                       : 0.0f;
}

void pl_poly_swap_set_detector_driven(PL_PolySwap* s, int driven)
{
    if (s == NULL)
        return;
    driven = driven ? 1 : 0;
    param_commit(s, param_store_i(s, &s->detectorDriven, driven));
}

void pl_poly_swap_set_multires_short_fft(PL_PolySwap* s, int shortChoice)
{
    if (s == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    if (atomic_load_explicit(&s->multiResShortFft, memory_order_relaxed)
            == shortChoice)
        return;
    atomic_store_explicit(&s->multiResShortFft, shortChoice, memory_order_relaxed);
    /* Rebuild nur ausloesen, wenn Multi-Res aktiv bzw. gewuenscht ist. */
    if (atomic_load_explicit(&s->desiredMotor, memory_order_relaxed)
            == PL_VOICE_MOTOR_MULTIRES)
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_multires_short_fft(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->multiResShortFft,
                               memory_order_relaxed)
        : PL_MULTIRES_SHORT_AUTO;
}

void pl_poly_swap_set_multires_split_hz(PL_PolySwap* s, float splitHz)
{
    float clamped;
    if (s == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;
    param_commit(s, param_store_f(s, &s->multiResSplitHz, clamped));
}

float pl_poly_swap_get_multires_split_hz(const PL_PolySwap* s)
{
    return (s != NULL)
        ? PL_POLY_LOAD_RLX(&((PL_PolySwap*)s)->multiResSplitHz)
        : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

void pl_poly_swap_set_beatbox_bypass(PL_PolySwap* s, int mode)
{
    int old;
    if (s == NULL)
        return;
    if (mode < 0)
        mode = 0;
    if (mode > 1 + pl_beatbox_sep_model_count())
        mode = 1 + pl_beatbox_sep_model_count();
    old = atomic_load_explicit(&s->beatboxBypass, memory_order_relaxed);
    if (old == mode)
        return;
    atomic_store_explicit(&s->beatboxBypass, mode, memory_order_relaxed);
    /* Struktureller Umbau (Latenz 0 <-> +1024) NUR beim Wechsel zwischen
     * Aus (0) und An (>=1). Nativ <-> NN-Modelle laufen live im Audio-Thread
     * ueber pl_poly_engine_set_beatbox_bypass (kein Rebuild, keine Latenz). */
    if ((old == 0) != (mode == 0))
        atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_beatbox_bypass(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeBeatboxBypass,
                               memory_order_acquire)
        : 0;
}

void pl_poly_swap_set_formant_lookahead(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    int old;
    if (s == NULL)
        return;
    old = atomic_load_explicit(&s->formantLookahead, memory_order_relaxed);
    if (old == on)
        return;
    atomic_store_explicit(&s->formantLookahead, on, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->desiredSeq, 1u, memory_order_release);
}

int pl_poly_swap_get_formant_lookahead(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(
              &((PL_PolySwap*)s)->activeFormantLookahead,
              memory_order_acquire)
        : 0;
}

int pl_poly_swap_get_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->activeMotor,
                               memory_order_acquire)
        : PL_VOICE_MOTOR_VOCODER;
}

int pl_poly_swap_desired_motor(const PL_PolySwap* s)
{
    return (s != NULL)
        ? atomic_load_explicit(&((PL_PolySwap*)s)->desiredMotor,
                               memory_order_relaxed)
        : PL_VOICE_MOTOR_VOCODER;
}

/* Message-Thread-Service: baut in einer Schleife, bis Soll == Ist. Hoechstens
 * EIN Build pro Aufruf (nur ein pending-Slot); verbleibende Wuensche werden beim
 * naechsten Service abgearbeitet. Bei Fehlschlag bleibt der Wunsch bestehen
 * (builtSeq unveraendert, targetFft/Latenz unveraendert) und der naechste
 * Service-Versuch wiederholt ihn. Zwischenstaende werden uebersprungen, der
 * jeweils aktuelle Wunsch wird verwendet. */
static void run_build_service(PL_PolySwap* s)
{
    for (;;) {
        unsigned seq;
        int fft, os, motor;
        PL_PolyEngine* ne;
        uint32_t rHead, rTail;

        if (!s->prepared || !PL_POLY_LOAD_RLX(&s->enabled))
            return;
        if (atomic_load(&s->fadingFlag))
            return;
        if (atomic_load_explicit(&s->pending, memory_order_relaxed) != NULL)
            return;
        /* Retired-Ring nie volllaufen lassen: hoechstens CAP-1 offene
         * ausgemusterte Engines, damit der Audio-Thread nicht ueberschreibt. */
        rHead = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
        rTail = atomic_load_explicit(&s->retiredTail, memory_order_relaxed);
        if ((uint32_t)(rHead - rTail) >= (uint32_t)(PL_SWAP_RETIRED_CAP - 1))
            return;

        seq = atomic_load_explicit(&s->desiredSeq, memory_order_acquire);
        if (seq == atomic_load_explicit(&s->builtSeq, memory_order_relaxed))
            return;                          /* Soll == Ist */

        fft = atomic_load_explicit(&s->desiredFft, memory_order_relaxed);
        os  = atomic_load_explicit(&s->desiredOsamp, memory_order_relaxed);
        motor = atomic_load_explicit(&s->desiredMotor, memory_order_relaxed);

        /* Ein Build pro Service, auch wenn die (koalescierten) Wuensche wieder
         * auf die bereits gebaute Konfiguration zurueckfuehren (D2: genau ein
         * Build). Steady-State ohne neuen Wunsch kommt hier gar nicht an, weil
         * reconfigure() unveraenderte Wuensche dedupliziert. */
        ne = build_engine(s, fft, os, motor);
        if (ne == NULL) {
            /* Fehler: Wunsch + gemeldete Latenz bleiben unveraendert; der
             * naechste Service versucht es erneut. */
            return;
        }

        /* Build-Spiegel fortschreiben. Die GEMELDETE (aktive) Konfiguration
         * bleibt unveraendert, bis die neue Engine im Audio-Thread aktiviert
         * wird (nach vollstaendigem Priming). */
        s->fftSize     = fft;
        s->osamp       = os;
        s->targetFft   = fft;
        s->targetOsamp = os;
        atomic_store_explicit(&s->pendingFft, fft, memory_order_relaxed);
        atomic_store_explicit(&s->pendingOsamp, os, memory_order_relaxed);
        atomic_store_explicit(&s->pendingMotor, motor, memory_order_relaxed);
        atomic_store_explicit(&s->builtSeq, seq, memory_order_relaxed);
        atomic_store_explicit(&s->pending, ne, memory_order_release);
        return;                              /* ein Build pro Service */
    }
}

void pl_poly_swap_collect_garbage(PL_PolySwap* s)
{
    uint32_t head, tail;

    if (s == NULL)
        return;

    /* Alle ausgemusterten Instanzen freigeben (nur hier, NIE im Audio-Thread). */
    head = atomic_load_explicit(&s->retiredHead, memory_order_acquire);
    tail = atomic_load_explicit(&s->retiredTail, memory_order_relaxed);
    while (tail != head) {
        const uint32_t idx = tail & (PL_SWAP_RETIRED_CAP - 1u);
        PL_PolyEngine* r = atomic_load_explicit(&s->retiredRing[idx],
                                                memory_order_acquire);
        if (r != NULL)
            pl_poly_engine_destroy(&r);
        atomic_store_explicit(&s->retiredRing[idx], NULL,
                              memory_order_relaxed);
        tail++;
    }
    atomic_store_explicit(&s->retiredTail, tail, memory_order_release);

    /* Offene Wuensche bis Soll == Ist abarbeiten. */
    run_build_service(s);
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

static void swap_forward_dry_override(PL_PolyEngine* e, const float* ov,
                                      int ovLen, int pos, int n)
{
    if (e == NULL)
        return;
    if (ov != NULL && ovLen > pos) {
        int len = ovLen - pos;
        if (len > n)
            len = n;
        pl_poly_engine_set_dry_override(e, ov + pos, len);
    } else {
        pl_poly_engine_set_dry_override(e, NULL, 0);
    }
}

void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples)
{
    int pos, ch;
    const float* dryOv = NULL;
    int dryOvLen = 0;

    if (s == NULL)
        return;

    /* WP-114: Der Dry-Override gilt genau fuer diesen process()-Aufruf. */
    dryOv = s->dryOverride;
    dryOvLen = s->dryOverrideLen;
    s->dryOverride = NULL;
    s->dryOverrideLen = 0;

    if (!s->prepared || PL_POLY_ACTIVE_LOAD(s) == NULL || nSamples <= 0)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;

    atomic_store_explicit(&s->lastPrimeChunk, 0, memory_order_relaxed);

    /* Blockgranularer Parameter-Sync (Audio-Thread): wendet geaenderte
     * Spiegel einmal an (Leerlauf = 1 atomarer Load). */
    {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        if (act != NULL)
            swap_sync_params(s, act, &s->activeSeenGen, 0);
        if (s->fading != NULL)
            swap_sync_params(s, s->fading, &s->fadingSeenGen, 0);
        if (act != NULL) {
            int v;
            /* Beatbox-Modus nur live setzen, solange beide Seiten AN sind
             * (Nativ <-> NN); Aus <-> An laeuft ueber Rebuild/Crossfade. */
            {
                const int bbDesired =
                    PL_POLY_LOAD_RLX(&s->beatboxBypass);
                if (bbDesired != 0
                    && pl_poly_engine_get_beatbox_bypass(act) != 0)
                    pl_poly_engine_set_beatbox_bypass(act, bbDesired);
            }
            /* WP-46 S5: externen Faktor-Override einmal pro Block anwenden
             * (auch eine gerade aktivierte neue Engine erbt den Spiegel). */
            for (v = 0; v < PL_MAX_VOICES; v++)
                pl_poly_engine_set_voice_factor_override(act, v,
                    PL_POLY_LOAD_RLX(&s->ovrFactor[v]),
                    PL_POLY_LOAD_RLX(&s->ovrValid[v]));
        }
    }

    /* (1) Priming/Aktivierung nur, wenn kein Fade laeuft.
     *     - Priming wird ueber mehrere Callbacks verteilt (max. maxBlock
     *       Samples je Callback); die alte Engine bleibt bis zum Ende allein
     *       hoerbar.
     *     - Aktivierung (active_fft + gemeldete Latenz) und Crossfade-Start
     *       erfolgen ERST, wenn primeRemaining == 0 ist. */
    if (s->fading == NULL) {
        /* (1a) Neue Instanz aus pending uebernehmen und Priming beginnen. */
        if (s->priming == NULL) {
            PL_PolyEngine* pend =
                atomic_load_explicit(&s->pending, memory_order_acquire);
            if (pend != NULL) {
                int pf = atomic_load_explicit(&s->pendingFft, memory_order_relaxed);
                int po = atomic_load_explicit(&s->pendingOsamp, memory_order_relaxed);
                int pm = atomic_load_explicit(&s->pendingMotor, memory_order_relaxed);
                atomic_store_explicit(&s->pending, NULL, memory_order_relaxed);
                begin_priming(s, pend, pf, po, pm);
                /* Aktuelle Spiegel vor dem Primer uebernehmen. */
                swap_sync_params(s, pend, &s->primingSeenGen, 1);
            }
        }
        /* (1b) Catch-Up-Priming mit 2x-Block-Budget: in jedem Callback bis zu
         * 2 Haeppchen a maxBlock. Die Echtzeit rueckt um nSamples vor, der
         * Cursor um bis zu 2*nSamples -> Rueckstand schrumpft bis exakt 0. */
        if (s->priming != NULL) {
            const int unit = (nSamples < s->maxBlock) ? nSamples : s->maxBlock;
            int total = 0;
            int got;
            got = prime_step(s, unit);
            total += got;
            if (got == unit) {
                got = prime_step(s, unit);
                total += got;
            }
            atomic_store_explicit(&s->lastPrimeChunk, total,
                                  memory_order_relaxed);
            if (s->primeCursorAbs >= s->histAbs) {
                /* Priming lueckenlos bis zur Gegenwart -> aktivieren. */
                PL_PolyEngine* ne = s->priming;
                PL_PolyEngine* oldActive = PL_POLY_ACTIVE_LOAD(s);
                uint32_t prevGen = s->activeSeenGen;
                s->priming = NULL;
                atomic_store_explicit(&s->activeFft, s->primingFft,
                                      memory_order_release);
                atomic_store_explicit(&s->activeOsamp, s->primingOsamp,
                                      memory_order_release);
                atomic_store_explicit(&s->activeMotor, s->primingMotor,
                                      memory_order_release);
                atomic_store_explicit(&s->activeBeatboxBypass,
                                      s->primingBeatboxBypass,
                                      memory_order_release);
                atomic_store_explicit(&s->activeFormantLookahead,
                    pl_poly_engine_get_formant_lookahead(ne) ? 1 : 0,
                    memory_order_release);
                s->fading     = oldActive;
                s->fadingSeenGen = prevGen;
                s->fadeLen    = s->fadeSamples;
                s->fadePos    = 0;
                atomic_store_explicit(&s->fadingFlag, 1,
                                      memory_order_release);
                swap_sync_params(s, ne, &s->activeSeenGen, 1);
                pl_poly_engine_set_detected_f0(ne,
                    PL_POLY_LOAD_RLX(&s->detF0),
                    PL_POLY_LOAD_RLX(&s->detVoiced));
                atomic_store_explicit(&s->cachedLatency,
                    pl_poly_engine_get_latency(ne), memory_order_release);
                /* WP-32b: neue Engine mit Release veroeffentlichen. */
                PL_POLY_ACTIVE_STORE(s, ne);
            }
        }
    }

    /* (2) Roh-Eingang in die Historie (VOR einem In-Place-Write). */
    hist_push(s, in, nCh, nSamples);

    /* (3) Verarbeitung. */
    if (s->fading == NULL) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        swap_forward_dry_override(act, dryOv, dryOvLen, 0, nSamples);
        pl_poly_engine_process(act, in, out, nCh, nSamples);
        /* WP-100: Nur im Unison-Betrieb den Clone-Spiegel nachziehen; in
         * Off (1x) bleibt das Bestandsverhalten unveraendert. */
        if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF)
            sync_voice_mirror(s, act);
        poly_swap_diag_publish(s);
        return;
    }

    pos = 0;
    while (pos < nSamples) {
        int n = nSamples - pos;
        int i;
        const float* inSeg[PL_MAX_CHANNELS];
        float* aOut[PL_MAX_CHANNELS];
        float* bOut[PL_MAX_CHANNELS];

        if (n > s->maxBlock)
            n = s->maxBlock;

        for (ch = 0; ch < nCh; ch++) {
            inSeg[ch] = (in[ch] != NULL) ? in[ch] + pos : NULL;
            aOut[ch]  = s->scratchA[ch];
            bOut[ch]  = s->scratchB[ch];
        }
        /* Beide Engines verarbeiten das Segment (in-place-sicher, da in die
           Scratch-Puffer geschrieben wird und `in` noch roh ist). */
        {
            PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
            swap_forward_dry_override(act, dryOv, dryOvLen, pos, n);
            pl_poly_engine_process(act, inSeg, aOut, nCh, n);
        }
        swap_forward_dry_override(s->fading, dryOv, dryOvLen, pos, n);
        pl_poly_engine_process(s->fading, inSeg, bOut, nCh, n);

        for (i = 0; i < n; i++) {
            float t = (float)s->fadePos / (float)s->fadeLen;
            float sm;
            if (t > 1.0f) t = 1.0f;
            sm = t * t * (3.0f - 2.0f * t);          /* smoothstep */
            for (ch = 0; ch < nCh; ch++) {
                if (out[ch] != NULL)
                    out[ch][pos + i] = s->scratchA[ch][i] * sm
                                     + s->scratchB[ch][i] * (1.0f - sm);
            }
            if (s->fadePos < s->fadeLen)
                s->fadePos++;
        }
        pos += n;

        if (s->fadePos >= s->fadeLen) {
            /* Fade fertig: alte Engine in den lock-freien Retired-Ring legen
             * (Freigabe ausschliesslich im Message-Thread). */
            {
                const uint32_t head = atomic_load_explicit(
                    &s->retiredHead, memory_order_relaxed);
                atomic_store_explicit(
                    &s->retiredRing[head & (PL_SWAP_RETIRED_CAP - 1u)],
                    s->fading, memory_order_release);
                atomic_store_explicit(&s->retiredHead, head + 1u,
                                      memory_order_release);
            }
            s->fading = NULL;
            atomic_store_explicit(&s->fadingFlag, 0, memory_order_release);

            /* Rest des Blocks direkt mit der neuen Engine. */
            if (pos < nSamples) {
                const float* remIn[PL_MAX_CHANNELS];
                float* remOut[PL_MAX_CHANNELS];
                for (ch = 0; ch < nCh; ch++) {
                    remIn[ch]  = (in[ch] != NULL) ? in[ch] + pos : NULL;
                    remOut[ch] = (out[ch] != NULL) ? out[ch] + pos : NULL;
                }
                {
                    PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                    swap_forward_dry_override(act, dryOv, dryOvLen, pos,
                                              nSamples - pos);
                    pl_poly_engine_process(act, remIn, remOut, nCh,
                                           nSamples - pos);
                }
            }
            if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF) {
                PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
                sync_voice_mirror(s, act);
            }
            poly_swap_diag_publish(s);
            return;
        }
    }
    if (PL_POLY_LOAD_RLX(&s->unisonMode) != PL_UNISON_OFF) {
        PL_PolyEngine* act = PL_POLY_ACTIVE_LOAD(s);
        sync_voice_mirror(s, act);
    }
    poly_swap_diag_publish(s);
}

/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

#define PL_PS_DIAG_RETRY   ( 8 )

static int ps_nn_model_count(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return pl_formant_nn_model_count();
#else
    return PL_FNN_MODEL_COUNT;
#endif
}

static int ps_is_nn_model(int modelIdx)
{
    return (modelIdx >= 1 && modelIdx <= ps_nn_model_count()) ? 1 : 0;
}

/* Audio-Thread: schreibt den kompletten Diagnose-Snapshot unter dem Seqlock.
 * Alle Nutzfelder sind atomar (relaxed); die Ordnung liefert seq + Fence. */
static void poly_swap_diag_publish(PL_PolySwap* s)
{
    PL_PolySwapDiag* d;
    PL_PolyEngine* a;
    uint32_t seq;
    int i;

    if (s == NULL)
        return;
    d = &s->diag;
    a = PL_POLY_ACTIVE_LOAD(s);

    seq = atomic_load_explicit(&d->seq, memory_order_relaxed);
    atomic_store_explicit(&d->seq, seq + 1u, memory_order_relaxed);
    PL_FENCE_RELEASE();

    if (a != NULL) {
        atomic_store_explicit(&d->activeVoices,
                              pl_poly_engine_active_voices(a),
                              memory_order_relaxed);
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->voiceNote[i],
                pl_poly_engine_voice_note(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceState[i],
                pl_poly_engine_voice_state(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceFactor[i],
                pl_poly_engine_voice_factor(a, i), memory_order_relaxed);
            atomic_store_explicit(&d->voiceSmoothedFactor[i],
                pl_poly_engine_voice_smoothed_factor(a, i),
                memory_order_relaxed);
            atomic_store_explicit(&d->voiceBurstGain[i],
                pl_poly_engine_voice_burst_gain(a, i), memory_order_relaxed);
        }
        atomic_store_explicit(&d->lastWetRms,
            pl_poly_engine_last_wet_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->bbHarmRms,
            pl_poly_engine_bb_harm_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->bbPercRms,
            pl_poly_engine_bb_perc_rms(a), memory_order_relaxed);
        atomic_store_explicit(&d->agcGain,
            pl_poly_engine_agc_gain(a), memory_order_relaxed);
        atomic_store_explicit(&d->tbEnvPeak,
            pl_poly_engine_tb_env_peak(a), memory_order_relaxed);
        {
            float cents[PL_HUMANIZE_MAX_VOICES];
            float delay[PL_HUMANIZE_MAX_VOICES];
            float pct[PL_HUMANIZE_MAX_VOICES];
            float gain[PL_HUMANIZE_MAX_VOICES];
            for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
                cents[i] = 0.0f;
                delay[i] = 0.0f;
                pct[i] = 0.0f;
                gain[i] = 1.0f;
            }
            pl_poly_engine_get_humanize_telemetry(a, cents, delay, pct, gain);
            for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
                atomic_store_explicit(&d->humCents[i], cents[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humDelayMs[i], delay[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humFormantPct[i], pct[i],
                                      memory_order_relaxed);
                atomic_store_explicit(&d->humGain[i], gain[i],
                                      memory_order_relaxed);
            }
        }
        {
            PL_PolyVoiceCounters pc;
            memset(&pc, 0, sizeof(pc));
            pl_poly_engine_get_counters(a, &pc);
            atomic_store_explicit(&d->voicesProcessed, pc.voicesProcessed,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voicesSkippedIdle,
                                  pc.voicesSkippedIdle, memory_order_relaxed);
            atomic_store_explicit(&d->voicePrimeBlocks, pc.voicePrimeBlocks,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceFrames, pc.voiceFrames,
                                  memory_order_relaxed);
        }
        {
            float srcTmp[PL_LPC_ORDER];
            float fac = 1.0f;
            long long tm = 0;
            int act = 0;
            int n, k;
            memset(srcTmp, 0, sizeof(srcTmp));
            n = pl_poly_engine_get_formant_src_diag(a, srcTmp, PL_LPC_ORDER,
                                                    &fac, &tm, &act);
            if (n < 0) n = 0;
            if (n > PL_LPC_ORDER) n = PL_LPC_ORDER;
            for (k = 0; k < PL_LPC_ORDER; ++k)
                atomic_store_explicit(&d->srcK[k], srcTmp[k],
                                      memory_order_relaxed);
            atomic_store_explicit(&d->nSrcK, n, memory_order_relaxed);
            atomic_store_explicit(&d->formantFactor, fac,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->lpcTime, tm, memory_order_relaxed);
            atomic_store_explicit(&d->lpcActive, act, memory_order_relaxed);
        }
        atomic_store_explicit(&d->formantModel,
            pl_poly_engine_get_formant_model(a), memory_order_relaxed);
        atomic_store_explicit(&d->diagNnVoiced,
            PL_POLY_LOAD_RLX(&s->detVoiced), memory_order_relaxed);
        atomic_store_explicit(&d->sampleRate, s->sampleRate,
                              memory_order_relaxed);
    } else {
        atomic_store_explicit(&d->activeVoices, 0, memory_order_relaxed);
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->voiceNote[i], -1, memory_order_relaxed);
            atomic_store_explicit(&d->voiceState[i], PL_VOICE_IDLE,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceFactor[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceSmoothedFactor[i], 1.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->voiceBurstGain[i], 1.0f,
                                  memory_order_relaxed);
        }
        atomic_store_explicit(&d->lastWetRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->bbHarmRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->bbPercRms, 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->agcGain, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&d->tbEnvPeak, 0.0f, memory_order_relaxed);
        for (i = 0; i < PL_HUMANIZE_MAX_VOICES; ++i) {
            atomic_store_explicit(&d->humCents[i], 0.0f, memory_order_relaxed);
            atomic_store_explicit(&d->humDelayMs[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->humFormantPct[i], 0.0f,
                                  memory_order_relaxed);
            atomic_store_explicit(&d->humGain[i], 1.0f, memory_order_relaxed);
        }
        atomic_store_explicit(&d->voicesProcessed, 0ull, memory_order_relaxed);
        atomic_store_explicit(&d->voicesSkippedIdle, 0ull,
                              memory_order_relaxed);
        atomic_store_explicit(&d->voicePrimeBlocks, 0ull,
                              memory_order_relaxed);
        atomic_store_explicit(&d->voiceFrames, 0ull, memory_order_relaxed);
        for (i = 0; i < PL_LPC_ORDER; ++i)
            atomic_store_explicit(&d->srcK[i], 0.0f, memory_order_relaxed);
        atomic_store_explicit(&d->nSrcK, 0, memory_order_relaxed);
        atomic_store_explicit(&d->formantFactor, 1.0f, memory_order_relaxed);
        atomic_store_explicit(&d->lpcTime, 0, memory_order_relaxed);
        atomic_store_explicit(&d->lpcActive, 0, memory_order_relaxed);
        atomic_store_explicit(&d->formantModel, 0, memory_order_relaxed);
        atomic_store_explicit(&d->diagNnVoiced, 0, memory_order_relaxed);
        atomic_store_explicit(&d->sampleRate, s->sampleRate,
                              memory_order_relaxed);
    }

    PL_FENCE_RELEASE();
    atomic_store_explicit(&d->seq, seq + 2u, memory_order_release);
}

static int diag_read_int(const PL_PolySwap* s, const _Atomic int* p, int def)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt;
    int v = def;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        v = atomic_load_explicit(p, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
    return v;
}

static float diag_read_float(const PL_PolySwap* s, const _Atomic float* p,
                             float def)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt;
    float v = def;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        v = atomic_load_explicit(p, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
    return v;
}

typedef struct {
    float srcK[PL_LPC_ORDER];
    int nSrcK;
    float factor;
    long long lpcTime;
    int lpcActive;
    int formantModel;
    int voiced;
    double sampleRate;
} PSFormantSnap;

static void diag_read_formant(const PL_PolySwap* s, PSFormantSnap* out)
{
    const PL_PolySwapDiag* d = &s->diag;
    int attempt, k;
    memset(out, 0, sizeof(*out));
    out->factor = 1.0f;
    out->sampleRate = 48000.0;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        for (k = 0; k < PL_LPC_ORDER; ++k)
            out->srcK[k] = atomic_load_explicit(&d->srcK[k],
                                                memory_order_relaxed);
        out->nSrcK = atomic_load_explicit(&d->nSrcK, memory_order_relaxed);
        out->factor = atomic_load_explicit(&d->formantFactor,
                                           memory_order_relaxed);
        out->lpcTime = atomic_load_explicit(&d->lpcTime, memory_order_relaxed);
        out->lpcActive = atomic_load_explicit(&d->lpcActive,
                                              memory_order_relaxed);
        out->formantModel = atomic_load_explicit(&d->formantModel,
                                                 memory_order_relaxed);
        out->voiced = atomic_load_explicit(&d->diagNnVoiced,
                                           memory_order_relaxed);
        out->sampleRate = atomic_load_explicit(&d->sampleRate,
                                               memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

static void poly_swap_diag_get_humanize(const PL_PolySwap* s,
                                        float* outCents8,
                                        float* outDelayMs8,
                                        float* outFormantPct,
                                        float* outGain)
{
    const PL_PolySwapDiag* d;
    int attempt, v;

    if (outCents8 != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outCents8[v] = 0.0f;
    if (outDelayMs8 != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outDelayMs8[v] = 0.0f;
    if (outFormantPct != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outFormantPct[v] = 0.0f;
    if (outGain != NULL)
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) outGain[v] = 1.0f;
    if (s == NULL)
        return;
    d = &s->diag;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            if (outCents8 != NULL)
                outCents8[v] = atomic_load_explicit(&d->humCents[v],
                                                    memory_order_relaxed);
            if (outDelayMs8 != NULL)
                outDelayMs8[v] = atomic_load_explicit(&d->humDelayMs[v],
                                                      memory_order_relaxed);
            if (outFormantPct != NULL)
                outFormantPct[v] = atomic_load_explicit(&d->humFormantPct[v],
                                                        memory_order_relaxed);
            if (outGain != NULL)
                outGain[v] = atomic_load_explicit(&d->humGain[v],
                                                  memory_order_relaxed);
        }
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

static int poly_swap_compute_nn_internal(PL_PolySwap* s, const float* srcK,
                                         int nSrcK, float factor,
                                         long long lpcTime, int lpcActive,
                                         const PSFormantSnap* snap,
                                         float* nnK, int maxNnK)
{
    int i;
    if (srcK == NULL || nnK == NULL || !lpcActive
        || nSrcK < PL_PS_NN_K_COUNT || maxNnK < PL_PS_NN_K_COUNT)
        return 0;
    /* C3: > 54 kHz ist der NN-Kern nicht sicher -> UI zeigt Cepstrum-Fallback. */
    if (snap->sampleRate > PL_FNN_MAX_SAFE_SR) {
        for (i = 0; i < PL_PS_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
    if (!ps_is_nn_model(snap->formantModel)) {
        for (i = 0; i < PL_PS_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    while (atomic_exchange_explicit(&s->diagBusy, 1, memory_order_acquire)
           != 0) {
        /* UI-/Diagnose-Serialisierung; der Audio-Thread beruehrt das nie. */
    }
    {
        float pred[PL_PS_NN_K_COUNT];
        long long dt = (s->diagNnTime > 0) ? (lpcTime - s->diagNnTime) : 1;
        const float target = snap->voiced ? 1.0f : 0.0f;
        const double tauSec = (target > s->diagNnBlend) ? 0.015 : 0.035;
        const int modelIdx = snap->formantModel - 1;
        float coef, b;
        const double sr = (snap->sampleRate > 0.0) ? snap->sampleRate
                                                   : 48000.0;

        if (dt < 1) dt = 1;
        if (dt > 48000) dt = 48000;
        s->diagNnTime = lpcTime;
        if (!s->diagNnInit
            || s->diagNn.sampleRate != sr) {
            pl_formant_nn_init(&s->diagNn, sr, PL_FNN_SMOOTH_MS);
            s->diagNnInit = 1;
            s->diagNnModel = modelIdx;
            s->diagNnBlend = target;
        } else if (s->diagNnModel != modelIdx) {
            pl_formant_nn_set_model(&s->diagNn, modelIdx);
            s->diagNnModel = modelIdx;
        }
        pl_formant_nn_predict(&s->diagNn, srcK, factor, (int)dt, pred);
        coef = (float)(1.0 - exp(-(double)dt / (tauSec * sr)));
        s->diagNnBlend += (target - s->diagNnBlend) * coef;
        if (target == 0.0f && s->diagNnBlend < 1.0e-5f)
            s->diagNnBlend = 0.0f;
        else if (target == 1.0f && s->diagNnBlend > 1.0f - 1.0e-5f)
            s->diagNnBlend = 1.0f;
        b = s->diagNnBlend;
        for (i = 0; i < PL_PS_NN_K_COUNT; ++i)
            nnK[i] = (1.0f - b) * srcK[i] + b * pred[i];
    }
    atomic_store_explicit(&s->diagBusy, 0, memory_order_release);
    return PL_PS_NN_K_COUNT;
#else
    (void)s;
    (void)factor;
    (void)lpcTime;
    return 0;
#endif
}

int pl_poly_swap_active_voices(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0;
    return diag_read_int(s, &s->diag.activeVoices, 0);
}

int pl_poly_swap_voice_note(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return -1;
    return diag_read_int(s, &s->diag.voiceNote[v], -1);
}

int pl_poly_swap_voice_state(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return PL_VOICE_IDLE;
    return diag_read_int(s, &s->diag.voiceState[v], PL_VOICE_IDLE);
}

float pl_poly_swap_voice_factor(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 0.0f;
    return diag_read_float(s, &s->diag.voiceFactor[v], 0.0f);
}

float pl_poly_swap_voice_smoothed_factor(const PL_PolySwap* s, int v)
{
    if (s == NULL || v < 0 || v >= PL_MAX_VOICES)
        return 1.0f;
    return diag_read_float(s, &s->diag.voiceSmoothedFactor[v], 1.0f);
}

float pl_poly_swap_last_wet_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.lastWetRms, 0.0f);
}

float pl_poly_swap_bb_harm_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.bbHarmRms, 0.0f);
}

float pl_poly_swap_bb_perc_rms(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.bbPercRms, 0.0f);
}

float pl_poly_swap_agc_gain(const PL_PolySwap* s)
{
    if (s == NULL)
        return 1.0f;
    return diag_read_float(s, &s->diag.agcGain, 1.0f);
}

float pl_poly_swap_tb_env_peak(const PL_PolySwap* s)
{
    if (s == NULL)
        return 0.0f;
    return diag_read_float(s, &s->diag.tbEnvPeak, 0.0f);
}

float pl_poly_swap_voice_burst_gain(const PL_PolySwap* s, int voice)
{
    if (s == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    return diag_read_float(s, &s->diag.voiceBurstGain[voice], 1.0f);
}

void pl_poly_swap_get_counters(const PL_PolySwap* s, PL_PolyVoiceCounters* out)
{
    const PL_PolySwapDiag* d;
    int attempt;

    if (out == NULL)
        return;
    memset(out, 0, sizeof(*out));
    if (s == NULL)
        return;
    d = &s->diag;
    for (attempt = 0; attempt < PL_PS_DIAG_RETRY; ++attempt) {
        uint32_t seq1 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                             memory_order_acquire);
        uint32_t seq2;
        if ((seq1 & 1u) != 0u)
            continue;
        out->voicesProcessed = atomic_load_explicit(
            &d->voicesProcessed, memory_order_relaxed);
        out->voicesSkippedIdle = atomic_load_explicit(
            &d->voicesSkippedIdle, memory_order_relaxed);
        out->voicePrimeBlocks = atomic_load_explicit(
            &d->voicePrimeBlocks, memory_order_relaxed);
        out->voiceFrames = atomic_load_explicit(
            &d->voiceFrames, memory_order_relaxed);
        PL_FENCE_ACQUIRE();
        seq2 = atomic_load_explicit(&((PL_PolySwapDiag*)d)->seq,
                                    memory_order_acquire);
        if (seq1 == seq2)
            break;
    }
}

int pl_poly_swap_get_formant_diag(const PL_PolySwap* s, float* srcK,
                                  float* nnK, int maxK, float* factorOut)
{
    PSFormantSnap snap;
    int n, i, lim;

    if (s == NULL)
        return 0;
    diag_read_formant(s, &snap);
    if (srcK == NULL || maxK <= 0)
        n = 0;
    else {
        lim = maxK;
        if (lim > PL_LPC_ORDER)
            lim = PL_LPC_ORDER;
        n = snap.nSrcK;
        if (n > lim)
            n = lim;
        for (i = 0; i < n; ++i)
            srcK[i] = snap.srcK[i];
    }
    if (nnK != NULL && maxK > 0) {
        for (i = 0; i < maxK && i < PL_PS_NN_K_COUNT; ++i)
            nnK[i] = 0.0f;
        if (srcK != NULL && maxK >= PL_PS_NN_K_COUNT
            && n >= PL_PS_NN_K_COUNT && snap.lpcActive) {
            if (poly_swap_compute_nn_internal((PL_PolySwap*)s, srcK, n,
                    snap.factor, snap.lpcTime, snap.lpcActive, &snap,
                    nnK, maxK) > 0) {
                if (factorOut != NULL)
                    *factorOut = snap.factor;
            }
        }
    }
    return n;
}

int pl_poly_swap_get_formant_src_diag(const PL_PolySwap* s, float* srcK,
                                      int maxK, float* factorOut,
                                      long long* timeOut, int* activeOut)
{
    PSFormantSnap snap;
    int n, i, lim;

    if (factorOut != NULL) *factorOut = 1.0f;
    if (timeOut != NULL) *timeOut = 0;
    if (activeOut != NULL) *activeOut = 0;
    if (s == NULL || srcK == NULL || maxK <= 0)
        return 0;
    diag_read_formant(s, &snap);
    lim = maxK;
    if (lim > PL_LPC_ORDER)
        lim = PL_LPC_ORDER;
    n = snap.nSrcK;
    if (n > lim)
        n = lim;
    for (i = 0; i < n; ++i)
        srcK[i] = snap.srcK[i];
    if (factorOut != NULL) *factorOut = snap.factor;
    if (timeOut != NULL) *timeOut = snap.lpcTime;
    if (activeOut != NULL) *activeOut = snap.lpcActive;
    return n;
}

int pl_poly_swap_compute_formant_nn_diag(const PL_PolySwap* s,
                                         const float* srcK, int nSrcK,
                                         float factor, long long lpcTime,
                                         int lpcActive, float* nnK,
                                         int maxNnK)
{
    PSFormantSnap snap;
    if (s == NULL)
        return 0;
    diag_read_formant(s, &snap);
    return poly_swap_compute_nn_internal((PL_PolySwap*)s, srcK, nSrcK,
                                         factor, lpcTime, lpcActive, &snap,
                                         nnK, maxNnK);
}
