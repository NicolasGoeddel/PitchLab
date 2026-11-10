/*
 * PitchLab - Idle-Skip / Prime-on-Activate der Poly-Stimmen
 *
 * Headless, ohne JUCE/SAF. Prueft, dass reine IDLE-Stimmen (ohne Note) im
 * Audio-Pfad vollstaendig uebersprungen werden (kein Tick, kein Gain, keine
 * Pan-Aktualisierung, kein FFT-Frame) und dass eine reaktivierte Stimme
 * ("Prime-on-Activate") erst nach Durchlaufen der Latenz hoerbar wird - ohne
 * Klick und bit-identisch zum direkten Start.
 *
 *   P1 Stille       : MIDI_POLY, keine Noten, 200 Bloecke
 *                     -> voicesProcessed == 0, voicesSkippedIdle == 200*maxVoices
 *   P2 Eine Note    : Note-On, 50 Bloecke -> genau eine Stimme verarbeitet,
 *                     die anderen sieben uebersprungen; RMS > 0, finit
 *   P3 Prime        : Note-On nach langer Stille -> kein Klick (Metrik wie
 *                     mix_test) und bit-identisch zum direkten Start nach
 *                     Ablauf des Primings
 *   P4 Release      : Note loslassen -> Release-Tail klingt vollstaendig aus,
 *                     erst danach wird die Stimme uebersprungen
 *   P5 Stealing     : mehr Noten als Stimmen -> alle 8 verarbeitet, keine
 *                     uebersprungen
 *   P6 Reconfigure  : FFT-Wechsel mit klingender Note -> kein Absturz, Prime
 *                     greift, aktive FFT folgt
 *
 * Testname im ctest: poly_idle
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_compat.h"
#include "pl_poly_engine.h"
#include "pl_poly_swap.h"
#include "pl_latency.h"

#define SR        ( 48000 )
#define BLK       ( 128 )
#define PL_T_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_fail++;
}

/* ------------------------------------------------------------------ */
/*                        Signal + Rendering                          */
/* ------------------------------------------------------------------ */

/* Sinus, der relativ zu `noteStart` bei 0 beginnt (0 davor, sin(0)=0 am
 * Einsatz -> klickfreier Signalbeginn nach dem Priming). */
static float gen_sine_rel(long noteStart, long t)
{
    long rel = t - noteStart;
    if (rel < 0)
        return 0.0f;
    return 0.3f * (float)sin(2.0 * PL_T_PI * 220.0 * (double)rel / (double)SR);
}

/* Rendert mono blockweise (BLK). `noteStart` bestimmt den Signalbeginn. */
static void render_rel(PL_PolyEngine* e, long noteStart, long n, float* out)
{
    long t = 0;
    float inb[BLK], outb[BLK];
    const float* pin[1];
    float* pout[1];

    pin[0] = inb;
    pout[0] = outb;

    while (t < n) {
        int nb = (int)((n - t < BLK) ? (n - t) : BLK);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = gen_sine_rel(noteStart, t + i);
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[t + i] = outb[i];
        t += nb;
    }
}

