/*
 * PitchLab - Voice-Pool (Meilenstein P6, Polyphonie/Harmonisierung)
 *
 * Reines C. Die Engine-Algorithmik (sparta_pitch_shift.c) bleibt unangetastet;
 * hier liegt ausschliesslich die Stimmen-/Pool-Ebene darueber.
 *
 * Keine Allokation, kein Locking, kein Logging im Sample-Pfad. Allokation
 * findet ausschliesslich in `pl_voice_pool_prepare` (Nicht-Audio-Thread) statt.
 */

#include "pl_voice_pool.h"
#include "sparta_pitch_shift.h"
#include "pl_latency.h"
#include "pl_psync.h"    /* dritter Motor: pitch-synchrone FFT */
#include "pl_lpc.h"      /* WP-61: Anregung/Klangkoerper fuer den PSOLA-Motor */

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
#include "pl_formant_nn.h"   /* WP-75: Fallback-Vorhersage fuer die Anzeige */
#else
#include "pl_formant_weights.h" /* WP-103: nur PL_FNN_MODEL_COUNT (ohne Gewichte) */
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
    unsigned long long orderCounter;
    PL_Voice voices[PL_MAX_VOICES];
};

/* WP-114: ADSR-Bypass-Check (exakt die Legacy-Defaults). */
static int pool_env_values_are_default(float a, float d, float s, float r)
{
    return (a <= 0.5f && d <= 0.5f && s >= 99.5f
            && fabsf(r - 20.0f) <= 0.5f) ? 1 : 0;
}

static int pool_env_is_default(const PL_VoicePool* pool)
{
    if (pool == NULL)
        return 1;
    return pool_env_values_are_default(
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envAttackMs),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envDecayMs),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envSustainPct),
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envReleaseMs));
}

/* Rechnet die 1-Pol-/Linear-Koeffizienten neu, sobald sich die Parameter
 * geaendert haben. Laeuft im Audio-Thread nur einmal je Aenderung. */
static void pool_env_refresh(PL_VoicePool* pool)
{
    const unsigned gen = (unsigned)PL_ATOMIC_LOAD_RLX(&pool->envGen);
    float a, d, s, r;
    double sr;

    if (pool->envSeenGen == gen)
        return;
    a = PL_ATOMIC_LOAD_RLX(&pool->envAttackMs);
    d = PL_ATOMIC_LOAD_RLX(&pool->envDecayMs);
    s = PL_ATOMIC_LOAD_RLX(&pool->envSustainPct);
    r = PL_ATOMIC_LOAD_RLX(&pool->envReleaseMs);
    pool->envCachedA = a;
    pool->envCachedD = d;
    pool->envCachedS = s;
    pool->envCachedR = r;
    pool->envIsDefault = pool_env_values_are_default(a, d, s, r);
    sr = (pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;
    {
        const double attackMs = (a > 5.0f) ? (double)a : 5.0;
        const double attackSamples = attackMs * 0.001 * sr;
        pool->envAttackInc = (float)(1.0 / ((attackSamples > 1.0)
                                            ? attackSamples : 1.0));
    }
    {
        const double tauMs = ((d > 0.5f) ? (double)d : 1.0) / 3.0;
        pool->envDecayCoef =
            (float)(1.0 - exp(-1.0 / (tauMs * 0.001 * sr)));
        if (!(pool->envDecayCoef > 0.0f))
            pool->envDecayCoef = 1.0f;
    }
    pool->envSustainCoef =
        (float)(1.0 - exp(-1.0 / (0.010 * sr)));
    if (!(pool->envSustainCoef > 0.0f))
        pool->envSustainCoef = 1.0f;
    {
        const double relMs = (r > 0.5f) ? (double)r : 20.0;
        const double tauMs = relMs / 4.6;
        pool->envReleaseCoef =
            (float)(1.0 - exp(-1.0 / (tauMs * 0.001 * sr)));
        if (!(pool->envReleaseCoef > 0.0f))
            pool->envReleaseCoef = 1.0f;
    }
    pool->envSustain01 = (float)((s <= 0.0f) ? 0.0
                                 : ((s >= 100.0f) ? 1.0 : (double)s * 0.01));
    pool->envSeenGen = gen;
}

/* Ein Sample der ADSR-Envelope im ACTIVE-Zustand. */
static void voice_env_active_step(PL_VoicePool* pool, PL_Voice* vo)
{
    const float sustain = pool->envSustain01;

    switch (vo->envStage) {
    case PL_ENV_RETRIGGER_DIP:
        vo->gain -= vo->envRelStep;
        if (vo->gain <= 0.0f) {
            vo->gain = 0.0f;
            vo->envStage = PL_ENV_ATTACK;
        }
        break;
    case PL_ENV_ATTACK:
        if (pool->envCachedA > 0.5f) {
            vo->gain += pool->envAttackInc;
            if (vo->gain < 1.0f)
                break;
            vo->gain = 1.0f;
        } else {
            if (vo->gain < 1.0f) {
                vo->gain += vo->gainInc;
                if (vo->gain > 1.0f)
                    vo->gain = 1.0f;
            }
            if (vo->gain < 1.0f)
                break;
        }
        if (pool->envCachedD > 0.5f && sustain < 0.999f) {
            vo->envStage = PL_ENV_DECAY;
        } else {
            vo->envStage = PL_ENV_SUSTAIN;
            if (sustain >= 0.999f)
                vo->gain = 1.0f;
        }
        break;
    case PL_ENV_DECAY:
        vo->gain += pool->envDecayCoef * (sustain - vo->gain);
        if (fabsf(vo->gain - sustain) < 1.0e-4f) {
            vo->gain = sustain;
            vo->envStage = PL_ENV_SUSTAIN;
        }
        break;
    case PL_ENV_SUSTAIN:
        if (fabsf(vo->gain - sustain) > 1.0e-6f) {
            vo->gain += pool->envSustainCoef * (sustain - vo->gain);
            if (fabsf(vo->gain - sustain) < 1.0e-5f)
                vo->gain = sustain;
        } else {
            vo->gain = sustain;
        }
        break;
    case PL_ENV_LEGACY:
    default:
        vo->envStage = PL_ENV_SUSTAIN;
        break;
    }
    if (vo->gain < 0.0f) vo->gain = 0.0f;
    if (vo->gain > 1.0f) vo->gain = 1.0f;
}

/* Startet die Release-Phase. Bei aktivem ADSR wird die Linie/Exponent-
 * Konstante der Stimme festgehalten; gehaltene Voices und Default-ADSR
 * bleiben exakt auf dem Legacy-Pfad (20-ms-releaseInc). */
static void voice_begin_release(PL_VoicePool* pool, PL_Voice* vo)
{
    if (pool == NULL || vo == NULL)
        return;
    /* WP-119: Die vor dem Release aktive ADSR-Stufe immer merken, bevor
     * envStage ueberschrieben wird (auch wenn ADSR-Parameter mitten im
     * Release wechseln). */
    if (vo->envStage != PL_ENV_RELEASE) vo->envPreRelStage = vo->envStage;
    if (!vo->isHeldVoice && !pool_env_is_default(pool)) {
        const float relMs =
            PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envReleaseMs);
        double totalSamples = (double)relMs * 1.15 * 0.001
                              * pool->sampleRate;
        if (totalSamples < 1.0)
            totalSamples = 1.0;
        vo->envStage = PL_ENV_RELEASE;
        vo->envRelStart = vo->gain;
        vo->envRelStep = (vo->gain > 0.0f)
            ? (float)((double)vo->gain / totalSamples) : 0.0f;
    }
}

/* WP-119: Sample-genaues Re-Attach-Fenster (15 ms, skalenabhaengig zur
 * Samplerate). Begrenzt auf mindestens 1 Sample. */
static int pool_reattach_max_samples(const PL_VoicePool* pool)
{
    const double sr = (pool != NULL && pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;
    const int n = (int)((double)PL_SAME_NOTE_REATTACH_MS * 0.001 * sr + 0.5);
    return (n > 0) ? n : 1;
}

/* WP-119: prueft, ob eine ausklingende Stimme derselben Note noch innerhalb
 * des nahtlosen Wiederaufnahme-Fensters liegt und hoerbar laeuft. */
static int voice_can_reattach_same_note(const PL_VoicePool* pool, const PL_Voice* vo, int note,
                                        int maxRelSamples)
{
    if (pool == NULL || vo == NULL) return 0;
    return (vo->state == PL_VOICE_RELEASING && vo->note == note &&
            vo->releaseSamples <= maxRelSamples && vo->gain > 1.0e-4f)
               ? 1
               : 0;
}

/* WP-119: holt eine kurzzeitig in PL_VOICE_RELEASING befindliche Stimme
 * derselben Note bruchlos in denselben Slot zurueck (kein DSP-Reset, kein
 * Priming, kein Humanizer-Retrigger). Gilt auch bei aktivem Per-Voice-ADSR:
 * die Envelope setzt an der vor Note-Off aktiven Stufe nahtlos fort. */
static void voice_reattach_releasing(const PL_VoicePool* pool, PL_Voice* vo, int vel, float factor)
{
    if (vo->gain < 0.0f) vo->gain = 0.0f;
    if (vo->gain > 1.0f) vo->gain = 1.0f;
    vo->state = PL_VOICE_ACTIVE;
    vo->primeRemaining = 0;
    vo->factor = factor;
    vo->pendingFactor = factor;
    vo->velocity = vel;
    vo->pendingVelocity = vel;
    vo->polyAftertouch = 0.0f;
    vo->isHeldVoice = 0;
    vo->pendingIsHeldVoice = 0;
    vo->releaseAgeMs = 0.0f;
    vo->releaseSamples = 0;
    /* Kurze 10-ms-Anticlick-Rampe statt 85-ms-Kaltstart, falls der Pegel
     * waehrend einer 1..15-ms-Luecke bereits leicht abgefallen ist. */
    vo->gainInc = (pool->primeFadeInc > 0.0f) ? pool->primeFadeInc : vo->attackInc;
    /* Aktives Per-Voice-ADSR nahtlos fortsetzen (ATTACK/DECAY/SUSTAIN). */
    if (vo->envStage == PL_ENV_RELEASE) {
        if (vo->envPreRelStage == PL_ENV_ATTACK || vo->envPreRelStage == PL_ENV_DECAY ||
            vo->envPreRelStage == PL_ENV_SUSTAIN) {
            vo->envStage = vo->envPreRelStage;
        } else {
            vo->envStage = PL_ENV_SUSTAIN;
        }
    } else if (vo->envStage == PL_ENV_LEGACY) {
        vo->envStage = PL_ENV_SUSTAIN;
    }
    vo->envRelStart = 0.0f;
    vo->envRelStep = 0.0f;
}

/* WP-114d: startet einen klickfreien Re-Attack auf einer bereits klingenden
 * Harmony-Stimme. Pitch/Faktor bleiben unberuehrt, damit Glide weiterlaeuft. */
static void voice_trigger_harmony_reattack(const PL_VoicePool* pool,
                                           PL_Voice* vo)
{
    const float aMs =
        PL_ATOMIC_LOAD_RLX(&((PL_VoicePool*)pool)->envAttackMs);
    const double sr = (pool->sampleRate > 0.0) ? pool->sampleRate : 48000.0;

    if (vo == NULL)
        return;
    vo->isHeldVoice = 0;
    vo->pendingIsHeldVoice = 0;
    if (aMs > 0.5f) {
        const double attackMs = (aMs > 5.0f) ? (double)aMs : 5.0;
        double attackSamples = attackMs * 0.001 * sr;
        float attackInc = (float)(1.0 / ((attackSamples > 1.0)
                                          ? attackSamples : 1.0));
        if (vo->gain <= 0.05f) {
            /* Already faded out (e.g. Sustain = 0 %): attack immediately,
             * no dip delay. */
            vo->envStage = PL_ENV_ATTACK;
            vo->gainInc = attackInc;
        } else {
            /* 15 ms smooth dip to 0.0, then attack from 0.0. */
            const double dipSamples = 0.015 * sr;
            vo->envStage = PL_ENV_RETRIGGER_DIP;
            vo->envRelStep = (dipSamples > 1.0)
                ? (float)((double)vo->gain / dipSamples) : vo->gain;
            vo->gainInc = attackInc;
        }
    } else {
        /* Percussive/plucked synth (Attack <= 0.5 ms): fast 5 ms anti-click
         * ramp from the current level up to 1.0, then Decay/Sustain. */
        vo->envStage = PL_ENV_ATTACK;
        vo->gainInc = (float)(1.0 / (0.005 * sr));
    }
    vo->envRelStart = 0.0f;
}

/* Wirksame Stimmenzahl: der gewuenschte Parameterwert maxVoices, zusaetzlich
 * durch die optionale harte Obergrenze (WP-46) begrenzt. 0 = neutral. Jede
 * Audio-Funktion laedt den Wert EINMAL in eine lokale Kopie (konsistente
 * Schleifengrenzen innerhalb der Funktion). Kein Lock, keine Allokation. */
static int pool_effective_max(const PL_VoicePool* pool)
{
    int mv   = PL_ATOMIC_LOAD_RLX(&pool->maxVoices);
    int ceil = PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling);

    if (ceil > 0 && ceil < mv)
        mv = ceil;
    if (mv < 1)
        mv = 1;
    return mv;
}

/* Paket I.4: wirksame LPC-Ordnung. NN-Formantmodelle sind auf Ordnung 64
 * kalibriert und brauchen den vollen Vektor; sobald im Preserve-Modus ein
 * NN-Modell aktiv ist, wird hart auf 64 gesperrt. Classic LPC (Modell 0)
 * respektiert weiterhin die Nutzer-Ordnung 4..64. */
/* WP-103: Anzahl der NN-Modelle in der Choice-Tabelle (0 = Classic LPC,
 * 1..nnCount = NN-Modelle, nnCount + 1 = Cepstrum LPC). */
static int voice_pool_nn_model_count(void)
{
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    return pl_formant_nn_model_count();
#else
    return PL_FNN_MODEL_COUNT;
#endif
}

static int voice_pool_is_nn_model(int modelIdx)
{
    return (modelIdx >= 1 && modelIdx <= voice_pool_nn_model_count()) ? 1 : 0;
}

int pl_voice_pool_formant_cepstrum_index(void)
{
    return voice_pool_nn_model_count() + 1;
}

/* Paket I.4: wirksame LPC-Ordnung. Bei aktivem Formant-NN-Modell ist das
 * Eingangs-k fest auf 64 trainiert - der Regler wird dann auf PL_LPC_ORDER
 * hochgezogen (Classic LPC und Cepstrum LPC folgen der gewaehlten Ordnung). */
static int voice_pool_effective_lpc_order(const PL_VoicePool* pool)
{
    if (pool == NULL)
        return PL_LPC_ORDER;
    if (pool->formantMode == SPARTA_PITCH_SHIFT_FORMANT_PRESERVE
        && voice_pool_is_nn_model(pool->formantModel)
        && !(pool->sampleRate > PL_FNN_MAX_SAFE_SR))
        return PL_LPC_ORDER;
    return pool->lpcOrder;
}

/* ------------------------------------------------------------------------- */
/*                        Deterministische Dekorrelation                       */
/* ------------------------------------------------------------------------- */

/* Fester Allpass-Koeffizient aus der Stimmen-ID (KEIN Zufall -> T7/P5
 * Determinismus bleibt erhalten). Es gibt keine Carrier-Stimme mehr; jede
 * Stimme ist eine gespielte Note. Koeffizienten fuer 0..PL_MAX_VOICES-1:
 * Stimme 0 = 0.22 (entspricht der frueheren ersten Harmoniestimme), monoton
 * +0.06, immer < 1 (stabil). */
static float ap_coef_for(int voice)
{
    if (voice < 0)
        return 0.0f;
    if (voice < 8)
        return 0.22f + 0.06f * (float)voice;   /* 0.22..0.64: bit-identisch fuer 0..7 */
    return 0.67f + 0.03f * (float)(voice - 8); /* 0.67..0.88: stabil < 1.0 fuer 8..15 */
}

static float compute_vel_gain(int velocity, float depth01)
{
    float vn, d;
    if (!isfinite(depth01) || depth01 <= 0.0f)
        return 1.0f;
    d = (depth01 > 1.0f) ? 1.0f : depth01;
    if (velocity < 1)   velocity = 1;
    if (velocity > 127) velocity = 127;
    vn = (float)velocity / 127.0f;
    return (1.0f - d) + d * (vn * vn);
}

/* Equal-Power-Pan-Gains einer Position pos in [-1,1] (nur stereo). */
static void pan_gains_from_pos(const PL_VoicePool* pool, float pos,
                               float out[PL_MAX_CHANNELS])
{
    int ch;
    if (pool->nChannels < 2) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            out[ch] = 1.0f;
        return;
    }
    if (pos < -1.0f) pos = -1.0f;
    if (pos >  1.0f) pos =  1.0f;
    {
        const float ang = (pos + 1.0f) * 0.78539816f; /* (pos+1)*pi/4 */
        out[0] = cosf(ang);
        out[1] = sinf(ang);
    }
}

/* Setzt alle Stimmen mittig (Ausgangszustand). */
static void pan_center_all(PL_VoicePool* pool)
{
    int v, ch;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            vo->panGain[ch]       = (pool->nChannels < 2) ? 1.0f : 0.70710678f;
            vo->panTargetGain[ch] = (pool->nChannels < 2) ? 1.0f : 0.70710678f;
        }
    }
}

static void voice_reset_all_factors(PL_Voice* vo, float factor)
{
    if (vo == NULL)
        return;
    vo->appliedFactor = factor;   /* Paket I.4: Telemetrie-Spiegel */
    if (vo->engine != NULL)
        sparta_pitchShift_resetFactor(vo->engine, factor);
    if (vo->psola != NULL)
        pl_psola_voice_reset_factor(vo->psola, factor);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_reset_factor(vo->psolaLpc, factor);
    if (vo->psync != NULL)
        pl_psync_reset_factor((PL_Psync*)vo->psync, factor);
    if (vo->psyncLpc != NULL)
        pl_psync_reset_factor((PL_Psync*)vo->psyncLpc, factor);
    if (vo->wsola != NULL)
        pl_wsola_voice_reset_factor(vo->wsola, factor);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_reset_factor(vo->wsolaLpc, factor);
    if (vo->multires != NULL)
        pl_multires_voice_reset_factor(vo->multires, factor);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_reset_factor(vo->multiresLpc, factor);
}

/* Setzt alle DSP-Puffer und Formant-Zustaende einer Stimme sauber auf null
 * zurueck (allokationsfrei, Audio-Thread). Laeuft bei MIDI Note-On auf einer
 * zuvor benutzten Stimme sowie beim Abschluss eines Voice-Steals. */
