/*
 * PitchLab - WP-96 Detector Sync & Wet Attack Swell (DS1..DS10).
 *
 * Reines C11, headless. Prueft:
 *   DS1  Neutral-Bit-Identitaet (0 ms / 0 ms) fuer WSOLA und Vocoder.
 *   DS2  Eine Latenzquelle + smarte Motor-Grenze (WSOLA/PSOLA/Vocoder/192 kHz).
 *   DS3  Dry/Wet-Impulsausrichtung bei Detector Sync = 50 ms.
 *   DS4  Pitch-Transitions-Genauigkeit (synthetischer 2-Noten-Bass-Schritt).
 *   DS5  Wet Attack Swell: 0 Samples Extra-Latenz, Dry unberuehrt, Duck/Rampe,
 *        AUTO_AGC eingefroren, im nicht-detektorgetriebenen Modus Bypass.
 *   DS6  Live-Rekonfiguration ueber pl_poly_swap (0 -> 50 -> 0 ms).
 *   DS7  RT-Guard (0 Allokationen/Locks) und Determinismus.
 *   DS8  Auto-Ziel aus Profil/Pitch Min (analytisch + Instanz-Latenz).
 *   DS9  Modusabhaengige 0 ms in Free / Fixed Root und Live-Uebergaenge.
 *   DS10 Auto-Ziel folgt Profil/Pitch Min; Tracking Smoothing baut nicht neu.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_mix.h"
#include "pl_rt_guard.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"

#define DS_SR       ( 48000.0 )
#define DS_BLOCK    ( 128 )
#define DS_PI       ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

static long dmin(long a, long b) { return (a < b) ? a : b; }

/* ------------------------------------------------------------------ */
/*                        Engine-Helfer                               */
/* ------------------------------------------------------------------ */

static PL_PolyEngine* make_engine(int motor, int syncMs, float swellMs,
                                  int driven, float dryWet01, double sr,
                                  int fft, int osamp)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    if (e == NULL)
        return NULL;
    pl_poly_engine_set_motor(e, motor);
    pl_poly_engine_set_fft_size(e, fft, osamp);
    pl_poly_engine_set_max_voices(e, 1);
    pl_poly_engine_set_voice_ceiling(e, 1);
    pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_spread(e, 0.0f);
    pl_poly_engine_set_dry_wet(e, dryWet01);
    pl_poly_engine_set_reference(e, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_glide_ms(e, 0.0f);
    /* WP-96b: Der Manual-Regler wirkt nur im MANUAL-Modus. Direkte Engine-
     * Tests mit ms > 0 setzen deshalb MANUAL (Modusfreigabe bleibt Default 1). */
    pl_poly_engine_set_detector_sync_mode(
        e, (syncMs > 0) ? PL_POLY_SYNC_MANUAL : PL_POLY_SYNC_OFF);
    pl_poly_engine_set_detector_sync_ms(e, (float)syncMs);
    pl_poly_engine_set_wet_attack_swell_ms(e, swellMs);
    pl_poly_engine_set_detector_driven(e, driven);
    pl_poly_engine_prepare(e, sr, 1, DS_BLOCK);
    return e;
}

static void render(PL_PolyEngine* e, const float* in, float* out, long n)
{
    long t = 0;
    const float* pin[1];
    float* pout[1];
    while (t < n) {
        int nb = (int)dmin((long)DS_BLOCK, n - t);
        pin[0]  = in + t;
        pout[0] = out + t;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        t += nb;
    }
}

static void gen_sine(float* x, long n, double hz, double amp)
{
    long i;
    for (i = 0; i < n; i++)
        x[i] = (float)(amp * sin(2.0 * DS_PI * hz * (double)i / DS_SR));
}

static long first_onset(const float* x, long n)
{
    double pk = 0.0;
    long i;
    for (i = 0; i < n; i++) {
        const double a = fabs((double)x[i]);
        if (a > pk) pk = a;
    }
    if (pk <= 0.0)
        return -1;
    for (i = 0; i < n; i++)
        if (fabs((double)x[i]) > 0.01 * pk)
            return i;
    return -1;
}

static double rms_range(const float* x, long s, long e)
{
    double acc = 0.0;
    long i, cnt = 0;
    if (s < 0) s = 0;
    for (i = s; i < e; i++) { acc += (double)x[i] * (double)x[i]; cnt++; }
    return (cnt > 0) ? sqrt(acc / (double)cnt) : 0.0;
}

static double max_abs_delta(const float* x, long s, long e, double* peakOut)
{
    double worst = 0.0, pk = 0.0;
    long i;
    for (i = s < 0 ? 0 : s; i < e; i++) {
        double a = fabs((double)x[i]);
        if (a > pk) pk = a;
        if (i > 0) {
            double d = fabs((double)x[i] - (double)x[i - 1]);
            if (d > worst) worst = d;
        }
    }
    if (peakOut != NULL) *peakOut = pk;
    return worst;
}

static int all_finite(const float* x, long n)
{
    long i;
    for (i = 0; i < n; i++)
        if (!isfinite((double)x[i]))
            return 0;
    return 1;
}

