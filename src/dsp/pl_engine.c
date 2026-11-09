/*
 * PitchLab - Gemeinsamer Engine-Vertrag (WP-42) - Implementierung.
 *
 * Die drei Adapter sind REINE WEITERLEITER auf die bestehenden Modul-APIs.
 * Es wird hier NICHTS berechnet, geglaettet, umsortiert oder zusaetzlich
 * gepuffert. Genau dadurch bleibt das Audio-Verhalten bit-identisch zu den
 * direkten Modulaufrufen (Nachweis: tests/engine_test.c, E2).
 *
 * Reines C11, keine Allokation im process()-Pfad (nur die Konstruktoren
 * allokieren den kleinen Adapter). Kein Host-/JUCE-/DPF-Include.
 */

#include "pl_engine.h"

#include "pitch_shifter_codec.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_latency.h"

#include <stdlib.h>

struct PL_Engine {
    void*               self;   /* Fremdzeiger auf das umschlossene Modul     */
    const PL_EngineOps* ops;
    PL_EngineCaps       caps;
    float               factor; /* zuletzt via set_factor gesetzt (Diagnose)  */
};

/* ------------------------------------------------------------------------- */
/*                           Generisch / Zugriff                             */
/* ------------------------------------------------------------------------- */

PL_Engine* pl_engine_create(const PL_EngineOps* ops, void* self,
                            PL_EngineCaps caps)
{
    PL_Engine* e;
    if (ops == NULL)
        return NULL;
    e = (PL_Engine*)calloc(1, sizeof(*e));
    if (e == NULL)
        return NULL;
    e->self   = self;
    e->ops    = ops;
    e->caps   = caps;
    e->factor = 1.0f;
    return e;
}

static int engine_valid(const PL_Engine* e)
{
    return (e != NULL && e->ops != NULL);
}

const PL_EngineCaps* pl_engine_caps(const PL_Engine* e)
{
    return engine_valid(e) ? &e->caps : NULL;
}

void pl_engine_prepare(PL_Engine* e, double sampleRate, int maxBlock,
                       int nIn, int nOut)
{
    if (engine_valid(e) && e->ops->prepare != NULL)
        e->ops->prepare(e->self, sampleRate, maxBlock, nIn, nOut);
}

void pl_engine_process(PL_Engine* e, const PL_EngineBlock* block)
{
    if (engine_valid(e) && e->ops->process != NULL && block != NULL)
        e->ops->process(e->self, block);
}

void pl_engine_set_factor(PL_Engine* e, float factor)
{
    if (!engine_valid(e))
        return;
    e->factor = factor;
    if (e->ops->set_factor != NULL)
        e->ops->set_factor(e->self, factor);
}

void pl_engine_reset(PL_Engine* e)
{
    if (engine_valid(e) && e->ops->reset != NULL)
        e->ops->reset(e->self);
}

void pl_engine_set_envelope(PL_Engine* e, int mode, float strength)
{
    if (engine_valid(e) && e->ops->set_envelope != NULL)
        e->ops->set_envelope(e->self, mode, strength);
}

int pl_engine_latency(const PL_Engine* e)
{
    if (!engine_valid(e) || e->ops->latency == NULL)
        return 0;
    return e->ops->latency(e->self);
}

float pl_engine_factor(const PL_Engine* e)
{
    return engine_valid(e) ? e->factor : 1.0f;
}

void pl_engine_destroy(PL_Engine* e)
{
    if (e == NULL)
        return;
    if (e->ops != NULL && e->ops->destroy != NULL)
        e->ops->destroy(e->self);   /* Adapter-Aufraeumen, NICHT das Modul */
    free(e);
}

/* ------------------------------------------------------------------------- */
/*                          Adapter: Mono-Codec                              */
/* ------------------------------------------------------------------------- */

/* Der Codec wird vom Eigentuemer (Kern) via pitch_shifter_init/initCodec
 * vorbereitet; der Adapter ist nur eine nicht-besitzende View. */
