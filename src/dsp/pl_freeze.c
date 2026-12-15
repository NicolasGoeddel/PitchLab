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

#define PL_FREEZE_DENORMAL_EPS ( 1.0e-20f )
#define PL_FREEZE_PI_F         ( 3.14159265358979323846f )

struct PL_Freeze {
    double sampleRate;
    int    prepared;
    int    cap;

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
    float*    rmsSq;
    float*    rmsPeak;
    double    curBlkSumSq;
    float     curBlkPeak;
    int       curBlkCount;

    /* Configuration. */
    int    mode;
    float  xfadePct;
    int    autoLevel;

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

    /* Telemetry. */
    float playPos01;
    float playPos2;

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
        const int idx = (int)(seq % (long long)f->rmsCap);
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
    p = absIdx % (long long)f->cap;
    if (p < 0)
        p += f->cap;
    return f->liveBuf[(int)p];
}

/* Read a loop-relative sample from playBuf after the buffer swap. */
static float freeze_loop_at(const PL_Freeze* f, int idx)
{
    int p = f->loopOrigin + idx;
    if (f->cap <= 0)
        return 0.0f;
    p %= f->cap;
    if (p < 0)
        p += f->cap;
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
                    const int idx = (int)(b % (long long)f->rmsCap);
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
    int d;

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

    for (d = dMin; d <= dMax; d += 4) {
        const float c = freeze_corr_forward(f, cOff,
                                            nomPeriod + d + cOff, cov, 2);
        if (c > bestC) {
            bestC = c;
            bestD = d;
        }
    }
    if (dMax >= dMin && ((dMax - dMin) % 4) != 0) {
        const float c = freeze_corr_forward(f, cOff,
                                            nomPeriod + dMax + cOff, cov, 2);
        if (c > bestC) {
            bestC = c;
            bestD = dMax;
        }
    }
    {
        const int lo = freeze_clampi(bestD - 4, dMin, dMax);
        const int hi = freeze_clampi(bestD + 4, dMin, dMax);
        for (d = lo; d <= hi; ++d) {
            const float c = freeze_corr_forward(f, cOff,
                                                nomPeriod + d + cOff, cov, 1);
            if (c > bestC) {
                bestC = c;
                bestD = d;
            }
        }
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
    int d;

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
    for (d = 0; d <= searchMax; d += 2) {
        const int revS = hiEnd - 1 - d;
        float c;
        if (revS - xf < 0)
            break;
        c = freeze_corr_reverse(f, hiFwdStart + cOff, revS - cOff, cov, 2);
        if (c > bestHiC) {
            bestHiC = c;
            bestHiRev = revS;
        }
    }
    for (d = -2; d <= 2; ++d) {
        const int revS = bestHiRev + d;
        float c;
        if (revS >= hiEnd || revS - xf < 0)
            continue;
        c = freeze_corr_reverse(f, hiFwdStart + cOff, revS - cOff, cov, 1);
        if (c > bestHiC) {
            bestHiC = c;
            bestHiRev = revS;
        }
    }

    loRevStart = xf - 1;
    bestLoFwd = 0;
    for (d = 0; d <= searchMax; d += 2) {
        const int fwdS = d;
        float c;
        if (fwdS + xf >= hiFwdStart)
            break;
        c = freeze_corr_reverse(f, fwdS + cOff, loRevStart - cOff, cov, 2);
        if (c > bestLoC) {
            bestLoC = c;
            bestLoFwd = fwdS;
        }
    }
    for (d = -2; d <= 2; ++d) {
        const int fwdS = bestLoFwd + d;
        float c;
        if (fwdS < 0 || fwdS + xf >= hiFwdStart)
            continue;
        c = freeze_corr_reverse(f, fwdS + cOff, loRevStart - cOff, cov, 1);
        if (c > bestLoC) {
            bestLoC = c;
            bestLoFwd = fwdS;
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
        f->reOldPos = curPos;
        f->reOldDir = (curDir < 0) ? -1 : 1;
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
            int anchor, lo, hi, bestPos, p;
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
            bestPos = freeze_clampi(anchor, lo, hi);

            for (p = lo; p <= hi; p += 4) {
                const float c = freeze_corr_forward(
                    f, refPos + f->padCOff, p + f->padCOff,
                    f->padCov, 2);
                if (c > bestC) {
                    bestC = c;
                    bestPos = p;
                }
            }
            for (p = bestPos - 4; p <= bestPos + 4; ++p) {
                float c;
                if (p < lo || p > hi)
                    continue;
                c = freeze_corr_forward(f, refPos + f->padCOff,
                                        p + f->padCOff, f->padCov, 1);
                if (c > bestC) {
                    bestC = c;
                    bestPos = p;
                }
            }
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

    if (f->cap <= 0 || len <= 0 || len > f->cap - 256)
        return;

    origin = (int)(startAbs % (long long)f->cap);
    if (origin < 0)
        origin += f->cap;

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
    freeze_setup_playback(f, -1, -1, -1, 0);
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
    f->state = PL_FREEZE_STATE_LIVE;
    f->effPeriod = 1;
    f->mixEnv = 0.0f;
    f->mixEnvStep = 0.0f;
    f->normSlewCoef = 0.0f;
    f->curNormGain = 1.0f;
    f->computedNormGain = 1.0f;
    f->playPos2 = -1.0f;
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
}

int pl_freeze_prepare(PL_Freeze* f, double sampleRate)
{
    int cap;
    int rmsCap;

    if (f == NULL)
        return -1;
    if (!isfinite(sampleRate) || sampleRate < 8000.0)
        sampleRate = 48000.0;

    f->sampleRate = sampleRate;
    cap = (int)ceil(PL_FREEZE_MAX_SEC * sampleRate) + 256;
    if (cap < 1024)
        cap = 1024;
    rmsCap = cap / PL_FREEZE_RMS_BLOCK + 2;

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
        f->rmsCap = 0;
        f->prepared = 0;
        return -1;
    }
    f->cap = cap;
    f->rmsCap = rmsCap;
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
    int oldMode;
    if (f == NULL)
        return;
    mode = freeze_clampi(mode, 0, PL_FREEZE_MODE_COUNT - 1);
    oldMode = f->mode;
    if (mode == f->mode)
        return;
    f->mode = mode;
    if (f->prepared && f->state == PL_FREEZE_STATE_FROZEN && f->loopLen > 0)
        freeze_begin_smooth_reconfig(f, oldMode);
}

void pl_freeze_set_xfade_pct(PL_Freeze* f, float pct)
{
    if (f == NULL)
        return;
    if (!isfinite(pct))
        pct = PL_FREEZE_XFADE_PCT_DEFAULT;
    pct = freeze_clampf(pct, PL_FREEZE_XFADE_PCT_MIN,
                        PL_FREEZE_XFADE_PCT_MAX);
    if (fabsf(pct - f->xfadePct) < 1.0e-6f)
        return;
    f->xfadePct = pct;
    if (f->prepared && f->state == PL_FREEZE_STATE_FROZEN && f->loopLen > 0)
        freeze_begin_smooth_reconfig(f, f->mode);
}

void pl_freeze_set_auto_level(PL_Freeze* f, int enabled)
{
    if (f == NULL)
        return;
    f->autoLevel = enabled ? 1 : 0;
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
        if (len > f->cap - 256)
            len = f->cap - 256;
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
    freeze_clear_wave(f);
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
            const int maxRecLen = f->cap - 256;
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
            const int oldIdx = freeze_clampi(f->reOldPos, 0,
                                             f->loopLen - 1);
            const float oldS = freeze_loop_at(f, oldIdx);
            const float u = freeze_clampf(
                (float)f->reFadePos / (float)f->reFadeTotal, 0.0f, 1.0f);
            float wOut, wIn;
            freeze_energy_xfade(u, 0.5f, &wOut, &wIn);
            frozen = oldS * wOut + frozen * wIn;
            f->reOldPos += f->reOldDir;
            if (f->reOldPos >= f->loopLen)
                f->reOldPos = 0;
            else if (f->reOldPos < 0)
                f->reOldPos = f->loopLen - 1;
            f->reFadePos++;
            if (f->reFadePos >= f->reFadeTotal) {
                f->reFadeTotal = 0;
                f->reFadePos = 0;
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

    return active ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/*                           Telemetry                                */
/* ------------------------------------------------------------------ */

int pl_freeze_get_state(const PL_Freeze* f)
{
    return (f != NULL) ? f->state : PL_FREEZE_STATE_LIVE;
}

float pl_freeze_get_loop_sec(const PL_Freeze* f)
{
    if (f == NULL || f->sampleRate <= 0.0)
        return 0.0f;
    if (f->state == PL_FREEZE_STATE_RECORDING)
        return (float)((double)f->recLen / f->sampleRate);
    if (f->state == PL_FREEZE_STATE_FROZEN && f->loopLen > 0)
        return (float)((double)f->loopLen / f->sampleRate);
    return 0.0f;
}

float pl_freeze_get_play_pos01(const PL_Freeze* f)
{
    if (f == NULL || f->state == PL_FREEZE_STATE_LIVE)
        return 0.0f;
    return freeze_clampf(f->playPos01, 0.0f, 1.0f);
}

float pl_freeze_get_play_pos2(const PL_Freeze* f)
{
    if (f == NULL || f->state == PL_FREEZE_STATE_LIVE
        || f->mode != PL_FREEZE_MODE_SMOOTH_PAD)
        return -1.0f;
    return freeze_clampf(f->playPos2, 0.0f, 1.0f);
}

float pl_freeze_get_norm_gain(const PL_Freeze* f)
{
    if (f == NULL || f->state != PL_FREEZE_STATE_FROZEN)
        return 1.0f;
    if (!isfinite(f->curNormGain) || f->curNormGain <= 0.0f)
        return 1.0f;
    return f->curNormGain;
}

float pl_freeze_get_xfade_eff_ms(const PL_Freeze* f)
{
    if (f == NULL || f->state != PL_FREEZE_STATE_FROZEN
        || f->loopLen <= 0 || f->sampleRate <= 0.0)
        return 0.0f;
    if (f->mode == PL_FREEZE_MODE_PHASE_LOOP)
        return (float)((double)f->xfLen * 1000.0 / f->sampleRate);
    if (f->mode == PL_FREEZE_MODE_PING_PONG)
        return (float)((double)f->ppXfLen * 1000.0 / f->sampleRate);
    return (float)((double)f->padHop * 1000.0 / f->sampleRate);
}

int pl_freeze_get_waveform(const PL_Freeze* f, float* outMin,
                           float* outMax, int maxBins)
{
    int n, i;
    if (f == NULL || outMin == NULL || outMax == NULL || maxBins <= 0)
        return 0;
    n = (maxBins < PL_FREEZE_WAVE_BINS) ? maxBins : PL_FREEZE_WAVE_BINS;
    if (f->state == PL_FREEZE_STATE_LIVE) {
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
