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
#include "pl_latency.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

/* Crossfade-Laenge: 15 ms (Vorgabe ~10-20 ms). */
#define PL_SWAP_FADE_MS      ( 15.0f )

/* Historie-Puffer: muss die groesste moegliche Latenz + ein Frame fassen.
 * Maximale neue Latenz = 2*FRAME + 8192 (Priming-Bedarf). */
#define PL_SWAP_HIST_LEN     ( 2 * PL_POLY_FRAME_SIZE + 8192 )

struct PL_PolySwap {
    double sampleRate;
    int    nChannels;
    int    maxBlock;
    int    prepared;
    int    enabled;

    /* Konfigurations-Spiegel (Quelle fuer den Aufbau neuer Engines). */
    int    fftSize;         /* zuletzt gebaute/aktive FFT der aktiven Engine */
    int    osamp;
    int    targetFft;       /* gewuenschte/gemeldete FFT (Latenz sofort) */
    int    targetOsamp;
    int    maxVoices;
    int    mixMode;
    float  dryWet;
    float  spread;
    int    refMode;
    float  a4;
    int    fixedReferenceNote;
    float  glideMs;
    float  pitchOffsetSemis;
    float  carrierLevelDb;
    float  detF0;           /* vom Audio-Thread geschrieben, beim Build gelesen */
    int    detVoiced;

    /* Audio-Thread besitzt diese Zeiger. */
    PL_PolyEngine* active;
    PL_PolyEngine* fading;
    int    fadePos;
    int    fadeLen;
    int    fadeSamples;

    /* Message -> Audio: neue Instanz.  Audio -> Message: ausgemusterte Instanz. */
    _Atomic(PL_PolyEngine*) pending;
    _Atomic(PL_PolyEngine*) retired;
    _Atomic int fadingFlag;
    _Atomic int reqFft;         /* aufgeschobene Rekonfiguration (0 = keine) */
    _Atomic int reqOsamp;

    /* Noten-Spiegel (Audio schreibt, Message liest beim Neu-Trigger). */
    _Atomic int voiceNote[PL_MAX_VOICES];

    /* Puffer (nur Message-Thread allokiert). */
    float* scratchA[PL_MAX_CHANNELS];
    float* scratchB[PL_MAX_CHANNELS];
    float* hist[PL_MAX_CHANNELS];
    int    histPos;
    int    histCount;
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

/* Alle gespiegelten Parameter auf eine Engine anwenden. */
static void apply_params(PL_PolySwap* s, PL_PolyEngine* e)
{
    if (e == NULL)
        return;
    pl_poly_engine_set_max_voices(e, s->maxVoices);
    pl_poly_engine_set_mix_mode(e, s->mixMode);
    pl_poly_engine_set_dry_wet(e, s->dryWet);
    pl_poly_engine_set_spread(e, s->spread);
    pl_poly_engine_set_reference(e, s->refMode);
    pl_poly_engine_set_a4(e, s->a4);
    pl_poly_engine_set_fixed_reference_note(e, s->fixedReferenceNote);
    pl_poly_engine_set_glide_ms(e, s->glideMs);
    pl_poly_engine_set_pitch_offset_semitones(e, s->pitchOffsetSemis);
    pl_poly_engine_set_carrier_level_db(e, s->carrierLevelDb);
    pl_poly_engine_set_detected_f0(e, s->detF0, s->detVoiced);
}

/* Neue Engine vollstaendig bauen (Message-Thread, Allokation erlaubt).
 * Uebernimmt den Noten-Zustand durch Neu-Trigger in Stimmen-Reihenfolge, damit
 * die Zuordnung Note<->Stimme (und damit das Panning) erhalten bleibt. */
static PL_PolyEngine* build_engine(PL_PolySwap* s, int fft, int osamp)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    int v;

    if (e == NULL)
        return NULL;

