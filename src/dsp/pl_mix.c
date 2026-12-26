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
 * den gemeinsamen MIDI-Typen. Der relative Include vermeidet eine Aenderung der
 * Include-Pfade von pl_dsp (die Datei zieht nur Konstanten, keine Symbole). */
#include "../midi/pl_midi_types.h"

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

static int mix_load_i(const PL_MixAtomicInt* a)
{
#if PL_MIX_HAS_ATOMICS
    return atomic_load_explicit((PL_MixAtomicInt*)a, memory_order_relaxed);
#else
    return *a;
#endif
}

static int mix_exchange_i(PL_MixAtomicInt* a, int v)
{
#if PL_MIX_HAS_ATOMICS
    return atomic_exchange_explicit(a, v, memory_order_acq_rel);
#else
    int old = *a;
    *a = v;
    return old;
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

/* WP-92: Zeitkonstante der Choir-Tone-Glaettung (1-Pol), 15 ms. */
#define PL_MIX_CHOIR_SMOOTH_MS   ( 0.015f )

/* WP-92: Bypass-Schwelle. Unterhalb dieses Betrags (dB) laeuft der Shelf
 * exakt gar nicht: kein Filter, kein Zustand, bit-identisch zum Bestand. */
#define PL_MIX_CHOIR_BYPASS_DB   ( 1.0e-4f )

/* Audit D6: Koeffizienten-Neuberechnung bei laufender Automatisierung nur
 * alle 16 Samples (pow/cos/sin/sqrt), Endziel wird sofort gesetzt. */
#define PL_MIX_CHOIR_COEF_STRIDE ( 16 )

/* WP-92: Denormal-Schwelle fuer den double-Filterzustand. */
#define PL_MIX_SHELF_DENORM      ( 1.0e-30 )

/* WP-92: ein RBJ-Shelf 2. Ordnung (S = 1) in Transposed Direct Form II.
 * Der Zustand ist bewusst `double` (Filter-Rundung), die Koeffizienten werden
 * nur bei echter dB-Aenderung neu berechnet. */
typedef struct {
    double b0, b1, b2;              /* normiert auf a0 = 1 */
    double a1, a2;
    double z1[PL_MIX_MAX_CH];
    double z2[PL_MIX_MAX_CH];
    float  coefDb;                  /* dB-Wert der aktuellen Koeffizienten */
    int    active;                  /* 0 = exakter Bypass */
    int    coefCountdown;           /* Audit D6: Throttle-Zaehler */
} PL_MixShelf;

/* ------------------------------------------------------------------------- */
/*                                Zustand                                    */
/* ------------------------------------------------------------------------- */

struct PL_Mix {
    /* Dry-Ring (mono, fuer alle Kanaele gemeinsam). */
    float* dryRing;
    PL_MixAtomicInt ringCap; /* physische Ringlaenge (nur in prepare geaendert) */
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

    /* Latenz-Anfrage vom Message-Thread. Sentinel -1 = kein ausstehender
     * Wechsel; ein einzelnes Atomic genuegt fuer release/acquire-Synchronisation
     * (kein separates Flag, das vor dem Lesen geloescht werden koennte). */
    PL_MixAtomicInt latPending;      /* angeforderte Latenz in Samples, -1 = leer */

    /* Dry/Wet-Glaettung (1-Pol). */
    PL_MixAtomicFloat wetTargetAtomic; /* Ziel von aussen (thread-safe) */
    float  wetCoef;                    /* geglaetteter Wet-Anteil */
    float  dwCoef;                     /* 1 - exp(-1/(tau*sr)) */

    /* Wet-Gate (linearer Fade). */
    float  gateGain;
    float  gateStep;        /* Schrittweite je Sample */

    /* Peak-Limiter (stereo-verlinkt mit Peak-Hold). */
    float  limThresh;
    float  limRelCoef;
    float  limGain;        /* stereo-verlinkter Limiter-Gain (0..1) */
    int    limHoldSamples; /* Peak-Hold-Laenge in Samples (5 ms)    */
    int    limHoldLeft;    /* verbleibende Hold-Samples vor Release */

    /* WP-92: Choir Tone. Die Ziele kommen thread-safe von aussen (atomar),
     * geglaettet wird im Audio-Pfad (pl_mix_tick), gefiltert nur das Wet. */
    PL_MixAtomicFloat choirBassTargetAtomic;
    PL_MixAtomicFloat choirAirTargetAtomic;
    float  choirCoef;               /* 1-Pol-Koeffizient (~15 ms) */
    float  bassTargetDb;
    float  bassCurDb;
    float  airTargetDb;
    float  airCurDb;
    PL_MixShelf bassShelf;
    PL_MixShelf airShelf;
};

/* ------------------------------------------------------------------------- */
/*                      WP-92: Choir-Tone-Shelves                            */
/* ------------------------------------------------------------------------- */

static void mix_shelf_clear(PL_MixShelf* s)
{
    int ch;
    s->b0 = 1.0;
    s->b1 = 0.0;
    s->b2 = 0.0;
    s->a1 = 0.0;
    s->a2 = 0.0;
    s->coefDb = 0.0f;
    s->active = 0;
    s->coefCountdown = 0;
    for (ch = 0; ch < PL_MIX_MAX_CH; ++ch) {
        s->z1[ch] = 0.0;
        s->z2[ch] = 0.0;
    }
}

/* Berechnet die RBJ-Koeffizienten (S = 1) und setzt den Bypass-Zustand.
 * `highShelf` 0 = Low-Shelf, 1 = High-Shelf. Keine Allokation, kein Lock. */
static void mix_shelf_set_db(PL_MixShelf* s, float db, float f0,
                             double sampleRate, int highShelf)
{
    double A, w0, cw, sw, alpha, sqrtA;
    double b0, b1, b2, a0, a1, a2;
    int ch;

    if (s == NULL)
        return;
    if (!isfinite((double)db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    /* Sicherheit bei niedrigen Sampleraten: Eckfrequenz unter 0.45 * fs. */
    if ((double)f0 > 0.45 * sampleRate)
        f0 = (float)(0.45 * sampleRate);
    if (f0 <= 0.0f) {
        mix_shelf_clear(s);
        return;
    }

    A       = pow(10.0, (double)db / 40.0);
    w0      = 2.0 * 3.14159265358979323846 * (double)f0 / sampleRate;
    cw      = cos(w0);
    sw      = sin(w0);
    sqrtA   = sqrt(A);
    /* Butterworth-Flanke (S = 1): alpha = sin(w0) / sqrt(2). */
    alpha   = sw / 1.41421356237309504880;

    if (highShelf) {
        b0 =  A * ((A + 1.0) + (A - 1.0) * cw + 2.0 * sqrtA * alpha);
        b1 = -2.0 * A * ((A - 1.0) + (A + 1.0) * cw);
        b2 =  A * ((A + 1.0) + (A - 1.0) * cw - 2.0 * sqrtA * alpha);
        a0 =       (A + 1.0) - (A - 1.0) * cw + 2.0 * sqrtA * alpha;
        a1 =  2.0 * ((A - 1.0) - (A + 1.0) * cw);
        a2 =       (A + 1.0) - (A - 1.0) * cw - 2.0 * sqrtA * alpha;
    } else {
        b0 =  A * ((A + 1.0) - (A - 1.0) * cw + 2.0 * sqrtA * alpha);
        b1 =  2.0 * A * ((A - 1.0) - (A + 1.0) * cw);
        b2 =  A * ((A + 1.0) - (A - 1.0) * cw - 2.0 * sqrtA * alpha);
        a0 =       (A + 1.0) + (A - 1.0) * cw + 2.0 * sqrtA * alpha;
        a1 = -2.0 * ((A - 1.0) + (A + 1.0) * cw);
        a2 =       (A + 1.0) + (A - 1.0) * cw - 2.0 * sqrtA * alpha;
    }

    if (!isfinite(a0) || fabs(a0) < 1.0e-12) {
        mix_shelf_clear(s);
        return;
    }

    s->b0 = b0 / a0;
    s->b1 = b1 / a0;
    s->b2 = b2 / a0;
    s->a1 = a1 / a0;
    s->a2 = a2 / a0;
    s->coefDb = db;
    s->active = (fabsf(db) >= PL_MIX_CHOIR_BYPASS_DB) ? 1 : 0;
    if (!s->active) {
        for (ch = 0; ch < PL_MIX_MAX_CH; ++ch) {
            s->z1[ch] = 0.0;
            s->z2[ch] = 0.0;
        }
    }
}

/* Ein Sample durch das Shelf (TDF-II). Der Zustand wird gegen NaN/Inf und
 * Denormals gesichert; im Fehlerfall bleibt der Filter neutral und sauber. */
static double mix_shelf_process(PL_MixShelf* s, int ch, double x)
{
    double y, z1, z2;

    y  = s->b0 * x + s->z1[ch];
    z1 = s->b1 * x - s->a1 * y + s->z2[ch];
    z2 = s->b2 * x - s->a2 * y;

    if (!isfinite(y) || !isfinite(z1) || !isfinite(z2)) {
        s->z1[ch] = 0.0;
        s->z2[ch] = 0.0;
        return 0.0;
    }
    if (fabs(z1) < PL_MIX_SHELF_DENORM) z1 = 0.0;
    if (fabs(z2) < PL_MIX_SHELF_DENORM) z2 = 0.0;
    s->z1[ch] = z1;
    s->z2[ch] = z2;
    return y;
}

/* Glaettet einen dB-Zielwert (~15 ms) und aktualisiert die Koeffizienten nur,
 * wenn sich der Wert hoerbar relevant (>= 0.001 dB) geaendert hat.
 * Audit D6: waehrend einer Rampe hoechstens alle 16 Samples neu berechnen;
 * am exakten Ziel und beim Bypass-Wechsel sofort. */
static void mix_choir_smooth(PL_Mix* m, PL_MixShelf* s, float* curDb,
                             float targetDb, float f0, int highShelf)
{
    float cur = *curDb;
    float diff = targetDb - cur;

    if (diff != 0.0f) {
        cur += diff * m->choirCoef;
        if (fabsf(targetDb - cur) < 1.0e-3f)
            cur = targetDb;
        *curDb = cur;
    }
    if (!isfinite(cur)) {
        cur = targetDb;
        *curDb = cur;
    }

    {
        const int wantActive =
            (fabsf(cur) >= PL_MIX_CHOIR_BYPASS_DB) ? 1 : 0;
        const int needRecomp = (fabsf(cur - s->coefDb) >= 1.0e-3f)
                            || (s->active != wantActive);
        if (needRecomp) {
            const int forceNow = (cur == targetDb)
                              || (s->active != wantActive);
            if (forceNow || s->coefCountdown <= 0) {
                mix_shelf_set_db(s, cur, f0, m->sampleRate, highShelf);
                s->coefCountdown = PL_MIX_CHOIR_COEF_STRIDE;
            } else {
                s->coefCountdown--;
            }
        } else {
            s->coefCountdown = 0;
        }
    }
}

static int mix_clamp_latency(const PL_Mix* m, int latencySamples)
{
    int l = latencySamples;
    int cap = mix_load_i(&m->ringCap);
    if (cap < 1)
        cap = 1;
    if (l < 0)
        l = 0;
    /* Maximal cap-1, damit der Tap nie mit der frisch geschriebenen Position
     * kollidiert (ein Ring der Laenge N speichert N verschiedene Delays). */
    if (l > cap - 1)
        l = cap - 1;
    return l;
}

/* Ring-Index fuer die Verzoegerung `delay` relativ zum zuletzt geschriebenen
 * Sample: writePos zeigt auf die NAECHSTE Schreibstelle, das zuletzt
 * geschriebene Sample liegt bei writePos-1. */
static int mix_tap_index(const PL_Mix* m, int delay)
{
    int cap = mix_load_i(&m->ringCap);
    int idx;
    if (cap < 1)
        return 0;
    idx = m->writePos - 1 - delay;
    while (idx < 0)
        idx += cap;
    if (idx >= cap)
        idx %= cap;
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
    mix_store_i(&m->ringCap, PL_MIX_MAX_LATENCY);
    m->sampleRate = 48000.0;
    m->nChannels  = 1;
    m->maxBlock   = 1;
    m->latency    = 0;
    m->fadeFrom   = 0;
    m->fadeTo     = 0;
    m->fadeLen    = 1;
    m->dwCoef     = 1.0f;
    m->gateStep   = 1.0f;
    m->limThresh      = powf(10.0f, PL_MIX_LIMIT_DB / 20.0f);
    m->limRelCoef     = 0.0f;
    m->limGain        = 1.0f;
    m->limHoldSamples = (int)((double)PL_MIX_LIMIT_HOLD_MS * 0.001 * 48000.0 + 0.5);
    m->limHoldLeft    = 0;
    m->wetCoef    = 0.0f;
    m->gateGain   = 1.0f;
    m->prepared   = 0;

    /* WP-92: Choir Tone neutral starten (0 dB = exakter Bypass). */
    m->choirCoef    = 1.0f;
    m->bassTargetDb = 0.0f;
    m->bassCurDb    = 0.0f;
    m->airTargetDb  = 0.0f;
    m->airCurDb     = 0.0f;
    mix_shelf_clear(&m->bassShelf);
    mix_shelf_clear(&m->airShelf);
    mix_store_f(&m->choirBassTargetAtomic, 0.0f);
    mix_store_f(&m->choirAirTargetAtomic, 0.0f);

    mix_store_f(&m->wetTargetAtomic, 0.0f);
    mix_store_i(&m->latPending, -1);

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
    int need;

    if (m == NULL)
        return;

    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;

    /* Allokation nur hier bzw. in create(). Dynamische Kapazitaet deckt
     * 16384-FFT + Beatbox + Lookahead + Detector-Sync + PSYNC 200 ms auch
     * bei 192 kHz ab. */
    need = PL_MIX_MAX_LATENCY;
    {
        int srNeed = 128 + 16384 + (int)(0.26 * sampleRate + 0.5) + 4096;
        if (srNeed > need)
            need = srNeed;
        if (latencySamples + 4096 > need)
            need = latencySamples + 4096;
    }
    if (m->dryRing == NULL || need > mix_load_i(&m->ringCap)) {
        float* nr = (float*)calloc((size_t)need, sizeof(float));
        if (nr == NULL)
            return;
        free(m->dryRing);
        m->dryRing = nr;
        mix_store_i(&m->ringCap, need);
    }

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

    /* WP-92: Glaettung der Choir-Tone-dB-Werte (~15 ms). */
    m->choirCoef = (float)(1.0 - exp(-1.0 / ((double)PL_MIX_CHOIR_SMOOTH_MS
                                             * sampleRate)));

    /* Limiter. */
    m->limThresh  = powf(10.0f, PL_MIX_LIMIT_DB / 20.0f);
    m->limRelCoef = (float)(1.0
        - exp(-1.0 / ((double)PL_MIX_LIMIT_RELEASE_S * sampleRate)));
    m->limHoldSamples = (int)((double)PL_MIX_LIMIT_HOLD_MS * 0.001 * sampleRate + 0.5);
    if (m->limHoldSamples < 0)
        m->limHoldSamples = 0;

    /* Startlatenz ohne Fade. */
    m->latency  = mix_clamp_latency(m, latencySamples);
    m->fadeFrom = m->latency;
    m->fadeTo   = m->latency;
    m->fadePos  = 0;
    m->fadeLen  = 1;
    m->fading   = 0;

    mix_store_i(&m->latPending, -1);

    m->prepared = 1;
    pl_mix_reset(m);
}

void pl_mix_set_latency(PL_Mix* m, int latencySamples)
{
    if (m == NULL)
        return;
    {
        int l = mix_clamp_latency(m, latencySamples);
#if PL_MIX_HAS_ATOMICS
        atomic_store_explicit(&m->latPending, l, memory_order_release);
#else
        m->latPending = l;
#endif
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

/* WP-92: Choir-Tone-Ziele. Klemmen, NaN/Inf auf neutral, atomar ablegen;
 * die Glaettung/Anwendung macht ausschliesslich der Audio-Pfad. */
void pl_mix_set_choir_bass_db(PL_Mix* m, float db)
{
    if (m == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    mix_store_f(&m->choirBassTargetAtomic, db);
}

float pl_mix_get_choir_bass_db(const PL_Mix* m)
{
    if (m == NULL)
        return 0.0f;
    return mix_load_f((PL_MixAtomicFloat*)&m->choirBassTargetAtomic);
}

void pl_mix_set_choir_air_db(PL_Mix* m, float db)
{
    if (m == NULL)
        return;
    if (!isfinite(db))
        db = 0.0f;
    if (db < PL_MIX_CHOIR_MIN_DB) db = PL_MIX_CHOIR_MIN_DB;
    if (db > PL_MIX_CHOIR_MAX_DB) db = PL_MIX_CHOIR_MAX_DB;
    mix_store_f(&m->choirAirTargetAtomic, db);
}

float pl_mix_get_choir_air_db(const PL_Mix* m)
{
    if (m == NULL)
        return 0.0f;
    return mix_load_f((PL_MixAtomicFloat*)&m->choirAirTargetAtomic);
}

void pl_mix_reset(PL_Mix* m)
{
    if (m == NULL)
        return;

    if (m->dryRing != NULL)
        memset(m->dryRing, 0, (size_t)mix_load_i(&m->ringCap) * sizeof(float));

    m->writePos = 0;
    m->curDry   = 0.0f;

    /* Wet-Glaettung springt auf das Ziel (Snap bei reset/prepare). */
    m->wetCoef = mix_load_f(&m->wetTargetAtomic);

    /* WP-92: Choir Tone springt ebenfalls auf das Ziel und verwirft den
     * Filterzustand (deterministischer Reset, keine Altlast im Ring). */
    m->bassTargetDb = mix_load_f(&m->choirBassTargetAtomic);
    m->bassCurDb    = m->bassTargetDb;
    m->airTargetDb  = mix_load_f(&m->choirAirTargetAtomic);
    m->airCurDb     = m->airTargetDb;
    mix_shelf_set_db(&m->bassShelf, m->bassCurDb, PL_MIX_CHOIR_BASS_HZ,
                     m->sampleRate, 0);
    mix_shelf_set_db(&m->airShelf, m->airCurDb, PL_MIX_CHOIR_AIR_HZ,
                     m->sampleRate, 1);
    m->bassShelf.coefCountdown = 0;
    m->airShelf.coefCountdown = 0;
    /* Bedingungslos die Filterzustaende leeren, auch bei aktivem Bass/Air-EQ:
     * ein Reset darf keine Altlast in z1/z2 hinterlassen. */
    {
        int ch;
        for (ch = 0; ch < PL_MIX_MAX_CH; ++ch) {
            m->bassShelf.z1[ch] = 0.0;
            m->bassShelf.z2[ch] = 0.0;
            m->airShelf.z1[ch]  = 0.0;
            m->airShelf.z2[ch]  = 0.0;
        }
    }

    /* Gate offen starten (kein Einblenden von Stille bei Reset). */
    m->gateGain = 1.0f;

    m->limGain     = 1.0f;
    m->limHoldLeft = 0;

    m->fading   = 0;
    m->fadeFrom = m->latency;
    m->fadeTo   = m->latency;
    m->fadePos  = 0;
}

void pl_mix_push(PL_Mix* m, float dryMono)
{
    if (m == NULL || m->dryRing == NULL)
        return;

    /* Latenz-Anfrage des Message-Threads uebernehmen (lockfrei). Waehrend
     * eines laufenden Tap-Fades bleibt der Wunsch stehen (der neueste gewinnt)
     * und wird direkt nach dem Fade klickfrei angefahren - kein Mid-Fade-Sprung. */
    if (!m->fading) {
        int req = mix_exchange_i(&m->latPending, -1);
        if (req >= 0 && req != m->latency) {
            m->fadeFrom = m->latency;
            m->fadeTo   = req;
            m->fadePos  = 0;
            m->fadeLen  = (int)((double)PL_MIX_TAP_FADE_S * m->sampleRate + 0.5);
            if (m->fadeLen < 1)
                m->fadeLen = 1;
            m->fading = 1;
        }
    }

    dryMono = mix_sanitize(dryMono);

    {
        int cap = mix_load_i(&m->ringCap);
        m->dryRing[m->writePos] = dryMono;
        m->writePos++;
        if (m->writePos >= cap)
            m->writePos = 0;
    }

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

    /* WP-92: Choir-Tone-Ziele uebernehmen und weich nachfuehren. Bei 0 dB
     * bleibt der Filter exakt aus (kein Zustand, keine Arithmetik). */
    m->bassTargetDb = mix_load_f(&m->choirBassTargetAtomic);
    m->airTargetDb  = mix_load_f(&m->choirAirTargetAtomic);
    mix_choir_smooth(m, &m->bassShelf, &m->bassCurDb, m->bassTargetDb,
                     PL_MIX_CHOIR_BASS_HZ, 0);
    mix_choir_smooth(m, &m->airShelf, &m->airCurDb, m->airTargetDb,
                     PL_MIX_CHOIR_AIR_HZ, 1);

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

static float mix_pre_limit_ch(PL_Mix* m, int ch, float wet)
{
    float dry;
    float w;
    float g;
    float x;

    if (ch < 0 || ch >= PL_MIX_MAX_CH)
        ch = 0;

    wet = mix_sanitize(wet);

    /* WP-92: Choir Tone formt ausschliesslich den Wet-Anteil, VOR der
     * Dry/Wet-Mischung. Bei 0 dB laufen beide Zweige gar nicht (exakter
     * Bypass, bit-identisch zum Bestand, keine zusaetzliche Latenz). */
    if (m->bassShelf.active)
        wet = (float)mix_shelf_process(&m->bassShelf, ch, (double)wet);
    if (m->airShelf.active)
        wet = (float)mix_shelf_process(&m->airShelf, ch, (double)wet);
    wet = mix_sanitize(wet);

    dry = m->curDry;
    w   = m->wetCoef;
    g   = m->gateGain;

    /* Dry wird nicht gegated, nur der Wet-Anteil. */
    x = dry * (1.0f - w) + wet * g * w;
    if (!isfinite(x))
        x = 0.0f;
    return x;
}

static float mix_limiter_step(PL_Mix* m, float maxAbs)
{
    const float gNeed = (maxAbs > m->limThresh)
                      ? (m->limThresh / maxAbs) : 1.0f;

    if (gNeed < m->limGain) {
        m->limGain     = gNeed;
        m->limHoldLeft = m->limHoldSamples;
    } else if (gNeed <= m->limGain + 1.0e-4f && m->limGain < 1.0f) {
        /* Gleich hohe Folge-Halbwelle (innerhalb ~0,001 dB): Hold neu
         * aufziehen fuer flache Verstaerkung ohne Waveshaping; kleinere
         * Signale nach einer lauten Spitze erholen sich normal. */
        m->limHoldLeft = m->limHoldSamples;
    } else if (m->limHoldLeft > 0) {
        m->limHoldLeft--;
    } else {
        m->limGain += (1.0f - m->limGain) * m->limRelCoef;
        if (!isfinite(m->limGain) || m->limGain > 1.0f)
            m->limGain = 1.0f;
    }
    return m->limGain;
}

static float mix_post_limit_sample(PL_Mix* m, float pre, float gain)
{
    float x = pre * gain;

    /* NaN/Inf-Schutz: Zustand nie in einen unendlichen Zustand laufen lassen. */
    if (!isfinite(x)) {
        m->limGain     = 1.0f;
        m->limHoldLeft = 0;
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

float pl_mix_mix_ch(PL_Mix* m, int ch, float wet)
{
    float pre;
    float gain;

    if (m == NULL)
        return 0.0f;

    pre  = mix_pre_limit_ch(m, ch, wet);
    gain = mix_limiter_step(m, fabsf(pre));
    return mix_post_limit_sample(m, pre, gain);
}

void pl_mix_mix_frame(PL_Mix* m, const float* wetIn, float* outSample, int nCh)
{
    float pre[PL_MIX_MAX_CH];
    float maxAbs = 0.0f;
    float gain;
    int ch;

    if (m == NULL || wetIn == NULL || outSample == NULL || nCh <= 0)
        return;

    if (nCh > PL_MIX_MAX_CH)
        nCh = PL_MIX_MAX_CH;

    for (ch = 0; ch < nCh; ch++) {
        float a;
        pre[ch] = mix_pre_limit_ch(m, ch, wetIn[ch]);
        a = fabsf(pre[ch]);
        if (a > maxAbs)
            maxAbs = a;
    }

    gain = mix_limiter_step(m, maxAbs);

    for (ch = 0; ch < nCh; ch++)
        outSample[ch] = mix_post_limit_sample(m, pre[ch], gain);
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
        float wet[PL_MIX_MAX_CH];
        float out[PL_MIX_MAX_CH];

        /* Erst pushen (Dry-Ring/Tap), dann ticken, dann mischen. So ist auch
         * In-Place (dryMono == io[0]) korrekt: der Rohwert wird gelesen, bevor
         * der Ausgang geschrieben wird. */
        pl_mix_push(m, d);
        pl_mix_tick(m, gateOpen);

        for (ch = 0; ch < nCh; ch++)
            wet[ch] = (io[ch] != NULL) ? io[ch][i] : 0.0f;
        pl_mix_mix_frame(m, wet, out, nCh);
        for (ch = 0; ch < nCh; ch++) {
            if (io[ch] != NULL)
                io[ch][i] = out[ch];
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
        case PL_SRC_FIXED_STACK:    /* WP-99: audio-getrieben, kein Noten-Gate */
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