static void voice_reset_dsp_state(const PL_VoicePool* pool, PL_Voice* vo,
                                  float factor)
{
    int modeActive;
    int sharedFull;

    if (pool == NULL || vo == NULL)
        return;

    memset(vo->outFIFO, 0, sizeof(vo->outFIFO));
    memset(vo->apX1, 0, sizeof(vo->apX1));
    memset(vo->apY1, 0, sizeof(vo->apY1));
    memset(vo->lpcResid, 0, sizeof(vo->lpcResid));
    memset(vo->lpcOut, 0, sizeof(vo->lpcOut));

    if (vo->psola != NULL)
        pl_psola_voice_reset(vo->psola);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_reset(vo->psolaLpc);
    if (vo->psync != NULL)
        pl_psync_reset((PL_Psync*)vo->psync);
    if (vo->psyncLpc != NULL)
        pl_psync_reset((PL_Psync*)vo->psyncLpc);
    if (vo->wsola != NULL)
        pl_wsola_voice_reset(vo->wsola);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_reset(vo->wsolaLpc);
    if (vo->multires != NULL)
        pl_multires_voice_reset(vo->multires);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_reset(vo->multiresLpc);
    /* WP-101b: auch der Phase Vocoder wird zurueckgesetzt. Sonst kollidiert
     * bei schnellem Re-Trigger/Steal der alte gInFIFO-/gOutputAccum-Zustand
     * mit der neuen Note (Klick). reset() ist allokations- und lockfrei und
     * erhaelt Hop-Offset sowie Formant-Einstellungen. */
    if (vo->engine != NULL)
        sparta_pitchShift_reset(vo->engine);
    if (vo->lpc != NULL)
        pl_lpc_reset((PL_Lpc*)vo->lpc);

    /* WP-101b: Eingangsblende neu scharf schalten. */
    vo->inFadePos = 0;

    vo->directWasRun = 0;
    vo->directHasRun = 0;
    vo->directWarm = 0;
    vo->lpcWasRun = 0;
    vo->lpcHasRun = 0;
    vo->removeGain = 0.0f;
    vo->warmInRms = 0.0f;
    vo->warmPathRms = 0.0f;
    vo->lastActiveFormant = 0;

    modeActive = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(pool->formantMode)
                 || (pool->formantMode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    sharedFull = (pool->lpcShared != NULL)
                 && pl_lpc_shared_window_full(pool->lpcShared);
    if (modeActive && sharedFull) {
        /* Gemeinsame Analyse laeuft bereits: direkt auf dem LPC-Pfad starten
         * (formantWarm == -1 haelt btgt auf 0.0f, ohne 200 ms Vorlauf). */
        vo->formantBlend = 0.0f;
        vo->formantWarm = -1;
    } else {
        vo->formantBlend = 1.0f;
        vo->formantWarm = 0;
    }

    voice_reset_all_factors(vo, factor);
}

static void voice_apply_glide_ms(PL_Voice* vo, float ms)
{
    if (vo == NULL)
        return;
    if (vo->engine != NULL)
        sparta_pitchShift_setSmoothingTimeSec(vo->engine, (double)ms * 0.001);
    if (vo->psola != NULL)
        pl_psola_voice_set_glide_ms(vo->psola, ms);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_set_glide_ms(vo->psolaLpc, ms);
    if (vo->psync != NULL)
        pl_psync_set_glide_ms((PL_Psync*)vo->psync, ms);
    if (vo->psyncLpc != NULL)
        pl_psync_set_glide_ms((PL_Psync*)vo->psyncLpc, ms);
    if (vo->wsola != NULL)
        pl_wsola_voice_set_glide_ms(vo->wsola, ms);
    if (vo->wsolaLpc != NULL)
        pl_wsola_voice_set_glide_ms(vo->wsolaLpc, ms);
    if (vo->multires != NULL)
        pl_multires_voice_set_glide_ms(vo->multires, ms);
    if (vo->multiresLpc != NULL)
        pl_multires_voice_set_glide_ms(vo->multiresLpc, ms);
}

/* ------------------------------------------------------------------------- */
/*                             Lifecycle                                     */
/* ------------------------------------------------------------------------- */

PL_VoicePool* pl_voice_pool_create(void)
{
    PL_VoicePool* pool = (PL_VoicePool*)calloc(1, sizeof(PL_VoicePool));
    int v;

    if (pool == NULL)
        return NULL;

    pool->sampleRate = 48000.0;
    pool->nChannels  = 1;
    PL_ATOMIC_STORE_RLX(&pool->maxVoices, 4);
    /* WP-46: Default ist NEUTRAL (nur maxVoices wirkt, wie bisher). */
    PL_ATOMIC_STORE_RLX(&pool->voiceCeiling, 0);
    pool->fftSize    = PL_POLY_FFT_SIZE;
    pool->osamp      = PL_POLY_OSAMP;
    pool->psyncWindowMs = 40;
    pool->multiResShortFft = PL_MULTIRES_SHORT_AUTO;
    pool->multiResSplitHz  = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    pool->glideMs    = 80.0f;
    /* WP-92: Default Off -> identisches Verhalten wie vor dem Paket. */
    pool->portamentoMode = PL_PORTAMENTO_OFF;
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
    /* WP-100: Default Off (1x); Reconciler-Zustand neutral. */
    PL_ATOMIC_STORE_RLX(&pool->unisonMode, PL_UNISON_OFF);
    pool->lastReconcileMode = PL_UNISON_OFF;
    pool->lastReconcileMaxV = 4;
    pool->unisonFillTimerMs = 0.0f;
    pool->unisonFillPending = 0;
    pool->spread     = 0.0f;
    pool->phaseLock  = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    pool->formantMode = SPARTA_PITCH_SHIFT_FORMANT_DEFAULT;
    pool->formantModel = 0;
    pool->formantShift = 1.0;
    pool->formantMix   = 1.0;
    pool->lpcOrder     = PL_LPC_ORDER;
    pool->lpcShared    = NULL;
    pool->panCoef    = 0.0f;
    PL_ATOMIC_STORE_RLX(&pool->velocityDepth, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->aftertouchMode, PL_AFTERTOUCH_OFF);
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    pool->atCoef     = 0.0f;
    pool->exprCoef   = 0.0f;
    PL_ATOMIC_STORE_RLX(&pool->envAttackMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->envDecayMs, 0.0f);
    PL_ATOMIC_STORE_RLX(&pool->envSustainPct, 100.0f);
    PL_ATOMIC_STORE_RLX(&pool->envReleaseMs, 20.0f);
    PL_ATOMIC_STORE_RLX(&pool->envGen, 1);
    PL_ATOMIC_STORE_RLX(&pool->harmonyEnvEnabled, 0);
    pool->envSeenGen = 0u;
    pool->envIsDefault = 1;
    pool->envCachedA = 0.0f;
    pool->envCachedD = 0.0f;
    pool->envCachedS = 100.0f;
    pool->envCachedR = 20.0f;
    pool->envAttackInc = 1.0f;
    pool->envDecayCoef = 0.0f;
    pool->envSustainCoef = 0.0f;
    pool->envReleaseCoef = 0.0f;
    pool->envSustain01 = 1.0f;
    pool->orderCounter = 0;

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->engine = NULL;
        vo->note = -1;
        vo->pendingNote = -1;
        vo->factor = 1.0f;
        vo->pendingFactor = 1.0f;
        vo->startFactor = 1.0f;
        vo->pendingStartFactor = 1.0f;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = 1.0f;
        vo->pendingGlideCurMidi = -1.0f;
        vo->appliedFactor = 1.0f;
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;   /* WP-46 S5: Default neutral */
        vo->state = PL_VOICE_IDLE;
        vo->primeRemaining = 0;
        vo->gain = 0.0f;
        vo->startOrder = 0;
        vo->apCoef = ap_coef_for(v);
        vo->isClone = 0;
        vo->pendingIsClone = 0;
        vo->unisonRank = 0;
        vo->pendingUnisonRank = 0;
        vo->formantBlend = 1.0f;   /* Fix WP-48: Start im Direktpfad */
        vo->formantWarm = 0;
        vo->warmInRms = 0.0f;      /* Fix WP-72: Pegel-Einmessung */
        vo->warmPathRms = 0.0f;
        vo->removeGain = 0.0f;     /* WP-75: Pegelausgleich "entfernen" */
        vo->lpcWasRun = 0;
        vo->lpcHasRun = 0;
        vo->directWarm = 0;
        vo->directWasRun = 0;
        vo->directHasRun = 0;
        vo->lastActiveFormant = 0;
        vo->velocity = 127;
        vo->pendingVelocity = 127;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        vo->activeAgeMs = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->envStage = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
    }
    pan_center_all(pool);
    return pool;
}

void pl_voice_pool_destroy(PL_VoicePool** pool)
{
    int v;
    if (pool == NULL || *pool == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if ((*pool)->voices[v].engine != NULL)
            sparta_pitchShift_destroy(&(*pool)->voices[v].engine);
        if ((*pool)->voices[v].psync != NULL)
            pl_psync_destroy((PL_Psync**)&(*pool)->voices[v].psync);
        if ((*pool)->voices[v].psyncLpc != NULL)
            pl_psync_destroy((PL_Psync**)&(*pool)->voices[v].psyncLpc);
        if ((*pool)->voices[v].psola != NULL)
            pl_psola_voice_destroy(&(*pool)->voices[v].psola);
        if ((*pool)->voices[v].psolaLpc != NULL)
            pl_psola_voice_destroy(&(*pool)->voices[v].psolaLpc);
        if ((*pool)->voices[v].wsola != NULL)
            pl_wsola_voice_destroy(&(*pool)->voices[v].wsola);
        if ((*pool)->voices[v].wsolaLpc != NULL)
            pl_wsola_voice_destroy(&(*pool)->voices[v].wsolaLpc);
        if ((*pool)->voices[v].multires != NULL)
            pl_multires_voice_destroy(&(*pool)->voices[v].multires);
        if ((*pool)->voices[v].multiresLpc != NULL)
            pl_multires_voice_destroy(&(*pool)->voices[v].multiresLpc);
        if ((*pool)->voices[v].lpc != NULL)
            pl_lpc_destroy((PL_Lpc**)&(*pool)->voices[v].lpc);
    }
    if ((*pool)->lpcShared != NULL)
        pl_lpc_shared_destroy(&(*pool)->lpcShared);
    free(*pool);
    *pool = NULL;
}

void pl_voice_pool_set_motor(PL_VoicePool* pool, int motor)
{
    if (pool == NULL)
        return;
    if (motor < PL_VOICE_MOTOR_VOCODER || motor > PL_VOICE_MOTOR_MULTIRES)
        motor = PL_VOICE_MOTOR_VOCODER;
    pool->motor = motor;
}

int pl_voice_pool_get_motor(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->motor : PL_VOICE_MOTOR_VOCODER;
}

void pl_voice_pool_set_psync_window_ms(PL_VoicePool* pool, int windowMs)
{
    if (pool == NULL)
        return;
    if (windowMs < 1) windowMs = 1;
    if (windowMs > 1000) windowMs = 1000;
    pool->psyncWindowMs = windowMs;
}

int pl_voice_pool_get_psync_window_ms(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->psyncWindowMs : 40;
}

void pl_voice_pool_set_multires_short_fft(PL_VoicePool* pool, int shortChoice)
{
    if (pool == NULL)
        return;
    if (shortChoice < PL_MULTIRES_SHORT_AUTO) shortChoice = PL_MULTIRES_SHORT_AUTO;
    if (shortChoice > PL_MULTIRES_SHORT_MAX)  shortChoice = PL_MULTIRES_SHORT_MAX;
    pool->multiResShortFft = shortChoice;
}

int pl_voice_pool_get_multires_short_fft(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->multiResShortFft : PL_MULTIRES_SHORT_AUTO;
}

void pl_voice_pool_set_multires_split_hz(PL_VoicePool* pool, float splitHz)
{
    int v;
    float clamped;

    if (pool == NULL)
        return;
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        clamped = PL_MULTIRES_DEFAULT_SPLIT_HZ;
    else if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        clamped = PL_MULTIRES_MIN_SPLIT_HZ;
    else if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        clamped = PL_MULTIRES_MAX_SPLIT_HZ;
    else
        clamped = splitHz;

    if (fabsf(clamped - pool->multiResSplitHz) <= 0.5f)
        return;
    pool->multiResSplitHz = clamped;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].multires != NULL)
            pl_multires_voice_set_split_hz(pool->voices[v].multires, clamped);
        if (pool->voices[v].multiresLpc != NULL)
            pl_multires_voice_set_split_hz(pool->voices[v].multiresLpc, clamped);
    }
}

