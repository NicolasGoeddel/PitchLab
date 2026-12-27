/*
 * PitchLab - Test fuer die host-neutrale Instanz (WP-30.1).
 *
 * Reines C11. Prueft die 1:1-Portierung:
 *   I1   Lifecycle: create/prepare/release/prepare/destroy, mehrfaches Prepare.
 *   I9   Aliasing: in[0]==out[0] vs. getrennte Puffer -> bit-identisch.
 *   I11  Panik: request_panic() -> naechster process liefert All-Notes-Off,
 *        All-Sound-Off und Bend-Reset (8192) bei Offset 0.
 *   I2   Blockgranularitaet pitchSemitones (Setter ueberstimmt Block NICHT).
 *   I3   dryWet blocklokal: Blockwert hat Vorrang vor dem Setter.
 *   I4   Modus-Dispatch aus dem Block (MIDI_POLY ohne set_param).
 *   I5   Automations-Sweep 64 Bloecke: finit + deterministisch.
 *   I6   (in I12) block-only Poly-Pfad ohne Allok/Lock.
 *   I6b  pl_instance_latency() == gemessene Gruppenlaufzeit (4 Quellmodi).
 *   I7   Reconfigure-Determinismus: N Wuensche A->B->A->C, service bis fertig,
 *        aktive FFT/osamp == letzter Wunsch, hoechstens ein Build je Service.
 *   I8   Headless ohne Timer/Message-Loop: nur process()+service()-Schleife,
 *        Reconfigure und Latenz greifen deterministisch (2 Laeufe identisch).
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
#include "pl_poly_engine.h"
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
    /* Explicit Phase-Vocoder baseline for direct-chain bit-identity & latency checks. */
    b->value[PL_PARAM_ENGINE_MOTOR]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODE]   = 0.0f;
    b->value[PL_PARAM_FORMANT_MODEL]  = 0.0f;
    b->value[PL_PARAM_MAX_VOICES]     = 4.0f;
    b->value[PL_PARAM_VOICE_MIX]      = 0.0f;
    b->value[PL_PARAM_PITCH_DETECTOR] = 0.0f;
    b->value[PL_PARAM_PITCH_MIN_HZ]   = 25.0f;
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
        PL_MidiInEvent evs[4] = {0};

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

