/*
 * PitchLab - Voice-Humanizing (WP-82), reines C11.
 *
 * Siehe pl_humanize.h. Keine Allokation/Locks/Logs im Sample-Pfad.
 */
#include "pl_humanize.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) \
    && !defined(__STDC_NO_ATOMICS__)
#  include <stdatomic.h>
#  define PL_HUM_HAS_ATOMICS 1
typedef _Atomic float    PL_HumAtomicFloat;
typedef _Atomic uint32_t PL_HumAtomicU32;
#else
#  define PL_HUM_HAS_ATOMICS 0
typedef float    PL_HumAtomicFloat;
typedef uint32_t PL_HumAtomicU32;
#endif

static void hum_atomic_store_f(PL_HumAtomicFloat* a, float v)
{
#if PL_HUM_HAS_ATOMICS
    atomic_store_explicit(a, v, memory_order_relaxed);
#else
    *a = v;
#endif
}

static float hum_atomic_load_f(const PL_HumAtomicFloat* a)
{
#if PL_HUM_HAS_ATOMICS
    return atomic_load_explicit((PL_HumAtomicFloat*)a, memory_order_relaxed);
#else
    return *a;
#endif
}

static void hum_atomic_store_u32(PL_HumAtomicU32* a, uint32_t v)
{
#if PL_HUM_HAS_ATOMICS
    atomic_store_explicit(a, v, memory_order_release);
#else
    *a = v;
#endif
}

static uint32_t hum_atomic_load_u32(const PL_HumAtomicU32* a)
{
#if PL_HUM_HAS_ATOMICS
    return atomic_load_explicit((PL_HumAtomicU32*)a, memory_order_acquire);
#else
    return *a;
#endif
}

#define PL_HUM_FADE_MS      ( 25.0f )
#define PL_HUM_SLOW_TAU_S   ( 0.55f )
#define PL_HUM_MED_TAU_S    ( 0.14f )
#define PL_HUM_GAIN_TAU_S   ( 0.030f )
#define PL_HUM_DENORMAL_EPS ( 1.0e-20f )

struct PL_HumanizeVoice {
    uint32_t rng;

    /* Vorallokierte Mono-Delay-Line (nur prepare/reset). */
    float* delayBuf;
    int    delayCap;
    int    writePos;

    /* Dual-Tap-Crossfade (alter/neuer Ziel-Delay). */
    float tapOldSamp;
    float tapCurSamp;
    float tapFade;

    /* WP-99d: klickfreier Delay-Warmup + Live-Timing.
     * timingFrac ist der deterministische Stimmen-Slot (0..1),
     * pendingTargetSamp das gewuenschte Delay in Samples. delayFill zaehlt
     * die zusammenhaengend geschriebenen Live-Samples im delayBuf, damit
     * erst bei ausreichender Historie eingeblendet wird. wasActive trennt
     * den kalten 0-%-Bypass vom warmen Humanize-Pfad. */
    float timingFrac;
    float pendingTargetSamp;
    int   delayFill;
    int   wasActive;

    /* Organisches Detune. */
    float staticNorm;
    float staticCents;
    float driftSlow;
    float driftMed;

    /* 2nd-Order-Onset-Scoop. */
    float scoopPos;
    float scoopVel;
    float scoopOmega;
    float scoopZeta;
    int   scoopActive;

    /* Dezente Pegelvariation. */
    float gainNormDb;
    float gainTarget;
    float gainCur;

    /* WP-98: symetrische Formant-Spreizung je Stimme. */
    float formantNorm;       /* [-1, +1] Basis-Slot + Onset-Jitter */
    float formantPctCur;     /* geglaetteter Versatz in % ([-50, +50]) */
    float lastFormantPct;    /* UI-Telemetrie in % */

    /* WP-110b: eigener deterministischer PRNG fuer Voice Character, damit
     * v->rng aller bestehenden Humanize-Tests 100 % bit-identisch bleibt. */
    uint32_t vcRng;
    float vcTiltNorm;        /* [-1, +1] Basis + Onset-Jitter */
    float vcBreathNorm;      /* [ 0, +1] Basis + Onset-Jitter */
    float vcGritNorm;        /* [ 0, +1] Basis + Onset-Jitter */
    float vcTiltCur;         /* geglaettet (tau = 35 ms), skaliert mit effChar */
    float vcBreathCur;       /* geglaettet (tau = 35 ms), skaliert mit effChar */
    float vcGritCur;         /* geglaettet (tau = 35 ms), skaliert mit effChar */

    /* Cache fuer lock-freie UI-Telemetrie. */
    float lastTotalCents;
    float lastDelayMs;
};

struct PL_Humanize {
    PL_HumanizeVoice v[PL_HUMANIZE_MAX_VOICES];
    double sampleRate;
    int    fadeSamples;
    PL_HumanizeParams params;          /* Audio-Thread-Kopie (Snapshot) */
    /* Thread-sicherer Parameter-Spiegel (Control -> Audio, C11-Atomik). */
    PL_HumAtomicFloat p_amount;
    PL_HumAtomicFloat p_timingMs;
    PL_HumAtomicFloat p_detuneCents;
    PL_HumAtomicFloat p_scoop;
    PL_HumAtomicFloat p_dynamics;
    PL_HumAtomicFloat p_formantSpreadPct;
    PL_HumAtomicFloat p_retriggerMs;
    PL_HumAtomicFloat p_voiceCharacterPct;
    PL_HumAtomicU32   paramGen;
    uint32_t          seenParamGen;
};

/* WP-98: symetrisches 16-Stimmen-Basisraster, KEIN Anker bei 0 %.
 * Jedes Praefix N = 2, 4, 8, 16 hat Mittelwert 0 und deckt [-1, +1] ab. */
static const float kFormantBase16[PL_HUMANIZE_MAX_VOICES] = {
    -0.750f, +0.750f, -0.250f, +0.250f,
    -1.000f, +1.000f, -0.500f, +0.500f,
    -0.875f, +0.875f, -0.375f, +0.375f,
    -0.625f, +0.625f, -0.125f, +0.125f
};

/* WP-110b: 16-Slot-Basis fuer den per-Stimme-Residualcharakter, unabhaengig
 * von kFormantBase16 (Formant Spread und Voice Character variieren getrennt).
 * Jedes Praefix N = 2, 4, 8, 16 ist exakt mittelwertfrei. */
static const float kCharTiltBase16[PL_HUMANIZE_MAX_VOICES] = {
    +0.85f, -0.85f, -0.45f, +0.45f,
    +1.00f, -1.00f, -0.20f, +0.20f,
    -0.70f, +0.70f, +0.55f, -0.55f,
    -0.95f, +0.95f, +0.30f, -0.30f
};

