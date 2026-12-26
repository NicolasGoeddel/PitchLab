/*
 * PitchLab - 2-Band Multi-Resolution FFT Engine (Paket F)
 *
 * Reines C11, keine Host-Abhaengigkeit. Alle Puffer werden ausschliesslich in
 * pl_multires_voice_create() vorallokiert; im Audio-Pfad finden weder
 * Allokationen noch Locks oder Trigonometrie statt.
 */

#include "pl_multires.h"
#include "sparta_pitch_shift.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define PL_MULTIRES_SANITIZE ( 1.0e-30f )

struct PL_MultiresVoice {
    void* longEng;
    void* shortEng;
    int   fftLong;
    int   fftShort;
    int   osamp;
    int   nChannels;
    int   maxBlock;
    double sampleRate;

    float* inFlat;
    float* longOut;
    float* shortOut;
    float* shortDelayBuf;

    int       shortDelay;
    int       delayCap;
    long long delayMask;
    long long delayWritePos;

    float  factorTarget;
    float  splitHz;
    int    phaseLockMode;
    double glideSec;
};

static int clamp_pow2_1024_16384(int fftSize)
{
    int p = 1024;
    if (fftSize <= 1024)
        return 1024;
    if (fftSize >= 16384) return 16384;
    while (p < fftSize && p < 16384)
        p <<= 1;
    return p;
}

static int next_pow2_int(int minSize)
{
    int p = 64;
    while (p < minSize && p < (1 << 20))
        p <<= 1;
    return p;
}

static float clamp_factor(float factor)
{
    if (!isfinite(factor) || factor <= 0.0f)
        return 1.0f;
    if (factor < PL_MULTIRES_MIN_FACTOR)
        return PL_MULTIRES_MIN_FACTOR;
    if (factor > PL_MULTIRES_MAX_FACTOR)
        return PL_MULTIRES_MAX_FACTOR;
    return factor;
}

static float clamp_split_hz(float splitHz)
{
    if (!isfinite(splitHz) || splitHz <= 0.0f)
        return PL_MULTIRES_DEFAULT_SPLIT_HZ;
    if (splitHz < PL_MULTIRES_MIN_SPLIT_HZ)
        return PL_MULTIRES_MIN_SPLIT_HZ;
    if (splitHz > PL_MULTIRES_MAX_SPLIT_HZ)
        return PL_MULTIRES_MAX_SPLIT_HZ;
    return splitHz;
}

static void split_band_bounds(float splitHz, float* loOut, float* hiOut)
{
    float halfW = 0.04f * splitHz;
    if (halfW < 40.0f) halfW = 40.0f;
    if (halfW > 120.0f) halfW = 120.0f;
    *loOut = splitHz - halfW;
    *hiOut = splitHz + halfW;
}

int pl_multires_nominal_latency(int fftSize)
{
    return clamp_pow2_1024_16384(fftSize);
}

int pl_multires_resolve_short_fft(int fftLong, int shortChoice, double sampleRate)
{
    int resolvedLong = clamp_pow2_1024_16384(fftLong);
    int target;

    if (!isfinite(sampleRate) || sampleRate <= 0.0)
        sampleRate = 48000.0;

    switch (shortChoice) {
    case PL_MULTIRES_SHORT_512:
        target = 512;
        break;
    case PL_MULTIRES_SHORT_1024:
        target = 1024;
        break;
    case PL_MULTIRES_SHORT_2048:
        target = 2048;
        break;
    case PL_MULTIRES_SHORT_AUTO:
    default:
        if (sampleRate > 128000.0)
            target = 4096;
        else if (sampleRate > 50000.0)
            target = 2048;
        else
            target = 1024;
        break;
    }

    while (target >= resolvedLong && target > 256)
        target >>= 1;
    if (target < 256)
        target = 256;
    return target;
}

