/*
 * PitchLab - pl_mix: host-neutrale Dry/Wet-Mischung (WP-24, S3)
 *
 * Reines C11, keine Host-Abhaengigkeit, keine Allokation/Locks/String-Lookups
 * im Audio-Pfad. Details zu Zweck, Threading und Design stehen im Dateikopf
 * von pl_mix.h.
 *
 * Diese Datei implementiert:
 *   - einen mono Dry-Ring (physische Laenge PL_MIX_MAX_LATENCY) fuer beide
 *     Kanaele (garantiert identische Kanaele),
 *   - einen Dry-Tap bei (writePos - latency) mit 15-ms-smoothstep-Crossfade
 *     beim Latenzwechsel (kein Realloc),
 *   - eine 1-Pol-Glaettung des Wet-Koeffizienten (tau = 20 ms),
 *   - einen linearen 10-ms-Fade des Wet-Gates (Dry bleibt davon unberuehrt),
 *   - einen Peak-Limiter (instant attack, ~50 ms release, Ceiling -0.3 dBFS)
 *     plus harte +/-1.0-Klemme sowie Denormal-/NaN-Schutz.
 */

#include "pl_mix.h"

/* Die Quell-Konstanten (PL_SRC_FREE/REFERENCE/MIDI_MONO/MIDI_POLY) kommen aus
 * dem MIDI-Faktor-Resolver. Der relative Include vermeidet eine Aenderung der
 * Include-Pfade von pl_dsp (die Datei zieht nur Konstanten, keine Symbole). */
#include "../midi/pl_factor_resolver.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------------- */
/*                 Atomare Felder (thread-sicher ohne Lock)                   */
/* ------------------------------------------------------------------------- */

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) \
    && !defined(__STDC_NO_ATOMICS__)
#  include <stdatomic.h>
#  define PL_MIX_HAS_ATOMICS 1
typedef _Atomic float PL_MixAtomicFloat;
typedef _Atomic int   PL_MixAtomicInt;
#else
#  define PL_MIX_HAS_ATOMICS 0
typedef float PL_MixAtomicFloat;
typedef int   PL_MixAtomicInt;
#endif

static void mix_store_f(PL_MixAtomicFloat* a, float v)
{
#if PL_MIX_HAS_ATOMICS
    atomic_store_explicit(a, v, memory_order_relaxed);
#else
    *a = v;
#endif
}

static float mix_load_f(PL_MixAtomicFloat* a)
{
#if PL_MIX_HAS_ATOMICS
    return atomic_load_explicit(a, memory_order_relaxed);
#else
    return *a;
#endif
}

static void mix_store_i(PL_MixAtomicInt* a, int v)
{
#if PL_MIX_HAS_ATOMICS
    atomic_store_explicit(a, v, memory_order_relaxed);
#else
    *a = v;
#endif
}

static int mix_load_i(PL_MixAtomicInt* a)
{
#if PL_MIX_HAS_ATOMICS
    return atomic_load_explicit(a, memory_order_relaxed);
#else
    return *a;
#endif
}

/* ------------------------------------------------------------------------- */
/*                        Benannte Limiter-Konstanten                         */
/* ------------------------------------------------------------------------- */

/* Release-Zeit des Peak-Limiters (instant attack, langsames Zurueckfahren). */
#define PL_MIX_LIMIT_RELEASE_S   ( 0.050f )

/* Fade-Dauer eines Latenz-Tap-Wechsels in Sekunden. */
#define PL_MIX_TAP_FADE_S        ( 0.015f )

/* Kanal-Obergrenze (mono/stereo, wie MAX_NUM_CHANNELS im Kern). */
#define PL_MIX_MAX_CH           ( 2 )

/* Flush-Schwelle fuer Denormals (unterhalb als 0 behandelt). */
#define PL_MIX_DENORMAL_EPS      ( 1.0e-20f )

/* WP-34: Einheitliche Grenz-Saeuberung dieser Mischstufe. NaN/Inf werden zu 0
 * ersetzt, Denormale (|v| < 1e-20, d. h. < -400 dBFS) zu 0 geflusht. Das ist
 * keine Klangbearbeitung: legitime Signale liegen weit darueber und bleiben
 * bit-genau unveraendert; nur nicht-endarstellbare bzw. denormale Werte werden
 * auf einen sicheren Neutralwert gebracht. Wird an Eingang (Dry), Dry-Ring und
 * Limiter-Ausgang angewendet. */
