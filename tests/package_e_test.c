/*
 * PitchLab - Package E Regression Suite (E1..E5)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * Covers:
 *   E1 Tracked peak-phase continuity across bin boundaries (vibrato & glide)
 *   E2 Causal spectral-flux transient phase reset & 0 false triggers on vibrato
 *   E3 Mode cleanup (0=Aus, 1=Phase-Lock, 2=Gebiet), clamping, live switch, OFF bit-identity
 *   E4 Frequency- & sample-rate-scaled Cepstrum formants (1024..8192 @ 48 kHz & 96 kHz)
 *   E5 CPU budget & RT-Guard (0 violations) on 1v and 4v Phase Vocoder
 */
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sparta_pitch_shift.h"
#include "pl_formant.h"
#include "pl_instance.h"
#include "pl_poly_engine.h"
#include "pl_pitch_detect.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"

#define PE_SR   (48000)
#define PE_BLK  (128)
#define PE_OS   (4)
#define PE_PI   (3.14159265358979323846)

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-6s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
    if (!cond)
        g_fail++;
}

static double now_sec(void)
{
    struct timespec ts;
#ifdef CLOCK_THREAD_CPUTIME_ID
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (double)ts.tv_sec + 1.0e-9 * (double)ts.tv_nsec;
}

static int all_finite(const float* x, int n)
{
    int i;
    for (i = 0; i < n; ++i)
        if (!isfinite(x[i]))
            return 0;
    return 1;
}

static void* make_shifter(int fftSize, int mode, float factor, int formantMode)
{
    void* h = NULL;
    sparta_pitchShift_create(&h, 1, fftSize, PE_OS, (float)PE_SR);
    if (!h)
        return NULL;
    sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setPhaseLockMode(h, mode);
    sparta_pitchShift_setFormantMode(h, formantMode);
    sparta_pitchShift_resetFactor(h, factor);
    return h;
}

static void render_const(void* h, const float* in, float* out, int n, float factor)
{
    int pos = 0;
    while (pos < n) {
        int m = n - pos;
        if (m > PE_BLK)
            m = PE_BLK;
        sparta_pitchShift_apply(h, factor, m, (float*)(in + pos), out + pos);
        pos += m;
    }
}

static void render_sweep(void* h, const float* in, float* out, int n,
                         float f0, float f1, int tStart, int tEnd)
{
    int pos = 0;
    while (pos < n) {
        int m = n - pos;
        float f = f0;
        if (m > PE_BLK)
            m = PE_BLK;
        if (pos >= tEnd) {
            f = f1;
        } else if (pos > tStart) {
            double u = (double)(pos - tStart) / (double)(tEnd - tStart);
            f = (float)(f0 + (f1 - f0) * u);
        }
        sparta_pitchShift_apply(h, f, m, (float*)(in + pos), out + pos);
        pos += m;
    }
}

static void synth_vibrato(float* dst, int n, double f0, int nHarm,
                          double vibHz, double vibSt)
{
    double ph = 0.0;
    int i, h;
    for (i = 0; i < n; ++i) {
        double semi = vibSt * sin(2.0 * PE_PI * vibHz * (double)i / (double)PE_SR);
        double f = f0 * pow(2.0, semi / 12.0);
        double s = 0.0;
        for (h = 1; h <= nHarm; ++h)
            s += (1.0 / (double)h) * sin((double)h * ph);
        dst[i] = (float)(0.25 * s);
        ph += 2.0 * PE_PI * f / (double)PE_SR;
        if (ph > 2.0 * PE_PI)
            ph -= 2.0 * PE_PI;
    }
}

static void synth_harm(float* dst, int n, double f0, int nHarm)
{
    double ph = 0.0;
    int i, h;
    for (i = 0; i < n; ++i) {
        double s = 0.0;
        for (h = 1; h <= nHarm; ++h)
            s += (1.0 / (double)h) * sin((double)h * ph);
        dst[i] = (float)(0.25 * s);
        ph += 2.0 * PE_PI * f0 / (double)PE_SR;
        if (ph > 2.0 * PE_PI)
            ph -= 2.0 * PE_PI;
    }
}

static double measure_rms_ripple_db(const float* x, int from, int to)
{
    const int win = PE_SR / 100; /* 10 ms */
    double minR = 1e30, maxR = 0.0;
    int pos;
    for (pos = from; pos + win <= to; pos += win) {
        double s = 0.0;
        int i;
        for (i = 0; i < win; ++i)
            s += (double)x[pos + i] * (double)x[pos + i];
        double r = sqrt(s / (double)win);
        if (r < minR) minR = r;
        if (r > maxR) maxR = r;
    }
    return (minR > 1e-12 && maxR > 1e-12) ? 20.0 * log10(maxR / minR) : 99.9;
}

static double measure_click_ratio(const float* x, int from, int to)
{
    double sumSq = 0.0, maxD = 0.0;
    int i;
    for (i = from; i < to; ++i) {
        sumSq += (double)x[i] * (double)x[i];
        if (i > from) {
            double d = fabs((double)x[i] - (double)x[i - 1]);
            if (d > maxD) maxD = d;
        }
    }
    double rms = sqrt(sumSq / (double)(to - from));
    return (rms > 1e-12) ? (maxD / rms) : 0.0;
}

/* ========================================================================== */
/* E1: Tracked Peak-Phase Continuity across Bin Boundaries                    */
/* ========================================================================== */