static double semitone_err(double f, double target)
{
    if (f <= 0.0 || target <= 0.0)
        return 0.0;
    return fabs(12.0 * log(f / target) / log(2.0));
}

/* ------------------------------------------------------------------ */
/* DS1 - Neutral-Bit-Identitaet                                       */
/* ------------------------------------------------------------------ */

static int ds1_case(int motor)
{
    const long n = 4 * (long)DS_SR / 10;
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* a   = (float*)calloc((size_t)n, sizeof(float));
    float* b   = (float*)calloc((size_t)n, sizeof(float));
    PL_PolyEngine* ea;
    PL_PolyEngine* eb;
    int ok;

    gen_sine(in, n, 220.0, 0.3f);
    in[0] += 0.5f; /* Impuls fuer deterministische Anregung */

    /* A: frische Default-Engine ohne explizite WP-96-Setter. */
    ea = pl_poly_engine_create();
    pl_poly_engine_set_motor(ea, motor);
    pl_poly_engine_set_fft_size(ea, 4096, 4);
    pl_poly_engine_set_max_voices(ea, 1);
    pl_poly_engine_set_voice_ceiling(ea, 1);
    pl_poly_engine_set_mix_mode(ea, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_spread(ea, 0.0f);
    pl_poly_engine_set_dry_wet(ea, 1.0f);
    pl_poly_engine_set_reference(ea, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_detected_f0(ea, 220.0f, 1);
    pl_poly_engine_prepare(ea, DS_SR, 1, DS_BLOCK);
    pl_poly_engine_note_on(ea, 57, 100);

    /* B: explizit 0 ms / 0 ms / driven = 0. */
    eb = make_engine(motor, 0, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_detected_f0(eb, 220.0f, 1);
    pl_poly_engine_note_on(eb, 57, 100);

    render(ea, in, a, n);
    render(eb, in, b, n);
    ok = (memcmp(a, b, (size_t)n * sizeof(float)) == 0);

    pl_poly_engine_destroy(&ea);
    pl_poly_engine_destroy(&eb);
    free(in); free(a); free(b);
    return ok;
}

static void test_ds1(void)
{
    printf("\n-- DS1 Neutral-Bit-Identitaet (0 ms / 0 ms) --\n");
    check(ds1_case(PL_VOICE_MOTOR_WSOLA),
          "DS1a WSOLA 0 ms/0 ms bit-identisch", NULL);
    check(ds1_case(PL_VOICE_MOTOR_VOCODER),
          "DS1b Vocoder 0 ms/0 ms bit-identisch", NULL);
}

/* ------------------------------------------------------------------ */
/* DS2 - Eine Latenzquelle + smarte Motor-Grenze                     */
/* ------------------------------------------------------------------ */

static void test_ds2(void)
{
    PL_PolyEngine* e;
    int base, lat, extra;
    char det[128];

    printf("\n-- DS2 Latenzquelle und Motor-Grenze --\n");

    e = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    base = pl_poly_engine_get_latency(e);
    pl_poly_engine_destroy(&e);
    snprintf(det, sizeof det, "WSOLA base = %d", base);
    check(base == 1400, "DS2a WSOLA 0 ms -> 1400 Samples", det);

    e = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    lat = pl_poly_engine_get_latency(e);
    extra = pl_poly_engine_get_sync_delay_samples(e);
    snprintf(det, sizeof det, "lat=%d extra=%d", lat, extra);
    check(lat == 2400 && extra == 1000,
          "DS2b WSOLA 50 ms -> 2400 (exakt +1000)", det);
    pl_poly_engine_destroy(&e);

    e = make_engine(PL_VOICE_MOTOR_PSOLA, 50, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    lat = pl_poly_engine_get_latency(e);
    snprintf(det, sizeof det, "PSOLA lat=%d", lat);
    check(lat == 2400, "DS2c PSOLA 50 ms -> 2400 (Ziel exakt)", det);
    pl_poly_engine_destroy(&e);

    e = make_engine(PL_VOICE_MOTOR_VOCODER, 50, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    lat = pl_poly_engine_get_latency(e);
    extra = pl_poly_engine_get_sync_delay_samples(e);
    snprintf(det, sizeof det, "Vocoder lat=%d extra=%d", lat, extra);
    check(lat == 4224 && extra == 0,
          "DS2d Vocoder FFT=4096 50 ms -> 4224 (+0 Samples)", det);
    pl_poly_engine_destroy(&e);

    e = make_engine(PL_VOICE_MOTOR_WSOLA, 80, 0.0f, 0, 1.0f, 192000.0, 4096, 4);
    lat = pl_poly_engine_get_latency(e);
    snprintf(det, sizeof det, "192 kHz lat=%d max=%d", lat, PL_MIX_MAX_LATENCY);
    check(lat <= PL_MIX_MAX_LATENCY,
          "DS2e 192 kHz / 80 ms bleibt <= PL_MIX_MAX_LATENCY", det);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/* DS3 - Dry/Wet-Impulsausrichtung                                    */
/* ------------------------------------------------------------------ */

static void test_ds3(void)
{
    const long n = (long)DS_SR / 10;
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* dry = (float*)calloc((size_t)n, sizeof(float));
    float* wet = (float*)calloc((size_t)n, sizeof(float));
    PL_PolyEngine* ed;
    PL_PolyEngine* ew;
    long od, ow;
    char det[128];

    printf("\n-- DS3 Dry/Wet-Impulsausrichtung (Sync 50 ms) --\n");
    in[0] = 1.0f;

    ed = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 0.0f, 0, 0.0f, DS_SR, 4096, 4);
    ew = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 0.0f, 0, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_detected_f0(ew, 220.0f, 1);
    pl_poly_engine_note_on(ew, 57, 100);

    render(ed, in, dry, n);
    render(ew, in, wet, n);
    od = first_onset(dry, n);
    ow = first_onset(wet, n);

    snprintf(det, sizeof det, "dry=%ld wet=%ld (soll 2400)", od, ow);
    check(od >= 2396 && od <= 2404 && ow >= 2396 && ow <= 2404,
          "DS3 Dry- und Wet-Onset liegen bei 2400 +-4", det);

    pl_poly_engine_destroy(&ed);
    pl_poly_engine_destroy(&ew);
    free(in); free(dry); free(wet);
}

/* ------------------------------------------------------------------ */
/* DS4 - Pitch-Transitions-Genauigkeit                                */
/* ------------------------------------------------------------------ */

static double ds4_run(int syncMs, double* maxErrOut)
{
    const long n = (long)(1.0 * DS_SR);
    const long tNew = (long)(0.50 * DS_SR);   /* neue Note startet */
    const long gap = (long)(0.020 * DS_SR);   /* 20 ms Stille */
    const long detDelay = (long)(0.018 * DS_SR); /* Detektor braucht 18 ms */
    const double target = 130.8127826502993;  /* C3 */
    const double inNewHz = 110.0;
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    PL_PolyEngine* e;
    long t = 0;
    long syncExtra = 0;
    double maxErr = 0.0;
    int onsetSent = 0;
    const long audioStart = tNew + gap;

    /* Synthetischer Bass: 55 Hz -> 20 ms Stille -> 110 Hz. */
    {
        long i;
        for (i = 0; i < n; i++) {
            if (i < tNew) {
                in[i] = (float)(0.3 * sin(2.0 * DS_PI * 55.0
                                          * (double)i / DS_SR));
            } else if (i < audioStart) {
                in[i] = 0.0f;
            } else {
                in[i] = (float)(0.3 * sin(2.0 * DS_PI * inNewHz
                                          * (double)(i - audioStart) / DS_SR));
            }
        }
    }

    e = make_engine(PL_VOICE_MOTOR_WSOLA, syncMs, 0.0f, 0, 1.0f, DS_SR,
                    4096, 4);
    syncExtra = (long)pl_poly_engine_get_sync_delay_samples(e);
    pl_poly_engine_set_detected_f0(e, 55.0f, 1);
    pl_poly_engine_note_on(e, 48, 100);  /* C3 */

    while (t < n) {
        long nb = dmin(DS_BLOCK, n - t);
        if (t < tNew) {
            pl_poly_engine_set_detected_f0(e, 55.0f, 1);
        } else if (t < audioStart) {
            pl_poly_engine_set_detected_f0(e, 0.0f, 0);
        } else if (t < audioStart + detDelay) {
            pl_poly_engine_set_detected_f0(e, 55.0f, 1);
        } else {
            pl_poly_engine_set_detected_f0_ex(e, 110.0f, 1, onsetSent ? 0 : 1);
            onsetSent = 1;
        }
        render(e, in + t, out + t, nb);

        /* Die Engine verarbeitet im Block t das Eingangssample t - syncExtra
         * (syncRing). Genau dort wirkt der aktuelle Faktor. */
        if (t - syncExtra >= audioStart) {
            const double fac = (double)pl_poly_engine_voice_factor(e, 0);
            if (fac > 0.01) {
                const double outHz = inNewHz * fac;
                const double err = semitone_err(outHz, target);
                if (err > maxErr) maxErr = err;
            }
        }
        t += nb;
    }

    pl_poly_engine_destroy(&e);
    free(in); free(out);
    if (maxErrOut != NULL) *maxErrOut = maxErr;
    return maxErr;
}

static void test_ds4(void)
{
    double e0 = 0.0, e50 = 0.0;
    char det[128];

    printf("\n-- DS4 Pitch-Transition (synthetischer 2-Noten-Bass) --\n");
    ds4_run(0, &e0);
    ds4_run(50, &e50);
    snprintf(det, sizeof det, "maxErr 0 ms=%.2f st, 50 ms=%.2f st", e0, e50);
    check(e0 > 6.0 && e50 < 1.5,
          "DS4 Sync 50 ms entfernt den Falschton-Spike", det);
}

/* ------------------------------------------------------------------ */
/* DS5 - Wet Attack Swell                                             */
/* ------------------------------------------------------------------ */

static void test_ds5(void)
{
    const long n = (long)(0.5 * DS_SR);
    float* in  = (float*)calloc((size_t)n, sizeof(float));
    float* a   = (float*)calloc((size_t)n, sizeof(float));
    float* b   = (float*)calloc((size_t)n, sizeof(float));
    PL_PolyEngine* e;
    double before, after, restored, peak, delta, gain;
    char det[160];

    printf("\n-- DS5 Wet Attack Swell --\n");
    gen_sine(in, n, 220.0, 0.3f);

    /* a) 0 Samples Extra-Latenz. */
    e = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 20.0f, 1, 1.0f, DS_SR, 4096, 4);
    check(pl_poly_engine_get_latency(e) == 1400,
          "DS5a Swell 20 ms aendert die Latenz nicht (1400)", NULL);
    pl_poly_engine_destroy(&e);

    /* b) Dry bleibt bei 40 ms Swell bit-identisch. */
    {
        PL_PolyEngine* ea = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 0.0f, 1,
                                        0.0f, DS_SR, 4096, 4);
        PL_PolyEngine* eb = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 40.0f, 1,
                                        0.0f, DS_SR, 4096, 4);
        pl_poly_engine_set_detected_f0(ea, 220.0f, 1);
        pl_poly_engine_set_detected_f0(eb, 220.0f, 1);
        pl_poly_engine_note_on(ea, 57, 100);
        pl_poly_engine_note_on(eb, 57, 100);
        render(ea, in, a, n);
        render(eb, in, b, n);
        check(memcmp(a, b, (size_t)n * sizeof(float)) == 0,
              "DS5b Dry (dryWet=0) bit-identisch trotz Swell 40 ms", NULL);
        pl_poly_engine_destroy(&ea);
        pl_poly_engine_destroy(&eb);
    }

    /* c) Duck/Rampe im detektorgetriebenen Modus. */
    memset(a, 0, (size_t)n * sizeof(float));
    e = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 20.0f, 1, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_mix_mode(e, PL_MIX_AUTO_AGC);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_note_on(e, 57, 100);
    {
        const long warm = (long)(0.30 * DS_SR);
        const long duck = (long)(0.010 * DS_SR);
        long t = 0;
        while (t < warm) {
            render(e, in + t, a + t, dmin(DS_BLOCK, warm - t));
            t += DS_BLOCK;
        }
        before = rms_range(a, warm - 2048, warm);

        pl_poly_engine_set_detected_f0(e, 0.0f, 0);
        t = warm;
        while (t < warm + duck) {
            render(e, in + t, a + t, dmin(DS_BLOCK, warm + duck - t));
            t += DS_BLOCK;
        }
        /* Nur die letzten 256 Samples messen: das 1024er-Fenster wuerde
         * sonst die laute Zeit VOR dem Duck mitzaehlen. */
        after = rms_range(a, warm + duck - 256, warm + duck);
        delta = max_abs_delta(a, warm, warm + duck, &peak);
        gain  = (double)pl_poly_engine_agc_gain(e);

        pl_poly_engine_set_detected_f0(e, 220.0f, 1);
        t = warm + duck;
        while (t < warm + duck + (long)(0.080 * DS_SR)) {
            render(e, in + t, a + t, dmin(DS_BLOCK,
                                          warm + duck + (long)(0.080 * DS_SR) - t));
            t += DS_BLOCK;
        }
        restored = rms_range(a, t - 1024, t);

        snprintf(det, sizeof det,
                 "vor=%.4f nach=%.4f wieder=%.4f delta=%.4f peak=%.4f agc=%.3f",
                 before, after, restored, delta, peak, gain);
        check(before > 1.0e-3 && after < before * 0.0316,
              "DS5c Wet duckt in 10 ms auf < -30 dB", det);
        check(delta < 0.25 * (peak + 1.0e-9),
              "DS5d Duck ohne harte Klick-Spruenge", det);
        check(restored > 0.5 * before,
              "DS5e Wet rampt nach voiced wieder auf", det);
        check(fabs(gain - 1.0) < 0.15,
              "DS5f AUTO_AGC pumpt waehrend Duck nicht", det);
    }
    pl_poly_engine_destroy(&e);

    /* d) Nicht-detektorgetrieben: Wet bleibt bit-identisch. */
    {
        PL_PolyEngine* ea = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 0.0f, 0,
                                        1.0f, DS_SR, 4096, 4);
        PL_PolyEngine* eb = make_engine(PL_VOICE_MOTOR_WSOLA, 0, 40.0f, 0,
                                        1.0f, DS_SR, 4096, 4);
        pl_poly_engine_set_detected_f0(ea, 220.0f, 1);
        pl_poly_engine_set_detected_f0(eb, 220.0f, 1);
        pl_poly_engine_note_on(ea, 57, 100);
        pl_poly_engine_note_on(eb, 57, 100);
        memset(a, 0, (size_t)n * sizeof(float));
        memset(b, 0, (size_t)n * sizeof(float));
        render(ea, in, a, n);
        render(eb, in, b, n);
        check(memcmp(a, b, (size_t)n * sizeof(float)) == 0,
              "DS5g detDriven=0: Wet bit-identisch trotz Swell 40 ms", NULL);
        pl_poly_engine_destroy(&ea);
        pl_poly_engine_destroy(&eb);
    }

    free(in); free(a); free(b);
}

/* ------------------------------------------------------------------ */
/* DS6 - Live-Rekonfiguration ueber pl_poly_swap                      */
/* ------------------------------------------------------------------ */

static void test_ds6(void)
{
    PL_PolySwap* s = pl_poly_swap_create();
    float inb[DS_BLOCK], outb[DS_BLOCK];
    const float* pin[1];
    float* pout[1];
    int i, guard, latBefore, latAfter, latBack;
    int finiteOk = 1, clickOk = 1;
    float prev = 0.0f;
    char det[160];

    printf("\n-- DS6 Live-Rekonfiguration (0 -> 50 -> 0 ms) --\n");
    pl_poly_swap_set_motor(s, PL_VOICE_MOTOR_WSOLA);
    /* WP-96b: 50 ms wirkt nur im MANUAL-Modus. */
    pl_poly_swap_set_detector_sync_mode(s, PL_POLY_SYNC_MANUAL);
    pl_poly_swap_prepare(s, DS_SR, 1, DS_BLOCK, 4096, 4, 1);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_set_dry_wet(s, 1.0f);
    pl_poly_swap_set_reference(s, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_swap_set_detected_f0(s, 220.0f, 1);
    pl_poly_swap_note_on(s, 57, 100);

    pin[0] = inb; pout[0] = outb;
    for (i = 0; i < DS_BLOCK; i++) inb[i] = (float)(0.3 * sin(2.0 * DS_PI
        * 220.0 * (double)i / DS_SR));

    latBefore = pl_poly_swap_get_latency(s);
    pl_poly_swap_set_detector_sync_ms(s, 50.0f);
    check(pl_poly_swap_pending(s) != 0 && pl_poly_swap_get_latency(s) == latBefore,
          "DS6a 50 ms ist erst Wunsch; Latenz bleibt 1400", NULL);

    for (guard = 0; guard < 400; guard++) {
        pl_poly_swap_process(s, (const float* const*)pin, pout, 1, DS_BLOCK);
        if (!all_finite(outb, DS_BLOCK)) finiteOk = 0;
        for (i = 0; i < DS_BLOCK; i++) {
            if (fabs((double)(outb[i] - prev)) > 0.6) clickOk = 0;
            prev = outb[i];
        }
        pl_poly_swap_collect_garbage(s);
        if (pl_poly_swap_get_latency(s) == 2400 && !pl_poly_swap_pending(s))
            break;
    }
    latAfter = pl_poly_swap_get_latency(s);
    snprintf(det, sizeof det, "nach Aktivierung lat=%d", latAfter);
    check(latAfter == 2400, "DS6b Latenz wechselt erst nach Aktivierung auf 2400", det);

    pl_poly_swap_set_detector_sync_ms(s, 0.0f);
    for (guard = 0; guard < 400; guard++) {
        pl_poly_swap_process(s, (const float* const*)pin, pout, 1, DS_BLOCK);
        if (!all_finite(outb, DS_BLOCK)) finiteOk = 0;
        pl_poly_swap_collect_garbage(s);
        if (pl_poly_swap_get_latency(s) == 1400 && !pl_poly_swap_pending(s))
            break;
    }
    latBack = pl_poly_swap_get_latency(s);
    snprintf(det, sizeof det, "zurueck lat=%d finite=%d click=%d",
             latBack, finiteOk, clickOk);
    check(latBack == 1400, "DS6c Rueckschalten auf 0 ms -> 1400", det);
    check(finiteOk, "DS6d Ausgabe bleibt NaN/Inf-frei", det);
    check(clickOk, "DS6e keine harten Klicks waehrend des Swaps", det);

    pl_poly_swap_destroy(&s);
}

/* ------------------------------------------------------------------ */
/* DS7 - RT-Guard & Determinismus                                     */
/* ------------------------------------------------------------------ */

static void test_ds7(void)
{
    const long n = (long)DS_SR / 4;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* a  = (float*)calloc((size_t)n, sizeof(float));
    float* b  = (float*)calloc((size_t)n, sizeof(float));
    PL_PolyEngine* e;
    int violations;
    int mech = pl_rt_guard_mechanism_available();
    char det[160];

    printf("\n-- DS7 RT-Guard und Determinismus --\n");
    gen_sine(in, n, 220.0, 0.3f);

    e = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 20.0f, 1, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_note_on(e, 57, 100);

    pl_rt_guard_reset();
    pl_rt_guard_enter("WP-96 Detector Sync + Swell");
    render(e, in, a, n);
    pl_rt_guard_exit();
    violations = pl_rt_guard_violation_count();
    snprintf(det, sizeof det, "mechanism=%d violations=%d", mech, violations);
    check(violations == 0, "DS7a 0 Allokationen/Locks im Audio-Pfad", det);
    pl_poly_engine_destroy(&e);

    /* Zwei frische Engines, gleiche Konfiguration -> byte-identisch. */
    e = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 20.0f, 1, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_note_on(e, 57, 100);
    render(e, in, a, n);
    pl_poly_engine_destroy(&e);

    e = make_engine(PL_VOICE_MOTOR_WSOLA, 50, 20.0f, 1, 1.0f, DS_SR, 4096, 4);
    pl_poly_engine_set_detected_f0(e, 220.0f, 1);
    pl_poly_engine_note_on(e, 57, 100);
    render(e, in, b, n);
    pl_poly_engine_destroy(&e);

    check(memcmp(a, b, (size_t)n * sizeof(float)) == 0,
          "DS7b Determinismus: zwei Laeufe byte-identisch", NULL);

    free(in); free(a); free(b);
}

/* ------------------------------------------------------------------ */
/* DS8..DS10 - Mode-aware Auto/Manual ueber PL_Instance               */
/* ------------------------------------------------------------------ */

static void ds_block_defaults(PL_ParamBlock* b)
{
    int i;
    memset(b, 0, sizeof(*b));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
}

static PL_Instance* ds_make_instance(const PL_ParamBlock* b)
{
    PL_Instance* inst = pl_instance_create();
    if (inst == NULL)
        return NULL;
    if (pl_instance_prepare(inst, DS_SR, DS_BLOCK, 1, 1, b) != 0) {
        pl_instance_destroy(&inst);
        return NULL;
    }
    return inst;
}

/* Treibt Build/Priming/Crossfade fuer eine feste Anzahl Bloecke. Der
 * Block-Snapshot wird aus dem aktuellen Parameter-Spiegel gebaut, damit die
 * modusabhaengige Poly-Aktivierung genauso laeuft wie im Host. */
static void ds_pump(PL_Instance* inst, int blocks)
{
    const float* pin[1];
    float* pout[1];
    float inb[DS_BLOCK], outb[DS_BLOCK];
    PL_MidiOutEvent outEv[4];
    PL_InstanceState st;
    PL_ParamBlock blk;
    int i, guard, nOut;

    for (i = 0; i < DS_BLOCK; ++i)
        inb[i] = (float)(0.2 * sin(2.0 * DS_PI * 110.0 * (double)i / DS_SR));
    pin[0] = inb;
    pout[0] = outb;

    for (guard = 0; guard < blocks; ++guard) {
        pl_instance_state_get(inst, &st);
        for (i = 0; i < PL_PARAM_COUNT; ++i)
            blk.value[i] = st.param[i];
        blk.generation = (unsigned)guard + 1u;
        pl_instance_begin_block(inst, &blk);
        nOut = 0;
        pl_instance_process(inst, (const float* const*)pin, pout, 1, 1,
                            DS_BLOCK, NULL, 0, outEv, 4, &nOut);
        pl_instance_service(inst);
    }
}

static int ds_near(float a, float b)
{
    return fabsf(a - b) < 0.001f;
}

static void test_ds8(void)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    int lat;
    char det[128];

    printf("\n-- DS8 Auto-Ziel aus Verfahren/Profil/Pitch Min --\n");

    /* WP-97 Option A: Legacy-YIN behaelt die exakten WP-96b-Werte 35/54/52. */
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                  PL_DETECT_PROFILE_VOCAL, 60.0f),
                  52.0f),
          "DS8a YIN Vocal 60 Hz -> 52 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                  PL_DETECT_PROFILE_BASS, 25.0f),
                  54.0f),
          "DS8b YIN Bass 25 Hz -> 54 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN,
                                                  PL_DETECT_PROFILE_VOCAL, 350.0f),
                  35.0f),
          "DS8c YIN Vocal 350 Hz -> 35 ms", NULL);
    /* WP-97: YIN Fast: 44/40/28 ms. */
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                  PL_DETECT_PROFILE_VOCAL, 60.0f),
                  44.0f),
          "DS8f YIN Fast Vocal 60 Hz -> 44 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                  PL_DETECT_PROFILE_BASS, 25.0f),
                  40.0f),
          "DS8g YIN Fast Bass 25 Hz -> 40 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_YIN_FAST,
                                                  PL_DETECT_PROFILE_VOCAL, 350.0f),
                  28.0f),
          "DS8h YIN Fast Vocal 350 Hz -> 28 ms", NULL);
    /* WP-97: MPM: 36/44/24 ms. */
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                  PL_DETECT_PROFILE_VOCAL, 60.0f),
                  36.0f),
          "DS8i MPM Vocal 60 Hz -> 36 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                  PL_DETECT_PROFILE_BASS, 25.0f),
                  44.0f),
          "DS8j MPM Bass 25 Hz -> 44 ms", NULL);
    check(ds_near(pl_pitch_detect_nominal_sync_ms(PL_DETECT_ALGO_MPM,
                                                  PL_DETECT_PROFILE_VOCAL, 350.0f),
                  24.0f),
          "DS8k MPM Vocal 350 Hz -> 24 ms", NULL);

    /* WSOLA 48 kHz, Auto, Bass/25 Hz, YIN -> Ziel 54 ms = 2592. */
    ds_block_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR]      = 3.0f; /* WSOLA */
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_BASS;
    b.value[PL_PARAM_PITCH_MIN_HZ]      = 25.0f;
    b.value[PL_PARAM_PITCH_DETECTOR]    = (float)PL_DETECT_ALGO_YIN;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE]= (float)PL_POLY_SYNC_AUTO;
    inst = ds_make_instance(&b);
    if (inst == NULL) {
        check(0, "DS8d Instanz angelegt", NULL);
        return;
    }
    ds_pump(inst, 400);
    lat = pl_instance_latency(inst);
    snprintf(det, sizeof det, "WSOLA Auto Bass YIN lat=%d", lat);
    check(lat == 2592, "DS8d WSOLA Auto Bass 25 Hz YIN -> 2592 (54 ms)", det);

    /* Live-Umschaltung YIN -> YIN Fast -> MPM im Auto-Modus (Bass 25 Hz):
     * YIN 54 ms = 2592, YIN Fast 40 ms = 1920, MPM 44 ms = 2112. */
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_YIN_FAST);
    ds_pump(inst, 400);
    lat = pl_instance_latency(inst);
    check(lat == 1920, "DS8l Umschaltung YIN Fast Auto Bass -> 1920 (40 ms)", NULL);
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_MPM);
    ds_pump(inst, 400);
    lat = pl_instance_latency(inst);
    check(lat == 2112, "DS8m Umschaltung MPM Auto Bass -> 2112 (44 ms)", NULL);
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_YIN);
    ds_pump(inst, 400);
    lat = pl_instance_latency(inst);
    check(lat == 2592, "DS8n Umschaltung zurueck auf YIN -> 2592 (54 ms)", NULL);
    pl_instance_destroy(&inst);

    /* Phase Vocoder FFT=4096: Grundlatenz 4224 > Ziel -> 0 Extra-Samples. */
    ds_block_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR]      = 0.0f; /* Phase Vocoder */
    b.value[PL_PARAM_FFT_SIZE]          = 2.0f; /* 4096 */
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_BASS;
    b.value[PL_PARAM_PITCH_MIN_HZ]      = 25.0f;
    b.value[PL_PARAM_PITCH_DETECTOR]    = (float)PL_DETECT_ALGO_YIN;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE]= (float)PL_POLY_SYNC_AUTO;
    inst = ds_make_instance(&b);
    if (inst == NULL) {
        check(0, "DS8e Instanz angelegt", NULL);
        return;
    }
    ds_pump(inst, 400);
    lat = pl_instance_latency(inst);
    snprintf(det, sizeof det, "Vocoder Auto Bass lat=%d", lat);
    check(lat == 4224, "DS8e Vocoder FFT=4096 Auto -> 4224 (+0 Samples)", det);
    pl_instance_destroy(&inst);
}