    pl_poly_engine_set_fft_size(e, fft, osamp);
    pl_poly_engine_prepare(e, s->sampleRate, s->nChannels, s->maxBlock);
    apply_params(s, e);          /* vor dem Noten-Trigger (Faktoren korrekt) */

    for (v = 1; v < s->maxVoices && v < PL_MAX_VOICES; v++) {
        int note = atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed);
        if (note >= 0)
            pl_poly_engine_note_on(e, note, 100);
    }
    return e;
}

/* Letztes Eingangssample `back` Schritte vor "jetzt" (0 = juengstes). */
static float hist_get(const PL_PolySwap* s, int ch, int back)
{
    int idx;
    if (back < 0 || back >= s->histCount || s->hist[ch] == NULL)
        return 0.0f;
    idx = s->histPos - 1 - back;
    while (idx < 0)
        idx += PL_SWAP_HIST_LEN;
    return s->hist[ch][idx];
}

/* Roh-Eingang in den Historie-Ring schreiben (VOR einem In-Place-Write). */
static void hist_push(PL_PolySwap* s, const float* const* in, int nCh, int n)
{
    int i, ch;
    if (!s->enabled || s->hist[0] == NULL)
        return;
    for (i = 0; i < n; i++) {
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
            const float* src = (ch < nCh && in[ch] != NULL) ? in[ch]
                              : (in[0] != NULL ? in[0] : NULL);
            s->hist[ch][s->histPos] = (src != NULL) ? src[i] : 0.0f;
        }
        s->histPos++;
        if (s->histPos >= PL_SWAP_HIST_LEN)
            s->histPos = 0;
        if (s->histCount < PL_SWAP_HIST_LEN)
            s->histCount++;
    }
}

/* Neue Engine mit der juengsten Eingangs-Historie vorfuellen, damit ihre
 * Pipeline gefuellt ist und beim Fade keine Stille entsteht (kein Aussetzer).
 * Muss im Audio-Thread laufen (keine Allokation); nutzt die Scratch-Puffer. */
static void prime_engine(PL_PolySwap* s, PL_PolyEngine* e)
{
    int need = PL_POLY_FRAME_SIZE + s->targetFft + PL_POLY_FRAME_SIZE;
    int fed = 0;
    int ch;

    if (need > s->histCount)
        need = s->histCount;
    if (need <= 0)
        return;

    while (fed < need) {
        int n = need - fed;
        int k;
        const float* inPtr[PL_MAX_CHANNELS];
        float* outPtr[PL_MAX_CHANNELS];

        if (n > s->maxBlock)
            n = s->maxBlock;

        /* Chronologisch (aeltestes -> juengstes) in scratchB sammeln. */
        for (k = 0; k < n; k++) {
            int back = need - 1 - (fed + k);
            for (ch = 0; ch < s->nChannels; ch++)
                s->scratchB[ch][k] = hist_get(s, ch, back);
        }
        for (ch = 0; ch < s->nChannels; ch++) {
            inPtr[ch]  = s->scratchB[ch];
            outPtr[ch] = s->scratchA[ch];   /* Ausgabe verwerfen */
        }
        pl_poly_engine_process(e, inPtr, outPtr, s->nChannels, n);
        fed += n;
    }
}

/* ------------------------------------------------------------------------- */
/*                              Lifecycle                                   */
/* ------------------------------------------------------------------------- */