/* Verarbeitet genau einen Block (FREE/mono, keine MIDI-Events). */
static void proc_one(PL_Instance* s, const PL_ParamBlock* b,
                     const float* in0, const float* in1,
                     float* out0, float* out1, int len)
{
    const float* in[2];
    float* out[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0;
    in[0] = in0; in[1] = in1;
    out[0] = out0; out[1] = out1;
    pl_instance_begin_block(s, b);
    pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                        NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
}

static int all_finite(const float* a, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(a[i]))
            return 0;
    return 1;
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

    /* I6: block-only Poly-Pfad (KEIN set_param) muss ebenfalls allok-/lockfrei
       sein - belegt, dass der neue Snapshot-Lesepfad nichts allokiert sperrt. */
    {
        int k;
        for (k = 0; k < 8; ++k) {
            PL_ParamBlock bb;
            const float* cin[2];
            float* out[2];
            PL_MidiInEvent evs[2] = {0};

            PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
            int nev = 0, no = 0;
            block_defaults(&bb);
            bb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
            bb.value[PL_PARAM_PITCH_SEMITONES] = (float)(k - 4);
            if (k == 0) {
                memset(&evs[nev], 0, sizeof(evs[nev]));
                evs[nev].sampleOffset = 0;
                evs[nev].type = PL_MIDIIN_NOTE_ON;
                evs[nev].channel = 1;
                evs[nev].note = 60;
                evs[nev].velocity = 100;
                ++nev;
            }
            cin[0] = in0 + k * PL_T_BLOCK;
            cin[1] = in1 + k * PL_T_BLOCK;
            out[0] = in0 + k * PL_T_BLOCK;
            out[1] = in1 + k * PL_T_BLOCK;
            pl_instance_begin_block(s, &bb);
            pl_instance_process(s, (const float* const*)cin, out, 2, 2,
                                PL_T_BLOCK, evs, nev, oev,
                                PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();
    pl_instance_destroy(&s);

    {
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "I12/I6 begin_block/process(+set_param, +block-only Poly): "
                 "%d Verstoss/Verstoesse, Mechanismus=%s (%d)",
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
    uint64_t refHash0 = 0, refHash1 = 0;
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
    PL_PolyEngine* e = NULL;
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

    /* ---- direkte Modulkette (WP-46 Schritt 3: Poly-Engine + PL_Mix) ----
     * FREE laeuft seit WP-46 Schritt 3 ueber den Poly-Motor. Die aequivalente
     * direkte Kette ist deshalb eine einzeln aufgebaute PL_PolyEngine mit
     * denselben Einstellungen: FFT 1024/Osamp 4, 2 Kanaele, Fixed-A4 mit
     * Referenznote 69 (Faktor 1.0), Glide 80 ms, Spread 35 % (bei einer
     * Stimme mittig), Dry/Wet 100 %, Gate offen, Obergrenze 1 Stimme und
     * derselbe Dauer-Haltenote wie in der Instanz. */
    e = pl_poly_engine_create();
    if (e == NULL)
        return report("EQ", 0, "Poly-Engine-Erzeugung fehlgeschlagen");
    pl_poly_engine_set_fft_size(e, 1024, 4);
    pl_poly_engine_prepare(e, PL_T_SR, 2, PL_T_BLOCK);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_fixed_reference_note(e, 69);
    pl_poly_engine_set_glide_ms(e, 80.0f);
    pl_poly_engine_set_spread(e, 0.35f);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_set_voice_ceiling(e, 1);
    (void)pl_poly_engine_hold_note(e, 69);

    memset(od0, 0, sizeof(od0));
    memset(od1, 0, sizeof(od1));
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        const float* din[2];
        float* dout[2];
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        din[0] = in0 + pos;
        din[1] = NULL;               /* Mono-intern: Engine dupliziert in[0] */
        dout[0] = od0 + pos;
        dout[1] = od1 + pos;
        pl_poly_engine_process(e, (const float* const*)din, dout, 2, len);
    }
    pl_poly_engine_destroy(&e);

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

/* ------------------------------------------------------------------ */
/*                                 I2                                 */
/*   Blockgranularitaet von pitchSemitones: Aenderung wirkt ab dem     */
/*   naechsten Block; gleicher Blockwert -> identische, neuer -> andere*/
/*   Ausgabe; ein Setter-Wert darf den Blockwert NICHT ueberstimmen.    */
/* ------------------------------------------------------------------ */

#define PL_I2_K ( 4 )

static int test_i2(void)
{
    static float in0[PL_T_N], in1[PL_T_N];
    static float a0[PL_T_N], a1[PL_T_N];
    static float b0[PL_T_N], b1[PL_T_N];
    static float c0[PL_T_N], c1[PL_T_N];
    PL_ParamBlock base;
    const int prefix = PL_I2_K * PL_T_BLOCK;
    int pos;
    int prefixSame, suffixDiff, setterIgnored;
    char buf[220];

    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0x2101u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0x2102u, 0.3f);
    block_defaults(&base);
    base.value[PL_PARAM_PITCH_SEMITONES] = 0.0f;

    /* Run A: alle Bloecke semis 0, kein Setter. */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &base);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &base, in0 + pos, in1 + pos, a0 + pos, a1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }

    /* Run B: blocklokale Aenderung ab Block K auf +7 (kein Setter). */
    {
        PL_Instance* s = pl_instance_create();
        PL_ParamBlock bb;
        int bi = 0;
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &base);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK, ++bi) {
            bb = base;
            if (bi >= PL_I2_K)
                bb.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
            proc_one(s, &bb, in0 + pos, in1 + pos, b0 + pos, b1 + pos,
                     PL_T_BLOCK);
        }
        pl_instance_destroy(&s);
    }

    /* Run C: Setter +7, Blockwert bleibt 0 -> Setter darf im process nichts
       bewirken (Blockwert vorrangig). */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &base);
        pl_instance_set_param(s, PL_PARAM_PITCH_SEMITONES, 7.0);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &base, in0 + pos, in1 + pos, c0 + pos, c1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }

    prefixSame = (memcmp(a0, b0, (size_t)prefix * sizeof(float)) == 0)
              && (memcmp(a1, b1, (size_t)prefix * sizeof(float)) == 0);
    suffixDiff = (memcmp(a0 + prefix, b0 + prefix,
                         (size_t)(PL_T_N - prefix) * sizeof(float)) != 0);
    setterIgnored = (memcmp(a0, c0, sizeof(a0)) == 0)
                 && (memcmp(a1, c1, sizeof(a1)) == 0);

    snprintf(buf, sizeof(buf),
             "Blockgranularitaet: prefix_gleich=%d suffix_verschieden=%d "
             "setter_ignoriert=%d",
             prefixSame, suffixDiff, setterIgnored);
    return report("I2", prefixSame && suffixDiff && setterIgnored, buf);
}