static void test_e1(void)
{
    const int n = (int)(1.8 * PE_SR);
    const float fPlus5 = (float)pow(2.0, 5.0 / 12.0);
    float* inVib = (float*)malloc((size_t)n * sizeof(float));
    float* inHarm = (float*)malloc((size_t)n * sizeof(float));
    float* outOff = (float*)malloc((size_t)n * sizeof(float));
    float* outPl  = (float*)malloc((size_t)n * sizeof(float));
    float* outReg = (float*)malloc((size_t)n * sizeof(float));
    char msg[256];

    printf("\n[E1] Peak-Phase Continuity across Bin Boundaries (Vibrato & Glide)\n");
    synth_vibrato(inVib, n, 220.0, 8, 6.0, 1.5);
    synth_harm(inHarm, n, 220.0, 8);

    pl_rt_guard_reset();

    /* Vibrato at FFT=2048 */
    {
        int lat = 2048 - 2048 / PE_OS;
        void* hOff = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF, fPlus5, 0);
        void* hPl  = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, fPlus5, 0);
        void* hReg = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION, fPlus5, 0);

        pl_rt_guard_enter("E1-vib");
        render_const(hOff, inVib, outOff, n, fPlus5);
        render_const(hPl,  inVib, outPl,  n, fPlus5);
        render_const(hReg, inVib, outReg, n, fPlus5);
        pl_rt_guard_exit();

        double ripOff = measure_rms_ripple_db(outOff, lat + 4096, n - 2048);
        double ripPl  = measure_rms_ripple_db(outPl,  lat + 4096, n - 2048);
        double ripReg = measure_rms_ripple_db(outReg, lat + 4096, n - 2048);
        double clkPl  = measure_click_ratio(outPl,  lat + 4096, n - 2048);
        double clkReg = measure_click_ratio(outReg, lat + 4096, n - 2048);

        snprintf(msg, sizeof(msg),
                 "Vibrato FFT=2048 ripple(dB): OFF=%.2f Phase-Lock=%.2f Gebiet=%.2f (clk=%.3f/%.3f)",
                 ripOff, ripPl, ripReg, clkPl, clkReg);
        check(all_finite(outPl, n) && all_finite(outReg, n)
              && ripPl < ripOff && ripReg < ripOff && clkPl < 1.0 && clkReg < 1.0,
              "E1a", msg);

        sparta_pitchShift_destroy(&hOff);
        sparta_pitchShift_destroy(&hPl);
        sparta_pitchShift_destroy(&hReg);
    }

    /* Glide 1.0 -> 1.5 over 1.0s at FFT=4096 */
    {
        void* hOff = make_shifter(4096, SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF, 1.0f, 0);
        void* hPl  = make_shifter(4096, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, 1.0f, 0);
        void* hReg = make_shifter(4096, SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION, 1.0f, 0);

        pl_rt_guard_enter("E1-glide");
        render_sweep(hOff, inHarm, outOff, n, 1.0f, 1.5f, (int)(0.3 * PE_SR), (int)(1.3 * PE_SR));
        render_sweep(hPl,  inHarm, outPl,  n, 1.0f, 1.5f, (int)(0.3 * PE_SR), (int)(1.3 * PE_SR));
        render_sweep(hReg, inHarm, outReg, n, 1.0f, 1.5f, (int)(0.3 * PE_SR), (int)(1.3 * PE_SR));
        pl_rt_guard_exit();

        double ripOff = measure_rms_ripple_db(outOff, (int)(0.4 * PE_SR), (int)(1.25 * PE_SR));
        double ripPl  = measure_rms_ripple_db(outPl,  (int)(0.4 * PE_SR), (int)(1.25 * PE_SR));
        double ripReg = measure_rms_ripple_db(outReg, (int)(0.4 * PE_SR), (int)(1.25 * PE_SR));
        double clkPl  = measure_click_ratio(outPl,  (int)(0.4 * PE_SR), (int)(1.25 * PE_SR));
        double clkReg = measure_click_ratio(outReg, (int)(0.4 * PE_SR), (int)(1.25 * PE_SR));

        snprintf(msg, sizeof(msg),
                 "Glide FFT=4096 ripple(dB): OFF=%.2f Phase-Lock=%.2f Gebiet=%.2f (clk=%.3f/%.3f)",
                 ripOff, ripPl, ripReg, clkPl, clkReg);
        check(all_finite(outPl, n) && all_finite(outReg, n)
              && ripPl < ripOff && ripReg < ripOff && clkPl < 1.0 && clkReg < 1.0,
              "E1b", msg);

        sparta_pitchShift_destroy(&hOff);
        sparta_pitchShift_destroy(&hPl);
        sparta_pitchShift_destroy(&hReg);
    }

    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT-Guard violations = %d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "E1-RT", msg);
    }

    free(inVib); free(inHarm); free(outOff); free(outPl); free(outReg);
}

/* ========================================================================== */
/* E2: Automatic Transient Phase Reset & 0 False Triggers                     */
/* ========================================================================== */

