/*
 * PitchLab - Mono-Ketten-Test (S5a / WP-26; Migration auf pl_instance WP-30.3)
 *
 * Seit WP-30.3 rendert dieser Test die Mono-Kette NICHT mehr direkt ueber
 * Codec + PL_Mix, sondern ausschliesslich ueber die host-neutrale Instanz:
 *
 *     pl_instance_begin_block(&block)  ->  pl_instance_process(...)
 *
 * Die Instanz kuemmert sich um Dry-Tap (latenzausgeglichen, nie gemutet),
 * Wet-Gate je Quellmodus, Dry/Wet-Mischung und Limiter. Die Semantik der
 * Assertions T0-T6 ist INHALTLICH UNVERAENDERT:
 *   - dryWet 0 = nur Dry, 100 = nur Wet; Original nie gemutet.
 *   - Gate wirkt nur auf Wet; Dry kommt latenzausgeglichen 1:1 durch.
 *   - FREE-Gate immer offen, REFERENCE = voiced, MIDI_MONO/POLY = Note gehalten.
 *
 * Testfaelle:
 *   T0  Kettenlatenz: pl_latency_samples(4096) == Codec-Delay == Instanz-Latenz.
 *   T1  dryWet=0, Gate je Quellmodus: Dry == Eingang (verzoegert um die
 *       Latenz), beide Kanaele identisch, Toleranz <= 1e-6 (Dry nie gemutet).
 *   T2  dryWet=1, Gate offen: Ausgang == Wet der Poly-Engine (Referenzlauf),
 *       kein Dry-Anteil (Toleranz <= 1e-6). Seit WP-46 Schritt 5 ist die
 *       Poly-Engine der Pfad von REFERENCE (kein Modus mehr auf dem Codec).
 *   T3  dryWet=0.5, Gate zu (MIDI_MONO ohne Note): Dry bleibt hoerbar
 *       (RMS > 0, == 0,5 x Eingang).
 *   T4  dryWet 0->1->0 (Faktor 2, damit Dry != Wet): klickfrei
 *       (max. Sample-Delta relativ zur RMS < 0.5, wie in tests/mix_test.c).
 *   T5  In-Place: in[0]==out[0]; Ergebnis bleibt korrekt.
 *   T6  pl_mix_gate_target: alle vier Quellmodi.
 *   R5  Instanz-Reconfig: FFT 1024 setzen, service() bis fertig, Dry-Onset
 *       bei pl_latency_samples(1024). (Frueher: direkter Codec-Swap.)
 *   RT  Vollstaendiger Instanz-Durchlauf im RT-Guard: keine Allokation.
 *
 * Determinismus: xorshift32 mit demselben Basis-Seed wie
 * tests/offline_render_test.c (0x1BADB002).
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_mix.h"
#include "pl_latency.h"
#include "pl_poly_engine.h"
#include "pitch_shifter_codec.h"
#include "pl_rt_guard.h"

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

/* Deskriptor-Defaults in einen Block. */
static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; i++) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* Mono-Block: FREE/Mono-Konfiguration, FFT 4096, osamp 4, Faktor aus `factor`. */
static void block_mono(PL_ParamBlock* b, double factor, double dryWetPct,
                       double glideMs, int src)
{
    block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE]   = (float)src;
    b->value[PL_PARAM_FFT_SIZE]       = 2.0f;   /* Choice-Index 2 = 4096 */
    b->value[PL_PARAM_OVERSAMPLING]   = 0.0f;   /* Choice-Index 0 = 4 */
    b->value[PL_PARAM_DRY_WET]        = (float)dryWetPct;
    b->value[PL_PARAM_GLIDE_MS]       = (float)glideMs;
    b->value[PL_PARAM_PITCH_SEMITONES] =
        (float)(12.0 * log((double)factor) / log(2.0));
}

static PL_Instance* make_instance(const PL_ParamBlock* b)
{
    PL_Instance* s = pl_instance_create();
    if (s == NULL)
        return NULL;
    if (pl_instance_prepare(s, PL_T_SR, PL_T_BLOCK, 2, 2, b) != 0) {
        pl_instance_destroy(&s);
        return NULL;
    }
    return s;
}

