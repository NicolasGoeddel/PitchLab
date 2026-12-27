/*
 * PitchLab - WP-115: Hard Attacks & Deep Downpitch (HA1..HA6)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * NO datasets/ dependency.
 *
 *   HA1  Cold-attack rapid pitch-scoop lock & no octave-up glitch (YIN /
 *        YIN Fast).
 *   HA2  Fast sibilant unvoiced drop (YIN) without false drop on bright vowel.
 *   HA3  Cue-A quiet-noise anti-chatter (PL_TransientBypass).
 *   HA4  Deep-downpitch WSOLA (factor 0.20) attack responsiveness, click-free
 *        glide across the 0.40 ramp boundary, nominal factor 0.5 / 1.0 path.
 *   HA5  Post-sibilant vowel responsiveness under Cepstrum LPC +
 *        Formant Spread 5.5 % (PSOLA and WSOLA, MIDI Chord D Major,
 *        Gospel SATB, Auto AGC).
 *   HA6  RT-Guard & bit-identical determinism (WSOLA + Gospel SATB +
 *        Gospel Loose).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_pitch_detect.h"
#include "pl_transient_bypass.h"
#include "pl_wsola.h"
#include "pl_instance.h"
#include "pl_params.h"
#include "pl_harmony.h"
#include "pl_midi_types.h"
#include "pl_voice_pool.h"
#include "pl_poly_engine.h"
#include "sparta_pitch_shift.h"
#include "pl_rt_guard.h"

#define HA_SR   ( 48000 )
#define HA_BLK  ( 128 )
#define HA_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-20s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
    if (!cond)
        g_fail++;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static double rms_range(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (x == NULL || b <= a)
        return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static double peak_range(const float* x, int a, int b)
{
    double pk = 0.0;
    int i;
    for (i = a; i < b; ++i) {
        double v = fabs((double)x[i]);
        if (v > pk)
            pk = v;
    }
    return pk;
}

static double db_ratio(double num, double den)
{
    return 20.0 * log10((num + 1.0e-30) / (den + 1.0e-30));
}

/* ------------------------------------------------------------------------- */
/* Small deterministic signal helpers                                        */
/* ------------------------------------------------------------------------- */

typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} HaBq;

static void ha_bq_hp(HaBq* b, double sr, double fc)
{
    const double w0 = 2.0 * HA_PI * fc / sr;
    const double c = cos(w0), s = sin(w0);
    const double alpha = s / (2.0 * 0.7071067811865476);
    const double a0 = 1.0 + alpha;
    memset(b, 0, sizeof(*b));
    b->b0 = (1.0 + c) * 0.5 / a0;
    b->b1 = -(1.0 + c) / a0;
    b->b2 = b->b0;
    b->a1 = -2.0 * c / a0;
    b->a2 = (1.0 - alpha) / a0;
}

static void ha_bq_lp(HaBq* b, double sr, double fc)
{
    const double w0 = 2.0 * HA_PI * fc / sr;
    const double c = cos(w0), s = sin(w0);
    const double alpha = s / (2.0 * 0.7071067811865476);
    const double a0 = 1.0 + alpha;
    memset(b, 0, sizeof(*b));
    b->b0 = (1.0 - c) * 0.5 / a0;
    b->b1 = (1.0 - c) / a0;
    b->b2 = b->b0;
    b->a1 = -2.0 * c / a0;
    b->a2 = (1.0 - alpha) / a0;
}

static double ha_bq_tick(HaBq* b, double x)
{
    const double y = b->b0 * x + b->z1;
    b->z1 = b->b1 * x - b->a1 * y + b->z2;
    b->z2 = b->b2 * x - b->a2 * y;
    return y;
}

/* Band-limited deterministic noise, normalized to target RMS.
 * stages=1 -> 2nd-order HP+LP, stages=2 -> 4th-order HP+LP (steeper edges). */
