/*
 * PitchLab - audio freeze / seamless vocal loop engine (WP-114 / WP-114b).
 *
 * Pure C11. All allocation happens in pl_freeze_prepare(). The audio path is
 * allocation-, lock-, log- and memcpy-free: capture swaps two pre-allocated
 * ring buffers and playback reads with modular indexing. RMS normalisation
 * uses a pre-accumulated 128-sample block-energy ring; phase alignment runs a
 * deterministic correlation search.
 *
 * WP-114b loop modes:
 *   Smooth Pad  - WSOLA-style Rate-0 wandering phase-aligned Hann grains with
 *                 per-grain RMS levelling and exact energy-preserving fades.
 *   Phase Loop  - forward loop with center-aligned correlation and exact
 *                 energy-preserving crossfade.
 *   Ping-Pong   - forward<->reverse loop with center-aligned turnarounds and
 *                 exact energy-preserving crossfades.
 */
#include "pl_freeze.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L) \
    && !defined(__STDC_NO_ATOMICS__)
#  include <stdatomic.h>
#  define PL_FREEZE_HAS_ATOMICS 1
typedef _Atomic int   PL_FreezeAtomicInt;
typedef _Atomic float PL_FreezeAtomicFloat;
static void fz_init_i(PL_FreezeAtomicInt* a, int v)
{
    atomic_init(a, v);
}
static void fz_init_f(PL_FreezeAtomicFloat* a, float v)
{
    atomic_init(a, v);
}
static void fz_store_i_rel(PL_FreezeAtomicInt* a, int v)
{
    atomic_store_explicit(a, v, memory_order_release);
}
static int fz_load_i_acq(PL_FreezeAtomicInt* a)
{
    return atomic_load_explicit(a, memory_order_acquire);
}
static void fz_store_i_rlx(PL_FreezeAtomicInt* a, int v)
{
    atomic_store_explicit(a, v, memory_order_relaxed);
}
static int fz_load_i_rlx(const PL_FreezeAtomicInt* a)
{
    return atomic_load_explicit((PL_FreezeAtomicInt*)a,
                                memory_order_relaxed);
}
static void fz_store_f_rlx(PL_FreezeAtomicFloat* a, float v)
{
    atomic_store_explicit(a, v, memory_order_relaxed);
}
static float fz_load_f_rlx(const PL_FreezeAtomicFloat* a)
{
    return atomic_load_explicit((PL_FreezeAtomicFloat*)a,
                                memory_order_relaxed);
}
#else
#  define PL_FREEZE_HAS_ATOMICS 0
typedef int   PL_FreezeAtomicInt;
typedef float PL_FreezeAtomicFloat;
static void fz_init_i(PL_FreezeAtomicInt* a, int v) { *a = v; }
static void fz_init_f(PL_FreezeAtomicFloat* a, float v) { *a = v; }
static void fz_store_i_rel(PL_FreezeAtomicInt* a, int v) { *a = v; }
static int fz_load_i_acq(PL_FreezeAtomicInt* a) { return *a; }
static void fz_store_i_rlx(PL_FreezeAtomicInt* a, int v) { *a = v; }
static int fz_load_i_rlx(const PL_FreezeAtomicInt* a) { return *a; }
static void fz_store_f_rlx(PL_FreezeAtomicFloat* a, float v) { *a = v; }
static float fz_load_f_rlx(const PL_FreezeAtomicFloat* a) { return *a; }
#endif

#define PL_FREEZE_DENORMAL_EPS ( 1.0e-20f )
#define PL_FREEZE_PI_F         ( 3.14159265358979323846f )

struct PL_Freeze {
    double sampleRate;
    int    prepared;
    int    cap;
    int    capMask;
    int    maxRecLen;

    /* Double-buffered storage allocated once in prepare(). liveBuf is the
     * continuously recorded input ring; playBuf is the active loop buffer.
     * Capture swaps the two pointers in O(1) (zero memcpy). */
    float* bufA;
    float* bufB;
    float* liveBuf;
    float* playBuf;

    int       liveWritePos;
    int       liveFilled;
    long long liveTotal;

    /* 128-sample block energy ring for capture RMS/peak measurement. */
    int       rmsCap;
    int       rmsMask;
    float*    rmsSq;
    float*    rmsPeak;
    double    curBlkSumSq;
    float     curBlkPeak;
    int       curBlkCount;

    /* Configuration (audio-thread working copy). Targets are written
     * lock-free by the control thread and applied at the next process(). */
    int    mode;
    float  xfadePct;
    int    autoLevel;
    PL_FreezeAtomicInt   modeTarget;
    PL_FreezeAtomicFloat xfadePctTarget;
    PL_FreezeAtomicInt   autoLevelTarget;

    /* Transport state. */
    int    state;                /* PL_FreezeState */
    int    wasFrozenBeforeRec;
    int    loopOrigin;           /* start offset in playBuf ring */
    int    loopLen;              /* captured loop length in samples */

    /* Smooth Pad geometry + grain state. */
    int      padHop;
    int      padGrainLen;
    int      padMaxStart;
    int      padSearchMax;
    int      padCov;
    int      padCOff;
    int      padStart[2];
    int      padAge[2];
    float    padGain[2];
    float    padCorr[2];
    double   padWander;
    double   padDir;
    uint32_t padRng;

    /* Phase Loop geometry. */
    int    xfLen;
    int    effPeriod;
    int    playPhase;
    float  loopCorr;

    /* Ping-Pong geometry + 4-state playback. */
    int    ppXfLen;
    int    ppHiFwdStart;
    int    ppHiRevStart;
    int    ppLoRevStart;
    int    ppLoFwdStart;
    int    ppState;              /* 0 fwd, 1 hi xfade, 2 rev, 3 lo xfade */
    int    ppPos;
    int    ppStep;
    float  ppHiCorr;
    float  ppLoCorr;

    /* WP-114c: zero-allocation 15-ms transition crossfade when Loop
     * Crossfade or Freeze Mode changes while frozen (reads playBuf). */
    int    reFadeTotal;
    int    reFadePos;
    int    reOldPos;
    int    reOldDir;
    /* Audit D3: 25-ms debounce for live xfadePct reconfigurations. */
    int    reconfigCooldown;
    /* Audit D3: 2-grain Smooth-Pad snapshot for click-free outgoing
     * transition (both grains + per-grain gain/correlation). */
    int    reOldIsPad;
    int    rePadStart[2];
    int    rePadAge[2];
    int    rePadHop;
    float  rePadGain[2];
    float  rePadCorr;

    /* Hold-to-sample bookkeeping. */
    long long recStartAbs;
    int       recLen;
    int       recWaveLastBin;

    /* Live <-> frozen equal-power blend. */
    float mixEnv;
    float mixEnvStep;

    /* Auto level. */
    float loopRms;
    float loopPeak;
    float computedNormGain;
    float curNormGain;
    float normSlewCoef;

    /* Telemetry (audio-thread working copy). */
    float playPos01;
    float playPos2;
    /* Audit D3: lock-free telemetry mirrors (audio thread writes, any
     * thread may read; keeps get_xfade_eff_ms TSan-clean). */
    PL_FreezeAtomicInt   telState;
    PL_FreezeAtomicInt   telLoopLen;
    PL_FreezeAtomicInt   telRecLen;
    PL_FreezeAtomicFloat telPlayPos01;
    PL_FreezeAtomicFloat telPlayPos2;
    PL_FreezeAtomicFloat telCurNormGain;

    /* 128-bin min/max waveform preview (preallocated, no heap). */
    float waveMin[PL_FREEZE_WAVE_BINS];
    float waveMax[PL_FREEZE_WAVE_BINS];
};

static float freeze_store_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_FREEZE_DENORMAL_EPS)
        return 0.0f;
    return v;
}

static float freeze_out_sanitize(float v)
{
    if (!isfinite(v))
        return 0.0f;
    if (fabsf(v) < PL_FREEZE_DENORMAL_EPS)
        return 0.0f;
    return v;
}