/* Ein Block ueber die Instanz. In-Place: in[0]==out[0]. */
static void chain_block(PL_Instance* s, const PL_ParamBlock* b,
                        float* io0, float* io1, int len)
{
    const float* in[2];
    float* out[2];
    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    int no = 0;

    in[0] = io0; in[1] = io0;
    out[0] = io0; out[1] = io1;
    pl_instance_begin_block(s, b);
    pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                        NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
}

/* Referenzlauf nur ueber den Codec (kein Dry/Wet, kein Gate). */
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
    PL_ParamBlock b;
    PL_Instance* s;
    int delay, instLat, ok;
    char buf[200];

    if (h == NULL)
        return report("T0", 0, "Codec-Erzeugung fehlgeschlagen");

    delay = pitch_shifter_getProcessingDelay(h);
    block_mono(&b, 1.0, 100.0, 80.0, PL_SRC_FREE);
    s = make_instance(&b);
    if (s == NULL) {
        pitch_shifter_destroy(&h);
        return report("T0", 0, "Instanz-Erzeugung fehlgeschlagen");
    }
    instLat = pl_instance_latency(s);

    ok = (delay == lat) && (instLat == lat);
    snprintf(buf, sizeof(buf),
             "pl_latency_samples(4096)=%d == Codec-Delay=%d == Instanz=%d",
             lat, delay, instLat);
    pl_instance_destroy(&s);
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
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    static const int sources[4] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY
    };
    double worst = 0.0;
    int failures = 0;
    int si;

    for (si = 0; si < 4; si++) {
        PL_ParamBlock b;
        PL_Instance* s;
        int pos;
        double err = 0.0;
        int i;
        char buf[180];
        int ok;

        fill_noise(in, PL_T_N, PL_T_SEED ^ (uint32_t)(si * 0x9E3779B9u), 0.5f);
        memcpy(out0, in, sizeof(out0));
        memcpy(out1, in, sizeof(out1));

        block_mono(&b, 1.0, 0.0, 80.0, sources[si]);
        s = make_instance(&b);
        if (s == NULL)
            return 1;

        for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
            int len = PL_T_BLOCK;
            if (len > PL_T_N - pos)
                len = PL_T_N - pos;
            chain_block(s, &b, out0 + pos, out1 + pos, len);
        }
        pl_instance_destroy(&s);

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

/* T2 braucht mehr Puffer als die uebrigen Szenen: der Vergleich startet erst
 * nach dem ersten "voiced"-Block plus 10-ms-Gate-Blende. */
#define PL_T2_N ( 16384 )

/* Referenzlauf fuer T2: direkt die Poly-Engine mit gehaltener Stimme, Faktor
 * 1,0 und offenem Gate. Das ist seit WP-46 Schritt 5 der Pfad, den REFERENCE
 * tatsaechlich benutzt (kein Modus mehr auf dem Mono-Codec). */
static PL_PolyEngine* make_poly_ref(void)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_fft_size(e, PL_T_FFT, 4);
    pl_poly_engine_prepare(e, PL_T_SR, 2, PL_T_BLOCK);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    pl_poly_engine_set_gate_override(e, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_set_voice_ceiling(e, 1);
    pl_poly_engine_hold_note(e, 69);   /* Faktor 1,0 ohne Detection */
    return e;
}