static void codec_prepare(void* self, double sampleRate, int maxBlock,
                          int nIn, int nOut)
{
    (void)self; (void)sampleRate; (void)maxBlock; (void)nIn; (void)nOut;
}

static void codec_process(void* self, const PL_EngineBlock* b)
{
    pitch_shifter_process(self, b->in, b->out, b->nIn, b->nOut, b->nSamples);
}

static void codec_set_factor(void* self, float factor)
{
    pitch_shifter_setPitchShiftFactor(self, factor);
}

/* Der Codec-Vertrag kennt kein Reset; Re-Init laeuft ueber
 * refreshParams/initCodec im Eigentuemer. Bewusst No-Op (keine Logik). */
static void codec_reset(void* self)
{
    (void)self;
}

static void codec_set_envelope(void* self, int mode, float strength)
{
    (void)self; (void)mode; (void)strength;
}

static int codec_latency(const void* self)
{
    void* h = (void*)self;
    const int activeFft = pitch_shifter_getActiveFFTSize(h);
    return (activeFft > 0)
        ? pl_latency_samples(activeFft)
        : pitch_shifter_getProcessingDelay(h);
}

static void codec_destroy(void* self)
{
    (void)self;   /* Modul gehoert dem Eigentuemer */
}

static const PL_EngineOps codec_ops = {
    codec_prepare,
    codec_process,
    codec_set_factor,
    codec_reset,
    codec_set_envelope,
    codec_latency,
    codec_destroy
};

PL_Engine* pl_engine_from_codec(void* codec)
{
    /* Faehigkeiten: keine Noten, kein Priming, KEINE interne Mischung
     * (die Mono-Dry/Wet-Mischung macht der Kern ueber pl_mix). */
    PL_EngineCaps caps;
    caps.supports_notes   = 0;
    caps.needs_priming    = 0;
    caps.has_internal_mix = 0;
    return pl_engine_create(&codec_ops, codec, caps);
}

/* ------------------------------------------------------------------------- */
/*                          Adapter: Poly-Engine                             */
/* ------------------------------------------------------------------------- */

/* Wendet die Noten-Events in Reihenfolge an. Es wird bewusst NICHT
 * sample-genau segmentiert (das bleibt Kern-Aufgabe); der Adapter bildet die
 * einfache, blockweise Semantik ab (Events gelten ab Blockbeginn). */
static void poly_apply_events(PL_PolyEngine* eng, const PL_EngineBlock* b)
{
    int i;
    if (eng == NULL || b->events == NULL)
        return;
    for (i = 0; i < b->nEvents; ++i) {
        const PL_MidiInEvent* ev = &b->events[i];
        switch (ev->type) {
        case PL_MIDIIN_NOTE_ON:
            pl_poly_engine_note_on(eng, ev->note, ev->velocity);
            break;
        case PL_MIDIIN_NOTE_OFF:
            pl_poly_engine_note_off(eng, ev->note);
            break;
        case PL_MIDIIN_ALL_NOTES_OFF:
            pl_poly_engine_all_notes_off(eng);
            break;
        default:
            break;   /* Bend/Sustain gehoeren nicht zum Poly-Engine-Vertrag */
        }
    }
}

static void poly_prepare(void* self, double sampleRate, int maxBlock,
                         int nIn, int nOut)
{
    (void)nOut;
    pl_poly_engine_prepare((PL_PolyEngine*)self, sampleRate, nIn, maxBlock);
}

static void poly_process(void* self, const PL_EngineBlock* b)
{
    PL_PolyEngine* eng = (PL_PolyEngine*)self;
    poly_apply_events(eng, b);
    pl_poly_engine_process(eng, b->in, b->out, b->nIn, b->nSamples);
}

/* Notenbasiert: der Faktor kommt aus den Noten, nicht aus einem Zielwert.
 * Bewusst No-Op (keine Zusatzlogik im Adapter). */
static void poly_set_factor(void* self, float factor)
{
    (void)self; (void)factor;
}