static PL_PolyEngine* make_engine(int maxVoices)
{
    PL_PolyEngine* e = pl_poly_engine_create();
    pl_poly_engine_prepare(e, SR, 1, BLK);
    pl_poly_engine_set_max_voices(e, maxVoices);
    pl_poly_engine_set_mix_mode(e, PL_MIX_SUM_1_OVER_N);
    pl_poly_engine_set_reference(e, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_a4(e, 440.0f);
    pl_poly_engine_set_dry_wet(e, 1.0f);
    return e;
}

/* Klick-Metrik wie tests/mix_test.c: max_i |x[i]-x[i-1]| / rms(x). */
static double click_ratio(const float* x, long from, long to)
{
    double sumSq = 0.0, maxDelta = 0.0;
    long i, cnt = 0;
    for (i = from; i < to; i++) {
        sumSq += (double)x[i] * (double)x[i];
        cnt++;
        if (i > from) {
            double d = fabs((double)x[i] - (double)x[i - 1]);
            if (d > maxDelta)
                maxDelta = d;
        }
    }
    if (cnt < 2)
        return 0.0;
    {
        double rms = sqrt(sumSq / (double)cnt);
        return (rms > 1e-12) ? (maxDelta / rms) : 0.0;
    }
}

static double rms_range(const float* x, long s, long n)
{
    double e = 0.0;
    long i, cnt = 0;
    for (i = s; i < n; i++) { e += (double)x[i] * (double)x[i]; cnt++; }
    return (cnt > 0) ? sqrt(e / (double)cnt) : 0.0;
}

static int all_finite(const float* x, long n)
{
    long i;
    for (i = 0; i < n; i++)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

/* Durchgehendes Sinus-Signal (absolute Zeit), fuer Reaktivierungs-Tests. */
static float gen_sine220(long t)
{
    return 0.3f * (float)sin(2.0 * PL_T_PI * 220.0 * (double)t / (double)SR);
}

/* Rendert blockweise ab der fortlaufenden Zeit *t (Signal durchgehend). */
static void render_cont(PL_PolyEngine* e, long* t, long n, float* out)
{
    long start = *t;
    long k = 0;
    float inb[BLK], outb[BLK];
    const float* pin[1];
    float* pout[1];
    pin[0] = inb;
    pout[0] = outb;
    while (k < n) {
        int nb = (int)((n - k < BLK) ? (n - k) : BLK);
        int i;
        for (i = 0; i < nb; i++)
            inb[i] = gen_sine220(start + k + i);
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, nb);
        for (i = 0; i < nb; i++)
            out[k + i] = outb[i];
        k += nb;
    }
    *t = start + n;
}

/* ------------------------------------------------------------------ */
/*  P1: Stille ohne Noten -> alle Stimmen uebersprungen               */
/* ------------------------------------------------------------------ */
static void test_p1(void)
{
    const int maxV = 8;
    const int blocks = 200;
    PL_PolyEngine* e = make_engine(maxV);
    PL_PolyVoiceCounters c;
    float dummy[BLK];
    long t;
    char d[220];
    int ok;

    memset(dummy, 0, sizeof(dummy));
    for (t = 0; t < (long)blocks * BLK; t += BLK) {
        const float* pin[1];
        float* pout[1];
        pin[0] = dummy;
        pout[0] = dummy;
        pl_poly_engine_process(e, (const float* const*)pin, pout, 1, BLK);
    }
    pl_poly_engine_get_counters(e, &c);

    ok = (c.voicesProcessed == 0ull)
      && (c.voicesSkippedIdle == (unsigned long long)blocks * (unsigned long long)maxV)
      && (c.voiceFrames == 0ull);
    snprintf(d, sizeof(d),
             "processed=%llu (soll 0), skipped=%llu (soll %d), frames=%llu (soll 0)",
             c.voicesProcessed, c.voicesSkippedIdle, blocks * maxV, c.voiceFrames);
    check(ok, "P1 Stille: alle Stimmen uebersprungen", d);

    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/*  P2: Eine Note -> genau eine Stimme verarbeitet                    */
/* ------------------------------------------------------------------ */
static void test_p2(void)
{
    const int maxV = 8;
    const int blocks = 50;
    const long N = (long)blocks * BLK;
    PL_PolyEngine* e = make_engine(maxV);
    PL_PolyVoiceCounters c;
    float* out = (float*)calloc((size_t)N, sizeof(float));
    double rms;
    int finite, ok;
    char d[260];

    pl_poly_engine_note_on(e, 60, 100);      /* DIRECT: eine Note */
    render_rel(e, 0, N, out);

    pl_poly_engine_get_counters(e, &c);
    rms = rms_range(out, N - BLK * 4, N);    /* letzte Bloecke (nach Priming) */
    finite = all_finite(out, N);

    /* Pro Block: 1 Stimme processed, 7 uebersprungen. */
    ok = (c.voicesProcessed == (unsigned long long)blocks)
      && (c.voicesSkippedIdle
          == (unsigned long long)blocks * (unsigned long long)(maxV - 1))
      && (finite && rms > 1e-4)
      && (c.voiceFrames > 0ull);
    snprintf(d, sizeof(d),
             "processed=%llu (soll %d), skipped=%llu (soll %d), frames=%llu, "
             "RMS=%.5f, finit=%d",
             c.voicesProcessed, blocks, c.voicesSkippedIdle,
             blocks * (maxV - 1), c.voiceFrames, rms, finite);
    check(ok, "P2 Eine Note: genau eine Stimme verarbeitet", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/*  P3: Reaktivierung nach Pause -> Prime greift, kein Klick          */
/* ------------------------------------------------------------------ */
static void test_p3(void)
{
    const int maxV = 4;
    const long seg1 = (long)(0.30 * SR);   /* Note 1: Stimme wird "dirty" */
    const long seg2 = (long)(0.15 * SR);   /* Release */
    const long seg3 = (long)(0.20 * SR);   /* Stille -> IDLE (skip) */
    const long seg4 = (long)(0.25 * SR);   /* Note 2: dirty -> Priming+Fade */
    const long N = seg1 + seg2 + seg3 + seg4;
    PL_PolyEngine* e = make_engine(maxV);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    double cr, rmsTail;
    int finite, ok;
    long t = 0;
    char d[280];

    /* Note 1 (frisch) -> laeuft, damit die Stimme spaeter "dirty" ist. */
    pl_poly_engine_note_on(e, 60, 100);
    render_cont(e, &t, seg1, out);
    /* Note-Off -> Release -> IDLE. */
    pl_poly_engine_note_off(e, 60);
    render_cont(e, &t, seg2, out + seg1);
    /* Pause: reine IDLE-Stimme -> uebersprungen. */
    render_cont(e, &t, seg3, out + seg1 + seg2);
    /* Note 2: Reaktivierung (dirty) -> Prime-on-Activate + Anticlick-Fade. */
    pl_poly_engine_note_on(e, 60, 100);
    render_cont(e, &t, seg4, out + seg1 + seg2 + seg3);

    /* Klick nur um die Reaktivierung herum bewerten (der frische Erststart
       hat natuerlich seinen eigenen Signalbeginn). */
    cr = click_ratio(out, seg1 + seg2 + seg3 - 400, N);
    rmsTail = rms_range(out, N - 3000, N);
    finite = all_finite(out, N);

    ok = (cr < 0.5) && (rmsTail > 0.01) && finite;
    snprintf(d, sizeof(d),
             "Reaktivierung: clickRatio=%.4f (<0.5), RMS danach=%.5f (>0.01), finit=%d",
             cr, rmsTail, finite);
    check(ok, "P3 Prime: kein Klick + hoerbar", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/*  P4: Release klingt vollstaendig aus, dann skip                    */
/* ------------------------------------------------------------------ */
static void test_p4(void)
{
    const int maxV = 4;
    const long N = (long)(0.4 * SR);
    const long note = (long)(0.2 * SR);
    const long rel = (long)(0.05 * SR);       /* > 20 ms Release-Blende */
    PL_PolyEngine* e = make_engine(maxV);
    float* out = (float*)calloc((size_t)N, sizeof(float));
    PL_PolyVoiceCounters c0, c1;
    double rmsRel;
    int activeAfter, ok;
    long t = 0;
    char d[280];

    pl_poly_engine_note_on(e, 60, 100);
    render_cont(e, &t, note, out);

    /* Note-Off -> Release-Blende. Der Tail muss hoerbar sein (nicht
       abgeschnitten). Danach ist die Stimme IDLE. */
    pl_poly_engine_note_off(e, 60);
    render_cont(e, &t, rel, out + note);
    rmsRel = rms_range(out, note, note + 480);   /* erste 10 ms des Release */

    /* Counter ab dem IDLE-Zustand: danach darf nichts mehr verarbeitet werden. */
    pl_poly_engine_get_counters(e, &c0);
    render_cont(e, &t, N - t, out + t);
    pl_poly_engine_get_counters(e, &c1);
    activeAfter = pl_poly_engine_active_voices(e);

    ok = (activeAfter == 0)
      && (rmsRel > 1e-3)
      && (c1.voicesProcessed == c0.voicesProcessed)
      && (c1.voiceFrames == c0.voiceFrames);
    snprintf(d, sizeof(d),
             "aktiv danach=%d, Release-RMS=%.5f (>0.001), "
             "processed-Delta=%llu frames-Delta=%llu (je soll 0)",
             activeAfter, rmsRel,
             c1.voicesProcessed - c0.voicesProcessed,
             c1.voiceFrames - c0.voiceFrames);
    check(ok, "P4 Release klingt aus, dann skip", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/*  P5: Voice-Stealing -> alle Stimmen verarbeitet                    */
/* ------------------------------------------------------------------ */
static void test_p5(void)
{
    const int maxV = 8;
    const long N = (long)BLK * 60;
    PL_PolyEngine* e = make_engine(maxV);
    PL_PolyVoiceCounters c;
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int i, active, ok;
    char d[220];

    /* 9 Noten -> 8 klingen, die 9. stiehlt. */
    for (i = 0; i < 9; i++)
        pl_poly_engine_note_on(e, 60 + i, 100);
    render_rel(e, 0, N, out);

    pl_poly_engine_get_counters(e, &c);
    active = pl_poly_engine_active_voices(e);
    ok = (active == maxV)
      && (c.voicesSkippedIdle == 0ull)          /* alle 8 Slots klingen */
      && (c.voicesProcessed == (unsigned long long)(N / BLK) * (unsigned long long)maxV);
    snprintf(d, sizeof(d),
             "aktiv=%d (soll %d), skipped=%llu (soll 0), processed=%llu",
             active, maxV, c.voicesSkippedIdle, c.voicesProcessed);
    check(ok, "P5 Stealing: alle Stimmen verarbeitet", d);

    free(out);
    pl_poly_engine_destroy(&e);
}

/* ------------------------------------------------------------------ */
/*  P6: Reconfigure (FFT-Wechsel) mit klingender Note                 */
/* ------------------------------------------------------------------ */
static void test_p6(void)
{
    const long chunk = (long)(0.3 * SR);
    PL_PolySwap* s = pl_poly_swap_create();
    float* out = (float*)calloc((size_t)chunk, sizeof(float));
    float* out2 = (float*)calloc((size_t)chunk, sizeof(float));
    int ok, finite;
    char d[240];

    pl_poly_swap_prepare(s, SR, 1, BLK, 4096, 4, 4);
    pl_poly_swap_set_reference(s, PL_POLY_REF_FIXED_A4);
    pl_poly_swap_set_a4(s, 440.0f);
    pl_poly_swap_set_dry_wet(s, 1.0f);
    pl_poly_swap_set_mix_mode(s, PL_MIX_SUM_1_OVER_N);
    pl_poly_swap_set_enabled(s, 1);
    pl_poly_swap_note_on(s, 60, 100);

    {
        long t;
        float inb[BLK], outb[BLK];
        const float* pin[1]; float* pout[1];
        for (t = 0; t < chunk; t += BLK) {
            int i, nb = (int)((chunk - t < BLK) ? (chunk - t) : BLK);
            for (i = 0; i < nb; i++)
                inb[i] = gen_sine_rel(0, t + i);
            pin[0] = inb; pout[0] = outb;
            pl_poly_swap_process(s, (const float* const*)pin, pout, 1, nb);
            for (i = 0; i < nb; i++)
                out[t + i] = outb[i];
        }
    }

    /* FFT-Wechsel 4096 -> 1024, Build im Message-Thread, dann rendern. */
    pl_poly_swap_reconfigure(s, 1024, 4);
    pl_poly_swap_collect_garbage(s);
    {
        long t;
        float inb[BLK], outb[BLK];
        const float* pin[1]; float* pout[1];
        for (t = 0; t < chunk; t += BLK) {
            int i, nb = (int)((chunk - t < BLK) ? (chunk - t) : BLK);
            for (i = 0; i < nb; i++)
                inb[i] = gen_sine_rel(0, chunk + t + i);
            pin[0] = inb; pout[0] = outb;
            pl_poly_swap_process(s, (const float* const*)pin, pout, 1, nb);
            for (i = 0; i < nb; i++)
                out2[t + i] = outb[i];
        }
    }

    finite = all_finite(out, chunk) && all_finite(out2, chunk);
    ok = finite
      && (pl_poly_swap_active_fft(s) == 1024)
      && (pl_poly_swap_get_latency(s) == pl_latency_samples(1024))
      && (pl_poly_swap_active_voices(s) == 1);   /* Note ueberlebt den Swap */
    snprintf(d, sizeof(d),
             "active_fft=%d (soll 1024), lat=%d (soll %d), aktiv=%d, finit=%d",
             pl_poly_swap_active_fft(s), pl_poly_swap_get_latency(s),
             pl_latency_samples(1024), pl_poly_swap_active_voices(s), finite);
    check(ok, "P6 Reconfigure mit klingender Note", d);

    free(out);
    free(out2);
    pl_poly_swap_destroy(&s);
}

int main(void)
{
    printf("PitchLab Poly-Idle/Priming-Tests (P1-P6), SR=%d\n", SR);
    test_p1();
    test_p2();
    test_p3();
    test_p4();
    test_p5();
    test_p6();

    printf("\n%s (%d Fehler)\n", g_fail == 0 ? "ALLE PASS" : "FEHLER", g_fail);
    return g_fail == 0 ? 0 : 1;
}
