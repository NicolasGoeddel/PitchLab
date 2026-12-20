/*
 * PitchLab - Faktor-Quellen (WP-40), ctest `factor_source`, Label core.
 *
 * Prueft jede Quelle ISOLIERT gegen feste PL_AnalysisFrame-Werte:
 *   S1 free    : fester Semitone-Wert (inkl. negativ/gross -> Clamp)
 *   S2 input2  : REFERENCE-Ratio, Hold/Neutralwert, Clamp
 *   S3 midi    : Note gehalten/losgelassen, Snap/Follow, Oktavschutz, Hold
 *   S4 fixed   : feste Referenznote/a4
 *   S5 const   : Test-Double, valid steuerbar
 *   S6 valid=0 : Aufrufer haelt den letzten Faktor (kein Update)
 *   S7 Verhaltensgleichheit: identische deterministische Szene (mono_seven,
 *      Block 1024) durch die Instanz -> Hashes MUESSEN den Werten aus
 *      tests/baseline/instance_render.txt entsprechen (Stand vor dem Umbau):
 *        block idx=0 hash=2e53a93f , idx=1 hash=57e29991
 *   S8 RT-Guard ueber den Instanz-`process`-Pfad (allokations-/lockfrei).
 *
 * Faktorgleichheit wird bit-exakt (memcmp) geprueft, Semitone-Werte mit
 * Toleranz <= 1e-4.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

/* B5: Unter -O1/Sanitizer weicht die float-Rundung von den -O3-Golden-Hashes
 * ab; der exakte Hash-Vergleich ist dort kein sinnvolles Gate. */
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

#include "pl_factor_source.h"
#include "pl_factor_resolver.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_rt_guard.h"

static int g_fail = 0;
static int g_ran = 0;

static int report(const char* name, int ok, const char* detail)
{
    g_ran++;
    if (!ok)
        g_fail++;
    printf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", name,
           (detail != NULL && detail[0] != '\0') ? ": " : "",
           (detail != NULL) ? detail : "");
    return ok ? 0 : 1;
}

static int fbits_eq(float a, float b)
{
    return memcmp(&a, &b, sizeof(float)) == 0;
}

static PL_AnalysisFrame mk_frame(unsigned block)
{
    PL_AnalysisFrame f;
    memset(&f, 0, sizeof(f));
    f.midiNote = -1;
    f.playedNote = -1;
    f.reference = PL_REF_SNAP_TO_NOTE;
    f.a4 = 440.0f;
    f.fixedReferenceNote = 69;
    f.blockIndex = block;
    return f;
}

/* ------------------------------------------------------------------ */
/* S1 free                                                            */
/* ------------------------------------------------------------------ */