static float mix_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_MIX_DENORMAL_EPS)
        return 0.0f;
    return v;
}

/* Ausgangs-Hartklemme. Der Limiter begrenzt bereits auf das Ceiling; diese
 * Grenze ist die zusaetzliche Garantie gegen Rundung/Ausreisser. */
#define PL_MIX_HARD_CLIP         ( 1.0f )

/* ------------------------------------------------------------------------- */
/*                                Zustand                                    */
/* ------------------------------------------------------------------------- */

struct PL_Mix {
    /* Dry-Ring (mono, fuer alle Kanaele gemeinsam). */
    float* dryRing;
    int    writePos;        /* naechste Schreibposition */
    float  curDry;          /* Dry-Wert des aktuellen Samples (nach Tap/Blend) */

    /* Konfiguration. */
    int    nChannels;
    int    maxBlock;
    double sampleRate;
    int    prepared;

    /* Dry-Tap / Latenzwechsel. */
    int    latency;         /* aktuell wirksame (fertig geblendete) Latenz */
    int    fadeFrom;        /* Latenz am Anfang des laufenden Crossfades */
    int    fadeTo;          /* Ziel-Latenz des laufenden Crossfades */
    int    fadePos;         /* bereits geblendete Samples */
    int    fadeLen;         /* Gesamtdauer des Crossfades in Samples */
    int    fading;          /* 1 = Crossfade aktiv */

    /* Latenz-Anfrage vom Message-Thread. */
    PL_MixAtomicInt latPending;      /* angeforderte Latenz in Samples */
    PL_MixAtomicInt latPendingFlag;  /* 1 = neue Anfrage liegt vor */

    /* Dry/Wet-Glaettung (1-Pol). */
    PL_MixAtomicFloat wetTargetAtomic; /* Ziel von aussen (thread-safe) */
    float  wetCoef;                    /* geglaetteter Wet-Anteil */
    float  dwCoef;                     /* 1 - exp(-1/(tau*sr)) */

    /* Wet-Gate (linearer Fade). */
    float  gateGain;
    float  gateStep;        /* Schrittweite je Sample */

    /* Peak-Limiter. */
    float  limThresh;
    float  limRelCoef;
    float  limGain[PL_MIX_MAX_CH];
};

/* ------------------------------------------------------------------------- */
/*                                Helfer                                     */
/* ------------------------------------------------------------------------- */

static int mix_clamp_latency(int latencySamples)
{
    int l = latencySamples;
    if (l < 0)
        l = 0;
    /* Maximal MAX-1, damit der Tap nie mit der frisch geschriebenen Position
     * kollidiert (ein Ring der Laenge N speichert N verschiedene Delays). */
    if (l > PL_MIX_MAX_LATENCY - 1)
        l = PL_MIX_MAX_LATENCY - 1;
    return l;
}

/* Ring-Index fuer die Verzoegerung `delay` relativ zum zuletzt geschriebenen
 * Sample: writePos zeigt auf die NAECHSTE Schreibstelle, das zuletzt
 * geschriebene Sample liegt bei writePos-1. */
static int mix_tap_index(const PL_Mix* m, int delay)
{
    int idx = m->writePos - 1 - delay;
    while (idx < 0)
        idx += PL_MIX_MAX_LATENCY;
    return idx;
}

/* Liest den Dry-Tap und blendet bei aktivem Crossfade zwischen alter und neuer
 * Position (smoothstep). Advance des Fades geschieht genau einmal je Sample. */