static int freeze_clampi(int v, int lo, int hi)
{
    if (hi < lo)
        hi = lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float freeze_clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* Audit D3: publish audio-thread telemetry to the atomic mirrors. One relaxed
 * store per field per block; readers can never race with the DSP state. */
static void freeze_publish_telemetry(PL_Freeze* f)
{
    if (f == NULL)
        return;
    fz_store_i_rlx(&f->telState, f->state);
    fz_store_i_rlx(&f->telLoopLen, f->loopLen);
    fz_store_i_rlx(&f->telRecLen, f->recLen);
    fz_store_f_rlx(&f->telPlayPos01, f->playPos01);
    fz_store_f_rlx(&f->telPlayPos2, f->playPos2);
    fz_store_f_rlx(&f->telCurNormGain, f->curNormGain);
}

/* Audit D3: sample-rate scale for the correlation search grid. */
static int freeze_sr_scale(double sr)
{
    if (sr > 108000.0) return 4;
    if (sr > 54000.0)  return 2;
    return 1;
}

static void freeze_clear_wave(PL_Freeze* f)
{
    memset(f->waveMin, 0, sizeof(f->waveMin));
    memset(f->waveMax, 0, sizeof(f->waveMax));
}

static void freeze_reset_live_accum(PL_Freeze* f)
{
    f->liveWritePos = 0;
    f->liveFilled = 0;
    f->liveTotal = 0;
    f->curBlkSumSq = 0.0;
    f->curBlkPeak = 0.0f;
    f->curBlkCount = 0;
}

static void freeze_push_live(PL_Freeze* f, float raw)
{
    const float x = freeze_store_sanitize(raw);
    const double sq = (double)x * (double)x;

    f->liveBuf[f->liveWritePos] = x;
    f->liveWritePos++;
    if (f->liveWritePos >= f->cap)
        f->liveWritePos = 0;
    if (f->liveFilled < f->cap)
        f->liveFilled++;

    f->curBlkSumSq += sq;
    if (fabsf(x) > f->curBlkPeak)
        f->curBlkPeak = fabsf(x);
    f->curBlkCount++;
    if (f->curBlkCount >= PL_FREEZE_RMS_BLOCK) {
        const long long seq = f->liveTotal / PL_FREEZE_RMS_BLOCK;
        const int idx = (int)(seq & (long long)f->rmsMask);
        f->rmsSq[idx] = (float)(f->curBlkSumSq / (double)PL_FREEZE_RMS_BLOCK);
        f->rmsPeak[idx] = f->curBlkPeak;
        f->curBlkSumSq = 0.0;
        f->curBlkPeak = 0.0f;
        f->curBlkCount = 0;
    }
    f->liveTotal++;
}

/* Read an absolute sample of the current live cycle (still in liveBuf). */
static float freeze_live_abs(const PL_Freeze* f, long long absIdx)
{
    long long p;
    if (absIdx < f->liveTotal - (long long)f->liveFilled
        || absIdx >= f->liveTotal)
        return 0.0f;
    p = absIdx & (long long)f->capMask;
    return f->liveBuf[(int)p];
}

/* Read a loop-relative sample from playBuf after the buffer swap. */
static float freeze_loop_at(const PL_Freeze* f, int idx)
{
    int p;
    if (f->cap <= 0)
        return 0.0f;
    p = (f->loopOrigin + idx) & f->capMask;
    return f->playBuf[p];
}

/* ------------------------------------------------------------------ */
/*                     RMS / peak capture measurement                 */
/* ------------------------------------------------------------------ */

static void freeze_measure_region_live(const PL_Freeze* f,
                                       long long startAbs, int len,
                                       float* rmsOut, float* peakOut)
{
    double sumSq = 0.0;
    float peak = 0.0f;
    long long endAbs = startAbs + (long long)len;
    const long long availStart = f->liveTotal - (long long)f->liveFilled;
    const long long committedBlocks = f->liveTotal / PL_FREEZE_RMS_BLOCK;
    int i;

    if (rmsOut != NULL) *rmsOut = 0.0f;
    if (peakOut != NULL) *peakOut = 0.0f;
    if (len <= 0)
        return;

    if (startAbs < availStart)
        startAbs = availStart;
    if (endAbs > f->liveTotal)
        endAbs = f->liveTotal;
    if (endAbs <= startAbs)
        return;
    len = (int)(endAbs - startAbs);
    if (len <= 0)
        return;

    {
        const long long bStart = (startAbs + PL_FREEZE_RMS_BLOCK - 1)
                                 / PL_FREEZE_RMS_BLOCK;
        const long long bEnd = endAbs / PL_FREEZE_RMS_BLOCK;

        if (len < 256 || bStart >= bEnd) {
            for (i = 0; i < len; ++i) {
                const float x = freeze_live_abs(f, startAbs + i);
                const double sq = (double)x * (double)x;
                sumSq += sq;
                if (fabsf(x) > peak)
                    peak = fabsf(x);
            }
        } else {
            long long b;
            const long long firstSample = bStart * PL_FREEZE_RMS_BLOCK;
            const long long lastSample = bEnd * PL_FREEZE_RMS_BLOCK;
            const int prefix = (int)(firstSample - startAbs);
            const int suffix = (int)(endAbs - lastSample);

            for (i = 0; i < prefix; ++i) {
                const float x = freeze_live_abs(f, startAbs + i);
                const double sq = (double)x * (double)x;
                sumSq += sq;
                if (fabsf(x) > peak)
                    peak = fabsf(x);
            }
            for (b = bStart; b < bEnd; ++b) {
                if (b < 0 || b >= committedBlocks)
                    continue;
                {
                    const int idx = (int)(b & (long long)f->rmsMask);
                    sumSq += (double)f->rmsSq[idx]
                             * (double)PL_FREEZE_RMS_BLOCK;
                    if (f->rmsPeak[idx] > peak)
                        peak = f->rmsPeak[idx];
                }
            }
            for (i = 0; i < suffix; ++i) {
                const float x = freeze_live_abs(f, lastSample + i);
                const double sq = (double)x * (double)x;
                sumSq += sq;
                if (fabsf(x) > peak)
                    peak = fabsf(x);
            }
        }
    }

    if (rmsOut != NULL)
        *rmsOut = (float)sqrt(sumSq / (double)len);
    if (peakOut != NULL)
        *peakOut = peak;
}

/* ------------------------------------------------------------------ */
/*                    Crossfade + correlation helpers                 */
/* ------------------------------------------------------------------ */

/* Exact energy-preserving raised-cosine crossfade for measured correlation
 * rho in [-0.5, +1.0]. Guarantees constant RMS for coherent through
 * uncorrelated down to anti-correlated material. */
static void freeze_energy_xfade(float u, float rho, float* wOut, float* wIn)
{
    const float cu = freeze_clampf(u, 0.0f, 1.0f);
    const float cr = freeze_clampf(rho, -0.5f, 1.0f);
    const float hIn  = 0.5f - 0.5f * cosf(PL_FREEZE_PI_F * cu);
    const float hOut = 1.0f - hIn;
    const float denom = sqrtf(hOut * hOut + hIn * hIn
                              + 2.0f * cr * hOut * hIn + 1.0e-12f);
    *wOut = hOut / denom;
    *wIn  = hIn  / denom;
}

static float freeze_corr_forward(const PL_Freeze* f,
                                 int idxA, int idxB, int count, int stride)
{
    double dot = 0.0, eA = 0.0, eB = 0.0;
    int i;
    if (stride < 1)
        stride = 1;
    for (i = 0; i < count; i += stride) {
        const int ia = idxA + i;
        const int ib = idxB + i;
        if (ia < 0 || ia >= f->loopLen || ib < 0 || ib >= f->loopLen)
            break;
        {
            const double a = (double)freeze_loop_at(f, ia);
            const double b = (double)freeze_loop_at(f, ib);
            dot += a * b;
            eA += a * a;
            eB += b * b;
        }
    }
    if (eA <= 1.0e-12 || eB <= 1.0e-12)
        return 0.0f;
    return (float)(dot / sqrt(eA * eB + 1.0e-12));
}

/* Compare forward sequence at fwdStart+i against reverse sequence at
 * revStart-i (center-aligned phase match for Ping-Pong turnarounds). */
static float freeze_corr_reverse(const PL_Freeze* f,
                                 int fwdStart, int revStart,
                                 int count, int stride)
{
    double dot = 0.0, eA = 0.0, eB = 0.0;
    int i;
    if (stride < 1)
        stride = 1;
    for (i = 0; i < count; i += stride) {
        const int ia = fwdStart + i;
        const int ib = revStart - i;
        if (ia < 0 || ia >= f->loopLen || ib < 0 || ib >= f->loopLen)
            break;
        {
            const double a = (double)freeze_loop_at(f, ia);
            const double b = (double)freeze_loop_at(f, ib);
            dot += a * b;
            eA += a * a;
            eB += b * b;
        }
    }
    if (eA <= 1.0e-12 || eB <= 1.0e-12)
        return 0.0f;
    return (float)(dot / sqrt(eA * eB + 1.0e-12));
}

static float freeze_loop_rms(const PL_Freeze* f, int start, int len,
                             int stride)
{
    double s2 = 0.0;
    int i, cnt = 0;
    if (stride < 1)
        stride = 1;
    for (i = 0; i < len; i += stride) {
        const int idx = start + i;
        if (idx < 0 || idx >= f->loopLen)
            continue;
        {
            const double x = (double)freeze_loop_at(f, idx);
            s2 += x * x;
            cnt++;
        }
    }
    if (cnt <= 0)
        return 0.0f;
    return (float)sqrt(s2 / (double)cnt);
}

/* ------------------------------------------------------------------ */
/*                       Waveform preview bins                        */
/* ------------------------------------------------------------------ */

static void freeze_build_waveform(PL_Freeze* f)
{
    int i;
    const int len = f->loopLen;

    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        f->waveMin[i] = 1.0e9f;
        f->waveMax[i] = -1.0e9f;
    }
    if (len > 0) {
        int step = len / 2048;
        if (step < 1)
            step = 1;
        for (i = 0; i < len; i += step) {
            int bin = (int)(((long long)i * PL_FREEZE_WAVE_BINS)
                            / (long long)len);
            float x;
            if (bin < 0) bin = 0;
            if (bin >= PL_FREEZE_WAVE_BINS) bin = PL_FREEZE_WAVE_BINS - 1;
            x = freeze_loop_at(f, i);
            if (x < f->waveMin[bin]) f->waveMin[bin] = x;
            if (x > f->waveMax[bin]) f->waveMax[bin] = x;
        }
    }
    for (i = 0; i < PL_FREEZE_WAVE_BINS; ++i) {
        if (f->waveMin[i] > f->waveMax[i]) {
            f->waveMin[i] = 0.0f;
            f->waveMax[i] = 0.0f;
        }
    }
}