float pl_voice_pool_get_multires_split_hz(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->multiResSplitHz : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

/* WP-85 / Audit P2.2: 16-slot bit-reversed voice hop grid.
 * Voices 0..7 map to exact even slots (0,8,4,12,2,10,6,14)/16 == old /8
 * -> 100% bit-identical for 1..8 voices; voices 8..15 fill the odd 1/16
 * slots so zero pairs collide at 16 voices. */
static const int kPlVoiceHopBitRev16[16] = {
    0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15
};

/* Baut alle Engines (vor)neu. Nur in prepare / Nicht-Audio-Thread. */
void pl_voice_pool_prepare(PL_VoicePool* pool, double sampleRate, int nChannels)
{
    int v;
    if (pool == NULL)
        return;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > PL_MAX_CHANNELS) nChannels = PL_MAX_CHANNELS;

    pool->sampleRate = (sampleRate > 0.0) ? sampleRate : 48000.0;
    /* WP-114: ADSR-Koeffizienten haengen von der Samplerate ab. */
    pool->envSeenGen = 0u;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    pl_formant_nn_init(&pool->diagNn, pool->sampleRate, PL_FNN_SMOOTH_MS);
    /* WP-81f: prepare() darf die Modellwahl der Diagnose nicht still auf
     * Default (0) zuruecksetzen. Motor-/Fenster-/FFT-Wechsel bauen den Pool
     * neu; die gewaehlte NN-Kurve muss danach dieselbe bleiben. */
    pl_formant_nn_set_model(&pool->diagNn,
                            voice_pool_is_nn_model(pool->formantModel)
                                ? (pool->formantModel - 1) : 0);
    pool->diagNnInit = 1;
    pool->diagNnTime = 0;
    pool->diagNnBlend = 1.0f;
#endif
    PL_ATOMIC_STORE_RLX(&pool->diagNnVoiced, 1);
    pool->nChannels  = nChannels;

    /* Priming-Dauer = gemeldete Gruppenlaufzeit des aktiven Motors (inkl.
     * 128-Sample-Poly-Frame-FIFO fuer PSOLA und PSYNC). Eine reaktivierte
     * Stimme bleibt so lange stumm, bis die Engine diese Latenz mit dem
     * AKTUELLEN Eingang durchlaufen hat. lpcDelay bleibt davon unberuehrt. */
    if (pool->motor == PL_VOICE_MOTOR_PSOLA)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_psola_nominal_latency(pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_PSYNC)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_psync_nominal_latency(pool->psyncWindowMs,
                                                      pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_WSOLA)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_wsola_nominal_latency(pool->sampleRate);
    else if (pool->motor == PL_VOICE_MOTOR_MULTIRES)
        pool->primeSamples = PL_POLY_FRAME_SIZE
                           + pl_multires_nominal_latency(pool->fftSize);
    else
        pool->primeSamples = pl_latency_samples(pool->fftSize);
    /* Kurzer Anticlick-Fade (10 ms) am Priming-Ende. */
    pool->primeFadeInc = 1.0f /
        (float)(PL_PRIME_FADE_MS * 0.001 * pool->sampleRate);
    if (pool->primeFadeInc > 1.0f)
        pool->primeFadeInc = 1.0f;

    /* Zeitkonstante der Pan-Glaettung (~100 ms) als 1-Pol-Koeffizient pro Sample. */
    pool->panCoef = (float)(1.0 - exp(-1.0 /
                    ((double)PL_PAN_SMOOTH_MS * 0.001 * pool->sampleRate)));
    pool->atCoef = (float)(1.0 - exp(-1.0 /
                   ((double)PL_AT_SMOOTH_MS * 0.001 * pool->sampleRate)));
    pool->exprCoef = (float)(1.0 - exp(-1.0 /
                     ((double)PL_EXPR_SMOOTH_MS * 0.001 * pool->sampleRate)));

    /* Gemeinsame Analyse neu aufbauen (vor den Stimmen, damit die Verzoegerung
     * aus einer Quelle stammt). Mono-intern: 1 Kanal statt nChannels.
     * Audit E / P1.5: der Phase Vocoder nutzt seinen eingebauten
     * Cepstrum-Formantpfad und braucht keine gemeinsame LPC-Analyse. */
    if (pool->lpcShared != NULL) {
        pl_lpc_shared_destroy(&pool->lpcShared);
        pool->lpcShared = NULL;
    }
    if (pool->motor != PL_VOICE_MOTOR_VOCODER) {
        pool->lpcShared = pl_lpc_shared_create(1, pool->sampleRate,
                                               PL_POLY_FRAME_SIZE);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared,
                                    voice_pool_effective_lpc_order(pool));
    }

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];

        /* Vorhandene Engines immer zuerst freigeben (Konfig kann sich aendern). */
        if (vo->engine != NULL) {
            sparta_pitchShift_destroy(&vo->engine);
            vo->engine = NULL;
        }
        if (vo->psync != NULL) {
            pl_psync_destroy((PL_Psync**)&vo->psync);
            vo->psync = NULL;
        }
        if (vo->psyncLpc != NULL) {
            pl_psync_destroy((PL_Psync**)&vo->psyncLpc);
            vo->psyncLpc = NULL;
        }
        if (vo->psolaLpc != NULL) {
            pl_psola_voice_destroy(&vo->psolaLpc);
            vo->psolaLpc = NULL;
        }
        if (vo->psola != NULL) {
            pl_psola_voice_destroy(&vo->psola);
            vo->psola = NULL;
        }
        if (vo->wsola != NULL) {
            pl_wsola_voice_destroy(&vo->wsola);
            vo->wsola = NULL;
        }
        if (vo->wsolaLpc != NULL) {
            pl_wsola_voice_destroy(&vo->wsolaLpc);
            vo->wsolaLpc = NULL;
        }
        if (vo->multires != NULL) {
            pl_multires_voice_destroy(&vo->multires);
            vo->multires = NULL;
        }
        if (vo->multiresLpc != NULL) {
            pl_multires_voice_destroy(&vo->multiresLpc);
            vo->multiresLpc = NULL;
        }
        /* Audit E / P1.5: LPC-Kette unabhaengig vom PSOLA-Handle freigeben
         * (vorher war sie versehentlich an vo->psola != NULL gebunden). */
        if (vo->lpc != NULL) {
            pl_lpc_destroy((PL_Lpc**)&vo->lpc);
            vo->lpc = NULL;
        }

        /* Audit E / P1.5: nur die Handles des AKTIVEN Motors allokieren. Ein
         * Motorwechsel baut ohnehin eine frische PL_PolyEngine ueber PL_PolySwap;
         * ungenutzte Motoren wuerden sonst 16x RAM und Prepare-Zeit kosten.
         * Schlaegt eine Allokation fehl, bleibt die Stimme sauber stumm. */
        switch (pool->motor) {
        case PL_VOICE_MOTOR_PSOLA:
            vo->psola = pl_psola_voice_create(1, pool->sampleRate,
                                              PL_POLY_FRAME_SIZE);
            if (vo->psola != NULL)
                pl_psola_voice_set_factor(vo->psola, 1.0f);
            /* Fix (WP-48): eigene PSOLA-Voice fuer den LPC-Pfad. */
            vo->psolaLpc = pl_psola_voice_create(1, pool->sampleRate,
                                                 PL_POLY_FRAME_SIZE);
            if (vo->psolaLpc != NULL)
                pl_psola_voice_set_factor(vo->psolaLpc, 1.0f);
            break;
        case PL_VOICE_MOTOR_PSYNC:
            vo->psync = pl_psync_create(1, pool->sampleRate,
                                        PL_POLY_FRAME_SIZE,
                                        pool->psyncWindowMs);
            /* WP-71: zweite pitch-synchrone FFT fuer den Formantpfad
             * P(Residuum), identische Konfiguration wie der Direktpfad. */
            vo->psyncLpc = pl_psync_create(1, pool->sampleRate,
                                           PL_POLY_FRAME_SIZE,
                                           pool->psyncWindowMs);
            break;
        case PL_VOICE_MOTOR_WSOLA:
            vo->wsola = pl_wsola_voice_create(1, pool->sampleRate,
                                              PL_POLY_FRAME_SIZE);
            if (vo->wsola != NULL)
                pl_wsola_voice_set_factor(vo->wsola, 1.0f);
            vo->wsolaLpc = pl_wsola_voice_create(1, pool->sampleRate,
                                                 PL_POLY_FRAME_SIZE);
            if (vo->wsolaLpc != NULL)
                pl_wsola_voice_set_factor(vo->wsolaLpc, 1.0f);
            break;
        case PL_VOICE_MOTOR_MULTIRES:
            vo->multires = pl_multires_voice_create_ex(1, pool->sampleRate,
                                                       PL_POLY_FRAME_SIZE,
                                                       pool->fftSize, pool->osamp,
                                                       pool->multiResShortFft,
                                                       pool->multiResSplitHz);
            if (vo->multires != NULL) {
                pl_multires_voice_set_phase_lock_mode(vo->multires,
                                                      pool->phaseLock);
                pl_multires_voice_set_factor(vo->multires, 1.0f);
                /* WP-85: Long-/Short-Band-Hops je Stimme versetzen. */
                pl_multires_voice_set_hop_stagger(vo->multires, v,
                                                  PL_MAX_VOICES);
            }
            vo->multiresLpc = pl_multires_voice_create_ex(1, pool->sampleRate,
                                                          PL_POLY_FRAME_SIZE,
                                                          pool->fftSize, pool->osamp,
                                                          pool->multiResShortFft,
                                                          pool->multiResSplitHz);
            if (vo->multiresLpc != NULL) {
                pl_multires_voice_set_phase_lock_mode(vo->multiresLpc,
                                                      pool->phaseLock);
                pl_multires_voice_set_factor(vo->multiresLpc, 1.0f);
                /* WP-85: Long-/Short-Band-Hops je Stimme versetzen. */
                pl_multires_voice_set_hop_stagger(vo->multiresLpc, v,
                                                  PL_MAX_VOICES);
            }
            break;
        case PL_VOICE_MOTOR_VOCODER:
        default:
            sparta_pitchShift_create(&vo->engine, 1,
                                     pool->fftSize, pool->osamp,
                                     (float)pool->sampleRate);
            /* WP-85b: Hop-Burst-Stagger fuer den Vocoder-Pfad. Voice 0 (Slot 0)
             * behaelt Offset 0; die acht bit-reversed Slots verteilen die Stimmen
             * gleichmaessig ueber den ganzen Hop [0 .. 7/8] — dasselbe 8er-Raster
             * wie in pl_multires.c. Voice 1 (Slot 4) landet dadurch von selbst auf
             * step/2 (0/50 %), ohne Sonderfall. Die Latenz bleibt exakt
             * fftFrameSize, reset() erhaelt den Offset. */
            if (vo->engine != NULL) {
                const int slotPos = kPlVoiceHopBitRev16[v & 15];
                const int step = (pool->osamp > 0)
                               ? (pool->fftSize / pool->osamp) : 0;
                int off = (step > 0) ? (slotPos * step) / 16 : 0;

                sparta_pitchShift_setHopPhaseOffset(vo->engine, off);
            }
            break;
        }
        /* WP-61: LPC-Kette nur fuer die vier LPC-Motoren. Sie laeuft nur bei
         * formantMode == PRESERVE; die Verzoegerung des Forward-Filters ist
         * die Latenz des aktiven Motors (Koeffizienten-Zeitbezug). */
        if (pool->motor != PL_VOICE_MOTOR_VOCODER) {
            vo->lpc = pl_lpc_create(1, pool->sampleRate,
                                    PL_POLY_FRAME_SIZE);
        }
        /* Delay des Forward-Filters = Gruppenlaufzeit des AKTIVEN Motors.
         * PSYNC meldet seine feste Verzoegerung (NfftMax + maxHop), PSOLA und
         * WSOLA jeweils ihre eigene. Die Analyse laeuft auf dem Eingang, die
         * Synthese auf dem um genau diesen Betrag verzoegerten Ausgang ->
         * Koeffizienten-Zeitbezug bleibt sample-genau (lpc_sync_coefs). */
        if (vo->lpc != NULL) {
            int lpcDelay = 0;
            if (pool->motor == PL_VOICE_MOTOR_PSYNC)
                lpcDelay = pl_psync_nominal_latency(pool->psyncWindowMs,
                                                    pool->sampleRate);
            else if (pool->motor == PL_VOICE_MOTOR_WSOLA)
                lpcDelay = pl_wsola_nominal_latency(pool->sampleRate);
            else if (pool->motor == PL_VOICE_MOTOR_MULTIRES)
                lpcDelay = pl_multires_nominal_latency(pool->fftSize);
            else if (vo->psola != NULL)
                lpcDelay = pl_psola_voice_latency(vo->psola);
            pl_lpc_set_delay((PL_Lpc*)vo->lpc, lpcDelay);
        }
        /* WP-62: gespiegelte Formant-Shift-Ratio vererben. */
        if (vo->lpc != NULL) {
            pl_lpc_set_formant_shift((PL_Lpc*)vo->lpc, pool->formantShift);
            pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, 1.0);
            /* WP-70a: Praegestaerke ebenfalls. */
            pl_lpc_set_formant_mix((PL_Lpc*)vo->lpc, pool->formantMix);
            /* WP-62-Rest: Ordnung ebenfalls (nur Schleifengrenzen). */
            pl_lpc_set_order((PL_Lpc*)vo->lpc,
                             voice_pool_effective_lpc_order(pool));
        }
        if (vo->engine != NULL) {
            sparta_pitchShift_setBinAxisInterpolation(vo->engine, 1);
            /* WP-45: gespiegelten Phase-Lock-Modus beim Aufbau uebernehmen. */
            sparta_pitchShift_setPhaseLockMode(vo->engine, pool->phaseLock);
            /* WP-60: gespiegelte Formant-Betriebsart ebenfalls vererben. */
            sparta_pitchShift_setFormantMode(vo->engine, pool->formantMode);
            /* WP-98: jede neue Stimme startet neutral. */
            sparta_pitchShift_setFormantScale(vo->engine, 1.0f);
            /* WP-101: Formant Depth & Shift auch in den Phase Vocoder. */
            sparta_pitchShift_setFormantShift(vo->engine,
                                              (float)pool->formantShift);
            sparta_pitchShift_setFormantMix(vo->engine,
                                            (float)pool->formantMix);
        }
        voice_apply_glide_ms(vo, pool->glideMs);
        voice_reset_all_factors(vo, 1.0f);

        vo->attackInc  = 1.0f / (float)(PL_WARMUP_MS * 0.001 * pool->sampleRate);
        vo->gainInc    = vo->attackInc;
        vo->releaseInc = 1.0f / (float)(PL_STEAL_MS  * 0.001 * pool->sampleRate);
        /* WP-101b: Laenge der Eingangs-Einblendung (2 ms, mindestens 1 Sample). */
        {
            int fadeLen = (int)lround((double)PL_VOICE_IN_FADE_MS * 0.001
                                      * pool->sampleRate);
            if (fadeLen < 1)
                fadeLen = 1;
            vo->inFadeLen = fadeLen;
            vo->inFadePos = 0;
        }
        memset(vo->outFIFO, 0, sizeof(vo->outFIFO));
        memset(vo->apX1, 0, sizeof(vo->apX1));
        memset(vo->apY1, 0, sizeof(vo->apY1));
        vo->formantBlend = 1.0f;   /* Fix WP-48: Start im Direktpfad */
        vo->formantWarm = 0;
        vo->warmInRms = 0.0f;      /* Fix WP-72: Pegel-Einmessung */
        vo->warmPathRms = 0.0f;
        vo->lpcWasRun = 0;
        vo->lpcHasRun = 0;
        vo->directWarm = 0;
        vo->directWasRun = 0;
        vo->directHasRun = 0;
        vo->lastActiveFormant = 0;
    }

    /* Gemeinsame Verzoegerung aus EINER Quelle (alle Stimmen haben motorabhaengig
     * dieselbe Latenz) und alle Stimmen anhaengen. Die Zusicherung im Code:
     * attach_shared koppelt die Stimmen-Verzoegerung an diese eine Quelle. */
    if (pool->lpcShared != NULL) {
        int dl = 0;
        if (pool->voices[0].lpc != NULL)
            dl = pl_lpc_get_delay((PL_Lpc*)pool->voices[0].lpc);
        pl_lpc_shared_set_delay(pool->lpcShared, dl);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_attach_shared((PL_Lpc*)pool->voices[v].lpc,
                                     pool->lpcShared);
    }

    /* WP-103: gespeicherte Formant-Modellwahl (Classic / NN / Cepstrum LPC)
     * auch auf frisch angelegte LPC-Instanzen uebertragen. */
    pl_voice_pool_set_formant_model(pool, pool->formantModel);
    /* WP-111: Lookahead-Flag auf gemeinsame und Stimmen-LPC-Instanzen. */
    pl_voice_pool_set_formant_lookahead(pool, pool->formantLookahead);

    pl_voice_pool_reset(pool);
    pan_center_all(pool);
}

void pl_voice_pool_set_engine_config(PL_VoicePool* pool, int fftSize, int osamp)
{
    if (pool == NULL)
        return;
    if (fftSize < 512)   fftSize = 512;
    if (fftSize > 16384) fftSize = 16384;
    if (osamp < 2)       osamp = 2;
    if (osamp > 32)      osamp = 32;
    pool->fftSize = fftSize;
    pool->osamp   = osamp;
}

void pl_voice_pool_reset(PL_VoicePool* pool)
{
    int v;
    if (pool == NULL)
        return;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->note = -1;
        vo->pendingNote = -1;
        vo->factor = 1.0f;
        vo->pendingFactor = 1.0f;
        vo->startFactor = 1.0f;
        vo->pendingStartFactor = 1.0f;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = 1.0f;
        vo->pendingGlideCurMidi = -1.0f;
        vo->appliedFactor = 1.0f;
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;
        vo->gain = 0.0f;
        vo->state = PL_VOICE_IDLE;
        vo->primeRemaining = 0;
        vo->ranSinceReset = 0;
        vo->isClone = 0;
        vo->pendingIsClone = 0;
        vo->unisonRank = 0;
        vo->pendingUnisonRank = 0;
        vo->gainInc = 0.0f;
        vo->velocity = 127;
        vo->pendingVelocity = 127;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        vo->activeAgeMs = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->envStage = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        voice_reset_dsp_state(pool, vo, 1.0f);
        /* WP-98: Formant-Spreizung ist Live-Parameter, kein Reset-Zustand. */
        if (vo->engine != NULL)
            sparta_pitchShift_setFormantScale(vo->engine, 1.0f);
        if (vo->lpc != NULL)
            pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, 1.0);
    }
    /* WP-92: Recent-History beim Reset vollstaendig leeren. Ein Reset ist ein
     * definierter Neuanfang; danach gibt es keine Glide-Quelle aus alten
     * Noten (auch nicht im ALWAYS-Modus). */
    memset(pool->recent, 0, sizeof(pool->recent));
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
    /* WP-100: kein offener Abgleich nach einem Reset; der Reconciler startet
     * neutral auf dem AKTUELLEN Zustand (erst eine spaetere Live-Aenderung
     * reagiert sofort). */
    pool->unisonFillTimerMs = 0.0f;
    pool->unisonFillPending = 0;
    pool->lastReconcileMode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);
    pool->lastReconcileMaxV = pool_effective_max(pool);

    /* Gemeinsamen Koeffizientenverlauf ebenfalls zuruecksetzen. */
    if (pool->lpcShared != NULL)
        pl_lpc_shared_reset(pool->lpcShared);
    /* Keine Carrier-Stimme mehr: alle Stimmen starten IDLE. */
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    pool->orderCounter = 0;
    pan_center_all(pool);
}

void pl_voice_pool_set_max_voices(PL_VoicePool* pool, int maxVoices)
{
    if (pool == NULL)
        return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    PL_ATOMIC_STORE_RLX(&pool->maxVoices, maxVoices);
    /* Pan-Positionen werden nach Tonhoehe in der Poly-Engine berechnet;
       hier ist kein Neuverteilen noetig. */
}

int pl_voice_pool_get_max_voices(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->maxVoices) : 1;
}

void pl_voice_pool_set_voice_ceiling(PL_VoicePool* pool, int ceiling)
{
    if (pool == NULL)
        return;
    if (ceiling < 0)
        ceiling = 0;
    if (ceiling > PL_MAX_VOICES)
        ceiling = PL_MAX_VOICES;
    PL_ATOMIC_STORE_RLX(&pool->voiceCeiling, ceiling);
    /* Die Abschaltung der Stimmen jenseits der Grenze erfolgt im Audio-Pfad
       (tick): kein Schreibzugriff auf Stimmen aus dem Control-Thread, kein
       Lock. Der Wechsel ist damit hart (Schnitt ohne Fade). */
}

int pl_voice_pool_get_voice_ceiling(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling) : 0;
}

int pl_voice_pool_get_effective_max_voices(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool_effective_max(pool) : 1;
}

void pl_voice_pool_set_env_adsr(PL_VoicePool* pool, float attackMs,
                                float decayMs, float sustainPct,
                                float releaseMs)
{
    int changed = 0;
    if (pool == NULL)
        return;
    if (!isfinite(attackMs)) attackMs = 0.0f;
    if (!isfinite(decayMs)) decayMs = 0.0f;
    if (!isfinite(sustainPct)) sustainPct = 100.0f;
    if (!isfinite(releaseMs)) releaseMs = 20.0f;
    if (attackMs < 0.0f) attackMs = 0.0f;
    if (attackMs > 2000.0f) attackMs = 2000.0f;
    if (decayMs < 0.0f) decayMs = 0.0f;
    if (decayMs > 2000.0f) decayMs = 2000.0f;
    if (sustainPct < 0.0f) sustainPct = 0.0f;
    if (sustainPct > 100.0f) sustainPct = 100.0f;
    if (releaseMs < 20.0f) releaseMs = 20.0f;
    if (releaseMs > 4000.0f) releaseMs = 4000.0f;

    if (fabsf(PL_ATOMIC_LOAD_RLX(&pool->envAttackMs) - attackMs) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envDecayMs) - decayMs) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envSustainPct) - sustainPct) > 1.0e-4f
        || fabsf(PL_ATOMIC_LOAD_RLX(&pool->envReleaseMs) - releaseMs) > 1.0e-4f)
        changed = 1;
    PL_ATOMIC_STORE_RLX(&pool->envAttackMs, attackMs);
    PL_ATOMIC_STORE_RLX(&pool->envDecayMs, decayMs);
    PL_ATOMIC_STORE_RLX(&pool->envSustainPct, sustainPct);
    PL_ATOMIC_STORE_RLX(&pool->envReleaseMs, releaseMs);
    if (changed)
        PL_ATOMIC_ADD_RLX(&pool->envGen, 1);
}

void pl_voice_pool_set_harmony_env_enabled(PL_VoicePool* pool, int enabled)
{
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->harmonyEnvEnabled, enabled ? 1 : 0);
}

void pl_voice_pool_set_velocity_depth(PL_VoicePool* pool, float depth01)
{
    if (pool == NULL)
        return;
    if (!isfinite(depth01) || depth01 < 0.0f) depth01 = 0.0f;
    if (depth01 > 1.0f) depth01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&pool->velocityDepth, depth01);
}

void pl_voice_pool_set_aftertouch_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_AFTERTOUCH_OFF || mode > PL_AFTERTOUCH_VIBRATO)
        mode = PL_AFTERTOUCH_OFF;
    PL_ATOMIC_STORE_RLX(&pool->aftertouchMode, mode);
}

void pl_voice_pool_set_channel_pressure(PL_VoicePool* pool, float pressure01)
{
    if (pool == NULL)
        return;
    if (!isfinite(pressure01) || pressure01 < 0.0f) pressure01 = 0.0f;
    if (pressure01 > 1.0f) pressure01 = 1.0f;
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, pressure01);
}

void pl_voice_pool_set_poly_aftertouch(PL_VoicePool* pool, int note, float pressure01)
{
    int v, maxV;
    if (pool == NULL || note < 0 || note > 127)
        return;
    if (!isfinite(pressure01) || pressure01 < 0.0f) pressure01 = 0.0f;
    if (pressure01 > 1.0f) pressure01 = 1.0f;
    maxV = pool_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
             || vo->state == PL_VOICE_PRIMING)
            && vo->note == note) {
            vo->polyAftertouch = pressure01;
        }
    }
}

float pl_voice_pool_get_voice_at(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0.0f;
    return pool->voices[voice].voiceAtCur;
}

void pl_voice_pool_set_glide_ms(PL_VoicePool* pool, float ms)
{
    int v;
    if (pool == NULL)
        return;
    if (!isfinite(ms) || ms < 0.0f) ms = 0.0f;
    pool->glideMs = ms;
    for (v = 0; v < PL_MAX_VOICES; v++)
        voice_apply_glide_ms(&pool->voices[v], ms);
}

void pl_voice_pool_set_phase_lock_mode(PL_VoicePool* pool, int mode)
{
    int v;
    if (pool == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    pool->phaseLock = mode;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setPhaseLockMode(pool->voices[v].engine,
                                               pool->phaseLock);
        if (pool->voices[v].multires != NULL)
            pl_multires_voice_set_phase_lock_mode(pool->voices[v].multires,
                                                  pool->phaseLock);
        if (pool->voices[v].multiresLpc != NULL)
            pl_multires_voice_set_phase_lock_mode(pool->voices[v].multiresLpc,
                                                  pool->phaseLock);
    }
}

void pl_voice_pool_set_formant_mode(PL_VoicePool* pool, int mode)
{
    int v;
    int changed;
    int newActive;

    if (pool == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_FORMANT_IGNORE)
        mode = SPARTA_PITCH_SHIFT_FORMANT_IGNORE;
    if (mode > SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_FORMANT_MODE_MAX;
    changed = (pool->formantMode != mode);
    pool->formantMode = mode;
    newActive = SPARTA_PITCH_SHIFT_FORMANT_PRESERVES(mode)
                || (mode == SPARTA_PITCH_SHIFT_FORMANT_REMOVE);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantMode(pool->voices[v].engine,
                                             pool->formantMode);
        if (changed) {
            if (newActive) {
                /* Eintritt in einen aktiven Formant-Modus: Blende stetig
                 * lassen (1.0 aus IGNORE -> Vorlauf startet; <1.0 aus
                 * anderem aktivem Modus -> ohne harten Ruecksprung). */
                if (pool->voices[v].formantBlend >= 1.0f)
                    pool->voices[v].formantWarm = 0;
                else if (pool->voices[v].formantWarm == 0)
                    pool->voices[v].formantWarm = -1;
                pool->voices[v].directWarm = 0;
                pool->voices[v].warmInRms = 0.0f;
                pool->voices[v].warmPathRms = 0.0f;
                pool->voices[v].removeGain = 0.0f;
            } else {
                /* Rueckkehr auf IGNORE: formantBlend NICHT hart auf 1.0
                 * setzen, damit ein pausierter Direktpfad vor dem Einblenden
                 * seine Latenz durchlaufen und weich crossfaden kann. */
                if (pool->voices[v].formantWarm > 0
                    && pool->voices[v].formantBlend >= 1.0f)
                    pool->voices[v].formantWarm = 0;
            }
        }
    }
    /* Paket I.4: Ordnung sofort nachziehen - Wechsel Classic <-> NN sperrt
     * auf 64 bzw. stellt die Nutzer-Ordnung wieder her, ohne Re-Init. */
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

void pl_voice_pool_set_formant_model(PL_VoicePool* pool, int modelIndex)
{
    int v;
    int nnEnabled = 0;
    int cepsEnabled = 0;
    int idx = modelIndex;
    const int cepsIdx = voice_pool_nn_model_count() + 1;

    if (pool == NULL)
        return;
    if (idx < 0)
        idx = 0;
    if (idx == cepsIdx) {
        cepsEnabled = 1;
    } else if (idx > 0) {
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
        if (idx > voice_pool_nn_model_count())
            idx = 0;             /* ungueltig -> Classic LPC */
        else
            nnEnabled = 1;
#else
        idx = 0;                 /* kein NN im Build -> Classic LPC */
#endif
    }
    /* C3: oberhalb 54 kHz ist der NN-Kern nicht sicher -> Cepstrum-LPC als
     * Fallback aktivieren, die gespeicherte Modellwahl aber erhalten. */
    if (nnEnabled && pool->sampleRate > PL_FNN_MAX_SAFE_SR) {
        nnEnabled = 0;
        cepsEnabled = 1;
    }
    pool->formantModel = idx;
    if (pool->lpcShared != NULL)
        pl_lpc_shared_set_cepstrum_enabled(pool->lpcShared, cepsEnabled);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL) {
            PL_Lpc* lpc = (PL_Lpc*)pool->voices[v].lpc;
            pl_lpc_set_nn_model(lpc, nnEnabled ? (idx - 1) : 0);
            pl_lpc_set_nn_enabled(lpc, nnEnabled);
            pl_lpc_set_cepstrum_enabled(lpc, cepsEnabled);
        }
    }
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    if (pool->diagNnInit)
        pl_formant_nn_set_model(&pool->diagNn, nnEnabled ? (idx - 1) : 0);