static float mix_read_dry(PL_Mix* m)
{
    float dry;

    if (m->fading) {
        int i0 = mix_tap_index(m, m->fadeFrom);
        int i1 = mix_tap_index(m, m->fadeTo);
        float t;
        float s;

        t = (float)m->fadePos / (float)m->fadeLen;
        if (t < 0.0f) t = 0.0f;
        if (t > 1.0f) t = 1.0f;
        s = t * t * (3.0f - 2.0f * t);   /* smoothstep: weich in/out */

        dry = m->dryRing[i0] * (1.0f - s) + m->dryRing[i1] * s;

        m->fadePos++;
        if (m->fadePos >= m->fadeLen) {
            m->fading  = 0;
            m->latency = m->fadeTo;
        }
    } else {
        dry = m->dryRing[mix_tap_index(m, m->latency)];
    }

    dry = mix_sanitize(dry);
    return dry;
}

/* ------------------------------------------------------------------------- */
/*                                  API                                      */
/* ------------------------------------------------------------------------- */

PL_Mix* pl_mix_create(void)
{
    PL_Mix* m = (PL_Mix*)calloc(1, sizeof(PL_Mix));
    if (m == NULL)
        return NULL;

    m->dryRing = (float*)calloc(PL_MIX_MAX_LATENCY, sizeof(float));
    if (m->dryRing == NULL) {
        free(m);
        return NULL;
    }

    /* Sichere Defaults, damit ein Zugriff vor prepare() nicht entgleist. */
    m->sampleRate = 48000.0;
    m->nChannels  = 1;
    m->maxBlock   = 1;
    m->latency    = 0;
    m->fadeFrom   = 0;
    m->fadeTo     = 0;
    m->fadeLen    = 1;
    m->dwCoef     = 1.0f;
    m->gateStep   = 1.0f;
    m->limThresh  = powf(10.0f, PL_MIX_LIMIT_DB / 20.0f);
    m->limRelCoef = 0.0f;
    m->limGain[0] = 1.0f;
    m->limGain[1] = 1.0f;
    m->wetCoef    = 0.0f;
    m->gateGain   = 1.0f;
    m->prepared   = 0;

    mix_store_f(&m->wetTargetAtomic, 0.0f);
    mix_store_i(&m->latPending, 0);
    mix_store_i(&m->latPendingFlag, 0);

    return m;
}

void pl_mix_destroy(PL_Mix** m)
{
    if (m == NULL || *m == NULL)
        return;
    free((*m)->dryRing);
    (*m)->dryRing = NULL;
    free(*m);
    *m = NULL;
}

void pl_mix_prepare(PL_Mix* m, double sampleRate, int nChannels,
                    int maxBlock, int latencySamples)
{
    if (m == NULL)
        return;

    /* Allokation nur hier bzw. in create(). */
    if (m->dryRing == NULL) {
        m->dryRing = (float*)calloc(PL_MIX_MAX_LATENCY, sizeof(float));
        if (m->dryRing == NULL)
            return;
    }

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    m->sampleRate = sampleRate;
    m->nChannels  = (nChannels < 1) ? 1
                  : (nChannels > PL_MIX_MAX_CH ? PL_MIX_MAX_CH : nChannels);
    m->maxBlock   = (maxBlock > 0) ? maxBlock : 1;

    /* 1-Pol-Koeffizient der Wet-Glaettung (tau = 20 ms). */
    m->dwCoef = (float)(1.0 - exp(-1.0 / ((double)PL_MIX_DW_TAU_MS * 0.001
                                          * sampleRate)));

    /* Linearer Gate-Fade: Schrittweite fuer 10 ms. */
    m->gateStep = (float)(1.0 / ((double)PL_MIX_GATE_FADE_MS * 0.001
                                 * sampleRate));
    if (m->gateStep <= 0.0f)
        m->gateStep = 1.0f;

    /* Limiter. */
    m->limThresh  = powf(10.0f, PL_MIX_LIMIT_DB / 20.0f);
    m->limRelCoef = (float)(1.0
        - exp(-1.0 / ((double)PL_MIX_LIMIT_RELEASE_S * sampleRate)));

    /* Startlatenz ohne Fade. */
    m->latency  = mix_clamp_latency(latencySamples);
    m->fadeFrom = m->latency;
    m->fadeTo   = m->latency;
    m->fadePos  = 0;
    m->fadeLen  = 1;
    m->fading   = 0;

    mix_store_i(&m->latPending, m->latency);
    mix_store_i(&m->latPendingFlag, 0);

    m->prepared = 1;
    pl_mix_reset(m);
}

