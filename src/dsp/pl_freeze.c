/*
 * PitchLab - audio freeze / seamless vocal loop engine (WP-114).
 *
 * Pure C11. All allocation happens in pl_freeze_prepare(). The audio path is
 * allocation-, lock-, log- and memcpy-free: capture swaps two pre-allocated
 * ring buffers and playback reads with modular indexing. RMS normalisation
 * uses a pre-accumulated 128-sample block-energy ring; phase alignment runs
 * a deterministic two-stage correlation search once per capture edge.
 */
#include "pl_freeze.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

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

    /* 128-sample block energy ring for capture RMS/peak/tail detection. */
    int       rmsCap;
    float*    rmsSq;    /* mean square of every completed 128-sample block */
    float*    rmsPeak;  /* peak of every completed block */
    double    curBlkSumSq;
    float     curBlkPeak;
    int       curBlkCount;

    /* Configuration. */
    int    mode;
    float  phraseSec;
    float  xfadeMs;
    int    autoLevel;

    /* Transport state. */
    int    state;          /* PL_FreezeState */
    int    playKind;       /* 0 = ping-pong, 1 = forward phase loop */
    int    loopOrigin;     /* start offset in playBuf ring */
    int    loopLen;        /* captured loop length in samples */

    /* Forward phase-aligned loop playback. */
    int    xfLen;
    int    effPeriod;
    int    playPhase;

    /* Ping-pong playback state machine. */
    int    ppState;        /* 0 fwd, 1 high xfade, 2 rev, 3 low xfade */
    int    ppPos;
    int    ppStep;

    /* Hold-to-record bookkeeping. */
    long long recStartAbs;
    int       recLen;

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