/* ------------------------------------------------------------------ */
/*                    Playback geometry setup                         */
/* ------------------------------------------------------------------ */

/* WP-114c: exact playback cursor of the active mode, used as the outgoing
 * stream of the transition crossfade. `safeOut` is 1 only outside the
 * crossfade seam of the current geometry, so an in-place update is click-free. */
static void freeze_capture_cursor(const PL_Freeze* f, int mode,
                                  int* posOut, int* dirOut,
                                  int* stateOut, int* safeOut)
{
    int pos = 0, dir = 1, state = -1, safe = 0;

    if (mode == PL_FREEZE_MODE_PHASE_LOOP) {
        pos = f->playPhase;
        dir = 1;
        state = 0;
        safe = (f->effPeriod > 0
                && pos >= 0 && pos < f->effPeriod - f->xfLen) ? 1 : 0;
    } else if (mode == PL_FREEZE_MODE_PING_PONG) {
        if (f->ppState == 0) {
            pos = f->ppPos;
            dir = 1;
            state = 0;
            safe = (pos >= 0 && pos < f->ppHiFwdStart) ? 1 : 0;
        } else if (f->ppState == 1) {
            pos = f->ppHiFwdStart + f->ppStep;
            dir = 1;
            state = 1;
            safe = 0;
        } else if (f->ppState == 2) {
            pos = f->ppPos;
            dir = -1;
            state = 2;
            safe = (pos > f->ppLoRevStart && pos < f->ppHiFwdStart) ? 1 : 0;
        } else {
            pos = f->ppLoRevStart - f->ppStep;
            dir = -1;
            state = 3;
            safe = 0;
        }
    } else {
        const int inG = (f->padHop > 0 && f->padAge[0] < f->padHop) ? 0 : 1;
        pos = f->padStart[inG] + f->padAge[inG];
        dir = 1;
        state = 0;
        safe = 1;
    }
    if (posOut != NULL) *posOut = pos;
    if (dirOut != NULL) *dirOut = dir;
    if (stateOut != NULL) *stateOut = state;
    if (safeOut != NULL) *safeOut = safe;
}

/* Audit D3: correlation searches with a time-consistent 3-stage
 * coarse -> medium -> fine grid plus one exact final correlation evaluation
 * (used as rho for freeze_energy_xfade). */
static void freeze_search_phase_window(const PL_Freeze* f, int cOff,
                                       int nomPeriod, int cov,
                                       int dMin, int dMax, int sc,
                                       int* bestDOut, float* bestCOut)
{
    const int coarseStep = 8 * sc;
    const int coarseInner = 4 * sc;
    const int medStep = 2 * sc;
    const int medInner = 2 * sc;
    const int fineInner = sc;
    int bestD = dMin;
    float bestC = -2.0f;
    int d;

    if (dMax < dMin) {
        *bestDOut = dMin;
        *bestCOut = -2.0f;
        return;
    }
    for (d = dMin; ; d += coarseStep) {
        float c;
        if (d > dMax)
            d = dMax;
        c = freeze_corr_forward(f, cOff, nomPeriod + d + cOff, cov,
                                coarseInner);
        if (c > bestC) { bestC = c; bestD = d; }
        if (d >= dMax)
            break;
    }
    {
        const int lo = freeze_clampi(bestD - coarseStep, dMin, dMax);
        const int hi = freeze_clampi(bestD + coarseStep, dMin, dMax);
        for (d = lo; ; d += medStep) {
            float c;
            if (d > hi)
                d = hi;
            c = freeze_corr_forward(f, cOff, nomPeriod + d + cOff, cov,
                                    medInner);
            if (c > bestC) { bestC = c; bestD = d; }
            if (d >= hi)
                break;
        }
    }
    {
        const int lo = freeze_clampi(bestD - medStep, dMin, dMax);
        const int hi = freeze_clampi(bestD + medStep, dMin, dMax);
        for (d = lo; d <= hi; ++d) {
            const float c = freeze_corr_forward(f, cOff, nomPeriod + d + cOff,
                                                cov, fineInner);
            if (c > bestC) { bestC = c; bestD = d; }
        }
    }
    *bestDOut = bestD;
    *bestCOut = freeze_corr_forward(f, cOff, nomPeriod + bestD + cOff,
                                    cov, 1);
}

static float freeze_corr_pp_at(const PL_Freeze* f, int isHi,
                               int hiFwdStart, int hiEnd, int loRevStart,
                               int cOff, int d, int cov, int stride)
{
    if (isHi) {
        const int revS = hiEnd - 1 - d;
        return freeze_corr_reverse(f, hiFwdStart + cOff, revS - cOff,
                                   cov, stride);
    }
    return freeze_corr_reverse(f, d + cOff, loRevStart - cOff, cov, stride);
}

static void freeze_search_pp_window(const PL_Freeze* f, int isHi,
                                    int hiFwdStart, int hiEnd, int loRevStart,
                                    int cOff, int cov, int dMin, int dMax,
                                    int sc, int* bestDOut, float* bestCOut)
{
    const int coarseStep = 8 * sc;
    const int coarseInner = 4 * sc;
    const int medStep = 2 * sc;
    const int medInner = 2 * sc;
    const int fineInner = sc;
    int bestD = dMin;
    float bestC = -2.0f;
    int d;

    if (dMax < dMin) {
        *bestDOut = dMin;
        *bestCOut = -2.0f;
        return;
    }
    for (d = dMin; ; d += coarseStep) {
        float c;
        if (d > dMax)
            d = dMax;
        c = freeze_corr_pp_at(f, isHi, hiFwdStart, hiEnd, loRevStart,
                              cOff, d, cov, coarseInner);
        if (c > bestC) { bestC = c; bestD = d; }
        if (d >= dMax)
            break;
    }
    {
        const int lo = freeze_clampi(bestD - coarseStep, dMin, dMax);
        const int hi = freeze_clampi(bestD + coarseStep, dMin, dMax);
        for (d = lo; ; d += medStep) {
            float c;
            if (d > hi)
                d = hi;
            c = freeze_corr_pp_at(f, isHi, hiFwdStart, hiEnd, loRevStart,
                                  cOff, d, cov, medInner);
            if (c > bestC) { bestC = c; bestD = d; }
            if (d >= hi)
                break;
        }
    }
    {
        const int lo = freeze_clampi(bestD - medStep, dMin, dMax);
        const int hi = freeze_clampi(bestD + medStep, dMin, dMax);
        for (d = lo; d <= hi; ++d) {
            const float c = freeze_corr_pp_at(f, isHi, hiFwdStart, hiEnd,
                                              loRevStart, cOff, d, cov,
                                              fineInner);
            if (c > bestC) { bestC = c; bestD = d; }
        }
    }
    *bestDOut = bestD;
    *bestCOut = freeze_corr_pp_at(f, isHi, hiFwdStart, hiEnd, loRevStart,
                                  cOff, bestD, cov, 1);
}

static int freeze_search_pad_pos(const PL_Freeze* f, int refPos,
                                 int lo, int hi, int sc, float* bestCOut)
{
    const int coarseStep = 8 * sc;
    const int coarseInner = 4 * sc;
    const int medStep = 2 * sc;
    const int medInner = 2 * sc;
    const int fineInner = sc;
    int bestPos = lo;
    float bestC = -2.0f;
    int p;

    if (hi < lo) {
        *bestCOut = -2.0f;
        return lo;
    }
    for (p = lo; ; p += coarseStep) {
        float c;
        if (p > hi)
            p = hi;
        c = freeze_corr_forward(f, refPos + f->padCOff, p + f->padCOff,
                                f->padCov, coarseInner);
        if (c > bestC) { bestC = c; bestPos = p; }
        if (p >= hi)
            break;
    }
    {
        const int l2 = freeze_clampi(bestPos - coarseStep, lo, hi);
        const int h2 = freeze_clampi(bestPos + coarseStep, lo, hi);
        for (p = l2; ; p += medStep) {
            float c;
            if (p > h2)
                p = h2;
            c = freeze_corr_forward(f, refPos + f->padCOff, p + f->padCOff,
                                    f->padCov, medInner);
            if (c > bestC) { bestC = c; bestPos = p; }
            if (p >= h2)
                break;
        }
    }
    {
        const int l3 = freeze_clampi(bestPos - medStep, lo, hi);
        const int h3 = freeze_clampi(bestPos + medStep, lo, hi);
        for (p = l3; p <= h3; ++p) {
            const float c = freeze_corr_forward(f, refPos + f->padCOff,
                                                p + f->padCOff, f->padCov,
                                                fineInner);
            if (c > bestC) { bestC = c; bestPos = p; }
        }
    }
    *bestCOut = freeze_corr_forward(f, refPos + f->padCOff,
                                    bestPos + f->padCOff, f->padCov, 1);
    return bestPos;
}

