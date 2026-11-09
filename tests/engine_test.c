/*
 * PitchLab - Engine-Vertrag (WP-42) - Tests E1..E5
 *
 * Headless, ohne JUCE/SAF. Prueft den gemeinsamen Vertrag PL_Engine und die
 * drei Adapter (Codec/Poly/Swap):
 *
 *   E1 Vertrag       : jeder Adapter meldet korrekte Faehigkeiten und Latenz
 *                      (Latenz gegen die Modul-Getter geprueft).
 *   E2 Gleichheit    : dieselbe deterministische Szene einmal direkt ueber das
 *                      Modul, einmal ueber den Adapter -> bit-identisch
 *                      (FNV-Hash + memcmp), fuer Codec, Poly und Swap.
 *   E3 Attrappe      : eine reine Durchreich-Engine laeuft ausschliesslich ueber
 *                      den Vertrag -> Kern-Aufruf funktioniert ohne Sonderfall.
 *                      Zeigt, dass der Vertrag nicht undicht ist.
 *   E4 Latenz        : pl_engine_latency() == pl_latency_samples(aktive FFT)
 *                      fuer Codec und Poly.
 *   E5 RT            : Adapter-Aufrufe unter RT-Guard ohne Allokation.
 *
 * Reines C11.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include "pl_engine.h"
#include "pitch_shifter_codec.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define SR       ( 48000 )
#define BLOCK    ( 64 )
#define BLKMAX   ( 256 )
#define PI_      ( 3.14159265358979323846 )

static int g_fail = 0;
static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static unsigned long long fnv_step(unsigned long long h, float v)
{
    uint32_t bits;
    memcpy(&bits, &v, sizeof(bits));
    h ^= (unsigned long long)bits;
    h *= 1099511628211ULL;
    return h;
}

static float gen_sample(long t)
{
    return 0.30f * (float)sin(2.0 * PI_ * 220.0 * (double)t / (double)SR)
         + 0.05f * (float)sin(2.0 * PI_ * 1234.0 * (double)t / (double)SR);
}

/* ------------------------------------------------------------------ */
/*                        Adapter-Bau-Helfer                          */
/* ------------------------------------------------------------------ */

static void* make_codec(int fftOption)
{
    void* h = NULL;
    pitch_shifter_create(&h);
    pitch_shifter_init(h, SR);
    pitch_shifter_setFFTSizeOption(h, (PITCH_SHIFTER_FFTSIZE_OPTIONS)fftOption);
    pitch_shifter_setNumChannels(h, 1);
    pitch_shifter_refreshParams(h);
    pitch_shifter_initCodec(h);
    return h;
}

static PL_PolyEngine* make_poly(int fftSize, int osamp)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    pl_poly_engine_set_fft_size(eng, fftSize, osamp);
    pl_poly_engine_prepare(eng, (double)SR, 1, BLOCK);
    return eng;
}

static PL_PolySwap* make_swap(int fftSize, int osamp, int maxVoices)
{
    PL_PolySwap* s = pl_poly_swap_create();
    pl_poly_swap_prepare(s, (double)SR, 1, BLOCK, fftSize, osamp, maxVoices);
    return s;
}

/* ------------------------------------------------------------------ */
/*                    E2: deterministische Szenen                     */
/* ------------------------------------------------------------------ */

