/*
 * PitchLab - Router-Tests (WP-43)
 *
 *   R1 Table-Test der Validierung (Code UND Kante je Fall)
 *   R2 Altmodi: kanonische Masken + Plaene entsprechen dem bisherigen Verhalten
 *   R3 Verhaltensgleichheit: dieselbe deterministische Szene je Modus durch
 *      pl_instance gerendert; Hashes identisch zum Stand VOR dem Umbau
 *      (FREE 4df9bf54, REFERENCE be326b5f, MIDI_MONO 551b8165, MIDI_POLY 6e726bef)
 *   R4 Plan-Determinismus und Allokationsfreiheit (RT-Guard)
 *
 * Reines C11, kein JUCE. ctest `router` (Label core).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

/* B5: In Sanitizer-Builds (-O1) weicht die float-Rundung von der
 * -O3-Golden-Pruefsumme ab; der Hash-Vergleich ist dort kein sinnvolles
 * Gate (die Render-Goldens pruefen RMS/Peak/Mean separat). */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#  define PL_IS_SANITIZER_BUILD 1
#elif defined(__has_feature)
#  if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#    define PL_IS_SANITIZER_BUILD 1
#  endif
#endif
#ifndef PL_IS_SANITIZER_BUILD
#  define PL_IS_SANITIZER_BUILD 0
#endif

#include "pl_router.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

/* ------------------------------------------------------------------ */
/*                       Report-Helfer                                */
/* ------------------------------------------------------------------ */

static int g_fail = 0;

static int report(const char* tag, int ok, const char* detail)
{
    if (!ok) {
        g_fail++;
        printf("FAIL %-4s %s\n", tag, detail ? detail : "");
    } else {
        printf("PASS %-4s %s\n", tag, detail ? detail : "");
    }
    return ok;
}

#define PL_NODE(n) PL_ROUTE_NODE_BIT(n)
#define PL_EDGE(e) PL_ROUTE_EDGE_BIT(e)

/* ------------------------------------------------------------------ */
/*                       R1: Validierungs-Table                       */
/* ------------------------------------------------------------------ */

static PL_RouteMask mask_no_engine(void)
{
    return PL_NODE(PL_NODE_INPUT1) | PL_NODE(PL_NODE_DET1)
         | PL_NODE(PL_NODE_MIX) | PL_NODE(PL_NODE_OUT)
         | PL_EDGE(PL_EDGE_IN1_TO_DET1) | PL_EDGE(PL_EDGE_IN1_TO_MIX)
         | PL_EDGE(PL_EDGE_MIX_TO_OUT);
}

static PL_RouteMask mask_multi_factor(void)
{
    return PL_NODE(PL_NODE_INPUT1) | PL_NODE(PL_NODE_INPUT2)
         | PL_NODE(PL_NODE_DET1) | PL_NODE(PL_NODE_DET2)
         | PL_NODE(PL_NODE_REF_TRACK) | PL_NODE(PL_NODE_MIDI_IN)
         | PL_NODE(PL_NODE_RESOLVER) | PL_NODE(PL_NODE_ENGINE)
         | PL_NODE(PL_NODE_MIX) | PL_NODE(PL_NODE_OUT)
         | PL_EDGE(PL_EDGE_IN1_TO_DET1) | PL_EDGE(PL_EDGE_IN2_TO_DET2)
         | PL_EDGE(PL_EDGE_DET2_TO_REFT) | PL_EDGE(PL_EDGE_REFT_TO_RESOLVER)
         | PL_EDGE(PL_EDGE_MIDIIN_TO_RESOLVER)
         | PL_EDGE(PL_EDGE_IN1_TO_ENGINE) | PL_EDGE(PL_EDGE_RESOLVER_TO_ENGINE)
         | PL_EDGE(PL_EDGE_ENGINE_TO_MIX) | PL_EDGE(PL_EDGE_IN1_TO_MIX)
         | PL_EDGE(PL_EDGE_MIX_TO_OUT);
}

static PL_RouteMask mask_cycle(void)
{
    return PL_NODE(PL_NODE_REF_TRACK) | PL_NODE(PL_NODE_RESOLVER)
         | PL_EDGE(PL_EDGE_REFT_TO_RESOLVER)
         | PL_EDGE(PL_EDGE_RESOLVER_TO_REFT);
}