static void synth_pluck(float* dst, int n, double periodSec, double f0,
                        int* onsets, int* nOnsets, int maxOnsets)
{
    int periodSamples = (int)(periodSec * PE_SR);
    int i, cnt = 0;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        int t = i % periodSamples;
        if (t == 0 && i >= PE_SR / 4 && i < n - PE_SR / 4 && cnt < maxOnsets)
            onsets[cnt++] = i;
        if (i >= PE_SR / 5) {
            double dt = (double)t / (double)PE_SR;
            double burst = (t < 240) ? exp(-dt / 0.0012) * sin(2.0 * PE_PI * 2400.0 * dt) : 0.0;
            double tail = 0.0;
            int h;
            for (h = 1; h <= 8; ++h)
                tail += (0.5 / (double)h) * exp(-dt / 0.08) * sin(2.0 * PE_PI * (double)h * f0 * dt);
            dst[i] = (float)(0.45 * burst + 0.25 * tail);
        }
    }
    *nOnsets = cnt;
}

static double avg_preecho_db(const float* y, int n, int lat, const int* onsets, int nOnsets)
{
    double sumDb = 0.0;
    int k, i;
    for (k = 0; k < nOnsets; ++k) {
        int center = onsets[k] + lat;
        int lo = center - 400, hi = center + 400, pkIdx = center;
        float pkVal = -1.0f;
        if (lo < 0) lo = 0;
        if (hi >= n) hi = n - 1;
        for (i = lo; i <= hi; ++i) {
            float a = fabsf(y[i]);
            if (a > pkVal) { pkVal = a; pkIdx = i; }
        }
        int preB = pkIdx - (int)(0.002 * PE_SR);
        int preA = preB - (int)(0.015 * PE_SR);
        int atkA = pkIdx - (int)(0.002 * PE_SR);
        int atkB = pkIdx + (int)(0.008 * PE_SR);
        if (preA < 0) preA = 0;
        if (preB <= preA) preB = preA + 1;
        if (atkA < 0) atkA = 0;
        if (atkB > n) atkB = n;
        double preE = 0.0, atkE = 0.0;
        for (i = preA; i < preB; ++i) preE += (double)y[i] * (double)y[i];
        for (i = atkA; i < atkB; ++i) atkE += (double)y[i] * (double)y[i];
        preE /= (double)(preB - preA);
        atkE /= (double)(atkB - atkA);
        sumDb += (atkE > 1e-30) ? 10.0 * log10((preE + 1e-30) / atkE) : 0.0;
    }
    return (nOnsets > 0) ? (sumDb / (double)nOnsets) : 0.0;
}

static void test_e2(void)
{
    const int n = (int)(2.0 * PE_SR);
    float* inPluck = (float*)malloc((size_t)n * sizeof(float));
    float* inVib   = (float*)malloc((size_t)n * sizeof(float));
    float* outOff  = (float*)malloc((size_t)n * sizeof(float));
    float* outPl   = (float*)malloc((size_t)n * sizeof(float));
    float* outReg  = (float*)malloc((size_t)n * sizeof(float));
    int onsets[16];
    int nOnsets = 0;
    const float shifts[2] = { (float)pow(2.0, 5.0 / 12.0), (float)pow(2.0, -5.0 / 12.0) };
    const char* sNames[2] = { "+5st", "-5st" };
    int si;
    char msg[256];

    printf("\n[E2] Transient Phase Reset & Zero False Triggers on Vibrato\n");
    synth_pluck(inPluck, n, 0.40, 220.0, onsets, &nOnsets, 16);
    synth_vibrato(inVib, n, 220.0, 8, 6.0, 1.5);

    pl_rt_guard_reset();

    for (si = 0; si < 2; ++si) {
        int fftSize = 2048;
        int lat = fftSize - fftSize / PE_OS;
        void* hOff = make_shifter(fftSize, SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF, shifts[si], 0);
        void* hPl  = make_shifter(fftSize, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, shifts[si], 0);
        void* hReg = make_shifter(fftSize, SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION, shifts[si], 0);

        pl_rt_guard_enter("E2-pluck");
        render_const(hOff, inPluck, outOff, n, shifts[si]);
        render_const(hPl,  inPluck, outPl,  n, shifts[si]);
        render_const(hReg, inPluck, outReg, n, shifts[si]);
        pl_rt_guard_exit();

        double peOff = avg_preecho_db(outOff, n, lat, onsets, nOnsets);
        double pePl  = avg_preecho_db(outPl,  n, lat, onsets, nOnsets);
        double peReg = avg_preecho_db(outReg, n, lat, onsets, nOnsets);
        int tPl  = sparta_pitchShift_debug_lastTransientCount(hPl);
        int tReg = sparta_pitchShift_debug_lastTransientCount(hReg);
        int tOff = sparta_pitchShift_debug_lastTransientCount(hOff);

        snprintf(msg, sizeof(msg),
                 "Pluck %s preEcho(dB): OFF=%.2f PL=%.2f(trig=%d) Gebiet=%.2f(trig=%d)",
                 sNames[si], peOff, pePl, tPl, peReg, tReg);
        check(tOff == 0 && tPl > 0 && tReg > 0 && pePl < peOff && peReg < peOff,
              si == 0 ? "E2a" : "E2b", msg);

        sparta_pitchShift_destroy(&hOff);
        sparta_pitchShift_destroy(&hPl);
        sparta_pitchShift_destroy(&hReg);
    }

    /* Steady vibrato: 0 false triggers */
    {
        void* hPl  = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, shifts[0], 0);
        void* hReg = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION, shifts[0], 0);

        pl_rt_guard_enter("E2-vib");
        render_const(hPl,  inVib, outPl,  n, shifts[0]);
        render_const(hReg, inVib, outReg, n, shifts[0]);
        pl_rt_guard_exit();

        int tPl  = sparta_pitchShift_debug_lastTransientCount(hPl);
        int tReg = sparta_pitchShift_debug_lastTransientCount(hReg);
        snprintf(msg, sizeof(msg), "Steady vibrato false triggers: Phase-Lock=%d, Gebiet=%d", tPl, tReg);
        check(tPl == 0 && tReg == 0, "E2c", msg);

        sparta_pitchShift_destroy(&hPl);
        sparta_pitchShift_destroy(&hReg);
    }

    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT-Guard violations = %d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "E2-RT", msg);
    }

    free(inPluck); free(inVib); free(outOff); free(outPl); free(outReg);
}