#endif
    /* Paket I.4: NN-Modellwechsel zieht die wirksame Ordnung sofort nach. */
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

int pl_voice_pool_get_formant_model(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->formantModel : 0;
}

/* WP-111: optionaler zentrierter LPC-Lookahead. Reine Konfiguration,
 * allokationsfrei; wirkt auf gemeinsame Analyse und alle Stimmen. */
void pl_voice_pool_set_formant_lookahead(PL_VoicePool* pool, int enabled)
{
    int v;
    const int on = enabled ? 1 : 0;

    if (pool == NULL)
        return;
    pool->formantLookahead = on;
    if (pool->lpcShared != NULL)
        pl_lpc_shared_set_lookahead_enabled(pool->lpcShared, on);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_lookahead_enabled((PL_Lpc*)pool->voices[v].lpc, on);
    }
}

int pl_voice_pool_get_formant_lookahead(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->formantLookahead : 0;
}

/* WP-62: Formant-Shift-Ratio (1.0 = Huelle bleibt, 0.0 = wandert mit der
 * Tonhoehe). Kein Rebuild noetig - die LPC-Kette liest den Wert selbst. */
void pl_voice_pool_set_formant_shift(PL_VoicePool* pool, double ratio)
{
    int v;

    if (pool == NULL)
        return;
    if (!isfinite(ratio))
        ratio = 1.0;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;
    pool->formantShift = ratio;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_formant_shift((PL_Lpc*)pool->voices[v].lpc, ratio);
        /* WP-101: derselbe Wert im Phase Vocoder. */
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantShift(pool->voices[v].engine,
                                              (float)ratio);
    }
}

/* WP-70a: Praegestaerke der Formant-Stufe (1.0 = voller Erhalt, 0.0 = neutral). */
void pl_voice_pool_set_formant_mix(PL_VoicePool* pool, double mix)
{
    int v;

    if (pool == NULL)
        return;
    if (!isfinite(mix))
        mix = 1.0;
    if (mix < 0.0) mix = 0.0;
    if (mix > 1.0) mix = 1.0;
    pool->formantMix = mix;
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (pool->voices[v].lpc != NULL)
            pl_lpc_set_formant_mix((PL_Lpc*)pool->voices[v].lpc, mix);
        /* WP-101: derselbe Wert im Phase Vocoder. */
        if (pool->voices[v].engine != NULL)
            sparta_pitchShift_setFormantMix(pool->voices[v].engine,
                                            (float)mix);
    }
}

/* WP-98: Pro-Stimme-Formant-Skalierung auf beide Pfade spiegeln. */
void pl_voice_pool_set_voice_formant_scale(PL_VoicePool* pool, int voice,
                                           float scale)
{
    PL_Voice* vo;

    if (pool == NULL || voice < 0 || voice >= pool->maxVoices)
        return;
    if (!isfinite(scale))
        scale = 1.0f;
    if (scale < 0.5f) scale = 0.5f;
    if (scale > 2.0f) scale = 2.0f;

    vo = &pool->voices[voice];
    if (vo->engine != NULL)
        sparta_pitchShift_setFormantScale(vo->engine, scale);
    if (vo->lpc != NULL)
        pl_lpc_set_formant_scale((PL_Lpc*)vo->lpc, (double)scale);
}

/* WP-62-Rest: LPC-Ordnung. Kein Umbau; nur Schleifengrenzen in den bereits
 * vorallokierten LPC-Instanzen. */
void pl_voice_pool_set_lpc_order(PL_VoicePool* pool, int order)
{
    int v;

    if (pool == NULL)
        return;
    if (order < 4)
        order = 4;
    if (order > PL_LPC_ORDER)
        order = PL_LPC_ORDER;
    pool->lpcOrder = order;
    {
        const int effOrder = voice_pool_effective_lpc_order(pool);
        if (pool->lpcShared != NULL)
            pl_lpc_shared_set_order(pool->lpcShared, effOrder);
        for (v = 0; v < PL_MAX_VOICES; v++)
            if (pool->voices[v].lpc != NULL)
                pl_lpc_set_order((PL_Lpc*)pool->voices[v].lpc, effOrder);
    }
}

void pl_voice_pool_set_spread(PL_VoicePool* pool, float spread01)
{
    if (pool == NULL)
        return;
    if (spread01 < 0.0f) spread01 = 0.0f;
    if (spread01 > 1.0f) spread01 = 1.0f;
    pool->spread = spread01;
    /* Positionsberechnung erfolgt in der Poly-Engine pro Block (nach Tonhoehe). */
}

void pl_voice_pool_set_pan_position(PL_VoicePool* pool, int voice, float pos)
{
    float g[PL_MAX_CHANNELS];
    int ch;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    pan_gains_from_pos(pool, pos, g);
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
        pool->voices[voice].panTargetGain[ch] = g[ch];
}

float pl_voice_pool_get_smoothed_factor(const PL_VoicePool* pool, int voice)
{
    const PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    vo = &pool->voices[voice];
    if (pool->motor == PL_VOICE_MOTOR_PSOLA) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->psolaLpc != NULL)
            return pl_psola_voice_smoothed_factor(vo->psolaLpc);
        if (vo->psola != NULL)
            return pl_psola_voice_smoothed_factor(vo->psola);
    } else if (pool->motor == PL_VOICE_MOTOR_PSYNC) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->psyncLpc != NULL)
            return pl_psync_smoothed_factor((const PL_Psync*)vo->psyncLpc);
        if (vo->psync != NULL)
            return pl_psync_smoothed_factor((const PL_Psync*)vo->psync);
    } else if (pool->motor == PL_VOICE_MOTOR_WSOLA) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->wsolaLpc != NULL)
            return pl_wsola_voice_smoothed_factor(vo->wsolaLpc);
        if (vo->wsola != NULL)
            return pl_wsola_voice_smoothed_factor(vo->wsola);
    } else if (pool->motor == PL_VOICE_MOTOR_MULTIRES) {
        if (vo->lpcWasRun && !vo->directWasRun && vo->multiresLpc != NULL)
            return pl_multires_voice_smoothed_factor(vo->multiresLpc);
        if (vo->multires != NULL)
            return pl_multires_voice_smoothed_factor(vo->multires);
    }
    if (vo->engine == NULL)
        return 1.0f;
    return sparta_pitchShift_getSmoothedFactor(vo->engine);
}

/* ------------------------------------------------------------------------- */
/*                 WP-92: Portamento (Recent Notes, Startfaktor)             */
/* ------------------------------------------------------------------------- */

/* Aktueller, tatsaechlich geglaetteter Faktor einer Stimme; faellt auf den
 * Zielwert zurueck, falls die Engine (noch) keinen brauchbaren Wert liefert. */
static float pool_voice_current_factor(const PL_VoicePool* pool, int v)
{
    float f = pl_voice_pool_get_smoothed_factor(pool, v);
    if (!isfinite(f) || f <= 0.0f)
        f = pool->voices[v].factor;
    if (!isfinite(f) || f <= 0.0f)
        f = 1.0f;
    return f;
}

/* Traegt eine losgelassene Note als Glide-Quelle ein. Vorhandener Eintrag
 * derselben Note wird ersetzt, sonst ein freier Slot, sonst der aelteste.
 * Feste Tabelle -> keine Allokation, kein Lock. */
static void pool_recent_record(PL_VoicePool* pool, int note, float curMidi,
                               float factor)
{
    int i, slot = -1;
    float oldest = -1.0f;

    if (pool == NULL || note < 0 || note > 127)
        return;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    if (!isfinite(curMidi) || curMidi < 0.0f)
        curMidi = (float)note;

    for (i = 0; i < PL_MAX_VOICES; ++i) {
        if (pool->recent[i].valid && pool->recent[i].note == note) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            if (!pool->recent[i].valid) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        slot = 0;
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            if (pool->recent[i].ageMs > oldest) {
                oldest = pool->recent[i].ageMs;
                slot = i;
            }
        }
    }

    pool->recent[slot].valid    = 1;
    pool->recent[slot].note     = note;
    pool->recent[slot].curMidi  = curMidi;
    pool->recent[slot].factor   = factor;
    pool->recent[slot].ageMs    = 0.0f;
    pool->recent[slot].consumed = 0;
}

/* WP-119: entfernt einen frisch eingetragenen recent[]-Geist derselben Note.
 * Wird eine Note nahtlos wiederaufgenommen, hat sie den Pool nie verlassen;
 * ein 0-ms-Eintrag wuerde sonst Nachbarstimmen im naechsten Akkord faelschlich
 * als Portamento-Quelle dienen. */
static void pool_recent_invalidate_note(PL_VoicePool* pool, int note)
{
    int i;
    if (pool == NULL) return;
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        PL_RecentNote* rn = &pool->recent[i];
        if (rn->valid && rn->note == note && rn->ageMs <= PL_SAME_NOTE_REATTACH_MS) {
            rn->valid = 0;
            rn->consumed = 0;
        }
    }
}

/* Nach einer Pause (> 40 ms) beginnt ein neuer Akkord-Cluster: die
 * Verbrauchsmarken werden zurueckgesetzt, damit der naechste Akkord wieder
 * 1:1 gepaart wird (C-E-G -> F-A-C -> G-B-D). */
static void pool_recent_new_cluster(PL_VoicePool* pool)
{
    int i;
    if (pool == NULL)
        return;
    if (pool->chordClusterAgeMs <= PL_PORTAMENTO_CLUSTER_MS)
        return;
    for (i = 0; i < PL_MAX_VOICES; ++i)
        pool->recent[i].consumed = 0;
    pool->usedActiveMask = 0u;
    pool->chordClusterAgeMs = 0.0f;
}

/* Lexikographischer Kandidatenvergleich: unverbraucht vor verbraucht, dann
 * kleinster Notenabstand, dann kleinste Alterung, dann Typ (gehalten vor
 * gerade losgelassen), dann kleinster Index (Determinismus). */
static int pool_candidate_better(int consumed, int dist, float age, int kind,
                                 int idx, int bestConsumed, int bestDist,
                                 float bestAge, int bestKind, int bestIdx)
{
    if (bestIdx < 0)
        return 1;
    if (consumed != bestConsumed)
        return consumed < bestConsumed;
    if (dist != bestDist)
        return dist < bestDist;
    if (age < bestAge)
        return 1;
    if (age > bestAge)
        return 0;
    if (kind != bestKind)
        return kind < bestKind;
    return idx < bestIdx;
}

/* Naechstgelegene Portamento-Quelle fuer `newNote`. Liefert deren aktuellen
 * Faktor (Startpunkt des Glides) oder `targetFactor` (kein Glide). Markiert
 * die gewaehlte Quelle als verbraucht (1-to-1-Akkordpaarung). */
static float pool_find_portamento_start_factor(PL_VoicePool* pool, int newNote,
                                               float targetFactor,
                                               float* srcMidiOut)
{
    int v, i;
    int mode;
    int bestConsumed = 1;
    int bestDist = 0;
    int bestKind = 0;
    int bestIdx = -1;
    float bestAge = 0.0f;
    float bestFactor = targetFactor;
    float bestMidi = -1.0f;
    /* WP-100d: Alter des juengsten Quell-Clusters (0 = gehaltener Akkord,
     * sonst Minimum aus recent[]) - aeltere Geister werden gefiltert. */
    float minSourceAge = -1.0f;

    if (srcMidiOut != NULL)
        *srcMidiOut = -1.0f;
    if (pool == NULL || newNote < 0 || newNote > 127)
        return targetFactor;
    mode = pool->portamentoMode;
    if (mode < 0 || pool->glideMs <= 0.0f)
        return targetFactor;

    /* (1) Gehaltene/klingende Stimmen (ausser der neuen Note selbst). */
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int consumed, dist;
        if (vo->state != PL_VOICE_ACTIVE && vo->state != PL_VOICE_PRIMING)
            continue;
        /* WP-100: Eine mehrstimmige Unison-Note zaehlt im 1:1-Chord-Portamento
         * als EINE Quelle, niemals als K Duplikate. In Off (1x) ist isClone
         * immer 0 -> exakt das Bestandsverhalten. */
        if (vo->isClone)
            continue;
        /* WP-100c: Stimmen aus demselben Akkord-Anschlag (< 40 ms alt) sind
         * Geschwister, keine vorher gehaltenen Portamento-Quellen. */
        if (vo->activeAgeMs < PL_PORTAMENTO_CLUSTER_MS)
            continue;
        if (vo->note < 0)
            continue;
        /* WP-100d: Ein gehaltener Akkord (auch wenn er die neue Note selbst
         * enthaelt) ist der juengste Quell-Cluster. */
        minSourceAge = 0.0f;
        if (vo->note == newNote)
            continue;
        dist = vo->note - newNote;
        if (dist < 0)
            dist = -dist;
        consumed = (pool->usedActiveMask & (1u << v)) ? 1 : 0;
        if (pool_candidate_better(consumed, dist, 0.0f, 0, v,
                                  bestConsumed, bestDist, bestAge,
                                  bestKind, bestIdx)) {
            bestConsumed = consumed;
            bestDist     = dist;
            bestAge      = 0.0f;
            bestKind     = 0;
            bestIdx      = v;
            bestFactor   = pool_voice_current_factor(pool, v);
            /* Mitten im Glide zaehlt die aktuelle Zwischenlage der Quelle. */
            bestMidi     = (vo->glideCurMidi >= 0.0f)
                               ? vo->glideCurMidi : (float)vo->note;
        }
    }

    /* WP-100d: Ohne gehaltene Quelle bestimmt der zuletzt losgelassene Akkord
     * (kleinstes recent[]-Alter) den juengsten Quell-Cluster. */
    if (minSourceAge < 0.0f) {
        for (i = 0; i < PL_MAX_VOICES; ++i) {
            const PL_RecentNote* rn = &pool->recent[i];
            if (!rn->valid || rn->note < 0 || rn->note > 127)
                continue;
            if (minSourceAge < 0.0f || rn->ageMs < minSourceAge)
                minSourceAge = rn->ageMs;
        }
    }

    /* (2) Kuerzlich losgelassene Noten. */
    for (i = 0; i < PL_MAX_VOICES; ++i) {
        const PL_RecentNote* rn = &pool->recent[i];
        int consumed, dist;
        if (!rn->valid || rn->note < 0 || rn->note > 127)
            continue;
        /* WP-100c: Overlap (0 ms) gleitet NUR bei echter Ueberlappung, nie aus
         * einer bereits losgelassenen Note. 1..500 ms prueft die exakte Luecke,
         * Always (501) akzeptiert jede Pause. */
        if (mode == PL_PORTAMENTO_OVERLAP)
            continue;
        if (mode > 0 && mode < PL_PORTAMENTO_ALWAYS
            && rn->ageMs > (float)mode)
            continue;
        /* WP-100d: Nur der juengste Quell-Cluster (gehaltene Stimmen oder der
         * zuletzt losgelassene Akkord innerhalb von 40 ms) darf als Portamento-
         * Quelle dienen. Verhindert, dass alte Geister aus frueheren Takten
         * mit dist==0 das Gleiten in Akkord-Schleifen und Melodien verhindern. */
        if (minSourceAge >= 0.0f
            && rn->ageMs > minSourceAge + PL_PORTAMENTO_CLUSTER_MS)
            continue;
        dist = rn->note - newNote;
        if (dist < 0)
            dist = -dist;
        consumed = rn->consumed ? 1 : 0;
        if (pool_candidate_better(consumed, dist, rn->ageMs, 1, i,
                                  bestConsumed, bestDist, bestAge,
                                  bestKind, bestIdx)) {
            bestConsumed = consumed;
            bestDist     = dist;
            bestAge      = rn->ageMs;
            bestKind     = 1;
            bestIdx      = i;
            bestFactor   = rn->factor;
            bestMidi     = (rn->curMidi >= 0.0f) ? rn->curMidi
                                                 : (float)rn->note;
        }
    }

    if (bestIdx < 0)
        return targetFactor;
    if (srcMidiOut != NULL)
        *srcMidiOut = bestMidi;

    if (bestKind == 0)
        pool->usedActiveMask |= (1u << bestIdx);
    else
        pool->recent[bestIdx].consumed = 1;

    if (!isfinite(bestFactor) || bestFactor <= 0.0f)
        bestFactor = targetFactor;
    return bestFactor;
}

void pl_voice_pool_set_portamento_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_PORTAMENTO_OFF)    mode = PL_PORTAMENTO_OFF;
    if (mode > PL_PORTAMENTO_ALWAYS) mode = PL_PORTAMENTO_ALWAYS;
    pool->portamentoMode = mode;
}

int pl_voice_pool_get_portamento_mode(const PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->portamentoMode : PL_PORTAMENTO_OFF;
}

void pl_voice_pool_tick_recent(PL_VoicePool* pool, float dtMs)
{
    int i;
    if (pool == NULL || !isfinite(dtMs) || !(dtMs > 0.0f))
        return;

    pool->chordClusterAgeMs += dtMs;
    if (pool->chordClusterAgeMs > 1.0e6f)
        pool->chordClusterAgeMs = 1.0e6f;

    for (i = 0; i < PL_MAX_VOICES; ++i) {
        PL_Voice* vo = &pool->voices[i];
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) {
            vo->activeAgeMs += dtMs;
            if (vo->activeAgeMs > 1.0e6f)
                vo->activeAgeMs = 1.0e6f;
        } else if (vo->state == PL_VOICE_RELEASING) {
            vo->releaseAgeMs += dtMs;
            if (vo->releaseAgeMs > 1.0e6f)
                vo->releaseAgeMs = 1.0e6f;
        }
        if (!pool->recent[i].valid)
            continue;
        pool->recent[i].ageMs += dtMs;
        if (pool->recent[i].ageMs > 1.0e6f)
            pool->recent[i].ageMs = 1.0e6f;
    }
}

/* ------------------------------------------------------------------------- */
/*                          Stimmen-Allokation                               */
/* ------------------------------------------------------------------------- */

int pl_voice_pool_note_on(PL_VoicePool* pool, int note, float factor)
{
    return pl_voice_pool_note_on_vel(pool, note, 127, factor);
}