static void poly_reset(void* self)
{
    pl_poly_engine_reset((PL_PolyEngine*)self);
}

static void poly_set_envelope(void* self, int mode, float strength)
{
    (void)self; (void)mode; (void)strength;
}

static int poly_latency(const void* self)
{
    return pl_poly_engine_get_latency((const PL_PolyEngine*)self);
}

static void poly_destroy(void* self)
{
    (void)self;   /* Modul gehoert dem Eigentuemer */
}

static const PL_EngineOps poly_ops = {
    poly_prepare,
    poly_process,
    poly_set_factor,
    poly_reset,
    poly_set_envelope,
    poly_latency,
    poly_destroy
};

PL_Engine* pl_engine_from_poly(struct PL_PolyEngine* poly)
{
    /* Faehigkeiten: Noten ja, Priming macht der Swap (nicht die Engine),
     * eigene Dry/Wet-Mischung (PL_Mix in der Engine). */
    PL_EngineCaps caps;
    caps.supports_notes   = 1;
    caps.needs_priming    = 0;
    caps.has_internal_mix = 1;
    return pl_engine_create(&poly_ops, poly, caps);
}

/* ------------------------------------------------------------------------- */
/*                          Adapter: Swap-Layer                              */
/* ------------------------------------------------------------------------- */

static void swap_apply_events(PL_PolySwap* s, const PL_EngineBlock* b)
{
    int i;
    if (s == NULL || b->events == NULL)
        return;
    for (i = 0; i < b->nEvents; ++i) {
        const PL_MidiInEvent* ev = &b->events[i];
        switch (ev->type) {
        case PL_MIDIIN_NOTE_ON:
            pl_poly_swap_note_on(s, ev->note, ev->velocity);
            break;
        case PL_MIDIIN_NOTE_OFF:
            pl_poly_swap_note_off(s, ev->note);
            break;
        case PL_MIDIIN_ALL_NOTES_OFF:
            pl_poly_swap_all_notes_off(s);
            break;
        default:
            break;
        }
    }
}

/* Der Swap wird vom Eigentuemer via pl_poly_swap_prepare (fft/osamp/voices)
 * vorbereitet; die (sr,maxBlock,nIn,nOut)-Signatur bildet das nicht ab. */
static void swap_prepare(void* self, double sampleRate, int maxBlock,
                         int nIn, int nOut)
{
    (void)self; (void)sampleRate; (void)maxBlock; (void)nIn; (void)nOut;
}

static void swap_process(void* self, const PL_EngineBlock* b)
{
    PL_PolySwap* s = (PL_PolySwap*)self;
    swap_apply_events(s, b);
    pl_poly_swap_process(s, b->in, b->out, b->nIn, b->nSamples);
}

/* Notenbasiert (wie Poly); Faktor kommt aus den Noten. No-Op, keine Logik. */
static void swap_set_factor(void* self, float factor)
{
    (void)self; (void)factor;
}

static void swap_reset(void* self)
{
    pl_poly_swap_reset((PL_PolySwap*)self);
}

static void swap_set_envelope(void* self, int mode, float strength)
{
    (void)self; (void)mode; (void)strength;
}

static int swap_latency(const void* self)
{
    return pl_poly_swap_get_latency((const PL_PolySwap*)self);
}

static void swap_destroy(void* self)
{
    (void)self;   /* Modul gehoert dem Eigentuemer */
}

static const PL_EngineOps swap_ops = {
    swap_prepare,
    swap_process,
    swap_set_factor,
    swap_reset,
    swap_set_envelope,
    swap_latency,
    swap_destroy
};

PL_Engine* pl_engine_from_swap(struct PL_PolySwap* swap)
{
    /* Faehigkeiten: Noten ja, Priming macht der Swap intern, eigene
     * Mischung (PL_Mix in der umschlossenen Poly-Engine). */
    PL_EngineCaps caps;
    caps.supports_notes   = 1;
    caps.needs_priming    = 1;
    caps.has_internal_mix = 1;
    return pl_engine_create(&swap_ops, swap, caps);
}