static float freeze_play_at_old(const PL_Freeze* f, int idx)
{
    /* After the buffer swap, playBuf holds the old liveBuf. The capture
     * absolute indices are relative to that old live cycle. */
    int p = f->loopOrigin + idx;
    if (p >= f->cap) {
        p %= f->cap;
        if (p < 0)
            p += f->cap;
    } else if (p < 0) {
        p %= f->cap;
        if (p < 0)
            p += f->cap;
    }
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

    /* Short captures and windows that do not span a full block use a direct
     * (still bounded: <= 255 samples) scan. */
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
            int prefix = (int)(firstSample - startAbs);
            int suffix = (int)(endAbs - lastSample);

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

/* Tail-dip protection for tone captures: if the singer already faded/started
 * breathing during the most recent ~30 ms, move the capture end back to the
 * last strong block inside the ~350 ms lookback window. */
static long long freeze_tone_capture_end(const PL_Freeze* f, int winLen)
{
    long long endAbs = f->liveTotal;
    const long long availStart = f->liveTotal - (long long)f->liveFilled;
    const int recentSamples = (int)llround(0.030 * f->sampleRate);
    const int lookSamples = (int)llround(PL_FREEZE_TONE_LOOKBACK_MS * 0.001
                                         * f->sampleRate);
    const long long endBlock = endAbs / PL_FREEZE_RMS_BLOCK;
    const int recentBlocks = freeze_clampi(recentSamples / PL_FREEZE_RMS_BLOCK,
                                           1, 64);
    const int lookBlocks = freeze_clampi(lookSamples / PL_FREEZE_RMS_BLOCK,
                                         2, f->rmsCap - 2);
    const long long firstBlock = endBlock - lookBlocks;
    double recentSum = 0.0;
    int recentCount = 0;
    double peakSq = 0.0;
    long long b;

    if (lookBlocks <= recentBlocks || endBlock <= 0)
        return endAbs;

    for (b = endBlock - recentBlocks; b < endBlock; ++b) {
        if (b < 0 || b >= f->liveTotal / PL_FREEZE_RMS_BLOCK)
            continue;
        {
            const int idx = (int)(b % (long long)f->rmsCap);
            recentSum += (double)f->rmsSq[idx];
            recentCount++;
        }
    }
    for (b = firstBlock; b < endBlock - recentBlocks; ++b) {
        if (b < 0 || b >= f->liveTotal / PL_FREEZE_RMS_BLOCK)
            continue;
        {
            const int idx = (int)(b % (long long)f->rmsCap);
            if ((double)f->rmsSq[idx] > peakSq)
                peakSq = (double)f->rmsSq[idx];
        }
    }
    if (recentCount <= 0 || peakSq <= 1.0e-10)
        return endAbs;
    if ((recentSum / (double)recentCount) >= 0.1225 * peakSq)
        return endAbs;

    /* Walk backwards to the last strong block. */
    for (b = endBlock - 1; b >= firstBlock && b >= 0; --b) {
        const int idx = (int)(b % (long long)f->rmsCap);
        if ((double)f->rmsSq[idx] >= 0.1225 * peakSq) {
            const long long candidate = (b + 1) * PL_FREEZE_RMS_BLOCK;
            if (candidate <= endAbs
                && candidate - (long long)winLen >= availStart)
                return candidate;
            return endAbs;
        }
    }
    return endAbs;
}

/* ------------------------------------------------------------------ */
/*                    Phase-aligned seam search                       */
/* ------------------------------------------------------------------ */

static float freeze_corr(const PL_Freeze* f, int idxA, int idxB, int count)
{
    double dot = 0.0, eA = 0.0, eB = 0.0;
    int i;
    for (i = 0; i < count; ++i) {
        const double a = (double)freeze_play_at_old(f, idxA + i);
        const double b = (double)freeze_play_at_old(f, idxB + i);
        dot += a * b;
        eA += a * a;
        eB += b * b;
    }
    if (eA <= 1.0e-12 || eB <= 1.0e-12)
        return -1.0e9f;
    return (float)(dot / sqrt(eA * eB + 1.0e-12));
}

static void freeze_align_phase_loop(PL_Freeze* f)
{
    const int len = f->loopLen;
    int xf, nomPeriod, searchMax, deltaMin, deltaMax;
    int covLen;
    int bestDelta = 0;
    float bestCorr = -1.0e9f;
    int d;

    /* xfLen = clamp(round(xfadeMs), 64 .. loopLen / 3), safe for short loops. */
    xf = (int)llround((double)f->xfadeMs * 0.001 * f->sampleRate);
    {
        const int maxXf = len / 3;
        if (maxXf < 1) {
            xf = 1;
        } else if (maxXf < 64) {
            xf = freeze_clampi(xf, 1, maxXf);
        } else {
            xf = freeze_clampi(xf, 64, maxXf);
        }
    }
    if (xf < 1)
        xf = 1;
    f->xfLen = xf;
    nomPeriod = len - xf;

    searchMax = (int)llround(0.020 * f->sampleRate);
    if (searchMax > len / 6)
        searchMax = len / 6;
    if (searchMax < 0)
        searchMax = 0;

    deltaMin = -searchMax;
    if (nomPeriod + deltaMin < xf)
        deltaMin = xf - nomPeriod;
    deltaMax = searchMax;
    if (nomPeriod + deltaMax + xf > len)
        deltaMax = len - xf - nomPeriod;
    if (deltaMax > 0)
        deltaMax = 0;
    if (deltaMin > deltaMax) {
        deltaMin = 0;
        deltaMax = 0;
    }

    covLen = 256;
    if (covLen > xf)
        covLen = xf;
    if (covLen > nomPeriod - xf)
        covLen = nomPeriod - xf;
    if (covLen < 1)
        covLen = 1;

    /* Coarse pass: step 4 samples. The template at loop start (0..C-1) is
     * compared with the crossfade tail starting at the loop period. */
    for (d = deltaMin; d <= deltaMax; d += 4) {
        const int period = nomPeriod + d;
        const float c = freeze_corr(f, 0, period, covLen);
        if (c > bestCorr) {
            bestCorr = c;
            bestDelta = d;
        }
    }
    /* Make sure deltaMax is tested when it is not on the step-4 grid. */
    if (deltaMax >= deltaMin && ((deltaMax - deltaMin) % 4) != 0) {
        const int period = nomPeriod + deltaMax;
        const float c = freeze_corr(f, 0, period, covLen);
        if (c > bestCorr) {
            bestCorr = c;
            bestDelta = deltaMax;
        }
    }
    /* Fine pass: +/-4 samples around the coarse winner, stride 1. */
    {
        const int lo = freeze_clampi(bestDelta - 4, deltaMin, deltaMax);
        const int hi = freeze_clampi(bestDelta + 4, deltaMin, deltaMax);
        const int coarseWinner = bestDelta;
        for (d = lo; d <= hi; ++d) {
            const int period = nomPeriod + d;
            const float c = freeze_corr(f, 0, period, covLen);
            if (c > bestCorr || (c == bestCorr && d == coarseWinner)) {
                bestCorr = c;
                bestDelta = d;
            }
        }
    }

    /* The steady loop period is `nomPeriod + bestDelta`; the playback cycle
     * additionally contains the xf-sample crossfade tail, during which the
     * head (0..xf-1) fades in and playback then continues at xf. This uses
     * the whole captured buffer (0..len-1) and keeps the period at len-xf. */
    f->effPeriod = nomPeriod + bestDelta + xf;
    if (f->effPeriod > len)
        f->effPeriod = len;
    if (f->effPeriod < 2 * xf)
        f->effPeriod = 2 * xf;
    if (f->effPeriod > len)
        f->effPeriod = len;
    if (f->effPeriod <= xf)
        f->effPeriod = xf + 1;
    f->playPhase = 0;
    f->playPos01 = 0.0f;
}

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
        out = freeze_play_at_old(f, p);
    } else {
        const int i = p - xfStart;
        const float u = (xf > 0)
            ? freeze_clampf((float)i / (float)xf, 0.0f, 1.0f) : 1.0f;
        const float wOut = cosf(0.5f * PL_FREEZE_PI_F * u);
        const float wIn = sinf(0.5f * PL_FREEZE_PI_F * u);
        const float o = freeze_play_at_old(f, p);
        const float in = freeze_play_at_old(f, i);
        out = o * wOut + in * wIn;
    }

    p++;
    if (p >= eff)
        p = (xf < eff) ? xf : 0;
    f->playPhase = p;
    f->playPos01 = (eff > 0)
        ? freeze_clampf((float)((p < eff) ? p : xf) / (float)eff, 0.0f, 1.0f)
        : 0.0f;
    return out;
}