static int pool_note_on_vel_ex(PL_VoicePool* pool, int note, int velocity, float factor,
                               int* reusedOut)
{
    int v, freeV = -1, stealV = -1;
    unsigned long long bestOrder = 0;
    float bestGain = 0.0f;
    int maxV;
    int vel;

    if (reusedOut != NULL) *reusedOut = 0;
    if (pool == NULL)
        return -1;
    maxV = pool_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    /* WP-92: Nach einer Pause beginnt ein neuer Akkord-Cluster; die
     * Verbrauchsmarken der Glide-Quellen werden dann zurueckgesetzt. */
    if (pool->portamentoMode >= 0)
        pool_recent_new_cluster(pool);

    /* (a1) gleiche Note bereits vorhanden -> wiederverwenden (kein Reset). */
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) && vo->note == note) ||
            (vo->state == PL_VOICE_STEALING && vo->pendingNote == note)) {
            if (vo->state == PL_VOICE_STEALING) {
                vo->pendingFactor = factor;
                vo->pendingVelocity = vel;
                vo->pendingIsHeldVoice = 0;
            } else {
                vo->factor = factor;
                vo->velocity = vel;
                vo->polyAftertouch = 0.0f;
                vo->isHeldVoice = 0;
                if (vo->envStage == PL_ENV_LEGACY)
                    vo->envStage = PL_ENV_SUSTAIN;
                if (vo->gain <= 0.0f) {
                    vo->voiceAtCur = 0.0f;
                    vo->exprGainCur = compute_vel_gain(
                        vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
                }
            }
            if (reusedOut != NULL) *reusedOut = 1;
            return v;
        }
    }

    /* (a2) WP-119: kurz ausklingende Stimme derselben Note nahtlos
     * uebernehmen (kein DSP-Reset, kein Priming, kein Humanizer-Retrigger). */
    {
        const int maxRelSamp = pool_reattach_max_samples(pool);
        int reattachV = -1;
        for (v = 0; v < maxV; v++) {
            const PL_Voice* vo = &pool->voices[v];
            if (!voice_can_reattach_same_note(pool, vo, note, maxRelSamp)) continue;
            if (reattachV < 0 || vo->gain > pool->voices[reattachV].gain + 1.0e-6f ||
                (fabsf(vo->gain - pool->voices[reattachV].gain) <= 1.0e-6f &&
                 vo->releaseSamples < pool->voices[reattachV].releaseSamples)) {
                reattachV = v;
            }
        }
        if (reattachV >= 0) {
            voice_reattach_releasing(pool, &pool->voices[reattachV], vel, factor);
            pool_recent_invalidate_note(pool, note);
            if (reusedOut != NULL) *reusedOut = 1;
            return reattachV;
        }
    }

    /* (b) freie Stimme (erste, FIFO-Reihenfolge). */
    for (v = 0; v < maxV; v++) {
        if (pool->voices[v].state == PL_VOICE_IDLE) {
            freeV = v;
            break;
        }
    }

    if (freeV >= 0) {
        PL_Voice* vo = &pool->voices[freeV];
        float startMidi = -1.0f;
        /* WP-92: Startpunkt eines polyphonen Portamento-Glides. Ohne Modus
         * oder ohne Kandidat ist das exakt `factor` (Bestandsverhalten). */
        const float startFactor =
            pool_find_portamento_start_factor(pool, note, factor, &startMidi);

        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->startFactor = startFactor;
        vo->pendingStartFactor = startFactor;
        /* Portamento: die Engine schiebt diese gebrochene MIDI-Lage pro Frame
         * Richtung Ziel und rechnet daraus den Basis-Faktor. */
        vo->glideCurMidi = startMidi;
        vo->glideCurFactor = startFactor;
        vo->pendingGlideCurMidi = startMidi;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = compute_vel_gain(
            vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
        vo->activeAgeMs = 0.0f;                /* WP-100c: frisch geboren */
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->gain = 0.0f;                       /* Attack-Blende startet bei 0 */
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envStage = PL_ENV_ATTACK;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        vo->startOrder = ++pool->orderCounter;
        /* Vorher benutzte Stimmen sauber zuruecksetzen, damit keine alten
         * PSOLA/PSYNC/LPC/Vocoder-Reste in das Priming-/Fade-Fenster lecken. */
        if (vo->ranSinceReset) {
            voice_reset_dsp_state(pool, vo, startFactor);
        } else {
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            voice_reset_all_factors(vo, startFactor);
            /* WP-101b: frische Stimme -> Eingangsblende scharf schalten. */
            vo->inFadePos = 0;
        }
        if (pool->primeSamples > 0 && vo->ranSinceReset) {
            vo->state = PL_VOICE_PRIMING;
            vo->primeRemaining = pool->primeSamples;
        } else {
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->gainInc = vo->attackInc;   /* Kaltstart-/frische Blende */
        }
        return freeV;
    }

    /* (c) keine freie Stimme: zuerst ausklingende Stimmen (RELEASING bzw.
     * verwaiste STEALING), erst danach gehaltene Stimmen — innerhalb jeder
     * Klasse quietest-first, bei Gleichstand oldest-first (analog zu
     * pool_pick_victim_primary im Unison-Pfad). */
    {
        int bestIsRel = -1;
        for (v = 0; v < maxV; v++) {
            PL_Voice* vo = &pool->voices[v];
            const int isRel = (vo->state == PL_VOICE_RELEASING ||
                               (vo->state == PL_VOICE_STEALING && vo->pendingNote < 0))
                                  ? 1
                                  : 0;
            if (stealV < 0 || isRel > bestIsRel ||
                (isRel == bestIsRel &&
                 (vo->gain < bestGain - 1e-6f ||
                  (fabsf(vo->gain - bestGain) <= 1e-6f && vo->startOrder < bestOrder)))) {
                stealV = v;
                bestIsRel = isRel;
                bestGain = vo->gain;
                bestOrder = vo->startOrder;
            }
        }
    }

    if (stealV < 0)
        return -1; /* Unerreichbar: maxVoices >= 1 garantiert mind. eine Stimme. */

    {
        PL_Voice* vo = &pool->voices[stealV];
        float startMidi = -1.0f;
        /* WP-92: Die verdraengte Note bleibt als Glide-Quelle erhalten
         * (sie bekommt kein eigenes Note-Off). */
        if (vo->note >= 0) {
            pool_recent_record(pool, vo->note,
                               (vo->glideCurMidi >= 0.0f)
                                   ? vo->glideCurMidi : (float)vo->note,
                               pool_voice_current_factor(pool, stealV));
        }
        vo->pendingNote = note;
        vo->pendingFactor = factor;
        /* WP-92: Auch beim Steal den Glide-Startpunkt bestimmen; gesetzt wird
         * er erst, wenn die alte Stimme ausgeblendet ist (kein Vorlauf-Glide
         * waehrend der 20-ms-Steal-Blende). Ohne Modus = pendingFactor. */
        vo->pendingStartFactor =
            pool_find_portamento_start_factor(pool, note, factor, &startMidi);
        vo->pendingGlideCurMidi = startMidi;
        vo->pendingVelocity = vel;
        vo->pendingIsHeldVoice = 0;
        vo->state = PL_VOICE_STEALING;         /* 20-ms-Fade-out, dann Uebernahme */
        vo->startOrder = ++pool->orderCounter; /* gilt als "neu" fuer weitere Steals */
    }
    return stealV;
}

int pl_voice_pool_note_on_vel(PL_VoicePool* pool, int note, int velocity, float factor)
{
    return pool_note_on_vel_ex(pool, note, velocity, factor, NULL);
}

/* ------------------------------------------------------------------------- */
/*        WP-100: Unison-Allokation, Clone-First-Stealing, Reconciler        */
/* ------------------------------------------------------------------------- */

static int pool_count_voices_for_note(const PL_VoicePool* pool, int maxV,
                                      int note)
{
    int v, n = 0;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
             && vo->note == note)
            || (vo->state == PL_VOICE_STEALING && vo->pendingNote == note))
            ++n;
    }
    return n;
}

/* Kleinster freier Rang >= 1 innerhalb einer Note (deterministische,
 * lueckenlose Pan-Verteilung). Reine Stack-Arbeit, keine Allokation. */
static int pool_find_unused_rank(const PL_VoicePool* pool, int maxV, int note)
{
    int used[PL_MAX_VOICES];
    int v, r;
    memset(used, 0, sizeof(used));
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int rank = -1;
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && vo->note == note)
            rank = vo->unisonRank;
        else if (vo->state == PL_VOICE_STEALING && vo->pendingNote == note)
            rank = vo->pendingUnisonRank;
        if (rank > 0 && rank < PL_MAX_VOICES)
            used[rank] = 1;
    }
    for (r = 1; r < PL_MAX_VOICES; ++r)
        if (!used[r])
            return r;
    return PL_MAX_VOICES - 1;
}

/* Vergleichsregeln der Steal-Auswahl (kleiner Gain = leiser). */
static int pool_cmp_quiet_rank_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    if (a->unisonRank > b->unisonRank) return 1;
    if (a->unisonRank < b->unisonRank) return 0;
    return a->startOrder < b->startOrder;
}

static int pool_cmp_rank_quiet_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->unisonRank > b->unisonRank) return 1;
    if (a->unisonRank < b->unisonRank) return 0;
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    return a->startOrder < b->startOrder;
}

static int pool_cmp_quiet_old(const PL_Voice* a, const PL_Voice* b)
{
    if (a->gain < b->gain - 1e-6f) return 1;
    if (a->gain > b->gain + 1e-6f) return 0;
    return a->startOrder < b->startOrder;
}

/* Primaerstimme (isClone == 0) auswaehlen. Clone-First: eine echte Taste
 * verdraengt zuerst eine Kopie und nie eine gehaltene Primaerstimme, solange
 * irgendeine Kopie/ausklingende Stimme frei wird. */
static int pool_pick_victim_primary(const PL_VoicePool* pool, int maxV)
{
    int v, best;

    /* Tier 0: erste freie Stimme. */
    for (v = 0; v < maxV; ++v)
        if (pool->voices[v].state == PL_VOICE_IDLE)
            return v;

    /* Tier 1: ausklingende Kopie (leiseste, hoechster Rang, aelteste). */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || !vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_rank_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 2: Steal, der nur eine Kopie oder Idle werden sollte. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_STEALING)
            continue;
        if (vo->pendingNote >= 0 && !vo->pendingIsClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 3: klingende Kopie - bevorzugt von der Note mit den meisten
     * Stimmen, damit Diebstahl ueber die Akkordtoene balanciert bleibt. */
    best = -1;
    {
        int bestCount = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            int cnt;
            if ((vo->state != PL_VOICE_ACTIVE
                 && vo->state != PL_VOICE_PRIMING) || !vo->isClone)
                continue;
            cnt = pool_count_voices_for_note(pool, maxV, vo->note);
            if (best < 0 || cnt > bestCount
                || (cnt == bestCount
                    && pool_cmp_rank_quiet_old(vo, &pool->voices[best]))) {
                best = v;
                bestCount = cnt;
            }
        }
    }
    if (best >= 0)
        return best;

    /* Tier 4: ausklingende Primaerstimme. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 5: letzter Ausweg (nHeld > maxV): leiseste Primaerstimme. */
    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    return best;
}

/* Kopie (isClone == 1) auswaehlen. Eine Kopie stiehlt NIE eine klingende
 * Primaerstimme. */
static int pool_pick_victim_clone(const PL_VoicePool* pool, int maxV,
                                  int allowRebalanceSteal,
                                  int targetPerNoteForOwner)
{
    int v, best;

    for (v = 0; v < maxV; ++v)
        if (pool->voices[v].state == PL_VOICE_IDLE)
            return v;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || !vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_rank_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_RELEASING || vo->isClone)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    best = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state != PL_VOICE_STEALING || vo->pendingNote >= 0)
            continue;
        if (best < 0 || pool_cmp_quiet_old(vo, &pool->voices[best]))
            best = v;
    }
    if (best >= 0)
        return best;

    /* Tier 4: nur der Reconciler darf eine ueberzaehlige Kopie umverteilen. */
    if (allowRebalanceSteal) {
        int bestExcess = 0;
        best = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            int cnt, excess;
            if ((vo->state != PL_VOICE_ACTIVE
                 && vo->state != PL_VOICE_PRIMING) || !vo->isClone)
                continue;
            cnt = pool_count_voices_for_note(pool, maxV, vo->note);
            excess = cnt - targetPerNoteForOwner;
            if (excess <= 0)
                continue;
            if (best < 0 || excess > bestExcess
                || (excess == bestExcess
                    && pool_cmp_rank_quiet_old(vo, &pool->voices[best]))) {
                best = v;
                bestExcess = excess;
            }
        }
    }
    return best;
}

/* Slot zuweisen: freie Stimme exakt wie note_on_vel initialisieren, sonst
 * 20-ms-Steal einleiten. `pool_recent_record` nur fuer Primaerstimmen. */
static int pool_assign_slot(PL_VoicePool* pool, int slot, int note, int vel,
                            float factor, float startFactor, float startMidi,
                            int isClone, int unisonRank, float polyAt)
{
    PL_Voice* vo;
    if (pool == NULL || slot < 0 || slot >= PL_MAX_VOICES)
        return -1;
    vo = &pool->voices[slot];

    if (vo->state == PL_VOICE_IDLE) {
        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->startFactor = startFactor;
        vo->pendingStartFactor = startFactor;
        vo->glideCurMidi = startMidi;
        vo->glideCurFactor = startFactor;
        vo->pendingGlideCurMidi = startMidi;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = polyAt;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = compute_vel_gain(
            vel, PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
        vo->activeAgeMs = 0.0f;                /* WP-100c: frisch geboren */
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        vo->gain = 0.0f;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        vo->envStage = PL_ENV_ATTACK;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->envRelStart = 0.0f;
        vo->envRelStep = 0.0f;
        vo->startOrder = ++pool->orderCounter;
        vo->isClone = isClone;
        vo->pendingIsClone = 0;
        vo->unisonRank = unisonRank;
        vo->pendingUnisonRank = 0;
        if (vo->ranSinceReset) {
            voice_reset_dsp_state(pool, vo, startFactor);
        } else {
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            voice_reset_all_factors(vo, startFactor);
            /* WP-101b: frischer Slot -> Eingangsblende scharf schalten. */
            vo->inFadePos = 0;
        }
        if (pool->primeSamples > 0 && vo->ranSinceReset) {
            vo->state = PL_VOICE_PRIMING;
            vo->primeRemaining = pool->primeSamples;
        } else {
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->gainInc = vo->attackInc;
        }
        return slot;
    }

    /* Nicht frei: die verdraengte Primaerstimme bleibt als Glide-Quelle
     * erhalten, Kopien tragen nichts in recent[] ein. */
    if (!vo->isClone && vo->note >= 0)
        pool_recent_record(pool, vo->note,
                           (vo->glideCurMidi >= 0.0f)
                               ? vo->glideCurMidi : (float)vo->note,
                           pool_voice_current_factor(pool, slot));
    vo->pendingNote = note;
    vo->pendingFactor = factor;
    vo->pendingStartFactor = startFactor;
    vo->pendingGlideCurMidi = startMidi;
    vo->pendingVelocity = vel;
    vo->pendingIsClone = isClone;
    vo->pendingUnisonRank = unisonRank;
    vo->pendingIsHeldVoice = 0;
    vo->state = PL_VOICE_STEALING;
    vo->startOrder = ++pool->orderCounter;
    return slot;
}

void pl_voice_pool_set_unison_mode(PL_VoicePool* pool, int mode)
{
    if (pool == NULL)
        return;
    if (mode < PL_UNISON_OFF) mode = PL_UNISON_OFF;
    if (mode > PL_UNISON_MAX) mode = PL_UNISON_MAX;
    PL_ATOMIC_STORE_RLX(&pool->unisonMode, mode);
}

int pl_voice_pool_get_unison_mode(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->unisonMode)
                          : PL_UNISON_OFF;
}

int pl_voice_pool_note_on_unison(PL_VoicePool* pool, int note, int velocity,
                                 float factor, int monoMode,
                                 uint16_t* triggeredMaskOut)
{
    int mode, maxV, vel, v, primaryV;
    int targetK;
    float startFactor, startMidi = -1.0f;
    uint16_t mask = 0u;

    if (pool == NULL)
        return -1;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);

    /* Exakter Bypass: Off (1x) ist bit-identisch zum Bestand. */
    if (mode == PL_UNISON_OFF) {
        int reused = 0;
        v = pool_note_on_vel_ex(pool, note, velocity, factor, &reused);
        if (triggeredMaskOut != NULL)
            *triggeredMaskOut = (!reused && v >= 0) ? (uint16_t)(1u << v) : 0u;
        return v;
    }

    maxV = pool_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    if (pool->portamentoMode >= 0)
        pool_recent_new_cluster(pool);

    /* Doppelte Note-On derselben Taste verdoppelt die Stimmen NICHT. */
    primaryV = -1;
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && vo->note == note && !vo->isClone) {
            primaryV = v;
            break;
        }
        if (vo->state == PL_VOICE_STEALING && vo->pendingNote == note
            && !vo->pendingIsClone) {
            primaryV = v;
            break;
        }
    }
    if (primaryV >= 0) {
        for (v = 0; v < maxV; ++v) {
            PL_Voice* vo = &pool->voices[v];
            if ((vo->state == PL_VOICE_ACTIVE
                 || vo->state == PL_VOICE_PRIMING) && vo->note == note) {
                vo->factor = factor;
                vo->velocity = vel;
                vo->polyAftertouch = 0.0f;
            } else if (vo->state == PL_VOICE_STEALING
                       && vo->pendingNote == note) {
                vo->pendingFactor = factor;
                vo->pendingVelocity = vel;
            }
        }
        if (triggeredMaskOut != NULL) *triggeredMaskOut = 0u;
        return primaryV;
    }

    /* WP-119: Primaerstimme (plus Kopien) derselben Note nahtlos aus
     * PL_VOICE_RELEASING zurueckholen, solange das Note-Off im kurzen
     * Wiederaufnahme-Fenster liegt. Kein Humanizer-Retrigger. */
    {
        const int maxRelSamp = pool_reattach_max_samples(pool);
        int reattachPrimary = -1;
        for (v = 0; v < maxV; ++v) {
            const PL_Voice* vo = &pool->voices[v];
            if (vo->isClone) continue;
            if (!voice_can_reattach_same_note(pool, vo, note, maxRelSamp)) continue;
            if (reattachPrimary < 0 || vo->gain > pool->voices[reattachPrimary].gain + 1.0e-6f ||
                (fabsf(vo->gain - pool->voices[reattachPrimary].gain) <= 1.0e-6f &&
                 vo->releaseSamples < pool->voices[reattachPrimary].releaseSamples)) {
                reattachPrimary = v;
            }
        }
        if (reattachPrimary >= 0) {
            voice_reattach_releasing(pool, &pool->voices[reattachPrimary], vel, factor);
            for (v = 0; v < maxV; ++v) {
                PL_Voice* vo = &pool->voices[v];
                if (v == reattachPrimary) continue;
                if (vo->isClone && voice_can_reattach_same_note(pool, vo, note, maxRelSamp))
                    voice_reattach_releasing(pool, vo, vel, factor);
            }
            pool_recent_invalidate_note(pool, note);
            if (monoMode == 0) {
                pool->unisonFillTimerMs = 0.0f;
                pool->unisonFillPending = 1;
            }
            if (triggeredMaskOut != NULL) *triggeredMaskOut = 0u;
            return reattachPrimary;
        }
    }

    /* Portamento-Start EINMAL pro MIDI-Note berechnen. */
    startFactor = pool_find_portamento_start_factor(pool, note, factor,
                                                    &startMidi);

    primaryV = pool_pick_victim_primary(pool, maxV);
    if (primaryV < 0)
        return -1;
    pool_assign_slot(pool, primaryV, note, vel, factor, startFactor, startMidi,
                     0, 0, 0.0f);
    mask |= (uint16_t)(1u << primaryV);

    if (monoMode != 0) {
        targetK = (mode == PL_UNISON_FILL) ? maxV
                                           : PL_VP_MIN(mode + 1, maxV);
        for (v = 1; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note);
            pool_assign_slot(pool, slot, note, vel, factor, startFactor,
                             startMidi, 1, rank, 0.0f);
            mask |= (uint16_t)(1u << slot);
        }
    } else if (mode != PL_UNISON_FILL) {
        targetK = PL_VP_MIN(mode + 1, maxV);
        for (v = 1; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note);
            pool_assign_slot(pool, slot, note, vel, factor, startFactor,
                             startMidi, 1, rank, 0.0f);
            mask |= (uint16_t)(1u << slot);
        }
    }
    /* Fill in MIDI Poly: erst nach der Entprellung auffuellen. Auch der
     * Top-up eines 2x/3x/4x-Akkords nach einer Ueberlappung laeuft so. */
    if (monoMode == 0) {
        pool->unisonFillTimerMs = 0.0f;
        pool->unisonFillPending = 1;
    }

    if (triggeredMaskOut != NULL)
        *triggeredMaskOut = mask;
    return primaryV;
}

