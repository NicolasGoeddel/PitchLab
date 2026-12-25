/*
 * PitchLab - WSOLA-Motor (Paket D): Waveform-Similarity Overlap-Add + Resampling
 *
 * Reines C11, keine Host-Abhaengigkeit. Details und API in pl_wsola.h.
 */

#include "pl_wsola.h"
#include "pl_simd_math.h"

#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PL_WSOLA_PI              ( 3.14159265358979323846 )
#define PL_WSOLA_SANITIZE        ( 1.0e-20f )
#define PL_WSOLA_DEFAULT_GLIDE   ( 10.0 )
#define PL_WSOLA_FADE_MS         ( 5.0 )

struct PL_WsolaVoice {
    double sampleRate;
    int    nChannels;
    int    maxBlock;

    int    winLen;          /* L: gerade Laenge ~20 ms (960 @ 48 kHz) */
    int    hopLen;          /* H_s = L / 2 (~10 ms = 480 @ 48 kHz)   */
    int    wSearch;         /* W_search ~16.5 ms (792 @ 48 kHz)      */
    int    nominalLatency;  /* H_s + W_search (1272 @ 48 kHz)        */

    int    inRingLen;       /* Zweierpotenz >= 8192 (@ 48 kHz)       */
    int    inMask;
    int    tsmRingLen;      /* Zweierpotenz >= 4096 (@ 48 kHz)       */
    int    tsmMask;

    float* win;             /* periodisches Hann-Fenster [winLen]    */
    float* inRing[2];       /* Eingangsring (ggf. AA-gefiltert)      */
    float* refRing;         /* optionaler Referenzring fuer NCC      */
    float* tsmRing[2];      /* TSM-Zwischenring                      */
    float* overlapTail[2];  /* zweiter Halbblock [hopLen]            */
    /* WP-115: adaptive Tief-Downpitch-Kornlaenge + OLA-Fenstersumme. */
    float*    tsmWsum;         /* OLA window sum ring [tsmRingLen]      */
    long long tsmClearPos;     /* next ring position to zero-clear ahead */
    long long firstFullTsmPos; /* first TSM index with overlapping grains */
    int       lastHopLen;      /* hop length used by previous grain      */

    /* 4.-Ordnung Butterworth-Anti-Aliasing-Tiefpass fuer factor > 1.02. */
    double aaB0[2], aaB1[2], aaB2[2], aaA1[2], aaA2[2];
    double aaZ1[2][2], aaZ2[2][2];
    double aaLastFactor;

    long long inWritePos;     /* naechste Eingangs-Schreibposition     */
    long long tsmWritePos;    /* naechste TSM-Schreibposition          */
    long long prevGrainStart; /* Start des vorigen Korns               */
    double    tsmReadPos;     /* fraktionale Lese-Position im tsmRing  */

    double factorTarget;
    double factorCur;
    double glideMs;
    double factorCoef;        /* pro-Sample-Glaettung aus glideMs      */

    double fadeGain;          /* 5-ms-Einblender nach Reset            */
    double fadeInc;
    int    fresh;
    /* WP-92: Ein expliziter reset_factor(start) definiert den Startpunkt eines
     * Glides. Der erstmalige "fresh"-Snap darf diesen Start nicht ueberschreiben
     * (sonst springt WSOLA bei jedem Portamento sofort auf das Ziel). Die
     * Korn-Suche (fresh) bleibt davon unberuehrt. */
    int    factorFreshSnap;
    int    prepared;
};

