/*
 * PitchLab - Mono-Ketten-Test (S5a / WP-26)
 *
 * Baut die Mono-Kette des Prozessors OHNE JUCE nach: Codec + PL_Mix. Der
 * Aufbau entspricht dem neuen Mono-Zweig in PluginProcessor.cpp:
 *
 *   1. Codec verarbeitet input_1 in-place in den Ausgang (= Wet-Scratch).
 *   2. Pro Sample: pl_mix_tick(gate), pl_mix_push(dry aus input_1 VOR dem
 *      Codec), dann out[ch] = pl_mix_mix_ch(ch, wet).
 *
 * Dry-Quelle ist das EINGANGSSIGNAL (separate Kopie), nie der Codec-Ausgang.
 * Damit gelten die gesetzten Semantik-Regeln:
 *   - dryWet 0 = nur Dry, 100 = nur Wet; Original nie gemutet.
 *   - Gate wirkt nur auf Wet; Dry kommt latenzausgeglichen 1:1 durch.
 *   - FREE-Gate immer offen, REFERENCE = voiced, MIDI_MONO/POLY = Note gehalten.
 *
 * Testfaelle:
 *   T0  Kettenlatenz: pl_latency_samples(4096) == Codec-Delay.
 *   T1  dryWet=0, Gate je Quellmodus: Dry == Eingang (verzoegert um die
 *       Latenz), beide Kanaele identisch, Toleranz <= 1e-6 (Dry nie gemutet).
 *   T2  dryWet=1, Gate offen: Ausgang == Codec-Wet (Referenzlauf), kein
 *       Dry-Anteil (Toleranz <= 1e-6).
 *   T3  dryWet=0.5, Gate zu: Dry bleibt hoerbar (RMS > 0, == 0,5 x Eingang).
 *   T4  dryWet 0->1->0 (Faktor 2, damit Dry != Wet): klickfrei
 *       (max. Sample-Delta relativ zur RMS < 0.5, wie in tests/mix_test.c).
 *   T5  In-Place: Codec arbeitet auf in[0]==out[0]; Ergebnis bleibt korrekt.
 *   T6  pl_mix_gate_target: alle vier Quellmodi.
 *   RT  Vollstaendiger Ketten-Durchlauf im RT-Guard: keine Allokation.
 *
 * Determinismus: xorshift32 mit demselben Basis-Seed wie
 * tests/offline_render_test.c (0x1BADB002).
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pitch_shifter_codec.h"
#include "pl_mix.h"
#include "pl_latency.h"
#include "pl_rt_guard.h"
#include "../src/midi/pl_factor_resolver.h"

#define PL_T_SR     ( 48000 )
#define PL_T_FFT    ( 4096 )
#define PL_T_BLOCK  ( 256 )
#define PL_T_N      ( 8192 )
#define PL_T_SEED   ( 0x1BADB002u )
#define PL_T_PI     ( 3.14159265358979323846 )

/* ------------------------------------------------------------------ */
/*                        Determinismus-Signal                        */
/* ------------------------------------------------------------------ */

static uint32_t g_rng;

static void rng_seed(uint32_t s)
{
    g_rng = (s != 0u) ? s : 1u;
}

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

static void fill_sine(float* dst, int n, float freq, float amp)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = amp * (float)sin(2.0 * PL_T_PI * (double)freq * (double)i
                                  / (double)PL_T_SR);
}

/* ------------------------------------------------------------------ */
/*                          Kleine Helfer                             */
/* ------------------------------------------------------------------ */

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

/* Codec mit fester FFT/Oversampling/Kanalzahl erzeugen. */
static void* make_codec(float factor)
{
    void* h = NULL;
    pitch_shifter_create(&h);
    if (h == NULL)
        return NULL;
    pitch_shifter_init(h, PL_T_SR);
    pitch_shifter_setNumChannels(h, 2);
    pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_4096);
    pitch_shifter_setOSampOption(h, PITCH_SHIFTER_OSAMP_4);
    pitch_shifter_setPitchShiftFactor(h, factor);
    pitch_shifter_initCodec(h);
    return h;
}