/* dryWet=1, Gate offen: Ausgang == Wet der Poly-Engine (Referenzlauf). */
static int test_t2(int lat)
{
    static float in[PL_T2_N];
    static float ref0[PL_T2_N];
    static float ref1[PL_T2_N];
    static float out0[PL_T2_N];
    static float out1[PL_T2_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_PolyEngine* eRef;
    double err = 0.0;
    double wetRms;
    int pos;
    int i;
    int firstVoiced = -1;
    int cmpFrom;
    char buf[240];
    int ok;

    /* Sinus statt Rauschen: REFERENCE oeffnet sein Gate nur bei "voiced"
     * Eingang; ein reiner Ton ist zuverlaessig tonal, Rauschen nicht. */
    fill_sine(in, PL_T2_N, 220.0f, 0.3f);
    memcpy(ref0, in, sizeof(ref0));
    memcpy(ref1, in, sizeof(ref1));
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    /* Referenzlauf: Poly-Engine mit demselben Signal und derselben
     * Blockteilung (deterministisch). */
    eRef = make_poly_ref();
    if (eRef == NULL)
        return 1;
    for (pos = 0; pos < PL_T2_N; pos += PL_T_BLOCK) {
        const float* pin[2];
        float* pout[2];
        int len = PL_T_BLOCK;
        if (len > PL_T2_N - pos)
            len = PL_T2_N - pos;
        pin[0] = in + pos;
        pin[1] = in + pos;
        pout[0] = ref0 + pos;
        pout[1] = ref1 + pos;
        pl_poly_engine_process(eRef, (const float* const*)pin, pout, 2, len);
    }
    pl_poly_engine_destroy(&eRef);

    /* Instanzlauf mit dryWet=100 ueber den POLY-Pfad.
     * Stand nach WP-46 Schritt 5 laeuft REFERENCE als EINE gehaltene
     * Poly-Stimme mit Faktor-Override; mit demselben Signal auf input_1 und
     * input_2 ist der Referenz-Faktor exakt 1.0. Verglichen wird ab dem Ende
     * der Gate-Blende, weil der Referenzlauf das Gate von Anfang an offen
     * haelt, die Instanz es erst bei "voiced" oeffnet. */
    block_mono(&b, 1.0, 100.0, 80.0, PL_SRC_REFERENCE);
    s = make_instance(&b);
    if (s == NULL)
        return 1;
    for (pos = 0; pos < PL_T2_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        const float* in[2];
        float* out[2];
        PL_UiState ui;
        int no = 0;
        if (len > PL_T2_N - pos)
            len = PL_T2_N - pos;
        in[0] = out0 + pos; in[1] = out0 + pos;
        out[0] = out0 + pos; out[1] = out1 + pos;
        pl_instance_begin_block(s, &b);
        pl_instance_process(s, (const float* const*)in, out, 2, 2, len,
                            NULL, 0, oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        pl_instance_get_ui(s, &ui);
        if (firstVoiced < 0 && ui.voiced)
            firstVoiced = pos + len;
    }
    pl_instance_destroy(&s);

    /* Das Gate startet offen, schliesst im ersten Analyseblock (noch nicht
     * "voiced") und oeffnet erst, wenn der Ton erkannt ist. Der Codec selbst
     * laeuft ab Sample 0 identisch; verglichen wird deshalb erst nach dem
     * Ende der 10-ms-Gate-Blende hinter dem ersten "voiced"-Block. Ohne
     * "voiced" wird ab der gemeldeten Latenz verglichen (dann ist der Test
     * ohnehin rot). */
    cmpFrom = (firstVoiced >= 0)
                  ? firstVoiced + (int)(0.010 * (double)PL_T_SR) : lat;
    if (cmpFrom < lat)
        cmpFrom = lat;
    for (i = cmpFrom; i < PL_T2_N; i++) {
        double e = fabs((double)out0[i] - (double)ref0[i]);
        if (e > err) err = e;
    }
    /* Wet unterscheidet sich vom Dry (Signal ist nicht konstant). */
    wetRms = buffer_rms(ref0, PL_T2_N / 2, PL_T2_N);

    ok = (firstVoiced >= 0) && (err <= 1e-6) && (wetRms > 0.05);
    snprintf(buf, sizeof(buf),
             "dryWet=1, Gate offen: Ausgang==Wet ab %d (erstes voiced %d), "
             "maxErr=%.3e (<=1e-6), WetRMS=%.4f",
             cmpFrom, firstVoiced, err, wetRms);
    return report("T2", ok, buf);
}

/* ------------------------------------------------------------------ */
/*                                 T3                                 */
/* ------------------------------------------------------------------ */

/* dryWet=0.5, Gate zu (MIDI_MONO ohne gehaltene Note): == 0.5 x Dry. */
static int test_t3(int lat)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    double err = 0.0;
    double rms;
    int pos;
    int i;
    char buf[200];
    int ok;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x5E5Eu, 0.5f);
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    /* MIDI_MONO ohne Note -> Gate zu; Dry bleibt voll hoerbar. */
    block_mono(&b, 1.0, 50.0, 80.0, PL_SRC_MIDI_MONO);
    s = make_instance(&b);
    if (s == NULL)
        return 1;
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        chain_block(s, &b, out0 + pos, out1 + pos, len);
    }
    pl_instance_destroy(&s);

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
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    double maxDelta = 0.0;
    double rms = 0.0;
    double ratio;
    int pos;
    char buf[200];
    int ok;

    fill_sine(in, PL_T_N, 120.0f, 0.3f);
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    /* Wet eine Oktave hoeher -> deutlich != Dry. */
    block_mono(&b, 2.0, 0.0, 80.0, PL_SRC_FREE);
    s = make_instance(&b);
    if (s == NULL)
        return 1;

    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        PL_ParamBlock bb = b;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        if (pos == 2048)
            bb.value[PL_PARAM_DRY_WET] = 100.0f;
        else if (pos == 4096)
            bb.value[PL_PARAM_DRY_WET] = 0.0f;
        chain_block(s, &bb, out0 + pos, out1 + pos, len);
    }
    pl_instance_destroy(&s);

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