static void freeze_setup_smooth_pad(PL_Freeze* f)
{
    const int len = f->loopLen;
    const float hopMs = 25.0f
        + ((f->xfadePct - PL_FREEZE_XFADE_PCT_MIN) / 48.0f) * 65.0f;
    int H = (int)llround((double)hopMs * 0.001 * f->sampleRate);
    int maxH = len / 3;
    int grainLen;
    float r0, g0;

    if (maxH < 1)
        maxH = 1;
    if (maxH < 256)
        H = maxH;
    else
        H = freeze_clampi(H, 256, maxH);
    if (H < 1)
        H = 1;

    grainLen = 2 * H;
    if (grainLen > len)
        grainLen = len;
    f->padHop = H;
    f->padGrainLen = grainLen;
    f->padMaxStart = len - grainLen;
    if (f->padMaxStart < 1)
        f->padMaxStart = 1;
    f->padSearchMax = (int)llround(0.022 * f->sampleRate);
    if (f->padSearchMax > f->padMaxStart / 2)
        f->padSearchMax = f->padMaxStart / 2;
    if (f->padSearchMax < 0)
        f->padSearchMax = 0;
    f->padCov = (H < 512) ? H : 512;
    if (f->padCov < 1)
        f->padCov = 1;
    f->padCOff = (H - f->padCov) / 2;

    f->padStart[0] = 0;
    f->padStart[1] = 0;
    f->padAge[0] = 0;
    f->padAge[1] = H;
    f->padWander = 0.20;
    f->padDir = 1.0;
    f->padRng = 0x12345678u;
    f->padCorr[0] = 1.0f;
    f->padCorr[1] = 1.0f;

    r0 = freeze_loop_rms(f, 0, grainLen, (grainLen > 1024) ? 4 : 1);
    g0 = 1.0f;
    if (f->loopRms > 1.0e-5f && r0 > 1.0e-4f)
        g0 = freeze_clampf(f->loopRms / r0, 0.5f, 2.0f);
    f->padGain[0] = g0;
    f->padGain[1] = g0;

    f->playPos01 = 0.0f;
    f->playPos2 = 0.0f;
}

static void freeze_setup_phase_loop(PL_Freeze* f, int preservePos)
{
    const int len = f->loopLen;
    int xf = (int)llround((double)(f->xfadePct * 0.01f) * (double)len);
    const int maxXf = (len / 2 > 1) ? (len / 2) : 1;
    int nomPeriod, searchMax, dMin, dMax;
    int cov, cOff;
    int bestD = 0;
    float bestC = -2.0f;

    if (maxXf < 64)
        xf = freeze_clampi(xf, 1, maxXf);
    else
        xf = freeze_clampi(xf, 64, maxXf);
    if (xf < 1)
        xf = 1;
    f->xfLen = xf;
    nomPeriod = len - xf;

    searchMax = (int)llround(0.025 * f->sampleRate);
    if (searchMax > len / 4)
        searchMax = len / 4;
    if (searchMax < 0)
        searchMax = 0;
    dMin = -searchMax;
    if (nomPeriod + dMin < xf)
        dMin = xf - nomPeriod;
    if (dMin > 0)
        dMin = 0;
    dMax = 0;

    cov = (xf < 1024) ? xf : 1024;
    if (cov < 1)
        cov = 1;
    cOff = (xf - cov) / 2;

    {
        const int sc = freeze_sr_scale(f->sampleRate);
        freeze_search_phase_window(f, cOff, nomPeriod, cov, dMin, dMax, sc,
                                   &bestD, &bestC);
    }
    {
        int eff = nomPeriod + bestD + xf;
        if (eff > len)
            eff = len;
        if (eff < 2 * xf)
            eff = 2 * xf;
        if (eff > len)
            eff = len;
        if (eff <= xf)
            eff = xf + 1;
        f->effPeriod = eff;
    }
    f->loopCorr = bestC;
    if (preservePos >= 0 && f->effPeriod > 0
        && preservePos < f->effPeriod - f->xfLen) {
        f->playPhase = preservePos;
        f->playPos01 = freeze_clampf(
            (float)preservePos / (float)f->effPeriod, 0.0f, 1.0f);
    } else {
        f->playPhase = 0;
        f->playPos01 = 0.0f;
    }
    f->playPos2 = -1.0f;
}

static void freeze_setup_pingpong(PL_Freeze* f, int preserveState,
                                  int preservePos)
{
    const int len = f->loopLen;
    int xf = (int)llround((double)(f->xfadePct * 0.01f) * (double)len);
    const int maxXf = (len / 3 > 1) ? (len / 3) : 1;
    int searchMax, cov, cOff;
    int hiEnd, hiFwdStart, bestHiRev, loRevStart, bestLoFwd;
    float bestHiC = -2.0f, bestLoC = -2.0f;

    if (maxXf < 64)
        xf = freeze_clampi(xf, 1, maxXf);
    else
        xf = freeze_clampi(xf, 64, maxXf);
    if (xf < 1)
        xf = 1;
    f->ppXfLen = xf;

    searchMax = (int)llround(0.022 * f->sampleRate);
    if (searchMax > len / 6)
        searchMax = len / 6;
    if (searchMax < 0)
        searchMax = 0;

    cov = (xf < 768) ? xf : 768;
    if (cov < 1)
        cov = 1;
    cOff = (xf - cov) / 2;

    hiEnd = len;
    hiFwdStart = hiEnd - xf;
    bestHiRev = hiEnd - 1;
    loRevStart = xf - 1;
    bestLoFwd = 0;
    {
        const int sc = freeze_sr_scale(f->sampleRate);
        const int hiLimit = hiEnd - 1 - xf;
        const int loLimit = hiFwdStart - 1 - xf;
        const int dMaxHi = (searchMax < hiLimit) ? searchMax : hiLimit;
        const int dMaxLo = (searchMax < loLimit) ? searchMax : loLimit;
        if (dMaxHi >= 0) {
            int dHi = 0;
            float cHi = -2.0f;
            freeze_search_pp_window(f, 1, hiFwdStart, hiEnd, loRevStart,
                                    cOff, cov, 0, dMaxHi, sc, &dHi, &cHi);
            bestHiRev = hiEnd - 1 - dHi;
            bestHiC = cHi;
        }
        if (dMaxLo >= 0) {
            int dLo = 0;
            float cLo = -2.0f;
            freeze_search_pp_window(f, 0, hiFwdStart, hiEnd, loRevStart,
                                    cOff, cov, 0, dMaxLo, sc, &dLo, &cLo);
            bestLoFwd = dLo;
            bestLoC = cLo;
        }
    }

    f->ppHiFwdStart = hiFwdStart;
    f->ppHiRevStart = bestHiRev;
    f->ppHiCorr = bestHiC;
    f->ppLoRevStart = loRevStart;
    f->ppLoFwdStart = bestLoFwd;
    f->ppLoCorr = bestLoC;
    f->ppState = 0;
    f->ppPos = bestLoFwd;
    f->ppStep = 0;
    if (preserveState == 0 && preservePos >= 0
        && preservePos < f->ppHiFwdStart) {
        f->ppState = 0;
        f->ppPos = preservePos;
    } else if (preserveState == 2 && preservePos > f->ppLoRevStart
               && preservePos < len
               && preservePos <= f->ppHiRevStart - f->ppXfLen) {
        f->ppState = 2;
        f->ppPos = preservePos;
    }
    f->playPos01 = (len > 0)
        ? freeze_clampf((float)f->ppPos / (float)len, 0.0f, 1.0f)
        : 0.0f;
    f->playPos2 = -1.0f;
}

static void freeze_setup_playback(PL_Freeze* f, int preserveMode,
                                  int preservePos, int preserveState,
                                  int preserveSafe)
{
    const int preserve = (preserveMode == f->mode && preserveSafe) ? 1 : 0;
    if (f->mode == PL_FREEZE_MODE_PHASE_LOOP)
        freeze_setup_phase_loop(f, preserve ? preservePos : -1);
    else if (f->mode == PL_FREEZE_MODE_PING_PONG)
        freeze_setup_pingpong(f, preserve ? preserveState : -1,
                              preserve ? preservePos : -1);
    else
        freeze_setup_smooth_pad(f);
}

/* WP-114c: start a click-free live reconfiguration. The outgoing stream keeps
 * running from the captured cursor while the new geometry fades in over 15 ms.
 * If already mid-fade the ongoing outgoing cursor is not reset. */