PL_PolySwap* pl_poly_swap_create(void)
{
    PL_PolySwap* s = (PL_PolySwap*)calloc(1, sizeof(PL_PolySwap));
    int v;

    if (s == NULL)
        return NULL;

    s->sampleRate    = 48000.0;
    s->nChannels     = 1;
    s->maxBlock      = PL_POLY_FRAME_SIZE;
    s->fftSize       = PL_POLY_FFT_SIZE;
    s->osamp         = PL_POLY_OSAMP;
    s->targetFft     = PL_POLY_FFT_SIZE;
    s->targetOsamp   = PL_POLY_OSAMP;
    s->maxVoices     = 4;
    s->mixMode       = PL_MIX_SUM_1_OVER_N;
    s->dryWet        = 1.0f;
    s->spread        = 0.35f;
    s->refMode       = PL_POLY_REF_FOLLOW_INPUT;
    s->a4            = 440.0f;
    s->fixedReferenceNote = 69;
    s->glideMs       = 80.0f;
    s->pitchOffsetSemis = 0.0f;
    s->carrierLevelDb   = 0.0f;
    s->detF0         = 0.0f;
    s->detVoiced     = 0;

    atomic_init(&s->pending, NULL);
    atomic_init(&s->retired, NULL);
    atomic_init(&s->fadingFlag, 0);
    atomic_init(&s->reqFft, 0);
    atomic_init(&s->reqOsamp, 0);
    for (v = 0; v < PL_MAX_VOICES; v++)
        atomic_init(&s->voiceNote[v], -1);

    return s;
}

