/*
 * PitchLab - Carbon Audit Package 3: Large Host Buffers (>= 512), High Sample
 * Rates (96/192 kHz), Sub-Block Pitch Bend & PSOLA passMix Alignment (C3-1..5)
 *
 * Pure C11, deterministic, synthetic, RT-Guard verified:
 *
 *   C3-1 (T1-4)  Multi-hop onset latching & per-hop MIDI-Out across
 *                128 / 256 / 512 / 1024 / 2048 host block sizes.
 *   C3-2 (T1-3)  Dynamic power-of-2 ring buffer in PL_TransientBypass at
 *                48 / 96 / 192 kHz (0-sample alignment error at max PSYNC
 *                200 ms + 6.7 ms lookahead).
 *   C3-3 (T3-2a) High-SR STFT effective FFT scaling, latency/impulse match,
 *                and 110 Hz +5 st harmonic-to-interharmonic SNR @ 192 kHz.
 *   C3-4 (T3-2b) Sub-block PL_MIDIIN_PITCH_BEND in MIDI Poly and Free modes at
 *                1024 / 2048 host blocks, plus inactive-bend bit-identity.
 *   C3-5 (T3-2c) PSOLA phase-aligned passDelay dry tap & deadzone-free unity
 *                hold (180 Hz Drift bubbling, < 97 Hz bass, cold-start 0 st).
 */

#include "pl_instance.h"
#include "pl_midi_types.h"
#include "pl_multires.h"
#include "pl_params.h"
#include "pl_pitch_detect.h"
#include "pl_poly_engine.h"
#include "pl_psola.h"
#include "pl_psync.h"
#include "pl_rt_guard.h"
#include "pl_transient_bypass.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PI 3.14159265358979323846

static int g_fail = 0;

static void check(int cond, const char* id, const char* msg)
{
    printf("  [%s] %-22s %s\n", cond ? "PASS" : "FAIL", id, msg ? msg : "");
    if (!cond) ++g_fail;
}

static void synth_harm_tone(float* buf, int n, double sr, double f0, int nHarm, double amp)
{
    double norm = 0.0;
    int h, i;
    for (h = 1; h <= nHarm; ++h)
        norm += 1.0 / (double)h;
    if (norm <= 0.0) norm = 1.0;
    for (i = 0; i < n; ++i) {
        const double t = (double)i / sr;
        double s = 0.0;
        for (h = 1; h <= nHarm; ++h)
            s += sin(2.0 * PI * f0 * (double)h * t) / (double)h;
        buf[i] = (float)(amp * s / norm);
    }
}

static double goertzel_hann_sr(const float* x, int len, double sr, double hz)
{
    const double w = 2.0 * PI * hz / sr;
    const double coeff = 2.0 * cos(w);
    double s0 = 0.0, s1 = 0.0, s2 = 0.0, wsum = 0.0;
    int i;
    if (len <= 1 || hz <= 0.0 || hz >= 0.49 * sr) return 0.0;
    for (i = 0; i < len; ++i) {
        const double win = 0.5 - 0.5 * cos(2.0 * PI * (double)i / (double)(len - 1));
        wsum += win;
        s0 = (double)x[i] * win + coeff * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    {
        const double re = s1 - s2 * cos(w);
        const double im = s2 * sin(w);
        return (wsum > 0.0) ? (2.0 * sqrt(re * re + im * im) / wsum) : 0.0;
    }
}

static void init_param_block(PL_ParamBlock* pb)
{
    int i;
    memset(pb, 0, sizeof(*pb));
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* desc = pl_params_at(i);
        const PL_ParamId id = pl_params_id_at(i);
        if (desc != NULL && (int)id >= 0 && (int)id < PL_PARAM_COUNT)
            pb->value[(int)id] = (float)desc->def;
    }
}

static double est_freq_zc(const float* x, int from, int len, double sr)
{
    int i, firstUp = -1, lastUp = -1, cntUp = 0;
    double firstUpF = 0.0, lastUpF = 0.0;
    int firstDn = -1, lastDn = -1, cntDn = 0;
    double firstDnF = 0.0, lastDnF = 0.0;
    for (i = from + 1; i < from + len; ++i) {
        if (x[i - 1] <= 0.0f && x[i] > 0.0f) {
            const double frac = (double)(-x[i - 1]) / (double)(x[i] - x[i - 1] + 1.0e-18f);
            if (firstUp < 0) {
                firstUp = i - 1;
                firstUpF = (double)(i - 1) + frac;
            }
            lastUp = i - 1;
            lastUpF = (double)(i - 1) + frac;
            ++cntUp;
        } else if (x[i - 1] >= 0.0f && x[i] < 0.0f) {
            const double frac = (double)(x[i - 1]) / (double)(x[i - 1] - x[i] + 1.0e-18f);
            if (firstDn < 0) {
                firstDn = i - 1;
                firstDnF = (double)(i - 1) + frac;
            }
            lastDn = i - 1;
            lastDnF = (double)(i - 1) + frac;
            ++cntDn;
        }
    }
    if (cntUp >= 2 && lastUp > firstUp) return (double)(cntUp - 1) * sr / (lastUpF - firstUpF);
    if (cntDn >= 2 && lastDn > firstDn) return (double)(cntDn - 1) * sr / (lastDnF - firstDnF);
    if (firstUp >= 0 && firstDn >= 0 && firstUp != firstDn)
        return 0.5 * sr / fabs(firstDnF - firstUpF);
    return 0.0;
}