/* Codec-Szene. useAdapter=0 -> direkter Modulaufruf, 1 -> ueber den Adapter. */
static unsigned long long scene_codec(void* hPS, PL_Engine* e, int useAdapter,
                                      int nBlocks)
{
    unsigned long long h = 1469598103934665603ULL;
    float inb[BLKMAX], outb[BLKMAX];
    const float* pin[1];
    float* pout[1];
    int blk, i;
    long t = 0;

    pin[0]  = inb;
    pout[0] = outb;

    for (blk = 0; blk < nBlocks; ++blk) {
        const float f = ((blk / 32) % 2) ? 1.5f : 0.75f;   /* Faktor-Schedule */
        for (i = 0; i < BLOCK; ++i)
            inb[i] = gen_sample(t + i);

        if (useAdapter) {
            PL_EngineBlock b;
            b.in       = (const float* const*)pin;
            b.out      = pout;
            b.nIn      = 1;
            b.nOut     = 1;
            b.nSamples = BLOCK;
            b.events   = NULL;
            b.nEvents  = 0;
            b.factor   = f;
            b.gateOpen = 0;
            pl_engine_set_factor(e, f);
            pl_engine_process(e, &b);
        } else {
            pitch_shifter_setPitchShiftFactor(hPS, f);
            pitch_shifter_process(hPS, (const float* const*)pin, pout,
                                  1, 1, BLOCK);
        }

        for (i = 0; i < BLOCK; ++i)
            h = fnv_step(h, outb[i]);
        t += BLOCK;
    }
    return h;
}

/* Poly-Szene (Events an Blockgrenzen; direkter Aufruf vs. Adapter-Block). */
static unsigned long long scene_poly(PL_PolyEngine* eng, PL_Engine* e,
                                     int useAdapter, int nBlocks)
{
    unsigned long long h = 1469598103934665603ULL;
    float inb[BLKMAX], outb[BLKMAX];
    const float* pin[1];
    float* pout[1];
    int blk, i;
    long t = 0;

    pin[0]  = inb;
    pout[0] = outb;

    for (blk = 0; blk < nBlocks; ++blk) {
        const int on1   = (blk == 2);
        const int on2   = (blk == 40);
        const int off1  = (blk == 90);
        const int off2  = (blk == 120);
        for (i = 0; i < BLOCK; ++i)
            inb[i] = gen_sample(t + i);

        if (useAdapter) {
            PL_MidiInEvent ev[4];
            int ne = 0;
            PL_EngineBlock b;
            if (on1) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_ON; ev[ne].channel = 1;
                ev[ne].note = 60; ev[ne].velocity = 100; ne++;
            }
            if (on2) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_ON; ev[ne].channel = 1;
                ev[ne].note = 64; ev[ne].velocity = 100; ne++;
            }
            if (off1) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_OFF; ev[ne].channel = 1;
                ev[ne].note = 60; ne++;
            }
            if (off2) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_OFF; ev[ne].channel = 1;
                ev[ne].note = 64; ne++;
            }
            b.in       = (const float* const*)pin;
            b.out      = pout;
            b.nIn      = 1;
            b.nOut     = 1;
            b.nSamples = BLOCK;
            b.events   = (ne > 0) ? ev : NULL;
            b.nEvents  = ne;
            b.factor   = 1.0f;
            b.gateOpen = 0;
            pl_engine_process(e, &b);
        } else {
            if (on1)  pl_poly_engine_note_on(eng, 60, 100);
            if (on2)  pl_poly_engine_note_on(eng, 64, 100);
            if (off1) pl_poly_engine_note_off(eng, 60);
            if (off2) pl_poly_engine_note_off(eng, 64);
            pl_poly_engine_process(eng, (const float* const*)pin, pout, 1, BLOCK);
        }

        for (i = 0; i < BLOCK; ++i)
            h = fnv_step(h, outb[i]);
        t += BLOCK;
    }
    return h;
}