/* Dunklere/weichere Slots (negativer Tilt) neigen etwas staerker zum Hauch,
 * hellere/festere Slots bleiben klarer. */
static const float kCharBreathBase16[PL_HUMANIZE_MAX_VOICES] = {
    0.20f, 0.88f, 0.68f, 0.38f,
    0.12f, 0.95f, 0.58f, 0.46f,
    0.80f, 0.28f, 0.34f, 0.72f,
    0.92f, 0.16f, 0.42f, 0.62f
};

/* Positive-Tilt-Slots (fester) lehnen etwas staerker zum warmen Grit,
 * weiche Slots bleiben glatter. */
static const float kCharGritBase16[PL_HUMANIZE_MAX_VOICES] = {
    0.82f, 0.20f, 0.36f, 0.64f,
    0.95f, 0.10f, 0.46f, 0.58f,
    0.26f, 0.76f, 0.70f, 0.32f,
    0.14f, 0.90f, 0.52f, 0.42f
};

/* --- Kleine Helfer -------------------------------------------------------- */

static float hum_clampf(float v, float lo, float hi)
{
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Uebernimmt geaenderte Parameter atomar in die Audio-Thread-Kopie. */
static void hum_params_sync(PL_Humanize* h)
{
    uint32_t g = hum_atomic_load_u32(&h->paramGen);
    if (g == h->seenParamGen)
        return;
    h->seenParamGen = g;
    h->params.amount            = hum_atomic_load_f(&h->p_amount);
    h->params.timingMs          = hum_atomic_load_f(&h->p_timingMs);
    h->params.detuneCents       = hum_atomic_load_f(&h->p_detuneCents);
    h->params.scoop             = hum_atomic_load_f(&h->p_scoop);
    h->params.dynamics          = hum_atomic_load_f(&h->p_dynamics);
    h->params.formantSpreadPct  = hum_atomic_load_f(&h->p_formantSpreadPct);
    h->params.retriggerMs       = hum_atomic_load_f(&h->p_retriggerMs);
    h->params.voiceCharacterPct = hum_atomic_load_f(&h->p_voiceCharacterPct);
}

static uint32_t hum_seed(int voice)
{
    return 0x9E3779B9u ^ ((uint32_t)(voice + 1) * 0x85EBCA6Bu);
}

/* xorshift32: schnell, deterministisch, ohne Zustandsallokation. */
static uint32_t hum_rng_next(PL_HumanizeVoice* v)
{
    uint32_t x = v->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0u)
        x = 0x9E3779B9u;
    v->rng = x;
    return x;
}

static float hum_rng_unit(PL_HumanizeVoice* v)
{
    return (float)(hum_rng_next(v) >> 8) * (1.0f / 16777216.0f);
}

static float hum_rng_signed(PL_HumanizeVoice* v)
{
    return 2.0f * hum_rng_unit(v) - 1.0f;
}

/* WP-110b: eigener PRNG-Strang fuer Voice Character. Beruehrt v->rng nie. */
static uint32_t hum_vc_rng_next(PL_HumanizeVoice* v)
{
    uint32_t x = v->vcRng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (x == 0u)
        x = 0xA5A55A5Au;
    v->vcRng = x;
    return x;
}

static float hum_vc_rng_unit(PL_HumanizeVoice* v)
{
    return (float)(hum_vc_rng_next(v) >> 8) * (1.0f / 16777216.0f);
}

static float hum_vc_rng_signed(PL_HumanizeVoice* v)
{
    return 2.0f * hum_vc_rng_unit(v) - 1.0f;
}

static float hum_amount(const PL_Humanize* h)
{
    return hum_clampf(h->params.amount, 0.0f, 1.0f);
}

/* Live-Wert aus dem atomaren Spiegel (Getter/Telemetrie sehen set_params()
 * sofort, auch ohne zwischenzeitlichen Tick). */
static float hum_live_amount(const PL_Humanize* h)
{
    return hum_clampf(hum_atomic_load_f(&h->p_amount), 0.0f, 1.0f);
}

static float hum_effective_delay_samp(const PL_HumanizeVoice* v)
{
    const float f = hum_clampf(v->tapFade, 0.0f, 1.0f);
    return v->tapOldSamp + (v->tapCurSamp - v->tapOldSamp) * f;
}

/* WP-99d: deterministischer Stimmen-Slot ohne Jitter (Startwert fuer
 * kontinuierliche Free-/Unison-Stimmen ohne Note-On). */
static float hum_default_timing_frac(int voice)
{
    const float base = (float)(((voice * 5 + 1) % PL_HUMANIZE_MAX_VOICES))
                     / (float)(PL_HUMANIZE_MAX_VOICES - 1);
    float frac = 0.70f * base;
    if (voice == 0)
        frac *= 0.5f;
    return hum_clampf(frac, 0.0f, 1.0f);
}

static float hum_timing_target_samp(const PL_Humanize* h,
                                    const PL_HumanizeVoice* v,
                                    float timingMs)
{
    float samp = timingMs * v->timingFrac * (float)h->sampleRate * 0.001f;
    const float cap = (v->delayCap > 4) ? (float)(v->delayCap - 4) : 0.0f;
    return hum_clampf(samp, 0.0f, cap);
}

/* --- Lifecycle ------------------------------------------------------------ */

PL_Humanize* pl_humanize_create(void)
{
    PL_Humanize* h = (PL_Humanize*)calloc(1, sizeof(PL_Humanize));
    int v;

    if (h == NULL)
        return NULL;

    h->sampleRate = 48000.0;
    h->fadeSamples = (int)(PL_HUM_FADE_MS * 0.001 * 48000.0 + 0.5f);
    if (h->fadeSamples < 1)
        h->fadeSamples = 1;

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        h->v[v].rng        = hum_seed(v);
        h->v[v].gainCur    = 1.0f;
        h->v[v].gainTarget = 1.0f;
        h->v[v].tapFade    = 1.0f;
        /* Vorbelegung fuer kontinuierliche Modi ohne Note-On (Free/Unison). */
        h->v[v].formantNorm     = 0.75f * kFormantBase16[v];
        h->v[v].formantPctCur   = 0.0f;
        h->v[v].lastFormantPct  = 0.0f;
        h->v[v].vcRng           = hum_seed(v) ^ 0xA5A55A5Au;
        h->v[v].vcTiltNorm      = 0.75f * kCharTiltBase16[v];
        h->v[v].vcBreathNorm    = kCharBreathBase16[v];
        h->v[v].vcGritNorm      = kCharGritBase16[v];
        h->v[v].vcTiltCur       = 0.0f;
        h->v[v].vcBreathCur     = 0.0f;
        h->v[v].vcGritCur       = 0.0f;
        h->v[v].timingFrac      = hum_default_timing_frac(v);
        h->v[v].pendingTargetSamp = 0.0f;
        h->v[v].delayFill       = 0;
        h->v[v].wasActive       = 0;
    }
    return h;
}