/* In-Place: in[0]==out[0]; dryWet=0-Ergebnis korrekt. */
static int test_t5(int lat)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    double err = 0.0;
    int pos;
    int i;
    char buf[200];
    int ok;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x9A9Au, 0.5f);
    /* out0 ist zugleich Eingang (in-place) und Ausgang. */
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    block_mono(&b, 1.0, 0.0, 80.0, PL_SRC_FREE);
    s = make_instance(&b);
    if (s == NULL)
        return 1;
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        chain_block(s, &b, out0 + pos, out1 + pos, len);
    }
    pl_instance_destroy(&s);

    /* Trotz in-place ist Dry == Eingang (verzoegert). */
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

/* pl_mix_gate_target fuer alle vier Quellmodi (reine Funktion, unveraendert). */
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

static int test_rt_guard(void)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    int violations;
    int mech;
    int pos;
    int failures = 0;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x1F1Fu, 0.5f);
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    block_mono(&b, 1.0, 50.0, 80.0, PL_SRC_FREE);
    s = make_instance(&b);
    if (s == NULL)
        return 1;

    /* Ein Warmlauf-Block ausserhalb der Region. */
    chain_block(s, &b, out0, out1, PL_T_BLOCK);

    pl_rt_guard_reset();
    pl_rt_guard_enter("instance mono chain process");
    for (pos = PL_T_BLOCK; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        chain_block(s, &b, out0 + pos, out1 + pos, len);
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();

    pl_instance_destroy(&s);

    {
        char buf[200];
        int ok = (violations == 0);
        snprintf(buf, sizeof(buf),
                 "Audio-Pfad (Instanz): %d Verstoss/Verstoesse, "
                 "Mechanismus=%s (%d)",
                 violations, pl_rt_guard_mechanism_name(), mech);
        failures += report("RT", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/* R5: Instanz-Reconfig (FFT 1024) deterministisch                   */
/* ------------------------------------------------------------------ */
/* Nach 4096 -> 1024: die AKTIVE Codec-FFT ist 1024 (state_get), die
 * gemeldete Latenz == pl_latency_samples(1024). Der Dry-Tap (Instanz,
 * dryWet=0) gibt den Eingang exakt latenzverzoegert aus. */
static int test_r5(void)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    PL_ParamBlock b;
    PL_Instance* s;
    PL_InstanceState st;
    int activeOld, activeNew, expected;
    int pos, i, iter, onset = -1;
    int okLat, okDry, okActive;
    char buf[260];

    block_mono(&b, 1.0, 0.0, 80.0, PL_SRC_FREE);
    s = make_instance(&b);
    if (s == NULL)
        return report("R5", 0, "Instanz-Erzeugung fehlgeschlagen");

    pl_instance_state_get(s, &st);
    activeOld = st.activeFft;

    /* Umschalten 4096 -> 1024: Wunsch setzen, dann process()+service(), bis
     * die neue Engine AKTIV ist (Priming/Fade im Audio-Pfad). */
    pl_instance_set_param(s, PL_PARAM_FFT_SIZE, 0.0);   /* Index 0 = 1024 */
    for (iter = 0; iter < 6000; ++iter) {
        memset(in, 0, sizeof(in));
        chain_block(s, &b, in, in, PL_T_BLOCK);
        pl_instance_service(s);
        pl_instance_state_get(s, &st);
        if (!st.reconfigurePending && st.activeFft == 1024)
            break;
    }

    activeNew = st.activeFft;
    expected  = pl_latency_samples(activeNew);
    okActive  = (activeOld == 4096 && activeNew == 1024);
    okLat     = (pl_instance_latency(s) == expected);

    /* Dry-Tap-Crossfade (alt->neu) und Ring ausklingen lassen: reines
     * Null-Signal ueber mehr als eine alte Fensterlaenge. */
    {
        int k;
        for (k = 0; k < PL_T_N; k += PL_T_BLOCK) {
            memset(in, 0, sizeof(in));
            chain_block(s, &b, in, in, PL_T_BLOCK);
        }
    }

    /* Dry-Tap mit der NEUEN Latenz: Impuls == Eingang, um expected verzoegert.
     * chain_block liest in-place aus io0 -> Impuls direkt in out0 setzen. */
    memset(out0, 0, sizeof(out0));
    memset(out1, 0, sizeof(out1));
    out0[0] = 0.5f;               /* unter Limiter-Ceiling -> lineare Dry-Probe */
    for (pos = 0; pos < PL_T_N; pos += PL_T_BLOCK) {
        int len = PL_T_BLOCK;
        if (len > PL_T_N - pos)
            len = PL_T_N - pos;
        chain_block(s, &b, out0 + pos, out1 + pos, len);
    }
    for (i = 0; i < expected; i++)
        if (fabs((double)out0[i]) > 0.001)
            onset = i;                    /* darf nicht vor expected liegen */
    if (onset < 0)
        onset = expected;                 /* kein Vorlaeufer -> korrekt */

    okDry = (onset >= expected)
            && (fabs((double)out0[expected] - 0.5) <= 1e-3);

    snprintf(buf, sizeof(buf),
             "alt=%d neu=%d instLat=%d == %d, Dry-onset=%d (Ziel %d) Dry==1=%d",
             activeOld, activeNew, pl_instance_latency(s), expected,
             onset, expected, okDry);
    pl_instance_destroy(&s);
    return report("R5", okActive && okLat && okDry, buf);
}

/* ------------------------------------------------------------------ */

int main(void)
{
    const int lat = pl_latency_samples(PL_T_FFT);
    int failures = 0;

    printf("Mono-Ketten-Test via pl_instance (WP-30.3): SR=%d Hz, FFT=%d, "
           "Latenz=%d, Seed=0x%08X\n", PL_T_SR, PL_T_FFT, lat,
           (unsigned)PL_T_SEED);

    failures += test_t0(lat);
    failures += test_t1(lat);
    failures += test_t2(lat);
    failures += test_t3(lat);
    failures += test_t4();
    failures += test_t5(lat);
    failures += test_t6();
    failures += test_r5();
    failures += test_rt_guard();

    if (failures == 0)
        printf("mono_chain: ALLE Tests PASS\n");
    else
        printf("mono_chain: %d Test(s) FAIL\n", failures);

    return (failures == 0) ? 0 : 1;
}