/* Swap-Szene (analog Poly, aber ueber den Swap-Layer). */
static unsigned long long scene_swap(PL_PolySwap* s, PL_Engine* e,
                                     int useAdapter, int nBlocks)
{
    unsigned long long h = 1469598103934665603ULL;
    float inb[BLKMAX], outb[BLKMAX];
    const float* pin[1];
    float* pout[1];
    int blk, i;
    long t = 0;

    pin[0]  = inb;
    pout[0] = outb;

    for (blk = 0; blk < nBlocks; ++blk) {
        const int on1  = (blk == 2);
        const int on2  = (blk == 40);
        const int off1 = (blk == 90);
        const int off2 = (blk == 120);
        for (i = 0; i < BLOCK; ++i)
            inb[i] = gen_sample(t + i);

        if (useAdapter) {
            PL_MidiInEvent ev[4];
            int ne = 0;
            PL_EngineBlock b;
            if (on1) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_ON; ev[ne].channel = 1;
                ev[ne].note = 60; ev[ne].velocity = 100; ne++;
            }
            if (on2) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_ON; ev[ne].channel = 1;
                ev[ne].note = 64; ev[ne].velocity = 100; ne++;
            }
            if (off1) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_OFF; ev[ne].channel = 1;
                ev[ne].note = 60; ne++;
            }
            if (off2) {
                memset(&ev[ne], 0, sizeof(ev[ne]));
                ev[ne].type = PL_MIDIIN_NOTE_OFF; ev[ne].channel = 1;
                ev[ne].note = 64; ne++;
            }
            b.in       = (const float* const*)pin;
            b.out      = pout;
            b.nIn      = 1;
            b.nOut     = 1;
            b.nSamples = BLOCK;
            b.events   = (ne > 0) ? ev : NULL;
            b.nEvents  = ne;
            b.factor   = 1.0f;
            b.gateOpen = 0;
            pl_engine_process(e, &b);
        } else {
            if (on1)  pl_poly_swap_note_on(s, 60, 100);
            if (on2)  pl_poly_swap_note_on(s, 64, 100);
            if (off1) pl_poly_swap_note_off(s, 60);
            if (off2) pl_poly_swap_note_off(s, 64);
            pl_poly_swap_process(s, (const float* const*)pin, pout, 1, BLOCK);
        }

        for (i = 0; i < BLOCK; ++i)
            h = fnv_step(h, outb[i]);
        t += BLOCK;
    }
    return h;
}

/* ------------------------------------------------------------------ */
/*                     E3: reine Durchreich-Attrappe                  */
/* ------------------------------------------------------------------ */

typedef struct {
    int prepared;
    int processed;
    int resets;
    int envelopes;
} PassThrough;

static void pt_prepare(void* self, double sr, int maxBlock, int nIn, int nOut)
{
    PassThrough* p = (PassThrough*)self;
    (void)sr; (void)maxBlock; (void)nIn; (void)nOut;
    p->prepared = 1;
}

static void pt_process(void* self, const PL_EngineBlock* b)
{
    PassThrough* p = (PassThrough*)self;
    int ch, i;
    p->processed++;
    for (ch = 0; ch < b->nOut; ++ch) {
        for (i = 0; i < b->nSamples; ++i) {
            b->out[ch][i] = (ch < b->nIn && b->in[ch] != NULL)
                            ? b->in[ch][i] : 0.0f;
        }
    }
}

static void pt_set_factor(void* self, float f) { (void)self; (void)f; }
static void pt_reset(void* self) { ((PassThrough*)self)->resets++; }
static void pt_set_envelope(void* self, int m, float s)
{
    (void)m; (void)s; ((PassThrough*)self)->envelopes++;
}
static int  pt_latency(const void* self) { (void)self; return 1234; }
static void pt_destroy(void* self) { (void)self; }

static const PL_EngineOps pt_ops = {
    pt_prepare, pt_process, pt_set_factor, pt_reset,
    pt_set_envelope, pt_latency, pt_destroy
};