static void make_band_noise_stages(float* dst, int n, double sr,
                                   double fLo, double fHi,
                                   double targetRms, unsigned int seed,
                                   int stages)
{
    HaBq hp[2], lp[2];
    unsigned int s = seed;
    double sumSq = 0.0, rms;
    int i, st;

    if (n <= 0)
        return;
    if (stages < 1) stages = 1;
    if (stages > 2) stages = 2;
    for (st = 0; st < stages; ++st) {
        ha_bq_hp(&hp[st], sr, fLo);
        ha_bq_lp(&lp[st], sr, fHi);
    }
    for (i = 0; i < n; ++i) {
        double w, y;
        s = s * 1664525u + 1013904223u;
        w = ((double)(s >> 9) / 8388608.0) - 1.0;
        y = w;
        for (st = 0; st < stages; ++st)
            y = ha_bq_tick(&hp[st], y);
        for (st = 0; st < stages; ++st)
            y = ha_bq_tick(&lp[st], y);
        dst[i] = (float)y;
        sumSq += y * y;
    }
    rms = sqrt(sumSq / (double)n);
    if (rms > 1.0e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

static void make_band_noise(float* dst, int n, double sr,
                            double fLo, double fHi,
                            double targetRms, unsigned int seed)
{
    make_band_noise_stages(dst, n, sr, fLo, fHi, targetRms, seed, 1);
}

/* Full-rate features matching the transient-bypass / sibilant guard filters
 * (2.2 kHz HP, 850 Hz LP, zero crossings). */
static void ha_features(const float* x, int n, double sr,
                        float* hfRatio, float* lfRatio, float* zcr)
{
    const double kHp = tan(HA_PI * 2200.0 / sr);
    const double hpB0 = 1.0 / (1.0 + kHp);
    const double hpA1 = (1.0 - kHp) / (1.0 + kHp);
    const double lpA = 1.0 - exp(-2.0 * HA_PI * 850.0 / sr);
    double hpX1 = 0.0, hpY1 = 0.0, lpY1 = 0.0, prevX = 0.0;
    double sumFull = 0.0, sumHf = 0.0, sumLf = 0.0;
    int cross = 0, i;

    for (i = 0; i < n; ++i) {
        const double xi = x[i];
        const double yh = hpB0 * (xi - hpX1) + hpA1 * hpY1;
        hpX1 = xi;
        hpY1 = yh;
        lpY1 += lpA * (xi - lpY1);
        sumFull += xi * xi;
        sumHf += yh * yh;
        sumLf += lpY1 * lpY1;
        if ((xi >= 0.0) != (prevX >= 0.0))
            cross++;
        prevX = xi;
    }
    if (n > 0) {
        const double full = sqrt(sumFull / (double)n);
        if (hfRatio != NULL)
            *hfRatio = (float)(sqrt(sumHf / (double)n) / (full + 1.0e-9));
        if (lfRatio != NULL)
            *lfRatio = (float)(sqrt(sumLf / (double)n) / (full + 1.0e-9));
        if (zcr != NULL)
            *zcr = (float)cross / (float)n;
    }
}

/* Formant-shaped voiced vowel with exact target RMS. */
static double ha_formant_gain(double fh)
{
    const double e1 = exp(-0.5 * pow((fh - 650.0) / 250.0, 2.0));
    const double e2 = exp(-0.5 * pow((fh - 1150.0) / 320.0, 2.0));
    const double e3 = exp(-0.5 * pow((fh - 2600.0) / 600.0, 2.0));
    return 0.35 + 1.2 * e1 + 0.8 * e2 + 0.5 * e3;
}

static void synth_formant_vowel(float* dst, int n, double sr,
                                double f0, double targetRms)
{
    double phase = 0.0, sumSq = 0.0, rms;
    int i, h;

    if (n <= 0)
        return;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        double v = 0.0;
        phase += 2.0 * HA_PI * f0 / sr;
        for (h = 1; h <= 40; ++h) {
            const double fh = (double)h * f0;
            if (fh > 9000.0 || fh > 0.45 * sr)
                break;
            v += (ha_formant_gain(fh) / (double)h)
               * sin((double)h * phase + 0.31 * (double)h);
        }
        dst[i] = (float)v;
        sumSq += v * v;
    }
    rms = sqrt(sumSq / (double)n);
    if (rms > 1.0e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Low-frequency vowel (very little HF) for Cue-A quiet-noise tests. */
static void synth_low_vowel(float* dst, int n, double sr,
                            double f0, double targetRms)
{
    double phase = 0.0, sumSq = 0.0, rms;
    int i, h;

    if (n <= 0)
        return;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        double v = 0.0;
        phase += 2.0 * HA_PI * f0 / sr;
        for (h = 1; h <= 6; ++h)
            v += (1.0 / ((double)h * (double)h)) * sin((double)h * phase);
        dst[i] = (float)v;
        sumSq += v * v;
    }
    rms = sqrt(sumSq / (double)n);
    if (rms > 1.0e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Loud rapid upward scoop (255 -> 365 Hz over 100 ms) with strong 2nd
 * harmonic, followed by steady 365 Hz. */
static void synth_scoop_vowel(float* dst, int n, double sr, int onset,
                              int scoopLen, double fStart, double fEnd,
                              double targetRms)
{
    double phase = 0.0, sumSq = 0.0, rms;
    int i, h;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = onset; i < n; ++i) {
        double tt = (double)(i - onset) / (double)(scoopLen > 0 ? scoopLen : 1);
        double f, v = 0.0;
        if (tt > 1.0)
            tt = 1.0;
        f = fStart * pow(fEnd / fStart, tt);
        phase += 2.0 * HA_PI * f / sr;
        for (h = 1; h <= 16; ++h) {
            const double fh = (double)h * f;
            double w;
            if (fh > 0.45 * sr)
                break;
            w = (h == 1) ? 0.65 : ((h == 2) ? 1.0 : (0.5 / (double)h));
            v += w * sin((double)h * phase + 0.19 * (double)h);
        }
        dst[i] = (float)v;
        sumSq += v * v;
    }
    rms = sqrt(sumSq / (double)(n - onset > 0 ? n - onset : 1));
    if (rms > 1.0e-12) {
        const double g = targetRms / rms;
        for (i = onset; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Bright high voiced vowel: strong upper harmonics, fundamental intact. */
static void synth_bright_vowel(float* dst, int n, double sr,
                               double f0, double targetRms, int nHarm)
{
    double phase = 0.0, sumSq = 0.0, rms;
    int i, h;

    if (n <= 0)
        return;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        double v = 0.0;
        phase += 2.0 * HA_PI * f0 / sr;
        for (h = 1; h <= nHarm; ++h) {
            const double fh = (double)h * f0;
            const double w = (h == 1) ? 0.85 : 1.0;
            if (fh > 0.45 * sr)
                break;
            v += w * sin((double)h * phase + 0.23 * (double)h);
        }
        dst[i] = (float)v;
        sumSq += v * v;
    }
    rms = sqrt(sumSq / (double)n);
    if (rms > 1.0e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* ------------------------------------------------------------------------- */
/* Pitch-detector driver                                                     */
/* ------------------------------------------------------------------------- */

typedef struct {
    int voiced;
    float f0;
    long long pos;
} HaFrame;

static int run_pitch_detector(const float* buf, int n, int algo,
                              HaFrame* out, int maxOut)
{
    PL_PitchDetector* d = pl_pitch_detect_create();
    int pos = 0, count = 0;

    if (d == NULL)
        return -1;
    pl_pitch_detect_prepare(d, (double)HA_SR);
    pl_pitch_detect_setDetector(d, algo);
    pl_pitch_detect_reset(d);

    while (pos + HA_BLK <= n) {
        PL_PitchResult r;
        int fp = 0;
        memset(&r, 0, sizeof(r));
        if (pl_pitch_detect_process(d, buf + pos, HA_BLK, &r, &fp)) {
            if (count < maxOut) {
                out[count].voiced = r.voiced;
                out[count].f0 = r.f0;
                out[count].pos = (long long)pos + (long long)fp;
                count++;
            }
        }
        pos += HA_BLK;
    }
    pl_pitch_detect_destroy(&d);
    return count;
}

/* ------------------------------------------------------------------------- */
/* HA1: Cold-attack rapid pitch-scoop lock & no octave-up glitch             */
/* ------------------------------------------------------------------------- */
static void test_ha1(void)
{
    const int n = (int)(0.80 * HA_SR);
    const int onset = (int)(0.30 * HA_SR);
    const int scoopLen = (int)(0.100 * HA_SR);
    const int algos[2] = { PL_DETECT_ALGO_YIN, PL_DETECT_ALGO_YIN_FAST };
    const char* names[2] = { "YIN", "YIN-Fast" };
    float* buf = (float*)calloc((size_t)n, sizeof(float));
    HaFrame* fr = (HaFrame*)calloc(1024, sizeof(HaFrame));
    int ai;

    if (buf == NULL || fr == NULL) {
        free(buf);
        free(fr);
        check(0, "HA1 memory", "allocation failed");
        return;
    }
    synth_scoop_vowel(buf, n, (double)HA_SR, onset, scoopLen,
                      255.0, 365.0, 0.20);

    for (ai = 0; ai < 2; ++ai) {
        const int nf = run_pitch_detector(buf, n, algos[ai], fr, 1024);
        int found = 0, octJumps = 0, i;
        long long lockPos = 0;
        double lockMs = 1.0e9, lockF0 = 0.0;
        char id[48], msg[220];

        for (i = 0; i < nf; ++i) {
            if (fr[i].pos < onset)
                continue;
            if (fr[i].voiced && !found) {
                found = 1;
                lockPos = fr[i].pos;
                lockF0 = (double)fr[i].f0;
            }
            if (fr[i].voiced && fr[i].f0 >= 450.0f)
                octJumps++;
        }
        if (found)
            lockMs = 1000.0 * (double)(lockPos - onset) / (double)HA_SR;

        snprintf(id, sizeof(id), "HA1-%s-lock", names[ai]);
        snprintf(msg, sizeof(msg),
                 "lock=%.1f ms (<=65) f0=%.1f Hz frames=%d",
                 lockMs, lockF0, nf);
        check(found && lockMs <= 65.0, id, msg);

        snprintf(id, sizeof(id), "HA1-%s-oct", names[ai]);
        snprintf(msg, sizeof(msg),
                 "octave-up jumps (f0>=450 Hz)=%d (==0)", octJumps);
        check(octJumps == 0, id, msg);
    }

    free(buf);
    free(fr);
}

/* ------------------------------------------------------------------------- */
/* HA2: Fast sibilant unvoiced drop & bright voiced vowel stays voiced       */
/* ------------------------------------------------------------------------- */
static void test_ha2(void)
{
    const int vEnd = (int)(0.30 * HA_SR);
    const int sibLen = (int)(0.20 * HA_SR);
    const int n = 24192; /* 189 * 128 */
    const int nB = 24192;
    float* sig = (float*)calloc((size_t)n, sizeof(float));
    float* bright = (float*)calloc((size_t)nB, sizeof(float));
    HaFrame* fr = (HaFrame*)calloc(1024, sizeof(HaFrame));
    float hfS = 0.0f, lfS = 0.0f, zcrS = 0.0f;
    float hfB = 0.0f, lfB = 0.0f, zcrB = 0.0f;

    if (sig == NULL || bright == NULL || fr == NULL) {
        free(sig);
        free(bright);
        free(fr);
        check(0, "HA2 memory", "allocation failed");
        return;
    }

    /* Part A: loud vowel 340 Hz -> unvoiced 3.5..10 kHz sibilant noise. */
    synth_formant_vowel(sig, vEnd, (double)HA_SR, 340.0, 0.18);
    make_band_noise(sig + vEnd, sibLen, (double)HA_SR,
                    3500.0, 10000.0, 0.08, 0x51b1a7u);
    ha_features(sig + vEnd, sibLen, (double)HA_SR, &hfS, &lfS, &zcrS);

    {
        const int nf = run_pitch_detector(sig, n, PL_DETECT_ALGO_YIN,
                                          fr, 1024);
        int i, dropFound = 0;
        long long dropPos = 0;
        double dropMs = 1.0e9;
        int lastBeforeVoiced = 0;
        char msg[240];

        for (i = 0; i < nf; ++i) {
            if (fr[i].pos >= (long long)vEnd - 2400
                && fr[i].pos < (long long)vEnd)
                lastBeforeVoiced = fr[i].voiced;
        }
        for (i = 0; i < nf; ++i) {
            if (fr[i].pos >= vEnd && !fr[i].voiced) {
                dropFound = 1;
                dropPos = fr[i].pos;
                break;
            }
        }
        if (dropFound)
            dropMs = 1000.0 * (double)(dropPos - vEnd) / (double)HA_SR;
        snprintf(msg, sizeof(msg),
                 "sib hfR=%.3f lfR=%.3f zcr=%.3f | preVoiced=%d drop=%.1f ms (<=25)",
                 (double)hfS, (double)lfS, (double)zcrS,
                 lastBeforeVoiced, dropMs);
        check(lastBeforeVoiced && dropFound && dropMs <= 25.0,
              "HA2-sibilant-drop", msg);
    }

    /* Part B: bright high voiced vowel must not be cut by the guard. */
    synth_bright_vowel(bright, nB, (double)HA_SR, 372.0, 0.18, 12);
    ha_features(bright + 9600, 9600, (double)HA_SR, &hfB, &lfB, &zcrB);
    {
        const int nf = run_pitch_detector(bright, nB, PL_DETECT_ALGO_YIN,
                                          fr, 1024);
        int i, firstVoiced = -1, falseDrops = 0;
        char msg[240];

        for (i = 0; i < nf; ++i) {
            if (fr[i].voiced) {
                firstVoiced = i;
                break;
            }
        }
        if (firstVoiced >= 0) {
            for (i = firstVoiced + 1; i < nf; ++i)
                if (!fr[i].voiced)
                    falseDrops++;
        }
        snprintf(msg, sizeof(msg),
                 "bright hfR=%.3f lfR=%.3f zcr=%.3f | firstVoiced=%d falseDrops=%d (==0)",
                 (double)hfB, (double)lfB, (double)zcrB,
                 firstVoiced, falseDrops);
        check(firstVoiced >= 0 && falseDrops == 0, "HA2-bright-voiced", msg);
    }

    free(sig);
    free(bright);
    free(fr);
}

/* ------------------------------------------------------------------------- */
/* HA3: Cue-A quiet-noise anti-chatter                                       */
/* ------------------------------------------------------------------------- */
static void test_ha3(void)
{
    const int v1End = (int)(0.25 * HA_SR);
    const int gapEnd = v1End + (int)(0.08 * HA_SR);
    const int v2Start = gapEnd;
    const int total = (int)(0.60 * HA_SR); /* 225 * 128 */
    const int delay = 512;
    const int lookahead = (int)(0.004 * HA_SR + 0.5);
    const int lag = delay - lookahead;
    float* in = (float*)calloc((size_t)total, sizeof(float));
    float* envAll = (float*)calloc((size_t)total, sizeof(float));
    float raw[HA_BLK], env[HA_BLK];
    PL_TransientBypass* tb;
    double gapMax = 0.0, maxEnvAll = 0.0;
    int pos, i;

    if (in == NULL || envAll == NULL) {
        free(in);
        free(envAll);
        check(0, "HA3 memory", "allocation failed");
        return;
    }

    synth_low_vowel(in, v1End, (double)HA_SR, 150.0, 0.18);
    make_band_noise(in + v1End, v2Start - v1End, (double)HA_SR,
                    3500.0, 10000.0, 0.003, 0x0b4ea7u);
    synth_low_vowel(in + v2Start, total - v2Start, (double)HA_SR,
                    150.0, 0.18);

    tb = pl_transient_bypass_create((double)HA_SR, HA_BLK);
    if (tb == NULL) {
        free(in);
        free(envAll);
        check(0, "HA3 create", "tb create failed");
        return;
    }
    for (pos = 0; pos + HA_BLK <= total; pos += HA_BLK) {
        const int dv = (pos < v1End || pos >= v2Start) ? 1 : 0;
        (void)pl_transient_bypass_push(tb, in + pos, HA_BLK, dv,
                                       delay, raw, env);
        for (i = 0; i < HA_BLK; ++i)
            envAll[pos + i] = env[i];
    }
    pl_transient_bypass_destroy(&tb);

    for (i = 0; i < total; ++i)
        if ((double)envAll[i] > maxEnvAll)
            maxEnvAll = (double)envAll[i];
    for (i = v1End + lag; i < gapEnd + lag + 192 && i < total; ++i)
        if ((double)envAll[i] > gapMax)
            gapMax = (double)envAll[i];
    {
        char msg[200];
        snprintf(msg, sizeof(msg),
                 "quiet -50 dBFS gap maxEnv=%.7f (==0) wholeRun=%.7f",
                 gapMax, maxEnvAll);
        check(gapMax <= 1.0e-7 && maxEnvAll <= 1.0e-7,
              "HA3-quiet-no-chatter", msg);
    }

    /* Real sibilant burst must still trigger Cue A cleanly. */
    {
        const int n = (int)(0.40 * HA_SR);
        const int vEnd = (int)(0.20 * HA_SR);
        const int sibLen = (int)(0.15 * HA_SR);
        float* sig = (float*)calloc((size_t)n, sizeof(float));
        double maxEnv = 0.0;
        char msg[200];

        if (sig == NULL) {
            free(in);
            free(envAll);
            check(0, "HA3 sibilant mem", "allocation failed");
            return;
        }
        synth_low_vowel(sig, vEnd, (double)HA_SR, 150.0, 0.18);
        make_band_noise(sig + vEnd, sibLen, (double)HA_SR,
                        3500.0, 10000.0, 0.06, 0x5b11a7u);
        tb = pl_transient_bypass_create((double)HA_SR, HA_BLK);
        if (tb != NULL) {
            for (pos = 0; pos + HA_BLK <= n; pos += HA_BLK) {
                const int dv = (pos < vEnd) ? 1 : 0;
                (void)pl_transient_bypass_push(tb, sig + pos, HA_BLK, dv,
                                               delay, raw, env);
                for (i = 0; i < HA_BLK; ++i)
                    if ((double)env[i] > maxEnv)
                        maxEnv = (double)env[i];
            }
            pl_transient_bypass_destroy(&tb);
        }
        snprintf(msg, sizeof(msg), "sibilant RMS=0.06 maxEnv=%.3f (>.90)",
                 maxEnv);
        check(maxEnv > 0.90, "HA3-sibilant-trigger", msg);
        free(sig);
    }

    free(in);
    free(envAll);
}

/* ------------------------------------------------------------------------- */
/* HA4: Deep-downpitch WSOLA attack responsiveness & graceful glide          */
/* ------------------------------------------------------------------------- */
static void render_wsola(const float* in, float* out, int n, float factor,
                         int* latOut, float glideMs, int switchBlock,
                         float factor2, int switchBlock2, float factor3)
{
    PL_WsolaVoice* v = pl_wsola_voice_create(1, (double)HA_SR, HA_BLK);
    int pos, blk = 0;

    memset(out, 0, (size_t)n * sizeof(float));
    if (v == NULL) {
        if (latOut != NULL)
            *latOut = 0;
        return;
    }
    if (glideMs >= 0.0f)
        pl_wsola_voice_set_glide_ms(v, glideMs);
    pl_wsola_voice_reset_factor(v, factor);
    pl_wsola_voice_set_factor(v, factor);
    if (latOut != NULL)
        *latOut = pl_wsola_voice_latency(v);

    for (pos = 0; pos + HA_BLK <= n; pos += HA_BLK, ++blk) {
        const float* pin[1];
        float* pout[1];
        if (switchBlock >= 0 && blk == switchBlock)
            pl_wsola_voice_set_factor(v, factor2);
        if (switchBlock2 >= 0 && blk == switchBlock2)
            pl_wsola_voice_set_factor(v, factor3);
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_wsola_voice_process(v, pin, pout, 1, HA_BLK);
    }
    pl_wsola_voice_destroy(&v);
}

static void test_ha4(void)
{
    const int n = (int)(0.60 * HA_SR); /* 225 * 128 */
    const int quietStart = (int)(0.25 * HA_SR);
    const int onset = quietStart + (int)(0.025 * HA_SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    float* tmp = (float*)calloc((size_t)n, sizeof(float));
    int lat = 0;
    int i;

    if (in == NULL || out == NULL || tmp == NULL) {
        free(in);
        free(out);
        free(tmp);
        check(0, "HA4 memory", "allocation failed");
        return;
    }

    /* Silence -> quiet dip (0.015 RMS, 25 ms) -> hard loud vowel onset. */
    synth_formant_vowel(tmp, onset - quietStart, (double)HA_SR,
                        370.0, 0.015);
    memcpy(in + quietStart, tmp, (size_t)(onset - quietStart) * sizeof(float));
    synth_formant_vowel(tmp, n - onset, (double)HA_SR, 370.0, 0.20);
    memcpy(in + onset, tmp, (size_t)(n - onset) * sizeof(float));

    render_wsola(in, out, n, 0.20f, &lat, 0.0f, -1, 0.0f, -1, 0.0f);
    {
        const int onStart = onset + lat + (int)(0.010 * HA_SR);
        const int onEnd = onset + lat + (int)(0.040 * HA_SR);
        const int stStart = onset + lat + (int)(0.080 * HA_SR);
        const int stEnd = onset + lat + (int)(0.180 * HA_SR);
        const double onRms = rms_range(out, onStart, onEnd);
        const double stRms = rms_range(out, stStart, stEnd);
        const double relDb = db_ratio(onRms, stRms);
        char msg[220];

        snprintf(msg, sizeof(msg),
                 "factor=0.20 onsetRms=%.4f steadyRms=%.4f rel=%.2f dB (>= -4.5) lat=%d",
                 onRms, stRms, relDb, lat);
        check(all_finite(out, n) && onRms > 0.0 && stRms > 0.0
              && relDb >= -4.5, "HA4-attack-deep", msg);
    }

    /* Glide 0.20 -> 0.60 -> 0.20 across the 0.40 ramp boundary. */
    {
        const int ng = (int)(1.00 * HA_SR); /* 375 * 128 */
        float* gin = (float*)calloc((size_t)ng, sizeof(float));
        float* gout = (float*)calloc((size_t)ng, sizeof(float));
        double maxJump = 0.0;
        int b1 = (int)(0.35 * HA_SR / HA_BLK);
        int b2 = (int)(0.65 * HA_SR / HA_BLK);

        if (gin == NULL || gout == NULL) {
            free(gin);
            free(gout);
            check(0, "HA4 glide mem", "allocation failed");
        } else {
            synth_formant_vowel(gin, ng, (double)HA_SR, 370.0, 0.18);
            render_wsola(gin, gout, ng, 0.20f, NULL, 10.0f,
                         b1, 0.60f, b2, 0.20f);
            for (i = 1; i < ng; ++i) {
                double j = fabs((double)gout[i] - (double)gout[i - 1]);
                if (j > maxJump)
                    maxJump = j;
            }
            {
                char msg[200];
                snprintf(msg, sizeof(msg),
                         "0.20->0.60->0.20 max|dy|=%.4f (<0.20) finite=%d",
                         maxJump, all_finite(gout, ng));
                check(all_finite(gout, ng) && maxJump < 0.20,
                      "HA4-glide-clickfree", msg);
            }
            free(gin);
            free(gout);
        }
    }

    /* Nominal path factor=1.00: exact nominal delay / transparency. */
    {
        const int n1 = (int)(0.80 * HA_SR);
        float* in1 = (float*)calloc((size_t)n1, sizeof(float));
        float* out1 = (float*)calloc((size_t)n1, sizeof(float));
        int lat1 = 0;
        double diffSq = 0.0, refSq = 0.0, diffDb;

        if (in1 == NULL || out1 == NULL) {
            free(in1);
            free(out1);
            check(0, "HA4 f1 mem", "allocation failed");
        } else {
            synth_formant_vowel(in1, n1, (double)HA_SR, 220.0, 0.18);
            render_wsola(in1, out1, n1, 1.0f, &lat1, 0.0f, -1, 0.0f, -1, 0.0f);
            for (i = lat1 + (int)(0.25 * HA_SR); i < n1; ++i) {
                const double d = (double)out1[i] - (double)in1[i - lat1];
                diffSq += d * d;
                refSq += (double)in1[i - lat1] * (double)in1[i - lat1];
            }
            diffDb = 10.0 * log10((diffSq + 1.0e-30) / (refSq + 1.0e-30));
            {
                char msg[200];
                snprintf(msg, sizeof(msg),
                         "factor=1.00 diff=%.1f dB (<= -50) lat=%d",
                         diffDb, lat1);
                check(all_finite(out1, n1) && diffDb <= -50.0,
                      "HA4-factor1-nominal", msg);
            }
            free(in1);
            free(out1);
        }
    }

    /* factor=0.50 (still on the unchanged fast path): deterministic
     * bit-identical repeat and finite. */
    {
        const int n05 = (int)(0.60 * HA_SR);
        float* in05 = (float*)calloc((size_t)n05, sizeof(float));
        float* o1 = (float*)calloc((size_t)n05, sizeof(float));
        float* o2 = (float*)calloc((size_t)n05, sizeof(float));
        int lat05 = 0;

        if (in05 == NULL || o1 == NULL || o2 == NULL) {
            free(in05);
            free(o1);
            free(o2);
            check(0, "HA4 f05 mem", "allocation failed");
        } else {
            synth_formant_vowel(in05, n05, (double)HA_SR, 220.0, 0.18);
            render_wsola(in05, o1, n05, 0.50f, &lat05, 0.0f, -1, 0.0f, -1, 0.0f);
            render_wsola(in05, o2, n05, 0.50f, &lat05, 0.0f, -1, 0.0f, -1, 0.0f);
            {
                char msg[200];
                snprintf(msg, sizeof(msg),
                         "factor=0.50 bit-identical=%d finite=%d rms=%.4f",
                         memcmp(o1, o2, (size_t)n05 * sizeof(float)) == 0,
                         all_finite(o1, n05), rms_range(o1, 0, n05));
                check(memcmp(o1, o2, (size_t)n05 * sizeof(float)) == 0
                      && all_finite(o1, n05)
                      && rms_range(o1, 0, n05) > 0.01,
                      "HA4-factor05-fastpath", msg);
            }
            free(in05);
            free(o1);
            free(o2);
        }
    }

    free(in);
    free(out);
    free(tmp);
}

/* ------------------------------------------------------------------------- */
/* PL_Instance helper for HA5 / HA6                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
    int motor;
    int formantModel;
    int gospelLoose;
    float spreadPct;
} HaChordCfg;

static void ha_block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

static void ha_chord_params(PL_ParamBlock* b, const HaChordCfg* cfg)
{
    ha_block_defaults(b);
    b->value[PL_PARAM_PITCH_SOURCE]       = (float)PL_SRC_HARMONY_CHORD;
    b->value[PL_PARAM_HARMONY_VOICING]    = (float)PL_HVOICE_GOSPEL_SATB;
    b->value[PL_PARAM_HARMONY_CHORD_HOLD] = 1.0f;
    b->value[PL_PARAM_ENGINE_MOTOR]       = (float)cfg->motor;
    b->value[PL_PARAM_FORMANT_MODE]       = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
    b->value[PL_PARAM_FORMANT_MODEL]      = (float)cfg->formantModel;
    b->value[PL_PARAM_VOICE_MIX]          = (float)PL_MIX_AUTO_AGC;
    b->value[PL_PARAM_DRY_WET]            = 100.0f;
    b->value[PL_PARAM_MAX_VOICES]         = 8.0f;
    b->value[PL_PARAM_HUMANIZE_AMOUNT]    = 90.0f;
    b->value[PL_PARAM_HUMANIZE_FORMANT_SPREAD] = cfg->spreadPct;
    if (cfg->gospelLoose) {
        b->value[PL_PARAM_HUMANIZE_TIMING_MS]    = 24.0f;
        b->value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 18.0f;
        b->value[PL_PARAM_HUMANIZE_SCOOP]        = 65.0f;
        b->value[PL_PARAM_HUMANIZE_DYNAMICS]     = 55.0f;
        b->value[PL_PARAM_HUMANIZE_RETRIGGER_MS] = 40.0f;
    } else {
        b->value[PL_PARAM_HUMANIZE_TIMING_MS]    = 0.0f;
        b->value[PL_PARAM_HUMANIZE_DETUNE_CENTS] = 0.0f;
        b->value[PL_PARAM_HUMANIZE_SCOOP]        = 0.0f;
        b->value[PL_PARAM_HUMANIZE_DYNAMICS]     = 0.0f;
        b->value[PL_PARAM_HUMANIZE_RETRIGGER_MS] = 0.0f;
    }
    b->generation = 1;
}

/* Renders mono through PL_Instance with a held D-major MIDI chord
 * (D3/F#3/A3) and Gospel SATB voicing. For guard==1, begin_block/process
 * run inside pl_rt_guard_enter/exit; service() stays outside. */
static int render_chord_instance(const float* in, float* out, int n,
                                 const HaChordCfg* cfg, int guard,
                                 int* latOut)
{
    PL_Instance* inst = pl_instance_create();
    PL_ParamBlock pb;
    PL_MidiInEvent ons[3] = {0};

    int blk = 0, i;
    float* outCh = out;
    const int nBlocks = n / HA_BLK;

    if (inst == NULL)
        return -1;
    ha_chord_params(&pb, cfg);
    if (pl_instance_prepare(inst, (double)HA_SR, HA_BLK, 1, 1, &pb) != 0) {
        pl_instance_destroy(&inst);
        return -2;
    }
    for (i = 0; i < 16; ++i)
        pl_instance_service(inst);
    if (latOut != NULL)
        *latOut = pl_instance_latency(inst);

    memset(ons, 0, sizeof(ons));
    for (i = 0; i < 3; ++i) {
        ons[i].sampleOffset = 0;
        ons[i].type = PL_MIDIIN_NOTE_ON;
        ons[i].channel = 1;
        ons[i].note = (i == 0) ? 50 : ((i == 1) ? 54 : 57); /* D3 F#3 A3 */
        ons[i].velocity = 100;
    }

    memset(outCh, 0, (size_t)n * sizeof(float));
    for (blk = 0; blk < nBlocks; ++blk) {
        const int base = blk * HA_BLK;
        const float* pin[1];
        float* pout[1];
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOut = 0;

        pin[0] = in + base;
        pout[0] = outCh + base;
        pb.generation = (unsigned)(blk + 1);
        if (guard)
            pl_rt_guard_enter("hard_attack_deep_pitch HA6");
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, (const float* const*)pin, pout, 1, 1,
                            HA_BLK, (blk == 2) ? ons : NULL,
                            (blk == 2) ? 3 : 0, oev,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        if (guard)
            pl_rt_guard_exit();
        pl_instance_service(inst);
    }
    pl_instance_destroy(&inst);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* HA5: Post-sibilant vowel responsiveness under Cepstrum LPC + Spread       */
/* ------------------------------------------------------------------------- */
static void fade_in_segment(float* x, int n, int fade)
{
    int i;
    if (fade > n)
        fade = n;
    for (i = 0; i < fade; ++i) {
        const double w = 0.5 - 0.5 * cos(HA_PI * (double)i / (double)fade);
        x[i] = (float)((double)x[i] * w);
    }
}

static void test_ha5(void)
{
    const int n = (int)(0.80 * HA_SR); /* 300 * 128 */
    const int v1End = (int)(0.30 * HA_SR);
    const int sibEnd = (int)(0.45 * HA_SR);
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    const int motors[2] = { PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_WSOLA };
    const char* names[2] = { "PSOLA", "WSOLA" };
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* out = (float*)calloc((size_t)n, sizeof(float));
    int mi;

    if (in == NULL || out == NULL) {
        free(in);
        free(out);
        check(0, "HA5 memory", "allocation failed");
        return;
    }

    synth_formant_vowel(in, v1End, (double)HA_SR, 350.0, 0.20);
    make_band_noise_stages(in + v1End, sibEnd - v1End, (double)HA_SR,
                           4000.0, 10000.0, 0.08, 0x77a11u, 2);
    synth_formant_vowel(in + sibEnd, n - sibEnd, (double)HA_SR,
                        310.0, 0.20);
    fade_in_segment(in + sibEnd, n - sibEnd, (int)(0.003 * HA_SR));

    for (mi = 0; mi < 2; ++mi) {
        HaChordCfg cfg;
        int lat = 0, rc;
        char id[48], msg[260];
        double onRms, stRms, relDb, pk;

        cfg.motor = motors[mi];
        cfg.formantModel = cepsIdx;
        cfg.gospelLoose = 0;
        cfg.spreadPct = 5.5f;
        rc = render_chord_instance(in, out, n, &cfg, 0, &lat);
        if (rc != 0) {
            snprintf(id, sizeof(id), "HA5-%s-render", names[mi]);
            check(0, id, "instance render failed");
            continue;
        }
        {
            const int stA = sibEnd + lat + (int)(0.010 * HA_SR);
            const int stB = sibEnd + lat + (int)(0.050 * HA_SR);
            const int sdA = sibEnd + lat + (int)(0.100 * HA_SR);
            const int sdB = sibEnd + lat + (int)(0.250 * HA_SR);
            onRms = rms_range(out, stA, stB);
            stRms = rms_range(out, sdA, sdB);
        }
        relDb = db_ratio(onRms, stRms);
        pk = peak_range(out, 0, n);

        snprintf(id, sizeof(id), "HA5-%s-onset", names[mi]);
        snprintf(msg, sizeof(msg),
                 "post-sib onset=%.4f steady=%.4f rel=%.2f dB (>= -5.0) lat=%d",
                 onRms, stRms, relDb, lat);
        check(onRms > 0.0 && stRms > 0.0 && relDb >= -5.0, id, msg);

        snprintf(id, sizeof(id), "HA5-%s-clean", names[mi]);
        snprintf(msg, sizeof(msg),
                 "peak=%.4f (<0.98) finite=%d",
                 pk, all_finite(out, n));
        check(all_finite(out, n) && pk < 0.98, id, msg);
    }

    free(in);
    free(out);
}

/* ------------------------------------------------------------------------- */
/* HA6: RT-Guard & determinism (WSOLA + Gospel SATB + Gospel Loose)          */
/* ------------------------------------------------------------------------- */
static void test_ha6(void)
{
    const int n = (int)(0.80 * HA_SR); /* 300 * 128 */
    const int v1End = (int)(0.30 * HA_SR);
    const int sibEnd = (int)(0.45 * HA_SR);
    const int cepsIdx = pl_voice_pool_formant_cepstrum_index();
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* o1 = (float*)calloc((size_t)n, sizeof(float));
    float* o2 = (float*)calloc((size_t)n, sizeof(float));
    HaChordCfg cfg;
    int lat1 = 0, lat2 = 0, rc1, rc2, v1, v2;

    if (in == NULL || o1 == NULL || o2 == NULL) {
        free(in);
        free(o1);
        free(o2);
        check(0, "HA6 memory", "allocation failed");
        return;
    }

    synth_formant_vowel(in, v1End, (double)HA_SR, 350.0, 0.20);
    make_band_noise_stages(in + v1End, sibEnd - v1End, (double)HA_SR,
                           4000.0, 10000.0, 0.08, 0x77a11u, 2);
    synth_formant_vowel(in + sibEnd, n - sibEnd, (double)HA_SR,
                        310.0, 0.20);
    fade_in_segment(in + sibEnd, n - sibEnd, (int)(0.003 * HA_SR));

    cfg.motor = PL_VOICE_MOTOR_WSOLA;
    cfg.formantModel = cepsIdx;
    cfg.gospelLoose = 1;
    cfg.spreadPct = 5.5f;

    pl_rt_guard_reset();
    rc1 = render_chord_instance(in, o1, n, &cfg, 1, &lat1);
    v1 = pl_rt_guard_violation_count();
    pl_rt_guard_reset();
    rc2 = render_chord_instance(in, o2, n, &cfg, 1, &lat2);
    v2 = pl_rt_guard_violation_count();

    {
        char msg[240];
        snprintf(msg, sizeof(msg),
                 "runs=%d/%d violations=%d/%d (==0/0) lat=%d/%d",
                 rc1, rc2, v1, v2, lat1, lat2);
        check(rc1 == 0 && rc2 == 0 && v1 == 0 && v2 == 0,
              "HA6-rt-guard", msg);
    }
    {
        char msg[240];
        const int identical = memcmp(o1, o2, (size_t)n * sizeof(float)) == 0;
        snprintf(msg, sizeof(msg),
                 "bit-identical=%d finite1=%d finite2=%d peak=%.4f",
                 identical, all_finite(o1, n), all_finite(o2, n),
                 peak_range(o1, 0, n));
        check(identical && all_finite(o1, n) && all_finite(o2, n),
              "HA6-determinism", msg);
    }

    free(in);
    free(o1);
    free(o2);
}

int main(void)
{
    printf("PitchLab WP-115 Hard Attacks & Deep Downpitch (HA1..HA6)\n");

    test_ha1();
    test_ha2();
    test_ha3();
    test_ha4();
    test_ha5();
    test_ha6();

    printf("\n%s (%d Fehler)\n",
           (g_fail == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