void pl_humanize_destroy(PL_Humanize** h)
{
    int v;

    if (h == NULL || *h == NULL)
        return;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        free((*h)->v[v].delayBuf);
    free(*h);
    *h = NULL;
}

int pl_humanize_prepare(PL_Humanize* h, double sampleRate)
{
    int v;
    int cap;

    if (h == NULL)
        return -1;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    h->sampleRate = sampleRate;

    cap = (int)((double)PL_HUMANIZE_MAX_DELAY_MS * 0.001 * sampleRate + 0.999)
        + 16;
    if (cap < 64)
        cap = 64;

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        float* buf = (float*)calloc((size_t)cap, sizeof(float));
        if (buf == NULL) {
            int k;
            for (k = 0; k < v; ++k) {
                free(h->v[k].delayBuf);
                h->v[k].delayBuf = NULL;
                h->v[k].delayCap = 0;
            }
            return -1;
        }
        free(h->v[v].delayBuf);
        h->v[v].delayBuf = buf;
        h->v[v].delayCap = cap;
    }

    h->fadeSamples = (int)((double)PL_HUM_FADE_MS * 0.001 * sampleRate + 0.5);
    if (h->fadeSamples < 1)
        h->fadeSamples = 1;

    pl_humanize_reset(h);
    return 0;
}

void pl_humanize_reset(PL_Humanize* h)
{
    int v;

    if (h == NULL)
        return;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        PL_HumanizeVoice* hv = &h->v[v];
        if (hv->delayBuf != NULL && hv->delayCap > 0)
            memset(hv->delayBuf, 0, (size_t)hv->delayCap * sizeof(float));
        hv->rng            = hum_seed(v);
        hv->writePos       = 0;
        hv->tapOldSamp     = 0.0f;
        hv->tapCurSamp     = 0.0f;
        hv->tapFade        = 1.0f;
        hv->staticNorm     = 0.0f;
        hv->staticCents    = 0.0f;
        hv->driftSlow      = 0.0f;
        hv->driftMed       = 0.0f;
        hv->scoopPos       = 0.0f;
        hv->scoopVel       = 0.0f;
        hv->scoopOmega     = 0.0f;
        hv->scoopZeta      = 0.75f;
        hv->scoopActive    = 0;
        hv->gainNormDb     = 0.0f;
        hv->gainTarget     = 1.0f;
        hv->gainCur        = 1.0f;
        hv->formantNorm    = 0.75f * kFormantBase16[v];
        hv->formantPctCur  = 0.0f;
        hv->lastFormantPct = 0.0f;
        hv->vcRng          = hum_seed(v) ^ 0xA5A55A5Au;
        hv->vcTiltNorm     = 0.75f * kCharTiltBase16[v];
        hv->vcBreathNorm   = kCharBreathBase16[v];
        hv->vcGritNorm     = kCharGritBase16[v];
        hv->vcTiltCur      = 0.0f;
        hv->vcBreathCur    = 0.0f;
        hv->vcGritCur      = 0.0f;
        hv->lastTotalCents = 0.0f;
        hv->lastDelayMs    = 0.0f;
        hv->timingFrac     = hum_default_timing_frac(v);
        hv->pendingTargetSamp = 0.0f;
        hv->delayFill      = 0;
        hv->wasActive      = 0;
    }
}

/* --- Parameter ------------------------------------------------------------ */

void pl_humanize_set_params(PL_Humanize* h, const PL_HumanizeParams* p)
{
    float a, ti, de, sc, dy, fs, rc, vc;
    uint32_t gen;

    if (h == NULL)
        return;
    if (p == NULL) {
        a = ti = de = sc = dy = fs = rc = vc = 0.0f;
    } else {
        a  = hum_clampf(p->amount, 0.0f, 1.0f);
        ti = hum_clampf(p->timingMs, 0.0f, 30.0f);
        de = hum_clampf(p->detuneCents, 0.0f, 30.0f);
        sc = hum_clampf(p->scoop, 0.0f, 1.0f);
        dy = hum_clampf(p->dynamics, 0.0f, 1.0f);
        fs = hum_clampf(p->formantSpreadPct, 0.0f, 50.0f);
        rc = hum_clampf(p->retriggerMs, 0.0f, 200.0f);
        vc = hum_clampf(p->voiceCharacterPct, 0.0f, 100.0f);
    }
    hum_atomic_store_f(&h->p_amount, a);
    hum_atomic_store_f(&h->p_timingMs, ti);
    hum_atomic_store_f(&h->p_detuneCents, de);
    hum_atomic_store_f(&h->p_scoop, sc);
    hum_atomic_store_f(&h->p_dynamics, dy);
    hum_atomic_store_f(&h->p_formantSpreadPct, fs);
    hum_atomic_store_f(&h->p_retriggerMs, rc);
    hum_atomic_store_f(&h->p_voiceCharacterPct, vc);
    gen = hum_atomic_load_u32(&h->paramGen) + 1u;
    hum_atomic_store_u32(&h->paramGen, gen);
}

/* --- Onset-Trigger -------------------------------------------------------- */