static void test_ds9(void)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    int latFree, latScale, latFixed, latTarget, latBack;
    char det[160];

    printf("\n-- DS9 Modusabhaengige 0 ms in Free / Fixed Root / Fixed Stack --\n");

    ds_block_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR]      = 3.0f; /* WSOLA */
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)PL_SRC_FREE;
    b.value[PL_PARAM_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_BASS;
    b.value[PL_PARAM_PITCH_MIN_HZ]      = 25.0f;
    b.value[PL_PARAM_PITCH_DETECTOR]    = (float)PL_DETECT_ALGO_YIN;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE]= (float)PL_POLY_SYNC_AUTO;
    inst = ds_make_instance(&b);
    if (inst == NULL) {
        check(0, "DS9 Instanz angelegt", NULL);
        return;
    }
    ds_pump(inst, 400);
    latFree = pl_instance_latency(inst);
    check(latFree == 1400, "DS9a Free -> 1400 (0 ms Extra)", NULL);

    pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                          (double)PL_SRC_HARMONY_SCALE);
    ds_pump(inst, 400);
    latScale = pl_instance_latency(inst);
    check(latScale == 2592, "DS9b Scale -> 2592 (Auto Bass YIN)", NULL);

    pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                          (double)PL_SRC_MIDI_POLY);
    pl_instance_set_param(inst, PL_PARAM_PITCH_REFERENCE,
                          (double)PL_REF_FIXED_A4);
    ds_pump(inst, 400);
    latFixed = pl_instance_latency(inst);
    check(latFixed == 1400, "DS9c MIDI Poly + Fixed Root -> 1400", NULL);

    pl_instance_set_param(inst, PL_PARAM_PITCH_REFERENCE,
                          (double)PL_REF_SNAP_TO_NOTE);
    ds_pump(inst, 400);
    latTarget = pl_instance_latency(inst);
    check(latTarget == 2592, "DS9d MIDI Poly + Target Note -> 2592", NULL);

    /* WP-99: Fixed Stack ist audio-getrieben und braucht keinen Detektor ->
     * Auto liefert exakt 0 ms Extra-Latenz, auch im Bass-Profil. */
    pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE,
                          (double)PL_SRC_FIXED_STACK);
    ds_pump(inst, 400);
    {
        const int latStack = pl_instance_latency(inst);
        snprintf(det, sizeof det, "Fixed Stack Auto Bass lat=%d", latStack);
        check(latStack == 1400, "DS9f Fixed Stack -> 1400 (0 ms Extra)", det);
    }

    pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, (double)PL_SRC_FREE);
    ds_pump(inst, 400);
    latBack = pl_instance_latency(inst);
    snprintf(det, sizeof det, "free=%d scale=%d fixed=%d target=%d back=%d",
             latFree, latScale, latFixed, latTarget, latBack);
    check(latBack == 1400, "DS9e zurueck nach Free -> 1400", det);
    pl_instance_destroy(&inst);
}