void pl_mix_set_latency(PL_Mix* m, int latencySamples)
{
    if (m == NULL)
        return;
    {
        int l = mix_clamp_latency(latencySamples);
        mix_store_i(&m->latPending, l);
        mix_store_i(&m->latPendingFlag, 1);
    }
}

void pl_mix_set_dry_wet(PL_Mix* m, float wet01)
{
    if (m == NULL)
        return;
    if (!isfinite(wet01))
        wet01 = 0.0f;
    if (wet01 < 0.0f) wet01 = 0.0f;
    if (wet01 > 1.0f) wet01 = 1.0f;
    mix_store_f(&m->wetTargetAtomic, wet01);
}

void pl_mix_reset(PL_Mix* m)
{
    if (m == NULL)
        return;

    if (m->dryRing != NULL)
        memset(m->dryRing, 0, (size_t)PL_MIX_MAX_LATENCY * sizeof(float));

    m->writePos = 0;
    m->curDry   = 0.0f;

    /* Wet-Glaettung springt auf das Ziel (Snap bei reset/prepare). */
    m->wetCoef = mix_load_f(&m->wetTargetAtomic);

    /* Gate offen starten (kein Einblenden von Stille bei Reset). */
    m->gateGain = 1.0f;

    m->limGain[0] = 1.0f;
    m->limGain[1] = 1.0f;

    m->fading   = 0;
    m->fadeFrom = m->latency;
    m->fadeTo   = m->latency;
    m->fadePos  = 0;
}

void pl_mix_push(PL_Mix* m, float dryMono)
{
    if (m == NULL || m->dryRing == NULL)
        return;

    /* Latenz-Anfrage des Message-Threads uebernehmen (lockfrei). */
    if (mix_load_i(&m->latPendingFlag) != 0) {
        int req;
        int cur;
        mix_store_i(&m->latPendingFlag, 0);
        req = mix_load_i(&m->latPending);
        cur = m->fading ? m->fadeTo : m->latency;
        if (req != cur) {
            m->fadeFrom = cur;
            m->fadeTo   = req;
            m->fadePos  = 0;
            m->fadeLen  = (int)((double)PL_MIX_TAP_FADE_S * m->sampleRate + 0.5);
            if (m->fadeLen < 1)
                m->fadeLen = 1;
            m->fading = 1;
        }
    }

    dryMono = mix_sanitize(dryMono);

    m->dryRing[m->writePos] = dryMono;
    m->writePos++;
    if (m->writePos >= PL_MIX_MAX_LATENCY)
        m->writePos = 0;

    /* Dry-Tap (ggf. mit Crossfade) VOR der Mischung bestimmen. */
    m->curDry = mix_read_dry(m);
}

void pl_mix_tick(PL_Mix* m, int gateOpen)
{
    float wtarget;
    float gtarget;

    if (m == NULL)
        return;

    /* Wet-Koeffizient 1-polig glaetten (Snap erfolgt in reset/prepare). */
    wtarget = mix_load_f(&m->wetTargetAtomic);
    m->wetCoef += (wtarget - m->wetCoef) * m->dwCoef;
    if (!isfinite(m->wetCoef))
        m->wetCoef = wtarget;
    if (fabsf(m->wetCoef) < PL_MIX_DENORMAL_EPS)
        m->wetCoef = 0.0f;

    /* Wet-Gate linear faden. Dry bleibt unberuehrt. */
    gtarget = (gateOpen != 0) ? 1.0f : 0.0f;
    if (m->gateGain < gtarget) {
        m->gateGain += m->gateStep;
        if (m->gateGain > 1.0f)
            m->gateGain = 1.0f;
    } else if (m->gateGain > gtarget) {
        m->gateGain -= m->gateStep;
        if (m->gateGain < 0.0f)
            m->gateGain = 0.0f;
    }
    if (!isfinite(m->gateGain))
        m->gateGain = gtarget;
    if (fabsf(m->gateGain) < PL_MIX_DENORMAL_EPS)
        m->gateGain = 0.0f;
}

