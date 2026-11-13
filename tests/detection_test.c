/*
 * PitchLab - Detection-Tests D1..D5 (Meilenstein P3)
 *
 * Headless, ohne JUCE. Fuehrt synthetische Signale durch den Detektor
 * (und fuer D4/D5 zusaetzlich durch die MIDI-Out-Zustandsmaschine).
 *
 *   D1 Genauigkeit: Sinus 100/220/440/1000 Hz -> +/-5 cents
 *   D2 Oktavfehler: Sinus + Saegezahn 55..1200 Hz -> Rate < 1 %
 *   D3 Konvergenz: 220 -> 440 Hz Wechsel -> stabil < 100 ms
 *   D4 Unvoiced: Rauschen + Stille -> kein Note-On
 *   D5 Vibrato: 5 Hz / +/-50 cents -> max. 1 Note-On
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_pitch_detect.h"
#include "pl_midi_out.h"

#define SR           ( 48000 )
#define BLK          ( 256 )
#define PL_PI        ( 3.14159265358979323846 )

static int g_failures = 0;

static void check(int cond, const char* name, const char* detail)
{
    printf("[%s] %s%s%s\n", cond ? "PASS" : "FAIL", name,
           detail ? " : " : "", detail ? detail : "");
    if (!cond)
        g_failures++;
}

static void fill_tone(float* buf, int n, long long s0, double f, int wave)
{
    int i;
    for (i = 0; i < n; i++) {
        double t = (double)(s0 + i) / (double)SR;
        double v;
        if (wave == 0) {
            v = sin(2.0 * PL_PI * f * t);
        } else {
            int k;
            int K = (int)(8000.0 / f);
            double norm = 0.0;
            v = 0.0;
            if (K < 1) K = 1;
            if (K > 48) K = 48;
            for (k = 1; k <= K; k++) {
                v += sin(2.0 * PL_PI * (double)k * f * t) / (double)k;
                norm += 1.0 / (double)k;
            }
            v = (norm > 0.0) ? (v / norm) : 0.0;
        }
        buf[i] = (float)(0.6 * v);
    }
}

typedef struct {
    double sumCents;
    int    centsCount;
    int    totalFrames;
    int    octaveErrors;
    int    voicedFrames;
} Stats;

/* Fester Ton (Sinus/Saegezahn) fuer 'seconds'; Messung ab 'measureFrom'. */
static void run_tone(double f, int wave, double seconds, double measureFrom, Stats* st)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    long long total = (long long)(seconds * (double)SR);
    long long mStart = (long long)(measureFrom * (double)SR);
    long long s = 0;
    float buf[BLK];

    memset(st, 0, sizeof(*st));
    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);
    pl_pitch_detect_setConfidenceGate(d, 0.7f);
    pl_pitch_detect_setThreshold(d, 0.15f);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;

        fill_tone(buf, n, s, f, wave);
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= mStart) {
                st->totalFrames++;
                if (res.voiced) {
                    double cents = 1200.0 * (log((double)res.f0 / f) / log(2.0));
                    st->voicedFrames++;
                    st->sumCents += cents;
                    st->centsCount++;
                    if (fabs(cents) > 950.0)
                        st->octaveErrors++;
                } else {
                    st->octaveErrors++;   /* unvoiced = Fehlframe */
                }
            }
        }
        s += n;
    }
    pl_pitch_detect_destroy(&d);
}

/* D1 ----------------------------------------------------------------------- */
static void test_d1(void)
{
    static const double freqs[] = { 100.0, 220.0, 440.0, 1000.0 };
    size_t k;

    for (k = 0; k < sizeof(freqs) / sizeof(freqs[0]); k++) {
        Stats st;
        double mean, err;
        char detail[160];

        run_tone(freqs[k], 0, 1.6, 1.0, &st);
        mean = (st.centsCount > 0) ? (st.sumCents / (double)st.centsCount) : 9999.0;
        err = fabs(mean);
        snprintf(detail, sizeof(detail),
                 "f=%.1f Hz, mean err=%.3f cents (%d frames)", freqs[k], err, st.centsCount);
        check(st.centsCount > 0 && err < 5.0, "D1 Genauigkeit", detail);
    }
}