static void freeze_begin_smooth_reconfig(PL_Freeze* f, int oldMode)
{
    int curPos = 0, curDir = 1, curState = -1, oldSafe = 0;

    if (f == NULL || !f->prepared || f->state != PL_FREEZE_STATE_FROZEN
        || f->loopLen <= 0)
        return;
    freeze_capture_cursor(f, oldMode, &curPos, &curDir, &curState, &oldSafe);
    curPos = freeze_clampi(curPos, 0, f->loopLen - 1);
    if (f->reFadeTotal == 0) {
        int fade = (int)llround(0.015 * f->sampleRate);
        int maxFade = f->loopLen / 2;
        if (maxFade < 1)
            maxFade = 1;
        if (fade < 64)
            fade = 64;
        if (fade > maxFade)
            fade = maxFade;
        if (oldMode == PL_FREEZE_MODE_SMOOTH_PAD
            && f->padHop > 0 && f->padGrainLen > 0) {
            /* Audit D3: keep BOTH Smooth-Pad grains (incl. gain and
             * correlation) for the outgoing stream so reFadePos == 0 has no
             * discontinuity. */
            f->reOldIsPad = 1;
            f->rePadStart[0] = f->padStart[0];
            f->rePadStart[1] = f->padStart[1];
            f->rePadAge[0] = f->padAge[0];
            f->rePadAge[1] = f->padAge[1];
            f->rePadHop = f->padHop;
            f->rePadGain[0] = f->padGain[0];
            f->rePadGain[1] = f->padGain[1];
            f->rePadCorr = f->padCorr[(f->padAge[0] < f->padHop) ? 0 : 1];
        } else {
            f->reOldIsPad = 0;
            f->reOldPos = curPos;
            f->reOldDir = (curDir < 0) ? -1 : 1;
        }
        f->reFadeTotal = fade;
        f->reFadePos = 0;
    }
    freeze_setup_playback(f, oldMode, curPos, curState, oldSafe);
}

/* ------------------------------------------------------------------ */
/*                         Loop playback                              */
/* ------------------------------------------------------------------ */

static float freeze_play_phase_loop(PL_Freeze* f)
{
    const int eff = f->effPeriod;
    const int xf = f->xfLen;
    const int xfStart = eff - xf;
    int p = f->playPhase;
    float out;

    if (eff <= 1)
        return 0.0f;
    if (p < 0 || p >= eff)
        p = (xf < eff) ? xf : 0;

    if (p < xfStart) {
        out = freeze_loop_at(f, p);
    } else {
        const int i = p - xfStart;
        const float u = (xf > 0)
            ? freeze_clampf((float)i / (float)xf, 0.0f, 1.0f) : 1.0f;
        float wOut, wIn;
        freeze_energy_xfade(u, f->loopCorr, &wOut, &wIn);
        out = freeze_loop_at(f, p) * wOut
            + freeze_loop_at(f, i) * wIn;
    }

    p++;
    if (p >= eff)
        p = (xf < eff) ? xf : 0;
    f->playPhase = p;
    f->playPos01 = (eff > 0)
        ? freeze_clampf((float)((p < eff) ? p : xf) / (float)eff, 0.0f, 1.0f)
        : 0.0f;
    f->playPos2 = -1.0f;
    return out;
}

static float freeze_play_pingpong(PL_Freeze* f)
{
    const int len = f->loopLen;
    const int xf = f->ppXfLen;
    float out;

    if (len <= 0)
        return 0.0f;
    if (len == 1) {
        f->playPos01 = 0.0f;
        f->playPos2 = -1.0f;
        return freeze_loop_at(f, 0);
    }
    if (xf < 1)
        return freeze_loop_at(f, 0);

    if (f->ppState == 0) {
        int pos = freeze_clampi(f->ppPos, 0, len - 1);
        out = freeze_loop_at(f, pos);
        f->playPos01 = freeze_clampf((float)pos / (float)len, 0.0f, 1.0f);
        pos++;
        if (pos >= f->ppHiFwdStart) {
            f->ppState = 1;
            f->ppStep = 0;
        }
        f->ppPos = pos;
    } else if (f->ppState == 1) {
        const int step = freeze_clampi(f->ppStep, 0, xf - 1);
        const float u = (float)step / (float)xf;
        float wOut, wIn;
        freeze_energy_xfade(u, f->ppHiCorr, &wOut, &wIn);
        out = freeze_loop_at(f, freeze_clampi(f->ppHiFwdStart + step,
                                              0, len - 1)) * wOut
            + freeze_loop_at(f, freeze_clampi(f->ppHiRevStart - step,
                                              0, len - 1)) * wIn;
        f->playPos01 = freeze_clampf(
            (float)(f->ppHiFwdStart + step) / (float)len, 0.0f, 1.0f);
        f->ppStep = step + 1;
        if (f->ppStep >= xf) {
            f->ppState = 2;
            f->ppPos = f->ppHiRevStart - xf;
            if (f->ppPos < 0)
                f->ppPos = 0;
            if (f->ppPos >= len)
                f->ppPos = len - 1;
            f->ppStep = 0;
        }
    } else if (f->ppState == 2) {
        int pos = freeze_clampi(f->ppPos, 0, len - 1);
        out = freeze_loop_at(f, pos);
        f->playPos01 = freeze_clampf((float)pos / (float)len, 0.0f, 1.0f);
        pos--;
        if (pos <= f->ppLoRevStart) {
            f->ppState = 3;
            f->ppStep = 0;
        }
        f->ppPos = pos;
    } else {
        const int step = freeze_clampi(f->ppStep, 0, xf - 1);
        const float u = (float)step / (float)xf;
        float wOut, wIn;
        freeze_energy_xfade(u, f->ppLoCorr, &wOut, &wIn);
        out = freeze_loop_at(f, freeze_clampi(f->ppLoRevStart - step,
                                              0, len - 1)) * wOut
            + freeze_loop_at(f, freeze_clampi(f->ppLoFwdStart + step,
                                              0, len - 1)) * wIn;
        f->playPos01 = freeze_clampf(
            (float)(f->ppLoRevStart - step) / (float)len, 0.0f, 1.0f);
        f->ppStep = step + 1;
        if (f->ppStep >= xf) {
            f->ppState = 0;
            f->ppPos = f->ppLoFwdStart + xf;
            if (f->ppPos >= len)
                f->ppPos = 0;
            f->ppStep = 0;
        }
    }
    f->playPos2 = -1.0f;
    return out;
}

static float freeze_play_smooth_pad(PL_Freeze* f)
{
    const int len = f->loopLen;
    const int H = f->padHop;
    const int grainLen = f->padGrainLen;
    int g;

    if (len <= 0 || H <= 0 || grainLen <= 0)
        return 0.0f;

    for (g = 0; g < 2; ++g) {
        if (f->padAge[g] >= grainLen) {
            const int other = 1 - g;
            int refPos = f->padStart[other] + f->padAge[other];
            int anchor, lo, hi, bestPos;
            float bestC = -2.0f;
            float rG, gain;
            if (refPos < 0) refPos = 0;
            if (refPos >= len) refPos = len - 1;

            f->padRng ^= f->padRng << 13;
            f->padRng ^= f->padRng >> 17;
            f->padRng ^= f->padRng << 5;
            {
                const double jit = ((double)(f->padRng & 0xFFFFu) / 65535.0
                                    - 0.5) * 0.16;
                f->padWander += f->padDir * 0.21 + jit;
            }
            if (f->padWander > 0.90) {
                f->padWander = 0.90;
                f->padDir = -1.0;
            }
            if (f->padWander < 0.10) {
                f->padWander = 0.10;
                f->padDir = 1.0;
            }
            anchor = (int)llround(f->padWander * (double)f->padMaxStart);
            lo = anchor - f->padSearchMax;
            if (lo < 0) lo = 0;
            hi = anchor + f->padSearchMax;
            if (hi > f->padMaxStart) hi = f->padMaxStart;
            bestPos = freeze_search_pad_pos(f, refPos, lo, hi,
                                            freeze_sr_scale(f->sampleRate),
                                            &bestC);
            f->padStart[g] = bestPos;
            f->padAge[g] = 0;
            f->padCorr[g] = bestC;

            rG = freeze_loop_rms(f, bestPos, grainLen,
                                 (grainLen > 1024) ? 4 : 1);
            gain = 1.0f;
            if (f->loopRms > 1.0e-5f && rG > 1.0e-4f)
                gain = freeze_clampf(f->loopRms / rG, 0.5f, 2.0f);
            f->padGain[g] = gain;
        }
    }

    {
        const int inG = (f->padAge[0] < H) ? 0 : 1;
        const int outG = 1 - inG;
        const float u = freeze_clampf((float)f->padAge[inG] / (float)H,
                                      0.0f, 1.0f);
        float wOut, wIn;
        const int inIdx = freeze_clampi(f->padStart[inG] + f->padAge[inG],
                                        0, len - 1);
        const int outIdx = freeze_clampi(f->padStart[outG] + f->padAge[outG],
                                         0, len - 1);
        float out;

        freeze_energy_xfade(u, f->padCorr[inG], &wOut, &wIn);
        out = freeze_loop_at(f, outIdx) * f->padGain[outG] * wOut
            + freeze_loop_at(f, inIdx) * f->padGain[inG] * wIn;

        f->playPos01 = freeze_clampf((float)inIdx / (float)len, 0.0f, 1.0f);
        f->playPos2 = freeze_clampf((float)outIdx / (float)len, 0.0f, 1.0f);
        f->padAge[0]++;
        f->padAge[1]++;
        return out;
    }
}