void pl_humanize_trigger_voice(PL_Humanize* h, int voice)
{
    PL_HumanizeVoice* v;
    float amount, timing, detune, scoop, dyn, formantSp, vcEff;

    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return;
    hum_params_sync(h);

    amount = hum_amount(h);
    timing = hum_clampf(h->params.timingMs, 0.0f, 30.0f) * amount;
    detune = hum_clampf(h->params.detuneCents, 0.0f, 30.0f) * amount;
    scoop  = hum_clampf(h->params.scoop, 0.0f, 1.0f) * amount;
    dyn    = hum_clampf(h->params.dynamics, 0.0f, 1.0f) * amount;
    formantSp = hum_clampf(h->params.formantSpreadPct, 0.0f, 50.0f) * amount;
    vcEff = hum_clampf(h->params.voiceCharacterPct, 0.0f, 100.0f)
          * 0.01f * amount;
    v = &h->v[voice];

    if (amount <= 1.0e-6f) {
        if (v->wasActive) {
            /* Aktive Stimme: nicht hart springen, sondern klickfrei auf
             * 0 ms ausblenden (der Block-Tick fuehrt die Rampe fort). */
            if (v->tapCurSamp > 0.0f) {
                v->tapOldSamp = hum_effective_delay_samp(v);
                v->tapCurSamp = 0.0f;
                v->tapFade    = 0.0f;
            }
            v->pendingTargetSamp = 0.0f;
            return;
        }
        /* Bypass: sauberer, neutraler Zustand (kein Crossfade noetig). */
        v->tapOldSamp        = 0.0f;
        v->tapCurSamp        = 0.0f;
        v->tapFade           = 1.0f;
        v->pendingTargetSamp = 0.0f;
        v->delayFill         = 0;
        v->wasActive         = 0;
        v->staticNorm     = 0.0f;
        v->staticCents    = 0.0f;
        v->driftSlow      = 0.0f;
        v->driftMed       = 0.0f;
        v->scoopPos       = 0.0f;
        v->scoopVel       = 0.0f;
        v->scoopActive    = 0;
        v->gainNormDb     = 0.0f;
        v->gainTarget     = 1.0f;
        v->gainCur        = 1.0f;
        v->formantPctCur  = 0.0f;
        v->lastFormantPct = 0.0f;
        v->vcTiltNorm     = 0.75f * kCharTiltBase16[voice];
        v->vcBreathNorm   = kCharBreathBase16[voice];
        v->vcGritNorm     = kCharGritBase16[voice];
        v->vcTiltCur      = 0.0f;
        v->vcBreathCur    = 0.0f;
        v->vcGritCur      = 0.0f;
        v->lastTotalCents = 0.0f;
        v->lastDelayMs    = 0.0f;
        return;
    }

    /* WP-99d: kalter Start bei 0 Samples (roher Knoten). Der Delay-Puffer
     * fuellt sich im Sample-Pfad; erst bei ausreichender Historie blendet
     * der 25-ms-Crossfade auf das Ziel-Delay ein. Ein Re-Trigger klingender
     * Stimmen nutzt die bereits warme Historie. */
    if (!v->wasActive) {
        v->wasActive         = 1;
        v->delayFill         = 0;
        v->tapOldSamp        = 0.0f;
        v->tapCurSamp        = 0.0f;
        v->tapFade           = 1.0f;
        v->pendingTargetSamp = 0.0f;
        v->lastDelayMs       = 0.0f;
    }

    /* Mikro-Timing: deterministisch gestaffelter Basis-Slot plus leichter
     * Onset-Jitter. Stimme 0 (Bass/Lead) bleibt halb so weit -> punchy. */
    {
        const float base = (float)(((voice * 5 + 1) % PL_HUMANIZE_MAX_VOICES))
                         / (float)(PL_HUMANIZE_MAX_VOICES - 1);
        float frac = 0.70f * base + 0.30f * hum_rng_unit(v);
        float targetSamp;

        if (voice == 0)
            frac *= 0.5f;
        frac = hum_clampf(frac, 0.0f, 1.0f);
        v->timingFrac = frac;
        targetSamp = hum_timing_target_samp(h, v, timing);
        v->pendingTargetSamp = targetSamp;

        if (v->delayFill >= (int)ceilf(targetSamp) + 2
            && fabsf(targetSamp - v->tapCurSamp) > 0.5f) {
            v->tapOldSamp = hum_effective_delay_samp(v);
            v->tapCurSamp = targetSamp;
            v->tapFade    = 0.0f;
        }
        v->lastDelayMs = hum_effective_delay_samp(v) * 1000.0f
                       / (float)h->sampleRate;
    }

    /* WP-98: Formant-Spreizung fuer ALLE Stimmen gleich behandeln.
     * Basis-Slot steht bereits vorbelegt; pro Onset kommt etwas Jitter. */
    if (formantSp <= 1.0e-6f) {
        v->formantPctCur  = 0.0f;
        v->lastFormantPct = 0.0f;
        v->formantNorm    = 0.75f * kFormantBase16[voice];
    } else {
        v->formantNorm = hum_clampf(
            0.75f * kFormantBase16[voice] + 0.25f * hum_rng_signed(v),
            -1.0f, 1.0f);
    }

    /* WP-110b: Voice Character zieht per Onset seinen eigenen deterministischen
     * Jitter aus vcRng; v->rng bleibt unberuehrt (Bit-Identitaet der
     * bestehenden Humanizer-Tests). Ohne effektive Stärke bleiben Basis-Slots. */
    if (vcEff <= 1.0e-6f) {
        v->vcTiltNorm   = 0.75f * kCharTiltBase16[voice];
        v->vcBreathNorm = kCharBreathBase16[voice];
        v->vcGritNorm   = kCharGritBase16[voice];
        v->vcTiltCur    = 0.0f;
        v->vcBreathCur  = 0.0f;
        v->vcGritCur    = 0.0f;
    } else {
        v->vcTiltNorm = hum_clampf(
            0.65f * kCharTiltBase16[voice] + 0.35f * hum_vc_rng_signed(v),
            -1.0f, 1.0f);
        v->vcBreathNorm = hum_clampf(
            0.65f * kCharBreathBase16[voice] + 0.35f * hum_vc_rng_unit(v),
            0.0f, 1.0f);
        v->vcGritNorm = hum_clampf(
            0.65f * kCharGritBase16[voice] + 0.35f * hum_vc_rng_unit(v),
            0.0f, 1.0f);
    }

    /* Statisches Onset-Intonations-Detune: Summe dreier Uniformer (triangulaer
     * um 0), skaliert auf 0.35 * effDetune. */
    {
        const float tri = (hum_rng_signed(v) + hum_rng_signed(v)
                           + hum_rng_signed(v)) * (1.0f / 3.0f);
        v->staticNorm  = 0.35f * tri;
        v->staticCents = detune * v->staticNorm;
    }

    /* WP-99d: ausdrucksstarker Onset-Scoop. Die progressive Kurve
     * scoop * (0.35 + 0.65 * scoop) haelt mittlere Einstellungen natuerlich
     * (~35 % bleibt ein dezenter Vokal-Scoop), waehrend 100 % bis zu zwei
     * Halbtoene nach unten greift. Einschwingzeit 70..180 ms. */
    if (scoop > 0.0f) {
        const float scCurve = scoop * (0.35f + 0.65f * scoop);
        const float depth = hum_clampf(
            (50.0f + 150.0f * hum_rng_unit(v)) * scCurve, 0.0f, 210.0f);
        const float settle = 0.070f + 0.110f * hum_rng_unit(v);
        v->scoopPos    = -depth;
        v->scoopVel    = 0.0f;
        v->scoopZeta   = 0.66f + 0.16f * hum_rng_unit(v);
        v->scoopOmega  = 4.0f / (v->scoopZeta * settle);
        v->scoopActive = (depth > 0.05f) ? 1 : 0;
    } else {
        v->scoopPos    = 0.0f;
        v->scoopVel    = 0.0f;
        v->scoopActive = 0;
    }

    /* Dezente Pegelvariation: +/-1.5 dB x effDynamics. */
    v->gainNormDb = 1.5f * hum_rng_signed(v);
    if (dyn > 0.0f) {
        v->gainTarget = powf(10.0f, (v->gainNormDb * dyn) / 20.0f);
    } else {
        v->gainTarget = 1.0f;
    }

    v->lastTotalCents = v->staticCents + v->scoopPos;
}