static void test_ds10(void)
{
    PL_ParamBlock b;
    PL_Instance* inst;
    PL_InstanceState st;
    int latVocal, latBass, latTrack;
    unsigned buildsBefore, buildsAfter;
    char det[160];

    printf("\n-- DS10 Auto folgt Profil/Pitch Min; Smoothing baut nicht neu --\n");

    ds_block_defaults(&b);
    b.value[PL_PARAM_ENGINE_MOTOR]      = 3.0f; /* WSOLA */
    b.value[PL_PARAM_PITCH_SOURCE]      = (float)PL_SRC_HARMONY_SCALE;
    b.value[PL_PARAM_DETECTION_PROFILE] = (float)PL_DETECT_PROFILE_VOCAL;
    b.value[PL_PARAM_PITCH_MIN_HZ]      = 60.0f;
    b.value[PL_PARAM_PITCH_DETECTOR]    = (float)PL_DETECT_ALGO_YIN;
    b.value[PL_PARAM_DETECTOR_SYNC_MODE]= (float)PL_POLY_SYNC_AUTO;
    inst = ds_make_instance(&b);
    if (inst == NULL) {
        check(0, "DS10 Instanz angelegt", NULL);
        return;
    }
    ds_pump(inst, 400);
    latVocal = pl_instance_latency(inst);
    check(latVocal == 2496, "DS10a Vocal Auto -> 2496 (52 ms YIN)", NULL);

    /* WP-97: Live-Umschaltung YIN -> YIN Fast -> MPM bei Vocal/60 Hz. */
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_YIN_FAST);
    ds_pump(inst, 400);
    check(pl_instance_latency(inst) == 2112,
          "DS10e YIN Fast Vocal Auto -> 2112 (44 ms)", NULL);
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_MPM);
    ds_pump(inst, 400);
    check(pl_instance_latency(inst) == 1728,
          "DS10f MPM Vocal Auto -> 1728 (36 ms)", NULL);
    pl_instance_set_param(inst, PL_PARAM_PITCH_DETECTOR,
                          (double)PL_DETECT_ALGO_YIN);
    ds_pump(inst, 400);
    check(pl_instance_latency(inst) == 2496,
          "DS10g zurueck auf YIN -> 2496 (52 ms)", NULL);

    pl_instance_set_param(inst, PL_PARAM_DETECTION_PROFILE,
                          (double)PL_DETECT_PROFILE_BASS);
    pl_instance_set_param(inst, PL_PARAM_PITCH_MIN_HZ, 25.0);
    ds_pump(inst, 400);
    latBass = pl_instance_latency(inst);
    check(latBass == 2592, "DS10b Profilwechsel -> 2592 (54 ms YIN)", NULL);

    pl_instance_state_get(inst, &st);
    buildsBefore = st.polyBuildCount;
    latTrack = pl_instance_latency(inst);

    /* Tracking Smoothing ist automatisierbar und darf NIE einen Rebuild oder
     * eine Latenzaenderung ausloesen. */
    pl_instance_set_param(inst, PL_PARAM_TRACKING_RESPONSIVENESS, 2.5);
    ds_pump(inst, 60);
    pl_instance_state_get(inst, &st);
    buildsAfter = st.polyBuildCount;
    snprintf(det, sizeof det, "vocal=%d bass=%d builds %u->%u lat=%d->%d",
             latVocal, latBass, buildsBefore, buildsAfter, latTrack,
             pl_instance_latency(inst));
    check(buildsAfter == buildsBefore,
          "DS10c Tracking Smoothing loest keinen Rebuild aus", det);
    check(pl_instance_latency(inst) == latTrack,
          "DS10d Tracking Smoothing aendert die Latenz nicht", det);
    pl_instance_destroy(&inst);
}

int main(void)
{
    printf("PitchLab WP-96 Detector Sync & Wet Attack Swell (DS1..DS10)\n");
    test_ds1();
    test_ds2();
    test_ds3();
    test_ds4();
    test_ds5();
    test_ds6();
    test_ds7();
    test_ds8();
    test_ds9();
    test_ds10();

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