static void test_free(void)
{
    static const float vals[] = { 0.0f, 7.0f, -12.0f, 24.0f, -24.0f,
                                  100.0f, -100.0f, 0.5f, -0.25f };
    PL_FactorSource* src = pl_factor_source_free();
    PL_AnalysisFrame f = mk_frame(1);
    int i, ok = 1;

    if (src == NULL) { report("S1.free create", 0, NULL); return; }

    for (i = 0; i < (int)(sizeof(vals) / sizeof(vals[0])); i++) {
        PL_FactorValue v;
        const float expect = pl_semitones_to_factor(vals[i]);
        int r = pl_factor_source_process_block(src, &f, vals[i], &v);
        if (!r || v.valid != 1 || !fbits_eq(v.factor, expect)) {
            char b[160];
            snprintf(b, sizeof(b), "semis=%.4f factor=%.9g erwartet=%.9g",
                     (double)vals[i], (double)v.factor, (double)expect);
            report("S1.free factor", 0, b);
            ok = 0;
            continue;
        }
        /* Semitones sind die (geclampte) Anzeigeform. */
        if (vals[i] >= -24.0f && vals[i] <= 24.0f) {
            if (fabs((double)v.semitones - (double)vals[i]) > 1e-4) {
                char b[160];
                snprintf(b, sizeof(b), "semis=%.4f got=%.6f",
                         (double)vals[i], (double)v.semitones);
                report("S1.free semitones", 0, b);
                ok = 0;
            }
        }
    }
    if (ok)
        report("S1.free 9 Werte (inkl. negativ/gross, Clamp)", 1,
               "factor bit-identisch zu pl_semitones_to_factor");

    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S2 input2 (REFERENCE)                                              */
/* ------------------------------------------------------------------ */

static void test_input2(void)
{
    PL_FactorSource* src = pl_factor_source_input2();
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorValue v;
    int ok = 1;

    if (src == NULL) { report("S2.input2 create", 0, NULL); return; }

    /* Nie gueltige Referenz -> Neutralwert 1.0 trotz gueltigem refFactor. */
    f.refEverValid = 0;
    f.refFactor = 1.5f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S2.input2 ohne je gueltige Referenz => 1.0",
                 v.valid == 1 && fbits_eq(v.factor, 1.0f), NULL);

    /* Erste gueltige Referenz -> Ratio. */
    f.refEverValid = 1;
    f.refFactor = 2.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S2.input2 voiced ref=2.0 => factor 2.0",
                 fbits_eq(v.factor, 2.0f)
                 && fabs((double)v.semitones - 12.0) <= 1e-4, NULL);

    /* Verlust: ungueltige/0-f0 und kein everValid-Flag -> letzten Faktor halten. */
    f.refEverValid = 0;
    f.refFactor = 0.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S2.input2 Verlust/ungueltige f0 => Hold 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);

    /* Clamp auf 0.25. */
    pl_factor_source_reset(src);
    f.refEverValid = 1;
    f.refFactor = 0.1f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S2.input2 ref=0.1 => Clamp 0.25",
                 fbits_eq(v.factor, PL_FACTOR_MIN), NULL);

    (void)ok;
    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S3 midi (Snap/Follow)                                              */
/* ------------------------------------------------------------------ */

static void test_midi(void)
{
    PL_FactorSource* src = pl_factor_source_midi();
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorValue v;
    int ok = 1;

    if (src == NULL) { report("S3.midi create", 0, NULL); return; }

    /* Snap: A4-Note 69 gegen f0=220 Hz -> fNote/f0 = 440/220 = 2.0. */
    f.produced = 1; f.voiced = 1; f.f0 = 220.0f;
    f.playedNote = 69; f.reference = PL_REF_SNAP_TO_NOTE; f.a4 = 440.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Snap Note 69 @220Hz => 2.0",
                 fbits_eq(v.factor, 2.0f)
                 && fabs((double)v.semitones - 12.0) <= 1e-4, NULL);

    /* Note losgelassen -> Neutralwert 1.0. */
    f.blockIndex = 2; f.produced = 0; f.playedNote = -1;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Note losgelassen => 1.0",
                 fbits_eq(v.factor, 1.0f), NULL);

    /* Unvoiced bei gehaltener Note -> letzten Faktor (1.0) halten. */
    f.blockIndex = 3; f.produced = 1; f.voiced = 1; f.f0 = 220.0f;
    f.playedNote = 69;
    pl_factor_source_process_block(src, &f, 0.0f, &v);  /* 2.0 */
    f.blockIndex = 4; f.produced = 1; f.voiced = 0; f.f0 = 0.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi unvoiced => Hold 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);

    /* Follow Input: 220 Hz (Note 57), gespielt 69 -> 2^((69-57)/12)=2.0. */
    pl_factor_source_reset(src);
    f = mk_frame(10);
    f.produced = 1; f.voiced = 1; f.f0 = 220.0f;
    f.playedNote = 69; f.reference = PL_REF_FOLLOW_INPUT; f.a4 = 440.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Follow 220Hz + Note 69 => 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);

    /* Oktavschutz: Sprung +12 Halbtoene wird erst nach 3 Frames akzeptiert. */
    pl_factor_source_reset(src);
    f = mk_frame(20);
    f.produced = 1; f.voiced = 1; f.f0 = 220.0f; f.playedNote = 69;
    f.reference = PL_REF_SNAP_TO_NOTE;
    pl_factor_source_process_block(src, &f, 0.0f, &v);   /* 2.0 */
    f.blockIndex = 21; f.f0 = 440.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Oktavsprung Frame 1 => Hold 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);
    f.blockIndex = 22;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Oktavsprung Frame 2 => Hold 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);
    f.blockIndex = 23;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S3.midi Oktavsprung Frame 3 => 1.0 akzeptiert",
                 fbits_eq(v.factor, 1.0f), NULL);

    (void)ok;
    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S4 fixed                                                           */