static float freeze_play_pingpong(PL_Freeze* f)
{
    const int len = f->loopLen;
    int pos;
    float out;

    if (len <= 0)
        return 0.0f;
    if (len == 1)
        return freeze_play_at_old(f, 0);

    /* Continuous sample reflection: forward to the end, then backward from
     * the neighbouring sample. The waveform value stays continuous at both
     * turnarounds, so no click occurs and no opposite-direction overlap can
     * cause tonal beating/amplitude dips on sustained vowels. */
    pos = f->ppPos;
    if (pos < 0) pos = 0;
    if (pos >= len) pos = len - 1;
    out = freeze_play_at_old(f, pos);

    if (f->ppState == 0) {
        if (pos >= len - 1) {
            f->ppState = 1;
            f->ppPos = len - 2;
        } else {
            f->ppPos = pos + 1;
        }
    } else {
        if (pos <= 0) {
            f->ppState = 0;
            f->ppPos = 1;
        } else {
            f->ppPos = pos - 1;
        }
    }
    f->playPos01 = (float)pos / (float)len;
    return out;
}

static void freeze_setup_playback(PL_Freeze* f)
{
    const int wantPingPong = (f->mode == PL_FREEZE_MODE_TONE_PINGPONG);
    f->playKind = wantPingPong ? 0 : 1;
    if (wantPingPong) {
        f->xfLen = 1;
        f->effPeriod = f->loopLen;
        f->ppState = 0;
        f->ppPos = 0;
        f->ppStep = 0;
        f->playPos01 = 0.0f;
    } else {
        freeze_align_phase_loop(f);
    }
}

/* ------------------------------------------------------------------ */
/*                         Capture / commit                           */
/* ------------------------------------------------------------------ */