static PL_Mix* make_mix(int latency)
{
    PL_Mix* m = pl_mix_create();
    if (m == NULL)
        return NULL;
    pl_mix_prepare(m, (double)PL_T_SR, 2, PL_T_BLOCK, latency);
    return m;
}

/* Ein Block der Mono-Kette: Codec in-place auf io0 (Kanal 0), danach
 * Dry/Wet-Mischung mit Dry aus `dry` (separate Kopie von input_1). */
static void run_chain_block(void* h, PL_Mix* m, const float* dry,
                            float* io0, float* io1, int len, int gate)
{
    const float* in[2]  = { io0, io0 };   /* in-place: in[0] == out[0] */
    float*       out[2] = { io0, io1 };
    int i;

    pitch_shifter_process(h, (const float* const*)in, out, 2, 2, len);

    for (i = 0; i < len; i++) {
        pl_mix_tick(m, gate);
        pl_mix_push(m, dry[i]);            /* Dry VOR der Ausgabe */
        io0[i] = pl_mix_mix_ch(m, 0, io0[i]);
        io1[i] = pl_mix_mix_ch(m, 1, io1[i]);
    }
}

/* Nur Codec (Referenzlauf fuer den Wet-Vergleich), gleiche Blockteilung. */
static void run_codec_block(void* h, float* io0, float* io1, int len)
{
    const float* in[2]  = { io0, io0 };
    float*       out[2] = { io0, io1 };
    pitch_shifter_process(h, (const float* const*)in, out, 2, 2, len);
}

/* max. Sample-Differenz / RMS (Klick-Metrik wie tests/mix_test.c). */
static double click_ratio(const float* out, int from, int to,
                          double* maxDeltaOut, double* rmsOut)
{
    double sumSq = 0.0;
    double maxDelta = 0.0;
    int i;
    int cnt = 0;

    for (i = from; i < to; i++) {
        sumSq += (double)out[i] * (double)out[i];
        cnt++;
        if (i > from) {
            double d = fabs((double)out[i] - (double)out[i - 1]);
            if (d > maxDelta)
                maxDelta = d;
        }
    }
    if (cnt < 2)
        return 0.0;
    if (maxDeltaOut != NULL)
        *maxDeltaOut = maxDelta;
    {
        double rms = sqrt(sumSq / (double)cnt);
        if (rmsOut != NULL)
            *rmsOut = rms;
        return (rms > 1e-12) ? (maxDelta / rms) : 0.0;
    }
}

static double buffer_rms(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    for (i = from; i < to; i++)
        s += (double)x[i] * (double)x[i];
    return (to > from) ? sqrt(s / (double)(to - from)) : 0.0;
}

/* ------------------------------------------------------------------ */
/*                                 T0                                 */
/* ------------------------------------------------------------------ */