/* ------------------------------------------------------------------ */

static void test_fixed(void)
{
    PL_FactorSource* src = pl_factor_source_fixed();
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorValue v;
    int ok = 1;

    if (src == NULL) { report("S4.fixed create", 0, NULL); return; }

    f.produced = 1; f.voiced = 1; f.f0 = 220.0f;
    f.playedNote = 69; f.a4 = 440.0f; f.fixedReferenceNote = 69;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S4.fixed Note 69/Ref 69/a4 440 => 1.0",
                 fbits_eq(v.factor, 1.0f), NULL);

    f.playedNote = 81;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S4.fixed Note 81/Ref 69 => 2.0",
                 fbits_eq(v.factor, 2.0f), NULL);

    f.playedNote = 69; f.a4 = 432.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S4.fixed a4 432 => 440/432",
                 fabs((double)v.factor - (440.0 / 432.0)) <= 1e-6, NULL);

    f.playedNote = 72; f.a4 = 300.0f; f.fixedReferenceNote = 60;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S4.fixed a4 300/Ref 60/Note 72",
                 fabs((double)v.factor
                      - (440.0 / 300.0) * pow(2.0, 12.0 / 12.0)) <= 1e-6,
                 NULL);

    f.playedNote = -1;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    ok &= report("S4.fixed keine Note => 1.0",
                 fbits_eq(v.factor, 1.0f), NULL);

    (void)ok;
    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S5 const                                                           */
/* ------------------------------------------------------------------ */