int pl_voice_pool_takeover_unison_vel(PL_VoicePool* pool, int note,
                                      int velocity, float factor,
                                      uint16_t* triggeredMaskOut)
{
    int mode, maxV, vel, v, targetK, nNon = 0, kept, primaryV = -1;
    int order[PL_MAX_VOICES];
    uint16_t mask = 0u;

    if (pool == NULL || note < 0 || note > 127)
        return -1;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);

    if (mode == PL_UNISON_OFF) {
        v = pl_voice_pool_takeover_note_vel(pool, note, velocity, factor);
        if (triggeredMaskOut != NULL)
            *triggeredMaskOut = 0u;
        return v;
    }

    maxV = pool_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);
    targetK = (mode == PL_UNISON_FILL) ? maxV : PL_VP_MIN(mode + 1, maxV);

    for (v = 0; v < maxV; ++v) {
        if (pool->voices[v].state != PL_VOICE_IDLE)
            ++nNon;
    }
    if (nNon == 0)
        return -1;   /* Erster Ton aus der Stille: note_on_unison (Kaltstart) */

    /* Nur EINE Recent-Quelle je MIDI-Note eintragen (erste klingende Stimme). */
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        if (vo->note >= 0)
            pool_recent_record(pool, vo->note,
                               (vo->glideCurMidi >= 0.0f)
                                   ? vo->glideCurMidi : (float)vo->note,
                               pool_voice_current_factor(pool, v));
        break;
    }

    /* Uebernahme-Reihenfolge: Primaerstimme zuerst, dann nach Rang. */
    {
        int n = 0;
        for (v = 0; v < maxV; ++v) {
            if (pool->voices[v].state == PL_VOICE_IDLE)
                continue;
            order[n++] = v;
        }
        for (v = 1; v < n; ++v) {
            const int idx = order[v];
            const PL_Voice* vi = &pool->voices[idx];
            int j = v - 1;
            while (j >= 0) {
                const PL_Voice* vj = &pool->voices[order[j]];
                int before = (vi->isClone < vj->isClone)
                    || (vi->isClone == vj->isClone
                        && (vi->unisonRank < vj->unisonRank
                            || (vi->unisonRank == vj->unisonRank
                                && idx < order[j])));
                if (before)
                    break;
                order[j + 1] = order[j];
                --j;
            }
            order[j + 1] = idx;
        }
    }

    kept = (targetK < nNon) ? targetK : nNon;
    for (v = 0; v < kept; ++v) {
        int idx = order[v];
        PL_Voice* vo = &pool->voices[idx];
        int   oldNote = vo->note;
        float oldMidi = (vo->glideCurMidi >= 0.0f)
                            ? vo->glideCurMidi : (float)oldNote;
        /* WP-100c: Portamento nur bei echter Ueberlappung; aus einer gerade
         * losgelassenen Stimme nur innerhalb des gewaehlten ms-Fensters. */
        const int wasReleasing = (vo->state == PL_VOICE_RELEASING);
        const float oldReleaseAgeMs = vo->releaseAgeMs;
        int allowPortamento;

        if (pool->portamentoMode < 0)
            allowPortamento = 0;
        else if (pool->portamentoMode >= PL_PORTAMENTO_ALWAYS)
            allowPortamento = 1;
        else if (wasReleasing)
            allowPortamento = (pool->portamentoMode > 0
                && oldReleaseAgeMs <= (float)pool->portamentoMode) ? 1 : 0;
        else
            allowPortamento = 1;

        if (vo->state == PL_VOICE_RELEASING
            || vo->state == PL_VOICE_STEALING) {
            const int sameReatt = (wasReleasing && oldNote == note);
            if (vo->gain < 0.0f) vo->gain = 0.0f;
            if (vo->gain > 1.0f) vo->gain = 1.0f;
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            vo->gainInc = (sameReatt && vo->gain < 1.0f && pool->primeFadeInc > 0.0f)
                              ? pool->primeFadeInc
                              : vo->attackInc;
            if (vo->envStage == PL_ENV_RELEASE) {
                if (sameReatt &&
                    (vo->envPreRelStage == PL_ENV_ATTACK || vo->envPreRelStage == PL_ENV_DECAY ||
                     vo->envPreRelStage == PL_ENV_SUSTAIN)) {
                    vo->envStage = vo->envPreRelStage;
                } else {
                    vo->envStage = PL_ENV_SUSTAIN;
                }
                vo->envRelStart = 0.0f;
                vo->envRelStep = 0.0f;
            }
        }

        vo->note = note;
        vo->pendingNote = -1;
        vo->factor = factor;
        vo->pendingFactor = factor;
        vo->velocity = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->isHeldVoice = 0;
        vo->pendingIsHeldVoice = 0;
        /* WP-100: Primaerstimme bleibt Rang 0, alle weiteren werden Kopien. */
        vo->isClone = (v == 0) ? 0 : 1;
        vo->unisonRank = v;
        vo->pendingIsClone = 0;
        vo->pendingUnisonRank = 0;

        if (pool->glideMs <= 0.0f) {
            voice_reset_all_factors(vo, factor);
            vo->startFactor = factor;
            vo->glideCurMidi = -1.0f;
            vo->glideCurFactor = factor;
        } else {
            vo->startFactor = pool_voice_current_factor(pool, idx);
            if (allowPortamento && oldNote >= 0) {
                vo->glideCurMidi = oldMidi;
                vo->glideCurFactor = vo->startFactor;
            } else {
                vo->glideCurMidi = -1.0f;
                vo->glideCurFactor = factor;
            }
        }
        if (v == 0)
            primaryV = idx;
    }

    /* Ueberzaehlige Stimmen (z.B. Poly-Akkord -> Mono oder 4x -> 2x) sauber
     * ausblenden. */
    for (v = kept; v < nNon; ++v) {
        PL_Voice* vo = &pool->voices[order[v]];
        vo->pendingNote = -1;
        vo->polyAftertouch = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        voice_begin_release(pool, vo);
        vo->state = PL_VOICE_RELEASING;
    }

    /* Zu wenige Stimmen: mit dem Glide-Zustand der Primaerstimme auffuellen. */
    if (kept < targetK && kept > 0) {
        const PL_Voice* pv = &pool->voices[primaryV];
        for (v = kept; v < targetK; ++v) {
            int slot = pool_pick_victim_clone(pool, maxV, 0, 0);
            int rank;
            if (slot < 0)
                break;
            rank = pool_find_unused_rank(pool, maxV, note);
            pool_assign_slot(pool, slot, note, vel, factor,
                             pv->startFactor, pv->glideCurMidi, 1, rank,
                             0.0f);
            mask |= (uint16_t)(1u << slot);
        }
    }

    if (kept <= 0)
        return -1;
    if (triggeredMaskOut != NULL)
        *triggeredMaskOut = mask;
    return primaryV;
}

uint16_t pl_voice_pool_reconcile_unison(PL_VoicePool* pool, float dtMs,
                                        int monoMode, int forceNow)
{
    typedef struct {
        int   note;
        int   primaryIdx;
        int   count;
        int   target;
        int   vel;
        float factor;
        float curFactor;
        float curMidi;
        float polyAt;
    } HeldUni;
    HeldUni held[PL_MAX_VOICES];
    int nHeld = 0;
    int mode, maxV, i, v, paramChanged;
    uint16_t mask = 0u;

    (void)monoMode;
    if (pool == NULL)
        return 0u;
    mode = PL_ATOMIC_LOAD_RLX(&pool->unisonMode);
    maxV = pool_effective_max(pool);

    paramChanged = (mode != pool->lastReconcileMode)
                || (maxV != pool->lastReconcileMaxV);
    if (paramChanged) {
        pool->lastReconcileMode = mode;
        pool->lastReconcileMaxV = maxV;
        pool->unisonFillPending = 1;
        pool->unisonFillTimerMs = PL_UNISON_FILL_DEBOUNCE_MS;
    }
    if (!pool->unisonFillPending && !forceNow)
        return 0u;

    if (!isfinite(dtMs) || !(dtMs > 0.0f))
        dtMs = 0.0f;
    pool->unisonFillTimerMs += dtMs;
    if (!forceNow && !paramChanged
        && pool->unisonFillTimerMs < PL_UNISON_FILL_DEBOUNCE_MS)
        return 0u;

    /* Case A: Off (1x). Kopien klickfrei ausblenden. */
    if (mode == PL_UNISON_OFF) {
        for (v = 0; v < maxV; ++v) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->isClone
                && (vo->state == PL_VOICE_ACTIVE
                    || vo->state == PL_VOICE_PRIMING)) {
                vo->releaseAgeMs = 0.0f;
                vo->releaseSamples = 0;
                voice_begin_release(pool, vo);
                vo->state = PL_VOICE_RELEASING;
                vo->polyAftertouch = 0.0f;
            }
            if (vo->state == PL_VOICE_STEALING && vo->pendingIsClone) {
                vo->pendingNote = -1;
                vo->pendingIsClone = 0;
                vo->pendingUnisonRank = 0;
            }
        }
        pool->unisonFillPending = 0;
        return 0u;
    }

    /* Case B: 2x/3x/4x/Fill. Gehaltene Primaer-Noten einsammeln. */
    for (v = 0; v < maxV; ++v) {
        const PL_Voice* vo = &pool->voices[v];
        int note = -1;
        float factor = 1.0f, curFactor = 1.0f, curMidi = -1.0f, polyAt = 0.0f;
        int vel = 127;
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && !vo->isClone) {
            note = vo->note;
            vel = vo->velocity;
            factor = vo->factor;
            curMidi = vo->glideCurMidi;
            curFactor = (curMidi >= 0.0f)
                            ? pool_voice_current_factor(pool, v) : vo->factor;
            polyAt = vo->polyAftertouch;
        } else if (vo->state == PL_VOICE_STEALING && vo->pendingNote >= 0
                   && !vo->pendingIsClone) {
            note = vo->pendingNote;
            vel = vo->pendingVelocity;
            factor = vo->pendingFactor;
            curMidi = vo->pendingGlideCurMidi;
            curFactor = vo->pendingStartFactor;
            polyAt = 0.0f;
        }
        if (note < 0)
            continue;
        {
            int dup = 0;
            for (i = 0; i < nHeld; ++i)
                if (held[i].note == note)
                    dup = 1;
            if (dup)
                continue;
        }
        if (nHeld >= PL_MAX_VOICES)
            break;
        held[nHeld].note = note;
        held[nHeld].primaryIdx = v;
        held[nHeld].count = 0;
        held[nHeld].target = 1;
        held[nHeld].vel = vel;
        held[nHeld].factor = factor;
        held[nHeld].curFactor = curFactor;
        held[nHeld].curMidi = curMidi;
        held[nHeld].polyAt = polyAt;
        ++nHeld;
    }

    /* Aufsteigend nach Notennummer (deterministische Restverteilung). */
    for (v = 1; v < nHeld; ++v) {
        HeldUni tmp = held[v];
        int j = v - 1;
        while (j >= 0 && held[j].note > tmp.note) {
            held[j + 1] = held[j];
            --j;
        }
        held[j + 1] = tmp;
    }

    if (nHeld == 0) {
        pool->unisonFillPending = 0;
        return 0u;
    }
    for (i = 0; i < nHeld; ++i)
        held[i].count = pool_count_voices_for_note(pool, maxV, held[i].note);

    /* Zielzahlen. */
    if (mode == PL_UNISON_FILL) {
        const int base = maxV / nHeld;
        const int rem = maxV % nHeld;
        for (i = 0; i < nHeld; ++i)
            held[i].target = base + ((i < rem) ? 1 : 0);
    } else {
        const int K = mode + 1;
        int budget = maxV - nHeld;
        int any = 1;
        for (i = 0; i < nHeld; ++i)
            held[i].target = 1;
        while (budget > 0 && any) {
            any = 0;
            for (i = 0; i < nHeld && budget > 0; ++i) {
                if (held[i].target < K) {
                    ++held[i].target;
                    --budget;
                    any = 1;
                }
            }
        }
    }

    /* Ueberzaehlige Kopien abbauen (live 4x -> 2x / Fill -> 2x). */
    for (i = 0; i < nHeld; ++i) {
        while (held[i].count > held[i].target) {
            int best = -1, bestRank = -1, bestSteal = 0;
            for (v = 0; v < maxV; ++v) {
                PL_Voice* vo = &pool->voices[v];
                int isSteal = 0, rank = -1;
                if (vo->state == PL_VOICE_STEALING && vo->pendingIsClone
                    && vo->pendingNote == held[i].note) {
                    isSteal = 1;
                    rank = vo->pendingUnisonRank;
                } else if ((vo->state == PL_VOICE_ACTIVE
                            || vo->state == PL_VOICE_PRIMING)
                           && vo->isClone && vo->note == held[i].note) {
                    rank = vo->unisonRank;
                } else {
                    continue;
                }
                if (best < 0 || rank > bestRank
                    || (rank == bestRank && isSteal && !bestSteal)) {
                    best = v;
                    bestRank = rank;
                    bestSteal = isSteal;
                }
            }
            if (best < 0)
                break;
            if (pool->voices[best].state == PL_VOICE_STEALING) {
                pool->voices[best].pendingNote = -1;
                pool->voices[best].pendingIsClone = 0;
                pool->voices[best].pendingUnisonRank = 0;
            } else {
                pool->voices[best].releaseAgeMs = 0.0f;
                pool->voices[best].releaseSamples = 0;
                voice_begin_release(pool, &pool->voices[best]);
                pool->voices[best].state = PL_VOICE_RELEASING;
                pool->voices[best].polyAftertouch = 0.0f;
            }
            --held[i].count;
        }
    }

    /* Unterbelegte Noten auffuellen, round-robin. */
    {
        int any = 1;
        while (any) {
            any = 0;
            for (i = 0; i < nHeld; ++i) {
                int slot, rank, owner = -1;
                if (held[i].count >= held[i].target)
                    continue;
                any = 1;
                slot = pool_pick_victim_clone(pool, maxV, 0, 0);
                if (slot < 0) {
                    /* Ausgleich: die Kopie der Note mit dem groessten
                     * Ueberschuss umhaengen (nur Fill braucht das aktiv;
                     * 2x..4x nutzt es nur, wenn eine Note zu viel hat). */
                    int bestExcess = 0, bestV = -1, bestRank = -1;
                    int j;
                    for (j = 0; j < nHeld; ++j) {
                        int excess = held[j].count - held[j].target;
                        if (excess <= 0)
                            continue;
                        for (v = 0; v < maxV; ++v) {
                            PL_Voice* vo = &pool->voices[v];
                            if ((vo->state != PL_VOICE_ACTIVE
                                 && vo->state != PL_VOICE_PRIMING)
                                || !vo->isClone || vo->note != held[j].note)
                                continue;
                            if (bestV < 0 || excess > bestExcess
                                || (excess == bestExcess
                                    && vo->unisonRank > bestRank)) {
                                bestExcess = excess;
                                bestV = v;
                                bestRank = vo->unisonRank;
                                owner = j;
                            }
                        }
                    }
                    if (bestV < 0)
                        break;
                    slot = bestV;
                }
                rank = pool_find_unused_rank(pool, maxV, held[i].note);
                pool_assign_slot(pool, slot, held[i].note, held[i].vel,
                                 held[i].factor, held[i].curFactor,
                                 held[i].curMidi, 1, rank, held[i].polyAt);
                ++held[i].count;
                if (owner >= 0 && held[owner].count > 0)
                    --held[owner].count;
                mask |= (uint16_t)(1u << slot);
            }
        }
    }

    pool->unisonFillPending = 0;
    return mask;
}

/* Dauerhaft gehaltene Note (WP-46 Schritt 3): siehe Header. Der Audio-Thread
 * ruft diese Funktion einmal pro FREE-Block auf; sie ist damit idempotent:
 * klingt die Note bereits, wird nur der Ziel-Faktor nachgezogen. */
int pl_voice_pool_hold_note(PL_VoicePool* pool, int note, float factor)
{
    int v, nV;

    if (pool == NULL || note < 0 || note > 127)
        return -1;
    nV = pool_effective_max(pool);
    if (nV < 1)
        nV = 1;

    /* (a) Note klingt bereits -> nur Ziel-Faktor nachziehen (Glide). */
    for (v = 0; v < nV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->note == note
            && (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)) {
            vo->factor = factor;
            vo->startFactor = factor;   /* WP-92: gehaltene Note snappt */
            vo->glideCurMidi = -1.0f;   /* FREE: kein Noten-Portamento */
            vo->glideCurFactor = factor;
            vo->isHeldVoice = 1;
            vo->envStage = PL_ENV_LEGACY;
            return v;
        }
    }

    /* (b) Erste freie Stimme; im Ein-Stimmen-Modus ist das Stimme 0. Gibt es
     * keine freie Stimme, wird Stimme 0 uebernommen (FREE betreibt genau
     * eine Stimme). */
    v = -1;
    {
        int k;
        for (k = 0; k < nV; k++) {
            if (pool->voices[k].state == PL_VOICE_IDLE) {
                v = k;
                break;
            }
        }
    }
    if (v < 0)
        v = 0;

    {
        PL_Voice* vo = &pool->voices[v];
        /* Ausklingende (RELEASING/STEALING) Stimme wird OHNE neue Blende
         * uebernommen: der aktuelle Gain bleibt, damit nach Panik/All-Notes-Off
         * keine Luecke entsteht. */
        const int reuse = (vo->state == PL_VOICE_RELEASING
                           || vo->state == PL_VOICE_STEALING);

        vo->note          = note;
        vo->pendingNote   = -1;
        vo->factor        = factor;
        vo->pendingFactor = factor;
        vo->startFactor   = factor;   /* WP-92: Snap, kein Portamento */
        vo->pendingStartFactor = factor;
        vo->glideCurMidi  = -1.0f;
        vo->glideCurFactor = factor;
        vo->pendingGlideCurMidi = -1.0f;
        vo->velocity      = 127;
        vo->pendingVelocity = 127;
        vo->isHeldVoice   = 1;
        vo->pendingIsHeldVoice = 1;
        vo->envStage      = PL_ENV_LEGACY;
        vo->envPreRelStage = PL_ENV_LEGACY;
        vo->releaseSamples = 0;
        vo->envRelStart   = 0.0f;
        vo->envRelStep    = 0.0f;
        if (!reuse) {
            vo->gain = 0.0f;
            vo->polyAftertouch = 0.0f;
            vo->voiceAtCur = 0.0f;
            vo->exprGainCur = 1.0f;
            memset(vo->apX1, 0, sizeof(vo->apX1));
            memset(vo->apY1, 0, sizeof(vo->apY1));
            vo->startOrder = ++pool->orderCounter;
        } else if (vo->gain > 1.0f) {
            vo->gain = 1.0f;
        }
        vo->gainInc       = vo->attackInc;
        vo->state         = PL_VOICE_ACTIVE;
        vo->primeRemaining = 0;
        /* Faktor-Snap: die gehaltene Note steht sofort auf ihrem Ziel. Nur die
         * Amplitude blendet (bei einer freien Stimme) ein. */
        voice_reset_all_factors(vo, factor);
        return v;
    }
}