static PL_RouteMask mask_no_out(void)
{
    return PL_NODE(PL_NODE_INPUT1) | PL_NODE(PL_NODE_DET1)
         | PL_NODE(PL_NODE_ENGINE)
         | PL_EDGE(PL_EDGE_IN1_TO_DET1) | PL_EDGE(PL_EDGE_IN1_TO_ENGINE);
}

typedef struct {
    const char*       name;
    PL_RouteMask      mask;
    PL_RouteErrorCode code;
    PL_Edge           edge;
    int               check_edge;
} R1Case;

static void test_r1(void)
{
    const R1Case cases[] = {
        { "FREE gueltig",        pl_router_legacy_mask(PL_SRC_FREE),
          PL_ROUTE_OK, (PL_Edge)0, 0 },
        { "FIXED_STACK gueltig", pl_router_legacy_mask(PL_SRC_FIXED_STACK),
          PL_ROUTE_OK, (PL_Edge)0, 0 },
        { "REFERENCE gueltig",   pl_router_legacy_mask(PL_SRC_REFERENCE),
          PL_ROUTE_OK, (PL_Edge)0, 0 },
        { "MIDI gueltig",        pl_router_legacy_mask(PL_SRC_MIDI_MONO),
          PL_ROUTE_OK, (PL_Edge)0, 0 },
        { "Input2 audio",        pl_router_legacy_mask(PL_SRC_FREE)
                                 | PL_NODE(PL_NODE_INPUT2),
          PL_ROUTE_ERR_INPUT2_AUDIO, PL_EDGE_IN2_TO_DET2, 1 },
        { "zwei Faktorquellen",  mask_multi_factor(),
          PL_ROUTE_ERR_MULTI_FACTOR, PL_EDGE_MIDIIN_TO_RESOLVER, 1 },
        { "Zyklus",              mask_cycle(),
          PL_ROUTE_ERR_CYCLE, PL_EDGE_RESOLVER_TO_REFT, 1 },
        { "Gate ohne Noten",     pl_router_legacy_mask(PL_SRC_FREE)
                                 | PL_ROUTE_FLAG_GATE_FROM_NOTES,
          PL_ROUTE_ERR_GATE_NOT_NOTE, PL_EDGE_MIDIIN_TO_RESOLVER, 1 },
        { "keine Engine",        mask_no_engine(),
          PL_ROUTE_ERR_NO_ENGINE, PL_EDGE_RESOLVER_TO_ENGINE, 1 },
        { "kein Pfad zum Out",   mask_no_out(),
          PL_ROUTE_ERR_NO_OUT, PL_EDGE_MIX_TO_OUT, 1 },
        { "Kante ohne Knoten",   pl_router_legacy_mask(PL_SRC_FREE)
                                 & ~PL_NODE(PL_NODE_MIX),
          PL_ROUTE_ERR_ORPHAN, PL_EDGE_ENGINE_TO_MIX, 1 }
    };
    const int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int i;

    for (i = 0; i < n; ++i) {
        PL_RouteError err;
        PL_RouteErrorCode rc = pl_router_validate(cases[i].mask, &err);
        int ok = (rc == cases[i].code);
        if (ok && cases[i].check_edge)
            ok = (err.edge == cases[i].edge);
        {
            char buf[160];
            snprintf(buf, sizeof(buf), "%s: code=%d edge=%d",
                     cases[i].name, (int)rc, (int)err.edge);
            report("R1", ok, buf);
        }
    }
    printf("R1: %d Faelle\n", n);
}

/* ------------------------------------------------------------------ */
/*                       R2: Altmodi -> Plan                          */
/* ------------------------------------------------------------------ */

static PL_RoutePlan plan_for(int src)
{
    PL_RoutePlan p;
    PL_RouteMask m = pl_router_legacy_mask(src);
    PL_RouteError err;
    int ok = (pl_router_validate(m, &err) == PL_ROUTE_OK)
          && (pl_router_plan(m, &p) == PL_ROUTE_OK);
    if (!ok)
        memset(&p, 0, sizeof(p));
    return p;
}