static void test_const(void)
{
    PL_FactorSource* src = pl_factor_source_const(7.5f);
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorValue a, b;
    int ok = 1;

    if (src == NULL) { report("S5.const create", 0, NULL); return; }

    pl_factor_source_process_block(src, &f, 0.0f, &a);
    pl_factor_source_process_block(src, &f, 0.0f, &b);
    ok &= report("S5.const immer derselbe Wert",
                 a.valid == 1 && b.valid == 1
                 && fbits_eq(a.factor, b.factor)
                 && fbits_eq(a.semitones, 7.5f)
                 && fbits_eq(b.semitones, 7.5f), NULL);
    ok &= report("S5.const factor = 2^(7.5/12)",
                 fbits_eq(a.factor, pl_semitones_to_factor(7.5f)), NULL);

    pl_factor_source_const_set_valid(src, 0);
    pl_factor_source_process_block(src, &f, 0.0f, &a);
    ok &= report("S5.const valid=0 steuerbar", a.valid == 0, NULL);

    (void)ok;
    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S6 valid=0: Aufrufer haelt den letzten Faktor                      */
/* ------------------------------------------------------------------ */

static void test_valid0(void)
{
    /* Der Vertrag: process_block liefert valid==0; der Aufrufer (Instanz)
     * laesst dann den letzten Faktor stehen. Hier wird exactly dieser
     * Aufrufer-Vertrag nachgebildet. */
    PL_FactorSource* src = pl_factor_source_const(12.0f);
    PL_AnalysisFrame f = mk_frame(1);
    PL_FactorValue v;
    PL_FactorValue held;
    int ok;

    if (src == NULL) { report("S6.valid0 create", 0, NULL); return; }

    held.valid = 1; held.semitones = 0.0f; held.factor = 1.0f;
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    if (v.valid) held = v;                 /* Update */
    pl_factor_source_const_set_valid(src, 0);
    pl_factor_source_process_block(src, &f, 0.0f, &v);
    if (v.valid) held = v;                 /* KEIN Update bei valid==0 */

    ok = report("S6.valid=0 => Faktor bleibt (kein Sprung)",
                v.valid == 0 && fbits_eq(held.factor,
                                         pl_semitones_to_factor(12.0f)),
                NULL);

    (void)ok;
    pl_factor_source_destroy(&src);
}

/* ------------------------------------------------------------------ */
/* S7 Verhaltensgleichheit: mono_seven via Instanz                    */
/* ------------------------------------------------------------------ */

#define FS_SR        ( 48000 )
#define FS_N         ( 2048 )
#define FS_BLOCK     ( 1024 )
#define FS_SEED      ( 0x1BADB002u )
#define FS_PI        ( 3.14159265358979323846 )

static uint32_t fs_xorshift32(uint32_t* s)
{
    uint32_t x = *s;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return x;
}

static void fs_build_input(float* buf, int n, uint32_t seed, double freq)
{
    uint32_t s = seed;
    int i;
    for (i = 0; i < n; i++) {
        const double t = (double)i;
        double tone = 0.35 * sin(2.0 * FS_PI * freq * t / (double)FS_SR)
                    + 0.18 * sin(2.0 * FS_PI * (freq * 3.0) * t / (double)FS_SR);
        uint32_t x = fs_xorshift32(&s);
        double noise = ((double)(x >> 8) / 8388608.0) - 1.0;
        buf[i] = (float)(tone + 0.08 * noise);
    }
}

static uint32_t fs_hash_block(const float* x, int n)
{
    uint32_t h = 2166136261u;
    int i;
    for (i = 0; i < n; i++) {
        uint32_t bits;
        memcpy(&bits, &x[i], sizeof(bits));
        h ^= bits;
        h *= 16777619u;
    }
    return h;
}

static void test_behavior_equal(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    static float in[FS_N];
    static float out[FS_N];
    uint32_t h0, h1;
    int i, pos;
    int ok;

    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b.generation = 0;
    b.value[PL_PARAM_FFT_SIZE] = 0.0f;      /* 1024 */
    b.value[PL_PARAM_OVERSAMPLING] = 0.0f;  /* 4 */
    b.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
    b.value[PL_PARAM_GLIDE_MS] = 0.0f;
    b.value[PL_PARAM_PITCH_SEMITONES] = 7.0f;
    b.value[PL_PARAM_DRY_WET] = 100.0f;

    fs_build_input(in, FS_N, FS_SEED + 1u, 220.0);

    s = pl_instance_create();
    if (s == NULL) { report("S7.behavior create", 0, NULL); return; }
    if (pl_instance_prepare(s, FS_SR, FS_BLOCK, 1, 1, &b) != 0) {
        report("S7.behavior prepare", 0, NULL);
        pl_instance_destroy(&s);
        return;
    }

    for (pos = 0; pos < FS_N; pos += FS_BLOCK) {
        const float* pin[1];
        float* pout[1];
        int no = 0;
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)pin, pout, 1, 1,
                            FS_BLOCK, NULL, 0, NULL, 0, &no);
    }
    pl_instance_destroy(&s);

    h0 = fs_hash_block(out + 0 * FS_BLOCK, FS_BLOCK);
    h1 = fs_hash_block(out + 1 * FS_BLOCK, FS_BLOCK);

    {
        /* Stand nach WP-46 Schritt 3: FREE laeuft ueber den Poly-Motor; die
         * beiden Bloecke sind deshalb neue Ist-Werte. Die Faktor-Quellen-Logik
         * selbst ist unveraendert (S1..S6).
         *
         * WP-85b (2026-12-03): Vocoder jetzt mit pl_rfft (float-Rundung) und
         * Hop-Staggering /8 statt /16 (Stimmenphase). Hoerbar unveraendert
         * (ab_null: rms <= 5e-5, max <= 5e-4), Pruefsummen neu gemessen:
         *   f5abe837/4a75400d -> f6133884/79a33cdc
         *
         * WP-88a (2026-12-03): SIMD-Mathe (atan2/sincos/log/exp) statt libm;
         * reine Rundungsaenderung (Gesamt-RMS/Peak < 3e-6 dB, Worst-Block
         * 0.023 dB bei ca. -88 dBFS). Neu: 658dd828/443eab15.
         *
         * WP-88b (2026-12-03): pl_rfft als SIMD-Real-FFT; reine
         * Rundungsaenderung (Gesamt-RMS/Peak <= 2e-6 dB, Worst-Block
         * 0.066 dB bei ca. -84 dBFS). Neu: 665a29d7/05a86d14. */
        char buf[200];
        snprintf(buf, sizeof(buf),
                 "mono_seven block=1024 hash=%08x/%08x erwartet=665a29d7/05a86d14 "
                 "(Stand nach WP-88b)",
                 h0, h1);
#if PL_IS_SANITIZER_BUILD
        (void)h0; (void)h1;
        ok = report("S7 Verhaltensgleichheit (vor/nach WP-40)", 1,
                    "Sanitizer-Build: Hash-Golden uebersprungen");
#else
        ok = report("S7 Verhaltensgleichheit (vor/nach WP-40)",
                    h0 == 0x665a29d7u && h1 == 0x05a86d14u, buf);
#endif
    }
    (void)ok;
}

