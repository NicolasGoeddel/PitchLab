/*
 * PitchLab - Tiefe-Toene-Detektion V1/V2/V5
 *
 * Headless, ohne JUCE/SAF. Prueft die Zweipfad-Detektion:
 *   V1 Tiefe Toene: Sinus 30/40/55/80 Hz -> erkannte f0 innerhalb +/-10 cents.
 *   V2 Konvergenz: Tonwechsel 110 -> 40 Hz -> stabile Erkennung <= 150 ms.
 *   V5 Vocal-Fry-Naeherung: 45-Hz-Traeger mit 25-Hz-AM (60 % Tiefe,
 *      Huellkurve 0.4..1.0) -> >= 70 % voiced und keine Oktavspruenge
 *      > 12 Halbtoene. Eine volle 100-%-AM bis auf null ist der bekannte
 *      Grenzfall und wird bewusst nicht gefordert (siehe README/PARAMETERS).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"

#define SR      ( 48000 )
#define BLK     ( 256 )
#define PL_PI   ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

static void fill_sine(float* buf, int n, long long s0, double f)
{
    int i;
    for (i = 0; i < n; i++) {
        double t = (double)(s0 + i) / (double)SR;
        buf[i] = (float)(0.6 * sin(2.0 * PL_PI * f * t));
    }
}

static double cents(double measured, double target)
{
    return 1200.0 * (log(measured / target) / log(2.0));
}

/* V1 ----------------------------------------------------------------------- */
static void test_v1(void)
{
    static const double freqs[] = { 30.0, 40.0, 55.0, 80.0 };
    size_t k;

    for (k = 0; k < sizeof(freqs) / sizeof(freqs[0]); k++) {
        PL_PitchDetector* d = pl_pitch_detect_create();
        const long long total = (long long)(4.0 * (double)SR);
        const long long mStart = (long long)(2.5 * (double)SR);
        long long s = 0;
        float buf[BLK];
        double sumCents = 0.0;
        int nCents = 0, voiceless = 0;
        char detail[200];

        pl_pitch_detect_prepare(d, (double)SR);
        pl_pitch_detect_reset(d);
        pl_pitch_detect_setA4(d, 440.0f);
        pl_pitch_detect_setConfidenceGate(d, 0.7f);
        pl_pitch_detect_setThreshold(d, 0.15f);

        while (s < total) {
            int n = (total - s < BLK) ? (int)(total - s) : BLK;
            PL_PitchResult res;
            int framePos = 0;

            fill_sine(buf, n, s, freqs[k]);
            if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
                long long fs = s + framePos;
                if (fs >= mStart) {
                    if (res.voiced) {
                        sumCents += cents((double)res.f0, freqs[k]);
                        nCents++;
                    } else {
                        voiceless++;
                    }
                }
            }
            s += n;
        }

        {
            double mean = (nCents > 0) ? (sumCents / (double)nCents) : 9999.0;
            snprintf(detail, sizeof(detail),
                     "f=%.1f Hz, mean err=%.3f cents (%d voiced, %d unvoiced)",
                     freqs[k], mean, nCents, voiceless);
            check(nCents > 0 && fabs(mean) <= 10.0 && voiceless <= 2,
                  "V1 Tiefer Ton", detail);
        }
        pl_pitch_detect_destroy(&d);
    }
}

/* V2 ----------------------------------------------------------------------- */
static void test_v2(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long switchSample = (long long)(0.6 * (double)SR);
    const long long total = (long long)(1.6 * (double)SR);
    long long s = 0;
    int stableFrames = 0;
    long long convSample = -1;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        double f = (s < switchSample) ? 110.0 : 40.0;
        PL_PitchResult res;
        int framePos = 0;

        fill_sine(buf, n, s, f);
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= switchSample) {
                if (res.voiced && fabs(cents((double)res.f0, 40.0)) < 50.0) {
                    stableFrames++;
                    if (stableFrames >= 3 && convSample < 0)
                        convSample = fs;
                } else {
                    stableFrames = 0;
                }
            }
        }
        s += n;
        if (convSample >= 0 && s > convSample + (long long)(0.05 * (double)SR))
            break;
    }

    {
        double ms = (convSample >= 0)
                  ? ((double)(convSample - switchSample) / (double)SR * 1000.0)
                  : 9999.0;
        char detail[160];
        snprintf(detail, sizeof(detail), "Konvergenz 110->40 Hz nach %.1f ms", ms);
        check(convSample >= 0 && ms <= 150.0, "V2 Konvergenz", detail);
    }
    pl_pitch_detect_destroy(&d);
}

/* V5 ----------------------------------------------------------------------- */
static void test_v5(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long total = (long long)(4.0 * (double)SR);
    const long long mStart = (long long)(1.5 * (double)SR);
    long long s = 0;
    int totalFrames = 0, voicedFrames = 0, octJumps = 0;
    int havePrev = 0;
    double prevF0 = 0.0;
    float buf[BLK];
    char detail[220];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        int i, framePos = 0;
        PL_PitchResult res;

        for (i = 0; i < n; i++) {
            double t = (double)(s + i) / (double)SR;
            /* 25-Hz-AM, 60 % Tiefe: Huellkurve 0.4..1.0 (Vocal-Fry-Naeherung). */
            double am = 0.7 + 0.3 * sin(2.0 * PL_PI * 25.0 * t);
            buf[i] = (float)(0.6 * am * sin(2.0 * PL_PI * 45.0 * t));
        }
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= mStart) {
                totalFrames++;
                if (res.voiced) {
                    voicedFrames++;
                    if (havePrev) {
                        double st = 12.0 * log((double)res.f0 / prevF0) / log(2.0);
                        if (fabs(st) > 12.0)
                            octJumps++;
                    }
                    prevF0 = (double)res.f0;
                    havePrev = 1;
                }
            }
        }
        s += n;
    }

    {
        double ratio = (totalFrames > 0)
                     ? (double)voicedFrames / (double)totalFrames : 0.0;
        snprintf(detail, sizeof(detail),
                 "%d/%d voiced = %.1f%%, Oktavspruenge=%d",
                 voicedFrames, totalFrames, ratio * 100.0, octJumps);
        check(ratio >= 0.70 && octJumps == 0, "V5 Vocal-Fry-Naeherung", detail);
    }
    pl_pitch_detect_destroy(&d);
}

int main(void)
{
    printf("PitchLab Tiefe-Toene-Tests V1/V2/V5 (SR=%d)\n", SR);
    test_v1();
    test_v2();
    test_v5();
    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