float pl_multires_recommended_split_hz(double sampleRate)
{
    (void)sampleRate;
    return PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

PL_MultiresVoice* pl_multires_voice_create_ex(int nChannels,
                                              double sampleRate,
                                              int maxBlock,
                                              int fftSize,
                                              int osamp,
                                              int shortChoice,
                                              float splitHz)
{
    PL_MultiresVoice* v;
    float loHz, hiHz;
    int ch;

    if (nChannels < 1) nChannels = 1;
    if (nChannels > 2) nChannels = 2;
    if (maxBlock < 1)  maxBlock = 128;
    if (!isfinite(sampleRate) || sampleRate <= 0.0)
        sampleRate = 48000.0;
    if (osamp < 2)  osamp = 2;
    if (osamp > 32) osamp = 32;

    v = (PL_MultiresVoice*)calloc(1, sizeof(PL_MultiresVoice));
    if (v == NULL)
        return NULL;

    v->fftLong = clamp_pow2_1024_16384(fftSize);
    v->fftShort   = pl_multires_resolve_short_fft(v->fftLong, shortChoice, sampleRate);
    v->osamp      = osamp;
    v->nChannels  = nChannels;
    v->maxBlock   = maxBlock;
    v->sampleRate = sampleRate;

    v->shortDelay    = v->fftLong - v->fftShort;
    v->delayCap      = next_pow2_int(v->shortDelay + maxBlock + 16);
    v->delayMask     = (long long)(v->delayCap - 1);
    v->delayWritePos = 0;

    v->factorTarget  = 1.0f;
    v->splitHz       = clamp_split_hz(splitHz);
    v->phaseLockMode = SPARTA_PITCH_SHIFT_PHASE_LOCK_DEFAULT;
    v->glideSec      = SPARTA_PITCH_SHIFT_DEFAULT_TAU_SEC;

    v->inFlat        = (float*)calloc((size_t)(nChannels * maxBlock), sizeof(float));
    v->longOut       = (float*)calloc((size_t)(nChannels * maxBlock), sizeof(float));
    v->shortOut      = (float*)calloc((size_t)(nChannels * maxBlock), sizeof(float));
    v->shortDelayBuf = (float*)calloc((size_t)(nChannels * v->delayCap), sizeof(float));

    if (v->inFlat == NULL || v->longOut == NULL
        || v->shortOut == NULL || v->shortDelayBuf == NULL) {
        pl_multires_voice_destroy(&v);
        return NULL;
    }

    sparta_pitchShift_create(&v->longEng, nChannels, v->fftLong, osamp,
                             (float)sampleRate);
    sparta_pitchShift_create(&v->shortEng, nChannels, v->fftShort, osamp,
                             (float)sampleRate);

    if (v->longEng == NULL || v->shortEng == NULL) {
        pl_multires_voice_destroy(&v);
        return NULL;
    }

    split_band_bounds(v->splitHz, &loHz, &hiHz);
    for (ch = 0; ch < 2; ch++) {
        void* eng = (ch == 0) ? v->longEng : v->shortEng;
        int maskMode = (ch == 0)
            ? SPARTA_PITCH_SHIFT_BAND_MASK_LOW
            : SPARTA_PITCH_SHIFT_BAND_MASK_HIGH;
        sparta_pitchShift_setFormantMode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
        sparta_pitchShift_setBinAxisInterpolation(eng, 1);
        sparta_pitchShift_setPhaseLockMode(eng, v->phaseLockMode);
        sparta_pitchShift_setSmoothingTimeSec(eng, v->glideSec);
        sparta_pitchShift_resetFactor(eng, 1.0f);
        sparta_pitchShift_setOutputBandMask(eng, maskMode, loHz, hiHz);
    }

    return v;
}

PL_MultiresVoice* pl_multires_voice_create(int nChannels,
                                           double sampleRate,
                                           int maxBlock,
                                           int fftSize,
                                           int osamp)
{
    return pl_multires_voice_create_ex(nChannels, sampleRate, maxBlock,
                                       fftSize, osamp,
                                       PL_MULTIRES_SHORT_AUTO,
                                       pl_multires_recommended_split_hz(sampleRate));
}

void pl_multires_voice_destroy(PL_MultiresVoice** v)
{
    PL_MultiresVoice* p;
    if (v == NULL || *v == NULL)
        return;
    p = *v;
    if (p->longEng != NULL)
        sparta_pitchShift_destroy(&p->longEng);
    if (p->shortEng != NULL)
        sparta_pitchShift_destroy(&p->shortEng);
    free(p->inFlat);
    free(p->longOut);
    free(p->shortOut);
    free(p->shortDelayBuf);
    free(p);
    *v = NULL;
}

void pl_multires_voice_reset(PL_MultiresVoice* v)
{
    if (v == NULL)
        return;
    if (v->longEng != NULL)
        sparta_pitchShift_reset(v->longEng);
    if (v->shortEng != NULL)
        sparta_pitchShift_reset(v->shortEng);
    if (v->shortDelayBuf != NULL)
        memset(v->shortDelayBuf, 0,
               (size_t)(v->nChannels * v->delayCap) * sizeof(float));
    v->delayWritePos = 0;
}

void pl_multires_voice_set_factor(PL_MultiresVoice* v, float factor)
{
    if (v == NULL)
        return;
    v->factorTarget = clamp_factor(factor);
}

void pl_multires_voice_reset_factor(PL_MultiresVoice* v, float factor)
{
    float f;
    if (v == NULL)
        return;
    f = clamp_factor(factor);
    v->factorTarget = f;
    if (v->longEng != NULL)
        sparta_pitchShift_resetFactor(v->longEng, f);
    if (v->shortEng != NULL)
        sparta_pitchShift_resetFactor(v->shortEng, f);
}

void pl_multires_voice_set_glide_ms(PL_MultiresVoice* v, float glideMs)
{
    double sec;
    if (v == NULL)
        return;
    sec = (isfinite(glideMs) && glideMs > 0.0f)
        ? ((double)glideMs * 0.001) : 0.0;
    v->glideSec = sec;
    if (v->longEng != NULL)
        sparta_pitchShift_setSmoothingTimeSec(v->longEng, sec);
    if (v->shortEng != NULL)
        sparta_pitchShift_setSmoothingTimeSec(v->shortEng, sec);
}

/* WP-85 / Audit P2.2: Bit-reversed 16er-Raster. Voices 0..7 belegen exact
 * die alten /8-Positionen (even /16 slots), Voices 8..15 die ungeraden. */
static const int kPlMultiresBitRev16[16] = {
    0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15
};

void pl_multires_voice_set_hop_stagger(PL_MultiresVoice* v,
                                       int slotIndex, int nSlots)
{
    int slotPos, stepLong, offLong, offShort;

    (void)nSlots;   /* festes 16er-Raster; Parameter nur fuer die API-Form */

    if (v == NULL)
        return;

    if (slotIndex < 0)
        slotIndex = 0;
    slotPos = kPlMultiresBitRev16[slotIndex & 15];

    stepLong = (v->osamp > 0) ? (v->fftLong / v->osamp) : 0;
    offLong  = (stepLong > 0) ? ((slotPos * stepLong) / 16) : 0;

    /* Slot 0 bleibt in beiden Baendern bei 0 (bit-identisch). Im Hochband
       laeuft das Raster um +2/16 (= +1/8) verschoben, damit Long- und
       Short-Hop nicht gleichzeitig feuern und Voices 8..15 eigene ungerade
       Slots belegen. */
    if (slotIndex == 0) {
        offShort = 0;
    } else {
        int stepShort = (v->osamp > 0) ? (v->fftShort / v->osamp) : 0;

        offShort = (stepShort > 0)
                 ? (((slotPos + 2) & 15) * stepShort) / 16
                 : 0;
    }

    if (v->longEng != NULL)
        sparta_pitchShift_setHopPhaseOffset(v->longEng, offLong);
    if (v->shortEng != NULL)
        sparta_pitchShift_setHopPhaseOffset(v->shortEng, offShort);
}

void pl_multires_voice_set_phase_lock_mode(PL_MultiresVoice* v, int mode)
{
    if (v == NULL)
        return;
    if (mode < SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_OFF;
    if (mode > SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX)
        mode = SPARTA_PITCH_SHIFT_PHASE_LOCK_MODE_MAX;
    v->phaseLockMode = mode;
    if (v->longEng != NULL)
        sparta_pitchShift_setPhaseLockMode(v->longEng, mode);
    if (v->shortEng != NULL)
        sparta_pitchShift_setPhaseLockMode(v->shortEng, mode);
}

void pl_multires_voice_set_split_hz(PL_MultiresVoice* v, float splitHz)
{
    float clamped;
    float loHz, hiHz;

    if (v == NULL)
        return;
    clamped = clamp_split_hz(splitHz);
    if (fabsf(clamped - v->splitHz) <= 0.5f)
        return;
    v->splitHz = clamped;
    split_band_bounds(clamped, &loHz, &hiHz);
    if (v->longEng != NULL)
        sparta_pitchShift_setOutputBandMask(v->longEng,
                                            SPARTA_PITCH_SHIFT_BAND_MASK_LOW,
                                            loHz, hiHz);
    if (v->shortEng != NULL)
        sparta_pitchShift_setOutputBandMask(v->shortEng,
                                            SPARTA_PITCH_SHIFT_BAND_MASK_HIGH,
                                            loHz, hiHz);
}

int pl_multires_voice_fft_short(const PL_MultiresVoice* v)
{
    return (v != NULL) ? v->fftShort : 0;
}

float pl_multires_voice_split_hz(const PL_MultiresVoice* v)
{
    return (v != NULL) ? v->splitHz : PL_MULTIRES_DEFAULT_SPLIT_HZ;
}

float pl_multires_voice_smoothed_factor(const PL_MultiresVoice* v)
{
    if (v == NULL || v->longEng == NULL)
        return 1.0f;
    return sparta_pitchShift_getSmoothedFactor(v->longEng);
}

void pl_multires_voice_process(PL_MultiresVoice* v,
                               const float* const* in,
                               float* const* out,
                               int nChannels,
                               int nSamples)
{
    int offset = 0;
    int activeCh;

    if (v == NULL || in == NULL || out == NULL || nSamples <= 0 || nChannels <= 0)
        return;

    activeCh = (nChannels < v->nChannels) ? nChannels : v->nChannels;

    while (offset < nSamples) {
        int chunk = nSamples - offset;
        int ch, i;
        if (chunk > v->maxBlock)
            chunk = v->maxBlock;

        for (ch = 0; ch < v->nChannels; ch++) {
            float* dst = v->inFlat + (size_t)ch * (size_t)chunk;
            const float* src = (ch < activeCh) ? in[ch] : in[0];
            if (src != NULL) {
                memcpy(dst, src + offset, (size_t)chunk * sizeof(float));
            } else {
                memset(dst, 0, (size_t)chunk * sizeof(float));
            }
        }

        sparta_pitchShift_apply(v->longEng, v->factorTarget, chunk,
                                v->inFlat, v->longOut);
        sparta_pitchShift_apply(v->shortEng, v->factorTarget, chunk,
                                v->inFlat, v->shortOut);

        for (ch = 0; ch < activeCh; ch++) {
            float* ring = v->shortDelayBuf + (size_t)ch * (size_t)v->delayCap;
            const float* lPtr = v->longOut + (size_t)ch * (size_t)chunk;
            const float* sPtr = v->shortOut + (size_t)ch * (size_t)chunk;
            float* oPtr = out[ch] + offset;
            long long wp = v->delayWritePos;

            if (oPtr == NULL)
                continue;
            for (i = 0; i < chunk; i++) {
                float sVal = sPtr[i];
                float lVal = lPtr[i];
                float delayed;
                float sum;
                size_t rIdx;

                if (!isfinite(sVal) || fabsf(sVal) < PL_MULTIRES_SANITIZE)
                    sVal = 0.0f;
                if (!isfinite(lVal) || fabsf(lVal) < PL_MULTIRES_SANITIZE)
                    lVal = 0.0f;

                ring[(size_t)(wp & v->delayMask)] = sVal;
                rIdx = (size_t)((wp - (long long)v->shortDelay) & v->delayMask);
                delayed = ring[rIdx];
                sum = lVal + delayed;
                if (!isfinite(sum) || fabsf(sum) < PL_MULTIRES_SANITIZE)
                    sum = 0.0f;
                oPtr[i] = sum;
                wp++;
            }
        }

        /* Falls Aufrufer mehr Kanaele als nChannels hat (unueblich, defensiv) */
        for (ch = activeCh; ch < nChannels; ch++) {
            if (out[ch] != NULL && out[0] != NULL)
                memcpy(out[ch] + offset, out[0] + offset,
                       (size_t)chunk * sizeof(float));
        }

        v->delayWritePos += (long long)chunk;
        offset += chunk;
    }
}