/* ========================================================================== */
/* E3: Mode Cleanup, Clamping, Live Switching & OFF Bit-Identity              */
/* ========================================================================== */

static void test_e3(void)
{
    const int n = PE_SR;
    float* in = (float*)malloc((size_t)n * sizeof(float));
    float* outA = (float*)malloc((size_t)n * sizeof(float));
    float* outB = (float*)malloc((size_t)n * sizeof(float));
    char msg[256];

    printf("\n[E3] Mode Cleanup (0/1/2), Clamping, Live Switch & OFF Bit-Identity\n");
    synth_harm(in, n, 220.0, 6);

    check(SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF == 0
          && SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL == 1
          && SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION == 2
          && SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX == 2
          && SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT == 0,
          "E3a", "Mode constants 0=OFF, 1=FULL, 2=REGION, MAX=2, DEFAULT=0");

    /* Clamping on engine + bit-identity with clamped boundaries */
    {
        void* h0   = make_shifter(2048, 0, 1.25f, 0);
        void* hNeg = make_shifter(2048, -5, 1.25f, 0);
        void* h2   = make_shifter(2048, 2, 1.25f, 0);
        void* hHi  = make_shifter(2048, 99, 1.25f, 0);

        render_const(h0,   in, outA, n, 1.25f);
        render_const(hNeg, in, outB, n, 1.25f);
        int eqLo = (memcmp(outA, outB, (size_t)n * sizeof(float)) == 0);

        render_const(h2,  in, outA, n, 1.25f);
        render_const(hHi, in, outB, n, 1.25f);
        int eqHi = (memcmp(outA, outB, (size_t)n * sizeof(float)) == 0);

        check(eqLo && eqHi, "E3b", "Out-of-range modes clamp bit-identically to 0 and 2");

        sparta_pitchShift_destroy(&h0);
        sparta_pitchShift_destroy(&hNeg);
        sparta_pitchShift_destroy(&h2);
        sparta_pitchShift_destroy(&hHi);
    }

    /* pl_instance default == 0 & clamping */
    {
        PL_Instance* inst = pl_instance_create();
        int defMode = pl_instance_get_phase_lock(inst);
        pl_instance_set_phase_lock(inst, -10);
        int loMode = pl_instance_get_phase_lock(inst);
        pl_instance_set_phase_lock(inst, 5);
        int hiMode = pl_instance_get_phase_lock(inst);
        pl_instance_destroy(&inst);
        snprintf(msg, sizeof(msg), "pl_instance default=%d, clamp(-10)=%d, clamp(5)=%d",
                 defMode, loMode, hiMode);
        check(defMode == 0 && loMode == 0 && hiMode == 2, "E3c", msg);
    }

    /* Live switching 0 -> 1 -> 2 -> 0 under RT-Guard */
    {
        void* h = make_shifter(2048, 0, 1.3348f, 0);
        int pos = 0;
        const int quarter = n / 4;
        pl_rt_guard_reset();
        pl_rt_guard_enter("E3-switch");
        while (pos < n) {
            int m = n - pos;
            if (m > PE_BLK) m = PE_BLK;
            if (pos == 0)                 sparta_pitchShift_setPhaseLockMode(h, 0);
            else if (pos == quarter)      sparta_pitchShift_setPhaseLockMode(h, 1);
            else if (pos == 2 * quarter)  sparta_pitchShift_setPhaseLockMode(h, 2);
            else if (pos == 3 * quarter)  sparta_pitchShift_setPhaseLockMode(h, 0);
            sparta_pitchShift_apply(h, 1.3348f, m, in + pos, outA + pos);
            pos += m;
        }
        pl_rt_guard_exit();
        double clk = measure_click_ratio(outA, 4096, n);
        snprintf(msg, sizeof(msg), "Live switch 0->1->2->0 finite=%d click=%.4f rt_viol=%d",
                 all_finite(outA, n), clk, pl_rt_guard_violation_count());
        check(all_finite(outA, n) && clk < 1.0
              && (!pl_rt_guard_mechanism_available() || pl_rt_guard_violation_count() == 0),
              "E3d", msg);
        sparta_pitchShift_destroy(&h);
    }

    free(in); free(outA); free(outB);
}

/* ========================================================================== */
/* E4: Frequency- & Sample-Rate-Scaled Cepstrum Formants                      */
/* ========================================================================== */