/* --- Frame-Tick ----------------------------------------------------------- */

void pl_humanize_tick_frame(PL_Humanize* h, int nSamples, uint16_t activeMask)
{
    float amount, detune, dyn, fSpread, timing, vcEff;
    float dt;
    float cSlow, cMed, cGain, cVc;
    float normSlow = 0.0f, normMed = 0.0f;
    int v;

    if (h == NULL)
        return;
    hum_params_sync(h);

    amount = hum_amount(h);
    timing = hum_clampf(h->params.timingMs, 0.0f, 30.0f) * amount;
    detune = hum_clampf(h->params.detuneCents, 0.0f, 30.0f) * amount;
    dyn    = hum_clampf(h->params.dynamics, 0.0f, 1.0f) * amount;
    fSpread = hum_clampf(h->params.formantSpreadPct, 0.0f, 50.0f) * amount;
    vcEff = hum_clampf(h->params.voiceCharacterPct, 0.0f, 100.0f)
          * 0.01f * amount;

    if (amount <= 1.0e-6f) {
        int canStep = (nSamples > 0 && h->sampleRate > 0.0);
        if (canStep) {
            dt = (float)((double)nSamples / h->sampleRate);
            if (!(dt > 0.0f)) {
                canStep = 0;
            } else {
                cSlow = hum_clampf(1.0f - expf(-dt / PL_HUM_SLOW_TAU_S),
                                   1.0e-6f, 0.5f);
                cMed  = hum_clampf(1.0f - expf(-dt / PL_HUM_MED_TAU_S),
                                   1.0e-6f, 0.5f);
                cGain = hum_clampf(1.0f - expf(-dt / PL_HUM_GAIN_TAU_S),
                                   1.0e-6f, 0.75f);
                cVc   = hum_clampf(1.0f - expf(-dt / 0.035f),
                                   1.0e-6f, 0.75f);
            }
        }
        for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
            PL_HumanizeVoice* hv = &h->v[v];
            if (!hv->wasActive) {
                /* Kalter Bypass: exakt neutral (bit-identisch zum Bestand). */
                hv->tapOldSamp        = 0.0f;
                hv->tapCurSamp        = 0.0f;
                hv->tapFade           = 1.0f;
                hv->pendingTargetSamp = 0.0f;
                hv->delayFill         = 0;
                hv->wasActive         = 0;
                hv->staticNorm     = 0.0f;
                hv->staticCents    = 0.0f;
                hv->driftSlow      = 0.0f;
                hv->driftMed       = 0.0f;
                hv->scoopPos       = 0.0f;
                hv->scoopVel       = 0.0f;
                hv->scoopActive    = 0;
                hv->gainNormDb     = 0.0f;
                hv->gainTarget     = 1.0f;
                hv->gainCur        = 1.0f;
                hv->formantPctCur  = 0.0f;
                hv->lastFormantPct = 0.0f;
                hv->vcTiltCur      = 0.0f;
                hv->vcBreathCur    = 0.0f;
                hv->vcGritCur      = 0.0f;
                hv->lastTotalCents = 0.0f;
                hv->lastDelayMs    = 0.0f;
                continue;
            }
            if (!canStep)
                continue;
            /* Aktive Stimme klickfrei auf 0 ms / 0 Effekte ausblenden. */
            if (hv->tapCurSamp > 0.0f) {
                hv->tapOldSamp = hum_effective_delay_samp(hv);
                hv->tapCurSamp = 0.0f;
                hv->tapFade    = 0.0f;
            }
            hv->pendingTargetSamp = 0.0f;
            hv->staticCents   += cSlow * (0.0f - hv->staticCents);
            hv->driftSlow     += cSlow * (0.0f - hv->driftSlow);
            hv->driftMed      += cMed  * (0.0f - hv->driftMed);
            hv->scoopPos      += cMed  * (0.0f - hv->scoopPos);
            hv->scoopVel      += cMed  * (0.0f - hv->scoopVel);
            hv->gainCur       += cGain * (1.0f - hv->gainCur);
            hv->formantPctCur += cGain * (0.0f - hv->formantPctCur);
            hv->vcTiltCur     += cVc   * (0.0f - hv->vcTiltCur);
            hv->vcBreathCur   += cVc   * (0.0f - hv->vcBreathCur);
            hv->vcGritCur     += cVc   * (0.0f - hv->vcGritCur);
            hv->gainTarget = 1.0f;
            if (fabsf(hv->scoopPos) < 0.05f
                && fabsf(hv->scoopVel) < 1.0f) {
                hv->scoopPos = 0.0f;
                hv->scoopVel = 0.0f;
                hv->scoopActive = 0;
            }
            hv->lastTotalCents = hv->staticCents + hv->scoopPos;
            hv->lastFormantPct = hv->formantPctCur;
            hv->lastDelayMs = hum_effective_delay_samp(hv) * 1000.0f
                            / (float)h->sampleRate;
            if (hv->tapFade >= 1.0f && hv->tapCurSamp == 0.0f
                && fabsf(hv->gainCur - 1.0f) < 1.0e-4f) {
                hv->wasActive         = 0;
                hv->delayFill         = 0;
                hv->tapOldSamp        = 0.0f;
                hv->pendingTargetSamp = 0.0f;
                hv->staticNorm        = 0.0f;
                hv->staticCents       = 0.0f;
                hv->driftSlow         = 0.0f;
                hv->driftMed          = 0.0f;
                hv->scoopPos          = 0.0f;
                hv->scoopVel          = 0.0f;
                hv->scoopActive       = 0;
                hv->gainNormDb        = 0.0f;
                hv->gainTarget        = 1.0f;
                hv->gainCur           = 1.0f;
                hv->formantPctCur     = 0.0f;
                hv->lastFormantPct    = 0.0f;
                hv->vcTiltCur         = 0.0f;
                hv->vcBreathCur       = 0.0f;
                hv->vcGritCur         = 0.0f;
                hv->lastTotalCents    = 0.0f;
                hv->lastDelayMs       = 0.0f;
            }
        }
        return;
    }
    if (nSamples <= 0 || !(h->sampleRate > 0.0))
        return;

    dt = (float)((double)nSamples / h->sampleRate);
    if (dt <= 0.0f)
        return;

    cSlow = 1.0f - expf(-dt / PL_HUM_SLOW_TAU_S);
    cMed  = 1.0f - expf(-dt / PL_HUM_MED_TAU_S);
    cGain = 1.0f - expf(-dt / PL_HUM_GAIN_TAU_S);
    cVc   = 1.0f - expf(-dt / 0.035f);
    cSlow = hum_clampf(cSlow, 1.0e-6f, 0.5f);
    cMed  = hum_clampf(cMed, 1.0e-6f, 0.5f);
    cGain = hum_clampf(cGain, 1.0e-6f, 0.75f);
    cVc   = hum_clampf(cVc, 1.0e-6f, 0.75f);
    /* Ein-Pol-Tiefpass weissen Rauschens: Ausgangs-Std =
     * std(u) * sqrt(c/(2-c)). Normierung hebt das auf std(u)=0.577 an. */
    normSlow = 1.0f / sqrtf(cSlow / (2.0f - cSlow));
    normMed  = 1.0f / sqrtf(cMed / (2.0f - cMed));

    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        PL_HumanizeVoice* hv = &h->v[v];
        float drift;

        if ((activeMask & (uint16_t)(1u << v)) == 0u) {
            hv->tapOldSamp        = 0.0f;
            hv->tapCurSamp        = 0.0f;
            hv->tapFade           = 1.0f;
            hv->pendingTargetSamp = 0.0f;
            hv->delayFill         = 0;
            hv->wasActive         = 0;
            hv->lastTotalCents = 0.0f;
            hv->lastDelayMs = 0.0f;
            hv->lastFormantPct = 0.0f;
            hv->vcTiltCur = 0.0f;
            hv->vcBreathCur = 0.0f;
            hv->vcGritCur = 0.0f;
            continue;
        }

        /* WP-99d: kalter Start bei 0 Samples und Live-Timing.
         * Der Puffer fuellt sich im Sample-Pfad; der Crossfade startet erst
         * bei ausreichender Historie. Wird `Timing Spread` live auf 0 ms
         * gezogen, blendet das Delay sofort und klickfrei auf 0 zurueck. */
        if (!hv->wasActive) {
            hv->wasActive = 1;
            hv->delayFill = 0;
            hv->tapOldSamp = 0.0f;
            hv->tapCurSamp = 0.0f;
            hv->tapFade = 1.0f;
            hv->pendingTargetSamp = 0.0f;
            hv->lastDelayMs = 0.0f;
        }
        {
            const float targetSamp = hum_timing_target_samp(h, hv, timing);
            hv->pendingTargetSamp = targetSamp;
            if (timing <= 1.0e-4f && hv->tapCurSamp > 0.0f) {
                hv->tapOldSamp = hum_effective_delay_samp(hv);
                hv->tapCurSamp = 0.0f;
                hv->tapFade = 0.0f;
            } else if (hv->delayFill >= (int)ceilf(targetSamp) + 2
                       && fabsf(targetSamp - hv->tapCurSamp) > 0.5f
                       && hv->tapFade >= 0.999f) {
                hv->tapOldSamp = hum_effective_delay_samp(hv);
                hv->tapCurSamp = targetSamp;
                hv->tapFade = 0.0f;
            }
        }

        /* WP-98: Formant-Spreizung mit 30-ms-Glaettung. Bei 0 % sauber auf
         * 1.0 zurueckfahren (kein Haengenbleiben nach Parameterwechsel). */
        if (fSpread <= 1.0e-4f) {
            hv->formantPctCur += cGain * (0.0f - hv->formantPctCur);
            if (fabsf(hv->formantPctCur) < 1.0e-3f)
                hv->formantPctCur = 0.0f;
        } else {
            const float fTarget = fSpread * hv->formantNorm;
            hv->formantPctCur += cGain * (fTarget - hv->formantPctCur);
            hv->formantPctCur = hum_clampf(hv->formantPctCur, -50.0f, 50.0f);
        }
        if (!isfinite(hv->formantPctCur))
            hv->formantPctCur = 0.0f;
        hv->lastFormantPct = hv->formantPctCur;

        /* WP-110b: Voice Character sanft nachfuehren (tau = 35 ms). Die
         * Zielwerte sind bereits mit effChar (Humanize * Voice Character)
         * skaliert; bei Bypass wird sauber auf 0 zurueckgesetzt. */
        if (vcEff <= 1.0e-6f) {
            hv->vcTiltCur   = 0.0f;
            hv->vcBreathCur = 0.0f;
            hv->vcGritCur   = 0.0f;
        } else {
            const float tTilt   = hv->vcTiltNorm * vcEff;
            const float tBreath = hv->vcBreathNorm * vcEff;
            const float tGrit   = hv->vcGritNorm * vcEff;
            hv->vcTiltCur   += cVc * (tTilt - hv->vcTiltCur);
            hv->vcBreathCur += cVc * (tBreath - hv->vcBreathCur);
            hv->vcGritCur   += cVc * (tGrit - hv->vcGritCur);
            hv->vcTiltCur   = hum_clampf(hv->vcTiltCur, -1.0f, 1.0f);
            hv->vcBreathCur = hum_clampf(hv->vcBreathCur, 0.0f, 1.0f);
            hv->vcGritCur   = hum_clampf(hv->vcGritCur, 0.0f, 1.0f);
            if (!isfinite(hv->vcTiltCur)) hv->vcTiltCur = 0.0f;
            if (!isfinite(hv->vcBreathCur)) hv->vcBreathCur = 0.0f;
            if (!isfinite(hv->vcGritCur)) hv->vcGritCur = 0.0f;
            if (fabsf(hv->vcTiltCur) < PL_HUM_DENORMAL_EPS)
                hv->vcTiltCur = 0.0f;
            if (fabsf(hv->vcBreathCur) < PL_HUM_DENORMAL_EPS)
                hv->vcBreathCur = 0.0f;
            if (fabsf(hv->vcGritCur) < PL_HUM_DENORMAL_EPS)
                hv->vcGritCur = 0.0f;
        }

        /* Live-Skalierung des statischen Onset-Versatzes bei Amount-/Drift-Regelung. */
        hv->staticCents = detune * hv->staticNorm;

        /* Zweistufiger 1/f-artiger Drift (lang + mittel). Die Gewichte 0.72
         * und 0.31 ergeben zusammen ~0.45 * effDetune RMS bei std(u)=0.577. */
        hv->driftSlow += cSlow * (hum_rng_signed(hv) - hv->driftSlow);
        hv->driftMed  += cMed  * (hum_rng_signed(hv) - hv->driftMed);
        drift = detune * (0.72f * (hv->driftSlow * normSlow)
                          + 0.31f * (hv->driftMed * normMed));
        drift = hum_clampf(drift, -1.6f * detune, 1.6f * detune);

        /* 2nd-Order-Scoop: exakte analytische Fortschreibung der gedaempften
         * Schwingung (x'' + 2*z*w*x' + w^2*x = 0). Unbedingt stabil und
         * blockgroessen-invariant fuer beliebige dt (auch >= 512 Samples). */
        if (hv->scoopActive) {
            const float w = hv->scoopOmega;
            const float z = hum_clampf(hv->scoopZeta, 0.1f, 0.999f);
            if (!(w > 0.0f) || !isfinite(w) || !isfinite(z)) {
                hv->scoopPos = 0.0f;
                hv->scoopVel = 0.0f;
                hv->scoopActive = 0;
            } else {
                const float sigma = z * w;
                const float wd    = w * sqrtf(1.0f - z * z);
                const float decay = expf(-sigma * dt);
                const float angle = wd * dt;
                const float c     = cosf(angle);
                const float s     = sinf(angle);
                const float x0    = hv->scoopPos;
                const float v0    = hv->scoopVel;
                const float ratio = sigma / wd;
                hv->scoopPos = decay * (x0 * (c + ratio * s) + (v0 / wd) * s);
                hv->scoopVel = decay * (v0 * (c - ratio * s)
                                        - ((w * w) / wd) * x0 * s);
                if (!isfinite(hv->scoopPos) || !isfinite(hv->scoopVel)) {
                    hv->scoopPos = 0.0f;
                    hv->scoopVel = 0.0f;
                    hv->scoopActive = 0;
                } else {
                    /* WP-99d: Sicherheitsfenster fuer den tieferen Scoop. */
                    hv->scoopPos = hum_clampf(hv->scoopPos, -240.0f, 50.0f);
                    if (fabsf(hv->scoopPos) < 0.05f
                        && fabsf(hv->scoopVel) < 1.0f) {
                        hv->scoopPos = 0.0f;
                        hv->scoopVel = 0.0f;
                        hv->scoopActive = 0;
                    }
                }
            }
        }

        /* Pegel-Glaettung (tau 30 ms). */
        if (dyn <= 1.0e-6f) {
            hv->gainTarget = 1.0f;
            hv->gainCur += cGain * (1.0f - hv->gainCur);
            if (fabsf(hv->gainCur - 1.0f) < 1.0e-4f)
                hv->gainCur = 1.0f;
        } else {
            hv->gainTarget = powf(10.0f, (hv->gainNormDb * dyn) / 20.0f);
            hv->gainCur += cGain * (hv->gainTarget - hv->gainCur);
            hv->gainCur = hum_clampf(hv->gainCur, 0.70f, 1.30f);
        }
        if (!isfinite(hv->gainCur))
            hv->gainCur = 1.0f;

        hv->lastTotalCents = hv->staticCents + drift + hv->scoopPos;
        hv->lastTotalCents = hum_clampf(hv->lastTotalCents, -350.0f, 350.0f);
        if (!isfinite(hv->lastTotalCents))
            hv->lastTotalCents = 0.0f;

        hv->lastDelayMs = hum_effective_delay_samp(hv) * 1000.0f
                        / (float)h->sampleRate;
        if (!isfinite(hv->lastDelayMs))
            hv->lastDelayMs = 0.0f;
    }
}