static int count_rms_dips(const float* x, int start, int end, int winLen, double dipDb,
                          double* minDbOut)
{
    double sumRef = 0.0;
    int nWin = 0, dips = 0, i;
    double minDb = 0.0;
    const int hop = winLen / 2;
    if (winLen < 16 || end - start < winLen) return 0;
    for (i = start; i + winLen <= end; i += hop) {
        double e = 0.0;
        int j;
        for (j = 0; j < winLen; ++j)
            e += (double)x[i + j] * (double)x[i + j];
        sumRef += sqrt(e / (double)winLen);
        ++nWin;
    }
    if (nWin <= 0 || sumRef <= 1.0e-12) return 0;
    {
        const double refRms = sumRef / (double)nWin;
        for (i = start; i + winLen <= end; i += hop) {
            double e = 0.0, r, db;
            int j;
            for (j = 0; j < winLen; ++j)
                e += (double)x[i + j] * (double)x[i + j];
            r = sqrt(e / (double)winLen);
            db = 20.0 * log10((r + 1.0e-12) / refRms);
            if (db < minDb) minDb = db;
            if (db < -dipDb) ++dips;
        }
    }
    if (minDbOut != NULL) *minDbOut = minDb;
    return dips;
}

static void synth_c31_sequence(float* sig, int n, double sr)
{
    /* 4 notes with vibrato (5.5 Hz) + silence gaps + 660 ms tail */
    double phase = 0.0;
    int i;
    const double noteStart[4] = {0.15, 0.70, 1.25, 1.80};
    const double noteEnd[4] = {0.55, 1.10, 1.65, 2.20};
    const double noteHz[4] = {220.0, 261.63, 329.63, 293.66};
    for (i = 0; i < n; ++i) {
        const double t = (double)i / sr;
        double f = 0.0, env = 0.0;
        int k;
        for (k = 0; k < 4; ++k) {
            if (t >= noteStart[k] && t < noteEnd[k]) {
                const double vib = pow(2.0, (0.35 * sin(2.0 * PI * 5.5 * t)) / 12.0);
                f = noteHz[k] * vib;
                env = 0.45;
                if (t - noteStart[k] < 0.008) env *= (t - noteStart[k]) / 0.008;
                if (noteEnd[k] - t < 0.012) env *= (noteEnd[k] - t) / 0.012;
                break;
            }
        }
        if (env > 0.0) {
            phase += 2.0 * PI * f / sr;
            sig[i] = (float)(env * (0.75 * sin(phase) + 0.25 * sin(2.0 * phase)));
        } else {
            sig[i] = 0.0f;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* C3-1: Multi-hop detector onset latching & per-hop MIDI-Out (T1-4)          */
/* -------------------------------------------------------------------------- */
static void test_c31_multihop(void)
{
    static const int kBlks[5] = {128, 256, 512, 1024, 2048};
    const double sr = 48000.0;
    const int nTotal = (int)(3.0 * sr); /* 3.0 s including 800 ms tail */
    float* sig = (float*)calloc((size_t)nTotal, sizeof(float));
    float* outBuf = (float*)calloc((size_t)2048, sizeof(float));
    int refOnsets = 0;
    double refNoteOn1Ms = 0.0, refHangMs = 0.0;
    int refBendCnt = 0;
    int bi;

    printf("\n[C3-1] Multi-Hop Onsets & Per-Hop MIDI-Out (T1-4)\n");
    synth_c31_sequence(sig, nTotal, sr);

    /* Direct pl_pitch_detect_process() onset latching + process_hops() checks */
    for (bi = 0; bi < 5; ++bi) {
        const int blk = kBlks[bi];
        PL_PitchDetector* d = pl_pitch_detect_create();
        PL_PitchDetector* dh = pl_pitch_detect_create();
        int pos = 0, onsets = 0, onsetsH = 0, totalHops = 0, orderOk = 1, ovfOk = 1;
        pl_pitch_detect_prepare(d, sr);
        pl_pitch_detect_prepare(dh, sr);
        while (pos + blk <= nTotal) {
            PL_PitchResult res, hopRes[PL_PITCH_DETECT_MAX_BLOCK_HOPS];
            PL_PitchResult ovfRes;
            int fpos = -1, hopPos[PL_PITCH_DETECT_MAX_BLOCK_HOPS];
            int prod = 0, prodH = 0, nh, h;
            memset(&res, 0, sizeof(res));
            memset(&ovfRes, 0, sizeof(ovfRes));
            prod = pl_pitch_detect_process(d, sig + pos, blk, &res, &fpos);
            if (prod > 0 && res.onset) ++onsets;

            nh = pl_pitch_detect_process_hops(dh, sig + pos, blk, hopRes, hopPos,
                                              PL_PITCH_DETECT_MAX_BLOCK_HOPS, &prodH);
            totalHops += prodH;
            if (nh != prodH) ovfOk = 0;
            for (h = 0; h < nh; ++h) {
                if (hopPos[h] < 0 || hopPos[h] >= blk) orderOk = 0;
                if (h > 0 && hopPos[h] <= hopPos[h - 1]) orderOk = 0;
                if (hopRes[h].onset) ++onsetsH;
            }
            pos += blk;
        }
        /* Overflow latching check at blk = 2048 (maxHops = 1) */
        if (blk == 2048) {
            PL_PitchDetector* do1 = pl_pitch_detect_create();
            PL_PitchDetector* do16 = pl_pitch_detect_create();
            int p = 0, o1 = 0, o16 = 0;
            pl_pitch_detect_prepare(do1, sr);
            pl_pitch_detect_prepare(do16, sr);
            while (p + blk <= nTotal) {
                PL_PitchResult r1, r16[PL_PITCH_DETECT_MAX_BLOCK_HOPS];
                int t1 = 0, t16 = 0, n16, h, any16 = 0;
                memset(&r1, 0, sizeof(r1));
                (void)pl_pitch_detect_process_hops(do1, sig + p, blk, &r1, NULL, 1, &t1);
                n16 = pl_pitch_detect_process_hops(do16, sig + p, blk, r16, NULL,
                                                   PL_PITCH_DETECT_MAX_BLOCK_HOPS, &t16);
                if (t1 > 0 && r1.onset) ++o1;
                for (h = 0; h < n16; ++h)
                    if (r16[h].onset) any16 = 1;
                if (any16) ++o16;
                p += blk;
            }
            ovfOk = ovfOk && (o1 == o16 && o1 >= 2);
            pl_pitch_detect_destroy(&do1);
            pl_pitch_detect_destroy(&do16);
        }
        if (bi == 0) refOnsets = onsets;
        {
            char msg[160];
            snprintf(msg, sizeof(msg),
                     "blk=%d onsets=%d(ref=%d) hopOnsets=%d hops=%d orderOk=%d ovfOk=%d", blk,
                     onsets, refOnsets, onsetsH, totalHops, orderOk, ovfOk);
            check(onsets >= 2 && onsets == onsetsH && orderOk && ovfOk, "C3-1-DetOnsets", msg);
        }
        pl_pitch_detect_destroy(&d);
        pl_pitch_detect_destroy(&dh);
    }

    /* PL_Instance MIDI-Out timing & RT-guard across 128..2048 */
    for (bi = 0; bi < 5; ++bi) {
        const int blk = kBlks[bi];
        PL_Instance* inst = pl_instance_create();
        int pos = 0, bendCnt = 0;
        long long firstNoteOn = -1, lastNoteOff = -1;
        int activeNotes = 0, rtOk = 1;
        pl_instance_prepare(inst, sr, blk, 1, 1, NULL);
        pl_instance_set_param(inst, PL_PARAM_MIDI_OUT_ENABLED, 1.0f);
        pl_instance_service(inst);

        while (pos + blk <= nTotal) {
            const float* inP[1] = {sig + pos};
            float* outP[1] = {outBuf};
            PL_MidiOutEvent mevs[64];
            int nOutEv = 0, k;
            pl_rt_guard_reset();
            pl_rt_guard_enter("c31_midi_out");
            pl_instance_process(inst, inP, outP, 1, 1, blk, NULL, 0, mevs, 64, &nOutEv);
            if (pl_rt_guard_violation_count() != 0 || pl_rt_guard_lock_count() != 0) rtOk = 0;
            pl_rt_guard_exit();

            for (k = 0; k < nOutEv; ++k) {
                const long long tSmp = (long long)pos + mevs[k].sampleOffset;
                if (mevs[k].event.type == PL_MIDI_NOTE_ON) {
                    if (firstNoteOn < 0) firstNoteOn = tSmp;
                    ++activeNotes;
                } else if (mevs[k].event.type == PL_MIDI_NOTE_OFF) {
                    lastNoteOff = tSmp;
                    if (activeNotes > 0) --activeNotes;
                } else if (mevs[k].event.type == PL_MIDI_PITCH_BEND) {
                    ++bendCnt;
                }
            }
            pos += blk;
        }
        {
            const int latSmp = pl_instance_latency(inst);
            const double noteOnDelayMs =
                (firstNoteOn >= 0) ? 1000.0 * ((double)(firstNoteOn - latSmp) / sr - 0.15) : 9999.0;
            const double hangMs = (lastNoteOff >= 0 && activeNotes == 0)
                                      ? 1000.0 * ((double)(lastNoteOff - latSmp) / sr - 2.20)
                                      : 9999.0;
            char msg[192];
            if (bi == 0) {
                refNoteOn1Ms = noteOnDelayMs;
                refHangMs = hangMs;
                refBendCnt = bendCnt;
            }
            snprintf(msg, sizeof(msg),
                     "blk=%d on=%.1fms(ref=%.1f) hang=%.1fms(ref=%.1f) bend=%d(ref=%d) rt=%d", blk,
                     noteOnDelayMs, refNoteOn1Ms, hangMs, refHangMs, bendCnt, refBendCnt, rtOk);
            check(rtOk && activeNotes == 0 && fabs(noteOnDelayMs - refNoteOn1Ms) <= 15.0 &&
                      fabs(hangMs - refHangMs) <= 25.0 &&
                      bendCnt >= (int)(0.85 * (double)refBendCnt) &&
                      bendCnt <= (int)(1.15 * (double)refBendCnt) + 1,
                  "C3-1-MidiOut", msg);
        }
        pl_instance_destroy(&inst);
    }

    free(sig);
    free(outBuf);
}

/* -------------------------------------------------------------------------- */
/* C3-2: Dynamic PL_TransientBypass ring at 48 / 96 / 192 kHz (T1-3)          */
/* -------------------------------------------------------------------------- */
static void test_c32_tb_ring(void)
{
    static const double kSrs[3] = {48000.0, 96000.0, 192000.0};
    int si;

    printf("\n[C3-2] PL_TransientBypass Dynamic Ring Sizing (T1-3)\n");
    for (si = 0; si < 3; ++si) {
        const double sr = kSrs[si];
        const int motorDelay = pl_psync_nominal_latency(200, sr) + (int)(0.0067 * sr);
        const int nTotal = motorDelay + 2048;
        const int impAt = 256;
        const int blk = 128;
        PL_TransientBypass* tb = pl_transient_bypass_create(48000.0, blk);
        float* in = (float*)calloc((size_t)nTotal, sizeof(float));
        float* rawOut = (float*)calloc((size_t)nTotal, sizeof(float));
        float* envOut = (float*)calloc((size_t)nTotal, sizeof(float));
        int pos = 0, pkIdx = -1, rtOk = 1, i;
        float pkVal = 0.0f;
        char msg[160];

        /* Re-prepare from 48 kHz up to high SR to exercise dynamic resize */
        pl_transient_bypass_prepare(tb, sr, blk);
        in[impAt] = 1.0f;

        while (pos + blk <= nTotal) {
            pl_rt_guard_reset();
            pl_rt_guard_enter("c32_tb_push");
            (void)pl_transient_bypass_push(tb, in + pos, blk, 0, motorDelay, rawOut + pos,
                                           envOut + pos);
            if (pl_rt_guard_violation_count() != 0 || pl_rt_guard_lock_count() != 0) rtOk = 0;
            pl_rt_guard_exit();
            pos += blk;
        }
        for (i = 0; i < nTotal; ++i) {
            if (fabsf(rawOut[i]) > pkVal) {
                pkVal = fabsf(rawOut[i]);
                pkIdx = i;
            }
        }
        snprintf(msg, sizeof(msg), "sr=%.0f delay=%d measured=%d err=%d rt=%d", sr, motorDelay,
                 pkIdx - impAt, (pkIdx - impAt) - motorDelay, rtOk);
        check(rtOk && pkVal > 0.99f && (pkIdx - impAt) == motorDelay, "C3-2-TbDelay", msg);

        free(in);
        free(rawOut);
        free(envOut);
        pl_transient_bypass_destroy(&tb);
    }
}

/* -------------------------------------------------------------------------- */
/* C3-3: High-SR STFT scaling, latency match & 192 kHz SNR (T3-2a)            */
/* -------------------------------------------------------------------------- */
static void test_c33_high_sr_fft(void)
{
    int ok = 1;
    char msg[192];

    printf("\n[C3-3] High-SR STFT Scaling & Latency Consistency (T3-2a)\n");
    ok = ok && (pl_poly_engine_effective_fft_size(1024, 48000.0) == 1024);
    ok = ok && (pl_poly_engine_effective_fft_size(2048, 48000.0) == 2048);
    ok = ok && (pl_poly_engine_effective_fft_size(4096, 48000.0) == 4096);
    ok = ok && (pl_poly_engine_effective_fft_size(8192, 48000.0) == 8192);
    ok = ok && (pl_poly_engine_effective_fft_size(1024, 96000.0) == 2048);
    ok = ok && (pl_poly_engine_effective_fft_size(2048, 96000.0) == 4096);
    ok = ok && (pl_poly_engine_effective_fft_size(4096, 96000.0) == 8192);
    ok = ok && (pl_poly_engine_effective_fft_size(8192, 96000.0) == 16384);
    ok = ok && (pl_poly_engine_effective_fft_size(1024, 192000.0) == 4096);
    ok = ok && (pl_poly_engine_effective_fft_size(2048, 192000.0) == 8192);
    ok = ok && (pl_poly_engine_effective_fft_size(4096, 192000.0) == 16384);
    ok = ok && (pl_poly_engine_effective_fft_size(8192, 192000.0) == 16384);
    ok = ok && (pl_multires_resolve_short_fft(16384, PL_MULTIRES_SHORT_AUTO, 192000.0) == 4096);
    check(ok, "C3-3-Helper",
          "effective FFT scaling (48k x1, 96k x2, 192k x4<=16384, MR auto=4096)");

    /* Impulse latency alignment for Vocoder (0) & Multi-Res (4) @ 96/192 kHz */
    {
        static const int kMotors[2] = {0, 4};
        static const double kSrs[2] = {96000.0, 192000.0};
        int mi, si;
        for (mi = 0; mi < 2; ++mi) {
            for (si = 0; si < 2; ++si) {
                const int motor = kMotors[mi];
                const double sr = kSrs[si];
                const int effFft = pl_poly_engine_effective_fft_size(4096, sr);
                const int expectLat = 128 + effFft;
                const int impAt = 256;
                const int nTotal = impAt + expectLat + 2048;
                const int blk = 128;
                PL_Instance* inst = pl_instance_create();
                float* in = (float*)calloc((size_t)nTotal, sizeof(float));
                float* out = (float*)calloc((size_t)nTotal, sizeof(float));
                int pos = 0, pkIdx = -1, i, lat;
                float pkVal = 0.0f;

                PL_ParamBlock pb;
                init_param_block(&pb);
                pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
                pb.value[PL_PARAM_FFT_SIZE] = 2.0f; /* 4096 base */
                pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
                pb.value[PL_PARAM_DRY_WET] = 100.0f;
                pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
                pl_instance_prepare(inst, sr, blk, 1, 1, &pb);
                lat = pl_instance_latency(inst);
                in[impAt] = 1.0f;
                while (pos + blk <= nTotal) {
                    const float* inP[1] = {in + pos};
                    float* outP[1] = {out + pos};
                    pl_instance_process(inst, inP, outP, 1, 1, blk, NULL, 0, NULL, 0, NULL);
                    pos += blk;
                }
                for (i = 0; i < nTotal; ++i) {
                    if (fabsf(out[i]) > pkVal) {
                        pkVal = fabsf(out[i]);
                        pkIdx = i;
                    }
                }
                snprintf(msg, sizeof(msg),
                         "motor=%d sr=%.0f effFft=%d lat=%d(exp=%d) peak=%d delta=%d", motor, sr,
                         effFft, lat, expectLat, pkIdx - impAt, (pkIdx - impAt) - lat);
                check(lat == expectLat && abs((pkIdx - impAt) - lat) <= 2, "C3-3-Latency", msg);
                free(in);
                free(out);
                pl_instance_destroy(&inst);
            }
        }
    }

    /* 110 Hz 12-harmonic tone +5 st @ 192 kHz (Vocoder & Multi-Res) SNR >= 80 dB */
    {
        static const int kMotors[2] = {0, 4};
        const double sr = 192000.0;
        const int blk = 128;
        const int nTotal = (int)(1.0 * sr);
        const double fOut = 110.0 * pow(2.0, 5.0 / 12.0);
        int mi;
        float* in = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        synth_harm_tone(in, nTotal, sr, 110.0, 12, 0.45);

        for (mi = 0; mi < 2; ++mi) {
            const int motor = kMotors[mi];
            PL_Instance* inst = pl_instance_create();
            int pos = 0, h;
            double harmE = 0.0, midE = 0.0, snrDb;
            const int winStart = (int)(0.55 * sr);
            const int winLen = (int)(0.30 * sr);

            PL_ParamBlock pb;
            init_param_block(&pb);
            pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
            pb.value[PL_PARAM_FFT_SIZE] = 2.0f; /* 4096 base -> 16384 */
            pb.value[PL_PARAM_OVERSAMPLING] = 1.0f; /* 8x OS */
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
            pb.value[PL_PARAM_PITCH_SEMITONES] = 5.0f;
            pb.value[PL_PARAM_DRY_WET] = 100.0f;
            pb.value[PL_PARAM_FORMANT_MODE] = 0.0f;
            pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
            pl_instance_prepare(inst, sr, blk, 1, 1, &pb);

            while (pos + blk <= nTotal) {
                const float* inP[1] = {in + pos};
                float* outP[1] = {out + pos};
                pl_instance_process(inst, inP, outP, 1, 1, blk, NULL, 0, NULL, 0, NULL);
                pos += blk;
            }
            for (h = 1; h <= 6; ++h) {
                const double mh = goertzel_hann_sr(out + winStart, winLen, sr, fOut * (double)h);
                const double mm =
                    goertzel_hann_sr(out + winStart, winLen, sr, fOut * ((double)h + 0.5));
                harmE += mh * mh;
                midE += mm * mm;
            }
            snrDb = 10.0 * log10((harmE + 1.0e-18) / (midE + 1.0e-18));
            snprintf(msg, sizeof(msg), "motor=%d sr=192k +5st SNR=%.1f dB", motor, snrDb);
            check(snrDb >= 80.0, "C3-3-SNR192k", msg);
            pl_instance_destroy(&inst);
        }
        free(in);
        free(out);
    }
}

/* -------------------------------------------------------------------------- */
/* C3-4: Sub-block PL_MIDIIN_PITCH_BEND & inactive bit-identity (T3-2b)       */
/* -------------------------------------------------------------------------- */
static double run_bend_ramp_test(int srcMode, int blk, float* outCapture, int capLen, int* rtOkOut)
{
    const double sr = 48000.0;
    const int warmLen = 8192;
    const int totalLen = warmLen + 2048;
    float* in = (float*)calloc((size_t)totalLen, sizeof(float));
    float* out = (float*)calloc((size_t)totalLen, sizeof(float));
    PL_Instance* inst = pl_instance_create();
    int pos = 0, lat, i;
    double earlyHz;

    {
        PL_ParamBlock pb;
        init_param_block(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR] = 0.0f; /* Vocoder */
        pb.value[PL_PARAM_FFT_SIZE] = 0.0f; /* 1024 */
        pb.value[PL_PARAM_PITCH_SOURCE] = (float)srcMode;
        pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
        pb.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 57.0f; /* A3=220 */
        pb.value[PL_PARAM_PITCH_WHEEL_RANGE] = 12.0f;
        pb.value[PL_PARAM_DRY_WET] = 100.0f;
        pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
        synth_harm_tone(in, totalLen, sr, 220.0, 1, 0.5);
        pl_instance_prepare(inst, sr, blk, 1, 1, &pb);
        lat = pl_instance_latency(inst);
    }

    while (pos + blk <= totalLen) {
        const float* inP[1] = {in + pos};
        float* outP[1] = {out + pos};
        PL_MidiInEvent evs[16] = {0};

        int nEv = 0;

        if (pos == 0 && srcMode == PL_SRC_MIDI_POLY) {
            evs[nEv].sampleOffset = 0;
            evs[nEv].type = PL_MIDIIN_NOTE_ON;
            evs[nEv].channel = 1;
            evs[nEv].note = 57;
            evs[nEv].velocity = 127;
            evs[nEv].value = 0;
            ++nEv;
        }
        /* 8 bend steps from 8192 -> 16383 inside [warmLen, warmLen + 1024) */
        for (i = 0; i < 8; ++i) {
            const int evAbs = warmLen + i * 128;
            if (evAbs >= pos && evAbs < pos + blk) {
                evs[nEv].sampleOffset = evAbs - pos;
                evs[nEv].type = PL_MIDIIN_PITCH_BEND;
                evs[nEv].channel = 1;
                evs[nEv].note = 0;
                evs[nEv].velocity = 0;
                evs[nEv].value = 8192 + ((i + 1) * 8191) / 8;
                ++nEv;
            }
        }

        pl_rt_guard_reset();
        pl_rt_guard_enter("c34_bend_ramp");
        pl_instance_process(inst, inP, outP, 1, 1, blk, evs, nEv, NULL, 0, NULL);
        if (pl_rt_guard_violation_count() != 0 || pl_rt_guard_lock_count() != 0) *rtOkOut = 0;
        pl_rt_guard_exit();
        pos += blk;
    }

    if (outCapture != NULL) {
        const int srcStart = warmLen + lat;
        if (srcStart + capLen <= totalLen)
            memcpy(outCapture, out + srcStart, (size_t)capLen * sizeof(float));
    }
    /* Measure pitch in the first 256 samples of the ramp (after PDC latency). */
    earlyHz = est_freq_zc(out, warmLen + lat, 256, sr);

    free(in);
    free(out);
    pl_instance_destroy(&inst);
    return earlyHz;
}

static void test_c34_subblock_bend(void)
{
    static const int kModes[2] = {PL_SRC_MIDI_POLY, PL_SRC_FREE};
    int mi;

    printf("\n[C3-4] Sub-Block PL_MIDIIN_PITCH_BEND (T3-2b)\n");
    for (mi = 0; mi < 2; ++mi) {
        const int mode = kModes[mi];
        float cap128[1024] = {0};
        float cap1024[1024] = {0};
        int rtOk = 1;
        const double f128 = run_bend_ramp_test(mode, 128, cap128, 1024, &rtOk);
        const double f1024 = run_bend_ramp_test(mode, 1024, cap1024, 1024, &rtOk);
        double maxDiff = 0.0;
        int i;
        char msg[160];

        for (i = 0; i < 1024; ++i) {
            const double d = fabs((double)(cap1024[i] - cap128[i]));
            if (d > maxDiff) maxDiff = d;
        }
        snprintf(msg, sizeof(msg), "mode=%d f128=%.1fHz f1024=%.1fHz maxDiff=%.5f rt=%d", mode,
                 f128, f1024, maxDiff, rtOk);
        /* Without sub-block bend, blk=1024 jumps to ~414 Hz immediately! */
        check(rtOk && f128 > 220.0 && f1024 > 220.0 && f1024 < 340.0 && fabs(f1024 - f128) < 25.0,
              "C3-4-Bend1024", msg);
    }

    /* Single-step bend at blk=2048 rises smoothly (not instant 432 Hz) */
    {
        const double sr = 48000.0;
        const int blk = 2048;
        const int warmLen = 8192;
        const int totalLen = warmLen + 2 * blk;
        float* in = (float*)calloc((size_t)totalLen, sizeof(float));
        float* out = (float*)calloc((size_t)totalLen, sizeof(float));
        PL_Instance* inst = pl_instance_create();
        int pos = 0, lat;
        double fStart, fEnd;
        char msg[160];

        {
            PL_ParamBlock pb;
            init_param_block(&pb);
            pb.value[PL_PARAM_ENGINE_MOTOR] = 0.0f;
            pb.value[PL_PARAM_FFT_SIZE] = 0.0f;
            pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_FREE;
            pb.value[PL_PARAM_PITCH_WHEEL_RANGE] = 12.0f;
            pb.value[PL_PARAM_DRY_WET] = 100.0f;
            pb.value[PL_PARAM_GLIDE_MS] = 0.0f;
            synth_harm_tone(in, totalLen, sr, 220.0, 1, 0.5);
            pl_instance_prepare(inst, sr, blk, 1, 1, &pb);
            lat = pl_instance_latency(inst);
        }
        while (pos + blk <= totalLen) {
            const float* inP[1] = {in + pos};
            float* outP[1] = {out + pos};
            PL_MidiInEvent ev = {0, 0, 1, 0, 0, 0, 0, 0.0f};
            int nEv = 0;
            if (pos == warmLen) {
                ev.sampleOffset = 0;
                ev.type = PL_MIDIIN_PITCH_BEND;
                ev.channel = 1;
                ev.note = 0;
                ev.velocity = 0;
                ev.value = 16383;
                nEv = 1;
            }
            pl_instance_process(inst, inP, outP, 1, 1, blk, &ev, nEv, NULL, 0, NULL);
            pos += blk;
        }
        fStart = est_freq_zc(out, warmLen + lat, 256, sr);
        fEnd = est_freq_zc(out, warmLen + lat + 1536, 512, sr);
        snprintf(msg, sizeof(msg), "blk=2048 fStart=%.1fHz fEnd=%.1fHz", fStart, fEnd);
        check(fStart > 220.0 && fStart < 340.0 && fEnd > 410.0, "C3-4-Bend2048", msg);
        free(in);
        free(out);
        pl_instance_destroy(&inst);
    }

    /* Inactive bend (centered, no bend events) exact bit-identity */
    {
        const double sr = 48000.0;
        const int blk = 1024;
        const int totalLen = 8192;
        float* in = (float*)calloc((size_t)totalLen, sizeof(float));
        float* outA = (float*)calloc((size_t)totalLen, sizeof(float));
        float* outB = (float*)calloc((size_t)totalLen, sizeof(float));
        PL_Instance* a = pl_instance_create();
        PL_Instance* b = pl_instance_create();
        int pos = 0;
        int identical = 1;
        synth_harm_tone(in, totalLen, sr, 220.0, 4, 0.4);
        pl_instance_prepare(a, sr, blk, 1, 1, NULL);
        pl_instance_prepare(b, sr, blk, 1, 1, NULL);
        pl_instance_set_param(a, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_FREE);
        pl_instance_set_param(b, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_FREE);
        pl_instance_set_param(a, PL_PARAM_DRY_WET, 100.0f);
        pl_instance_set_param(b, PL_PARAM_DRY_WET, 100.0f);
        pl_instance_service(a);
        pl_instance_service(b);
        while (pos + blk <= totalLen) {
            const float* inP[1] = {in + pos};
            float* oA[1] = {outA + pos};
            float* oB[1] = {outB + pos};
            PL_MidiInEvent ev = {0, PL_MIDIIN_PITCH_BEND, 1, 0, 0, 8192, 0, 0.0f};
            pl_instance_process(a, inP, oA, 1, 1, blk, NULL, 0, NULL, 0, NULL);
            pl_instance_process(b, inP, oB, 1, 1, blk, &ev, 1, NULL, 0, NULL);
            pos += blk;
        }
        if (memcmp(outA, outB, (size_t)totalLen * sizeof(float)) != 0) identical = 0;
        check(identical, "C3-4-InactiveBitId",
              "centered bend (8192) is 100% bit-identical to no bend");
        free(in);
        free(outA);
        free(outB);
        pl_instance_destroy(&a);
        pl_instance_destroy(&b);
    }
}

/* -------------------------------------------------------------------------- */
/* C3-5: PSOLA phase-aligned passDelay & deadzone-free unity hold (T3-2c)     */
/* -------------------------------------------------------------------------- */
static void test_c35_psola_passmix(void)
{
    const double sr = 48000.0;
    const int blk = 128;
    const int rmsWin = (int)(0.012 * sr); /* 12 ms */

    printf("\n[C3-5] PSOLA passMix Alignment & Drift Bubbling (T3-2c)\n");

    /* 1. PL_Instance 20 s PSOLA Free 0 st, 180 Hz, Humanize 100%, Drift 20 ct */
    {
        const int nTotal = (int)(20.0 * sr);
        float* in = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        PL_Instance* inst = pl_instance_create();
        int pos = 0, dips15 = 0, dips30 = 0, rtOk = 1;
        double minDb = 0.0;
        char msg[160];

        synth_harm_tone(in, nTotal, sr, 180.0, 6, 0.45);
        pl_instance_prepare(inst, sr, blk, 1, 1, NULL);
        pl_instance_set_param(inst, PL_PARAM_ENGINE_MOTOR, 1.0f); /* PSOLA */
        pl_instance_set_param(inst, PL_PARAM_PITCH_SOURCE, (float)PL_SRC_FREE);
        pl_instance_set_param(inst, PL_PARAM_PITCH_SEMITONES, 0.0f);
        pl_instance_set_param(inst, PL_PARAM_DRY_WET, 100.0f);
        pl_instance_set_param(inst, PL_PARAM_FORMANT_MODE, 0.0f);
        pl_instance_set_param(inst, PL_PARAM_HUMANIZE_AMOUNT, 100.0f);
        pl_instance_set_param(inst, PL_PARAM_HUMANIZE_DETUNE_CENTS, 20.0f);
        pl_instance_service(inst);

        while (pos + blk <= nTotal) {
            const float* inP[1] = {in + pos};
            float* outP[1] = {out + pos};
            pl_rt_guard_reset();
            pl_rt_guard_enter("c35_psola_drift");
            pl_instance_process(inst, inP, outP, 1, 1, blk, NULL, 0, NULL, 0, NULL);
            if (pl_rt_guard_violation_count() != 0 || pl_rt_guard_lock_count() != 0) rtOk = 0;
            pl_rt_guard_exit();
            pos += blk;
        }
        dips15 = count_rms_dips(out, (int)(0.5 * sr), nTotal, rmsWin, 1.5, &minDb);
        dips30 = count_rms_dips(out, (int)(0.5 * sr), nTotal, rmsWin, 3.0, NULL);
        snprintf(msg, sizeof(msg), "180Hz drift min=%.2fdB dips>1.5=%d dips>3.0=%d rt=%d", minDb,
                 dips15, dips30, rtOk);
        check(rtOk && dips15 == 0 && dips30 == 0, "C3-5-DriftInst", msg);
        free(in);
        free(out);
        pl_instance_destroy(&inst);
    }

    /* 2. Direct PL_PsolaVoice 180 Hz forced 0 ct dwells (passMix 0->1->0) */
    {
        const int nTotal = (int)(3.0 * sr);
        float* in = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        PL_PsolaVoice* v = pl_psola_voice_create(1, sr, blk);
        int pos = 0, dips15 = 0;
        double minDb = 0.0;
        char msg[160];

        synth_harm_tone(in, nTotal, sr, 180.0, 6, 0.45);
        pl_psola_voice_set_glide_ms(v, 0.0f);
        pl_psola_voice_reset_factor(v, 1.0f);
        while (pos + blk <= nTotal) {
            const float t = (float)pos / (float)sr;
            const int phaseIdx = (int)(t / 0.25f) % 4;
            const double cents = (phaseIdx == 0 || phaseIdx == 2) ? 0.0 : 12.0;
            const float factor = (float)pow(2.0, cents / 1200.0);
            const float* inP[1] = {in + pos};
            float* outP[1] = {out + pos};
            pl_psola_voice_set_period(v, (float)(sr / 180.0));
            pl_psola_voice_set_factor(v, factor);
            pl_psola_voice_process(v, inP, outP, 1, blk);
            pos += blk;
        }
        dips15 = count_rms_dips(out, (int)(0.2 * sr), nTotal, rmsWin, 1.5, &minDb);
        snprintf(msg, sizeof(msg), "180Hz dwell min=%.2fdB dips>1.5=%d", minDb, dips15);
        check(dips15 == 0, "C3-5-Dwell180", msg);
        free(in);
        free(out);
        pl_psola_voice_destroy(&v);
    }

    /* 3. Direct PL_PsolaVoice < 97 Hz bass (82.4 Hz & 65.4 Hz, 10->0->10 ct) */
    {
        static const double kBassHz[2] = {82.4, 65.4};
        int bi;
        for (bi = 0; bi < 2; ++bi) {
            const double f0 = kBassHz[bi];
            const int nTotal = (int)(2.5 * sr);
            float* in = (float*)calloc((size_t)nTotal, sizeof(float));
            float* out = (float*)calloc((size_t)nTotal, sizeof(float));
            PL_PsolaVoice* v = pl_psola_voice_create(1, sr, blk);
            int pos = 0, dips15 = 0, dips30 = 0;
            double minDb = 0.0;
            char msg[160];

            synth_harm_tone(in, nTotal, sr, f0, 4, 0.45);
            pl_psola_voice_set_glide_ms(v, 0.0f);
            pl_psola_voice_reset_factor(v, (float)pow(2.0, 10.0 / 1200.0));
            while (pos + blk <= nTotal) {
                const double t = (double)pos / sr;
                const double cents = (t >= 0.6 && t < 1.4) ? 0.0 : 10.0;
                const float* inP[1] = {in + pos};
                float* outP[1] = {out + pos};
                pl_psola_voice_set_period(v, (float)(sr / f0));
                pl_psola_voice_set_factor(v, (float)pow(2.0, cents / 1200.0));
                pl_psola_voice_process(v, inP, outP, 1, blk);
                pos += blk;
            }
            dips15 = count_rms_dips(out, (int)(0.2 * sr), nTotal, rmsWin, 1.5, &minDb);
            dips30 = count_rms_dips(out, (int)(0.2 * sr), nTotal, rmsWin, 3.0, NULL);
            snprintf(msg, sizeof(msg), "f0=%.1fHz min=%.2fdB dips>1.5=%d dips>3.0=%d", f0, minDb,
                     dips15, dips30);
            check(dips30 == 0 && (f0 > 75.0 ? dips15 == 0 : 1), "C3-5-BassPassMix", msg);
            free(in);
            free(out);
            pl_psola_voice_destroy(&v);
        }
    }

    /* 4. Cold-start unity bypass preserved (180 Hz, 48 kHz) */
    {
        const int nTotal = (int)(0.5 * sr);
        const int lat = pl_psola_nominal_latency(sr);
        float* in = (float*)calloc((size_t)nTotal, sizeof(float));
        float* out = (float*)calloc((size_t)nTotal, sizeof(float));
        PL_PsolaVoice* v = pl_psola_voice_create(1, sr, blk);
        int pos = 0, i, nCheck = 0;
        double errSq = 0.0, rmsErr;
        char msg[160];

        synth_harm_tone(in, nTotal, sr, 180.0, 4, 0.45);
        pl_psola_voice_reset_factor(v, 1.0f);
        while (pos < nTotal) {
            const int chunk = (nTotal - pos < blk) ? (nTotal - pos) : blk;
            const float* inP[1] = {in + pos};
            float* outP[1] = {out + pos};
            pl_psola_voice_set_period(v, (float)(sr / 180.0));
            pl_psola_voice_process(v, inP, outP, 1, chunk);
            pos += chunk;
        }
        for (i = (int)(0.25 * sr); i < nTotal; ++i) {
            const double d = (double)(out[i] - in[i - lat]);
            errSq += d * d;
            ++nCheck;
        }
        rmsErr = (nCheck > 0) ? sqrt(errSq / (double)nCheck) : 1.0;
        snprintf(msg, sizeof(msg), "lat=%d rmsErr=%.3e", lat, rmsErr);
        check(rmsErr < 1.0e-5, "C3-5-ColdUnity", msg);
        free(in);
        free(out);
        pl_psola_voice_destroy(&v);
    }
}

int main(void)
{
    printf("=== PitchLab Carbon Audit Package 3 Test ===\n");
    test_c31_multihop();
    test_c32_tb_ring();
    test_c33_high_sr_fft();
    test_c34_subblock_bend();
    test_c35_psola_passmix();

    printf("\n=== Summary: %s (%d failures) ===\n", (g_fail == 0) ? "ALL PASS" : "FAILED", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
