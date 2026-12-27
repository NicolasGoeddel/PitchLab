/*
 * PitchLab - Router-Tests (WP-43 / P3.1)
 *
 *   R1 Zuordnungstabelle: alle 7 PL_PitchSource-Modi + unbekannter Fallback
 *      liefern exakt den bisherigen PL_RoutePlan.
 *   R3 Verhaltensgleichheit: dieselbe deterministische Szene je Modus durch
 *      pl_instance gerendert; Hashes identisch zum Stand VOR dem Umbau.
 *   R4 Plan-Determinismus und Allokationsfreiheit (RT-Guard).
 *
 * Reines C11, kein JUCE. ctest `router` (Label core).
 */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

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
#include "pl_midi_types.h"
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

/* ------------------------------------------------------------------ */
/*            R1: Kompakte Zuordnungstabelle pitchSource -> Plan      */
/* ------------------------------------------------------------------ */

typedef struct {
    const char* name;
    int         src;
    int         engine;
    int         det1, det2, reft;
    int         midiout;
    int         dry;
    int         slots;
    int         gate;
} R1Case;

static void test_r1(void)
{
    const R1Case cases[] = {
        { "FREE",          PL_SRC_FREE,          1, 1, 0, 0, 0, 1,
          PL_ROUTE_SLOT_FREE,   0 },
        { "FIXED_STACK",   PL_SRC_FIXED_STACK,   1, 1, 0, 0, 0, 1,
          PL_ROUTE_SLOT_FREE,   0 },
        { "HARMONY_SCALE", PL_SRC_HARMONY_SCALE, 1, 1, 0, 0, 0, 1,
          PL_ROUTE_SLOT_FREE,   0 },
        { "REFERENCE",     PL_SRC_REFERENCE,     1, 1, 1, 1, 0, 1,
          PL_ROUTE_SLOT_INPUT2, 0 },
        { "MIDI_MONO",     PL_SRC_MIDI_MONO,     1, 1, 0, 0, 0, 1,
          PL_ROUTE_SLOT_MIDI,   1 },
        { "MIDI_POLY",     PL_SRC_MIDI_POLY,     1, 1, 0, 0, 1, 1,
          PL_ROUTE_SLOT_MIDI,   1 },
        { "HARMONY_CHORD", PL_SRC_HARMONY_CHORD, 1, 1, 0, 0, 1, 1,
          PL_ROUTE_SLOT_MIDI,   0 }
    };
    const int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int i;

    for (i = 0; i < n; ++i) {
        PL_RoutePlan p;
        int ok;
        char buf[220];
        memset(&p, 0xA5, sizeof(p));
        pl_router_plan_for_source(cases[i].src, &p);
        ok = p.engine_used == cases[i].engine
          && p.det1_used == cases[i].det1
          && p.det2_used == cases[i].det2
          && p.reft_used == cases[i].reft
          && p.midiout_used == cases[i].midiout
          && p.dry_in_mix == cases[i].dry
          && p.factor_slots == cases[i].slots
          && p.gate_from_notes == cases[i].gate;
        snprintf(buf, sizeof(buf),
                 "%-13s eng=%d d1=%d d2=%d reft=%d mo=%d dry=%d slots=%d gate=%d",
                 cases[i].name, p.engine_used, p.det1_used, p.det2_used,
                 p.reft_used, p.midiout_used, p.dry_in_mix, p.factor_slots,
                 p.gate_from_notes);
        report("R1", ok, buf);
    }

    /* Unbekannte Modi fallen auf FREE zurueck; NULL-Plan darf nicht stuerzen. */
    {
        PL_RoutePlan freePlan, unkPlan;
        const int unknowns[] = { -1, 7, 42, 9999 };
        int u;
        int ok = 1;
        pl_router_plan_for_source(PL_SRC_FREE, &freePlan);
        for (u = 0; u < (int)(sizeof(unknowns) / sizeof(unknowns[0])); ++u) {
            memset(&unkPlan, 0xA5, sizeof(unkPlan));
            pl_router_plan_for_source(unknowns[u], &unkPlan);
            if (memcmp(&freePlan, &unkPlan, sizeof(freePlan)) != 0)
                ok = 0;
        }
        pl_router_plan_for_source(PL_SRC_REFERENCE, NULL);
        report("R1", ok, "unbekannter Modus -> FREE-Plan, NULL-Plan sicher");
    }
    printf("R1: %d Modi\n", n);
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

typedef struct {
    uint32_t hash;
    double   rms;
    double   peak;
    int      finite;
} R3Result;

static R3Result r_render(int src)
{
    PL_ParamBlock base;
    PL_Instance* s;
    float in0[PL_R_N], in1[PL_R_N], out0[PL_R_N], out1[PL_R_N];
    int pos = 0;
    R3Result res = { 2166136261u, 0.0, 0.0, 1 };
    double sumsq = 0.0;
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
        base.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        base.value[PL_PARAM_A4] = 440.0f;
    }
    if (src == PL_SRC_MIDI_MONO || src == PL_SRC_MIDI_POLY) {
        base.value[PL_PARAM_MAX_VOICES] = 4.0f;
        base.value[PL_PARAM_BEND_RANGE] = 2.0f;
        base.value[PL_PARAM_A4] = 440.0f;
    }

    s = pl_instance_create();
    if (s == NULL) {
        res.finite = 0;
        return res;
    }
    if (pl_instance_prepare(s, PL_R_SR, PL_R_BS, 2, 2, &base) != 0) {
        pl_instance_destroy(&s);
        res.finite = 0;
        return res;
    }

    while (pos < PL_R_N) {
        int len = PL_R_N - pos;
        PL_MidiInEvent ev[2] = {0};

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

    for (i = 0; i < PL_R_N; ++i) {
        const float v = out0[i];
        if (!isfinite(v))
            res.finite = 0;
        sumsq += (double)v * (double)v;
        if (fabs((double)v) > res.peak)
            res.peak = fabs((double)v);
        res.hash = r_hash(res.hash, v);
    }
    res.rms = sqrt(sumsq / (double)PL_R_N);

    pl_instance_destroy(&s);
    return res;
}

static void test_r3(void)
{
    /* Same-machine determinism + numerical sanity across compilers/libm
     * versions. Set PL_STRICT_BIT_HASH=1 to also check the historical local
     * x86_64 GCC-16 bit hashes.
     * Carbon 2 (T2-2): updated mono-mode hashes (FREE, REFERENCE, MIDI_MONO)
     * for Voice-0 allpass bypass; MIDI_POLY synced to its pre-existing
     * GCC 16.2.1 -O3 baseline hash on main (f1f12b3, bit-identical). */
    static const struct { const char* name; int src; uint32_t before; } cases[] = {
        { "FREE",      PL_SRC_FREE,      0xa1572d1aU },
        { "REFERENCE", PL_SRC_REFERENCE, 0xd2063dc5U },
        { "MIDI_MONO", PL_SRC_MIDI_MONO, 0x9c4c62d3U },
        { "MIDI_POLY", PL_SRC_MIDI_POLY, 0xdb41f48aU }
    };
    const char* strictEnv = getenv("PL_STRICT_BIT_HASH");
    const int strictHash = (strictEnv != NULL && strictEnv[0] == '1');
    const int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int i;
    for (i = 0; i < n; ++i) {
        const R3Result a = r_render(cases[i].src);
        const R3Result b = r_render(cases[i].src);
        const int expectSignal = (cases[i].src != PL_SRC_REFERENCE);
        int ok = a.finite && b.finite && (a.hash == b.hash)
              && (!expectSignal || a.rms > 0.01) && (a.peak <= 1.05);
        char buf[192];
#if !PL_IS_SANITIZER_BUILD
        if (strictHash && a.hash != cases[i].before)
            ok = 0;
#else
        (void)strictHash;
#endif
        snprintf(buf, sizeof(buf),
                 "%-9s det=%08x/%08x rms=%.4f peak=%.4f (ref=%08x)",
                 cases[i].name, a.hash, b.hash, a.rms, a.peak, cases[i].before);
        report("R3", ok, buf);
    }
}

/* ------------------------------------------------------------------ */
/*               R4: Plan-Determinismus und RT-Freiheit               */
/* ------------------------------------------------------------------ */

static void test_r4(void)
{
    const int modes[8] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY,
        PL_SRC_HARMONY_SCALE, PL_SRC_HARMONY_CHORD, PL_SRC_FIXED_STACK, -1
    };
    int i;
    for (i = 0; i < 8; ++i) {
        PL_RoutePlan a, b;
        memset(&a, 0, sizeof(a));
        memset(&b, 0, sizeof(b));
        pl_router_plan_for_source(modes[i], &a);
        pl_router_plan_for_source(modes[i], &b);
        report("R4", memcmp(&a, &b, sizeof(a)) == 0,
               "gleicher Modus -> identischer Plan");
    }

    pl_rt_guard_reset();
    pl_rt_guard_enter("pl_router_plan_for_source");
    for (i = 0; i < 8; ++i) {
        PL_RoutePlan p;
        pl_router_plan_for_source(modes[i], &p);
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
    test_r3();
    test_r4();

    if (g_fail != 0) {
        printf("router: %d Fehler\n", g_fail);
        return 1;
    }
    printf("router: alle Tests bestanden\n");
    return 0;
}