/* --- Abfragen ------------------------------------------------------------- */

float pl_humanize_voice_semis(const PL_Humanize* h, int voice)
{
    float cents;
    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return 0.0f;
    if (hum_live_amount(h) <= 1.0e-6f && !h->v[voice].wasActive)
        return 0.0f;
    cents = h->v[voice].lastTotalCents;
    if (!isfinite(cents) || fabsf(cents) < PL_HUM_DENORMAL_EPS)
        return 0.0f;
    return cents / 100.0f;
}

float pl_humanize_voice_gain(const PL_Humanize* h, int voice)
{
    float g;
    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return 1.0f;
    if (hum_live_amount(h) <= 1.0e-6f && !h->v[voice].wasActive)
        return 1.0f;
    g = h->v[voice].gainCur;
    if (!isfinite(g) || g < 0.5f || g > 1.5f)
        return 1.0f;
    return g;
}

float pl_humanize_voice_formant_scale(const PL_Humanize* h, int voice)
{
    float pct;
    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return 1.0f;
    if ((hum_live_amount(h) <= 1.0e-6f && !h->v[voice].wasActive)
        || hum_clampf(hum_atomic_load_f(&h->p_formantSpreadPct),
                      0.0f, 50.0f) <= 1.0e-4f)
        return 1.0f;
    pct = h->v[voice].formantPctCur;
    if (!isfinite(pct) || fabsf(pct) < 1.0e-4f)
        return 1.0f;
    /* WP-99c: exakt tangenten-gematchte Exponentialkurve. Bei kleinen
     * Prozentsaetzen ist exp(pct/100) fast identisch zu 1 + pct/100 (z. B.
     * 4 % -> 0.9608/1.0408), bei +-50 % liefert sie musikalisch symmetrische
     * +-8.66 Halbtoene (0.6065/1.6487) statt lopsided linearer Skalierung. */
    return hum_clampf(expf(pct * 0.01f), 0.55f, 1.80f);
}