static void check_plan(const char* name, int src,
                       int engine, int det1, int det2, int reft,
                       int midiout, int dry, int slots, int gate)
{
    const PL_RoutePlan p = plan_for(src);
    const int ok = p.engine_used == engine
                && p.det1_used == det1
                && p.det2_used == det2
                && p.reft_used == reft
                && p.midiout_used == midiout
                && p.dry_in_mix == dry
                && p.factor_slots == slots
                && p.gate_from_notes == gate;
    char buf[220];
    snprintf(buf, sizeof(buf),
             "%-9s eng=%d d1=%d d2=%d reft=%d mo=%d dry=%d slots=%d gate=%d",
             name, p.engine_used, p.det1_used, p.det2_used, p.reft_used,
             p.midiout_used, p.dry_in_mix, p.factor_slots, p.gate_from_notes);
    report("R2", ok, buf);
}

static void test_r2(void)
{
    PL_RouteError err;

    report("R2", pl_router_validate(pl_router_legacy_mask(PL_SRC_FREE),
                                    &err) == PL_ROUTE_OK,
           "FREE-Maske gueltig");
    report("R2", pl_router_validate(pl_router_legacy_mask(PL_SRC_FIXED_STACK),
                                    &err) == PL_ROUTE_OK,
           "FIXED_STACK-Maske gueltig");
    report("R2", pl_router_validate(pl_router_legacy_mask(PL_SRC_REFERENCE),
                                    &err) == PL_ROUTE_OK,
           "REFERENCE-Maske gueltig");
    report("R2", pl_router_validate(pl_router_legacy_mask(PL_SRC_MIDI_MONO),
                                    &err) == PL_ROUTE_OK,
           "MIDI_MONO-Maske gueltig");
    report("R2", pl_router_validate(pl_router_legacy_mask(PL_SRC_MIDI_POLY),
                                    &err) == PL_ROUTE_OK,
           "MIDI_POLY-Maske gueltig");

    check_plan("FREE",      PL_SRC_FREE,      1, 1, 0, 0, 0, 1,
               PL_ROUTE_SLOT_FREE,   0);
    /* WP-99: Fixed Stack ist audio-getrieben wie FREE (kein DET2, kein
     * MIDI-In, kein Noten-Gate). */
    check_plan("FIXED_STACK", PL_SRC_FIXED_STACK, 1, 1, 0, 0, 0, 1,
               PL_ROUTE_SLOT_FREE,   0);
    check_plan("REFERENCE", PL_SRC_REFERENCE, 1, 1, 1, 1, 0, 1,
               PL_ROUTE_SLOT_INPUT2, 0);
    check_plan("MIDI_MONO", PL_SRC_MIDI_MONO, 1, 1, 0, 0, 0, 1,
               PL_ROUTE_SLOT_MIDI,   1);
    check_plan("MIDI_POLY", PL_SRC_MIDI_POLY, 1, 1, 0, 0, 1, 1,
               PL_ROUTE_SLOT_MIDI,   1);

    report("R2", pl_router_legacy_mask(PL_SRC_FREE)
                 != pl_router_legacy_mask(PL_SRC_REFERENCE),
           "FREE- und REFERENCE-Maske unterscheiden sich");
    report("R2", pl_router_legacy_mask(PL_SRC_MIDI_POLY)
                 != pl_router_legacy_mask(PL_SRC_MIDI_MONO),
           "MIDI_POLY-Maske hat zusaetzlich den MIDI-Out-Zweig");
}

/* ------------------------------------------------------------------ */
/*               R3: Verhaltensgleichheit (Hashes)                    */
/* ------------------------------------------------------------------ */

#define PL_R_SR   ( 48000 )
#define PL_R_N    ( 2048 )
#define PL_R_BS   ( 256 )
#define PL_R_PI   ( 3.14159265358979323846 )
#define PL_R_SEED ( 0x1BADB002u )

