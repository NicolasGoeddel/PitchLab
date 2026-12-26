/*
 * PitchLab - Unvoiced-/Transienten-Bypass (Paket D)
 *
 * Reines C11, keine Host-Abhaengigkeit. Details und API in pl_transient_bypass.h.
 */

#include "pl_transient_bypass.h"
#include "pl_psync.h"
#include "pl_sibilant_feat.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_TB_PI           ( 3.14159265358979323846 )
#define PL_TB_RING_MIN_SIZE (32768)
#define PL_TB_RING_MAX_SIZE (262144)
#define PL_TB_HP_HZ        ( 2200.0 )
#define PL_TB_SLOW_TAU_SEC ( 0.060 )
#define PL_TB_HOLD_SEC     ( 0.014 )
#define PL_TB_COOLDOWN_SEC ( 0.040 )
#define PL_TB_PREFADE_SEC  ( 0.004 )
#define PL_TB_ATTACK_SEC   ( 0.004 )
#define PL_TB_RELEASE_SEC  ( 0.008 )
/* WP-111: Low-Band-Voicing-Guard (1-Pol-LP @ 850 Hz). */
#define PL_TB_LP_VOICE_HZ   ( 850.0 )
#define PL_TB_LF_GUARD_CUES ( 0.65f )
#define PL_TB_LF_CANCEL_HLD ( 0.80f )

struct PL_TransientBypass {
    double sampleRate;
    int    maxBlock;
    int    enabled;

    float* rawRing;
    float* maskRing;
    int ringSize;
    int ringMask;
    long long writePos;

    /* Gemeinsamer Vollraten-Zischlaut-Merker (HP ~2.2 kHz, LP 850 Hz). */
    PL_SibilantFeat sib;

    /* Cue-B Huellkurven-Folger */
    float  slowRms;
    float  slowCoef;
    int    holdLeft;
    int    cooldownLeft;
    int    holdSamples;
    int    cooldownSamples;

    /* Glaettung der Ausgabe-Blende */
    int    preFadeSamples;
    float  atkInc;
    float  relInc;
    float  env;
    int    prepared;
};

static void tb_update_rates(PL_TransientBypass* tb, double sr, int maxBlock)
{
    int blockRef;
    if (!(sr > 0.0))
        sr = 48000.0;
    tb->sampleRate = sr;
    tb->maxBlock = (maxBlock > 0) ? maxBlock : 128;

    pl_sibilant_feat_prepare(&tb->sib, sr, PL_TB_HP_HZ, PL_TB_LP_VOICE_HZ);

    blockRef = tb->maxBlock;
    tb->slowCoef = (float)(1.0 - exp(-(double)blockRef / (PL_TB_SLOW_TAU_SEC * sr)));

    tb->holdSamples     = (int)(PL_TB_HOLD_SEC * sr + 0.5);
    tb->cooldownSamples = (int)(PL_TB_COOLDOWN_SEC * sr + 0.5);
    tb->preFadeSamples  = (int)(PL_TB_PREFADE_SEC * sr + 0.5);
    if (tb->holdSamples < 1) tb->holdSamples = 1;
    if (tb->preFadeSamples < 0) tb->preFadeSamples = 0;

    {
        int atkS = (int)(PL_TB_ATTACK_SEC * sr + 0.5);
        int relS = (int)(PL_TB_RELEASE_SEC * sr + 0.5);
        tb->atkInc = (atkS > 0) ? (1.0f / (float)atkS) : 1.0f;
        tb->relInc = (relS > 0) ? (1.0f / (float)relS) : 1.0f;
    }
}

static int tb_required_ring_size(double sr, int maxBlock)
{
    int minNeed, sz;
    if (!(sr > 0.0)) sr = 48000.0;
    if (maxBlock < 1) maxBlock = 128;
    /* Max Pitch-Sync FFT window (200 ms) + 20 ms Lookahead/safety margin
     * + maxBlock + 16 samples. */
    minNeed = pl_psync_nominal_latency(200, sr) + (int)(0.020 * sr + 0.5) + maxBlock + 16;
    sz = PL_TB_RING_MIN_SIZE;
    while (sz < minNeed && sz < PL_TB_RING_MAX_SIZE)
        sz <<= 1;
    return sz;
}