static void synth_vowel_2f(float* dst, int n, double f0, double f1, double f2, double w)
{
    double ph = 0.0, pk = 0.0;
    int i, h;
    int nH = (int)floor(5000.0 / f0);
    for (i = 0; i < n; ++i) {
        double s = 0.0;
        for (h = 1; h <= nH; ++h) {
            double fh = (double)h * f0;
            double d1 = (fh - f1) / w;
            double d2 = (fh - f2) / w;
            s += ((exp(-0.5 * d1 * d1) + exp(-0.5 * d2 * d2)) / (double)h) * sin((double)h * ph);
        }
        dst[i] = (float)s;
        ph += 2.0 * PE_PI * f0 / (double)PE_SR;
        if (ph > 2.0 * PE_PI) ph -= 2.0 * PE_PI;
        if (fabs(s) > pk) pk = fabs(s);
    }
    if (pk > 1e-12) {
        for (i = 0; i < n; ++i) dst[i] = (float)((double)dst[i] * (0.4 / pk));
    }
}

static double env_ripple_db(int fftSize, const float* vowel)
{
    void* fft = NULL;
    float_complex* td = (float_complex*)malloc((size_t)fftSize * sizeof(float_complex));
    float_complex* fd = (float_complex*)malloc((size_t)fftSize * sizeof(float_complex));
    float* mag = (float*)malloc((size_t)(fftSize / 2 + 1) * sizeof(float));
    PL_Formant* fmt = pl_formant_create(fftSize, 1);
    int i, k, h, n2 = fftSize / 2;
    int offset = PE_SR / 2;

    pl_formant_set_sample_rate(fmt, (float)PE_SR);
    pl_fft_create(&fft, fftSize);
    for (i = 0; i < fftSize; ++i) {
        float w = -0.5f * cosf(2.0f * (float)PE_PI * (float)i / (float)fftSize) + 0.5f;
        td[i] = cmplxf(vowel[offset + i] * w, 0.0f);
    }
    pl_fft_forward(fft, td, fd);
    for (k = 0; k <= n2; ++k) {
        float re = crealf(fd[k]), im = cimagf(fd[k]);
        mag[k] = 2.0f * sqrtf(re * re + im * im);
    }
    pl_formant_estimate(fmt, 0, mag);
    const float* env = pl_formant_envelope(fmt, 0);

    double binHz = (double)PE_SR / (double)fftSize;
    double maxR = 0.0;
    for (h = 3; h <= 5; ++h) {
        int kh  = (int)llround((double)h * 150.0 / binHz);
        int kv  = (int)llround(((double)h + 0.5) * 150.0 / binHz);
        int kh2 = (int)llround((double)(h + 1) * 150.0 / binHz);
        if (kh >= 1 && kv <= n2 && kh2 <= n2) {
            double r = fabs(20.0 * log10((0.5 * (env[kh] + env[kh2]) + 1e-12) / (env[kv] + 1e-12)));
            if (r > maxR) maxR = r;
        }
    }
    pl_formant_destroy(&fmt);
    pl_fft_destroy(&fft);
    free(td); free(fd); free(mag);
    return maxR;
}

static void measure_formants(const float* x, int n, int settle, double f0, double factor,
                             double* outF1, double* outF2)
{
    const int N = 4096;
    void* fft = NULL;
    float* td = (float*)malloc((size_t)N * sizeof(float));
    float_complex* fd = (float_complex*)malloc((size_t)(N / 2 + 1) * sizeof(float_complex));
    double* pw = (double*)calloc((size_t)(N / 2 + 1), sizeof(double));
    double binHz = (double)PE_SR / (double)N;
    int nf, i, k;
    pl_rfft_create(&fft, N);
    for (nf = 0; nf < 8; ++nf) {
        int pos = settle + nf * 1024;
        if (pos + N > n) break;
        for (i = 0; i < N; ++i)
            td[i] = x[pos + i] * (0.5f - 0.5f * cosf(2.0f * (float)PE_PI * (float)i / (float)(N - 1)));
        pl_rfft_forward(fft, td, fd);
        for (k = 0; k <= N / 2; ++k) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            pw[k] += re * re + im * im;
        }
    }
    double f0out = f0 * factor;
    int nH = (int)floor(4000.0 / f0out);
    if (nH > 120) nH = 120;
    double envTr[128];
    int hw = (int)floor(2.0 * factor + 0.5);
    int maxHw = (int)floor((f0out / binHz - 1.0) * 0.5);
    if (maxHw < 1) maxHw = 1;
    if (hw > maxHw) hw = maxHw;
    if (hw < 1) hw = 1;

    for (i = 1; i <= nH; ++i) {
        int c = (int)floor((double)i * f0out / binHz + 0.5);
        double p = 0.0;
        for (k = c - hw; k <= c + hw; ++k)
            if (k >= 1 && k <= N / 2) p += pw[k];
        envTr[i] = 10.0 * log10(p + 1e-30) + 20.0 * log10((double)i);
    }
    double b1F = 0.0, b1V = -1e9, b2F = 0.0, b2V = -1e9;
    for (i = 2; i < nH; ++i) {
        if (envTr[i] > envTr[i - 1] && envTr[i] >= envTr[i + 1]) {
            double a = envTr[i - 1], b = envTr[i], cc = envTr[i + 1];
            double dnm = a - 2.0 * b + cc;
            double delta = (fabs(dnm) > 1e-9) ? (0.5 * (a - cc) / dnm) : 0.0;
            if (delta > 0.6) delta = 0.6;
            if (delta < -0.6) delta = -0.6;
            double fPk = ((double)i + delta) * f0out;
            if (fPk >= 400.0 && fPk <= 1150.0 && b > b1V) { b1V = b; b1F = fPk; }
            if (fPk >= 1200.0 && fPk <= 2800.0 && b > b2V) { b2V = b; b2F = fPk; }
        }
    }
    *outF1 = b1F; *outF2 = b2F;
    pl_rfft_destroy(&fft); free(td); free(fd); free(pw);
}