/* ------------------------------------------------------------------ */
/*                                 I3                                 */
/*   dryWet blocklokal: der Blockwert hat Vorrang vor dem Setter.       */
/* ------------------------------------------------------------------ */

static int test_i3(void)
{
    static float in0[PL_T_N], in1[PL_T_N];
    static float wet0[PL_T_N], wet1[PL_T_N];
    static float dry0[PL_T_N], dry1[PL_T_N];
    static float a0[PL_T_N], a1[PL_T_N];
    static float b0[PL_T_N], b1[PL_T_N];
    PL_ParamBlock wb, db;
    int pos, ok;
    int aWet, bDry, wetNeqDry;
    char buf[220];

    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0x3101u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0x3102u, 0.3f);
    block_defaults(&wb); wb.value[PL_PARAM_DRY_WET] = 100.0f;
    block_defaults(&db); db.value[PL_PARAM_DRY_WET] = 0.0f;

    /* wetRef: Block immer 100. */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &wb);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &wb, in0 + pos, in1 + pos, wet0 + pos, wet1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }
    /* dryRef: Block immer 0. */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &db);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &db, in0 + pos, in1 + pos, dry0 + pos, dry1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }
    /* A: Setter 0 (dry), Block 100 -> Block gewinnt -> == wetRef. */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &wb);
        pl_instance_set_param(s, PL_PARAM_DRY_WET, 0.0);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &wb, in0 + pos, in1 + pos, a0 + pos, a1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }
    /* B: Setter 100 (wet), Block 0 -> Block gewinnt -> == dryRef. */
    {
        PL_Instance* s = pl_instance_create();
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &db);
        pl_instance_set_param(s, PL_PARAM_DRY_WET, 100.0);
        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK)
            proc_one(s, &db, in0 + pos, in1 + pos, b0 + pos, b1 + pos,
                     PL_T_BLOCK);
        pl_instance_destroy(&s);
    }

    aWet = (memcmp(a0, wet0, sizeof(a0)) == 0)
        && (memcmp(a1, wet1, sizeof(a1)) == 0);
    bDry = (memcmp(b0, dry0, sizeof(b0)) == 0)
        && (memcmp(b1, dry1, sizeof(b1)) == 0);
    wetNeqDry = (memcmp(wet0, dry0, sizeof(wet0)) != 0);
    ok = aWet && bDry && wetNeqDry;

    snprintf(buf, sizeof(buf),
             "dryWet blocklokal: setter0+block100==wet=%d "
             "setter100+block0==dry=%d wet!=dry=%d",
             aWet, bDry, wetNeqDry);
    return report("I3", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 I4                                 */
/*   Modus-Dispatch aus dem Block: pitchSource = MIDI_POLY aktiviert    */
/*   den Poly-Pfad, ohne dass set_param gerufen wurde.                  */
/* ------------------------------------------------------------------ */

static int test_i4(void)
{
    static float in0[PL_T_N], in1[PL_T_N], o0[PL_T_N], o1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_UiState ui;
    int pos, active = 0;

    fill_noise(in0, PL_T_N, PL_T_SEED ^ 0x4101u, 0.5f);
    fill_noise(in1, PL_T_N, PL_T_SEED ^ 0x4102u, 0.3f);
    block_defaults(&b);   /* pitchSource = FREE */

    s = pl_instance_create();
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);   /* FREE */

    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        PL_ParamBlock bb = b;
        const float* in[2];
        float* out[2];
        PL_MidiInEvent evs[1] = {0};

        int nev = 0;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;

        bb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
        if (pos == 0) {
            memset(&evs[0], 0, sizeof(evs[0]));
            evs[0].sampleOffset = 0;
            evs[0].type = PL_MIDIIN_NOTE_ON;
            evs[0].channel = 1;
            evs[0].note = 60;
            evs[0].velocity = 100;
            nev = 1;
        }
        in[0] = in0 + pos; in[1] = in1 + pos;
        out[0] = o0 + pos; out[1] = o1 + pos;
        pl_instance_begin_block(s, &bb);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, PL_T_BLOCK,
                            evs, nev, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }
    pl_instance_get_ui(s, &ui);
    if (ui.activeVoices > 0)
        active = 1;
    pl_instance_destroy(&s);

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "Block-src=MIDI_POLY ohne set_param: Poly-Pfad aktiv=%d "
                 "(activeVoices=%d)", active, ui.activeVoices);
        return report("I4", active, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I5                                 */
/*   Automations-Sweep: 64 Bloecke mit rampenfoermigem pitchSemitones   */
/*   aus dem Block -> keine NaN/Inf, deterministischer Hash.            */
/* ------------------------------------------------------------------ */

#define PL_I5_BLOCKS ( 64 )
#define PL_I5_N      ( PL_I5_BLOCKS * PL_T_BLOCK )

static int sweep_run(float* o0, float* o1)
{
    static float in0[PL_I5_N], in1[PL_I5_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int bi;

    fill_noise(in0, PL_I5_N, PL_T_SEED ^ 0x5101u, 0.5f);
    fill_noise(in1, PL_I5_N, PL_T_SEED ^ 0x5102u, 0.3f);
    block_defaults(&b);
    s = pl_instance_create();
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);
    for (bi = 0; bi < PL_I5_BLOCKS; ++bi) {
        PL_ParamBlock bb = b;
        bb.value[PL_PARAM_PITCH_SEMITONES] =
            -12.0f + 24.0f * (float)bi / (float)(PL_I5_BLOCKS - 1);
        proc_one(s, &bb, in0 + bi * PL_T_BLOCK, in1 + bi * PL_T_BLOCK,
                 o0 + bi * PL_T_BLOCK, o1 + bi * PL_T_BLOCK, PL_T_BLOCK);
    }
    pl_instance_destroy(&s);
    return all_finite(o0, PL_I5_N) && all_finite(o1, PL_I5_N);
}

static int test_i5(void)
{
    static float r1a[PL_I5_N], r1b[PL_I5_N];
    static float r2a[PL_I5_N], r2b[PL_I5_N];
    int ok1, ok2, same;
    char buf[240];

    ok1 = sweep_run(r1a, r1b);
    ok2 = sweep_run(r2a, r2b);
    same = (memcmp(r1a, r2a, sizeof(r1a)) == 0)
        && (memcmp(r1b, r2b, sizeof(r1b)) == 0);

    snprintf(buf, sizeof(buf),
             "Automations-Sweep %d Bloecke: finit1=%d finit2=%d det=%d "
             "hash=%016llx",
             PL_I5_BLOCKS, ok1, ok2, same,
             (unsigned long long)hash_floats(r1a, PL_I5_N));
    return report("I5", ok1 && ok2 && same, buf);
}

/* ------------------------------------------------------------------ */
/*                                 I6b                                */
/*   pl_instance_latency() == gemessene Gruppenlaufzeit in allen vier  */
/*   Modi (Dry-Onset-Messung wie tests/mono_chain_test.c).             */
/* ------------------------------------------------------------------ */

/* Rendert einen Impuls bei Sample 0 (dryWet=0) und liefert den Onset-Index
 * des ersten hoerbaren Ausgangssamples. */
static int measure_dry_onset(PL_Instance* s, const PL_ParamBlock* b,
                             int N, int block)
{
    static float in0[PL_T_N], in1[PL_T_N], o0[PL_T_N], o1[PL_T_N];
    int pos, i, onset = -1;

    memset(in0, 0, sizeof(in0));
    memset(in1, 0, sizeof(in1));
    memset(o0, 0, sizeof(o0));
    memset(o1, 0, sizeof(o1));
    in0[0] = 0.5f;               /* unter Limiter-Ceiling -> lineare Dry-Probe */

    for (pos = 0; pos < N; pos += block) {
        int len = (pos + block <= N) ? block : (N - pos);
        const float* in[2];
        float* out[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        in[0] = in0 + pos; in[1] = in1 + pos;
        out[0] = o0 + pos; out[1] = o1 + pos;
        pl_instance_begin_block(s, b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }

    for (i = 0; i < N; i++)
        if (fabs((double)o0[i]) > 1e-3 || fabs((double)o1[i]) > 1e-3) {
            onset = i;
            break;
        }
    return onset;
}

static int test_i6b(void)
{
    static const int sources[4] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY
    };
    int si, bad = 0;
    int expected = pl_latency_samples(4096);   /* Default-FFT = 4096 */

    for (si = 0; si < 4; ++si) {
        PL_ParamBlock b;
        PL_Instance* s;
        int measured, reported, ok, ok_pending = 1;

        block_defaults(&b);
        b.value[PL_PARAM_PITCH_SOURCE] = (float)sources[si];
        b.value[PL_PARAM_DRY_WET] = 0.0f;      /* nur Dry -> reine Verzoegerung */
        b.value[PL_PARAM_GLIDE_MS] = 0.0f;

        s = pl_instance_create();
        if (s == NULL)
            return report("I6b", 0, "create() NULL");
        pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);

        measured = measure_dry_onset(s, &b, PL_T_N, PL_T_BLOCK);
        reported = pl_instance_latency(s);

        /* Ein ANSTEHENDER Wunsch (FFT 1024) darf die gemeldete Latenz NICHT
         * aendern, solange die AKTIVE Konfiguration (4096) laeuft. */
        if (sources[si] == PL_SRC_FREE) {
            int pend;
            pl_instance_set_param(s, PL_PARAM_FFT_SIZE, 0.0);
            pend = pl_instance_latency(s);
            if (pend != expected)
                ok_pending = 0;
        }
        pl_instance_destroy(&s);

        ok = (measured == reported) && (reported == expected) && ok_pending;
        if (!ok)
            bad++;
        {
            char buf[220];
            snprintf(buf, sizeof(buf),
                     "src=%d: gemessen=%d == gemeldet=%d == pl_latency_samples"
                     "(4096)=%d", sources[si], measured, reported, expected);
            report("I6b", ok, buf);
        }
    }
    return (bad == 0) ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*                                 I7                                */
/*   Reconfigure-Determinismus ueber die Instanz: N Wuensche, dann      */
/*   process()+service()-Schleife bis reconfigurePending == 0.          */
/* ------------------------------------------------------------------ */

/* Ein Audio-Block + ein service()-Aufruf. Rueckgabe 1, wenn nichts mehr */
/* aussteht (Wunsch AKTIV), sonst 0. maxBuildDelta verfolgt, dass pro     */
/* service() hoechstens EIN Build startet.                               */
static int pump_one(PL_Instance* s, const PL_ParamBlock* b, int block,
                    int* maxBuildDelta)
{
    static float in0[1024], in1[1024];
    PL_InstanceState st;
    const float* in[2];
    float* out[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0, before, after;

    memset(in0, 0, sizeof(in0));
    memset(in1, 0, sizeof(in1));
    in[0] = in0; in[1] = in1;
    out[0] = in0; out[1] = in1;

    pl_instance_begin_block(s, b);
    pl_instance_process(s, (const float* const*)in, out, 2, 2, block,
                        NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);

    pl_instance_state_get(s, &st);
    before = st.polyBuildCount;
    pl_instance_service(s);
    pl_instance_state_get(s, &st);
    after = st.polyBuildCount;
    if (after - before > *maxBuildDelta)
        *maxBuildDelta = after - before;

    return (st.reconfigurePending == 0) ? 1 : 0;
}

static int pump_until_idle(PL_Instance* s, const PL_ParamBlock* b, int block,
                           int* maxBuildDelta)
{
    int it;
    for (it = 0; it < 6000; ++it)
        if (pump_one(s, b, block, maxBuildDelta))
            return 1;
    return 0;
}

static int test_i7(void)
{
    /* Reihenfolge: A(4096,4 initial) -> B(8192,8) -> A(4096,4) -> C(1024,4). */
    static const int wish[][2] = {
        { 3, 1 },   /* 8192 / 8 */
        { 2, 0 },   /* 4096 / 4 */
        { 0, 0 }    /* 1024 / 4  (letzter Wunsch) */
    };
    const int nWish = (int)(sizeof(wish) / sizeof(wish[0]));
    const int wantFft = 1024, wantOs = 4;
    PL_ParamBlock b;
    PL_Instance* s;
    PL_InstanceState st;
    int i, maxBuildDelta = 0, done, ok, lat;

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    b.value[PL_PARAM_FFT_SIZE] = 2.0f;      /* 4096 */
    b.value[PL_PARAM_OVERSAMPLING] = 0.0f;  /* 4 */

    s = pl_instance_create();
    if (s == NULL)
        return report("I7", 0, "create() NULL");
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);

    for (i = 0; i < nWish; ++i) {
        pl_instance_set_param(s, PL_PARAM_FFT_SIZE, (double)wish[i][0]);
        pl_instance_set_param(s, PL_PARAM_OVERSAMPLING, (double)wish[i][1]);
    }

    done = pump_until_idle(s, &b, PL_T_BLOCK, &maxBuildDelta);
    pl_instance_state_get(s, &st);
    lat = pl_instance_latency(s);

    ok = done
      && (st.activeFft == wantFft)
      && (st.activeOsamp == wantOs)
      && (lat == pl_latency_samples(wantFft))
      && (st.reconfigurePending == 0)
      && (st.polyBuildCount >= 1)
      && (maxBuildDelta <= 1);
    pl_instance_destroy(&s);

    {
        char buf[260];
        snprintf(buf, sizeof(buf),
                 "A->B->A->C: done=%d aktiv=%d/%d (Ziel %d/%d) lat=%d==%d "
                 "builds=%d maxBuild/Service=%d",
                 done, st.activeFft, st.activeOsamp, wantFft, wantOs,
                 lat, pl_latency_samples(wantFft), st.polyBuildCount,
                 maxBuildDelta);
        return report("I7", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/*                                 I8                                */
/*   Headless: kompletter Ablauf ohne Timer/Message-Loop - nur          */
/*   process()+service()-Schleife; deterministisch in zwei Laeufen.    */
/* ------------------------------------------------------------------ */

static int headless_run(float* out0, float* out1, int n,
                        int* activeFft, int* activeOs, int* lat)
{
    static float in0[PL_T_N], in1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_InstanceState st;
    int maxDelta = 0, ok = 1, pos;

    fill_noise(in0, n, PL_T_SEED ^ 0x8811u, 0.4f);
    fill_noise(in1, n, PL_T_SEED ^ 0x8812u, 0.3f);

    block_defaults(&b);
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    b.value[PL_PARAM_DRY_WET] = 0.0f;
    b.value[PL_PARAM_FFT_SIZE] = 2.0f;      /* 4096 */
    b.value[PL_PARAM_OVERSAMPLING] = 0.0f;

    s = pl_instance_create();
    if (s == NULL)
        return 0;
    pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, &b);

    /* Reconfigure deterministisch: 4096 -> 2048 -> 1024, je Wunsch warten. */
    pl_instance_set_param(s, PL_PARAM_FFT_SIZE, 1.0);
    ok = ok && pump_until_idle(s, &b, PL_T_BLOCK, &maxDelta);
    pl_instance_set_param(s, PL_PARAM_FFT_SIZE, 0.0);
    ok = ok && pump_until_idle(s, &b, PL_T_BLOCK, &maxDelta);

    /* Deterministischer Render. */
    for (pos = 0; pos < n; pos += PL_T_BLOCK) {
        int len = (pos + PL_T_BLOCK <= n) ? PL_T_BLOCK : (n - pos);
        const float* in[2];
        float* out[2];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        in[0] = in0 + pos; in[1] = in1 + pos;
        out[0] = out0 + pos; out[1] = out1 + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }

    pl_instance_state_get(s, &st);
    *activeFft = st.activeFft;
    *activeOs = st.activeOsamp;
    *lat = pl_instance_latency(s);
    pl_instance_destroy(&s);
    return ok && (maxDelta <= 1);
}

static int test_i8(void)
{
    static float a0[PL_T_N], a1[PL_T_N];
    static float b0[PL_T_N], b1[PL_T_N];
    int af1 = 0, ao1 = 0, l1 = 0, af2 = 0, ao2 = 0, l2 = 0;
    int ok1 = headless_run(a0, a1, PL_T_N, &af1, &ao1, &l1);
    int ok2 = headless_run(b0, b1, PL_T_N, &af2, &ao2, &l2);
    int same = (memcmp(a0, b0, sizeof(a0)) == 0)
            && (memcmp(a1, b1, sizeof(a1)) == 0);
    int ok = ok1 && ok2 && same
          && (af1 == af2) && (ao1 == ao2) && (l1 == l2)
          && (af1 == 1024) && (ao1 == 4) && (l1 == pl_latency_samples(1024));
    {
        char buf[240];
        snprintf(buf, sizeof(buf),
                 "headless: deterministisch=%d aktiv1=%d/%d lat1=%d, "
                 "aktiv2=%d/%d lat2=%d", same, af1, ao1, l1, af2, ao2, l2);
        return report("I8", ok, buf);
    }
}

int main(void)
{
    printf("instance_test (WP-30.3): SR=%d Hz, N=%d, block=%d, Seed=0x%08X\n",
           PL_T_SR, PL_T_N, PL_T_BLOCK, (unsigned)PL_T_SEED);

    g_failures += test_i1();
    g_failures += test_i2();
    g_failures += test_i3();
    g_failures += test_i4();
    g_failures += test_i5();
    g_failures += test_i9();
    g_failures += test_i11();
    g_failures += test_i12();
    g_failures += test_i13();
    g_failures += test_equiv();
    g_failures += test_i6b();
    g_failures += test_i7();
    g_failures += test_i8();

    if (g_failures == 0)
        printf("instance: ALLE Tests PASS\n");
    else
        printf("instance: %d Test(s) FAIL\n", g_failures);

    return (g_failures == 0) ? 0 : 1;
}