static int tb_ensure_rings(PL_TransientBypass* tb, double sr, int maxBlock)
{
    const int needSize = tb_required_ring_size(sr, maxBlock);
    float* nr;
    float* nm;

    if (tb == NULL) return -1;
    if (tb->rawRing != NULL && tb->maskRing != NULL && needSize <= tb->ringSize) return 0;

    nr = (float*)calloc((size_t)needSize, sizeof(float));
    nm = (float*)calloc((size_t)needSize, sizeof(float));
    if (nr == NULL || nm == NULL) {
        free(nr);
        free(nm);
        return -1;
    }

    free(tb->rawRing);
    free(tb->maskRing);
    tb->rawRing = nr;
    tb->maskRing = nm;
    tb->ringSize = needSize;
    tb->ringMask = needSize - 1;
    return 0;
}

PL_TransientBypass* pl_transient_bypass_create(double sampleRate, int maxBlock)
{
    PL_TransientBypass* tb = (PL_TransientBypass*)calloc(1, sizeof(*tb));
    if (tb == NULL)
        return NULL;

    if (tb_ensure_rings(tb, sampleRate, maxBlock) != 0) {
        free(tb);
        return NULL;
    }

    tb->enabled = 1;
    tb_update_rates(tb, sampleRate, maxBlock);
    tb->prepared = 1;
    pl_transient_bypass_reset(tb);
    return tb;
}

void pl_transient_bypass_destroy(PL_TransientBypass** tb)
{
    if (tb == NULL || *tb == NULL)
        return;
    free((*tb)->rawRing);
    free((*tb)->maskRing);
    free(*tb);
    *tb = NULL;
}

void pl_transient_bypass_prepare(PL_TransientBypass* tb, double sampleRate,
                                 int maxBlock)
{
    if (tb == NULL)
        return;
    (void)tb_ensure_rings(tb, sampleRate, maxBlock);
    tb_update_rates(tb, sampleRate, maxBlock);
    pl_transient_bypass_reset(tb);
}

void pl_transient_bypass_reset(PL_TransientBypass* tb)
{
    if (tb == NULL || !tb->prepared)
        return;
    if (tb->rawRing != NULL && tb->ringSize > 0)
        memset(tb->rawRing, 0, (size_t)tb->ringSize * sizeof(float));
    if (tb->maskRing != NULL && tb->ringSize > 0)
        memset(tb->maskRing, 0, (size_t)tb->ringSize * sizeof(float));
    tb->writePos     = 0;
    pl_sibilant_feat_reset(&tb->sib);
    tb->slowRms      = 0.0f;
    tb->holdLeft     = 0;
    tb->cooldownLeft = 0;
    tb->env          = 0.0f;
}

void pl_transient_bypass_set_enabled(PL_TransientBypass* tb, int enabled)
{
    if (tb == NULL)
        return;
    tb->enabled = enabled ? 1 : 0;
}

int pl_transient_bypass_get_enabled(const PL_TransientBypass* tb)
{
    return (tb != NULL) ? tb->enabled : 0;
}