float pl_mix_mix_ch(PL_Mix* m, int ch, float wet)
{
    float dry;
    float w;
    float g;
    float x;
    float a;
    float gNeed;

    if (m == NULL)
        return 0.0f;

    if (ch < 0 || ch >= PL_MIX_MAX_CH)
        ch = 0;

    wet = mix_sanitize(wet);

    dry = m->curDry;
    w   = m->wetCoef;
    g   = m->gateGain;

    /* Dry wird nicht gegated, nur der Wet-Anteil. */
    x = dry * (1.0f - w) + wet * g * w;

    /* Peak-Limiter: instant attack, langsames Release. */
    a = fabsf(x);
    gNeed = (a > m->limThresh) ? (m->limThresh / a) : 1.0f;
    if (gNeed < m->limGain[ch])
        m->limGain[ch] = gNeed;                                    /* instant */
    else
        m->limGain[ch] += (1.0f - m->limGain[ch]) * m->limRelCoef;  /* release */

    x *= m->limGain[ch];

    /* NaN/Inf-Schutz: Zustand nie in einen unendlichen Zustand laufen lassen. */
    if (!isfinite(x)) {
        m->limGain[ch] = 1.0f;
        x = 0.0f;
    }

    /* Ceiling + harte Klemme. */
    if (x >  m->limThresh) x =  m->limThresh;
    if (x < -m->limThresh) x = -m->limThresh;
    if (x >  PL_MIX_HARD_CLIP) x =  PL_MIX_HARD_CLIP;
    if (x < -PL_MIX_HARD_CLIP) x = -PL_MIX_HARD_CLIP;

    /* Denormals zu 0. */
    if (fabsf(x) < PL_MIX_DENORMAL_EPS)
        x = 0.0f;

    return x;
}

void pl_mix_process_block(PL_Mix* m, const float* dryMono,
                          float* const* io, int nCh, int n, int gateOpen)
{
    int i;
    int ch;

    if (m == NULL || io == NULL || n <= 0)
        return;

    if (nCh < 0)
        nCh = 0;
    if (nCh > PL_MIX_MAX_CH)
        nCh = PL_MIX_MAX_CH;

    for (i = 0; i < n; i++) {
        float d = (dryMono != NULL) ? dryMono[i] : 0.0f;

        /* Erst pushen (Dry-Ring/Tap), dann ticken, dann mischen. So ist auch
         * In-Place (dryMono == io[0]) korrekt: der Rohwert wird gelesen, bevor
         * der Ausgang geschrieben wird. */
        pl_mix_push(m, d);
        pl_mix_tick(m, gateOpen);

        for (ch = 0; ch < nCh; ch++) {
            float wet;
            if (io[ch] == NULL)
                continue;
            wet = io[ch][i];
            io[ch][i] = pl_mix_mix_ch(m, ch, wet);
        }
    }
}

/* WP-34: Diagnose des zuletzt berechneten Dry-Anteils (nach Tap/Sanitize).
 * Dient dem Ueberlast-Test als Nachweis, dass die Eingangs-Saeuberung greift
 * (der Limiter-Ausgang ist konstruktiv immer finit; der Dry-Wert ist es nur
 * mit aktiver Grenz-Saeuberung). Keine Allokation, kein Lock. */
float pl_mix_last_dry(const PL_Mix* m)
{
    if (m == NULL)
        return 0.0f;
    return m->curDry;
}

/* WP-46: Diagnose des aktuellen Wet-Gate-Gains (0..1). Reiner Lesezugriff. */
float pl_mix_gate_gain(const PL_Mix* m)
{
    if (m == NULL)
        return 0.0f;
    return m->gateGain;
}

int pl_mix_gate_target(int pitchSource, int voiced, int noteHeld)
{
    switch (pitchSource) {
        case PL_SRC_FREE:
        case PL_SRC_HARMONY_SCALE:  /* WP-81a: audio-getrieben, kein Noten-Gate */
        case PL_SRC_HARMONY_CHORD:  /* WP-81b: Akkordgitter, kein Noten-Gate */
            return 1;
        case PL_SRC_REFERENCE:
            return (voiced != 0) ? 1 : 0;
        case PL_SRC_MIDI_MONO:
        case PL_SRC_MIDI_POLY:
            return (noteHeld != 0) ? 1 : 0;
        default:
            return 1;
    }
}