/* ------------------------------------------------------------------ */
/*                         Capture / commit                           */
/* ------------------------------------------------------------------ */

static float freeze_compute_norm_gain(float rms, float peak)
{
    float g = 1.0f;
    if (rms >= PL_FREEZE_AUTO_NOISE_FLOOR && isfinite(rms) && rms > 0.0f) {
        g = PL_FREEZE_AUTO_TARGET_RMS / rms;
        g = freeze_clampf(g, PL_FREEZE_AUTO_GAIN_MIN,
                          PL_FREEZE_AUTO_GAIN_MAX);
        if (peak > 0.0f && peak * g > PL_FREEZE_AUTO_PEAK_CEIL)
            g = PL_FREEZE_AUTO_PEAK_CEIL / peak;
    }
    if (!isfinite(g) || g <= 0.0f)
        g = 1.0f;
    return g;
}

static void freeze_commit_loop(PL_Freeze* f, long long startAbs, int len)
{
    float rms = 0.0f, peak = 0.0f, g;
    int origin;

    /* Audit D3: commit uses the latest configuration even when the caller
     * called set_mode/set_xfade_pct right before trigger_edge(0). */
    f->mode = fz_load_i_acq(&f->modeTarget);
    f->xfadePct = fz_load_f_rlx(&f->xfadePctTarget);
    f->autoLevel = fz_load_i_acq(&f->autoLevelTarget);
    f->reconfigCooldown = 0;

    if (f->cap <= 0 || f->maxRecLen <= 0 || len <= 0
        || len > f->maxRecLen)
        return;

    origin = (int)(startAbs & (long long)f->capMask);

    /* Measure RMS/peak while the energy ring still belongs to liveBuf. */
    freeze_measure_region_live(f, startAbs, len, &rms, &peak);

    /* O(1) buffer swap: zero memcpy. */
    {
        float* tmp = f->liveBuf;
        f->liveBuf = f->playBuf;
        f->playBuf = tmp;
    }

    f->loopOrigin = origin;
    f->loopLen = len;
    f->loopRms = rms;
    f->loopPeak = peak;

    g = freeze_compute_norm_gain(rms, peak);
    f->computedNormGain = g;
    f->curNormGain = f->autoLevel ? g : 1.0f;

    freeze_reset_live_accum(f);
    freeze_build_waveform(f);

    f->state = PL_FREEZE_STATE_FROZEN;
    f->mixEnv = 0.0f;
    f->recLen = 0;
    f->wasFrozenBeforeRec = 0;
    f->reFadeTotal = 0;
    f->reFadePos = 0;
    f->reOldPos = 0;
    f->reOldDir = 1;
    f->reOldIsPad = 0;
    f->reconfigCooldown = 0;
    freeze_setup_playback(f, -1, -1, -1, 0);
    freeze_publish_telemetry(f);
}

/* ------------------------------------------------------------------ */
/*                              Lifecycle                             */
/* ------------------------------------------------------------------ */

PL_Freeze* pl_freeze_create(void)
{
    PL_Freeze* f = (PL_Freeze*)calloc(1, sizeof(PL_Freeze));
    if (f == NULL)
        return NULL;

    f->sampleRate = 48000.0;
    f->mode = PL_FREEZE_MODE_SMOOTH_PAD;
    f->xfadePct = PL_FREEZE_XFADE_PCT_DEFAULT;
    f->autoLevel = 1;
    fz_init_i(&f->modeTarget, f->mode);
    fz_init_f(&f->xfadePctTarget, f->xfadePct);
    fz_init_i(&f->autoLevelTarget, f->autoLevel);
    f->state = PL_FREEZE_STATE_LIVE;
    f->effPeriod = 1;
    f->mixEnv = 0.0f;
    f->mixEnvStep = 0.0f;
    f->normSlewCoef = 0.0f;
    f->curNormGain = 1.0f;
    f->computedNormGain = 1.0f;
    f->playPos2 = -1.0f;
    fz_init_i(&f->telState, PL_FREEZE_STATE_LIVE);
    fz_init_i(&f->telLoopLen, 0);
    fz_init_i(&f->telRecLen, 0);
    fz_init_f(&f->telPlayPos01, 0.0f);
    fz_init_f(&f->telPlayPos2, -1.0f);
    fz_init_f(&f->telCurNormGain, 1.0f);
    return f;
}

void pl_freeze_destroy(PL_Freeze** f)
{
    if (f == NULL || *f == NULL)
        return;
    free((*f)->bufA);
    free((*f)->bufB);
    free((*f)->rmsSq);
    free((*f)->rmsPeak);
    free(*f);
    *f = NULL;
}

void pl_freeze_reset(PL_Freeze* f)
{
    if (f == NULL)
        return;
    f->state = PL_FREEZE_STATE_LIVE;
    f->wasFrozenBeforeRec = 0;
    f->loopOrigin = 0;
    f->loopLen = 0;
    f->xfLen = 1;
    f->effPeriod = 1;
    f->playPhase = 0;
    f->loopCorr = 1.0f;
    f->ppXfLen = 1;
    f->ppState = 0;
    f->ppPos = 0;
    f->ppStep = 0;
    f->ppHiCorr = 1.0f;
    f->ppLoCorr = 1.0f;
    f->padHop = 0;
    f->padGrainLen = 0;
    f->recStartAbs = 0;
    f->recLen = 0;
    f->recWaveLastBin = -1;
    f->mixEnv = 0.0f;
    f->reFadeTotal = 0;
    f->reFadePos = 0;
    f->reOldPos = 0;
    f->reOldDir = 1;
    f->reOldIsPad = 0;
    f->reconfigCooldown = 0;
    f->rePadStart[0] = f->rePadStart[1] = 0;
    f->rePadAge[0] = f->rePadAge[1] = 0;
    f->rePadHop = 0;
    f->rePadGain[0] = f->rePadGain[1] = 0.0f;
    f->rePadCorr = 0.0f;
    f->loopRms = 0.0f;
    f->loopPeak = 0.0f;
    f->computedNormGain = 1.0f;
    f->curNormGain = 1.0f;
    f->playPos01 = 0.0f;
    f->playPos2 = -1.0f;
    freeze_clear_wave(f);
    freeze_reset_live_accum(f);
    if (f->rmsSq != NULL && f->rmsCap > 0)
        memset(f->rmsSq, 0, (size_t)f->rmsCap * sizeof(float));
    if (f->rmsPeak != NULL && f->rmsCap > 0)
        memset(f->rmsPeak, 0, (size_t)f->rmsCap * sizeof(float));
    if (f->bufA != NULL && f->cap > 0)
        memset(f->bufA, 0, (size_t)f->cap * sizeof(float));
    if (f->bufB != NULL && f->cap > 0)
        memset(f->bufB, 0, (size_t)f->cap * sizeof(float));
    f->liveBuf = f->bufA;
    f->playBuf = f->bufB;
    freeze_publish_telemetry(f);
}