static void test_e3_attrappe(void)
{
    PassThrough pt;
    PL_EngineCaps caps;
    PL_Engine* e;
    float inA[8], inB[8], outA[8], outB[8];
    const float* pin[2];
    float* pout[2];
    PL_EngineBlock b;
    int i, ok = 1;

    memset(&pt, 0, sizeof(pt));
    caps.supports_notes = 0; caps.needs_priming = 0; caps.has_internal_mix = 1;
    e = pl_engine_create(&pt_ops, &pt, caps);
    check(e != NULL, "E3 Attrappe erzeugt", NULL);
    if (e == NULL)
        return;

    pl_engine_prepare(e, (double)SR, 8, 2, 2);
    check(pt.prepared == 1, "E3 prepare ueber Vertrag", NULL);

    for (i = 0; i < 8; ++i) { inA[i] = (float)i * 0.1f; inB[i] = 0.5f - (float)i * 0.05f; }
    pin[0]  = inA; pin[1]  = inB;
    pout[0] = outA; pout[1] = outB;
    b.in = pin; b.out = pout; b.nIn = 2; b.nOut = 2; b.nSamples = 8;
    b.events = NULL; b.nEvents = 0; b.factor = 1.0f; b.gateOpen = 1;
    pl_engine_process(e, &b);
    for (i = 0; i < 8; ++i)
        if (outA[i] != inA[i] || outB[i] != inB[i])
            ok = 0;
    check(pt.processed == 1 && ok, "E3 process reicht 1:1 durch", NULL);

    check(pl_engine_latency(e) == 1234, "E3 latency ueber Vertrag", NULL);
    check(pl_engine_caps(e) != NULL
          && pl_engine_caps(e)->has_internal_mix == 1,
          "E3 caps ueber Vertrag", NULL);

    pl_engine_set_factor(e, 1.25f);
    pl_engine_reset(e);
    pl_engine_set_envelope(e, 1, 0.5f);
    check(pt.resets == 1 && pt.envelopes == 1,
          "E3 reset/envelope ueber Vertrag", NULL);

    pl_engine_destroy(e);
}

/* ------------------------------------------------------------------ */
/*                              main                                 */
/* ------------------------------------------------------------------ */

