/*
 * PitchLab - Test fuer die host-neutrale Instanz (WP-30.1).
 *
 * Reines C11. Prueft die 1:1-Portierung:
 *   I1   Lifecycle: create/prepare/release/prepare/destroy, mehrfaches Prepare.
 *   I9   Aliasing: in[0]==out[0] vs. getrennte Puffer -> bit-identisch.
 *   I11  Panik: request_panic() -> naechster process liefert All-Notes-Off,
 *        All-Sound-Off und Bend-Reset (8192) bei Offset 0.
 *   I12  RT-Guard: begin_block/process/set_param allokations-/lockfrei.
 *   I13  Blockgroessen 1/64/512/1024: gleiche Szene -> bit-identischer Hash.
 *   EQ   Aequivalent: pl_instance vs. heutige direkte Modulkette (Codec+Mix)
 *        -> Ergebnis bit-identisch (Toleranz 0).
 *
 * Determinismus: xorshift32 mit Basis-Seed 0x1BADB002 (wie offline_render).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pitch_shifter_codec.h"
#include "pl_mix.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"

#define PL_T_SR     ( 48000 )
#define PL_T_N      ( 8192 )
#define PL_T_BLOCK  ( 256 )
#define PL_T_SEED   ( 0x1BADB002u )

static int g_failures = 0;
static uint32_t g_rng;

static void rng_seed(uint32_t s) { g_rng = (s != 0u) ? s : 1u; }

static uint32_t rng_next(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}

static float rng_float(void)
{
    return ((float)(rng_next() >> 8) / 8388608.0f) - 1.0f;
}

static void fill_noise(float* dst, int n, uint32_t seed, float amp)
{
    int i;
    rng_seed(seed);
    for (i = 0; i < n; i++)
        dst[i] = amp * rng_float();
}

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

static uint64_t hash_floats(const float* a, int n)
{
    uint64_t h = 1469598103934665603ull;   /* FNV-1a 64 */
    const unsigned char* p = (const unsigned char*)a;
    int i;
    for (i = 0; i < n * (int)sizeof(float); i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* Ein Block durch die Instanz (FREE/Mono-Szene, keine MIDI-Events). */
static void run_free(PL_Instance* s, const PL_ParamBlock* b,
                     float* in0, float* in1,
                     float* out0, float* out1, int N, int block)
{
    int pos;
    for (pos = 0; pos < N; pos += block) {
        int len = block;
        const float* in[2];
        float* out[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        if (len > N - pos)
            len = N - pos;
        in[0] = in0 + pos;
        in[1] = in1 + pos;
        out[0] = out0 + pos;
        out[1] = out1 + pos;
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }
}

/* Poly-Szene mit fester Note (Note-On im ersten, Note-Off im letzten Block). */
static void run_poly(PL_Instance* s, const PL_ParamBlock* b,
                     float* in0, float* in1,
                     float* out0, float* out1, int N, int block)
{
    int pos;
    for (pos = 0; pos < N; pos += block) {
        int len = block;
        const float* in[2];
        float* out[2];
        PL_MidiInEvent evs[4];
        int nev = 0;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        if (len > N - pos)
            len = N - pos;
        if (pos == 0) {
            memset(&evs[nev], 0, sizeof(evs[nev]));
            evs[nev].sampleOffset = 0;
            evs[nev].type = PL_MIDIIN_NOTE_ON;
            evs[nev].channel = 1;
            evs[nev].note = 60;
            evs[nev].velocity = 100;
            nev++;
        }
        if (pos + block >= N) {
            memset(&evs[nev], 0, sizeof(evs[nev]));
            evs[nev].sampleOffset = 0;
            evs[nev].type = PL_MIDIIN_NOTE_OFF;
            evs[nev].channel = 1;
            evs[nev].note = 60;
            nev++;
        }
        in[0] = in0 + pos;
        in[1] = in1 + pos;
        out[0] = out0 + pos;
        out[1] = out1 + pos;
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I1                                 */
/* ------------------------------------------------------------------ */

static int test_i1(void)
{
    PL_ParamBlock b;
    PL_Instance* s = pl_instance_create();
    int ok;

    block_defaults(&b);
    ok = (s != NULL);
    if (!ok)
        return report("I1", 0, "create() lieferte NULL");

    ok = ok && (pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b) == 0);
    pl_instance_release(s);
    ok = ok && (pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b) == 0);
    pl_instance_release(s);
    pl_instance_destroy(&s);
    ok = ok && (s == NULL);

    return report("I1", ok,
                  "create/prepare/release/prepare/destroy, mehrfaches Prepare");
}

/* ------------------------------------------------------------------ */
/*                                 I9                                 */
/* ------------------------------------------------------------------ */

static int test_i9(void)
{
    static float ia0[PL_T_N], ia1[PL_T_N];
    static float ib0[PL_T_N], ib1[PL_T_N];
    static float ob0[PL_T_N], ob1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int okMono, okPoly;

    block_defaults(&b);

    /* ---- Mono (FREE): in-place vs. getrennt ---- */
    fill_noise(ia0, PL_T_N, PL_T_SEED ^ 0xA1u, 0.5f);
    fill_noise(ia1, PL_T_N, PL_T_SEED ^ 0xA2u, 0.3f);
    memcpy(ib0, ia0, sizeof(ib0));
    memcpy(ib1, ia1, sizeof(ib1));
    memset(ob0, 0, sizeof(ob0));
    memset(ob1, 0, sizeof(ob1));

    s = pl_instance_create();
    if (s == NULL)
        return report("I9", 0, "create() NULL (mono)");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    /* In-place: Ausgang zeigt auf denselben Puffer wie der Eingang. */
    run_free(s, &b, ia0, ia1, ia0, ia1, PL_T_N, PL_T_BLOCK);
    pl_instance_destroy(&s);

    s = pl_instance_create();
    if (s == NULL)
        return report("I9", 0, "create() NULL (mono/sep)");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    run_free(s, &b, ib0, ib1, ob0, ob1, PL_T_N, PL_T_BLOCK);
    pl_instance_destroy(&s);

    okMono = (memcmp(ia0, ob0, sizeof(ia0)) == 0)
          && (memcmp(ia1, ob1, sizeof(ia1)) == 0);

    /* ---- Poly (MIDI_POLY): in-place vs. getrennt ---- */
    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;

    fill_noise(ia0, PL_T_N, PL_T_SEED ^ 0xB1u, 0.5f);
    fill_noise(ia1, PL_T_N, PL_T_SEED ^ 0xB2u, 0.3f);
    memcpy(ib0, ia0, sizeof(ib0));
    memcpy(ib1, ia1, sizeof(ib1));
    memset(ob0, 0, sizeof(ob0));
    memset(ob1, 0, sizeof(ob1));

    s = pl_instance_create();
    if (s == NULL)
        return report("I9", 0, "create() NULL (poly)");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    run_poly(s, &b, ia0, ia1, ia0, ia1, PL_T_N, PL_T_BLOCK);
    pl_instance_destroy(&s);

    s = pl_instance_create();
    if (s == NULL)
        return report("I9", 0, "create() NULL (poly/sep)");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    run_poly(s, &b, ib0, ib1, ob0, ob1, PL_T_N, PL_T_BLOCK);
    pl_instance_destroy(&s);

    okPoly = (memcmp(ia0, ob0, sizeof(ia0)) == 0)
          && (memcmp(ia1, ob1, sizeof(ia1)) == 0);

    {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "in-place vs. getrennt bit-identisch: mono=%d poly=%d",
                 okMono, okPoly);
        return report("I9", okMono && okPoly, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I11                                */
/* ------------------------------------------------------------------ */

static int test_i11(void)
{
    PL_ParamBlock b;
    PL_Instance* s = pl_instance_create();
    float in[2][64];
    float* out[2];
    PL_MidiOutEvent ev[PL_INSTANCE_MAX_OUT_EVENTS];
    int n = 0;
    int haveAllNotes = 0, haveAllSound = 0, haveBend = 0, allZero = 1;
    int k;

    if (s == NULL)
        return report("I11", 0, "create() NULL");
    block_defaults(&b);
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);

    memset(in, 0, sizeof(in));
    out[0] = in[0];
    out[1] = in[1];

    pl_instance_request_panic(s);
    pl_instance_begin_block(s, &b);
    pl_instance_process(s, (const float* const*)in, out, 2, 2, 64,
                        NULL, 0, ev, PL_INSTANCE_MAX_OUT_EVENTS, &n);

    for (k = 0; k < n; k++) {
        if (ev[k].sampleOffset != 0)
            allZero = 0;
        if (ev[k].event.type == PL_MIDI_ALL_NOTES_OFF)
            haveAllNotes = 1;
        else if (ev[k].event.type == PL_MIDI_ALL_SOUND_OFF)
            haveAllSound = 1;
        else if (ev[k].event.type == PL_MIDI_PITCH_BEND
                 && ev[k].event.bend14 == 8192)
            haveBend = 1;
    }
    pl_instance_destroy(&s);

    {
        char buf[200];
        const int ok = (n >= 3) && haveAllNotes && haveAllSound && haveBend
                       && allZero;
        snprintf(buf, sizeof(buf),
                 "Panik: %d Events, AllNotes=%d AllSound=%d BendReset=%d "
                 "alle@0=%d", n, haveAllNotes, haveAllSound, haveBend, allZero);
        return report("I11", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I12                                */
/* ------------------------------------------------------------------ */

static int test_i12(void)
{
    static float in0[PL_T_N], in1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s = pl_instance_create();
    int violations, mech, pos;

    if (s == NULL)
        return report("I12", 0, "create() NULL");
    block_defaults(&b);
    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0xC1u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0xC2u, 0.3f);
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);

    /* Warmlauf ausserhalb der geschuetzten Region. */
    run_free(s, &b, in0, in1, in0, in1, PL_T_BLOCK, PL_T_BLOCK);

    pl_rt_guard_reset();
    pl_rt_guard_enter("instance process");
    for (pos = PL_T_BLOCK; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        const float* cin[2];
        float* out[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        cin[0] = in0 + pos;
        cin[1] = in1 + pos;
        out[0] = in0 + pos;
        out[1] = in1 + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_set_param(s, PL_PARAM_PITCH_SEMITONES,
                              (double)b.value[PL_PARAM_PITCH_SEMITONES]);
        pl_instance_process(s, (const float* const*)cin, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();
    pl_instance_destroy(&s);

    {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "begin_block/process/set_param: %d Verstoss/Verstoesse, "
                 "Mechanismus=%s (%d)",
                 violations, pl_rt_guard_mechanism_name(), mech);
        return report("I12", violations == 0, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I13                                */
/* ------------------------------------------------------------------ */

static int test_i13(void)
{
    static float in0[PL_T_N], in1[PL_T_N];
    static float ref0[PL_T_N], ref1[PL_T_N];
    static float o0[PL_T_N], o1[PL_T_N];
    const int blocks[4] = { 1, 64, 512, 1024 };
    PL_ParamBlock b;
    uint64_t refHash0, refHash1;
    int bi;
    int ok = 1;

    block_defaults(&b);
    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0xD1u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0xD2u, 0.3f);

    for (bi = 0; bi < 4; bi++) {
        PL_Instance* s = pl_instance_create();
        if (s == NULL)
            return report("I13", 0, "create() NULL");
        pl_instance_prepare(s, PL_T_SR, blocks[bi], 2, 2, &b);
        memset(o0, 0, sizeof(o0));
        memset(o1, 0, sizeof(o1));
        run_free(s, &b, in0, in1, o0, o1, PL_T_N, blocks[bi]);
        pl_instance_destroy(&s);

        if (bi == 0) {
            memcpy(ref0, o0, sizeof(ref0));
            memcpy(ref1, o1, sizeof(ref1));
            refHash0 = hash_floats(ref0, PL_T_N);
            refHash1 = hash_floats(ref1, PL_T_N);
            printf("  [INFO] I13 Basis block=%d hash=%016llx/%016llx\n",
                   blocks[bi], (unsigned long long)refHash0,
                   (unsigned long long)refHash1);
        } else {
            const uint64_t h0 = hash_floats(o0, PL_T_N);
            const uint64_t h1 = hash_floats(o1, PL_T_N);
            const int same = (memcmp(o0, ref0, sizeof(o0)) == 0)
                          && (memcmp(o1, ref1, sizeof(o1)) == 0);
            printf("  [INFO] I13 block=%-4d hash=%016llx/%016llx same=%d\n",
                   blocks[bi], (unsigned long long)h0, (unsigned long long)h1,
                   same);
            if (h0 != refHash0 || h1 != refHash1 || !same)
                ok = 0;
        }
    }

    return report("I13", ok,
                  "Blockgroessen 1/64/512/1024 bit-identisch zur Basis");
}

/* ------------------------------------------------------------------ */
/*                           Aequivalenztest                          */
/* ------------------------------------------------------------------ */

static int test_equiv(void)
{
    static float in0[PL_T_N], in1[PL_T_N];
    static float oi0[PL_T_N], oi1[PL_T_N];
    static float od0[PL_T_N], od1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    void* h = NULL;
    PL_Mix* m = NULL;
    int pos;
    int ok;

    block_defaults(&b);
    /* Nicht-default FFT (1024): macht die RESYNC-Reihenfolge in prepare
       beobachtbar (Pruefschaerfe-Nachweis), ohne die Bit-Gleichheit zu brechen. */
    b.value[PL_PARAM_FFT_SIZE] = 0.0f;   /* Choice-Index 0 = 1024 */
    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0xE1u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0xE2u, 0.3f);

    /* ---- pl_instance (FREE, fft=1024, dryWet=100, semitones 0, glide 80) ---- */
    s = pl_instance_create();
    if (s == NULL)
        return report("EQ", 0, "create() NULL");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    memset(oi0, 0, sizeof(oi0));
    memset(oi1, 0, sizeof(oi1));
    run_free(s, &b, in0, in1, oi0, oi1, PL_T_N, PL_T_BLOCK);
    pl_instance_destroy(&s);

    /* ---- heutige direkte Modulkette (Codec + PL_Mix) ---- */
    pitch_shifter_create(&h);
    if (h == NULL)
        return report("EQ", 0, "Codec-Erzeugung fehlgeschlagen");
    pitch_shifter_init(h, PL_T_SR);
    pitch_shifter_setNumChannels(h, 2);
    pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_1024);
    pitch_shifter_setOSampOption(h, PITCH_SHIFTER_OSAMP_4);
    pitch_shifter_setSmoothingTimeMs(h, 80.0f);
    pitch_shifter_setPitchShiftFactor(h, 1.0f);
    pitch_shifter_initCodec(h);

    m = pl_mix_create();
    if (m == NULL) {
        pitch_shifter_destroy(&h);
        return report("EQ", 0, "Mix-Erzeugung fehlgeschlagen");
    }
    pl_mix_prepare(m, PL_T_SR, 2, PL_T_BLOCK, pl_latency_samples(1024));
    pl_mix_set_dry_wet(m, 1.0f);
    pl_mix_reset(m);

    memset(od0, 0, sizeof(od0));
    memset(od1, 0, sizeof(od1));
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        const float* din[2];
        float* dout[2];
        int i;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        din[0] = in0 + pos;
        din[1] = in0 + pos;          /* Mono-intern: nur input_1 */
        dout[0] = od0 + pos;
        dout[1] = od1 + pos;
        pitch_shifter_process(h, (const float* const*)din, dout, 2, 2, len);
        for (i = 0; i < len; i++) {
            pl_mix_tick(m, 1);
            pl_mix_push(m, in0[pos + i]);
            od0[pos + i] = pl_mix_mix_ch(m, 0, od0[pos + i]);
            od1[pos + i] = pl_mix_mix_ch(m, 1, od1[pos + i]);
        }
    }
    pl_mix_destroy(&m);
    pitch_shifter_destroy(&h);

    ok = (memcmp(oi0, od0, sizeof(oi0)) == 0)
      && (memcmp(oi1, od1, sizeof(oi1)) == 0);

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "pl_instance == direkte Kette (bit-identisch): hash=%016llx/"
                 "%016llx vs %016llx/%016llx",
                 (unsigned long long)hash_floats(oi0, PL_T_N),
                 (unsigned long long)hash_floats(oi1, PL_T_N),
                 (unsigned long long)hash_floats(od0, PL_T_N),
                 (unsigned long long)hash_floats(od1, PL_T_N));
        return report("EQ", ok, buf);
    }
}

int main(void)
{
    printf("instance_test (WP-30.1): SR=%d Hz, N=%d, block=%d, Seed=0x%08X\n",
           PL_T_SR, PL_T_N, PL_T_BLOCK, (unsigned)PL_T_SEED);

    g_failures += test_i1();
    g_failures += test_i9();
    g_failures += test_i11();
    g_failures += test_i12();
    g_failures += test_i13();
    g_failures += test_equiv();

    if (g_failures == 0)
        printf("instance: ALLE Tests PASS\n");
    else
        printf("instance: %d Test(s) FAIL\n", g_failures);

    return (g_failures == 0) ? 0 : 1;
}