/* WP-81a: slot-genaue Aktivierung fuer feste Harmonie-Rollen. */
int pl_voice_pool_activate_slot(PL_VoicePool* pool, int voice, int note,
                                int velocity, float factor)
{
    PL_Voice* vo;
    int maxV, vel, reuse, useAdsr;

    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES
        || note < 0 || note > 127)
        return -1;
    maxV = pool_effective_max(pool);
    if (voice >= maxV)
        return -1;
    if (!isfinite(factor) || factor <= 0.0f)
        factor = 1.0f;
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    vo = &pool->voices[voice];
    useAdsr = (PL_ATOMIC_LOAD_RLX(&pool->harmonyEnvEnabled) != 0
               && !pool_env_is_default(pool)) ? 1 : 0;

    /* WP-81a Smooth-Fix: eine bereits klingende (oder vorbereitende) Rolle
     * auch bei GEAENDERTER Zielnote in-place nachziehen. Kein gain-Reset, kein
     * DSP-Ringpuffer-Reset, kein erneutes Priming: die Stimme bleibt hoerbar
     * und der neue Faktor folgt der Glide-Glaettung. Ein harter Klick bzw.
     * eine ~30-ms-Luecke beim diatonischen Notenwechsel entsteht so nicht. */
    if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING) {
        vo->note            = note;
        vo->pendingNote     = -1;
        vo->factor          = factor;
        vo->pendingFactor   = factor;
        /* Harmonizer-Rollen sind kein Noten-Portamento. Der geglaettete
         * Basis-Faktor (glideCurFactor) bleibt bewusst stehen: WP-99b laesst
         * Offset-Aenderungen mit Glide laufen, statt sie zu snappen. */
        vo->glideCurMidi    = -1.0f;
        vo->velocity        = vel;
        vo->pendingVelocity = vel;
        /* WP-114c: Legato-Akkordwechsel lassen Gain und ADSR-Stadium stehen.
         * Beim Wechsel von Legacy auf ADSR bleibt die laufende Stimme auf
         * Sustain-Niveau statt auf 0 zurueckzufallen. */
        vo->isHeldVoice     = useAdsr ? 0 : 1;
        if (useAdsr) {
            if (vo->envStage == PL_ENV_LEGACY)
                vo->envStage = PL_ENV_SUSTAIN;
        } else {
            vo->envStage = PL_ENV_LEGACY;
        }
        return voice;
    }
    if (vo->state == PL_VOICE_STEALING && vo->pendingNote == note) {
        vo->pendingFactor = factor;
        vo->pendingVelocity = vel;
        vo->pendingIsHeldVoice = useAdsr ? 0 : 1;
        return voice;
    }

    reuse = (vo->state == PL_VOICE_RELEASING || vo->state == PL_VOICE_STEALING);

    vo->note            = note;
    vo->pendingNote     = -1;
    vo->factor          = factor;
    vo->pendingFactor   = factor;
    vo->velocity        = vel;
    vo->pendingVelocity = vel;
    vo->polyAftertouch  = 0.0f;
    vo->isHeldVoice     = useAdsr ? 0 : 1;
    vo->pendingIsHeldVoice = useAdsr ? 0 : 1;
    vo->envStage        = useAdsr ? PL_ENV_ATTACK : PL_ENV_LEGACY;
    vo->envPreRelStage = PL_ENV_LEGACY;
    vo->releaseAgeMs = 0.0f;
    vo->releaseSamples = 0;
    vo->envRelStart     = 0.0f;
    vo->envRelStep      = 0.0f;

    if (!reuse) {
        vo->gain = 0.0f;
        vo->voiceAtCur = 0.0f;
        vo->exprGainCur = 1.0f;
        memset(vo->apX1, 0, sizeof(vo->apX1));
        memset(vo->apY1, 0, sizeof(vo->apY1));
        vo->startOrder = ++pool->orderCounter;
        /* WP-92: Ein Rollenwechsel ist kein Portamento -> Start = Ziel. */
        vo->startFactor = factor;
        vo->pendingStartFactor = factor;
        vo->glideCurMidi = -1.0f;
        vo->glideCurFactor = factor;
        vo->pendingGlideCurMidi = -1.0f;
        if (vo->ranSinceReset)
            voice_reset_dsp_state(pool, vo, factor);
        else {
            voice_reset_all_factors(vo, factor);
            /* WP-101b: frische Harmoniestimme -> Eingangsblende scharf. */
            vo->inFadePos = 0;
        }

        if (pool->primeSamples > 0 && vo->ranSinceReset) {
            vo->state = PL_VOICE_PRIMING;
            vo->primeRemaining = pool->primeSamples;
        } else {
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->gainInc = vo->attackInc;
        }
    } else {
        /* Ausklingende Stimme ohne neue Blende uebernehmen; der Faktor folgt
         * der normalen Glide-Glaettung (kein harter Sprung). */
        if (vo->gain < 0.0f) vo->gain = 0.0f;
        if (vo->gain > 1.0f) vo->gain = 1.0f;
        vo->state = PL_VOICE_ACTIVE;
        vo->primeRemaining = 0;
        vo->gainInc = vo->attackInc;
    }
    return voice;
}

void pl_voice_pool_retrigger_harmony_slots(PL_VoicePool* pool,
                                           uint16_t slotMask)
{
    int v;

    if (pool == NULL || slotMask == 0u)
        return;
    if (PL_ATOMIC_LOAD_RLX(&pool->harmonyEnvEnabled) == 0
        || pool_env_is_default(pool))
        return;
    for (v = 0; v < PL_MAX_VOICES; ++v) {
        PL_Voice* vo;
        if ((slotMask & (uint16_t)(1u << v)) == 0u)
            continue;
        vo = &pool->voices[v];
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            voice_trigger_harmony_reattack(pool, vo);
    }
}

void pl_voice_pool_release_slot(PL_VoicePool* pool, int voice)
{
    PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING
        || vo->state == PL_VOICE_STEALING) {
        vo->pendingNote = -1;
        vo->polyAftertouch = 0.0f;
        vo->releaseAgeMs = 0.0f;
        vo->releaseSamples = 0;
        voice_begin_release(pool, vo);
        vo->state = PL_VOICE_RELEASING;
    }
}

/* Stimmen-Uebernahme (WP-49): siehe Header. Kein neues Einschwingen, kein
 * Fade-out - nur Note und Ziel-Faktor auf die laufende Stimme. */
int pl_voice_pool_takeover_note(PL_VoicePool* pool, int note, float factor)
{
    return pl_voice_pool_takeover_note_vel(pool, note, 127, factor);
}

int pl_voice_pool_takeover_note_vel(PL_VoicePool* pool, int note, int velocity,
                                    float factor)
{
    int v, maxV;
    int vel;
    if (pool == NULL || note < 0 || note > 127)
        return -1;
    maxV = pool_effective_max(pool);
    vel = (velocity < 1) ? 1 : (velocity > 127 ? 127 : velocity);

    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        int   oldNote;
        float oldMidi;
        int   wasReleasing;
        float oldReleaseAgeMs;
        int   allowPortamento;

        if (vo->state == PL_VOICE_IDLE)
            continue;

        /* WP-92: Die uebernommene Note bleibt als Glide-Quelle erhalten. */
        oldNote = vo->note;
        oldMidi = (vo->glideCurMidi >= 0.0f) ? vo->glideCurMidi
                                             : (float)oldNote;
        if (oldNote >= 0) {
            pool_recent_record(pool, oldNote, oldMidi,
                               pool_voice_current_factor(pool, v));
        }

        /* WP-100c: echte Ueberlappung (ACTIVE/PRIMING) gleitet immer; aus
         * einer gerade losgelassenen Stimme (RELEASING) nur im ms-Fenster;
         * Off (-1) nie und Overlap (0) nie aus einer losgelassenen Note. */
        wasReleasing = (vo->state == PL_VOICE_RELEASING);
        oldReleaseAgeMs = vo->releaseAgeMs;
        if (pool->portamentoMode < 0)
            allowPortamento = 0;
        else if (pool->portamentoMode >= PL_PORTAMENTO_ALWAYS)
            allowPortamento = 1;
        else if (wasReleasing)
            allowPortamento = (pool->portamentoMode > 0
                && oldReleaseAgeMs <= (float)pool->portamentoMode) ? 1 : 0;
        else
            allowPortamento = 1;

        /* Ausklingende Stimme (Note-Off bzw. Steal bereits eingeleitet):
         * ohne neue Blende uebernehmen. Der Gain bleibt, wo er ist, und
         * laeuft von dort mit der normalen Attack-Rampe weiter - so entsteht
         * weder ein Aussetzer noch ein Klick. */
        if (vo->state == PL_VOICE_RELEASING || vo->state == PL_VOICE_STEALING) {
            const int sameReatt = (wasReleasing && oldNote == note);
            if (vo->gain < 0.0f) vo->gain = 0.0f;
            if (vo->gain > 1.0f) vo->gain = 1.0f;
            vo->state = PL_VOICE_ACTIVE;
            vo->primeRemaining = 0;
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            vo->gainInc = (sameReatt && vo->gain < 1.0f && pool->primeFadeInc > 0.0f)
                              ? pool->primeFadeInc
                              : vo->attackInc;
            if (vo->envStage == PL_ENV_RELEASE) {
                if (sameReatt &&
                    (vo->envPreRelStage == PL_ENV_ATTACK || vo->envPreRelStage == PL_ENV_DECAY ||
                     vo->envPreRelStage == PL_ENV_SUSTAIN)) {
                    vo->envStage = vo->envPreRelStage;
                } else {
                    vo->envStage = PL_ENV_SUSTAIN;
                }
                vo->envRelStart = 0.0f;
                vo->envRelStep = 0.0f;
            }
        }
        /* ACTIVE/PRIMING: Zustand, Gain und Priming bleiben unveraendert. */

        vo->note          = note;
        vo->pendingNote   = -1;
        vo->factor        = factor;
        vo->pendingFactor = factor;
        vo->velocity      = vel;
        vo->pendingVelocity = vel;
        vo->polyAftertouch = 0.0f;
        vo->isHeldVoice   = 0;
        vo->pendingIsHeldVoice = 0;

        if (pool->glideMs <= 0.0f) {
            /* Kein Glide: Ziel sofort setzen. Die Engine folgt bei tau == 0
             * zwar ebenfalls sofort, aber erst am naechsten Analyse-Frame
             * (Hop); der Snap nimmt diese Hop-Verzoegerung aus dem
             * Spielgefuehl und aus der angezeigten Tonhoehe. */
            voice_reset_all_factors(vo, factor);
            vo->startFactor = factor;       /* WP-92: keine Glide-Quelle */
            vo->glideCurMidi = -1.0f;
            vo->glideCurFactor = factor;
        } else {
            /* WP-92: Bei laufendem Glide ist der aktuelle Ist-Faktor der
             * Startpunkt. So kann ein spaeteres Priming-Ende den laufenden
             * Glide nicht auf einen veralteten Startpunkt zuruecksetzen. */
            vo->startFactor = pool_voice_current_factor(pool, v);
            /* Portamento (Mono-Legato): Quelllage ist die alte Note bzw. die
             * laufende Zwischenlage der Stimme; die Engine schiebt sie pro
             * Frame auf die neue Zielnote. */
            if (allowPortamento && oldNote >= 0) {
                vo->glideCurMidi = oldMidi;
                vo->glideCurFactor = vo->startFactor;
            } else {
                vo->glideCurMidi = -1.0f;
                vo->glideCurFactor = vo->factor;
            }
        }
        return v;
    }
    return -1;
}

void pl_voice_pool_note_off(PL_VoicePool* pool, int note)
{
    int v;
    int maxV;
    if (pool == NULL)
        return;
    maxV = pool_effective_max(pool);
    /* WP-100: ALLE Stimmen dieser Note freigeben (Primaer + alle Kopien).
     * Nur die Primaerstimme traegt sich in recent[] ein; in Off (1x) ist
     * isClone immer 0 -> exakt das Bestandsverhalten. */
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        if ((vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_PRIMING)
            && vo->note == note) {
            /* WP-92: Die losgelassene Note wird zur Glide-Quelle (LEGATO: bis
             * 150 ms, ALWAYS: unbeschraenkt). Gespeichert wird die tatsaechlich
             * gehoerte Zwischenlage - ein Loslassen mitten im Glide setzt den
             * naechsten Glide also nahtlos fort. */
            if (!vo->isClone)
                pool_recent_record(pool, note,
                                   (vo->glideCurMidi >= 0.0f)
                                       ? vo->glideCurMidi : (float)note,
                                   pool_voice_current_factor(pool, v));
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            voice_begin_release(pool, vo);
            vo->state = PL_VOICE_RELEASING;
            vo->polyAftertouch = 0.0f;
        } else if (vo->state == PL_VOICE_STEALING
                   && vo->pendingNote == note) {
            /* Steht die Note noch in der Steal-Warteschlange, wird sie
             * verworfen. */
            vo->pendingNote = -1;
            vo->pendingIsClone = 0;
            vo->pendingUnisonRank = 0;
            vo->pendingIsHeldVoice = 0;
        }
    }
    if (PL_ATOMIC_LOAD_RLX(&pool->unisonMode) != PL_UNISON_OFF) {
        pool->unisonFillTimerMs = 0.0f;
        pool->unisonFillPending = 1;
    }
}

void pl_voice_pool_all_off(PL_VoicePool* pool)
{
    int v;
    int maxV;
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->channelPressure, 0.0f);
    maxV = pool_effective_max(pool);
    for (v = 0; v < maxV; v++) {
        PL_Voice* vo = &pool->voices[v];
        vo->pendingNote = -1;
        vo->pendingIsClone = 0;
        vo->pendingUnisonRank = 0;
        vo->polyAftertouch = 0.0f;
        if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_STEALING
            || vo->state == PL_VOICE_PRIMING) {
            /* WP-92: All-Notes-Off loescht die Recent-History NICHT, sondern
             * traegt die klingenden Noten als Glide-Quellen ein. So bleibt
             * ein "Always"-Glide nach einer Panik moeglich. */
            if (vo->note >= 0 && vo->state != PL_VOICE_STEALING)
                pool_recent_record(pool, vo->note,
                                   (vo->glideCurMidi >= 0.0f)
                                       ? vo->glideCurMidi
                                       : (float)vo->note,
                                   pool_voice_current_factor(pool, v));
            vo->releaseAgeMs = 0.0f;
            vo->releaseSamples = 0;
            voice_begin_release(pool, vo);
            vo->state = PL_VOICE_RELEASING;
        }
    }
}

/* WP-46 Schritt 5: externer Faktor-Override. Neutrale Loeschung setzt
 * valid = 0 und einen harmlosen Wert; das Feld wird dann nicht gelesen. */
void pl_voice_pool_set_factor_override(PL_VoicePool* pool, int voice,
                                       float factor, int valid)
{
    PL_Voice* vo;
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return;
    vo = &pool->voices[voice];
    if (!valid || !isfinite(factor) || factor <= 0.0f) {
        vo->factorOverride = 1.0f;
        vo->factorOverrideValid = 0;
        return;
    }
    vo->factorOverride = factor;
    vo->factorOverrideValid = 1;
}

int pl_voice_pool_get_factor_override_valid(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return pool->voices[voice].factorOverrideValid;
}

float pl_voice_pool_get_factor_override(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 1.0f;
    return pool->voices[voice].factorOverride;
}

void pl_voice_pool_set_voice_factor(PL_VoicePool* pool, int voice, float factor)
{
    int maxV;
    if (pool == NULL)
        return;
    maxV = pool_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    {
        PL_Voice* vo = &pool->voices[voice];
        if (vo->state == PL_VOICE_STEALING)
            vo->pendingFactor = factor;
        else if (vo->state == PL_VOICE_ACTIVE || vo->state == PL_VOICE_RELEASING
                 || vo->state == PL_VOICE_PRIMING) {
            vo->factor = factor;
            vo->appliedFactor = factor;   /* Paket I.4: Telemetrie */
        }
    }
}

void pl_voice_pool_snap_voice_factor(PL_VoicePool* pool, int voice, float factor)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL)
        return;
    maxV = pool_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_STEALING) {
        vo->pendingFactor = factor;
        return;
    }
    if (vo->state != PL_VOICE_ACTIVE && vo->state != PL_VOICE_RELEASING
        && vo->state != PL_VOICE_PRIMING)
        return;
    vo->factor = factor;
    vo->startFactor = factor;   /* WP-92: Snap = Start gleich Ziel */
    vo->glideCurFactor = factor;
    /* Sofortiger Faktor-Snap in der Engine (kein Glide). Nur die
       Amplituden-Warmup-Blende bleibt aktiv -> klickfrei. */
    voice_reset_all_factors(vo, factor);
    /* voice_reset_all_factors setzt bereits appliedFactor = factor. */
}

/* WP-92 (Follow-up): Nur den DSP-Faktor setzen. `vo->factor` (Noten-Ziel) und
 * `glideCurMidi` bleiben unangetastet; die Poly-Engine verwendet das pro Frame,
 * um ihren bereits geglaetteten Basis-Faktor ohne Motor-Nachglaettung
 * durchzureichen. Kein Alloc, kein Lock. */
void pl_voice_pool_snap_dsp_factor(PL_VoicePool* pool, int voice, float factor)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL || !isfinite(factor) || factor <= 0.0f)
        return;
    maxV = pool_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->state == PL_VOICE_IDLE || vo->state == PL_VOICE_STEALING)
        return;
    voice_reset_all_factors(vo, factor);
}

void pl_voice_pool_snap_voice_period(PL_VoicePool* pool, int voice,
                                     float periodSamples)
{
    PL_Voice* vo;
    int maxV;
    if (pool == NULL || !isfinite(periodSamples) || periodSamples <= 0.0f)
        return;
    maxV = pool_effective_max(pool);
    if (voice < 0 || voice >= maxV)
        return;
    vo = &pool->voices[voice];
    if (vo->psola != NULL)
        pl_psola_voice_snap_period(vo->psola, periodSamples);
    if (vo->psolaLpc != NULL)
        pl_psola_voice_snap_period(vo->psolaLpc, periodSamples);
}

/* ------------------------------------------------------------------------- */
/*                           Sample-Pfad                                     */
/* ------------------------------------------------------------------------- */