static int test_t0(int lat)
{
    void* h = make_codec(1.0f);
    int delay;
    char buf[160];
    int ok;
    if (h == NULL)
        return 1;

    delay = pitch_shifter_getProcessingDelay(h);
    ok = (delay == lat);
    snprintf(buf, sizeof(buf),
             "pl_latency_samples(4096)=%d == Codec-Delay=%d", lat, delay);
    pitch_shifter_destroy(&h);
    return report("T0", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T1                                 */
/* ------------------------------------------------------------------ */

/* dryWet=0, Dry == Eingang (latenzverzoegert), beide Kanaele gleich. */
static int test_t1(int lat)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    static const int sources[4] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY
    };
    double worst = 0.0;
    int failures = 0;
    int si;

    for (si = 0; si < 4; si++) {
        void* h;
        PL_Mix* m;
        int gate;
        int pos;
        double err = 0.0;
        int i;
        char buf[160];
        int ok;

        fill_noise(in, PL_T_N, PL_T_SEED ^ (uint32_t)(si * 0x9E3779B9u), 0.5f);
        memcpy(dry, in, sizeof(dry));
        memcpy(out0, in, sizeof(out0));
        memcpy(out1, in, sizeof(out1));

        h = make_codec(1.0f);
        m = make_mix(lat);
        if (h == NULL || m == NULL) {
            if (h) pitch_shifter_destroy(&h);
            if (m) pl_mix_destroy(&m);
            return 1;
        }
        pl_mix_set_dry_wet(m, 0.0f);
        pl_mix_reset(m);

        /* voiced=0, noteHeld=0 -> REFERENCE/MIDI-Gate zu; FREE bleibt offen. */
        gate = pl_mix_gate_target(sources[si], 0, 0);

        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
            int len = PL_T_BLOCK;
            if (len > PL_T_N - pos)
                len = PL_T_N - pos;
            run_chain_block(h, m, dry + pos, out0 + pos, out1 + pos, len, gate);
        }

        for (i = lat; i < PL_T_N; i++) {
            double want = (double)in[i - lat];
            double e0 = fabs((double)out0[i] - want);
            double e1 = fabs((double)out1[i] - want);
            double e2 = fabs((double)out0[i] - (double)out1[i]);
            if (e0 > err) err = e0;
            if (e1 > err) err = e1;
            if (e2 > err) err = e2;
        }
        if (err > worst)
            worst = err;

        ok = (err <= 1e-6);
        snprintf(buf, sizeof(buf),
                 "dryWet=0 src=%d: Dry==Eingang (lat=%d), maxErr=%.3e",
                 sources[si], lat, err);
        failures += report("T1", ok, buf);

        pitch_shifter_destroy(&h);
        pl_mix_destroy(&m);
    }
    {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "4 Quellmodi: Dry nie gemutet, maxErr=%.3e (<=1e-6)", worst);
        failures += report("T1", worst <= 1e-6, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 T2                                 */
/* ------------------------------------------------------------------ */

/* dryWet=1, Gate offen: Ausgang == Codec-Wet (Referenzlauf). */
static int test_t2(void)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float ref0[PL_T_N];
    static float ref1[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* hRef;
    void* hMix;
    PL_Mix* m;
    double err = 0.0;
    double dryRms;
    int pos;
    int i;
    char buf[200];
    int ok;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x2C2Cu, 0.3f);
    memcpy(dry, in, sizeof(dry));
    memcpy(ref0, in, sizeof(ref0));
    memcpy(ref1, in, sizeof(ref1));
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    /* Referenzlauf: nur Codec (gleiche Blockteilung -> deterministisch). */
    hRef = make_codec(1.0f);
    if (hRef == NULL)
        return 1;
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_codec_block(hRef, ref0 + pos, ref1 + pos, len);
    }
    pitch_shifter_destroy(&hRef);

    /* Kettenlauf mit dryWet=1, Gate offen. */
    hMix = make_codec(1.0f);
    m = make_mix(pl_latency_samples(PL_T_FFT));
    if (hMix == NULL || m == NULL) {
        if (hMix) pitch_shifter_destroy(&hMix);
        if (m) pl_mix_destroy(&m);
        return 1;
    }
    pl_mix_set_dry_wet(m, 1.0f);
    pl_mix_reset(m);
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_chain_block(hMix, m, dry + pos, out0 + pos, out1 + pos, len, 1);
    }
    pitch_shifter_destroy(&hMix);
    pl_mix_destroy(&m);

    for (i = 0; i < PL_T_N; i++) {
        double e = fabs((double)out0[i] - (double)ref0[i]);
        if (e > err) err = e;
    }
    /* Wet unterscheidet sich vom Dry (Signal ist nicht konstant). */
    dryRms = buffer_rms(ref0, PL_T_N / 2, PL_T_N);

    ok = (err <= 1e-6) && (dryRms > 0.05);
    snprintf(buf, sizeof(buf),
             "dryWet=1, Gate offen: Ausgang==Wet, maxErr=%.3e (<=1e-6), "
             "WetRMS=%.4f", err, dryRms);
    return report("T2", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T3                                 */
/* ------------------------------------------------------------------ */

/* dryWet=0.5, Gate zu: Dry bleibt hoerbar (== 0.5 x Eingang). */
static int test_t3(int lat)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* h;
    PL_Mix* m;
    double err = 0.0;
    double rms;
    int pos;
    int i;
    char buf[200];
    int ok;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x5E5Eu, 0.5f);
    memcpy(dry, in, sizeof(dry));
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    h = make_codec(1.0f);
    m = make_mix(lat);
    if (h == NULL || m == NULL) {
        if (h) pitch_shifter_destroy(&h);
        if (m) pl_mix_destroy(&m);
        return 1;
    }
    pl_mix_set_dry_wet(m, 0.5f);
    pl_mix_reset(m);
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_chain_block(h, m, dry + pos, out0 + pos, out1 + pos, len, 0);
    }
    pitch_shifter_destroy(&h);
    pl_mix_destroy(&m);

    for (i = lat; i < PL_T_N; i++) {
        double e = fabs((double)out0[i] - 0.5 * (double)in[i - lat]);
        if (e > err) err = e;
    }
    rms = buffer_rms(out0, lat, PL_T_N);

    ok = (err <= 1e-6) && (rms > 0.05);
    snprintf(buf, sizeof(buf),
             "dryWet=0.5, Gate zu: == 0.5*Dry, maxErr=%.3e, RMS=%.4f (>0)",
             err, rms);
    return report("T3", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T4                                 */
/* ------------------------------------------------------------------ */

/* dryWet-Sprung 0->1->0 klickfrei. Faktor 2, damit Dry != Wet. */
static int test_t4(void)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* h;
    PL_Mix* m;
    double maxDelta = 0.0;
    double rms = 0.0;
    double ratio;
    int pos;
    char buf[200];
    int ok;

    fill_sine(in, PL_T_N, 120.0f, 0.3f);
    memcpy(dry, in, sizeof(dry));
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    h = make_codec(2.0f);   /* Wet eine Oktave hoeher -> deutlich != Dry */
    m = make_mix(pl_latency_samples(PL_T_FFT));
    if (h == NULL || m == NULL) {
        if (h) pitch_shifter_destroy(&h);
        if (m) pl_mix_destroy(&m);
        return 1;
    }
    pl_mix_set_dry_wet(m, 0.0f);
    pl_mix_reset(m);

    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        if (pos == 2048)
            pl_mix_set_dry_wet(m, 1.0f);
        else if (pos == 4096)
            pl_mix_set_dry_wet(m, 0.0f);
        run_chain_block(h, m, dry + pos, out0 + pos, out1 + pos, len, 1);
    }
    pitch_shifter_destroy(&h);
    pl_mix_destroy(&m);

    ratio = click_ratio(out0, 1, PL_T_N, &maxDelta, &rms);
    ok = (ratio < 0.5);
    snprintf(buf, sizeof(buf),
             "dryWet 0->1->0: maxDelta=%.3e rms=%.3e ratio=%.4f (<0.5)",
             maxDelta, rms, ratio);
    return report("T4", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T5                                 */
/* ------------------------------------------------------------------ */

/* In-Place: Codec lief auf in[0]==out[0]; dryWet=0-Ergebnis korrekt. */
static int test_t5(int lat)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* h;
    PL_Mix* m;
    double err = 0.0;
    int pos;
    int i;
    char buf[200];
    int ok;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x9A9Au, 0.5f);
    memcpy(dry, in, sizeof(dry));
    /* out0 ist zugleich Codec-Eingang (in-place) und Ausgang. */
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    h = make_codec(1.0f);
    m = make_mix(lat);
    if (h == NULL || m == NULL) {
        if (h) pitch_shifter_destroy(&h);
        if (m) pl_mix_destroy(&m);
        return 1;
    }
    pl_mix_set_dry_wet(m, 0.0f);
    pl_mix_reset(m);
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_chain_block(h, m, dry + pos, out0 + pos, out1 + pos, len, 1);
    }
    pitch_shifter_destroy(&h);
    pl_mix_destroy(&m);

    /* Trotz in-place (in[0]==out[0]) ist Dry == Eingang (verzoegert). */
    for (i = lat; i < PL_T_N; i++) {
        double e = fabs((double)out0[i] - (double)in[i - lat]);
        if (e > err) err = e;
    }
    ok = (err <= 1e-6);
    snprintf(buf, sizeof(buf),
             "in-place in[0]==out[0]: Dry==Eingang, maxErr=%.3e (<=1e-6)", err);
    return report("T5", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T6                                 */
/* ------------------------------------------------------------------ */

/* pl_mix_gate_target fuer alle vier Quellmodi. */
static int test_t6(void)
{
    int failures = 0;
    struct { int src; int voiced; int held; int want; } cases[] = {
        { PL_SRC_FREE,      0, 0, 1 },
        { PL_SRC_FREE,      1, 1, 1 },
        { PL_SRC_REFERENCE, 1, 0, 1 },
        { PL_SRC_REFERENCE, 0, 1, 0 },
        { PL_SRC_MIDI_MONO, 0, 1, 1 },
        { PL_SRC_MIDI_MONO, 1, 0, 0 },
        { PL_SRC_MIDI_POLY, 0, 1, 1 },
        { PL_SRC_MIDI_POLY, 1, 0, 0 }
    };
    int n = (int)(sizeof(cases) / sizeof(cases[0]));
    int i;
    int bad = 0;

    for (i = 0; i < n; i++) {
        int got = pl_mix_gate_target(cases[i].src, cases[i].voiced,
                                     cases[i].held);
        if (got != cases[i].want)
            bad++;
    }
    {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "gate_target: %d Faelle, %d Abweichung(en) (4 Quellmodi)",
                 n, bad);
        failures += report("T6", bad == 0, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                          RT-Guard-Durchlauf                        */
/* ------------------------------------------------------------------ */

static int test_rt_guard(int lat)
{
    static float in[PL_T_N];
    static float dry[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* h;
    PL_Mix* m;
    int violations;
    int mech;
    int pos;
    int failures = 0;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x1F1Fu, 0.5f);
    memcpy(dry, in, sizeof(dry));
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    h = make_codec(1.0f);
    m = make_mix(lat);
    if (h == NULL || m == NULL) {
        if (h) pitch_shifter_destroy(&h);
        if (m) pl_mix_destroy(&m);
        return 1;
    }
    pl_mix_set_dry_wet(m, 0.5f);
    pl_mix_reset(m);

    /* Ein Warmlauf-Block ausserhalb der Region (Lambda-/Engine-interne
     * Erstinitialisierung, falls ueberhaupt vorhanden). */
    run_chain_block(h, m, dry, out0, out1, PL_T_BLOCK, 1);

    pl_rt_guard_reset();
    pl_rt_guard_enter("mono chain process");
    for (pos = PL_T_BLOCK; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_chain_block(h, m, dry + pos, out0 + pos, out1 + pos, len, 1);
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();

    pitch_shifter_destroy(&h);
    pl_mix_destroy(&m);

    {
        char buf[200];
        int ok = (violations == 0);
        snprintf(buf, sizeof(buf),
                 "Audio-Pfad: %d Verstoss/Verstoesse, Mechanismus=%s (%d)",
                 violations, pl_rt_guard_mechanism_name(), mech);
        failures += report("RT", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* R5: Mono-Pfad nach Codec-Swap deterministisch                     */
/* ------------------------------------------------------------------ */
/* Nach 4096 -> 1024: die AKTIVE Codec-FFT ist 1024, die gemeldete
 * Codec-Latenz == pl_latency_samples(1024). Der Dry-Tap (frische PL_Mix mit
 * dieser Latenz, dryWet=0) gibt den Eingang exakt latenzverzoegert aus. */
static int test_r5(void)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    void* h = make_codec(1.0f);           /* 4096 aktiv */
    PL_Mix* m;
    int activeOld, activeNew, expected;
    int pos, i, onset = -1;
    int okLat, okDry, okActive;
    char buf[240];

    if (h == NULL)
        return report("R5", 0, "Codec-Erzeugung fehlgeschlagen");

    activeOld = pitch_shifter_getActiveFFTSize(h);
    m = make_mix(pl_latency_samples(PL_T_FFT));
    if (m == NULL) {
        pitch_shifter_destroy(&h);
        return report("R5", 0, "Mix-Erzeugung fehlgeschlagen");
    }

    /* Umschalten 4096 -> 1024 im Message-Thread, dann Codec-Fade abspielen. */
    pitch_shifter_setFFTSizeOption(h, PITCH_SHIFTER_FFTSIZE_1024);
    pitch_shifter_initCodec(h);
    memset(in, 0, sizeof(in));
    memset(out0, 0, sizeof(out0));
    memset(out1, 0, sizeof(out1));
    for (pos = 0; pos < PL_T_BLOCK * 32; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        run_chain_block(h, m, in + pos, out0 + pos, out1 + pos, len, 1);
    }
    activeNew = pitch_shifter_getActiveFFTSize(h);
    expected  = pl_latency_samples(activeNew);

    okActive = (activeOld == 4096 && activeNew == 1024);
    okLat    = (pitch_shifter_getProcessingDelay(h) == expected);

    /* Dry-Tap mit der NEUEN Latenz: Impuls == Eingang, um expected verzoegert. */
    pl_mix_destroy(&m);
    m = make_mix(expected);
    if (m == NULL) {
        pitch_shifter_destroy(&h);
        return report("R5", 0, "Mix-Erzeugung (neu) fehlgeschlagen");
    }
    pl_mix_set_dry_wet(m, 0.0f);
    pl_mix_reset(m);

    memset(in, 0, sizeof(in));
    in[0] = 0.5f;                 /* unter Limiter-Ceiling -> lineare Dry-Probe */
    memset(out0, 0, sizeof(out0));
    memset(out1, 0, sizeof(out1));
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        run_chain_block(h, m, in + pos, out0 + pos, out1 + pos, len, 1);
    }
    for (i = 0; i < expected; i++)
        if (fabs((double)out0[i]) > 0.001)
            onset = i;                    /* darf nicht vor expected liegen */
    if (onset < 0)
        onset = expected;                 /* kein Vorlaeufer -> korrekt */

    okDry = (onset >= expected)
            && (fabs((double)out0[expected] - 0.5) <= 1e-3);

    snprintf(buf, sizeof(buf),
             "alt=%d neu=%d codecLat=%d == %d, Dry-onset=%d (Ziel %d) Dry==1=%d",
             activeOld, activeNew, pitch_shifter_getProcessingDelay(h),
             expected, onset, expected, okDry);
    pl_mix_destroy(&m);
    pitch_shifter_destroy(&h);
    return report("R5", okActive && okLat && okDry, buf);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    const int lat = pl_latency_samples(PL_T_FFT);
    int failures = 0;

    printf("Mono-Ketten-Test (S5a/WP-26): SR=%d Hz, FFT=%d, Latenz=%d, "
           "Seed=0x%08X\n", PL_T_SR, PL_T_FFT, lat, (unsigned)PL_T_SEED);

    failures += test_t0(lat);
    failures += test_t1(lat);
    failures += test_t2();
    failures += test_t3(lat);
    failures += test_t4();
    failures += test_t5(lat);
    failures += test_t6();
    failures += test_r5();
    failures += test_rt_guard(lat);

    if (failures == 0)
        printf("mono_chain: ALLE Tests PASS\n");
    else
        printf("mono_chain: %d Test(s) FAIL\n", failures);

    return (failures == 0) ? 0 : 1;
}