int pl_freeze_prepare(PL_Freeze* f, double sampleRate)
{
    int cap;
    int rmsCap;
    int maxRecLen;

    if (f == NULL)
        return -1;
    if (!isfinite(sampleRate) || sampleRate < 8000.0)
        sampleRate = 48000.0;

    f->sampleRate = sampleRate;
    /* Audit D3: exact 8.0-s record length; ring buffers are power-of-2 so
     * all read/write hot paths use bit masks instead of % cap. */
    maxRecLen = (int)ceil(PL_FREEZE_MAX_SEC * sampleRate);
    if (maxRecLen < 1024)
        maxRecLen = 1024;
    {
        const int need = maxRecLen + 256;
        cap = 1024;
        while (cap < need)
            cap <<= 1;
    }
    {
        const int needR = maxRecLen / PL_FREEZE_RMS_BLOCK + 4;
        rmsCap = 16;
        while (rmsCap < needR)
            rmsCap <<= 1;
    }

    free(f->bufA);
    free(f->bufB);
    free(f->rmsSq);
    free(f->rmsPeak);
    f->bufA = (float*)calloc((size_t)cap, sizeof(float));
    f->bufB = (float*)calloc((size_t)cap, sizeof(float));
    f->rmsSq = (float*)calloc((size_t)rmsCap, sizeof(float));
    f->rmsPeak = (float*)calloc((size_t)rmsCap, sizeof(float));
    if (f->bufA == NULL || f->bufB == NULL || f->rmsSq == NULL
        || f->rmsPeak == NULL) {
        free(f->bufA); free(f->bufB);
        free(f->rmsSq); free(f->rmsPeak);
        f->bufA = f->bufB = NULL;
        f->rmsSq = f->rmsPeak = NULL;
        f->cap = 0;
        f->capMask = 0;
        f->maxRecLen = 0;
        f->rmsCap = 0;
        f->rmsMask = 0;
        f->prepared = 0;
        return -1;
    }
    f->cap = cap;
    f->capMask = cap - 1;
    f->maxRecLen = maxRecLen;
    f->rmsCap = rmsCap;
    f->rmsMask = rmsCap - 1;
    f->liveBuf = f->bufA;
    f->playBuf = f->bufB;

    f->mixEnvStep = 1.0f / (float)(PL_FREEZE_ENGAGE_XFADE_MS * 0.001
                                   * f->sampleRate);
    if (f->mixEnvStep > 1.0f)
        f->mixEnvStep = 1.0f;
    if (!(f->mixEnvStep > 0.0f))
        f->mixEnvStep = 1.0f;
    f->normSlewCoef = (float)(1.0 - exp(-1.0 / (0.020 * f->sampleRate)));
    if (!(f->normSlewCoef > 0.0f))
        f->normSlewCoef = 1.0f;

    f->prepared = 1;
    pl_freeze_reset(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/*                           Configuration                            */
/* ------------------------------------------------------------------ */

void pl_freeze_set_mode(PL_Freeze* f, int mode)
{
    if (f == NULL)
        return;
    mode = freeze_clampi(mode, 0, PL_FREEZE_MODE_COUNT - 1);
    /* Audit D3: only store the atomic target; the audio thread applies it. */
    fz_store_i_rel(&f->modeTarget, mode);
}

void pl_freeze_set_xfade_pct(PL_Freeze* f, float pct)
{
    if (f == NULL)
        return;
    if (!isfinite(pct))
        pct = PL_FREEZE_XFADE_PCT_DEFAULT;
    pct = freeze_clampf(pct, PL_FREEZE_XFADE_PCT_MIN,
                        PL_FREEZE_XFADE_PCT_MAX);
    fz_store_f_rlx(&f->xfadePctTarget, pct);
}

void pl_freeze_set_auto_level(PL_Freeze* f, int enabled)
{
    if (f == NULL)
        return;
    fz_store_i_rel(&f->autoLevelTarget, enabled ? 1 : 0);
}

/* ------------------------------------------------------------------ */
/*                        Capture / Trigger                           */
/* ------------------------------------------------------------------ */

void pl_freeze_trigger_edge(PL_Freeze* f, int down)
{
    if (f == NULL || !f->prepared)
        return;

    if (down) {
        if (f->state == PL_FREEZE_STATE_RECORDING)
            return;
        f->wasFrozenBeforeRec =
            (f->state == PL_FREEZE_STATE_FROZEN) ? 1 : 0;
        f->state = PL_FREEZE_STATE_RECORDING;
        f->recStartAbs = f->liveTotal;
        f->recLen = 0;
        f->recWaveLastBin = -1;
        f->playPos2 = -1.0f;
        freeze_clear_wave(f);
        freeze_publish_telemetry(f);
    } else {
        const int minLen = (int)llround(PL_FREEZE_HOLD_MIN_MS * 0.001
                                        * f->sampleRate);
        int len;
        if (f->state != PL_FREEZE_STATE_RECORDING)
            return;
        if (f->recLen < minLen) {
            pl_freeze_unfreeze(f);
            return;
        }
        len = f->recLen;
        if (len > f->maxRecLen)
            len = f->maxRecLen;
        if (len < minLen) {
            pl_freeze_unfreeze(f);
            return;
        }
        freeze_commit_loop(f, f->recStartAbs, len);
    }
}

void pl_freeze_unfreeze(PL_Freeze* f)
{
    if (f == NULL)
        return;
    f->state = PL_FREEZE_STATE_LIVE;
    f->recLen = 0;
    f->wasFrozenBeforeRec = 0;
    f->playPos01 = 0.0f;
    f->playPos2 = -1.0f;
    f->reFadeTotal = 0;
    f->reFadePos = 0;
    f->reOldPos = 0;
    f->reOldDir = 1;
    f->reOldIsPad = 0;
    freeze_clear_wave(f);
    freeze_publish_telemetry(f);
    /* mixEnv fades to 0 over PL_FREEZE_ENGAGE_XFADE_MS in process(); after
     * that the loop metadata is cleared and UI getters report neutral values
     * immediately because state == LIVE. */
}

/* ------------------------------------------------------------------ */
/*                             Processing                             */
/* ------------------------------------------------------------------ */

int pl_freeze_process(PL_Freeze* f, const float* liveIn, float* wetOut,
                      int nSamples)
{
    int i;
    int active = 0;

    if (f == NULL || wetOut == NULL || nSamples <= 0)
        return 0;

    /* Audit D3: apply atomic configuration targets on the audio thread before
     * the live fast path so mode/xfadePct/autoLevel stay synced while live. */
    f->autoLevel = fz_load_i_acq(&f->autoLevelTarget);
    {
        const int tgtMode = fz_load_i_acq(&f->modeTarget);
        const float tgtXf = fz_load_f_rlx(&f->xfadePctTarget);
        if (tgtMode != f->mode) {
            const int oldMode = f->mode;
            f->mode = tgtMode;
            f->reconfigCooldown = 0;
            if (f->state == PL_FREEZE_STATE_FROZEN && f->loopLen > 0) {
                /* Adopt mode + xfade in one reconfiguration (no double
                 * search/crossfade). */
                f->xfadePct = tgtXf;
                freeze_begin_smooth_reconfig(f, oldMode);
            }
        }
        if (fabsf(tgtXf - f->xfadePct) >= 1.0e-6f) {
            if (f->state != PL_FREEZE_STATE_FROZEN || f->loopLen <= 0) {
                f->xfadePct = tgtXf;
            } else if (f->reconfigCooldown <= 0) {
                /* Debounce live xfadePct automation to 25 ms; settle to the
                 * exact final value once the cooldown expires. */
                f->xfadePct = tgtXf;
                freeze_begin_smooth_reconfig(f, f->mode);
                f->reconfigCooldown =
                    (int)llround(0.025 * f->sampleRate);
            }
        }
        if (f->reconfigCooldown > 0) {
            f->reconfigCooldown -= nSamples;
            if (f->reconfigCooldown < 0)
                f->reconfigCooldown = 0;
        }
    }

    if (!f->prepared || f->liveBuf == NULL || f->cap <= 0) {
        for (i = 0; i < nSamples; ++i)
            wetOut[i] = (liveIn != NULL) ? liveIn[i] : 0.0f;
        return 0;
    }

    /* Fast, bit-identical live path. */
    if (f->state == PL_FREEZE_STATE_LIVE && f->mixEnv <= 0.0f) {
        for (i = 0; i < nSamples; ++i) {
            const float x = freeze_out_sanitize(
                (liveIn != NULL) ? liveIn[i] : 0.0f);
            freeze_push_live(f, x);
            wetOut[i] = x;
        }
        freeze_publish_telemetry(f);
        return 0;
    }

    for (i = 0; i < nSamples; ++i) {
        const float live = freeze_out_sanitize(
            (liveIn != NULL) ? liveIn[i] : 0.0f);
        float frozen = 0.0f;
        float mix;
        float out;

        freeze_push_live(f, live);

        if (f->state == PL_FREEZE_STATE_RECORDING) {
            const int maxRecLen = f->maxRecLen;
            f->recLen++;
            if (maxRecLen > 0) {
                int bin = (int)(((long long)f->recLen
                                 * PL_FREEZE_WAVE_BINS)
                                / (long long)maxRecLen);
                if (bin < 0) bin = 0;
                if (bin >= PL_FREEZE_WAVE_BINS)
                    bin = PL_FREEZE_WAVE_BINS - 1;
                if (bin != f->recWaveLastBin) {
                    f->waveMin[bin] = live;
                    f->waveMax[bin] = live;
                    f->recWaveLastBin = bin;
                } else {
                    if (live < f->waveMin[bin]) f->waveMin[bin] = live;
                    if (live > f->waveMax[bin]) f->waveMax[bin] = live;
                }
            }
            if (f->recLen >= maxRecLen) {
                /* Max phrase length reached: auto-commit seamless loop. */
                freeze_commit_loop(f, f->recStartAbs, maxRecLen);
            }
        }

        /* Advance the live <-> frozen blend envelope. */
        {
            const float target =
                (f->state == PL_FREEZE_STATE_FROZEN) ? 1.0f : 0.0f;
            if (f->mixEnv < target) {
                f->mixEnv += f->mixEnvStep;
                if (f->mixEnv > 1.0f)
                    f->mixEnv = 1.0f;
            } else if (f->mixEnv > target) {
                f->mixEnv -= f->mixEnvStep;
                if (f->mixEnv < 0.0f)
                    f->mixEnv = 0.0f;
            }
        }

        if (f->state == PL_FREEZE_STATE_LIVE && f->mixEnv <= 0.0f) {
            f->loopLen = 0;
            f->loopOrigin = 0;
            f->recLen = 0;
            f->computedNormGain = 1.0f;
            f->curNormGain = 1.0f;
            f->playPos01 = 0.0f;
            f->playPos2 = -1.0f;
            wetOut[i] = live;
            continue;
        }
        if (f->state != PL_FREEZE_STATE_FROZEN && f->mixEnv <= 0.0f) {
            wetOut[i] = live;
            continue;
        }
        if (f->loopLen <= 0) {
            wetOut[i] = live;
            continue;
        }

        active = 1;
        if (f->mode == PL_FREEZE_MODE_PHASE_LOOP)
            frozen = freeze_play_phase_loop(f);
        else if (f->mode == PL_FREEZE_MODE_PING_PONG)
            frozen = freeze_play_pingpong(f);
        else
            frozen = freeze_play_smooth_pad(f);
        frozen = freeze_out_sanitize(frozen);

        /* WP-114c: 15-ms transition crossfade after a live Loop Crossfade or
         * Freeze Mode change. The outgoing stream reads from playBuf. */
        if (f->reFadeTotal > 0 && f->loopLen > 0) {
            const float u = freeze_clampf(
                (float)f->reFadePos / (float)f->reFadeTotal, 0.0f, 1.0f);
            float wOut, wIn;
            float oldS;
            freeze_energy_xfade(u, 0.5f, &wOut, &wIn);
            if (f->reOldIsPad != 0 && f->rePadHop > 0) {
                /* Audit D3: continue both captured Smooth-Pad grains. If a
                 * grain expires during the 15-ms fade, roll it onto the live
                 * position of the other grain (corr 1 -> identical stream)
                 * so no grain-boundary step can appear inside the fade. */
                int gg;
                for (gg = 0; gg < 2; ++gg) {
                    if (f->rePadAge[gg] >= 2 * f->rePadHop) {
                        const int other = 1 - gg;
                        int pos = freeze_clampi(
                            f->rePadStart[other] + f->rePadAge[other], 0,
                            f->loopLen - 1);
                        f->rePadStart[gg] = pos;
                        f->rePadAge[gg] = 0;
                        f->rePadGain[gg] = f->rePadGain[other];
                        f->rePadCorr = 1.0f;
                    }
                }
                {
                    const int inG = (f->rePadAge[0] < f->rePadHop) ? 0 : 1;
                    const int outG = 1 - inG;
                    const float uPad = freeze_clampf(
                        (float)f->rePadAge[inG] / (float)f->rePadHop,
                        0.0f, 1.0f);
                    float wO, wI;
                    const int inIdx = freeze_clampi(
                        f->rePadStart[inG] + f->rePadAge[inG], 0,
                        f->loopLen - 1);
                    const int outIdx = freeze_clampi(
                        f->rePadStart[outG] + f->rePadAge[outG], 0,
                        f->loopLen - 1);
                    freeze_energy_xfade(uPad, f->rePadCorr, &wO, &wI);
                    oldS = freeze_loop_at(f, outIdx) * f->rePadGain[outG] * wO
                         + freeze_loop_at(f, inIdx) * f->rePadGain[inG] * wI;
                    f->rePadAge[0]++;
                    f->rePadAge[1]++;
                }
            } else {
                const int oldIdx = freeze_clampi(f->reOldPos, 0,
                                                 f->loopLen - 1);
                oldS = freeze_loop_at(f, oldIdx);
                f->reOldPos += f->reOldDir;
                if (f->reOldPos >= f->loopLen)
                    f->reOldPos = 0;
                else if (f->reOldPos < 0)
                    f->reOldPos = f->loopLen - 1;
            }
            frozen = oldS * wOut + frozen * wIn;
            f->reFadePos++;
            if (f->reFadePos >= f->reFadeTotal) {
                f->reFadeTotal = 0;
                f->reFadePos = 0;
                f->reOldIsPad = 0;
            }
        }

        /* Smooth 20-ms slew of the auto-level gain. */
        {
            const float tgt = f->autoLevel ? f->computedNormGain : 1.0f;
            const float diff = tgt - f->curNormGain;
            if (fabsf(diff) > 1.0e-9f)
                f->curNormGain += f->normSlewCoef * diff;
            else
                f->curNormGain = tgt;
            if (!isfinite(f->curNormGain) || f->curNormGain < 0.0f)
                f->curNormGain = 1.0f;
            frozen *= f->curNormGain;
        }

        mix = freeze_clampf(f->mixEnv, 0.0f, 1.0f);
        if (f->state == PL_FREEZE_STATE_FROZEN && mix >= 1.0f) {
            out = frozen;
        } else if (mix <= 0.0f) {
            out = live;
        } else {
            const float wF = sinf(0.5f * PL_FREEZE_PI_F * mix);
            const float wL = cosf(0.5f * PL_FREEZE_PI_F * mix);
            out = frozen * wF + live * wL;
        }
        wetOut[i] = freeze_out_sanitize(out);
    }

    freeze_publish_telemetry(f);
    return active ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/*                           Telemetry                                */
/* ------------------------------------------------------------------ */

int pl_freeze_get_state(const PL_Freeze* f)
{
    return (f != NULL) ? fz_load_i_rlx(&f->telState)
                       : PL_FREEZE_STATE_LIVE;
}

float pl_freeze_get_loop_sec(const PL_Freeze* f)
{
    int st;
    if (f == NULL || f->sampleRate <= 0.0)
        return 0.0f;
    st = fz_load_i_rlx(&f->telState);
    if (st == PL_FREEZE_STATE_RECORDING)
        return (float)((double)fz_load_i_rlx(&f->telRecLen) / f->sampleRate);
    if (st == PL_FREEZE_STATE_FROZEN) {
        const int len = fz_load_i_rlx(&f->telLoopLen);
        if (len > 0)
            return (float)((double)len / f->sampleRate);
    }
    return 0.0f;
}

float pl_freeze_get_play_pos01(const PL_Freeze* f)
{
    if (f == NULL || fz_load_i_rlx(&f->telState) == PL_FREEZE_STATE_LIVE)
        return 0.0f;
    return freeze_clampf(fz_load_f_rlx(&f->telPlayPos01), 0.0f, 1.0f);
}

float pl_freeze_get_play_pos2(const PL_Freeze* f)
{
    if (f == NULL || fz_load_i_rlx(&f->telState) == PL_FREEZE_STATE_LIVE
        || fz_load_i_rlx(&f->modeTarget) != PL_FREEZE_MODE_SMOOTH_PAD)
        return -1.0f;
    return freeze_clampf(fz_load_f_rlx(&f->telPlayPos2), 0.0f, 1.0f);
}

float pl_freeze_get_norm_gain(const PL_Freeze* f)
{
    float g;
    if (f == NULL || fz_load_i_rlx(&f->telState) != PL_FREEZE_STATE_FROZEN)
        return 1.0f;
    g = fz_load_f_rlx(&f->telCurNormGain);
    if (!isfinite(g) || g <= 0.0f)
        return 1.0f;
    return g;
}

float pl_freeze_get_xfade_eff_ms(const PL_Freeze* f)
{
    int st, len, mode;
    float pct;
    double sr;

    if (f == NULL)
        return 0.0f;
    st = fz_load_i_rlx(&f->telState);
    len = fz_load_i_rlx(&f->telLoopLen);
    mode = fz_load_i_rlx(&f->modeTarget);
    pct = fz_load_f_rlx(&f->xfadePctTarget);
    sr = f->sampleRate;
    if (st != PL_FREEZE_STATE_FROZEN || len <= 0 || !(sr > 0.0))
        return 0.0f;

    if (mode == PL_FREEZE_MODE_PHASE_LOOP) {
        int xf = (int)llround((double)(pct * 0.01f) * (double)len);
        const int maxXf = (len / 2 > 1) ? (len / 2) : 1;
        if (maxXf < 64) {
            if (xf < 1) xf = 1;
            if (xf > maxXf) xf = maxXf;
        } else {
            if (xf < 64) xf = 64;
            if (xf > maxXf) xf = maxXf;
        }
        return (float)((double)xf * 1000.0 / sr);
    }
    if (mode == PL_FREEZE_MODE_PING_PONG) {
        int xf = (int)llround((double)(pct * 0.01f) * (double)len);
        const int maxXf = (len / 3 > 1) ? (len / 3) : 1;
        if (maxXf < 64) {
            if (xf < 1) xf = 1;
            if (xf > maxXf) xf = maxXf;
        } else {
            if (xf < 64) xf = 64;
            if (xf > maxXf) xf = maxXf;
        }
        return (float)((double)xf * 1000.0 / sr);
    }
    {
        const float hopMs = 25.0f
            + ((pct - PL_FREEZE_XFADE_PCT_MIN) / 48.0f) * 65.0f;
        int H = (int)llround((double)hopMs * 0.001 * sr);
        const int maxH = (len / 3 > 1) ? (len / 3) : 1;
        if (maxH < 256) {
            if (H > maxH) H = maxH;
            if (H < 1) H = 1;
        } else {
            if (H < 256) H = 256;
            if (H > maxH) H = maxH;
        }
        return (float)((double)H * 1000.0 / sr);
    }
}

int pl_freeze_get_waveform(const PL_Freeze* f, float* outMin,
                           float* outMax, int maxBins)
{
    int n, i;
    if (f == NULL || outMin == NULL || outMax == NULL || maxBins <= 0)
        return 0;
    n = (maxBins < PL_FREEZE_WAVE_BINS) ? maxBins : PL_FREEZE_WAVE_BINS;
    if (fz_load_i_rlx(&f->telState) == PL_FREEZE_STATE_LIVE) {
        for (i = 0; i < n; ++i) {
            outMin[i] = 0.0f;
            outMax[i] = 0.0f;
        }
        return 0;
    }
    for (i = 0; i < n; ++i) {
        outMin[i] = f->waveMin[i];
        outMax[i] = f->waveMax[i];
    }
    return n;
}