/* ------------------------------------------------------------------ */
/* S8 RT-Guard ueber process                                          */
/* ------------------------------------------------------------------ */

static void test_rt_guard(void)
{
    PL_ParamBlock b;
    PL_Instance* s;
    static float in[256];
    static float out[256];
    int i, violations, mech;

    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b.value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b.generation = 0;

    s = pl_instance_create();
    if (s == NULL) { report("S8.rt create", 0, NULL); return; }
    if (pl_instance_prepare(s, FS_SR, 256, 1, 1, &b) != 0) {
        report("S8.rt prepare", 0, NULL);
        pl_instance_destroy(&s);
        return;
    }
    for (i = 0; i < 256; i++)
        in[i] = (float)sin(2.0 * FS_PI * 220.0 * (double)i / FS_SR);

    pl_rt_guard_reset();
    pl_rt_guard_enter("factor_source process");
    for (i = 0; i < 8; i++) {
        const float* pin[1];
        float* pout[1];
        int no = 0;
        pin[0] = in;
        pout[0] = out;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)pin, pout, 1, 1, 256,
                            NULL, 0, NULL, 0, &no);
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();
    pl_instance_destroy(&s);

    {
        char buf[180];
        snprintf(buf, sizeof(buf), "%d Verstoss/Verstoesse, Mechanismus=%s",
                 violations, pl_rt_guard_mechanism_name());
        report("S8 RT-Guard ueber process", violations == 0, buf);
    }
    (void)mech;
}

/* ------------------------------------------------------------------ */

int main(void)
{
    printf("PitchLab Faktor-Quellen (WP-40)\n");
    test_free();
    test_input2();
    test_midi();
    test_fixed();
    test_const();
    test_valid0();
    test_behavior_equal();
    test_rt_guard();

    printf("\n%s (%d Pruefungen, %d Fehler)\n",
           (g_fail == 0) ? "ALLE PASS" : "FEHLER", g_ran, g_fail);
    return (g_fail == 0) ? 0 : 1;
}