/* D2 ----------------------------------------------------------------------- */
static void test_d2(void)
{
    static const double freqs[] = { 55.0, 73.42, 110.0, 164.81, 220.0,
                                    329.63, 440.0, 659.25, 880.0, 1100.0 };
    static const int waves[] = { 0, 1 };
    int w;
    int totalFrames = 0, totalErrors = 0;

    for (w = 0; w < 2; w++) {
        size_t k;
        for (k = 0; k < sizeof(freqs) / sizeof(freqs[0]); k++) {
            Stats st;
            run_tone(freqs[k], waves[w], 1.4, 0.8, &st);
            totalFrames += st.totalFrames;
            totalErrors += st.octaveErrors;
        }
    }

    {
        double rate = (totalFrames > 0) ? (double)totalErrors / (double)totalFrames : 1.0;
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "Oktavfehler %d/%d = %.3f %%", totalErrors, totalFrames, rate * 100.0);
        check(rate < 0.01, "D2 Oktavfehler", detail);
    }
}

/* D3 ----------------------------------------------------------------------- */
static void test_d3(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long switchSample = (long long)(0.4 * (double)SR);
    const long long total = (long long)(1.2 * (double)SR);
    long long s = 0;
    int stableFrames = 0;
    long long convSample = -1;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        double f = (s < switchSample) ? 220.0 : 440.0;
        PL_PitchResult res;
        int framePos = 0;

        fill_tone(buf, n, s, f, 0);
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= switchSample) {
                if (res.voiced && res.midiNote == 69) {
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
        snprintf(detail, sizeof(detail), "Konvergenz nach %.1f ms", ms);
        check(convSample >= 0 && ms < 100.0, "D3 Konvergenz", detail);
    }
    pl_pitch_detect_destroy(&d);
}

/* D4 ----------------------------------------------------------------------- */
static unsigned int g_rng;

static float noise_sample(void)
{
    unsigned int x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(x >> 8) / 8388608.0f) - 1.0f;
}

static int count_note_ons(PL_MidiOut* mo, const PL_PitchResult* r, float dt)
{
    PL_MidiEvent evs[8];
    int n = pl_midi_out_process(mo, r, dt, evs, 8);
    int k, on = 0;
    for (k = 0; k < n; k++)
        if (evs[k].type == PL_MIDI_NOTE_ON)
            on++;
    return on;
}

static void test_d4(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    PL_MidiOut* mo = pl_midi_out_create();
    float dt;
    long long s = 0;
    long long total = (long long)(1.5 * (double)SR);
    int noiseOns = 0, silenceOns = 0;
    float maxConfNoise = 0.0f;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_midi_out_reset(mo);
    dt = pl_pitch_detect_get_hop_seconds(d);
    g_rng = 0xC0FFEEu;

    /* Weisses Rauschen */
    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;
        int i;

        for (i = 0; i < n; i++)
            buf[i] = 0.4f * noise_sample();
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            if (res.confidence > maxConfNoise)
                maxConfNoise = res.confidence;
            noiseOns += count_note_ons(mo, &res, dt);
        }
        s += n;
    }

    /* Stille */
    s = 0;
    total = (long long)(1.0 * (double)SR);
    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;
        int i;

        for (i = 0; i < n; i++)
            buf[i] = 0.0f;
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos))
            silenceOns += count_note_ons(mo, &res, dt);
        s += n;
    }

    {
        char detail[180];
        snprintf(detail, sizeof(detail),
                 "Rauschen: %d Note-Ons (max conf %.2f), Stille: %d Note-Ons",
                 noiseOns, maxConfNoise, silenceOns);
        check(noiseOns == 0 && silenceOns == 0, "D4 Unvoiced", detail);
    }

    pl_midi_out_destroy(&mo);
    pl_pitch_detect_destroy(&d);
}

/* D5 ----------------------------------------------------------------------- */
static void test_d5(void)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    PL_MidiOut* mo = pl_midi_out_create();
    const long long total = (long long)(2.5 * (double)SR);
    long long s = 0;
    double phase = 0.0;
    float dt;
    int noteOns = 0;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_midi_out_reset(mo);
    dt = pl_pitch_detect_get_hop_seconds(d);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;
        int i;

        for (i = 0; i < n; i++) {
            double t = (double)(s + i) / (double)SR;
            double cents = 50.0 * sin(2.0 * PL_PI * 5.0 * t);   /* +/-50 cents, 5 Hz */
            double f = 440.0 * pow(2.0, cents / 1200.0);
            phase += 2.0 * PL_PI * f / (double)SR;
            buf[i] = (float)(0.6 * sin(phase));
        }
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos))
            noteOns += count_note_ons(mo, &res, dt);
        s += n;
    }

    {
        char detail[160];
        snprintf(detail, sizeof(detail), "%d Note-On(s) ueber 2.5 s Vibrato", noteOns);
        check(noteOns <= 1, "D5 Vibrato", detail);
    }

    pl_midi_out_destroy(&mo);
    pl_pitch_detect_destroy(&d);
}