static void freeze_commit_loop(PL_Freeze* f, long long startAbs, int len)
{
    float rms = 0.0f, peak = 0.0f;
    float g = 1.0f;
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

    /* Auto-level target (computed regardless of the on/off switch so live
     * toggling autoLevel can slew smoothly between 1.0 and computedNormGain). */
    if (rms >= PL_FREEZE_AUTO_NOISE_FLOOR && isfinite(rms) && rms > 0.0f) {
        g = PL_FREEZE_AUTO_TARGET_RMS / rms;
        g = freeze_clampf(g, PL_FREEZE_AUTO_GAIN_MIN, PL_FREEZE_AUTO_GAIN_MAX);
        if (peak > 0.0f && peak * g > PL_FREEZE_AUTO_PEAK_CEIL)
            g = PL_FREEZE_AUTO_PEAK_CEIL / peak;
    } else {
        g = 1.0f;
    }
    if (!isfinite(g) || g <= 0.0f)
        g = 1.0f;
    f->computedNormGain = g;
    f->curNormGain = f->autoLevel ? g : 1.0f;

    /* Reset the new live buffer's accumulation state so it warms up fresh. */
    freeze_reset_live_accum(f);

    freeze_setup_playback(f);

    f->state = PL_FREEZE_STATE_FROZEN;
    f->mixEnv = 0.0f;
    f->recLen = 0;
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
    f->mode = PL_FREEZE_MODE_TONE_PINGPONG;
    f->phraseSec = 2.0f;
    f->xfadeMs = 40.0f;
    f->autoLevel = 1;
    f->state = PL_FREEZE_STATE_LIVE;
    f->playKind = 1;
    f->xfLen = 1;
    f->effPeriod = 1;
    f->mixEnv = 0.0f;
    f->mixEnvStep = 0.0f;
    f->normSlewCoef = 0.0f;
    f->curNormGain = 1.0f;
    f->computedNormGain = 1.0f;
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
    f->playKind = 1;
    f->loopOrigin = 0;
    f->loopLen = 0;
    f->xfLen = 1;
    f->effPeriod = 1;
    f->playPhase = 0;
    f->ppState = 0;
    f->ppPos = 0;
    f->ppStep = 0;
    f->recStartAbs = 0;
    f->recLen = 0;
    f->mixEnv = 0.0f;
    f->loopRms = 0.0f;
    f->loopPeak = 0.0f;
    f->computedNormGain = 1.0f;
    f->curNormGain = 1.0f;
    f->playPos01 = 0.0f;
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
    if (f == NULL)
        return;
    f->mode = freeze_clampi(mode, 0, PL_FREEZE_MODE_COUNT - 1);
}

void pl_freeze_set_phrase_sec(PL_Freeze* f, float sec)
{
    if (f == NULL)
        return;
    if (!isfinite(sec))
        sec = 2.0f;
    f->phraseSec = freeze_clampf(sec, 0.5f, 8.0f);
}

void pl_freeze_set_xfade_ms(PL_Freeze* f, float ms)
{
    if (f == NULL)
        return;
    if (!isfinite(ms))
        ms = 40.0f;
    f->xfadeMs = freeze_clampf(ms, PL_FREEZE_MIN_XFADE_MS,
                               PL_FREEZE_MAX_XFADE_MS);
}

