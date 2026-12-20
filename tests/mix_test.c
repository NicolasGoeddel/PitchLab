/*
 * PitchLab - Tests fuer das pl_mix-Modul (WP-24, S3)
 *
 * Faelle M1-M7 laut Arbeitspaket, alle mit 48 kHz, 2 Kanaelen und den
 * Blockgroessen 1/64/512/1024 (sofern sinnvoll). Das Eingangssignal ist
 * deterministisch (xorshift32 mit demselben Basis-Seed wie
 * tests/offline_render_test.c: 0x1BADB002).
 *
 *   M1  Dry == Eingang (verzoegert um die Latenz), beide Kanaele gleich,
 *       fuer alle vier pitchSource-Werte (ueber pl_mix_gate_target), dryWet=0.
 *   M2  Dry wird nie gemutet: gateOpen=0; dryWet=0 -> Dry == Eingang;
 *       dryWet=1 -> Wet nach dem 10-ms-Fade still; dryWet=0.5 -> Dry bleibt.
 *   M3  Stereo/In-Place: io[0] == Dry-Zeiger, io[1] separat -> Kanaele gleich,
 *       kein 2x-Latenz-Versatz.
 *   M4  dryWet-Automatisierung (0->1->0) klickfrei (max. Sample-Differenz
 *       relativ zur RMS < 0.5; begruendet im Kopf von test_m4).
 *   M5  Gate-Klickfreiheit bei schnellem Oeffnen/Schliessen (gleiche Methodik).
 *   M6  Limiter: uebersteuertes Wet (Faktor 10) -> max|out| <= 0.96605+1e-6,
 *       zusaetzlich NaN/Inf/1e30-Injektion -> keine unendlichen Zustaende.
 *   M7  Tap-Wechsel 2176 -> 4224 -> 2176: Dry nach dem 15-ms-Uebergang exakt
 *       am neuen Tap, kein Sprung ueber der Klick-Schwelle.
 *   M8  WP-92: Choir Bass/Air = 0 dB ist bit-identisch zum Bestand.
 *   M9  WP-92: Low-Shelf @ 150 Hz (+/-6 dB), 60 Hz und 4 kHz.
 *   M10 WP-92: High-Shelf @ 3500 Hz (-6/+6 dB), 10 kHz und 150 Hz.
 *   M11 WP-92: nur Wet, 0 Samples Extra-Latenz, Sprung -12 -> +12 dB sauber,
 *       RT-Guard mit aktiven Shelves.
 *
 * Zusaetzlich laeuft ein vollstaendiger Blockdurchlauf innerhalb von
 * pl_rt_guard_enter/exit: im Audio-Pfad darf NICHT allokiert werden.
 *
 * Messmethodik Klickfreiheit: ratio = max_i |out[i]-out[i-1]| / rms(out).
 * Eine Schwelle von 0.5 ist grosszuegig: ein echter Koeffizienten-Sprung
 * (z. B. dryWet 0->1 ohne Glaettung) erzeugt einen Einzel-Sample-Sprung in
 * Hoehe der Differenz Dry/Wet (hier 0.2) auf einem RMS von ~0.4, also
 * ratio ~0.5; mit Glaettung bleibt ratio deutlich darunter (gemessen << 0.1).
 */

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "pl_mix.h"
#include "pl_rt_guard.h"
#include "../src/midi/pl_factor_resolver.h"

#define PL_T_SR        ( 48000 )
#define PL_T_LAT       ( 2176 )   /* 128 + 2048 */
#define PL_T_LAT2      ( 4224 )   /* 128 + 4096 */
#define PL_T_SEED      ( 0x1BADB002u )
#define PL_T_PI        ( 3.14159265358979323846 )

#define PL_T_N         ( 4096 )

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
    /* -1 .. +1 (24 Bit) */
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

static void fill_const(float* dst, int n, float v)
{
    int i;
    for (i = 0; i < n; i++)
        dst[i] = v;
}

/* ------------------------------------------------------------------ */
/*                          Kleine Helfer                             */
/* ------------------------------------------------------------------ */

static PL_Mix* make_mix(int latency)
{
    PL_Mix* m = pl_mix_create();
    if (m == NULL)
        return NULL;
    pl_mix_prepare(m, (double)PL_T_SR, 2, 1024, latency);
    return m;
}

/* Rendert blockweise; io0/io1 sind die beiden Kanalpuffer. */
static void render(PL_Mix* m, const float* dry, float* io0, float* io1,
                   int n, int block, int gateOpen)
{
    int pos = 0;
    if (block < 1)
        block = 1;
    while (pos < n) {
        float* io[2];
        int len = block;
        if (len > n - pos)
            len = n - pos;
        io[0] = io0 + pos;
        io[1] = io1 + pos;
        pl_mix_process_block(m, dry + pos, io, 2, len, gateOpen);
        pos += len;
    }
}

/* Klick-Metrik ueber [from,to): max. Sample-Differenz / RMS. */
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
    if (rmsOut != NULL)
        *rmsOut = sqrt(sumSq / (double)cnt);
    {
        double rms = sqrt(sumSq / (double)cnt);
        return (rms > 1e-12) ? (maxDelta / rms) : 0.0;
    }
}