/* WP-110b: Geglaettete Pro-Stimme-Charakterwerte (Audio-Thread, allokations-
 * frei). Liefert exakt {0,0,0} bei Bypass, Humanize = 0 oder Voice Char = 0. */
void pl_humanize_voice_char(const PL_Humanize* h, int voice,
                            PL_HumanizeChar* out)
{
    const PL_HumanizeVoice* v;
    float t, b, g;

    if (out == NULL)
        return;
    out->tiltNorm = 0.0f;
    out->breathAmt = 0.0f;
    out->gritAmt = 0.0f;
    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return;
    if (hum_live_amount(h) <= 1.0e-6f && !h->v[voice].wasActive)
        return;
    if (hum_clampf(hum_atomic_load_f(&h->p_voiceCharacterPct),
                   0.0f, 100.0f) <= 1.0e-4f)
        return;
    v = &h->v[voice];
    t = isfinite(v->vcTiltCur) ? v->vcTiltCur : 0.0f;
    b = isfinite(v->vcBreathCur) ? v->vcBreathCur : 0.0f;
    g = isfinite(v->vcGritCur) ? v->vcGritCur : 0.0f;
    if (fabsf(t) >= PL_HUM_DENORMAL_EPS)
        out->tiltNorm = t;
    if (fabsf(b) >= PL_HUM_DENORMAL_EPS)
        out->breathAmt = b;
    if (fabsf(g) >= PL_HUM_DENORMAL_EPS)
        out->gritAmt = g;
}

float pl_humanize_char_base_tilt_norm(int slot)
{
    int s = slot % PL_HUMANIZE_MAX_VOICES;
    if (s < 0)
        s += PL_HUMANIZE_MAX_VOICES;
    return 0.75f * kCharTiltBase16[s];
}