int pl_transient_bypass_push(PL_TransientBypass* tb,
                             const float* in, int nSamples,
                             int detVoiced, int motorDelaySamples,
                             float* rawOut, float* envOut)
{
    int i;
    float fullRms, hfRms, hfRatio, lfRatio, zcr, srScale, gate;
    int cueA, cueB;
    int delay, lookahead;
    int anyEnv = 0;

    if (tb == NULL || !tb->prepared || tb->ringSize <= 0 || in == NULL || nSamples <= 0) {
        if (rawOut != NULL && nSamples > 0)
            memset(rawOut, 0, (size_t)nSamples * sizeof(float));
        if (envOut != NULL && nSamples > 0)
            memset(envOut, 0, (size_t)nSamples * sizeof(float));
        return 0;
    }

    delay = motorDelaySamples;
    if (delay < 0) delay = 0;
    if (delay > tb->ringSize - nSamples - 4) delay = tb->ringSize - nSamples - 4;

    lookahead = tb->preFadeSamples;
    if (lookahead > delay)
        lookahead = delay;

    /* 1. Akustische Merkmale des 128-Sample-Frames (O(128)). */
    pl_sibilant_feat_reset_accum(&tb->sib);
    for (i = 0; i < nSamples; ++i) {
        const float x = isfinite(in[i]) ? in[i] : 0.0f;
        pl_sibilant_feat_push(&tb->sib, x);
    }

    fullRms = (float)sqrt(tb->sib.sumFull / (double)nSamples);
    hfRms   = (float)sqrt(tb->sib.sumHf   / (double)nSamples);
    lfRatio = (float)sqrt(tb->sib.sumLf / (double)nSamples)
              / (fullRms + 1.0e-9f);
    hfRatio = hfRms / (fullRms + 1.0e-9f);
    zcr     = (float)tb->sib.crossings / (float)nSamples;
    srScale = 48000.0f / (float)tb->sampleRate;

    /* Cue A: stimmlose Frikative / Zischlaute / Beatbox-HiHat (s, sh, f, h).
     * WP-111: starker LF-Anteil (stimmhafter Vokal) sperrt Cue A; extrem
     * zischende Hochton-Bursts (Hi-Hat) bleiben ausgenommen. */
    cueA = (fullRms > 0.005f)
        && (fullRms > 0.04f * tb->slowRms)
        && (hfRatio > 0.65f)
        && (zcr > 0.14f * srScale)
        && (lfRatio < PL_TB_LF_GUARD_CUES
            || (hfRatio > 0.85f && zcr > 0.24f * srScale))
        && (!detVoiced || (hfRatio > 0.80f && zcr > 0.22f * srScale));

    /* Cue B: harter Plosiv- / Pick- / Slap-Transienten-Einsatz. */
    if (tb->holdLeft > 0)
        tb->holdLeft -= nSamples;
    if (tb->cooldownLeft > 0)
        tb->cooldownLeft -= nSamples;

    if (tb->holdLeft <= 0 && tb->cooldownLeft <= 0) {
        const float refSlow = (tb->slowRms > 0.004f) ? tb->slowRms : 0.004f;
        /* Paket S.2 + WP-108: echte HF-Energie verlangen (> 0.45 statt 0.38),
         * damit tiefe Glottis-Attacks vor dem Pitch-Lock (z. B. A2 "Ah" mit
         * hfRatio ~ 0.41) keinen 14-ms-Rohsignal-Knacks ausloesen, waehrend
         * echte Plosive ("T"/"D", hfRatio >= 0.60) und S5 ("Hi") erhalten bleiben. */
        if (fullRms > 0.015f
            && fullRms > 3.2f * refSlow
            && hfRatio > 0.45f
            && lfRatio < PL_TB_LF_GUARD_CUES
            && (!detVoiced || hfRatio > 0.55f)) {
            tb->holdLeft     = tb->holdSamples;
            tb->cooldownLeft = tb->holdSamples + tb->cooldownSamples;
        }
    }
    /* WP-111: sobald ein stimmhafter Vokal beginnt, die Cue-B-Haltezeit
     * sofort beenden (kein 14-ms-Rohsignal-Leck). */
    if (tb->holdLeft > 0 && lfRatio > PL_TB_LF_CANCEL_HLD)
        tb->holdLeft = 0;
    cueB = (tb->holdLeft > 0);

    {
        const float coef = (nSamples == tb->maxBlock)
            ? tb->slowCoef
            : (float)(1.0 - exp(-(double)nSamples
                                / (PL_TB_SLOW_TAU_SEC * tb->sampleRate)));
        tb->slowRms += coef * (fullRms - tb->slowRms);
    }

    gate = (cueA || cueB) ? 1.0f : 0.0f;

    /* 2. In den Ring schreiben + latenz-/lookahead-ausgerichtete Ausgabe. */
    for (i = 0; i < nSamples; ++i) {
        const float x = isfinite(in[i]) ? in[i] : 0.0f;
        const int wIdx = (int)(tb->writePos & (long long)tb->ringMask);
        const int rRawIdx = (int)((tb->writePos - (long long)delay) & (long long)tb->ringMask);
        const int rMaskIdx = (int)((tb->writePos - (long long)delay + (long long)lookahead) &
                                   (long long)tb->ringMask);
        float tgt;

        /* Erst schreiben, dann lesen: bei delay <= lookahead zeigt rMaskIdx
         * damit auf den aktuellen Frame statt auf einen 32k-Sample alten Rest. */
        tb->rawRing[wIdx]  = x;
        tb->maskRing[wIdx] = gate;
        tb->writePos++;

        tgt = tb->enabled ? tb->maskRing[rMaskIdx] : 0.0f;

        if (tgt > tb->env) {
            tb->env += tb->atkInc;
            if (tb->env > tgt) tb->env = tgt;
        } else if (tgt < tb->env) {
            tb->env -= tb->relInc;
            if (tb->env < tgt) tb->env = tgt;
        }

        if (rawOut != NULL)
            rawOut[i] = tb->rawRing[rRawIdx];
        if (envOut != NULL) {
            envOut[i] = tb->env;
            if (tb->env > 1.0e-5f)
                anyEnv = 1;
        }
    }

    return anyEnv;
}