static int report(const char* name, int ok, const char* detail)
{
    printf("  [%s] %-4s %s\n", ok ? "PASS" : "FAIL", name, detail);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/*                                 M1                                 */
/* ------------------------------------------------------------------ */

/* Dry == Eingang (latenzverzoegert), beide Kanaele gleich, alle pitchSource. */
static int test_m1(void)
{
    static float in[PL_T_N];
    static float ref[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    static const int blocks[4] = { 1, 64, 512, 1024 };
    static const int sources[5] = {
        PL_SRC_FREE, PL_SRC_REFERENCE, PL_SRC_MIDI_MONO, PL_SRC_MIDI_POLY,
        PL_SRC_FIXED_STACK
    };
    double worst = 0.0;
    int failures = 0;
    int si;
    int bi;

    for (si = 0; si < 5; si++) {
        fill_noise(in, PL_T_N, PL_T_SEED ^ (uint32_t)(si * 0x9E3779B9u), 0.5f);
        memcpy(ref, in, sizeof(in));

        for (bi = 0; bi < 4; bi++) {
            PL_Mix* m = make_mix(PL_T_LAT);
            int gate;
            int i;
            double err = 0.0;
            int ok;

            if (m == NULL)
                return 1;

            memset(out0, 0, sizeof(out0));
            memset(out1, 0, sizeof(out1));

            pl_mix_set_dry_wet(m, 0.0f);
            pl_mix_reset(m);

            gate = pl_mix_gate_target(sources[si], 1, 1);
            render(m, in, out0, out1, PL_T_N, blocks[bi], gate);

            for (i = PL_T_LAT; i < PL_T_N; i++) {
                double e0 = fabs((double)out0[i] - (double)ref[i - PL_T_LAT]);
                double e1 = fabs((double)out1[i] - (double)ref[i - PL_T_LAT]);
                double e2 = fabs((double)out0[i] - (double)out1[i]);
                if (e0 > err) err = e0;
                if (e1 > err) err = e1;
                if (e2 > err) err = e2;
            }
            if (err > worst)
                worst = err;

            ok = (err <= 1e-6);
            if (!ok) {
                char buf[128];
                snprintf(buf, sizeof(buf),
                         "src=%d block=%d maxErr=%.3e (>1e-6)",
                         sources[si], blocks[bi], err);
                failures += report("M1", 0, buf);
            }
            pl_mix_destroy(&m);
        }
    }
    if (failures == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf),
                 "Dry==Eingang, beide Kanaele, 5 Quellen x 4 Bloecke, maxErr=%.3e",
                 worst);
        failures += report("M1", 1, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M2                                 */
/* ------------------------------------------------------------------ */

/* Dry wird nie gemutet (gateOpen = 0). */
static int test_m2(void)
{
    static float in[PL_T_N];
    static float ref[PL_T_N];
    static float drybuf[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    int failures = 0;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0xA5A5u, 0.5f);
    memcpy(ref, in, sizeof(in));

    /* a) dryWet=0, Gate zu -> Dry == Eingang (verzoegert). */
    {
        PL_Mix* m = make_mix(PL_T_LAT);
        int i;
        double err = 0.0;
        if (m == NULL) return 1;
        memcpy(drybuf, in, sizeof(drybuf));
        memset(out0, 0, sizeof(out0));
        memset(out1, 0, sizeof(out1));
        pl_mix_set_dry_wet(m, 0.0f);
        pl_mix_reset(m);
        render(m, drybuf, out0, out1, PL_T_N, 64, 0);
        for (i = PL_T_LAT; i < PL_T_N; i++) {
            double e = fabs((double)out0[i] - (double)ref[i - PL_T_LAT]);
            if (e > err) err = e;
        }
        {
            char buf[128];
            int ok = (err <= 1e-6);
            snprintf(buf, sizeof(buf),
                     "dryWet=0, gate=0: maxErr gegen Eingang=%.3e", err);
            failures += report("M2a", ok, buf);
        }
        pl_mix_destroy(&m);
    }

    /* b) dryWet=1, Gate zu -> Wet nach dem 10-ms-Fade still. */
    {
        PL_Mix* m = make_mix(PL_T_LAT);
        int i;
        double peak = 0.0;
        if (m == NULL) return 1;
        memcpy(drybuf, in, sizeof(drybuf));
        memcpy(out0, in, sizeof(out0));
        memcpy(out1, in, sizeof(out1));
        pl_mix_set_dry_wet(m, 1.0f);
        pl_mix_reset(m);
        render(m, drybuf, out0, out1, PL_T_N, 64, 0);
        for (i = PL_T_LAT + 1000; i < PL_T_N; i++) {
            double a = fabs((double)out0[i]);
            if (a > peak) peak = a;
        }
        {
            char buf[128];
            int ok = (peak <= 1e-6);
            snprintf(buf, sizeof(buf),
                     "dryWet=1, gate=0: peak nach Fade=%.3e (still)", peak);
            failures += report("M2b", ok, buf);
        }
        pl_mix_destroy(&m);
    }

    /* c) dryWet=0.5, Gate zu -> Dry bleibt zur Haelfte hoerbar. */
    {
        PL_Mix* m = make_mix(PL_T_LAT);
        int i;
        double err = 0.0;
        if (m == NULL) return 1;
        memcpy(drybuf, in, sizeof(drybuf));
        memset(out0, 0, sizeof(out0));
        memset(out1, 0, sizeof(out1));
        pl_mix_set_dry_wet(m, 0.5f);
        pl_mix_reset(m);
        render(m, drybuf, out0, out1, PL_T_N, 64, 0);
        for (i = PL_T_LAT; i < PL_T_N; i++) {
            double e = fabs((double)out0[i]
                            - 0.5 * (double)ref[i - PL_T_LAT]);
            if (e > err) err = e;
        }
        {
            char buf[128];
            int ok = (err <= 1e-6) && (err < 0.5 * 0.5);
            snprintf(buf, sizeof(buf),
                     "dryWet=0.5, gate=0: maxErr gegen 0.5*Dry=%.3e", err);
            failures += report("M2c", ok, buf);
        }
        pl_mix_destroy(&m);
    }

    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M3                                 */
/* ------------------------------------------------------------------ */

/* In-Place: io[0] == Dry-Zeiger, io[1] separat. */
static int test_m3(void)
{
    static float in[PL_T_N];
    static float ref[PL_T_N];
    static float out1[PL_T_N];
    int failures = 0;
    int i;
    double err = 0.0;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x3333u, 0.5f);
    memcpy(ref, in, sizeof(ref));
    memset(out1, 0, sizeof(out1));

    {
        PL_Mix* m = make_mix(PL_T_LAT);
        int pos = 0;
        const int block = 64;
        if (m == NULL) return 1;
        pl_mix_set_dry_wet(m, 0.0f);
        pl_mix_reset(m);

        /* in wird In-Place-Ausgang (io[0] == in); dryMono zeigt ebenfalls auf in. */
        while (pos < PL_T_N) {
            float* io[2];
            int len = block;
            if (len > PL_T_N - pos)
                len = PL_T_N - pos;
            io[0] = in + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
        pl_mix_destroy(&m);
    }

    for (i = PL_T_LAT; i < PL_T_N; i++) {
        double want = (double)ref[i - PL_T_LAT];
        double e0 = fabs((double)in[i] - want);
        double e1 = fabs((double)out1[i] - want);
        double e2 = fabs((double)in[i] - (double)out1[i]);
        if (e0 > err) err = e0;
        if (e1 > err) err = e1;
        if (e2 > err) err = e2;
    }
    {
        char buf[128];
        int ok = (err <= 1e-6);
        snprintf(buf, sizeof(buf),
                 "in-place io[0]==dry, out1 separat: maxErr=%.3e (kein 2x-Latenz)", err);
        failures += report("M3", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M4                                 */
/* ------------------------------------------------------------------ */

/* dryWet-Automatisierung 0->1->0. Konstante Signale (Dry=0.3, Wet=0.5),
 * damit die gemessene Differenz ausschliesslich aus der Koeffizienten-
 * Glaettung stammt (nicht aus der Signalform). */
static int test_m4(void)
{
    static float drybuf[8192];
    static float wetbuf[8192];
    static float out0[8192];
    static float out1[8192];
    double maxDelta = 0.0;
    double rms = 0.0;
    double ratio;
    int failures = 0;
    int pos;
    int block = 64;
    const int N = 8192;
    PL_Mix* m = make_mix(0);

    if (m == NULL) return 1;

    fill_const(drybuf, N, 0.3f);
    fill_const(wetbuf, N, 0.5f);
    memcpy(out0, wetbuf, sizeof(out0));
    memcpy(out1, wetbuf, sizeof(out1));

    pl_mix_set_dry_wet(m, 0.0f);
    pl_mix_reset(m);

    for (pos = 0; pos < N; pos += block) {
        float* io[2];
        int len = block;
        int gate = 1;
        if (len > N - pos)
            len = N - pos;

        /* 0 -> 1 -> 0 in Blockabschnitten. */
        if (pos == 2048)
            pl_mix_set_dry_wet(m, 1.0f);
        else if (pos == 4096)
            pl_mix_set_dry_wet(m, 0.0f);

        io[0] = out0 + pos;
        io[1] = out1 + pos;
        pl_mix_process_block(m, drybuf + pos, io, 2, len, gate);
    }

    pl_mix_destroy(&m);

    ratio = click_ratio(out0, 1, N, &maxDelta, &rms);
    {
        char buf[160];
        int ok = (ratio < 0.5);
        snprintf(buf, sizeof(buf),
                 "0->1->0: maxDelta=%.3e rms=%.3e ratio=%.4f (<0.5)",
                 maxDelta, rms, ratio);
        failures += report("M4", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M5                                 */
/* ------------------------------------------------------------------ */

/* Schnelles Oeffnen/Schliessen des Wet-Gates (alle 256 Samples). Wet konstant
 * 0.5, dryWet=1 -> die einzige Aenderung ist der Gate-Fade. */
static int test_m5(void)
{
    static float drybuf[8192];
    static float wetbuf[8192];
    static float out0[8192];
    static float out1[8192];
    double maxDelta = 0.0;
    double rms = 0.0;
    double ratio;
    int failures = 0;
    int pos;
    int block = 64;
    const int N = 8192;
    PL_Mix* m = make_mix(0);

    if (m == NULL) return 1;

    fill_const(drybuf, N, 0.0f);
    fill_const(wetbuf, N, 0.5f);
    memcpy(out0, wetbuf, sizeof(out0));
    memcpy(out1, wetbuf, sizeof(out1));

    pl_mix_set_dry_wet(m, 1.0f);
    pl_mix_reset(m);

    for (pos = 0; pos < N; pos += block) {
        float* io[2];
        int len = block;
        int gate;
        if (len > N - pos)
            len = N - pos;

        /* Gate alle 256 Samples umschalten. */
        gate = ((pos / 256) & 1) ? 1 : 0;

        io[0] = out0 + pos;
        io[1] = out1 + pos;
        pl_mix_process_block(m, drybuf + pos, io, 2, len, gate);
    }

    pl_mix_destroy(&m);

    ratio = click_ratio(out0, 1, N, &maxDelta, &rms);
    {
        char buf[160];
        int ok = (ratio < 0.5);
        snprintf(buf, sizeof(buf),
                 "Gate-Toggle 256: maxDelta=%.3e rms=%.3e ratio=%.4f (<0.5)",
                 maxDelta, rms, ratio);
        failures += report("M5", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M6                                 */
/* ------------------------------------------------------------------ */

/* Limiter: Wet mit Faktor 10 (plus NaN/Inf/1e30-Injektion). */
static int test_m6(void)
{
    static float in[2048];
    static float wetbuf[2048];
    static float out0[2048];
    static float out1[2048];
    double peak = 0.0;
    int failures = 0;
    int finite = 1;
    int i;
    const double ceiling = 0.96605;
    PL_Mix* m = make_mix(0);

    if (m == NULL) return 1;

    fill_noise(in, 2048, PL_T_SEED ^ 0x7777u, 0.5f);
    for (i = 0; i < 2048; i++)
        wetbuf[i] = 10.0f * in[i];

    /* Unendliche/Nicht-Zahlen und extreme Werte einspeisen. */
    wetbuf[100] = (float)INFINITY;
    wetbuf[101] = (float)NAN;
    wetbuf[102] = 1.0e30f;
    wetbuf[103] = -1.0e30f;

    memcpy(out0, wetbuf, sizeof(out0));
    memcpy(out1, wetbuf, sizeof(out1));

    pl_mix_set_dry_wet(m, 1.0f);
    pl_mix_reset(m);
    render(m, in, out0, out1, 2048, 64, 1);
    pl_mix_destroy(&m);

    for (i = 0; i < 2048; i++) {
        double a = fabs((double)out0[i]);
        if (!isfinite(out0[i]))
            finite = 0;
        if (a > peak)
            peak = a;
    }
    {
        char buf[160];
        int ok = finite && (peak <= ceiling + 1e-6);
        snprintf(buf, sizeof(buf),
                 "Faktor 10 + NaN/Inf/1e30: peak=%.7f (<=%.5f+1e-6), finite=%d",
                 peak, ceiling, finite);
        failures += report("M6", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                                 M7                                 */
/* ------------------------------------------------------------------ */

/* Tap-Wechsel 2176 -> 4224 -> 2176 mit smoothstep-Crossfade. Slow sine als
 * Signal, damit die Klick-Metrik aussagekraeftig bleibt. */
static int test_m7(void)
{
    static float in[12288];
    static float out0[12288];
    static float out1[12288];
    const int N1 = 4096;
    const int N2 = 4096;
    const int N3 = 4096;
    const int N = N1 + N2 + N3;
    const int fadeLen = (int)(0.015 * (double)PL_T_SR + 0.5); /* 720 */
    double err1 = 0.0;
    double err2 = 0.0;
    double err3 = 0.0;
    double maxDelta = 0.0;
    double rms = 0.0;
    double ratio;
    int failures = 0;
    int i;
    PL_Mix* m;

    fill_sine(in, N, 100.0f, 0.5f);
    memset(out0, 0, sizeof(out0));
    memset(out1, 0, sizeof(out1));

    m = make_mix(PL_T_LAT);
    if (m == NULL) return 1;
    pl_mix_set_dry_wet(m, 0.0f);
    pl_mix_reset(m);

    /* Phase 1: Latenz 2176. */
    render(m, in, out0, out1, N1, 64, 1);

    /* Phase 2: Wechsel auf 4224. */
    pl_mix_set_latency(m, PL_T_LAT2);
    {
        int pos = N1;
        while (pos < N1 + N2) {
            float* io[2];
            int len = 64;
            if (len > N1 + N2 - pos)
                len = N1 + N2 - pos;
            io[0] = out0 + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
    }

    /* Phase 3: zurueck auf 2176. */
    pl_mix_set_latency(m, PL_T_LAT);
    {
        int pos = N1 + N2;
        while (pos < N) {
            float* io[2];
            int len = 64;
            if (len > N - pos)
                len = N - pos;
            io[0] = out0 + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
    }

    pl_mix_destroy(&m);

    for (i = PL_T_LAT; i < N1; i++) {
        double e = fabs((double)out0[i] - (double)in[i - PL_T_LAT]);
        if (e > err1) err1 = e;
    }
    for (i = N1 + fadeLen + 80; i < N1 + N2; i++) {
        double e = fabs((double)out0[i] - (double)in[i - PL_T_LAT2]);
        if (e > err2) err2 = e;
    }
    for (i = N1 + N2 + fadeLen + 80; i < N; i++) {
        double e = fabs((double)out0[i] - (double)in[i - PL_T_LAT]);
        if (e > err3) err3 = e;
    }

    ratio = click_ratio(out0, PL_T_LAT + 100, N, &maxDelta, &rms);

    {
        char buf[200];
        int ok = (err1 <= 1e-6) && (err2 <= 1e-6) && (err3 <= 1e-6)
                 && (ratio < 0.5);
        snprintf(buf, sizeof(buf),
                 "Tap 2176->4224->2176: err(2176)=%.2e err(4224)=%.2e "
                 "err(zurueck)=%.2e ratio=%.4f (<0.5)",
                 err1, err2, err3, ratio);
        failures += report("M7", ok, buf);
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                   WP-92: Choir Tone (M8-M11)                       */
/* ------------------------------------------------------------------ */

#define PL_T_LONG_N   ( 48000 )

/* Pegel-Gewinn (dB) eines Sinus nach dem Wet-Bus-Shelf, gemessen nach dem
 * Einschwingen (0.25 s .. 1.0 s) relativ zum Eingang. dryWet = 1. */
static double measure_choir_gain(float freq, float bassDb, float airDb)
{
    static float dry[PL_T_LONG_N];
    static float wet[PL_T_LONG_N];
    static float out[PL_T_LONG_N];
    PL_Mix* m;
    int i, pos;
    double inSq = 0.0, outSq = 0.0;

    m = make_mix(0);
    if (m == NULL)
        return -1.0e9;
    pl_mix_set_dry_wet(m, 1.0f);
    pl_mix_set_choir_bass_db(m, bassDb);
    pl_mix_set_choir_air_db(m, airDb);
    pl_mix_reset(m);

    memset(dry, 0, sizeof(dry));
    fill_sine(wet, PL_T_LONG_N, freq, 0.1f);
    memcpy(out, wet, sizeof(out));

    pos = 0;
    while (pos < PL_T_LONG_N) {
        float* io[1];
        int len = 64;
        if (len > PL_T_LONG_N - pos)
            len = PL_T_LONG_N - pos;
        io[0] = out + pos;
        pl_mix_process_block(m, dry + pos, io, 1, len, 1);
        pos += len;
    }
    pl_mix_destroy(&m);

    for (i = PL_T_SR / 4; i < PL_T_LONG_N; ++i) {
        inSq  += (double)wet[i] * (double)wet[i];
        outSq += (double)out[i] * (double)out[i];
    }
    if (inSq <= 0.0)
        return -1.0e9;
    return 10.0 * log10(outSq / inSq);
}

/* M8: 0 dB auf beiden Shelves ist 100 % bit-identisch zum Bestand. */
static int test_m8(void)
{
    static float in[PL_T_N];
    static float outA[PL_T_N], outB[PL_T_N];
    static float chA[PL_T_N], chB[PL_T_N];
    PL_Mix* a;
    PL_Mix* b;
    int failures = 0;
    int same;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0xA8A8u, 0.2f);
    memcpy(outA, in, sizeof(outA));
    memcpy(outB, in, sizeof(outB));
    memcpy(chA, in, sizeof(chA));
    memcpy(chB, in, sizeof(chB));

    a = make_mix(0);
    b = make_mix(0);
    if (a == NULL || b == NULL) {
        pl_mix_destroy(&a);
        pl_mix_destroy(&b);
        return 1;
    }
    pl_mix_set_dry_wet(a, 1.0f);
    pl_mix_reset(a);

    /* Aufrufer setzt ausdruecklich beide Shelves auf 0 dB. */
    pl_mix_set_choir_bass_db(b, 0.0f);
    pl_mix_set_choir_air_db(b, 0.0f);
    pl_mix_set_dry_wet(b, 1.0f);
    pl_mix_reset(b);

    render(a, in, outA, chA, PL_T_N, 64, 1);
    render(b, in, outB, chB, PL_T_N, 64, 1);
    pl_mix_destroy(&a);
    pl_mix_destroy(&b);

    same = (memcmp(outA, outB, sizeof(outA)) == 0)
        && (memcmp(chA, chB, sizeof(chA)) == 0);

    {
        char buf[160];
        snprintf(buf, sizeof(buf),
                 "Choir 0/0 dB bit-identisch (memcmp=%s)",
                 same ? "gleich" : "ABWEICHUNG");
        failures += report("M8", same, buf);
    }
    return failures;
}

/* M9: Low-Shelf @ 150 Hz (+/-6 dB). */
static int test_m9(void)
{
    const double gBassUp = measure_choir_gain(60.0f, 6.0f, 0.0f);
    const double gHigh   = measure_choir_gain(4000.0f, 6.0f, 0.0f);
    const double gBassDn = measure_choir_gain(60.0f, -6.0f, 0.0f);
    int failures = 0;
    int ok = (gBassUp >= 5.5 && gBassUp <= 6.5)
          && (fabs(gHigh) <= 0.3)
          && (gBassDn <= -5.5 && gBassDn >= -6.5);

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "Low-Shelf: 60 Hz %+0.2f dB (Soll +6), 4 kHz %+0.2f dB "
                 "(|.|<=0.3), 60 Hz %+0.2f dB (Soll -6)",
                 gBassUp, gHigh, gBassDn);
        failures += report("M9", ok, buf);
    }
    return failures;
}

/* M10: High-Shelf @ 3500 Hz (-6 / +6 dB). */
static int test_m10(void)
{
    const double gHighDn = measure_choir_gain(10000.0f, 0.0f, -6.0f);
    const double gLow    = measure_choir_gain(150.0f, 0.0f, -6.0f);
    const double gHighUp = measure_choir_gain(10000.0f, 0.0f, 6.0f);
    int failures = 0;
    int ok = (gHighDn >= -6.5 && gHighDn <= -5.5)
          && (fabs(gLow) <= 0.3)
          && (gHighUp >= 5.5 && gHighUp <= 6.5);

    {
        char buf[220];
        snprintf(buf, sizeof(buf),
                 "High-Shelf: 10 kHz %+0.2f dB (Soll -6), 150 Hz %+0.2f dB "
                 "(|.|<=0.3), 10 kHz %+0.2f dB (Soll +6)",
                 gHighDn, gLow, gHighUp);
        failures += report("M10", ok, buf);
    }
    return failures;
}

/* M11: Nur Wet, 0 Samples Extra-Latenz, Sprung ohne NaN/Inf, RT-Guard. */
static int test_m11(void)
{
    static float in[PL_T_LONG_N];
    static float out[PL_T_LONG_N];
    static float ch2[PL_T_LONG_N];
    int failures = 0;

    /* (a) Dry bei dryWet = 0 bit-identisch, auch mit extremen Shelves. */
    {
        PL_Mix* m = make_mix(0);
        int same = 0;
        if (m != NULL) {
            fill_noise(in, PL_T_LONG_N, PL_T_SEED ^ 0x0D0Du, 0.5f);
            memcpy(out, in, sizeof(out));
            pl_mix_set_dry_wet(m, 0.0f);
            pl_mix_set_choir_bass_db(m, 12.0f);
            pl_mix_set_choir_air_db(m, -12.0f);
            pl_mix_reset(m);
            render(m, in, out, ch2, PL_T_LONG_N, 128, 1);
            pl_mix_destroy(&m);
            same = (memcmp(out, in, sizeof(out)) == 0);
        }
        {
            char buf[180];
            snprintf(buf, sizeof(buf),
                     "Dry bei 0 %% bit-identisch trotz +12/-12 dB (memcmp=%s)",
                     same ? "gleich" : "ABWEICHUNG");
            failures += report("M11a", same, buf);
        }
    }

    /* (b) Impuls: erster Ausgang am selben Sample (0 Samples Extra-Latenz). */
    {
        static float imp[512];
        static float outN[512], outS[512], chB[512];
        int iN = -1, iS = -1, i;
        PL_Mix* mn = make_mix(0);
        PL_Mix* ms = make_mix(0);
        int ok = 0;

        fill_const(imp, 512, 0.0f);
        imp[10] = 0.5f;
        if (mn != NULL && ms != NULL) {
            memcpy(outN, imp, sizeof(outN));
            memcpy(outS, imp, sizeof(outS));
            memcpy(chB, imp, sizeof(chB));
            pl_mix_set_dry_wet(mn, 1.0f);
            pl_mix_reset(mn);
            pl_mix_set_dry_wet(ms, 1.0f);
            pl_mix_set_choir_bass_db(ms, 12.0f);
            pl_mix_set_choir_air_db(ms, -12.0f);
            pl_mix_reset(ms);
            render(mn, imp, outN, chB, 512, 64, 1);
            render(ms, imp, outS, chB, 512, 64, 1);
            for (i = 0; i < 512; ++i) {
                if (iN < 0 && fabsf(outN[i]) > 1.0e-9f) iN = i;
                if (iS < 0 && fabsf(outS[i]) > 1.0e-9f) iS = i;
            }
            ok = (iN == 10 && iS == 10);
        }
        pl_mix_destroy(&mn);
        pl_mix_destroy(&ms);
        {
            char buf[200];
            snprintf(buf, sizeof(buf),
                     "Impuls-Latenz neutral=%d, Shelf=%d (Soll beide 10)",
                     iN, iS);
            failures += report("M11b", ok, buf);
        }
    }

    /* (c) Sprung -12 -> +12 dB: finit, kein Blowup, Ceiling haelt. */
    {
        static float sig[PL_T_N];
        static float dummy[PL_T_N];
        PL_Mix* m = make_mix(0);
        int i, finite = 1, pos;
        double maxAbs = 0.0;
        const double ceiling = 0.96606 + 1.0e-4;

        fill_noise(sig, PL_T_N, PL_T_SEED ^ 0x5A5Au, 0.1f);
        memcpy(out, sig, sizeof(sig));
        if (m != NULL) {
            pl_mix_set_dry_wet(m, 1.0f);
            pl_mix_set_choir_bass_db(m, -12.0f);
            pl_mix_set_choir_air_db(m, 12.0f);
            pl_mix_reset(m);
            pos = 0;
            while (pos < PL_T_N) {
                float* io[1];
                int len = 64;
                if (len > PL_T_N - pos)
                    len = PL_T_N - pos;
                if (pos == PL_T_N / 2) {
                    pl_mix_set_choir_bass_db(m, 12.0f);
                    pl_mix_set_choir_air_db(m, -12.0f);
                }
                io[0] = out + pos;
                pl_mix_process_block(m, dummy + pos, io, 1, len, 1);
                pos += len;
            }
            pl_mix_destroy(&m);
            for (i = 0; i < PL_T_N; ++i) {
                if (!isfinite(out[i]))
                    finite = 0;
                if (fabs((double)out[i]) > maxAbs)
                    maxAbs = fabs((double)out[i]);
            }
        }
        {
            char buf[200];
            int ok = finite && (maxAbs <= ceiling);
            snprintf(buf, sizeof(buf),
                     "dB-Sprung -12->+12: finit=%d, max|out|=%.5f (<=%.5f)",
                     finite, maxAbs, ceiling);
            failures += report("M11c", ok, buf);
        }
    }

    /* (d) RT-Guard mit aktiven Shelves: keine Allokation im Audio-Pfad. */
    {
        static float sig[PL_T_N];
        PL_Mix* m = make_mix(0);
        int violations = 0;
        if (m != NULL) {
            fill_noise(sig, PL_T_N, PL_T_SEED ^ 0x77u, 0.3f);
            memcpy(out, sig, sizeof(sig));
            pl_mix_set_dry_wet(m, 0.5f);
            pl_mix_set_choir_bass_db(m, 12.0f);
            pl_mix_set_choir_air_db(m, -12.0f);
            pl_mix_reset(m);

            pl_rt_guard_reset();
            pl_rt_guard_enter("pl_mix choir tone");
            {
                int pos = 0;
                while (pos < PL_T_N) {
                    float* io[2];
                    int len = 64;
                    if (len > PL_T_N - pos)
                        len = PL_T_N - pos;
                    io[0] = out + pos;
                    io[1] = ch2 + pos;
                    pl_mix_process_block(m, sig + pos, io, 2, len, 1);
                    pos += len;
                }
            }
            pl_rt_guard_exit();
            violations = pl_rt_guard_violation_count();
            pl_mix_destroy(&m);
        }
        {
            char buf[180];
            int ok = (violations == 0);
            snprintf(buf, sizeof(buf),
                     "Shelves im Audio-Pfad: %d Verstoss/Verstoesse", violations);
            failures += report("M11d", ok, buf);
        }
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*          M12: Reset mit aktivem EQ & Mid-Fade-Latenzwechsel        */
/* ------------------------------------------------------------------ */

static int test_m12(void)
{
    int failures = 0;

    /* (a) Reset bei Bass/Air = +6 dB hinterlaesst auf Stille exakte 0.0. */
    {
        static float sig[1024];
        static float zero[2048];
        static float out[2048];
        static float out2[2048];
        PL_Mix* m = make_mix(PL_T_LAT);
        int i, pos, exactZero = 1;

        fill_noise(sig, 1024, PL_T_SEED ^ 0x612u, 0.4f);
        memset(zero, 0, sizeof(zero));
        memset(out, 0, sizeof(out));
        memset(out2, 0, sizeof(out2));

        if (m != NULL) {
            pl_mix_set_dry_wet(m, 1.0f);
            pl_mix_set_choir_bass_db(m, 6.0f);
            pl_mix_set_choir_air_db(m, 6.0f);
            pl_mix_reset(m);
            /* Filterzustand mit Signal aufladen. */
            pos = 0;
            while (pos < 1024) {
                float* io[2];
                int len = 64;
                int k;
                if (len > 1024 - pos)
                    len = 1024 - pos;
                for (k = 0; k < len; ++k) {
                    out[pos + k] = sig[pos + k];
                    out2[pos + k] = sig[pos + k];
                }
                io[0] = out + pos;
                io[1] = out2 + pos;
                pl_mix_process_block(m, sig + pos, io, 2, len, 1);
                pos += len;
            }
            /* Reset muss z1/z2 der Shelves bedingungslos leeren. */
            pl_mix_reset(m);
            /* Stille rendern: Ausgang muss exakt 0.0 werden. */
            memset(out, 0, sizeof(out));
            memset(out2, 0, sizeof(out2));
            pos = 0;
            while (pos < 2048) {
                float* io[2];
                int len = 64;
                if (len > 2048 - pos)
                    len = 2048 - pos;
                io[0] = out + pos;
                io[1] = out2 + pos;
                pl_mix_process_block(m, zero + pos, io, 2, len, 1);
                pos += len;
            }
            for (i = 0; i < 2048; ++i) {
                if (out[i] != 0.0f || out2[i] != 0.0f) {
                    exactZero = 0;
                    break;
                }
            }
            pl_mix_destroy(&m);
        } else {
            exactZero = 0;
        }
        {
            char buf[180];
            snprintf(buf, sizeof(buf),
                     "Reset bei +6/+6 dB: Stille-Ausgang exakt 0.0 = %d",
                     exactZero);
            failures += report("M12a", exactZero, buf);
        }
    }

    /* (b) Latenzwechsel mitten im laufenden Tap-Fade: kein Sprung, letzte
     * Ziel-Latenz gewinnt. */
    {
        static float in[8192];
        static float out0[8192];
        static float out1[8192];
        const int N = 8192;
        const int N1 = 2048;
        const int mid = 100;
        const int lat3 = PL_T_LAT;
        double err = 0.0, maxDelta = 0.0, rms = 0.0, ratio;
        int pos, i;
        PL_Mix* m;

        fill_sine(in, N, 100.0f, 0.5f);
        memset(out0, 0, sizeof(out0));
        memset(out1, 0, sizeof(out1));
        m = make_mix(PL_T_LAT);
        if (m == NULL)
            return 1;
        pl_mix_set_dry_wet(m, 0.0f);
        pl_mix_reset(m);

        pos = 0;
        while (pos < N1) {
            float* io[2];
            int len = 64;
            if (len > N1 - pos)
                len = N1 - pos;
            io[0] = out0 + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
        pl_mix_set_latency(m, PL_T_LAT2);
        {
            int end = pos + mid;
            while (pos < end) {
                float* io[2];
                int len = 16;
                if (len > end - pos)
                    len = end - pos;
                io[0] = out0 + pos;
                io[1] = out1 + pos;
                pl_mix_process_block(m, in + pos, io, 2, len, 1);
                pos += len;
            }
        }
        /* Neuer Wunsch WAEHREND der erste Fade noch laeuft. */
        pl_mix_set_latency(m, lat3);
        while (pos < N) {
            float* io[2];
            int len = 64;
            if (len > N - pos)
                len = N - pos;
            io[0] = out0 + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
        pl_mix_destroy(&m);

        /* Nach beiden Fades (2*720 Samples) muss der Dry-Tap exakt lat3 sein. */
        for (i = N1 + 2 * 720 + 200; i < N; ++i) {
            double e = fabs((double)out0[i] - (double)in[i - lat3]);
            if (e > err) err = e;
        }
        ratio = click_ratio(out0, PL_T_LAT + 100, N, &maxDelta, &rms);
        {
            char buf[200];
            int ok = (err <= 1e-6) && (ratio < 0.5);
            snprintf(buf, sizeof(buf),
                     "Mid-Fade-Wechsel: err(letzte Latenz)=%.2e ratio=%.4f "
                     "(<0.5)", err, ratio);
            failures += report("M12b", ok, buf);
        }
    }
    return failures;
}

/* ------------------------------------------------------------------ */
/*                          RT-Guard-Durchlauf                        */
/* ------------------------------------------------------------------ */

/* Vollstaendige Verarbeitung innerhalb einer geschuetzten Region: keine
 * Allokation im Audio-Pfad. */
static int test_rt_guard(void)
{
    static float in[PL_T_N];
    static float out0[PL_T_N];
    static float out1[PL_T_N];
    int violations;
    int failures = 0;
    int mech;
    PL_Mix* m;

    fill_noise(in, PL_T_N, PL_T_SEED ^ 0x1F1Fu, 0.5f);
    memcpy(out0, in, sizeof(out0));
    memcpy(out1, in, sizeof(out1));

    m = make_mix(PL_T_LAT);
    if (m == NULL) return 1;
    pl_mix_set_dry_wet(m, 0.5f);
    pl_mix_reset(m);

    pl_rt_guard_reset();
    pl_rt_guard_enter("pl_mix process_block");
    {
        int pos = 0;
        const int block = 64;
        while (pos < PL_T_N) {
            float* io[2];
            int len = block;
            if (len > PL_T_N - pos)
                len = PL_T_N - pos;
            io[0] = out0 + pos;
            io[1] = out1 + pos;
            pl_mix_process_block(m, in + pos, io, 2, len, 1);
            pos += len;
        }
    }
    pl_rt_guard_exit();

    violations = pl_rt_guard_violation_count();
    mech = pl_rt_guard_mechanism_available();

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

int main(void)
{
    int failures = 0;

    printf("pl_mix-Tests (WP-24): SR=%d Hz, 2 Kanaele, Seed=0x%08X\n",
           PL_T_SR, (unsigned)PL_T_SEED);

    failures += test_m1();
    failures += test_m2();
    failures += test_m3();
    failures += test_m4();
    failures += test_m5();
    failures += test_m6();
    failures += test_m7();
    failures += test_m8();
    failures += test_m9();
    failures += test_m10();
    failures += test_m11();
    failures += test_m12();
    failures += test_rt_guard();

    if (failures == 0)
        printf("pl_mix: ALLE Tests PASS\n");
    else
        printf("pl_mix: %d Test(s) FAIL\n", failures);

    return (failures == 0) ? 0 : 1;
}