void pl_poly_swap_destroy(PL_PolySwap** sp)
{
    PL_PolySwap* s;
    PL_PolyEngine* p;
    PL_PolyEngine* r;
    int ch;

    if (sp == NULL || *sp == NULL)
        return;
    s = *sp;

    if (s->active != NULL)
        pl_poly_engine_destroy(&s->active);
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    p = atomic_load(&s->pending);
    if (p != NULL)
        pl_poly_engine_destroy(&p);
    r = atomic_load(&s->retired);
    if (r != NULL)
        pl_poly_engine_destroy(&r);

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
    s->maxVoices  = (maxVoices < 1) ? 1
                  : (maxVoices > PL_MAX_VOICES) ? PL_MAX_VOICES : maxVoices;

    s->fadeSamples = (int)(PL_SWAP_FADE_MS * 0.001f * (float)s->sampleRate + 0.5f);
    if (s->fadeSamples < 1) s->fadeSamples = 1;

    /* Puffer (neu) allokieren. */
    for (ch = 0; ch < PL_MAX_CHANNELS; ch++) {
        free(s->scratchA[ch]);
        free(s->scratchB[ch]);
        free(s->hist[ch]);
        s->scratchA[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->scratchB[ch] = (float*)malloc((size_t)maxBlock * sizeof(float));
        s->hist[ch]     = (float*)calloc((size_t)PL_SWAP_HIST_LEN, sizeof(float));
    }
    s->histPos = 0;
    s->histCount = 0;

    /* Alte Instanzen sicher freigeben (prepare = voller Neustart). */
    if (s->active != NULL)
        pl_poly_engine_destroy(&s->active);
    if (s->fading != NULL)
        pl_poly_engine_destroy(&s->fading);
    {
        PL_PolyEngine* p = atomic_exchange(&s->pending, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
        p = atomic_exchange(&s->retired, NULL);
        if (p != NULL) pl_poly_engine_destroy(&p);
    }
    s->fading = NULL;
    s->fadePos = 0;
    atomic_store(&s->fadingFlag, 0);
    atomic_store(&s->reqFft, 0);
    atomic_store(&s->reqOsamp, 0);

    /* Noten-Spiegel leeren, BEVOR die Engine gebaut wird. */
    for (v = 0; v < PL_MAX_VOICES; v++)
        atomic_store(&s->voiceNote[v], -1);

    s->targetFft   = clamp_fft(fftSize);
    s->targetOsamp = clamp_osamp(osamp);
    s->fftSize     = s->targetFft;
    s->osamp       = s->targetOsamp;

    s->active = build_engine(s, s->fftSize, s->osamp);
    s->prepared = (s->active != NULL);
}

void pl_poly_swap_reset(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    if (s->active != NULL)
        pl_poly_engine_reset(s->active);
    if (s->fading != NULL)
        pl_poly_engine_reset(s->fading);
    s->fadePos = 0;
    s->histPos = 0;
    s->histCount = 0;
    if (s->hist[0] != NULL) {
        int ch;
        for (ch = 0; ch < PL_MAX_CHANNELS; ch++)
            memset(s->hist[ch], 0, (size_t)PL_SWAP_HIST_LEN * sizeof(float));
    }
}

void pl_poly_swap_set_enabled(PL_PolySwap* s, int enabled)
{
    int on = enabled ? 1 : 0;
    if (s == NULL)
        return;
    if (s->enabled == on)
        return;
    s->enabled = on;
    if (on && s->prepared
        && (s->fftSize != s->targetFft || s->osamp != s->targetOsamp)) {
        /* Beim Einschalten sofort auf die Ziel-Konfiguration bringen. */
        pl_poly_swap_reconfigure(s, s->targetFft, s->targetOsamp);
    }
}

/* ------------------------------------------------------------------------- */
/*                              Parameter                                    */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_set_max_voices(PL_PolySwap* s, int maxVoices)
{
    if (s == NULL) return;
    if (maxVoices < 1) maxVoices = 1;
    if (maxVoices > PL_MAX_VOICES) maxVoices = PL_MAX_VOICES;
    s->maxVoices = maxVoices;
    if (s->active != NULL) pl_poly_engine_set_max_voices(s->active, maxVoices);
}

void pl_poly_swap_set_mix_mode(PL_PolySwap* s, int mode)
{
    if (s == NULL) return;
    s->mixMode = mode;
    if (s->active != NULL) pl_poly_engine_set_mix_mode(s->active, mode);
}

void pl_poly_swap_set_dry_wet(PL_PolySwap* s, float wet01)
{
    if (s == NULL) return;
    s->dryWet = wet01;
    if (s->active != NULL) pl_poly_engine_set_dry_wet(s->active, wet01);
}

void pl_poly_swap_set_spread(PL_PolySwap* s, float spread01)
{
    if (s == NULL) return;
    s->spread = spread01;
    if (s->active != NULL) pl_poly_engine_set_spread(s->active, spread01);
}

void pl_poly_swap_set_reference(PL_PolySwap* s, int refMode)
{
    if (s == NULL) return;
    s->refMode = refMode;
    if (s->active != NULL) pl_poly_engine_set_reference(s->active, refMode);
}

void pl_poly_swap_set_a4(PL_PolySwap* s, float a4Hz)
{
    if (s == NULL) return;
    s->a4 = a4Hz;
    if (s->active != NULL) pl_poly_engine_set_a4(s->active, a4Hz);
}

void pl_poly_swap_set_fixed_reference_note(PL_PolySwap* s, int note)
{
    PL_PolyEngine* pend;
    if (s == NULL) return;
    if (note < 0)   note = 0;
    if (note > 127) note = 127;
    s->fixedReferenceNote = note;
    if (s->active != NULL)
        pl_poly_engine_set_fixed_reference_note(s->active, note);
    pend = atomic_load_explicit(&s->pending, memory_order_relaxed);
    if (pend != NULL)
        pl_poly_engine_set_fixed_reference_note(pend, note);
}

void pl_poly_swap_set_detected_f0(PL_PolySwap* s, float f0, int voiced)
{
    PL_PolyEngine* pend;
    if (s == NULL) return;
    s->detF0 = f0;
    s->detVoiced = voiced ? 1 : 0;
    if (s->active != NULL)
        pl_poly_engine_set_detected_f0(s->active, f0, s->detVoiced);
    /* Wartende Instanz mitziehen (fuer einen knapp folgenden Tausch). */
    pend = atomic_load_explicit(&s->pending, memory_order_relaxed);
    if (pend != NULL)
        pl_poly_engine_set_detected_f0(pend, f0, s->detVoiced);
}

void pl_poly_swap_set_glide_ms(PL_PolySwap* s, float ms)
{
    if (s == NULL) return;
    s->glideMs = ms;
    if (s->active != NULL) pl_poly_engine_set_glide_ms(s->active, ms);
}

void pl_poly_swap_set_pitch_offset_semitones(PL_PolySwap* s, float semitones)
{
    if (s == NULL) return;
    s->pitchOffsetSemis = semitones;
    if (s->active != NULL)
        pl_poly_engine_set_pitch_offset_semitones(s->active, semitones);
}

void pl_poly_swap_set_carrier_level_db(PL_PolySwap* s, float db)
{
    if (s == NULL) return;
    s->carrierLevelDb = db;
    if (s->active != NULL) pl_poly_engine_set_carrier_level_db(s->active, db);
}

/* ------------------------------------------------------------------------- */
/*                              Note-Events                                  */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_note_on(PL_PolySwap* s, int note, int velocity)
{
    int v;
    if (s == NULL)
        return;
    v = (s->active != NULL)
        ? pl_poly_engine_note_on(s->active, note, velocity) : -1;
    if (v >= 0 && v < PL_MAX_VOICES)
        atomic_store_explicit(&s->voiceNote[v], note, memory_order_relaxed);
}

void pl_poly_swap_note_off(PL_PolySwap* s, int note)
{
    int v;
    if (s == NULL)
        return;
    if (s->active != NULL)
        pl_poly_engine_note_off(s->active, note);
    for (v = 0; v < PL_MAX_VOICES; v++) {
        if (atomic_load_explicit(&s->voiceNote[v], memory_order_relaxed) == note)
            atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
    }
}

void pl_poly_swap_all_notes_off(PL_PolySwap* s)
{
    int v;
    if (s == NULL)
        return;
    if (s->active != NULL)
        pl_poly_engine_all_notes_off(s->active);
    for (v = 0; v < PL_MAX_VOICES; v++)
        atomic_store_explicit(&s->voiceNote[v], -1, memory_order_relaxed);
}

void pl_poly_swap_snap_factors(PL_PolySwap* s)
{
    if (s == NULL)
        return;
    if (s->active != NULL)
        pl_poly_engine_snap_factors(s->active);
}

/* ------------------------------------------------------------------------- */
/*                              Latenz / Swap                                */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_get_latency(const PL_PolySwap* s)
{
    int fft = (s != NULL && s->targetFft > 0) ? s->targetFft : PL_POLY_FFT_SIZE;
    return pl_latency_samples(fft);
}

int pl_poly_swap_active_fft(const PL_PolySwap* s)
{
    return (s != NULL) ? s->fftSize : 0;
}

int pl_poly_swap_is_fading(const PL_PolySwap* s)
{
    return (s != NULL) ? atomic_load(&((PL_PolySwap*)s)->fadingFlag) : 0;
}

void pl_poly_swap_reconfigure(PL_PolySwap* s, int fftSize, int osamp)
{
    fftSize = clamp_fft(fftSize);
    osamp   = clamp_osamp(osamp);
    if (s == NULL)
        return;

    /* Latenz sofort auf die Ziel-Konfiguration melden. */
    s->targetFft   = fftSize;
    s->targetOsamp = osamp;

    if (!s->prepared || !s->enabled)
        return;
    if (fftSize == s->fftSize && osamp == s->osamp)
        return;

    if (atomic_load(&s->fadingFlag)
        || atomic_load_explicit(&s->pending, memory_order_relaxed) != NULL
        || atomic_load_explicit(&s->retired, memory_order_relaxed) != NULL) {
        /* Fade/Retire/Anfrage laeuft -> aufschieben. */
        atomic_store(&s->reqFft, fftSize);
        atomic_store(&s->reqOsamp, osamp);
        return;
    }

    {
        PL_PolyEngine* ne = build_engine(s, fftSize, osamp);
        if (ne != NULL) {
            s->fftSize = fftSize;
            s->osamp   = osamp;
            atomic_store_explicit(&s->pending, ne, memory_order_release);
        }
    }
}

void pl_poly_swap_collect_garbage(PL_PolySwap* s)
{
    PL_PolyEngine* r;

    if (s == NULL)
        return;

    /* Ausgemusterte Instanz freigeben (nur hier, NIE im Audio-Thread). */
    r = atomic_exchange_explicit(&s->retired, NULL, memory_order_acquire);
    if (r != NULL)
        pl_poly_engine_destroy(&r);

    /* Aufgeschobene Rekonfiguration ausfuehren, sobald alles frei ist. */
    if (s->prepared && s->enabled
        && !atomic_load(&s->fadingFlag)
        && atomic_load_explicit(&s->pending, memory_order_relaxed) == NULL
        && atomic_load_explicit(&s->retired, memory_order_relaxed) == NULL) {
        int rf = atomic_load(&s->reqFft);
        int ro = atomic_load(&s->reqOsamp);
        if (rf > 0) {
            atomic_store(&s->reqFft, 0);
            if (rf != s->fftSize || ro != s->osamp) {
                PL_PolyEngine* ne = build_engine(s, rf, ro);
                if (ne != NULL) {
                    s->fftSize = rf;
                    s->osamp   = ro;
                    atomic_store_explicit(&s->pending, ne, memory_order_release);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/*                              Verarbeitung                                 */
/* ------------------------------------------------------------------------- */

void pl_poly_swap_process(PL_PolySwap* s, const float* const* in,
                          float* const* out, int nCh, int nSamples)
{
    int pos, ch;

    if (s == NULL || !s->prepared || s->active == NULL || nSamples <= 0)
        return;

    if (nCh < 1) nCh = 1;
    if (nCh > PL_MAX_CHANNELS) nCh = PL_MAX_CHANNELS;

    /* (1) Neue Engine uebernehmen, wenn kein Fade laeuft. */
    if (s->fading == NULL) {
        PL_PolyEngine* pend = atomic_load_explicit(&s->pending, memory_order_acquire);
        if (pend != NULL) {
            atomic_store_explicit(&s->pending, NULL, memory_order_relaxed);
            /* Pipeline vorfuellen -> kein Aussetzer beim Ueberblenden. */
            prime_engine(s, pend);
            s->fading  = s->active;
            s->fadeLen = s->fadeSamples;
            s->fadePos = 0;
            atomic_store_explicit(&s->fadingFlag, 1, memory_order_release);
            s->active  = pend;
        }
    }

    /* (2) Roh-Eingang in die Historie (VOR einem In-Place-Write). */
    hist_push(s, in, nCh, nSamples);

    /* (3) Verarbeitung. */
    if (s->fading == NULL) {
        pl_poly_engine_process(s->active, in, out, nCh, nSamples);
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
        pl_poly_engine_process(s->active, inSeg, aOut, nCh, n);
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
            /* Fade fertig: alte Engine ausmustern (Freigabe im Message-Thread). */
            atomic_store_explicit(&s->retired, s->fading, memory_order_release);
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
                pl_poly_engine_process(s->active, remIn, remOut, nCh, nSamples - pos);
            }
            return;
        }
    }
}

/* ------------------------------------------------------------------------- */
/*                              Diagnose                                     */
/* ------------------------------------------------------------------------- */

int pl_poly_swap_active_voices(const PL_PolySwap* s)
{
    return (s != NULL && s->active != NULL)
        ? pl_poly_engine_active_voices(s->active) : 0;
}

int pl_poly_swap_voice_note(const PL_PolySwap* s, int v)
{
    return (s != NULL && s->active != NULL)
        ? pl_poly_engine_voice_note(s->active, v) : -1;
}

int pl_poly_swap_voice_state(const PL_PolySwap* s, int v)
{
    return (s != NULL && s->active != NULL)
        ? pl_poly_engine_voice_state(s->active, v) : PL_VOICE_IDLE;
}

float pl_poly_swap_last_wet_rms(const PL_PolySwap* s)
{
    return (s != NULL && s->active != NULL)
        ? pl_poly_engine_last_wet_rms(s->active) : 0.0f;
}