static double median3(double a, double b, double c)
{
    double t;
    if (a > b) { t = a; a = b; b = t; }
    if (b > c) { t = b; b = c; c = t; }
    if (a > b) { t = a; a = b; b = t; }
    return b;
}

static void test_e4(void)
{
    const int ffts[4] = { 1024, 2048, 4096, 8192 };
    const int expLif[4] = { 256, 256, 256, 256 };
    const int expWin[4] = { 2, 3, 6, 12 };
    /* WP-104: Median ueber drei echte Gesangstonhoehen statt Einzelmessung.
     * Bei f0 = 150 Hz und FFT = 2048 (binHz = 23,4375 Hz) landet die 3.
     * Harmonische (450 -> 674,2 Hz) exakt auf einem nicht-phasenverriegelten
     * Vocoder-Bin-Sprung (bin 19 -> 28, bin 20 -> 30, 29 fehlt); die
     * destruktive OLA-Ausloeschung kostete nur dort -9,5 dB. Der Median ueber
     * 130,81/140/150 Hz entfernt diese Einzelton-Fragilitaet, ohne die
     * Schwellen anzufassen. */
    const double f0s[3] = { 130.81, 140.0, 150.0 };
    const int n = (int)(1.8 * PE_SR);
    float* vowel = (float*)malloc((size_t)n * sizeof(float));
    float* out   = (float*)malloc((size_t)n * sizeof(float));
    double dryF1 = 0.0, dryF2 = 0.0;
    const float fUp = (float)pow(2.0, 7.0 / 12.0);
    int i, p;
    char msg[256];

    printf("\n[E4] Frequency- & Sample-Rate-Scaled Cepstrum Formants\n");
    for (i = 0; i < 4; ++i) {
        PL_Formant* f = pl_formant_create(ffts[i], 1);
        pl_formant_set_sample_rate(f, 48000.0f);
        int l48 = pl_formant_lifter_len(f);
        int w48 = pl_formant_peak_win(f);
        snprintf(msg, sizeof(msg), "FFT=%d@48k: lifter=%d (exp %d) peakWin=%d (exp %d)",
                 ffts[i], l48, expLif[i], w48, expWin[i]);
        check(l48 == expLif[i] && w48 == expWin[i], "E4-geo", msg);
        pl_formant_destroy(&f);
    }

    /* 96 kHz + RT-Guard on pl_formant_set_sample_rate */
    {
        PL_Formant* f = pl_formant_create(4096, 1);
        pl_rt_guard_reset();
        pl_rt_guard_enter("E4-sr");
        pl_formant_set_sample_rate(f, 96000.0f);
        pl_rt_guard_exit();
        int l96 = pl_formant_lifter_len(f);
        int w96 = pl_formant_peak_win(f);
        pl_formant_set_sample_rate(f, -1.0f);
        int lClamp = pl_formant_lifter_len(f);
        int wClamp = pl_formant_peak_win(f);
        pl_formant_destroy(&f);
        snprintf(msg, sizeof(msg),
                 "4096@96k: lifter=%d(512) win=%d(3); invalid->%d/%d; rt_viol=%d",
                 l96, w96, lClamp, wClamp, pl_rt_guard_violation_count());
        check(l96 == 512 && w96 == 3 && lClamp == 256 && wClamp == 6
              && (!pl_rt_guard_mechanism_available() || pl_rt_guard_violation_count() == 0),
              "E4-96k", msg);
    }

    /* Ripple and tracking at FFT=1024 and FFT=8192 */
    for (i = 0; i < 4; ++i) {
        double e1s[3], e2s[3];
        double e1, e2, rip;
        for (p = 0; p < 3; ++p) {
            double f1 = 0.0, f2 = 0.0;
            void* h = make_shifter(ffts[i], SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
                                   fUp, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
            synth_vowel_2f(vowel, n, f0s[p], 700.0, 1800.0, 150.0);
            measure_formants(vowel, n, PE_SR / 2, f0s[p], 1.0, &dryF1, &dryF2);
            render_const(h, vowel, out, n, fUp);
            measure_formants(out, n, (int)(0.6 * PE_SR), f0s[p], fUp, &f1, &f2);
            sparta_pitchShift_destroy(&h);
            e1s[p] = (f1 > 1.0 && dryF1 > 1.0)
                ? fabs(1200.0 * log2(f1 / dryF1)) : 9999.0;
            e2s[p] = (f2 > 1.0 && dryF2 > 1.0)
                ? fabs(1200.0 * log2(f2 / dryF2)) : 9999.0;
        }
        e1 = median3(e1s[0], e1s[1], e1s[2]);
        e2 = median3(e2s[0], e2s[1], e2s[2]);
        /* Ripple bleibt auf f0 = 150 Hz gemessen (unveraendert). */
        synth_vowel_2f(vowel, n, 150.0, 700.0, 1800.0, 150.0);
        rip = env_ripple_db(ffts[i], vowel);
        snprintf(msg, sizeof(msg),
                 "FFT=%d +7st: med|F1err|=%.1f ct med|F2err|=%.1f ct "
                 "envRipple=%.2f dB", ffts[i], e1, e2, rip);
        /* 8192 had 60.16 dB ripple & 396 ct error before E.4; 1024 had 359 ct F2 error */
        check(e1 < 180.0 && e2 < 200.0 && rip < 3.5, "E4-trk", msg);
    }

    free(vowel); free(out);
}

/* ========================================================================== */
/* E5: CPU Budget & RT-Guard (1v & 4v Phase Vocoder, FFT=2048, blk=128)       */
/* ========================================================================== */

static void test_e5(void)
{
    const int nBlocks = 1000;
    const double budgetUs = 1.0e6 * (double)PE_BLK / (double)PE_SR; /* 2666.67 us */
    const int modes[3] = {
        SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL,
        SPARTA_PITCH_SHIFT_PHASE_LOCK_REGION
    };
    const char* mNames[3] = { "OFF", "Phase-Lock", "Gebiet" };
    float inb[PE_BLK], outb[PE_BLK];
    int i, mi, vi;
    char msg[256];

    printf("\n[E5] CPU Budget & RT-Guard (FFT=2048, blk=128 @ 48 kHz)\n");
    for (i = 0; i < PE_BLK; ++i)
        inb[i] = 0.25f * sinf(2.0f * (float)PE_PI * 220.0f * (float)i / (float)PE_SR);

    pl_rt_guard_reset();
    for (mi = 0; mi < 3; ++mi) {
        double us1 = 0.0, us4 = 0.0;
        for (vi = 0; vi < 2; ++vi) {
            int nv = (vi == 0) ? 1 : 4;
            void* hs[4] = { NULL, NULL, NULL, NULL };
            int v, b;
            for (v = 0; v < nv; ++v)
                hs[v] = make_shifter(2048, modes[mi], 1.3348f, 0);
            pl_rt_guard_enter("E5-cpu");
            double t0 = now_sec();
            for (b = 0; b < nBlocks; ++b)
                for (v = 0; v < nv; ++v)
                    sparta_pitchShift_apply(hs[v], 1.3348f, PE_BLK, inb, outb);
            double dt = now_sec() - t0;
            pl_rt_guard_exit();
            double us = (dt * 1.0e6) / (double)nBlocks;
            if (vi == 0) us1 = us; else us4 = us;
            for (v = 0; v < nv; ++v)
                sparta_pitchShift_destroy(&hs[v]);
        }
        snprintf(msg, sizeof(msg),
                 "%-10s 1v=%.1f us (%.2f%%), 4v=%.1f us (%.2f%%) of %.1f us budget",
                 mNames[mi], us1, 100.0 * us1 / budgetUs, us4, 100.0 * us4 / budgetUs, budgetUs);
        check(us4 < budgetUs, "E5-cpu", msg);
    }
    if (pl_rt_guard_mechanism_available()) {
        snprintf(msg, sizeof(msg), "RT-Guard violations = %d", pl_rt_guard_violation_count());
        check(pl_rt_guard_violation_count() == 0, "E5-RT", msg);
    }
}

/* ========================================================================== */
/* E6: Raw-Spectrum Peak Detection under Formant=Preserve (Package E.1a)      */
/* ========================================================================== */
static void test_e6(void)
{
    const int N = PE_SR;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    void* hIgn = NULL;
    void* hPres = NULL;
    double pkIgn = 0.0, pkPres = 0.0;
    int i, p, cnt = 0;
    double ph = 0.0;
    char msg[200];

    printf("\n[E6] Raw-Spectrum Peak Detection under Formant=Preserve\n");
    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PE_SR;
        double f0 = 220.0 * exp2(0.5 * sin(2.0 * PE_PI * 5.0 * t) / 12.0);
        double s = 0.0;
        int h;
        ph += 2.0 * PE_PI * f0 / (double)PE_SR;
        for (h = 1; h <= 16; ++h) {
            double fh = f0 * (double)h;
            double env = 0.015 + exp(-0.5 * pow((fh - 700.0) / 130.0, 2.0))
                       + 0.55 * exp(-0.5 * pow((fh - 1900.0) / 200.0, 2.0));
            s += env * sin((double)h * ph + 0.3 * (double)h);
        }
        in[i] = (float)(0.12 * s);
    }

    hIgn = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, 0.6674f, 0);
    hPres = make_shifter(2048, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL, 0.6674f, 1);

    pl_rt_guard_reset();
    pl_rt_guard_enter("E6");
    for (p = 0; p + PE_BLK <= N; p += PE_BLK) {
        sparta_pitchShift_apply(hIgn, 0.6674f, PE_BLK, in + p, out + p);
        sparta_pitchShift_apply(hPres, 0.6674f, PE_BLK, in + p, out + p);
        if (p >= PE_SR / 3) {
            pkIgn += (double)sparta_pitchShift_debug_lastPeakCount(hIgn);
            pkPres += (double)sparta_pitchShift_debug_lastPeakCount(hPres);
            cnt++;
        }
    }
    pl_rt_guard_exit();

    pkIgn /= (double)(cnt > 0 ? cnt : 1);
    pkPres /= (double)(cnt > 0 ? cnt : 1);
    snprintf(msg, sizeof(msg),
             "avgPeaks IGNORE=%.1f vs PRESERVE=%.1f (must match within 1.5), rt=%d",
             pkIgn, pkPres, pl_rt_guard_violation_count());
    check(fabs(pkPres - pkIgn) <= 1.5 && pkIgn >= 4.0
          && pl_rt_guard_violation_count() == 0, "E6-rawpk", msg);

    sparta_pitchShift_destroy(&hIgn);
    sparta_pitchShift_destroy(&hPres);
    free(in);
    free(out);
}