void pl_freeze_set_auto_level(PL_Freeze* f, int enabled)
{
    if (f == NULL)
        return;
    f->autoLevel = enabled ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/*                        Capture / Transport                         */
/* ------------------------------------------------------------------ */

void pl_freeze_capture_retro(PL_Freeze* f)
{
    int minPhrase;

    if (f == NULL || !f->prepared || f->liveFilled <= 0)
        return;
    minPhrase = (int)llround(PL_FREEZE_MIN_PHRASE_MS * 0.001
                             * f->sampleRate);

    if (f->mode == PL_FREEZE_MODE_PHRASE_RETRO) {
        int want = (int)llround((double)f->phraseSec * f->sampleRate);
        int len;
        if (want > f->cap - 256)
            want = f->cap - 256;
        if (f->liveFilled < minPhrase)
            return;
        len = (want < f->liveFilled) ? want : f->liveFilled;
        if (len < minPhrase)
            return;
        if (len > f->cap - 256)
            len = f->cap - 256;
        freeze_commit_loop(f, f->liveTotal - (long long)len, len);
        return;
    }

    /* Tone captures (Ping-Pong / Phase Loop). */
    {
        int winLen = (int)llround((double)PL_FREEZE_TONE_MS * 0.001
                                  * f->sampleRate);
        long long endAbs;
        long long availStart;

        if (winLen < 512)
            winLen = 512;
        if (f->liveFilled < 256)
            return;
        if (winLen > f->liveFilled)
            winLen = f->liveFilled;
        if (winLen < 1)
            return;

        endAbs = freeze_tone_capture_end(f, winLen);
        availStart = f->liveTotal - (long long)f->liveFilled;
        if (endAbs - (long long)winLen < availStart) {
            endAbs = availStart + (long long)winLen;
            if (endAbs > f->liveTotal)
                endAbs = f->liveTotal;
        }
        if (endAbs - availStart < winLen) {
            winLen = (int)(endAbs - availStart);
            if (winLen < 1)
                return;
        }
        freeze_commit_loop(f, endAbs - (long long)winLen, winLen);
    }
}

void pl_freeze_record_start(PL_Freeze* f)
{
    if (f == NULL || !f->prepared)
        return;
    if (f->state == PL_FREEZE_STATE_RECORDING)
        return;
    f->state = PL_FREEZE_STATE_RECORDING;
    f->recStartAbs = f->liveTotal;
    f->recLen = 0;
    /* Fade any prior frozen loop out to live while recording. */
    if (f->mixEnv > 0.0f)
        f->mixEnv = freeze_clampf(f->mixEnv, 0.0f, 1.0f);
}

void pl_freeze_record_stop(PL_Freeze* f)
{
    const int minLen = (int)llround(PL_FREEZE_MIN_PHRASE_MS * 0.001
                                    * f->sampleRate);

    if (f == NULL || !f->prepared)
        return;
    if (f->state != PL_FREEZE_STATE_RECORDING)
        return;

    if (f->recLen < minLen) {
        /* Quick tap: clean stop/unfreeze back to live. */
        f->state = PL_FREEZE_STATE_LIVE;
        f->recLen = 0;
        return;
    }

    {
        int len = f->recLen;
        if (len > f->cap - 256)
            len = f->cap - 256;
        if (len < minLen) {
            f->state = PL_FREEZE_STATE_LIVE;
            f->recLen = 0;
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
    /* mixEnv fades to 0 over PL_FREEZE_ENGAGE_XFADE_MS in process(). */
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

    /* Fast, bit-identical live path: still record the input for future
     * captures, but copy the samples raw so wetOut == liveIn exactly.
     * Only NaN/Inf/denormals (far below audio range) are sanitized. */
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
        float frozen;
        float mix;
        float out;

        freeze_push_live(f, live);

        if (f->state == PL_FREEZE_STATE_RECORDING) {
            f->recLen++;
            if (f->recLen >= f->cap - 256) {
                /* Max phrase length reached: auto-commit seamless loop. */
                freeze_commit_loop(f, f->recStartAbs, f->cap - 256);
            }
        }

        /* Advance the live <-> frozen blend envelope. */
        {
            const float target = (f->state == PL_FREEZE_STATE_FROZEN)
                ? 1.0f : 0.0f;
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

        if (f->state != PL_FREEZE_STATE_FROZEN && f->mixEnv <= 0.0f) {
            wetOut[i] = live;
            continue;
        }
        if (f->loopLen <= 0) {
            wetOut[i] = live;
            continue;
        }

        active = 1;
        if (f->playKind == 0)
            frozen = freeze_play_pingpong(f);
        else
            frozen = freeze_play_phase_loop(f);
        frozen = freeze_out_sanitize(frozen);

        /* Smooth 20-ms slew of the auto-level gain (click-free autoLevel
         * toggling while already frozen). */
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
    if (f == NULL)
        return 0.0f;
    return freeze_clampf(f->playPos01, 0.0f, 1.0f);
}

float pl_freeze_get_norm_gain(const PL_Freeze* f)
{
    return (f != NULL) ? f->curNormGain : 1.0f;
}