void pl_voice_pool_tick(PL_VoicePool* pool)
{
    int v, ch;
    int maxV;
    int ceiling;
    if (pool == NULL)
        return;
    maxV = pool_effective_max(pool);
    pool_env_refresh(pool);

    /* WP-46: wirksame Obergrenze. Ist sie gesetzt, werden Stimmen jenseits der
     * Grenze HART stumm geschaltet (kein Fade, Nutzerentscheidung). Das
     * geschieht hier im Audio-Pfad: der Control-Thread setzt nur den atomaren
     * Wert, es gibt keinen Lock und keinen Schreibzugriff von aussen. Danach
     * fallen sie in den normalen IDLE-Skip. */
    ceiling = PL_ATOMIC_LOAD_RLX(&pool->voiceCeiling);
    if (ceiling > 0) {
        for (v = maxV; v < PL_MAX_VOICES; v++) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->state == PL_VOICE_IDLE)
                continue;
            vo->state         = PL_VOICE_IDLE;
            vo->note          = -1;
            vo->pendingNote   = -1;
            vo->primeRemaining = 0;
            vo->gain          = 0.0f;
            vo->isClone       = 0;
            vo->pendingIsClone = 0;
            vo->unisonRank    = 0;
            vo->pendingUnisonRank = 0;
            vo->activeAgeMs   = 0.0f;
            vo->releaseAgeMs  = 0.0f;
            vo->releaseSamples = 0;
            vo->envPreRelStage = PL_ENV_LEGACY;
        }
    } else {
        /* Audit Paket D (D1): ohne harte Obergrenze (MIDI Poly/Scale/Chord/
         * Fixed Stack) duerfen Stimmen jenseits einer reduzierten maxVoices-
         * Zahl nicht hart abgeschnitten werden: sie laufen in den normalen
         * ~20-ms-Release und werden danach IDLE (keine Geisterstimmen). */
        for (v = maxV; v < PL_MAX_VOICES; v++) {
            PL_Voice* vo = &pool->voices[v];
            if (vo->state == PL_VOICE_ACTIVE
                || vo->state == PL_VOICE_PRIMING
                || vo->state == PL_VOICE_STEALING) {
                vo->pendingNote = -1;
                vo->pendingIsClone = 0;
                vo->pendingUnisonRank = 0;
                vo->pendingIsHeldVoice = 0;
                vo->isHeldVoice = 0;
                vo->primeRemaining = 0;
                vo->envStage = PL_ENV_LEGACY;
                if (vo->gain <= 0.0f) {
                    vo->state = PL_VOICE_IDLE;
                    vo->note = -1;
                    vo->glideCurMidi = -1.0f;
                    vo->polyAftertouch = 0.0f;
                    vo->voiceAtCur = 0.0f;
                    vo->isClone = 0;
                    vo->unisonRank = 0;
                    vo->activeAgeMs = 0.0f;
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->envPreRelStage = PL_ENV_LEGACY;
                } else {
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->state = PL_VOICE_RELEASING;
                }
            }
        }
    }

    /* Pan-Positionen per 1-Pol (~100 ms) glaetten -> kein Springen der anderen
       Stimmen, wenn eine Stimme hinzukommt oder wegfaellt. Reine IDLE-Stimmen
       werden uebersprungen (kein Tick/Aktualisierung); ihr Gain ist 0, ihre
       Pan-Ziele setzt refresh_pans beim Wiedereinsetzen neu. */
    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        if (pool->nChannels < 2) {
            for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
                vo->panGain[ch] = 1.0f;
        } else {
            for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
                vo->panGain[ch] += pool->panCoef
                                  * (vo->panTargetGain[ch] - vo->panGain[ch]);
        }
    }

    for (v = 0; v < PL_MAX_VOICES; v++) {
        PL_Voice* vo = &pool->voices[v];
        if (vo->state == PL_VOICE_IDLE)
            continue;
        switch (vo->state) {
            case PL_VOICE_PRIMING:
                /* Waehrend des Primings bleibt der Ausgang stumm (gain = 0).
                   Nach Durchlaufen der Latenz wird ACTIVE erreicht; der
                   Uebergang von stumm auf Signal wird mit einem KURZEN
                   Anticlick-Fade (10 ms) geglaettet (kein 0->Signal-Sprung,
                   keine volle 85-ms-Kaltstart-Blende, keine hoerbare
                   Zusatzansprache). */
                if (vo->primeRemaining > 0)
                    vo->primeRemaining--;
                if (vo->primeRemaining <= 0) {
                    vo->primeRemaining = 0;
                    vo->state = PL_VOICE_ACTIVE;
                    vo->gain = 0.0f;
                    vo->gainInc = pool->primeFadeInc;
                    /* WP-92: Der stumme Vorlauf darf den Portamento-Glide
                     * nicht "verbrauchen". Erst jetzt startet die Engine
                     * exakt am Startfaktor und gleitet dann auf das Ziel.
                     * Bei Start == Ziel bleibt der Aufruf aus (bit-identisch
                     * zum Bestandsverhalten). */
                    if (vo->startFactor != vo->factor)
                        voice_reset_all_factors(vo, vo->startFactor);
                }
                break;
            case PL_VOICE_ACTIVE:
                if (!pool->envIsDefault && vo->isHeldVoice == 0) {
                    voice_env_active_step(pool, vo);
                } else if (vo->gain < 1.0f) {
                    vo->gain += vo->gainInc;
                    if (vo->gain > 1.0f)
                        vo->gain = 1.0f;
                }
                break;
            case PL_VOICE_RELEASING:
                if (!pool->envIsDefault && vo->isHeldVoice == 0
                    && vo->envStage == PL_ENV_RELEASE) {
                    /* Exponential -40 dB at envReleaseMs, bounded below by a
                     * linear ramp that reaches zero at 1.15 * envReleaseMs
                     * (min of both: full exponential curve, finite idle). */
                    const float expGain = vo->gain
                        + pool->envReleaseCoef * (0.0f - vo->gain);
                    vo->envRelStart -= vo->envRelStep;
                    if (vo->envRelStart < 0.0f)
                        vo->envRelStart = 0.0f;
                    vo->gain = (expGain < vo->envRelStart)
                        ? expGain : vo->envRelStart;
                } else {
                    vo->gain -= vo->releaseInc;
                }
                /* WP-119: sample-genaues Release-Alter (auch ohne tick_recent). */
                if (vo->releaseSamples < 1000000000) vo->releaseSamples++;
                if (vo->gain <= 0.0f) {
                    vo->gain = 0.0f;
                    vo->note = -1;
                    vo->pendingNote = -1;
                    vo->glideCurMidi = -1.0f;
                    vo->polyAftertouch = 0.0f;
                    vo->voiceAtCur = 0.0f;
                    vo->state = PL_VOICE_IDLE;
                    vo->isClone = 0;
                    vo->pendingIsClone = 0;
                    vo->unisonRank = 0;
                    vo->pendingUnisonRank = 0;
                    vo->activeAgeMs = 0.0f;
                    vo->releaseAgeMs = 0.0f;
                    vo->releaseSamples = 0;
                    vo->envStage = PL_ENV_LEGACY;
                    vo->envPreRelStage = PL_ENV_LEGACY;
                    vo->isHeldVoice = 0;
                    vo->pendingIsHeldVoice = 0;
                }
                break;
            case PL_VOICE_STEALING:
                vo->gain -= vo->releaseInc;
                if (vo->gain <= 0.0f) {
                    vo->gain = 0.0f;
                    if (vo->pendingNote >= 0) {
                        vo->note = vo->pendingNote;
                        vo->factor = vo->pendingFactor;
                        vo->startFactor = vo->pendingStartFactor;
                        vo->glideCurMidi = vo->pendingGlideCurMidi;
                        vo->glideCurFactor = vo->pendingStartFactor;
                        vo->velocity = vo->pendingVelocity;
                        /* WP-100: Clone-Metadaten des Wartenden uebernehmen. */
                        vo->isClone = vo->pendingIsClone;
                        vo->unisonRank = vo->pendingUnisonRank;
                        vo->pendingIsClone = 0;
                        vo->pendingUnisonRank = 0;
                        vo->pendingNote = -1;
                        vo->isHeldVoice = vo->pendingIsHeldVoice;
                        vo->pendingIsHeldVoice = 0;
                        vo->envStage = vo->isHeldVoice ? PL_ENV_LEGACY
                                                       : PL_ENV_ATTACK;
                        vo->envPreRelStage = PL_ENV_LEGACY;
                        vo->envRelStart = 0.0f;
                        vo->envRelStep = 0.0f;
                        vo->polyAftertouch = 0.0f;
                        vo->voiceAtCur = 0.0f;
                        vo->exprGainCur = compute_vel_gain(
                            vo->velocity,
                            PL_ATOMIC_LOAD_RLX(&pool->velocityDepth));
                        /* WP-92: Start am Portamento-Startfaktor; Ziel steht
                         * bereits in vo->factor -> Glide ab dem ersten
                         * hoerbaren Sample. Ohne Modus sind beide gleich. */
                        voice_reset_dsp_state(pool, vo, vo->startFactor);
                        vo->state = PL_VOICE_ACTIVE; /* Warmup startet bei 0 auf geleerten Puffern */
                        vo->primeRemaining = 0;
                        vo->gainInc = vo->attackInc;
                        vo->activeAgeMs = 0.0f;   /* WP-100c: neuer Ton */
                        vo->releaseAgeMs = 0.0f;
                        vo->releaseSamples = 0;
                    } else {
                        vo->note = -1;
                        vo->polyAftertouch = 0.0f;
                        vo->voiceAtCur = 0.0f;
                        vo->state = PL_VOICE_IDLE;
                        vo->isClone = 0;
                        vo->pendingIsClone = 0;
                        vo->unisonRank = 0;
                        vo->pendingUnisonRank = 0;
                        vo->envStage = PL_ENV_LEGACY;
                        vo->envPreRelStage = PL_ENV_LEGACY;
                        vo->isHeldVoice = 0;
                        vo->pendingIsHeldVoice = 0;
                        vo->activeAgeMs = 0.0f;
                        vo->releaseAgeMs = 0.0f;
                        vo->releaseSamples = 0;
                    }
                }
                break;
            default:
                vo->gain = 0.0f;
                break;
        }
        /* Paket M: Aftertouch & Velocity-Ausdrucks-Gain je aktiver Stimme
         * sampleweise glaetten (IDLE wird uebersprungen). */
        if (vo->state != PL_VOICE_IDLE) {
            const float vDepth  = PL_ATOMIC_LOAD_RLX(&pool->velocityDepth);
            const int   atMode  = PL_ATOMIC_LOAD_RLX(&pool->aftertouchMode);
            const float chPress = PL_ATOMIC_LOAD_RLX(&pool->channelPressure);
            const float atTgt   = (vo->polyAftertouch > chPress)
                                  ? vo->polyAftertouch : chPress;
            const float velGain = compute_vel_gain(vo->velocity, vDepth);
            float exprTgt;

            vo->voiceAtCur += pool->atCoef * (atTgt - vo->voiceAtCur);
            if (atTgt == 0.0f && vo->voiceAtCur < 1e-6f)
                vo->voiceAtCur = 0.0f;

            exprTgt = velGain;
            if (atMode == PL_AFTERTOUCH_VOLUME)
                exprTgt = velGain + (PL_AT_VOL_BOOST - velGain) * vo->voiceAtCur;

            vo->exprGainCur += pool->exprCoef * (exprTgt - vo->exprGainCur);
            if (fabsf(exprTgt - vo->exprGainCur) < 1e-6f)
                vo->exprGainCur = exprTgt;
        }
    }
}

float pl_voice_pool_voice_sample(PL_VoicePool* pool, int voice, int ch, float raw)
{
    PL_Voice* vo;
    float y;

    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0.0f;
    if (ch < 0 || ch >= PL_MAX_CHANNELS)
        return 0.0f;

    vo = &pool->voices[voice];
    if (vo->gain <= 0.0f && vo->state != PL_VOICE_PRIMING)
        return 0.0f;

    /* 1. Ordnung Allpass: y[n] = a*x[n] + x[n-1] - a*y[n-1]
       (reine Phasendrehung, kein Latenzversatz -> P6-Impuls-Einsatz bleibt
       deckungsgleich). apCoef==0 (nur fuer ungueltige voice) laeuft ungefiltert.
       Der Allpass-Zustand wird AUCH waehrend des Primings fortgeschrieben
       (Ausgang wird danach verworfen), damit er nach dem Priming exakt dem
       Dauerlauf entspricht. */
    if (vo->apCoef != 0.0f) {
        float x1 = vo->apX1[ch];
        float y1 = vo->apY1[ch];
        y = vo->apCoef * raw + x1 - vo->apCoef * y1;
        vo->apX1[ch] = raw;
        vo->apY1[ch] = y;
    } else {
        y = raw;
    }

    if (!isfinite(y))
        y = 0.0f;

    /* Priming: Ausgang bleibt stumm, bis die Latenz durchlaufen ist. */
    if (vo->state == PL_VOICE_PRIMING && vo->primeRemaining > 0)
        return 0.0f;

    {
        const float g = (vo->exprGainCur == 1.0f)
                        ? vo->gain : (vo->gain * vo->exprGainCur);
        return y * g * vo->panGain[ch];
    }
}

float pl_voice_pool_gain_sum(const PL_VoicePool* pool)
{
    int v;
    int maxV;
    float s = 0.0f;
    if (pool == NULL)
        return 1.0f;
    maxV = pool_effective_max(pool);
    for (v = 0; v < maxV; v++)
        s += pool->voices[v].gain;   /* Summe der klingenden Noten */
    return (s > 1.0f) ? s : 1.0f;
}

int pl_voice_pool_process_limit(const PL_VoicePool* pool)
{
    int maxV, v;
    if (pool == NULL)
        return 0;
    maxV = pool_effective_max(pool);
    for (v = PL_MAX_VOICES - 1; v >= maxV; --v) {
        if (pool->voices[v].state != PL_VOICE_IDLE)
            return v + 1;
    }
    return maxV;
}

int pl_voice_pool_active_count(const PL_VoicePool* pool)
{
    int v, c = 0;
    int maxV;
    if (pool == NULL)
        return 0;
    maxV = pl_voice_pool_process_limit(pool);
    for (v = 0; v < maxV; v++)
        if (pool->voices[v].state != PL_VOICE_IDLE)
            c++;
    return c;
}

int pl_voice_pool_voice_needs_process(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return (pool->voices[voice].state != PL_VOICE_IDLE) ? 1 : 0;
}

int pl_voice_pool_voice_prime_remaining(const PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return 0;
    return pool->voices[voice].primeRemaining;
}

PL_Voice* pl_voice_pool_get_voice(PL_VoicePool* pool, int voice)
{
    if (pool == NULL || voice < 0 || voice >= PL_MAX_VOICES)
        return NULL;
    return &pool->voices[voice];
}

PL_LpcShared* pl_voice_pool_get_lpc_shared(PL_VoicePool* pool)
{
    return (pool != NULL) ? pool->lpcShared : NULL;
}

int pl_voice_pool_get_nvoice(const PL_VoicePool* pool)
{
    return (pool != NULL) ? PL_ATOMIC_LOAD_RLX(&pool->maxVoices) : 0;
}

int pl_voice_pool_get_formant_src_diag(const PL_VoicePool* pool, float* srcK,
                                       int maxK, float* factorOut,
                                       long long* timeOut, int* activeOut)
{
    int v, n = 0;
    float fac = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;

    if (pool == NULL || srcK == NULL || maxK <= 0) {
        if (factorOut != NULL) *factorOut = 1.0f;
        if (timeOut != NULL) *timeOut = 0;
        if (activeOut != NULL) *activeOut = 0;
        return 0;
    }
    if (maxK > PL_LPC_ORDER)
        maxK = PL_LPC_ORDER;

    if (pool->lpcShared != NULL) {
        double kd[PL_LPC_ORDER];
        int got = pl_lpc_shared_debug_k(pool->lpcShared, kd, maxK);
        int i;
        n = (got < maxK) ? got : maxK;
        for (i = 0; i < n; ++i)
            srcK[i] = (float)kd[i];
        lpcActive = pl_lpc_shared_last_active(pool->lpcShared);
        lpcTime = pl_lpc_shared_time(pool->lpcShared);
        if (lpcActive) {
            const int mv = pool_effective_max(pool);
            for (v = 0; v < mv; ++v) {
                if (pool->voices[v].lpc != NULL) {
                    fac = pool->voices[v].factor;
                    break;
                }
            }
        }
    }

    if (factorOut != NULL) *factorOut = fac;
    if (timeOut != NULL) *timeOut = lpcTime;
    if (activeOut != NULL) *activeOut = lpcActive;
    return n;
}

void pl_voice_pool_set_nn_voiced(PL_VoicePool* pool, int voiced)
{
    if (pool == NULL)
        return;
    PL_ATOMIC_STORE_RLX(&pool->diagNnVoiced, voiced ? 1 : 0);
}

int pl_voice_pool_compute_formant_nn_diag(PL_VoicePool* pool, const float* srcK,
                                          int nSrcK, float factor,
                                          long long lpcTime, int lpcActive,
                                          float* nnK, int maxNnK)
{
    if (pool == NULL || srcK == NULL || nnK == NULL || !lpcActive
        || nSrcK < PL_VP_NN_K_COUNT || maxNnK < PL_VP_NN_K_COUNT)
        return 0;

    /* WP-81f / WP-103: Classic LPC (0) und Cepstrum LPC haben keine NN-Kurve. */
    if (!voice_pool_is_nn_model(pool->formantModel)) {
        int i;
        for (i = 0; i < PL_VP_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }
    /* C3: > 54 kHz Cepstrum-Fallback -> keine 48-kHz-NN-Diagnose ausgeben. */
    if (pool->sampleRate > PL_FNN_MAX_SAFE_SR) {
        int i;
        for (i = 0; i < PL_VP_NN_K_COUNT && i < maxNnK; ++i)
            nnK[i] = 0.0f;
        return 0;
    }

#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    {
        float pred[PL_VP_NN_K_COUNT];
        long long dt = (pool->diagNnTime > 0) ? (lpcTime - pool->diagNnTime) : 1;
        const int voiced = PL_ATOMIC_LOAD_RLX(&pool->diagNnVoiced);
        const float target = voiced ? 1.0f : 0.0f;
        const double tauSec = (target > pool->diagNnBlend) ? 0.015 : 0.035;
        float coef, b;
        int i;

        if (dt < 1)
            dt = 1;
        if (dt > 48000)          /* lange Pause: nicht "aufholen" */
            dt = 48000;
        pool->diagNnTime = lpcTime;
        if (!pool->diagNnInit) {
            pl_formant_nn_init(&pool->diagNn, pool->sampleRate,
                               PL_FNN_SMOOTH_MS);
            pool->diagNnInit = 1;
            pool->diagNnBlend = target;
        }
        pl_formant_nn_predict(&pool->diagNn, srcK, factor, (int)dt, pred);

        coef = (float)(1.0 - exp(-(double)dt / (tauSec * pool->sampleRate)));
        pool->diagNnBlend += (target - pool->diagNnBlend) * coef;
        if (target == 0.0f && pool->diagNnBlend < 1.0e-5f)
            pool->diagNnBlend = 0.0f;
        else if (target == 1.0f && pool->diagNnBlend > 1.0f - 1.0e-5f)
            pool->diagNnBlend = 1.0f;

        b = pool->diagNnBlend;
        for (i = 0; i < PL_VP_NN_K_COUNT; ++i)
            nnK[i] = (1.0f - b) * srcK[i] + b * pred[i];
        return PL_VP_NN_K_COUNT;
    }
#else
    (void)factor;
    (void)lpcTime;
    return 0;
#endif
}

int pl_voice_pool_get_formant_diag(PL_VoicePool* pool, float* srcK,
                                   float* nnK, int maxK, float* factorOut)
{
    float fac = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;
    int n = pl_voice_pool_get_formant_src_diag(pool, srcK, maxK, &fac,
                                               &lpcTime, &lpcActive);

    if (nnK != NULL && maxK > 0) {
        int i;
        /* WP-81f: immer definiert zurueckgeben; ohne aktive NN-Kurve (Classic
         * LPC, kein LPC, keine NN-Inferenz) bleibt nnK sauber genullt. */
        for (i = 0; i < maxK && i < PL_VP_NN_K_COUNT; ++i)
            nnK[i] = 0.0f;
        if (maxK >= PL_VP_NN_K_COUNT && n >= PL_VP_NN_K_COUNT && lpcActive) {
            if (pl_voice_pool_compute_formant_nn_diag(pool, srcK, n, fac,
                                                      lpcTime, lpcActive,
                                                      nnK, maxK) > 0) {
                if (factorOut != NULL)
                    *factorOut = fac;
            }
        }
    }
    return n;
}