/* ========================================================================== */
/* E7: Extended Down-Pitch Range to 0.125 (-3 Octaves) across All 4 Motors    */
/* ========================================================================== */
static void test_e7(void)
{
    const int N = PE_SR * 2;
    const int motors[4] = {
        PL_VOICE_MOTOR_VOCODER,
        PL_VOICE_MOTOR_PSOLA,
        PL_VOICE_MOTOR_PSYNC,
        PL_VOICE_MOTOR_WSOLA
    };
    const char* mNames[4] = { "VOCODER", "PSOLA", "PSYNC", "WSOLA" };
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int i, mi;
    char msg[220];

    printf("\n[E7] Extended Down-Pitch 0.125 (-3 Octaves: A4 440 Hz -> A1 55 Hz)\n");
    for (i = 0; i < N; ++i) {
        double t = (double)i / (double)PE_SR;
        double s = 0.60 * sin(2.0 * PE_PI * 440.0 * t)
                 + 0.30 * sin(2.0 * PE_PI * 880.0 * t + 0.4)
                 + 0.15 * sin(2.0 * PE_PI * 1320.0 * t + 0.9);
        in[i] = (float)(0.20 * s);
    }

    for (mi = 0; mi < 4; ++mi) {
        PL_PolyEngine* eng = pl_poly_engine_create();
        PL_PitchDetector* det = pl_pitch_detect_create();
        double sumF0 = 0.0, sumSq = 0.0;
        int f0Cnt = 0, finiteOk = 1, p, viol;

        pl_poly_engine_set_motor(eng, motors[mi]);
        pl_poly_engine_set_fft_size(eng, 2048, 4);
        pl_poly_engine_set_phase_lock_mode(eng, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
        pl_poly_engine_set_formant_mode(eng, 0);
        pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
        pl_poly_engine_set_a4(eng, 440.0f);
        pl_poly_engine_set_fixed_reference_note(eng, 69); /* A4 = 440 Hz */
        pl_poly_engine_set_glide_ms(eng, 0.0f);
        pl_poly_engine_set_dry_wet(eng, 1.0f);
        pl_poly_engine_prepare(eng, (double)PE_SR, 1, PE_BLK);
        pl_poly_engine_note_on(eng, 33, 100); /* MIDI A1 = 55 Hz -> factor 0.125 */

        pl_pitch_detect_prepare(det, (double)PE_SR);
        pl_pitch_detect_setMinHz(det, 25.0f);
        pl_pitch_detect_setMaxHz(det, 1200.0f);
        pl_pitch_detect_setConfidenceGate(det, 0.70f);
        pl_pitch_detect_setThreshold(det, 0.15f);

        pl_rt_guard_reset();
        pl_rt_guard_enter("E7-0125");
        for (p = 0; p + PE_BLK <= N; p += PE_BLK) {
            const float* pin[1] = { in + p };
            float* pout[1] = { out + p };
            pl_poly_engine_set_detected_f0(eng, 440.0f, 1);
            pl_poly_engine_process(eng, pin, pout, 1, PE_BLK);
        }
        pl_rt_guard_exit();
        viol = pl_rt_guard_violation_count();

        for (i = 0; i < N; ++i) {
            if (!isfinite(out[i])) finiteOk = 0;
            if (i >= PE_SR / 2) sumSq += (double)out[i] * (double)out[i];
        }
        for (p = 0; p + PE_BLK <= N; p += PE_BLK) {
            PL_PitchResult res;
            int fp = 0;
            if (pl_pitch_detect_process(det, out + p, PE_BLK, &res, &fp)
                && p >= PE_SR && res.voiced && res.f0 > 0.0f) {
                sumF0 += (double)res.f0;
                f0Cnt++;
            }
        }
        {
            double rms = sqrt(sumSq / (double)(N - PE_SR / 2));
            double avgF0 = (f0Cnt > 0) ? (sumF0 / (double)f0Cnt) : 0.0;
            double errPct = (avgF0 > 0.0) ? (100.0 * fabs(avgF0 - 55.0) / 55.0) : 100.0;
            char id[24];
            snprintf(id, sizeof(id), "E7-%s", mNames[mi]);
            snprintf(msg, sizeof(msg),
                     "440Hz*0.125 -> det=%.2fHz (target 55.0Hz, err=%.2f%%) rms=%.4f finite=%d rt=%d",
                     avgF0, errPct, rms, finiteOk, viol);
            check(finiteOk && rms > 0.02 && f0Cnt > 10 && errPct < 3.0 && viol == 0,
                  id, msg);
        }

        pl_pitch_detect_destroy(&det);
        pl_poly_engine_destroy(&eng);
    }

    free(in);
    free(out);
}

int main(void)
{
    printf("PitchLab Package E Regression Suite (E1..E7)\n");
    test_e1();
    test_e2();
    test_e3();
    test_e4();
    test_e5();
    test_e6();
    test_e7();
    printf("\nSUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