static int wsola_clamp_int(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int wsola_next_pow2(int v)
{
    int p = 64;
    while (p < v && p < (1 << 22))
        p <<= 1;
    return p;
}

static float wsola_sanitize(float x)
{
    if (!isfinite(x))
        return 0.0f;
    if (fabsf(x) < PL_WSOLA_SANITIZE)
        return 0.0f;
    return x;
}

int pl_wsola_nominal_latency(double sampleRate)
{
    int halfL, wSearch;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    halfL = (int)(0.010 * sampleRate + 0.5);
    if (halfL < 32)
        halfL = 32;
    wSearch = (int)(0.0165 * sampleRate + 0.5);
    return halfL + wSearch;
}

int pl_wsola_effective_delay(double sampleRate, double factor)
{
    const int nom = pl_wsola_nominal_latency(sampleRate);
    int upDelay;
    double t;
    if (!(sampleRate > 0.0) || !isfinite(sampleRate))
        sampleRate = 48000.0;
    if (!isfinite(factor) || factor <= 1.02)
        return nom;
    upDelay = (int)lround(836.0 * (sampleRate / 48000.0));
    if (upDelay > nom)
        upDelay = nom;
    t = (factor - 1.02) / (2.0 - 1.02);
    if (t > 1.0)
        t = 1.0;
    return (int)lround((double)nom + ((double)upDelay - (double)nom) * t);
}

static void wsola_update_aa_filter(PL_WsolaVoice* v, double effFactor)
{
    static const double qStages[2] = { 0.541196100146197, 1.3065629648763766 };
    const double kFc = 0.40;
    double fc, w0, cs, sn;
    int s;

    if (v == NULL || !(v->sampleRate > 0.0))
        return;
    if (effFactor < 1.0)
        effFactor = 1.0;
    if (effFactor <= 1.02) {
        fc = 0.46 * v->sampleRate;
    } else if (effFactor < 1.12) {
        const double tFc = (effFactor - 1.02) / 0.10;
        fc = (1.0 - tFc) * (0.46 * v->sampleRate) + tFc * (kFc * v->sampleRate / effFactor);
    } else {
        fc = kFc * v->sampleRate / effFactor;
    }
    if (fc < 200.0)
        fc = 200.0;
    if (fc > 0.46 * v->sampleRate) fc = 0.46 * v->sampleRate;

    w0 = 2.0 * PL_WSOLA_PI * fc / v->sampleRate;
    cs = cos(w0);
    sn = sin(w0);
    for (s = 0; s < 2; ++s) {
        double alpha = sn / (2.0 * qStages[s]);
        double a0 = 1.0 + alpha;
        v->aaB0[s] = ((1.0 - cs) * 0.5) / a0;
        v->aaB1[s] = (1.0 - cs) / a0;
        v->aaB2[s] = ((1.0 - cs) * 0.5) / a0;
        v->aaA1[s] = (-2.0 * cs) / a0;
        v->aaA2[s] = (1.0 - alpha) / a0;
    }
    v->aaLastFactor = effFactor;
}

static void wsola_update_factor_coef(PL_WsolaVoice* v)
{
    if (v == NULL || !(v->sampleRate > 0.0))
        return;
    if (v->glideMs <= 0.0) {
        v->factorCoef = 1.0;
    } else {
        v->factorCoef = 1.0 - exp(-1.0 / (v->glideMs * 0.001 * v->sampleRate));
    }
}

static void wsola_free_buffers(PL_WsolaVoice* v)
{
    int ch;
    if (v == NULL)
        return;
    free(v->win);
    v->win = NULL;
    free(v->refRing);
    v->refRing = NULL;
    free(v->tsmWsum);
    v->tsmWsum = NULL;
    for (ch = 0; ch < 2; ++ch) {
        free(v->inRing[ch]);
        free(v->tsmRing[ch]);
        free(v->overlapTail[ch]);
        v->inRing[ch] = NULL;
        v->tsmRing[ch] = NULL;
        v->overlapTail[ch] = NULL;
    }
}

static int wsola_alloc(PL_WsolaVoice* v, int nChannels, double sampleRate,
                       int maxBlock)
{
    int ch, i;
    int halfL, minIn, minTsm, fadeSamples;

    if (v == NULL)
        return -1;
    if (!(sampleRate > 0.0))
        sampleRate = 48000.0;
    nChannels = wsola_clamp_int(nChannels, 1, 2);
    maxBlock = (maxBlock > 0) ? maxBlock : 128;

    wsola_free_buffers(v);

    v->sampleRate = sampleRate;
    v->nChannels  = nChannels;
    v->maxBlock   = maxBlock;

    halfL = (int)(0.010 * sampleRate + 0.5);
    if (halfL < 32)
        halfL = 32;
    v->hopLen  = halfL;
    v->winLen  = 2 * halfL;
    v->wSearch = (int)(0.0165 * sampleRate + 0.5);
    v->nominalLatency = v->hopLen + v->wSearch;

    minIn = 2 * (v->winLen + 2 * v->wSearch) + maxBlock + 64;
    if (minIn < 8192)
        minIn = 8192;
    v->inRingLen = wsola_next_pow2(minIn);
    v->inMask    = v->inRingLen - 1;

    minTsm = 2 * v->winLen + (int)ceil((double)maxBlock * (double)PL_WSOLA_MAX_FACTOR) + 256;
    if (minTsm < 4096)
        minTsm = 4096;
    v->tsmRingLen = wsola_next_pow2(minTsm);
    v->tsmMask    = v->tsmRingLen - 1;

    v->win = (float*)calloc((size_t)v->winLen, sizeof(float));
    v->refRing = (float*)calloc((size_t)v->inRingLen, sizeof(float));
    v->tsmWsum = (float*)calloc((size_t)v->tsmRingLen, sizeof(float));
    if (v->win == NULL || v->refRing == NULL || v->tsmWsum == NULL) {
        wsola_free_buffers(v);
        v->prepared = 0;
        return -1;
    }
    /* Periodisches Hann-Fenster: win[i] + win[i + H_s] == 1.0f exakt. */
    for (i = 0; i < v->winLen; ++i) {
        v->win[i] = 0.5f * (1.0f - (float)cos(2.0 * PL_WSOLA_PI * (double)i
                                              / (double)v->winLen));
    }

    for (ch = 0; ch < nChannels; ++ch) {
        v->inRing[ch]      = (float*)calloc((size_t)v->inRingLen, sizeof(float));
        v->tsmRing[ch]     = (float*)calloc((size_t)v->tsmRingLen, sizeof(float));
        v->overlapTail[ch] = (float*)calloc((size_t)v->hopLen, sizeof(float));
        if (v->inRing[ch] == NULL || v->tsmRing[ch] == NULL
            || v->overlapTail[ch] == NULL) {
            wsola_free_buffers(v);
            v->prepared = 0;
            return -1;
        }
    }

    fadeSamples = (int)(PL_WSOLA_FADE_MS * 0.001 * sampleRate + 0.5);
    if (fadeSamples < 1)
        fadeSamples = 1;
    v->fadeInc = 1.0 / (double)fadeSamples;
    wsola_update_factor_coef(v);
    v->prepared = 1;
    pl_wsola_voice_reset(v);
    return 0;
}

PL_WsolaVoice* pl_wsola_voice_create(int nChannels, double sampleRate,
                                     int maxBlock)
{
    PL_WsolaVoice* v = (PL_WsolaVoice*)calloc(1, sizeof(*v));
    if (v == NULL)
        return NULL;
    v->glideMs = PL_WSOLA_DEFAULT_GLIDE;
    if (wsola_alloc(v, nChannels, sampleRate, maxBlock) != 0) {
        free(v);
        return NULL;
    }
    return v;
}

void pl_wsola_voice_destroy(PL_WsolaVoice** v)
{
    if (v == NULL || *v == NULL)
        return;
    wsola_free_buffers(*v);
    free(*v);
    *v = NULL;
}

void pl_wsola_voice_reset(PL_WsolaVoice* v)
{
    int ch;
    if (v == NULL || !v->prepared)
        return;
    for (ch = 0; ch < v->nChannels; ++ch) {
        if (v->inRing[ch] != NULL)
            memset(v->inRing[ch], 0, (size_t)v->inRingLen * sizeof(float));
        if (v->tsmRing[ch] != NULL)
            memset(v->tsmRing[ch], 0, (size_t)v->tsmRingLen * sizeof(float));
        if (v->overlapTail[ch] != NULL)
            memset(v->overlapTail[ch], 0, (size_t)v->hopLen * sizeof(float));
    }
    if (v->refRing != NULL)
        memset(v->refRing, 0, (size_t)v->inRingLen * sizeof(float));
    if (v->tsmWsum != NULL)
        memset(v->tsmWsum, 0, (size_t)v->tsmRingLen * sizeof(float));
    v->tsmClearPos     = 0;
    v->firstFullTsmPos = 0;
    v->lastHopLen      = v->hopLen;
    memset(v->aaZ1, 0, sizeof(v->aaZ1));
    memset(v->aaZ2, 0, sizeof(v->aaZ2));
    v->aaLastFactor = 0.0;

    v->inWritePos     = 0;
    v->tsmWritePos    = 0;
    v->prevGrainStart = -(long long)v->nominalLatency - (long long)v->hopLen;
    v->tsmReadPos     = 0.0;

    v->factorTarget = 1.0;
    v->factorCur    = 1.0;
    v->fadeGain     = 0.0;
    v->fresh        = 1;
    v->factorFreshSnap = 1;
}

void pl_wsola_voice_prepare(PL_WsolaVoice* v, double sampleRate,
                            int nChannels, int maxBlock)
{
    if (v == NULL)
        return;
    if (!v->prepared
        || v->nChannels != wsola_clamp_int(nChannels, 1, 2)
        || v->maxBlock != ((maxBlock > 0) ? maxBlock : 128)
        || v->sampleRate != ((sampleRate > 0.0) ? sampleRate : 48000.0)) {
        (void)wsola_alloc(v, nChannels, sampleRate, maxBlock);
    } else {
        pl_wsola_voice_reset(v);
    }
}

int pl_wsola_voice_latency(const PL_WsolaVoice* v)
{
    return (v != NULL) ? v->nominalLatency : 0;
}

void pl_wsola_voice_set_factor(PL_WsolaVoice* v, float factor)
{
    double f;
    if (v == NULL)
        return;
    f = isfinite((double)factor) ? (double)factor : 1.0;
    if (f < (double)PL_WSOLA_MIN_FACTOR)
        f = (double)PL_WSOLA_MIN_FACTOR;
    if (f > (double)PL_WSOLA_MAX_FACTOR)
        f = (double)PL_WSOLA_MAX_FACTOR;
    v->factorTarget = f;
}

void pl_wsola_voice_set_glide_ms(PL_WsolaVoice* v, float ms)
{
    double m;
    if (v == NULL)
        return;
    m = isfinite((double)ms) ? (double)ms : PL_WSOLA_DEFAULT_GLIDE;
    if (m < 0.0)
        m = 0.0;
    v->glideMs = m;
    wsola_update_factor_coef(v);
}

void pl_wsola_voice_reset_factor(PL_WsolaVoice* v, float factor)
{
    double f;
    if (v == NULL)
        return;
    f = isfinite((double)factor) ? (double)factor : 1.0;
    if (f < (double)PL_WSOLA_MIN_FACTOR)
        f = (double)PL_WSOLA_MIN_FACTOR;
    if (f > (double)PL_WSOLA_MAX_FACTOR)
        f = (double)PL_WSOLA_MAX_FACTOR;
    v->factorTarget = f;
    v->factorCur    = f;
    /* WP-92: Der Faktor ist jetzt bewusst gesetzt; kein Fresh-Snap mehr. */
    if (v->fresh)
        v->factorFreshSnap = 0;
}

float pl_wsola_voice_smoothed_factor(const PL_WsolaVoice* v)
{
    return (v != NULL) ? (float)v->factorCur : 1.0f;
}

int pl_wsola_voice_phase_differs(const PL_WsolaVoice* v,
                                 const PL_WsolaVoice* ref)
{
    double pV, pR;
    if (v == NULL || ref == NULL || v == ref
        || !v->prepared || !ref->prepared
        || v->hopLen != ref->hopLen
        || v->tsmRingLen != ref->tsmRingLen
        || v->inWritePos != ref->inWritePos)
        return 0;
    pV = v->tsmReadPos - (double)v->tsmWritePos;
    pR = ref->tsmReadPos - (double)ref->tsmWritePos;
    if (fabs(pV - pR) > 0.5)
        return 1;
    if (v->prevGrainStart != ref->prevGrainStart)
        return 1;
    return 0;
}

void pl_wsola_voice_copy_phase_from(PL_WsolaVoice* v,
                                    const PL_WsolaVoice* ref)
{
    int ch;
    if (v == NULL || ref == NULL || v == ref
        || !v->prepared || !ref->prepared
        || v->nChannels != ref->nChannels
        || v->tsmRingLen != ref->tsmRingLen
        || v->hopLen != ref->hopLen)
        return;
    for (ch = 0; ch < v->nChannels && ch < 2; ++ch) {
        if (v->tsmRing[ch] != NULL && ref->tsmRing[ch] != NULL)
            memcpy(v->tsmRing[ch], ref->tsmRing[ch],
                   (size_t)v->tsmRingLen * sizeof(float));
        if (v->overlapTail[ch] != NULL && ref->overlapTail[ch] != NULL)
            memcpy(v->overlapTail[ch], ref->overlapTail[ch],
                   (size_t)v->hopLen * sizeof(float));
    }
    if (v->tsmWsum != NULL && ref->tsmWsum != NULL)
        memcpy(v->tsmWsum, ref->tsmWsum,
               (size_t)v->tsmRingLen * sizeof(float));
    v->tsmClearPos     = ref->tsmClearPos;
    v->firstFullTsmPos = ref->firstFullTsmPos;
    v->lastHopLen      = ref->lastHopLen;
    v->tsmWritePos    = ref->tsmWritePos;
    v->tsmReadPos     = ref->tsmReadPos;
    v->prevGrainStart = ref->prevGrainStart;
    v->factorCur      = ref->factorCur;
    v->aaLastFactor   = ref->aaLastFactor;
    memcpy(v->aaB0, ref->aaB0, sizeof(v->aaB0));
    memcpy(v->aaB1, ref->aaB1, sizeof(v->aaB1));
    memcpy(v->aaB2, ref->aaB2, sizeof(v->aaB2));
    memcpy(v->aaA1, ref->aaA1, sizeof(v->aaA1));
    memcpy(v->aaA2, ref->aaA2, sizeof(v->aaA2));
    memcpy(v->aaZ1, ref->aaZ1, sizeof(v->aaZ1));
    memcpy(v->aaZ2, ref->aaZ2, sizeof(v->aaZ2));
    v->fresh = ref->fresh;
}

static long long wsola_find_best_start(const PL_WsolaVoice* v, long long nom,
                                       int useRef, int hTpl, int lCur)
{
    const float* ring = (useRef && v->refRing != NULL) ? v->refRing : v->inRing[0];
    const int mask = v->inMask;
    const int H = hTpl;
    const int L = lCur;
    const int W = v->wSearch;
    const long long nat = v->prevGrainStart + (long long)v->lastHopLen;
    const float invW = (W > 0) ? (1.0f / (float)W) : 0.0f;

    long long minValid = v->inWritePos - (long long)v->inRingLen + 4;
    long long maxStart = v->inWritePos - (long long)L;
    long long loD, hiD, d, bestCoarseD = 0, bestD = 0;
    float eT = 0.0f;
    float bestScore = -1.0e30f;
    int k;

    /* Snap to nominal only on very first frame; across factor 1.0 stay phase-continuous via NCC. */
    if (v->fresh)
        return nom;

    /* Template energy (decimated by 4). */
    for (k = 0; k < H; k += 4) {
        const float t = ring[(nat + k) & mask];
        eT += t * t;
    }
    if (eT < 1.0e-10f)
        return nom;

    hiD = maxStart - nom;
    if (hiD > (long long)W)
        hiD = (long long)W;
    /* Keep full 2*W search span (~33 ms -> B0 30.9 Hz) within causal bounds. */
    loD = hiD - 2LL * (long long)W;
    if (nom + loD < minValid)
        loD = minValid - nom;
    if (loD > hiD)
        return nom;

    /* Stage 1: Coarse search (delta step 4, correlation step 4).
     * WP-88c: Template und Kandidaten werden einmal entlang des Rings
     * linearisiert; die Korrelation laeuft dann als zusammenhaengendes
     * SIMD-Dot. prefE (double) liefert die Kandidatenenergie driftfrei. */
    {
        long long dStart = (loD / 4) * 4;
        if (dStart < loD)
            dStart += 4;
        if (dStart <= hiD) {
            const int nT = (H + 3) / 4;
            const int nCand = (int)((hiD - dStart) / 4LL) + 1;

            if (nT > 0 && nT <= 512 && nCand > 0 && nCand + nT - 1 <= 2560) {
                float tpl[512];
                float cand[2560];
                double prefE[2561];
                const int nTotal = nCand + nT - 1;
                int m;

                for (m = 0; m < nT; ++m)
                    tpl[m] = ring[(nat + (long long)m * 4LL) & mask];
                prefE[0] = 0.0;
                for (m = 0; m < nTotal; ++m) {
                    const float cv = ring[(nom + dStart + (long long)m * 4LL)
                                          & mask];

                    cand[m] = cv;
                    prefE[m + 1] = prefE[m] + (double)cv * (double)cv;
                }
                for (m = 0; m < nCand; ++m) {
                    const long long d = dStart + (long long)m * 4LL;
                    const float dot = pl_simd_dot_f32(tpl, &cand[m], nT);
                    const float eC = (float)(prefE[m + nT] - prefE[m]);
                    const float dn = (float)d * invW;
                    const float score = dot / sqrtf(eT * eC + 1.0e-12f)
                                      - 0.01f * (dn * dn);

                    if (score > bestScore) {
                        bestScore = score;
                        bestCoarseD = d;
                    }
                }
            } else {
                for (d = dStart; d <= hiD; d += 4) {
                    const long long cStart = nom + d;
                    float dot = 0.0f, eC = 0.0f;
                    float dn, score;
                    for (k = 0; k < H; k += 4) {
                        const float tv = ring[(nat + k) & mask];
                        const float cv = ring[(cStart + k) & mask];
                        dot += tv * cv;
                        eC  += cv * cv;
                    }
                    dn = (float)d * invW;
                    score = dot / sqrtf(eT * eC + 1.0e-12f)
                          - 0.01f * (dn * dn);
                    if (score > bestScore) {
                        bestScore = score;
                        bestCoarseD = d;
                    }
                }
            }
        }
    }

    /* Stage 2: Fine search around bestCoarseD (step 1, full resolution). */
    {
        long long fLo = bestCoarseD - 4;
        long long fHi = bestCoarseD + 4;
        if (fLo < loD) fLo = loD;
        if (fHi > hiD) fHi = hiD;

        /* Recompute exact template energy at step 2 for Stage 2. */
        eT = 0.0f;
        for (k = 0; k < H; k += 2) {
            const float t = ring[(nat + k) & mask];
            eT += t * t;
        }
        bestScore = -1.0e30f;
        bestD = bestCoarseD;
        for (d = fLo; d <= fHi; ++d) {
            const long long cStart = nom + d;
            float dot = 0.0f, eC = 0.0f;
            float dn, score;
            for (k = 0; k < H; k += 2) {
                const float tv = ring[(nat + k) & mask];
                const float cv = ring[(cStart + k) & mask];
                dot += tv * cv;
                eC  += cv * cv;
            }
            dn = (float)d * invW;
            score = dot / sqrtf(eT * eC + 1.0e-12f) - 0.01f * (dn * dn);
            if (score > bestScore) {
                bestScore = score;
                bestD = d;
            }
        }
    }

    return nom + bestD;
}

static void wsola_produce_frame(PL_WsolaVoice* v, int useRef)
{
    const int inMask = v->inMask;
    const int tsmMask = v->tsmMask;
    const int Hnom = v->hopLen;
    const int Lnom = v->winLen;
    int hCur = Hnom;
    int lCur = Lnom;
    int hTpl;
    double targetAna;
    long long nom, bestStart;
    long long clearStart, clearEnd, p;
    int ch, k;

    /* WP-115: Adaptive synthesis hop & grain length for deep down-pitch
     * (factor < 0.40, > 15.9 st down, e.g. Gospel SATB Bass/Baritone at
     * 0.20..0.36). Keeps all >= -15 st paths 100 % bit-identical to main,
     * and ramps smoothly over [0.40 -> 0.28] to H_s = Hnom * factor so
     * the output grain hop stays ~10-12.5 ms instead of stretching to 50 ms. */
    if (v->factorCur < 0.40) {
        int hMin = (int)(0.0025 * v->sampleRate + 0.5); /* 2.5 ms -> L_min = 5 ms */
        double t = (0.40 - v->factorCur) / (0.40 - 0.28);
        double hTarget;
        if (t > 1.0) t = 1.0;
        if (hMin < 32) hMin = 32;
        if (hMin > Hnom) hMin = Hnom;
        hTarget = (double)Hnom * (1.0 - t + t * v->factorCur);
        hCur = (int)lround(hTarget);
        hCur = wsola_clamp_int(hCur, hMin, Hnom);
        lCur = 2 * hCur;
        if (lCur > Lnom) lCur = Lnom;
    }
    hTpl = (hCur < v->lastHopLen) ? hCur : v->lastHopLen;
    if (hTpl < 32) hTpl = 32;

    /* Center-aligned analysis target: grain center stays aligned with
     * nominalLatency across all hCur (strictly causal because
     * Hnom - hCur + lCur = Hnom + hCur <= Lnom). */
    targetAna = (double)(v->inWritePos - 1 - (long long)v->nominalLatency
                         + (long long)(Hnom - hCur))
              + ((double)v->tsmWritePos - v->tsmReadPos) / v->factorCur;
    nom = llround(targetAna);
    bestStart = wsola_find_best_start(v, nom, useRef, hTpl, lCur);

    if (v->tsmWritePos == 0)
        v->firstFullTsmPos = (long long)hCur;

    clearStart = v->tsmClearPos;
    clearEnd = v->tsmWritePos + (long long)lCur;
    if (clearEnd < clearStart)
        clearEnd = clearStart;
    for (p = clearStart; p < clearEnd; ++p) {
        const int pos = (int)(p & (long long)tsmMask);
        if (v->tsmWsum != NULL)
            v->tsmWsum[pos] = 0.0f;
        for (ch = 0; ch < v->nChannels; ++ch) {
            if (v->tsmRing[ch] != NULL)
                v->tsmRing[ch][pos] = 0.0f;
        }
    }
    v->tsmClearPos = clearEnd;

    for (ch = 0; ch < v->nChannels; ++ch) {
        const float* inR = v->inRing[ch];
        float* tsmR = v->tsmRing[ch];
        const int adaptiveWin = (lCur != Lnom);
        double twoCos = 0.0, cPrev = 0.0, cCur = 1.0;
        if (adaptiveWin) {
            /* Audit D6: Hann-Fenster per Kosinus-Rekurrenz statt cos() je
             * Sample (2,880 Samples x Kanaele). Double-Drift < 1e-11. */
            const double dphi = 2.0 * PL_WSOLA_PI / (double)lCur;
            twoCos = 2.0 * cos(dphi);
            cPrev  = cos(dphi);
            cCur   = 1.0;
        }
        for (k = 0; k < lCur; ++k) {
            const float w = adaptiveWin
                ? (float)(0.5 * (1.0 - cCur))
                : v->win[k];
            const int pos = (int)((v->tsmWritePos + (long long)k)
                                  & (long long)tsmMask);
            tsmR[pos] += w * inR[(bestStart + k) & inMask];
            if (ch == 0 && v->tsmWsum != NULL)
                v->tsmWsum[pos] += w;
            if (adaptiveWin) {
                const double cNext = twoCos * cCur - cPrev;
                cPrev = cCur;
                cCur  = cNext;
            }
        }
    }

    v->prevGrainStart = bestStart;
    v->lastHopLen = hCur;
    v->tsmWritePos += (long long)hCur;
}

void pl_wsola_voice_process_with_ref(PL_WsolaVoice* v,
                                     const float* const* in,
                                     const float* refMono,
                                     float* const* out,
                                     int nChannels, int nSamples)
{
    int ch, s;
    int nCh;
    const int useRef = (refMono != NULL && v != NULL && v->refRing != NULL) ? 1 : 0;

    if (v == NULL || !v->prepared || out == NULL || nSamples <= 0)
        return;
    nCh = (nChannels < v->nChannels) ? nChannels : v->nChannels;
    if (nCh < 1)
        nCh = 1;

    {
        /* Audit D6 (Decision B): log2 nur einmal pro Block; exp2 nur einmal
         * pro 16-Sample-Subblock, dazwischen multiplikatives Nachfuehren.
         * Bei stehendem Ziel bleibt der exakte Snap (bit-identisch). */
        const int gliding = (!(v->fresh && v->factorFreshSnap)
                             && v->glideMs > 0.0
                             && fabs(v->factorCur - v->factorTarget)
                                >= 1.0e-12);
        double logCur = 0.0, logTgt = 0.0;
        int subRem = 0;
        double stepRatio = 1.0, subEndFactor = v->factorCur;
        if (!gliding) {
            v->factorCur = v->factorTarget;
        } else {
            logCur = log2(v->factorCur);
            logTgt = log2(v->factorTarget);
        }

    for (s = 0; s < nSamples; ++s) {
        double aaMix, effFactor;
        long long idx;
        double fr;

        /* 1. Per-sample factor smoothing (log2 space, matching PSOLA).
         * WP-88c: bei stehendem Ziel entfaellt log2/exp2 komplett. */
        if (gliding) {
            if (subRem == 0) {
                const int chunk = (nSamples - s < 16) ? (nSamples - s) : 16;
                int j;
                for (j = 0; j < chunk; ++j)
                    logCur += (logTgt - logCur) * v->factorCoef;
                subEndFactor = (fabs(logTgt - logCur) < 1.0e-11)
                    ? v->factorTarget : exp2(logCur);
                {
                    const double ratio = subEndFactor / v->factorCur;
                    if (chunk == 16)
                        stepRatio = sqrt(sqrt(sqrt(sqrt(ratio))));
                    else
                        stepRatio = (chunk > 1)
                            ? pow(ratio, 1.0 / (double)chunk) : ratio;
                }
                subRem = chunk;
            }
            v->factorCur = (subRem == 1) ? subEndFactor
                                         : (v->factorCur * stepRatio);
            subRem--;
        }

        /* 2. Anti-aliasing filter update (only when factor > 1.02). */
        effFactor = (v->factorCur > 1.02) ? v->factorCur : 1.0;
        if (v->aaLastFactor <= 0.0 || fabs(effFactor - v->aaLastFactor) > 0.005)
            wsola_update_aa_filter(v, effFactor);

        if (v->factorCur <= 1.02)
            aaMix = 0.0;
        else if (v->factorCur >= 1.08)
            aaMix = 1.0;
        else
            aaMix = (v->factorCur - 1.02) / 0.06;

        /* 3. Push one sample per channel into inRing (blended with AA filter). */
        {
            const int wIdx = (int)(v->inWritePos & (long long)v->inMask);
            if (useRef)
                v->refRing[wIdx] = wsola_sanitize(refMono[s]);
            for (ch = 0; ch < v->nChannels; ++ch) {
                const float* src = (in != NULL)
                    ? ((ch < nCh && in[ch] != NULL) ? in[ch] : in[0])
                    : NULL;
                const float raw = (src != NULL) ? src[s] : 0.0f;
                const float clean = wsola_sanitize(raw);
                double yf = (double)clean;
                int st;
                for (st = 0; st < 2; ++st) {
                    const double xs = yf;
                    const double ys = v->aaB0[st] * xs + v->aaZ1[ch][st];
                    v->aaZ1[ch][st] = v->aaB1[st] * xs - v->aaA1[st] * ys
                                    + v->aaZ2[ch][st];
                    v->aaZ2[ch][st] = v->aaB2[st] * xs - v->aaA2[st] * ys;
                    if (fabs(v->aaZ1[ch][st]) < 1e-20) v->aaZ1[ch][st] = 0.0;
                    if (fabs(v->aaZ2[ch][st]) < 1e-20) v->aaZ2[ch][st] = 0.0;
                    yf = (aaMix > 0.0) ? ((1.0 - aaMix) * xs + aaMix * ys) : xs;
                }
                if (!isfinite(yf))
                    yf = 0.0;
                v->inRing[ch][wIdx] = (aaMix > 0.0) ? (float)yf : clean;
            }
            v->inWritePos++;
        }

        /* 4. Produce WSOLA frames until 4-point interpolation lookahead is met. */
        while ((double)v->tsmWritePos < v->tsmReadPos + 4.0) {
            wsola_produce_frame(v, useRef);
            v->fresh = 0;
        }
        v->fresh = 0;

        /* 5. 4-point Cubic Hermite (Catmull-Rom) resampling + 5-ms fade-in. */
        v->fadeGain += v->fadeInc;
        if (v->fadeGain > 1.0)
            v->fadeGain = 1.0;

        idx = (long long)floor(v->tsmReadPos);
        fr  = v->tsmReadPos - (double)idx;

        for (ch = 0; ch < nChannels; ++ch) {
            const int srcCh = (ch < v->nChannels) ? ch : 0;
            const float* tsmR = v->tsmRing[srcCh];
            const float* wsum = v->tsmWsum;
            const int mask = v->tsmMask;
            const long long p0 = idx - 1;
            const long long p1 = idx;
            const long long p2 = idx + 1;
            const long long p3 = idx + 2;
            const float w0 = (wsum != NULL) ? wsum[p0 & mask] : 1.0f;
            const float w1 = (wsum != NULL) ? wsum[p1 & mask] : 1.0f;
            const float w2 = (wsum != NULL) ? wsum[p2 & mask] : 1.0f;
            const float w3 = (wsum != NULL) ? wsum[p3 & mask] : 1.0f;
            const double y0 = (p0 >= v->firstFullTsmPos && w0 > 1.0e-3f
                               && fabsf(w0 - 1.0f) > 1.0e-6f)
                ? ((double)tsmR[p0 & mask] / (double)w0)
                : (double)tsmR[p0 & mask];
            const double y1 = (p1 >= v->firstFullTsmPos && w1 > 1.0e-3f
                               && fabsf(w1 - 1.0f) > 1.0e-6f)
                ? ((double)tsmR[p1 & mask] / (double)w1)
                : (double)tsmR[p1 & mask];
            const double y2 = (p2 >= v->firstFullTsmPos && w2 > 1.0e-3f
                               && fabsf(w2 - 1.0f) > 1.0e-6f)
                ? ((double)tsmR[p2 & mask] / (double)w2)
                : (double)tsmR[p2 & mask];
            const double y3 = (p3 >= v->firstFullTsmPos && w3 > 1.0e-3f
                               && fabsf(w3 - 1.0f) > 1.0e-6f)
                ? ((double)tsmR[p3 & mask] / (double)w3)
                : (double)tsmR[p3 & mask];
            const double a0 = -0.5 * y0 + 1.5 * y1 - 1.5 * y2 + 0.5 * y3;
            const double a1 =        y0 - 2.5 * y1 + 2.0 * y2 - 0.5 * y3;
            const double a2 = -0.5 * y0 + 0.5 * y2;
            const double a3 =        y1;
            const double val = (((a0 * fr + a1) * fr + a2) * fr + a3) * v->fadeGain;
            if (out[ch] != NULL)
                out[ch][s] = wsola_sanitize((float)val);
        }

        v->tsmReadPos += v->factorCur;
    }
    }
}

void pl_wsola_voice_process(PL_WsolaVoice* v,
                            const float* const* in, float* const* out,
                            int nChannels, int nSamples)
{
    pl_wsola_voice_process_with_ref(v, in, NULL, out, nChannels, nSamples);
}