/* D6 -----------------------------------------------------------------------
 * WP-62-Rest: Nutzer-Suchbereich. Ein 30-Hz-Ton ist mit pitchMin = 20 Hz
 * voiced und mit pitchMin = 40 Hz unvoiced (ausserhalb des Bereichs). */
static void run_range_30(int minHz, int maxHz, int* voiced, int* frames)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long total = (long long)(1.6 * (double)SR);
    const long long mStart = (long long)(0.8 * (double)SR);
    long long s = 0;
    float buf[BLK];

    *voiced = 0;
    *frames = 0;
    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);
    pl_pitch_detect_setMinHz(d, (float)minHz);
    pl_pitch_detect_setMaxHz(d, (float)maxHz);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        PL_PitchResult res;
        int framePos = 0;
        fill_tone(buf, n, s, 30.0, 0);
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= mStart) {
                (*frames)++;
                if (res.voiced)
                    (*voiced)++;
            }
        }
        s += n;
    }
    pl_pitch_detect_destroy(&d);
}

static void test_d6(void)
{
    int voicedLo, framesLo, voicedHi, framesHi;
    char detail[200];

    run_range_30(20, 1200, &voicedLo, &framesLo);
    run_range_30(40, 1200, &voicedHi, &framesHi);

    snprintf(detail, sizeof(detail),
             "30 Hz: min=20 -> %d/%d voiced, min=40 -> %d/%d voiced",
             voicedLo, framesLo, voicedHi, framesHi);
    check(framesLo > 0 && framesHi > 0
          && voicedLo * 10 >= framesLo * 9   /* >= 90 % im Bereich */
          && voicedHi == 0,                  /* ausserhalb -> unvoiced */
          "D6 Suchbereich", detail);
}

/* D7 -----------------------------------------------------------------------
 * WP-62-Rest: Zeitverhalten der F0-Nachfuehrung. Sprung 110 -> 165 Hz;
 * mit traeger Einstellung (4.0) muss die Einschwingzeit messbar laenger sein
 * als mit flinker (0.2). */
static double run_step_ms(float resp)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    const long long switchSample = (long long)(0.5 * (double)SR);
    const long long total = (long long)(1.6 * (double)SR);
    long long s = 0;
    long long convSample = -1;
    int stable = 0;
    float buf[BLK];

    pl_pitch_detect_prepare(d, (double)SR);
    pl_pitch_detect_reset(d);
    pl_pitch_detect_setA4(d, 440.0f);
    pl_pitch_detect_setResponsiveness(d, resp);

    while (s < total) {
        int n = (total - s < BLK) ? (int)(total - s) : BLK;
        double f = (s < switchSample) ? 110.0 : 165.0;
        PL_PitchResult res;
        int framePos = 0;

        fill_tone(buf, n, s, f, 0);
        if (pl_pitch_detect_process(d, buf, n, &res, &framePos)) {
            long long fs = s + framePos;
            if (fs >= switchSample) {
                if (res.voiced && fabs((double)res.f0 - 165.0) <= 0.02 * 165.0) {
                    stable++;
                    if (stable >= 3 && convSample < 0)
                        convSample = fs;
                } else {
                    stable = 0;
                }
            }
        }
        s += n;
    }
    pl_pitch_detect_destroy(&d);
    return (convSample >= 0)
         ? ((double)(convSample - switchSample) / (double)SR * 1000.0)
         : 9999.0;
}

static void test_d7(void)
{
    double fast = run_step_ms(0.2f);
    double slow = run_step_ms(4.0f);
    char detail[200];

    snprintf(detail, sizeof(detail),
             "Sprung 110->165 Hz: flink (0.2) %.1f ms, traege (4.0) %.1f ms",
             fast, slow);
    check(fast < 9999.0 && slow < 9999.0 && slow > fast * 1.5,
          "D7 Tracking", detail);
}

int main(void)
{
    printf("PitchLab Detection-Tests D1-D7 (SR=%d)\n", SR);
    test_d1();
    test_d2();
    test_d3();
    test_d4();
    test_d5();
    test_d6();
    test_d7();
    printf("SUMMARY: %d failure(s)\n", g_failures);
    return g_failures ? 1 : 0;
}