int main(void)
{
    /* ---- Codec: Bau + E1/E2/E4 ---- */
    void* hD = make_codec(PITCH_SHIFTER_FFTSIZE_2048);
    void* hA = make_codec(PITCH_SHIFTER_FFTSIZE_2048);
    PL_Engine* eD = pl_engine_from_codec(hD);
    PL_Engine* eA = pl_engine_from_codec(hA);
    int   codecActiveFft = pitch_shifter_getActiveFFTSize(hD);
    int   codecLat = (codecActiveFft > 0)
                     ? pl_latency_samples(codecActiveFft)
                     : pitch_shifter_getProcessingDelay(hD);
    {
        const PL_EngineCaps* c = pl_engine_caps(eA);
        check(c != NULL && c->supports_notes == 0 && c->needs_priming == 0
              && c->has_internal_mix == 0,
              "E1 Codec-Caps 0/0/0", NULL);
    }
    check(pl_engine_latency(eA) == codecLat,
          "E1 Codec-Latenz == Modul-Getter", NULL);
    check(codecActiveFft > 0 && pl_engine_latency(eA) == pl_latency_samples(codecActiveFft),
          "E4 Codec-Latenz == pl_latency_samples(aktive FFT)", NULL);

    {
        unsigned long long hd = scene_codec(hD, eD, 0, 160);
        unsigned long long ha = scene_codec(hA, eA, 1, 160);
        char detail[128];
        snprintf(detail, sizeof(detail), "direkt=%016llx adapter=%016llx",
                 (unsigned long long)hd, (unsigned long long)ha);
        check(hd == ha, "E2 Codec bit-identisch (Hash)", detail);
    }

    /* ---- Poly: Bau + E1/E2/E4 ---- */
    {
        PL_PolyEngine* pD = make_poly(2048, 4);
        PL_PolyEngine* pA = make_poly(2048, 4);
        PL_Engine* pdE = pl_engine_from_poly(pD);
        PL_Engine* paE = pl_engine_from_poly(pA);
        const PL_EngineCaps* c = pl_engine_caps(paE);

        check(c != NULL && c->supports_notes == 1 && c->needs_priming == 0
              && c->has_internal_mix == 1,
              "E1 Poly-Caps 1/0/1", NULL);
        check(pl_engine_latency(paE) == pl_poly_engine_get_latency(pA),
              "E1 Poly-Latenz == Modul-Getter", NULL);
        check(pl_engine_latency(paE) == pl_latency_samples(2048),
              "E4 Poly-Latenz == pl_latency_samples(2048)", NULL);

        {
            unsigned long long hd = scene_poly(pD, pdE, 0, 160);
            unsigned long long ha = scene_poly(pA, paE, 1, 160);
            char detail[128];
            snprintf(detail, sizeof(detail), "direkt=%016llx adapter=%016llx",
                     (unsigned long long)hd, (unsigned long long)ha);
            check(hd == ha, "E2 Poly bit-identisch (Hash)", detail);
        }

        pl_engine_destroy(pdE);
        pl_engine_destroy(paE);
        pl_poly_engine_destroy(&pD);
        pl_poly_engine_destroy(&pA);
    }

    /* ---- Swap: Bau + E1/E2 ---- */
    {
        PL_PolySwap* sD = make_swap(1024, 4, 4);
        PL_PolySwap* sA = make_swap(1024, 4, 4);
        PL_Engine* sdE = pl_engine_from_swap(sD);
        PL_Engine* saE = pl_engine_from_swap(sA);
        const PL_EngineCaps* c = pl_engine_caps(saE);

        check(c != NULL && c->supports_notes == 1 && c->needs_priming == 1
              && c->has_internal_mix == 1,
              "E1 Swap-Caps 1/1/1", NULL);
        check(pl_engine_latency(saE) == pl_poly_swap_get_latency(sA),
              "E1 Swap-Latenz == Modul-Getter", NULL);

        {
            unsigned long long hd = scene_swap(sD, sdE, 0, 160);
            unsigned long long ha = scene_swap(sA, saE, 1, 160);
            char detail[128];
            snprintf(detail, sizeof(detail), "direkt=%016llx adapter=%016llx",
                     (unsigned long long)hd, (unsigned long long)ha);
            check(hd == ha, "E2 Swap bit-identisch (Hash)", detail);
        }

        pl_engine_destroy(sdE);
        pl_engine_destroy(saE);
        pl_poly_swap_destroy(&sD);
        pl_poly_swap_destroy(&sA);
    }

    /* ---- E3 Attrappe ---- */
    test_e3_attrappe();

    /* ---- E5: RT-Guard ueber Adapter ---- */
    {
        float inb[BLKMAX], outb[BLKMAX];
        const float* pin[1]; float* pout[1];
        int i;
        for (i = 0; i < BLOCK; ++i) inb[i] = gen_sample(i);
        pin[0] = inb; pout[0] = outb;

        if (pl_rt_guard_mechanism_available()) {
            PL_EngineBlock b;
            pl_rt_guard_reset();
            pl_rt_guard_enter("engine e5");
            b.in = (const float* const*)pin; b.out = pout;
            b.nIn = 1; b.nOut = 1; b.nSamples = BLOCK;
            b.events = NULL; b.nEvents = 0; b.factor = 1.3f; b.gateOpen = 1;
            pl_engine_set_factor(eA, 1.3f);
            pl_engine_process(eA, &b);
            (void)pl_engine_latency(eA);
            (void)pl_engine_factor(eA);
            pl_rt_guard_exit();
            check(pl_rt_guard_violation_count() == 0,
                  "E5 Codec-Adapter allokationsfrei", NULL);
        } else {
            printf("[SKIP] E5 RT-Guard nicht verfuegbar (%s)\n",
                   pl_rt_guard_mechanism_name());
        }
    }

    /* ---- Aufraeumen ---- */
    pl_engine_destroy(eD);
    pl_engine_destroy(eA);
    pitch_shifter_destroy(&hD);
    pitch_shifter_destroy(&hA);

    printf("\n%s (%d Fehler)\n", g_fail ? "FAILED" : "ALL PASSED", g_fail);
    return g_fail ? 1 : 0;
}