static uint32_t r_xs(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void r_build(float* b, int n, uint32_t seed, double f)
{
    uint32_t s = seed;
    int i;
    for (i = 0; i < n; ++i) {
        const double t = (double)i;
        const double tone = 0.35 * sin(2.0 * PL_R_PI * f * t / (double)PL_R_SR)
                          + 0.18 * sin(2.0 * PL_R_PI * (f * 3.0) * t
                                      / (double)PL_R_SR);
        const uint32_t x = r_xs(&s);
        const double noise = ((double)(x >> 8) / 8388608.0) - 1.0;
        b[i] = (float)(tone + 0.08 * noise);
    }
}

static uint32_t r_hash(uint32_t h, float x)
{
    uint32_t bits;
    memcpy(&bits, &x, sizeof(bits));
    h ^= bits;
    h *= 16777619u;
    return h;
}

static uint32_t r_render(int src)
{
    PL_ParamBlock base;
    PL_Instance* s;
    float in0[PL_R_N], in1[PL_R_N], out0[PL_R_N], out1[PL_R_N];
    int pos = 0;
    uint32_t h = 2166136261u;
    int i;

    r_build(in0, PL_R_N, PL_R_SEED ^ (uint32_t)(src * 0x9E3779B9u), 220.0);
    r_build(in1, PL_R_N, PL_R_SEED ^ (uint32_t)(src * 0x85EBCA6Bu), 330.0);
    memset(out0, 0, sizeof(out0));
    memset(out1, 0, sizeof(out1));

    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        base.value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    base.generation = 0;
    base.value[PL_PARAM_FFT_SIZE] = 0.0f;
    base.value[PL_PARAM_OVERSAMPLING] = 0.0f;
    base.value[PL_PARAM_PITCH_SOURCE] = (float)src;
    /* FREE bewusst mit Dry-Anteil (50 %), damit die Szene den Dry-Zweig des
     * Plans tatsaechlich prueft; die uebrigen Modi bleiben bei 100 % Wet. */
    base.value[PL_PARAM_DRY_WET] = (src == PL_SRC_FREE) ? 50.0f : 100.0f;
    base.value[PL_PARAM_MIDI_OUT_ENABLED] = 1.0f;
    if (src == PL_SRC_FREE)
        base.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
    if (src == PL_SRC_REFERENCE) {
        base.value[PL_PARAM_PITCH_REFERENCE] = 1.0f;
        base.value[PL_PARAM_A4] = 440.0f;
    }
    if (src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY) {
        base.value[PL_PARAM_MAX_VOICES] = 4.0f;
        base.value[PL_PARAM_BEND_RANGE] = 2.0f;
        base.value[PL_PARAM_A4] = 440.0f;
    }

    s = pl_instance_create();
    if (s == NULL)
        return 0;
    if (pl_instance_prepare(s, PL_R_SR, PL_R_BS, 2, 2, &base) != 0) {
        pl_instance_destroy(&s);
        return 0;
    }

    while (pos < PL_R_N) {
        int len = PL_R_N - pos;
        PL_MidiInEvent ev[2];
        PL_MidiOutEvent oe[PL_INSTANCE_MAX_OUT_EVENTS];
        PL_ParamBlock bb = base;
        const float* pin[2];
        float* pout[2];
        int nev = 0, no = 0;

        if (len > PL_R_BS)
            len = PL_R_BS;
        if (src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY) {
            if (pos == 0) {
                memset(&ev[nev], 0, sizeof(ev[nev]));
                ev[nev].type = PL_MIDIIN_NOTE_ON;
                ev[nev].note = 69;
                ev[nev].velocity = 100;
                ev[nev].sampleOffset = 0;
                nev++;
            }
            if (pos == 1536 && pos + len > 1536) {
                memset(&ev[nev], 0, sizeof(ev[nev]));
                ev[nev].type = PL_MIDIIN_NOTE_OFF;
                ev[nev].note = 69;
                ev[nev].sampleOffset = 1536 - pos;
                nev++;
            }
        }
        pin[0] = in0 + pos;
        pin[1] = in1 + pos;
        pout[0] = out0 + pos;
        pout[1] = out1 + pos;
        pl_instance_begin_block(s, &bb);
        pl_instance_process(s, pin, pout, 2, 2, len,
                            nev > 0 ? ev : NULL, nev,
                            oe, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pos += len;
    }

    for (i = 0; i < PL_R_N; ++i)
        h = r_hash(h, out0[i]);

    pl_instance_destroy(&s);
    return h;
}

static void test_r3(void)
{
    /* Stand nach WP-46 Schritt 5: REFERENCE laeuft jetzt (wie FREE und
     * MIDI_MONO mit EINER wirksamen Stimme) ueber den Poly-Motor; deshalb
     * aendert sich NUR seine Pruefsumme (be326b5f -> d7be51d1). FREE,
     * MIDI_MONO und MIDI_POLY bleiben bit-identisch zum Stand nach Schritt 4.
     *
     * WP-85b (2026-12-03): Der Vocoder rechnet jetzt mit pl_rfft, und das
     * Hop-Staggering verteilt die Stimmen ueber den ganzen Hop (/8 statt /16).
     * Beides aendert die Ausgabe nur in float-Rundung bzw. in der Stimmenphase
     * (hoerbar unveraendert, belegt in ab_null: rms <= 5e-5, max <= 5e-4).
     * Alle vier Pruefsummen wurden deshalb neu gemessen:
     *   FREE      bdbd84a5 -> 4a8b8107
     *   REFERENCE d7be51d1 -> 5770f100
     *   MIDI_MONO 352e150b -> 97aaae64
     *   MIDI_POLY 6e726bef -> ce9c2148
     *
     * WP-88a (2026-12-03): atan2f/cosf/sinf laufen ueber den portablen
     * SIMD-Kern (float-Polynome statt libm). Nur Rundungsaenderung;
     * Gesamt-RMS/Peak der Render-Goldens liegt < 3e-6 dB zum WP-85b-Stand,
     * der Worst-Block (near-silence, ca. -88 dBFS) bei 0.023 dB. Neu:
     *   FREE      -> 0fd9dcda
     *   REFERENCE -> 22391887
     *   MIDI_MONO -> ead7fc99
     *   MIDI_POLY -> 9a2d94c3
     *
     * WP-88b (2026-12-03): pl_rfft laeuft ueber die eigene SIMD-Real-FFT.
     * Nur float-Rundung; Gesamt-RMS/Peak der Render-Goldens <= 2e-6 dB zum
     * WP-88a-Stand, Worst-Block (near-silence, ca. -84 dBFS) bei 0.066 dB.
     * Neu:
     *   FREE      -> a801da19
     *   REFERENCE -> ae922fd0
     *   MIDI_MONO -> cbfda99d
     *   MIDI_POLY -> f13334d8 */
    static const struct { const char* name; int src; uint32_t before; } cases[] = {
        { "FREE",      PL_SRC_FREE,      0xa801da19U },
        { "REFERENCE", PL_SRC_REFERENCE, 0xae922fd0U },
        { "MIDI_MONO", PL_SRC_MIDI_MONO, 0xcbfda99dU },
        { "MIDI_POLY", PL_SRC_MIDI_POLY, 0xf13334d8U }
    };
    const int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int i;
    for (i = 0; i < n; ++i) {
        const uint32_t now = r_render(cases[i].src);
        char buf[160];
        snprintf(buf, sizeof(buf), "%-9s vorher=%08x nachher=%08x",
                 cases[i].name, cases[i].before, now);
#if PL_IS_SANITIZER_BUILD
        report("R3", 1, "Sanitizer-Build: Hash-Golden uebersprungen");
        (void)cases[i].before;
#else
        report("R3", now == cases[i].before, buf);
#endif
    }
}

/* ------------------------------------------------------------------ */
/*               R4: Plan-Determinismus und RT-Freiheit               */
/* ------------------------------------------------------------------ */

static void test_r4(void)
{
    const PL_RouteMask masks[4] = {
        pl_router_legacy_mask(PL_SRC_FREE),
        pl_router_legacy_mask(PL_SRC_REFERENCE),
        pl_router_legacy_mask(PL_SRC_MIDI_MONO),
        pl_router_legacy_mask(PL_SRC_MIDI_POLY)
    };
    int i;
    for (i = 0; i < 4; ++i) {
        PL_RoutePlan a, b;
        int ok = (pl_router_plan(masks[i], &a) == PL_ROUTE_OK)
              && (pl_router_plan(masks[i], &b) == PL_ROUTE_OK)
              && (memcmp(&a, &b, sizeof(a)) == 0);
        report("R4", ok, "gleiche Maske -> identischer Plan");
    }

    pl_rt_guard_reset();
    pl_rt_guard_enter("pl_router_plan");
    for (i = 0; i < 4; ++i) {
        PL_RoutePlan p;
        (void)pl_router_plan(masks[i], &p);
    }
    pl_rt_guard_exit();

    if (pl_rt_guard_mechanism_available()) {
        char buf[120];
        snprintf(buf, sizeof(buf), "Allokationen im Plan: %d",
                 pl_rt_guard_violation_count());
        report("R4", pl_rt_guard_violation_count() == 0, buf);
    } else {
        report("R4", 1, "RT-Guard inaktiv (PL_RT_CHECK=OFF), Skip");
    }
}

int main(void)
{
    test_r1();
    test_r2();
    test_r3();
    test_r4();

    if (g_fail != 0) {
        printf("router: %d Fehler\n", g_fail);
        return 1;
    }
    printf("router: alle Tests bestanden\n");
    return 0;
}