/* 4-Punkt-Catmull-Rom-Hermite-Read bei Delay `d` (Samples).
 * Bei ganzzahligem Delay (inkl. d == 0) bit-exakter Direktzugriff;
 * fuer 0 < d < 1 kausaler 2-Punkt-Fallback (kein Griff ueber writePos hinaus). */
static float hum_read_delay(const PL_HumanizeVoice* v, float d)
{
    int di;
    float frac;
    int cap;
    int idx0, idx1;

    if (v->delayBuf == NULL || v->delayCap <= 1)
        return 0.0f;
    cap = v->delayCap;
    if (!isfinite(d) || d < 0.0f)
        d = 0.0f;
    if (cap > 4 && d > (float)(cap - 4))
        d = (float)(cap - 4);
    else if (d > (float)(cap - 2))
        d = (float)(cap - 2);

    di = (int)d;
    frac = d - (float)di;

    idx0 = v->writePos - di;
    if (idx0 < 0) idx0 += cap;

    if (frac <= 1.0e-7f) return v->delayBuf[idx0];

    idx1 = idx0 - 1;
    if (idx1 < 0) idx1 += cap;

    /* Kausaler Schutz fuer d < 1 (idxM1 laege bei writePos + 1) oder
     * sehr kleine Puffer: 2-Punkt linear. */
    if (di < 1 || cap < 5) return v->delayBuf[idx0] * (1.0f - frac) + v->delayBuf[idx1] * frac;

    {
        int idxM1 = idx0 + 1;
        int idx2 = idx1 - 1;
        float ym1, y0, y1, y2;
        float a0, a1, a2;

        if (idxM1 >= cap) idxM1 -= cap;
        if (idx2 < 0) idx2 += cap;

        ym1 = v->delayBuf[idxM1];
        y0 = v->delayBuf[idx0];
        y1 = v->delayBuf[idx1];
        y2 = v->delayBuf[idx2];

        a0 = -0.5f * ym1 + 1.5f * y0 - 1.5f * y1 + 0.5f * y2;
        a1 = ym1 - 2.5f * y0 + 2.0f * y1 - 0.5f * y2;
        a2 = -0.5f * ym1 + 0.5f * y1;
        return ((a0 * frac + a1) * frac + a2) * frac + y0;
    }
}

float pl_humanize_process_sample(PL_Humanize* h, int voice, float raw)
{
    PL_HumanizeVoice* v;
    float out, oldS, curS;

    if (h == NULL || voice < 0 || voice >= PL_HUMANIZE_MAX_VOICES)
        return raw;
    hum_params_sync(h);
    v = &h->v[voice];
    if (hum_amount(h) <= 1.0e-6f && !v->wasActive)
        return raw;
    if (v->delayBuf == NULL || v->delayCap <= 1)
        return raw;
    if (!isfinite(raw))
        raw = 0.0f;
    if (fabsf(raw) < PL_HUM_DENORMAL_EPS)
        raw = 0.0f;

    /* WP-99d: kalter Start bei Delay 0 (roher Knoten). Auch bei Timing = 0
     * bleibt der Puffer warm, damit ein spaeterer Live-Sweep klickfrei
     * einblenden kann. */
    if (!v->wasActive) {
        v->wasActive         = 1;
        v->delayFill         = 0;
        v->tapOldSamp        = 0.0f;
        v->tapCurSamp        = 0.0f;
        v->tapFade           = 1.0f;
        v->pendingTargetSamp = 0.0f;
    }

    /* Rohwert zuerst schreiben, damit Delay 0 den aktuellen Wert liest. */
    v->delayBuf[v->writePos] = raw;
    if (v->delayFill < v->delayCap)
        v->delayFill++;

    /* Sobald genug zusammenhaengende Live-Historie vorhanden ist, startet
     * der 25-ms-Crossfade vom aktuellen (0) auf das gewuenschte Delay. */
    if (v->tapFade >= 1.0f && fabsf(v->pendingTargetSamp - v->tapCurSamp) > 0.5f &&
        v->delayFill >= (int)ceilf(v->pendingTargetSamp) + 3) {
        v->tapOldSamp = v->tapCurSamp;
        v->tapCurSamp = v->pendingTargetSamp;
        v->tapFade    = 0.0f;
    }

    oldS = hum_read_delay(v, v->tapOldSamp);
    curS = hum_read_delay(v, v->tapCurSamp);
    if (v->tapFade >= 1.0f) {
        out = curS;
    } else {
        const float f = hum_clampf(v->tapFade, 0.0f, 1.0f);
        out = (1.0f - f) * oldS + f * curS;
        v->tapFade += (h->fadeSamples > 0)
                        ? (1.0f / (float)h->fadeSamples) : 1.0f;
        if (v->tapFade >= 1.0f)
            v->tapFade = 1.0f;
    }

    v->writePos++;
    if (v->writePos >= v->delayCap)
        v->writePos = 0;

    if (!isfinite(out) || fabsf(out) < PL_HUM_DENORMAL_EPS)
        out = 0.0f;
    return out;
}

int pl_humanize_has_active_voice(const PL_Humanize* h)
{
    int v;
    if (h == NULL)
        return 0;
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v)
        if (h->v[v].wasActive)
            return 1;
    return 0;
}

void pl_humanize_get_telemetry(const PL_Humanize* h, float* outCents,
                               float* outDelayMs, float* outFormantPct,
                               float* outGain)
{
    int v;
    const int bypass = (h == NULL || hum_live_amount(h) <= 1.0e-6f);
    for (v = 0; v < PL_HUMANIZE_MAX_VOICES; ++v) {
        if (bypass) {
            if (outCents != NULL)
                outCents[v] = 0.0f;
            if (outDelayMs != NULL)
                outDelayMs[v] = 0.0f;
            if (outFormantPct != NULL)
                outFormantPct[v] = 0.0f;
            if (outGain != NULL)
                outGain[v] = 1.0f;
            continue;
        }
        if (outCents != NULL)
            outCents[v] = isfinite(h->v[v].lastTotalCents)
                            ? h->v[v].lastTotalCents : 0.0f;
        if (outDelayMs != NULL)
            outDelayMs[v] = isfinite(h->v[v].lastDelayMs)
                              ? h->v[v].lastDelayMs : 0.0f;
        if (outFormantPct != NULL)
            outFormantPct[v] = isfinite(h->v[v].lastFormantPct)
                                 ? h->v[v].lastFormantPct : 0.0f;
        if (outGain != NULL) {
            const float g = h->v[v].gainCur;
            outGain[v] = (isfinite(g) && g > 0.5f && g < 1.5f) ? g : 1.0f;
        }
    }
}

