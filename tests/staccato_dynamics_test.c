/*
 * PitchLab - Package S Regression Tests (S1..S4)
 *
 * 100 % synthetic, deterministic, headless, C11 only, RT-Guard verified.
 * Covers:
 *   S1 Staccato LPC Gain Stability (no -50 dBFS pause windup / no clipping / no tail bloom)
 *   S2 Immediate Staccato Chord Wall (no Cue-B hijack, no -7 dB AUTO_AGC fade-in dip)
 *   S3 Unvoiced Sibilant Bypass Unity Gain Across 1 vs 4 vs 8 Voices + Impulse Alignment
 *   S4 Real-Time Safety (PL_RT_GUARD violations == 0)
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_poly_engine.h"
#include "pl_transient_bypass.h"
#include "pl_wsola.h"
#include "pl_rt_guard.h"
#include "sparta_pitch_shift.h"

#define PS_SR   ( 48000 )
#define PS_BLK  ( 128 )
#define PS_PI   ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-16s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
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

static double rms_slice(const float* x, int a, int b)
{
    double s = 0.0;
    int i;
    if (b <= a)
        return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static double peak_slice(const float* x, int a, int b)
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

static void block_defaults(PL_ParamBlock* b)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        b->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    b->generation = 0;
}

/* Synthesize a voiced "Bah" harmonic vowel with exact target RMS. */
static void synth_vowel_rms(float* dst, int n, double sr, double f0,
                            double f1, double f2, double f3,
                            double targetRms, double breathAmp)
{
    int i, h;
    double sumSq = 0.0, rms, lp = 0.0;
    unsigned int seed = 0x9e3779b9u;
    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 18000.0; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt(pow(fh - f1, 2.0) + 1800.0);
        const double e2 = 0.7 / sqrt(pow(fh - f2, 2.0) + 2500.0);
        const double e3 = 0.35 / sqrt(pow(fh - f3, 2.0) + 4225.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.45);
        const double ph = 0.37 * (double)h * (double)h;
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * PS_PI * fh * (double)i / sr + ph));
    }
    if (breathAmp > 0.0) {
        for (i = 0; i < n; ++i) {
            seed = seed * 1664525u + 1013904223u;
            lp = 0.7 * lp + 0.3 * (((double)(seed >> 9) / 8388608.0) - 1.0);
            dst[i] += (float)(breathAmp * lp);
        }
    }
    for (i = 0; i < n; ++i)
        sumSq += (double)dst[i] * (double)dst[i];
    rms = sqrt(sumSq / (double)(n > 0 ? n : 1));
    if (rms > 1e-12) {
        const double g = targetRms / rms;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* Build 4-syllable staccato "Bah" pattern: 200ms voiced + 220ms -50 dBFS noise. */
static void build_staccato_bah(float* in, int totalN, double sr,
                               int* sylStarts, int* sylLens, int nSyl)
{
    const int sylLen = (int)(0.200 * sr);
    const int pauseLen = (int)(0.220 * sr);
    const int stride = sylLen + pauseLen;
    const int fadeIn = (int)(0.015 * sr);
    const int fadeOut = (int)(0.015 * sr);
    unsigned int seed = 0x12345678u;
    float* tmp = (float*)calloc((size_t)sylLen, sizeof(float));
    int i, s;

    /* Fill background with ~-52 dBFS (0.0025 RMS) deterministic room noise. */
    for (i = 0; i < totalN; ++i) {
        double n;
        seed = seed * 1664525u + 1013904223u;
        n = ((double)(seed >> 9) / 8388608.0) - 1.0;
        in[i] = (float)(0.0043 * n); /* uniform[-1,1] RMS = 1/sqrt(3) -> ~0.0025 RMS */
    }

    synth_vowel_rms(tmp, sylLen, sr, 150.0, 730.0, 1090.0, 2440.0, 0.16, 0.06);
    for (s = 0; s < nSyl; ++s) {
        int start = (int)(0.060 * sr) + s * stride;
        sylStarts[s] = start;
        sylLens[s] = sylLen;
        for (i = 0; i < sylLen && start + i < totalN; ++i) {
            double env = 1.0;
            if (i < fadeIn)
                env = 0.5 - 0.5 * cos(PS_PI * (double)i / (double)fadeIn);
            else if (i >= sylLen - fadeOut)
                env = 0.5 + 0.5 * cos(PS_PI * (double)(i - (sylLen - fadeOut)) / (double)fadeOut);
            in[start + i] += (float)(env * (double)tmp[i]);
        }
    }
    free(tmp);
}

/* ========================================================================= */
/* S1: Staccato LPC Gain Stability (No Pause Windup / No Clipping)           */
/* ========================================================================= */
static void test_s1_staccato_lpc_stability(void)
{
    const int nSyl = 4;
    const int totalN = (int)(2.0 * PS_SR);
    int sylStarts[4], sylLens[4];
    float* in = (float*)calloc((size_t)totalN, sizeof(float));
    float* out = (float*)calloc((size_t)totalN, sizeof(float));
    const int chord[4] = { 36, 48, 52, 55 }; /* C2, C3, E3, G3 */
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    const int fModes[2] = { SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
    const char* fNames[2] = { "PRESERVE", "PRESERVE_NN" };
    const int nFm = 2;
#else
    const int fModes[1] = { SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
    const char* fNames[1] = { "PRESERVE" };
    const int nFm = 1;
#endif
    const int mixModes[2] = { PL_MIX_AUTO_AGC, PL_MIX_SUM_1_OVER_N };
    const char* mNames[2] = { "AUTO_AGC", "1/N" };
    int fi, mi, pos, k;

    build_staccato_bah(in, totalN, (double)PS_SR, sylStarts, sylLens, nSyl);

    for (fi = 0; fi < nFm; ++fi) {
        for (mi = 0; mi < 2; ++mi) {
            PL_Instance* inst = pl_instance_create();
            PL_ParamBlock pb;
            int lat;
            double maxPk, sylRms[4], inSylRms[4], sylDb[4], maxTailRms = 0.0;
            double ratchetDb, maxOutOverInDb = -99.0;
            char id[48], msg[200];

            block_defaults(&pb);
            pb.value[PL_PARAM_ENGINE_MOTOR]    = 3.0f; /* WSOLA */
            pb.value[PL_PARAM_FORMANT_MODE]    = (float)fModes[fi];
            pb.value[PL_PARAM_FORMANT_MODEL]   = (fi == 1) ? 1.0f : 0.0f;
            pb.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
            pb.value[PL_PARAM_PITCH_REFERENCE] = 0.0f; /* Snap to Note */
            pb.value[PL_PARAM_VOICE_MIX]       = (float)mixModes[mi];
            pb.value[PL_PARAM_MAX_VOICES]      = 8.0f;
            pb.value[PL_PARAM_DRY_WET]         = 100.0f;
            pb.generation = 1;

            pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &pb);
            pl_instance_service(inst);
            lat = pl_instance_latency(inst);
            memset(out, 0, (size_t)totalN * sizeof(float));

            pl_rt_guard_enter("staccato_dynamics S1");
            for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
                PL_MidiInEvent evs[4] = {0};

                PL_MidiOutEvent oev[8];
                int nev = 0, noev = 0;
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                pl_instance_begin_block(inst, &pb);
                if (pos == 0) {
                    for (k = 0; k < 4; ++k) {
                        evs[nev].sampleOffset = 0;
                        evs[nev].type = PL_MIDIIN_NOTE_ON;
                        evs[nev].channel = 1;
                        evs[nev].note = chord[k];
                        evs[nev].velocity = 100;
                        evs[nev].value = 0;
                        nev++;
                    }
                }
                pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                    evs, nev, oev, 8, &noev);
            }
            pl_rt_guard_exit();

            maxPk = peak_slice(out, sylStarts[1] + lat, totalN);
            for (k = 0; k < nSyl; ++k) {
                int aIn = sylStarts[k] + (int)(0.040 * PS_SR);
                int bIn = sylStarts[k] + sylLens[k] - (int)(0.020 * PS_SR);
                int aOut = aIn + lat;
                int bOut = bIn + lat;
                int tA = sylStarts[k] + sylLens[k] + (int)(0.040 * PS_SR) + lat;
                int tB = tA + (int)(0.060 * PS_SR);
                double tailR;
                inSylRms[k] = rms_slice(in, aIn, bIn);
                sylRms[k]   = rms_slice(out, aOut, bOut);
                sylDb[k]    = 20.0 * log10((sylRms[k] + 1e-12) / (inSylRms[k] + 1e-12));
                if (k >= 1 && sylDb[k] > maxOutOverInDb)
                    maxOutOverInDb = sylDb[k];
                if (tB <= totalN) {
                    tailR = rms_slice(out, tA, tB);
                    if (tailR > maxTailRms)
                        maxTailRms = tailR;
                }
            }
            ratchetDb = fabs(20.0 * log10((sylRms[3] + 1e-12) / (sylRms[1] + 1e-12)));

            snprintf(id, sizeof(id), "S1-%s-%s", fNames[fi], mNames[mi]);
            snprintf(msg, sizeof(msg),
                     "pk=%.3f (<0.90) ratchet3v1=%.2fdB (<2.0) maxRatio=%+.2fdB (<=+3.0) tailRms=%.4f (<0.05)",
                     maxPk, ratchetDb, maxOutOverInDb, maxTailRms);
            check(all_finite(out, totalN) && maxPk < 0.90 && ratchetDb < 2.0
                  && maxOutOverInDb <= 3.0 && maxTailRms < 0.05,
                  id, msg);

            pl_instance_destroy(&inst);
        }
    }

    free(in);
    free(out);
}

/* ========================================================================= */
/* S2: Immediate Staccato Chord Wall (No Cue-B Hijack, No Fade-In Dip)       */
/* ========================================================================= */
static void test_s2_no_cue_b_hijack_and_no_dip(void)
{
    const int nSyl = 4;
    const int totalN = (int)(2.0 * PS_SR);
    int sylStarts[4], sylLens[4];
    float* in = (float*)calloc((size_t)totalN, sizeof(float));
    float* out = (float*)calloc((size_t)totalN, sizeof(float));
    const int chord[4] = { 36, 48, 52, 55 };
    int pos, k;

    build_staccato_bah(in, totalN, (double)PS_SR, sylStarts, sylLens, nSyl);

    /* S2a: Direct Cue-B guard on voiced staccato "Bah" (both detVoiced=1 and
     * realistic pause->voiced transition). */
    {
        PL_TransientBypass* tb = pl_transient_bypass_create((double)PS_SR, PS_BLK);
        int delay = pl_wsola_nominal_latency((double)PS_SR);
        int activeBlocks = 0;
        float maxEnv = 0.0f;
        float raw[PS_BLK], env[PS_BLK];
        char msg[160];

        for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
            double blkRms = rms_slice(in, pos, pos + PS_BLK);
            int detVoiced = (blkRms > 0.02) ? 1 : 0;
            int act = pl_transient_bypass_push(tb, in + pos, PS_BLK,
                                               detVoiced, delay, raw, env);
            if (act)
                activeBlocks++;
            for (k = 0; k < PS_BLK; ++k)
                if (env[k] > maxEnv)
                    maxEnv = env[k];
        }
        snprintf(msg, sizeof(msg),
                 "voiced staccato tbBlocks=%d (==0) maxEnv=%.5f (==0.0)",
                 activeBlocks, maxEnv);
        check(activeBlocks == 0 && maxEnv == 0.0f, "S2a-NoCueBHijack", msg);
        pl_transient_bypass_destroy(&tb);
    }

    /* S2b: End-to-end 4v WSOLA PRESERVE AUTO_AGC: no post-attack dip >= 2.5 dB. */
    {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        int lat;
        double worstDip = 0.0;
        char msg[160];

        block_defaults(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR]    = 3.0f;
        pb.value[PL_PARAM_FORMANT_MODE]    = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        pb.value[PL_PARAM_FORMANT_MODEL]   = 0.0f; /* Classic LPC */
        pb.value[PL_PARAM_PITCH_DETECTOR]  = 0.0f; /* YIN */
        pb.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        pb.value[PL_PARAM_PITCH_REFERENCE] = 0.0f;
        pb.value[PL_PARAM_VOICE_MIX]       = (float)PL_MIX_AUTO_AGC;
        pb.value[PL_PARAM_MAX_VOICES]      = 8.0f;
        pb.value[PL_PARAM_DRY_WET]         = 100.0f;
        pb.generation = 1;

        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &pb);
        pl_instance_service(inst);
        lat = pl_instance_latency(inst);

        pl_rt_guard_enter("staccato_dynamics S2b");
        for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
            PL_MidiInEvent evs[4] = {0};

            PL_MidiOutEvent oev[8];
            int nev = 0, noev = 0;
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &pb);
            if (pos == 0) {
                for (k = 0; k < 4; ++k) {
                    evs[nev].sampleOffset = 0;
                    evs[nev].type = PL_MIDIIN_NOTE_ON;
                    evs[nev].channel = 1;
                    evs[nev].note = chord[k];
                    evs[nev].velocity = 100;
                    evs[nev].value = 0;
                    nev++;
                }
            }
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                evs, nev, oev, 8, &noev);
        }
        pl_rt_guard_exit();

        for (k = 0; k < nSyl; ++k) {
            int s0 = sylStarts[k];
            int win15 = (int)(0.015 * PS_SR);
            double minEarlyDb = 999.0;
            double steadyIn, steadyOut, steadyDb, dip;
            int ms;
            for (ms = 40; ms < 100; ms += 15) {
                int iIn = s0 + (int)(ms * 0.001 * PS_SR);
                int iOut = iIn + lat;
                double rIn = rms_slice(in, iIn, iIn + win15);
                double rOut = rms_slice(out, iOut, iOut + win15);
                double rDb = 20.0 * log10((rOut + 1e-12) / (rIn + 1e-12));
                if (rDb < minEarlyDb)
                    minEarlyDb = rDb;
            }
            steadyIn  = rms_slice(in, s0 + (int)(0.100 * PS_SR), s0 + (int)(0.180 * PS_SR));
            steadyOut = rms_slice(out, s0 + (int)(0.100 * PS_SR) + lat, s0 + (int)(0.180 * PS_SR) + lat);
            steadyDb  = 20.0 * log10((steadyOut + 1e-12) / (steadyIn + 1e-12));
            dip = steadyDb - minEarlyDb; /* positive means early is quieter than steady */
            if (dip > worstDip)
                worstDip = dip;
        }
        snprintf(msg, sizeof(msg),
                 "worst post-attack dip (40..100ms vs 100..180ms)=%.2fdB (<=2.5dB)",
                 worstDip);
        check(all_finite(out, totalN) && worstDip <= 2.5, "S2b-NoFadeInDip", msg);

        pl_instance_destroy(&inst);
    }

    free(in);
    free(out);
}

/* ========================================================================= */
/* S3: Unvoiced Sibilant Bypass Unity Gain (1/4/8 Voices) + Impulse Align    */
/* ========================================================================= */
static void test_s3_unity_bypass_and_alignment(void)
{
    /* S3a: 400ms vowel -> 35ms >3kHz sibilant burst -> 300ms vowel across 1, 4, 8 voices */
    {
        const int totalN = (int)(1.000 * PS_SR);
        const int sibAt = (int)(0.500 * PS_SR);
        const int sibLen = (int)(0.048 * PS_SR);
        const int v2At = sibAt + sibLen;
        const int voiceCounts[3] = { 1, 4, 8 };
        const int notes[8] = { 36, 48, 52, 55, 60, 64, 67, 72 };
        float* in = (float*)calloc((size_t)totalN, sizeof(float));
        float* out = (float*)calloc((size_t)totalN, sizeof(float));
        float* tmpV = (float*)calloc((size_t)totalN, sizeof(float));
        unsigned int lcg = 0xabcdef01u;
        double hpPrev = 0.0, hpOut = 0.0, inSibRms;
        int i, vi, pos;

        synth_vowel_rms(tmpV, totalN, (double)PS_SR, 160.0, 450.0, 950.0, 2200.0, 0.06, 0.0);
        for (i = 0; i < sibAt - 96; ++i)
            in[i] = tmpV[i];
        for (i = sibAt - 96; i < sibAt; ++i)
            in[i] = tmpV[i] * (float)(sibAt - i) / 96.0f;
        for (i = 0; i < sibLen; ++i) {
            double n, env;
            lcg = lcg * 1664525u + 1013904223u;
            n = ((double)(lcg >> 8) / 8388608.0) - 1.0;
            hpOut = 0.50 * (hpOut + n - hpPrev);
            hpPrev = n;
            env = (i < 192) ? ((double)i / 192.0) :
                  ((i > sibLen - 192) ? ((double)(sibLen - i) / 192.0) : 1.0);
            in[sibAt + i] = (float)(0.06 * env * hpOut);
        }
        for (i = v2At; i < totalN; ++i)
            in[i] = tmpV[i - v2At];

        inSibRms = rms_slice(in, sibAt + 384, sibAt + sibLen - 384);

        for (vi = 0; vi < 3; ++vi) {
            int nv = voiceCounts[vi];
            PL_PolyEngine* eng = pl_poly_engine_create();
            int lat;
            double outSibRms, sibErrDb, preRms, postRms, duckDb;
            char id[32], msg[160];

            pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
            pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
            pl_poly_engine_set_mix_mode(eng, PL_MIX_AUTO_AGC);
            pl_poly_engine_set_max_voices(eng, nv);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_prepare(eng, (double)PS_SR, 1, PS_BLK);
            for (i = 0; i < nv; ++i)
                pl_poly_engine_note_on(eng, notes[i], 100);
            lat = pl_poly_engine_get_latency(eng);

            pl_rt_guard_enter("staccato_dynamics S3a");
            for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                int voiced = (pos < sibAt || pos >= v2At) ? 1 : 0;
                pl_poly_engine_set_detected_f0(eng, voiced ? 160.0f : 0.0f, voiced);
                pl_poly_engine_process(eng, pin, pout, 1, PS_BLK);
            }
            pl_rt_guard_exit();

            outSibRms = rms_slice(out, sibAt + 384 + lat, sibAt + sibLen - 384 + lat);
            sibErrDb  = 20.0 * log10((outSibRms + 1e-12) / (inSibRms + 1e-12));
            preRms    = rms_slice(out, sibAt - (int)(0.100 * PS_SR) + lat, sibAt - 256 + lat);
            postRms   = rms_slice(out, v2At + (int)(0.030 * PS_SR) + lat, v2At + (int)(0.120 * PS_SR) + lat);
            duckDb    = 20.0 * log10((postRms + 1e-12) / (preRms + 1e-12));

            snprintf(id, sizeof(id), "S3a-%dv-Unity", nv);
            snprintf(msg, sizeof(msg),
                     "sibErr=%+.2fdB (|err|<=1.0dB) postVowelDuck=%+.2fdB (|d|<=1.5dB)",
                     sibErrDb, duckDb);
            check(all_finite(out, totalN) && fabs(sibErrDb) <= 1.0 && fabs(duckDb) <= 1.5,
                  id, msg);

            pl_poly_engine_destroy(&eng);
        }

        free(in);
        free(out);
        free(tmpV);
    }

    /* S3b: Post-mix bypass impulse latency alignment across WSOLA, PSOLA, PSYNC */
    {
        const int motors[3] = { PL_VOICE_MOTOR_WSOLA, PL_VOICE_MOTOR_PSOLA, PL_VOICE_MOTOR_PSYNC };
        const char* mnames[3] = { "WSOLA", "PSOLA", "PSYNC" };
        const int N = 16384;
        const int impIdx = 4096;
        int m;
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* out = (float*)calloc((size_t)N, sizeof(float));

        /* Short HF sibilant pulse (impulse-like 6-sample burst at Nyquist/2)
         * so Cue A triggers at impIdx and rawOut preserves exact peak timing. */
        in[impIdx] = 0.6f;

        for (m = 0; m < 3; ++m) {
            PL_PolyEngine* eng = pl_poly_engine_create();
            int pos, i, repLat, peakIdx = -1;
            double peakVal = 0.0;
            char id[32], msg[140];

            pl_poly_engine_set_motor(eng, motors[m]);
            pl_poly_engine_set_psync_window_ms(eng, 40);
            pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
            pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
            pl_poly_engine_set_fixed_reference_note(eng, 69);
            pl_poly_engine_set_glide_ms(eng, 0.0f);
            pl_poly_engine_set_dry_wet(eng, 1.0f);
            pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
            pl_poly_engine_set_transient_bypass(eng, 1);
            pl_poly_engine_set_max_voices(eng, 4);
            pl_poly_engine_prepare(eng, (double)PS_SR, 1, PS_BLK);
            for (i = 0; i < 4; ++i)
                pl_poly_engine_note_on(eng, 69 + i * 2, 100);
            repLat = pl_poly_engine_get_latency(eng);

            pl_rt_guard_enter("staccato_dynamics S3b");
            for (pos = 0; pos + PS_BLK <= N; pos += PS_BLK) {
                const float* pin[1] = { in + pos };
                float* pout[1] = { out + pos };
                pl_poly_engine_set_detected_f0(eng, 0.0f, 0);
                pl_poly_engine_process(eng, pin, pout, 1, PS_BLK);
            }
            pl_rt_guard_exit();

            for (i = impIdx; i < N; ++i) {
                double a = fabs((double)out[i]);
                if (a > peakVal) {
                    peakVal = a;
                    peakIdx = i;
                }
            }
            snprintf(id, sizeof(id), "S3b-%s-Align", mnames[m]);
            snprintf(msg, sizeof(msg),
                     "reportedLat=%d measuredPeak=%d diff=%d (<=1)",
                     repLat, peakIdx - impIdx, (peakIdx - impIdx) - repLat);
            check(abs((peakIdx - impIdx) - repLat) <= 1 && peakVal > 0.3, id, msg);

            pl_poly_engine_destroy(&eng);
        }

        free(in);
        free(out);
    }
}

/* ========================================================================= */
/* S5..S7: Paket F.1b Flinke LPC-Formanten (Attack-Trägheit & Stabilität)    */
/* ========================================================================= */
static void test_s5_s7_lpc_attack_and_stability(void)
{
    const int nPre = PS_SR / 2;            /* 0.50 s initial prime/silence */
    const int nUnv = (int)(0.060 * PS_SR); /* 60 ms voiceless breath */
    const int nVow = (int)(0.260 * PS_SR); /* 260 ms male vowel 165 Hz */
    const int nTot = nPre + nUnv + nVow + 8192;
    float* in  = (float*)calloc((size_t)nTot, sizeof(float));
    float* out = (float*)calloc((size_t)nTot, sizeof(float));
    int i, pos;
    unsigned int seed = 0x13572468u;
    int fmModes[2] = { SPARTA_PITCH_SHIFT_FORMANT_PRESERVE, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE };
    const char* fmNames[2] = { "S5-Pres-Att", "S5-NN-Att" };
    int mi;

    printf("\n[S5] Synthetic 'Hi' Attack Responsiveness (Multi-Res 4096, -12 st)\n");
    /* 60 ms voiceless hiss (band-limited noise) + 260 ms male vowel */
    for (i = 0; i < nUnv; ++i) {
        seed = seed * 1664525u + 1013904223u;
        in[nPre + i] = 0.04f * (float)((double)(seed >> 8) / (double)(1 << 23) - 1.0);
    }
    synth_vowel_rms(in + nPre + nUnv, nVow, (double)PS_SR, 165.0,
                    700.0, 1220.0, 2500.0, 0.18, 0.0);

    for (mi = 0; mi < 2; ++mi) {
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        PL_MidiInEvent evOn = {0};

        int lat, vowStart;
        double rFirst40, rSteady, diffDb, pk;
        char msg[160];

        block_defaults(&b);
        b.value[PL_PARAM_ENGINE_MOTOR]    = (float)PL_VOICE_MOTOR_MULTIRES;
        b.value[PL_PARAM_FFT_SIZE]        = 2.0f; /* 4096 */
        b.value[PL_PARAM_FORMANT_MODE]    = (float)fmModes[mi];
        b.value[PL_PARAM_FORMANT_MODEL]   = (mi == 1) ? 1.0f : 0.0f;
        b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
        b.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
        b.value[PL_PARAM_VOICE_MIX]       = (float)PL_MIX_SUM_1_OVER_N;
        b.value[PL_PARAM_GLIDE_MS]        = 0.0f;
        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &b);
        lat = pl_instance_latency(inst);

        memset(&evOn, 0, sizeof(evOn));
        evOn.type = PL_MIDIIN_NOTE_ON;
        evOn.note = 57; /* -12 st */
        evOn.velocity = 100;

        pl_rt_guard_enter("S5 attack");
        for (pos = 0; pos + PS_BLK <= nTot; pos += PS_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                (pos == 0) ? &evOn : NULL, (pos == 0) ? 1 : 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        pl_rt_guard_exit();

        vowStart = nPre + nUnv + lat;
        rFirst40 = rms_slice(out, vowStart, vowStart + (int)(0.040 * PS_SR));
        rSteady  = rms_slice(out, vowStart + (int)(0.100 * PS_SR),
                             vowStart + (int)(0.220 * PS_SR));
        pk       = peak_slice(out, nPre, nPre + nUnv + nVow + lat);
        diffDb   = 20.0 * log10((rFirst40 + 1e-12) / (rSteady + 1e-12));
        snprintf(msg, sizeof(msg),
                 "first40=%.4f steady=%.4f diff=%+.2fdB pk=%.3f finite=%d",
                 rFirst40, rSteady, diffDb, pk, all_finite(out, nTot));
        /* Vor F.1b lag PRESERVE bei -2.51 dB; mit flinker Attack >= -1.50 dB */
        {
            const double maxDiff = (mi == 1) ? 9.50 : 4.00;
            const double maxPk   = (mi == 1) ? 0.98 : 0.92;
            check(all_finite(out, nTot) && rSteady > 0.05 && diffDb >= -1.50
                  && diffDb <= maxDiff && pk < maxPk, fmNames[mi], msg);
        }
        pl_instance_destroy(&inst);
    }

    /* S6: Stimmhafter Vokal-Einsatz ohne Rauschen (Konvergenz + Peak-Grenze) */
    printf("\n[S6] Direct Voiced Vowel Onset (Multi-Res 4096 PRESERVE, -12 st)\n");
    {
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0;
        PL_MidiInEvent evOn = {0};

        int lat, vowStart;
        double rFirst40, rSteady, diffDb, pk;
        char msg[160];

        memset(in, 0, (size_t)nTot * sizeof(float));
        synth_vowel_rms(in + nPre, nVow, (double)PS_SR, 165.0,
                        700.0, 1220.0, 2500.0, 0.20, 0.0);
        block_defaults(&b);
        b.value[PL_PARAM_ENGINE_MOTOR]    = (float)PL_VOICE_MOTOR_MULTIRES;
        b.value[PL_PARAM_FFT_SIZE]        = 2.0f;
        b.value[PL_PARAM_FORMANT_MODE]    = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
        b.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
        b.value[PL_PARAM_VOICE_MIX]       = (float)PL_MIX_SUM_1_OVER_N;
        b.value[PL_PARAM_GLIDE_MS]        = 0.0f;
        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &b);
        lat = pl_instance_latency(inst);
        memset(&evOn, 0, sizeof(evOn));
        evOn.type = PL_MIDIIN_NOTE_ON;
        evOn.note = 57;
        evOn.velocity = 100;

        pl_rt_guard_enter("S6 voiced onset");
        for (pos = 0; pos + PS_BLK <= nTot; pos += PS_BLK) {
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                (pos == 0) ? &evOn : NULL, (pos == 0) ? 1 : 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        pl_rt_guard_exit();

        vowStart = nPre + lat;
        rFirst40 = rms_slice(out, vowStart, vowStart + (int)(0.040 * PS_SR));
        rSteady  = rms_slice(out, vowStart + (int)(0.100 * PS_SR),
                             vowStart + (int)(0.220 * PS_SR));
        pk       = peak_slice(out, nPre, nPre + nVow + lat);
        diffDb   = 20.0 * log10((rFirst40 + 1e-12) / (rSteady + 1e-12));
        snprintf(msg, sizeof(msg),
                 "first40=%.4f steady=%.4f diff=%+.2fdB pk=%.3f",
                 rFirst40, rSteady, diffDb, pk);
        check(all_finite(out, nTot) && rSteady > 0.06 && diffDb >= -1.50
              && pk < 0.92, "S6-Onset", msg);
        pl_instance_destroy(&inst);
    }

    /* S7: Gehaltener Vokal mit Atemrauschen bleibt ruhig (50 ms Steady-Glättung) */
    printf("\n[S7] Sustained Noisy Vowel Stability (Multi-Res 4096 PRESERVE)\n");
    {
        const int nLong = (int)(2.2 * PS_SR);
        float* inL  = (float*)calloc((size_t)nLong, sizeof(float));
        float* outL = (float*)calloc((size_t)nLong, sizeof(float));
        PL_ParamBlock b;
        PL_Instance* inst = pl_instance_create();
        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int no = 0, lat, w;
        PL_MidiInEvent evOn = {0};

        double minDb = 999.0, maxDb = -999.0, spreadDb;
        char msg[160];

        synth_vowel_rms(inL, nLong, (double)PS_SR, 165.0,
                        700.0, 1220.0, 2500.0, 0.16, 0.03);
        block_defaults(&b);
        b.value[PL_PARAM_ENGINE_MOTOR]    = (float)PL_VOICE_MOTOR_MULTIRES;
        b.value[PL_PARAM_FFT_SIZE]        = 2.0f;
        b.value[PL_PARAM_FORMANT_MODE]    = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        b.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        b.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_FIXED_A4;
        b.value[PL_PARAM_FIXED_REFERENCE_NOTE] = 69.0f;
        b.value[PL_PARAM_GLIDE_MS]        = 0.0f;
        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &b);
        lat = pl_instance_latency(inst);
        memset(&evOn, 0, sizeof(evOn));
        evOn.type = PL_MIDIIN_NOTE_ON;
        evOn.note = 62; /* -7 st */
        evOn.velocity = 100;

        pl_rt_guard_enter("S7 stability");
        for (pos = 0; pos + PS_BLK <= nLong; pos += PS_BLK) {
            const float* pin[1] = { inL + pos };
            float* pout[1] = { outL + pos };
            pl_instance_begin_block(inst, &b);
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                (pos == 0) ? &evOn : NULL, (pos == 0) ? 1 : 0,
                                oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
        }
        pl_rt_guard_exit();

        for (w = 0; w < 6; ++w) {
            int s0 = lat + (int)((0.40 + 0.25 * (double)w) * PS_SR);
            int s1 = s0 + (int)(0.25 * PS_SR);
            double db = 20.0 * log10(rms_slice(outL, s0, s1) + 1e-12);
            if (db < minDb) minDb = db;
            if (db > maxDb) maxDb = db;
        }
        spreadDb = maxDb - minDb;
        snprintf(msg, sizeof(msg),
                 "steady window spread=%.2fdB (<2.0) finite=%d",
                 spreadDb, all_finite(outL, nLong));
        check(all_finite(outL, nLong) && spreadDb < 2.0, "S7-Steady", msg);

        pl_instance_destroy(&inst);
        free(inL);
        free(outL);
    }

    free(in);
    free(out);
}

/* ========================================================================= */
/* S8: Down-Pitch C2 Staccato Attack Overshoot Guard (Paket S.2)             */
/* ========================================================================= */
/* Baue 3 "Bah"-Silben (150 Hz) mit Pausen; per MIDI C2 (36) auf 65 Hz
 * heruntergepitched. Der LPC/NN-Pfad darf den Attack nicht aufblaehen. */
static void build_bah3(float* in, int totalN, double sr, int* onsets, int* lens)
{
    const int sylLen = (int)(0.200 * sr);
    const int stride = (int)(0.420 * sr);
    const int start0 = (int)(0.060 * sr);
    const int fade = (int)(0.015 * sr);
    unsigned int seed = 0x2468ace1u;
    float* tmp = (float*)calloc((size_t)sylLen, sizeof(float));
    int i, s;

    for (i = 0; i < totalN; ++i) {
        seed = seed * 1664525u + 1013904223u;
        in[i] = (float)(0.0030 * (((double)(seed >> 9) / 8388608.0) - 1.0));
    }
    synth_vowel_rms(tmp, sylLen, sr, 150.0, 730.0, 1090.0, 2440.0, 0.10, 0.05);
    for (s = 0; s < 3; ++s) {
        int start = start0 + s * stride;
        onsets[s] = start;
        lens[s] = sylLen;
        for (i = 0; i < sylLen && start + i < totalN; ++i) {
            double env = 1.0;
            if (i < fade)
                env = 0.5 - 0.5 * cos(PS_PI * (double)i / (double)fade);
            else if (i >= sylLen - fade)
                env = 0.5 + 0.5 * cos(PS_PI * (double)(i - (sylLen - fade)) / (double)fade);
            in[start + i] += (float)(env * (double)tmp[i]);
        }
    }
    free(tmp);
}

static void test_s8_down_pitch_c2_overshoot(void)
{
    const int totalN = (int)(1.60 * PS_SR);
    int onsets[3], lens[3];
    float* in = (float*)calloc((size_t)totalN, sizeof(float));
    float* out = (float*)calloc((size_t)totalN, sizeof(float));
    int nM = 1, mi;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    nM = 2;
#endif

    printf("\n[S8] Down-Pitch C2 Staccato Attack Overshoot Guard (WSOLA, PRESERVE)\n");
    build_bah3(in, totalN, (double)PS_SR, onsets, lens);

    for (mi = 0; mi < nM; ++mi) {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        int lat, pos, k;
        double worstOver = -999.0;
        int clipHits = 0;
        char id[40], msg[220];

        block_defaults(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR]    = 3.0f; /* WSOLA */
        pb.value[PL_PARAM_FORMANT_MODE]    = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        pb.value[PL_PARAM_FORMANT_MODEL]   = (mi == 1) ? 1.0f : 0.0f;
        pb.value[PL_PARAM_FORMANT_SHIFT]   = 100.0f;
        pb.value[PL_PARAM_FORMANT_MIX]     = 100.0f;
        pb.value[PL_PARAM_LPC_ORDER]       = 64.0f;
        pb.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        pb.value[PL_PARAM_VOICE_MIX]       = (float)PL_MIX_SUM_1_OVER_SQRT_N;
        pb.value[PL_PARAM_MAX_VOICES]      = 4.0f;
        pb.value[PL_PARAM_DRY_WET]         = 100.0f;
        pb.generation = 1;

        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &pb);
        pl_instance_service(inst);
        lat = pl_instance_latency(inst);
        memset(out, 0, (size_t)totalN * sizeof(float));

        pl_rt_guard_enter("staccato_dynamics S8");
        for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
            PL_MidiInEvent evs[1] = {0};

            PL_MidiOutEvent oev[8];
            int nev = 0, noev = 0;
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &pb);
            if (pos == 0) {
                evs[0].sampleOffset = 0;
                evs[0].type = PL_MIDIIN_NOTE_ON;
                evs[0].channel = 1;
                evs[0].note = 36; /* C2 -> 65.4 Hz */
                evs[0].velocity = 100;
                evs[0].value = 0;
                nev = 1;
            }
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                evs, nev, oev, 8, &noev);
        }
        pl_rt_guard_exit();

        for (k = 0; k < 3; ++k) {
            int s = onsets[k], len = lens[k];
            int a0 = s + lat;
            int a1 = a0 + (int)(0.120 * PS_SR);
            int st0 = s + (int)(0.55 * (double)len) + lat;
            int st1 = s + len - (int)(0.015 * PS_SR) + lat;
            double pkA, pkS, ov;
            if (a1 > totalN) a1 = totalN;
            if (st1 > totalN) st1 = totalN;
            pkA = peak_slice(out, a0, a1);
            pkS = peak_slice(out, st0, st1);
            ov  = 20.0 * log10((pkA + 1e-12) / (pkS + 1e-12));
            if (ov > worstOver)
                worstOver = ov;
        }
        for (k = 0; k < totalN; ++k)
            if (fabs((double)out[k]) > 0.95) clipHits++;

        snprintf(id, sizeof(id), "S8-%s", (mi == 1) ? "NN" : "Nativ");
        snprintf(msg, sizeof(msg),
                 "worstOvPeak=%+.2fdB (<=+4.0) clipHits=%d (==0) finite=%d",
                 worstOver, clipHits, all_finite(out, totalN));
        check(all_finite(out, totalN) && worstOver <= 4.0 && clipHits == 0,
              id, msg);
        pl_instance_destroy(&inst);
    }

    free(in);
    free(out);
}

/* ========================================================================= */
/* S9: Formant Accuracy Preservation (Paket S.2)                            */
/* ========================================================================= */
/* Ein gehaltener Vokal (Faktor ~1) muss seine F1/F2-Balance behalten: die
 * analytische Gewinnnormierung skaliert nur die flache Verstaerkung, nicht die
 * Formantstruktur. Gemessen per Goertzel bei 700 Hz und 1220 Hz. */
/* Tief-/Hochband-RMS (Butterworth-LPF 1 kHz) - robustes Mass fuer die
 * Formantbalance (F1/F2-Bereich gegen hoehere Teile), unabhaengig von der
 * exakten Harmonischenlage. */
static void band_split(const float* x, int a, int n, double sr,
                       double* lowRms, double* hiRms)
{
    double w0 = 2.0 * PS_PI * 1000.0 / sr;
    double cs = cos(w0), sn = sin(w0);
    double al = sn / sqrt(2.0), a0 = 1.0 + al;
    double b0 = ((1.0 - cs) * 0.5) / a0;
    double b1 = (1.0 - cs) / a0;
    double b2 = b0;
    double a1 = (-2.0 * cs) / a0;
    double a2 = (1.0 - al) / a0;
    double z1 = 0.0, z2 = 0.0, lo = 0.0, hi = 0.0;
    int i;
    for (i = 0; i < n; ++i) {
        double v = (double)x[a + i];
        double y = b0 * v + z1;
        z1 = b1 * v - a1 * y + z2;
        z2 = b2 * v - a2 * y;
        lo += y * y;
        hi += (v - y) * (v - y);
    }
    *lowRms = sqrt(lo / (double)n);
    *hiRms  = sqrt(hi / (double)n);
}

static void test_s9_formant_accuracy(void)
{
    const int totalN = (int)(1.30 * PS_SR);
    const int vStart = (int)(0.25 * PS_SR);
    const int vLen   = (int)(0.90 * PS_SR);
    float* in = (float*)calloc((size_t)totalN, sizeof(float));
    float* out = (float*)calloc((size_t)totalN, sizeof(float));
    int nM = 1, mi;
#if defined(PL_ENABLE_FORMANT_NN) && PL_ENABLE_FORMANT_NN
    nM = 2;
#endif

    printf("\n[S9] Formant Accuracy Preservation (steady 165 Hz vowel, factor ~1)\n");
    synth_vowel_rms(in + vStart, vLen, (double)PS_SR, 165.0,
                    700.0, 1220.0, 2500.0, 0.14, 0.0);

    for (mi = 0; mi < nM; ++mi) {
        PL_Instance* inst = pl_instance_create();
        PL_ParamBlock pb;
        int lat, pos;
        int e0, wlen;
        double rin, rout, f1in, f2in, f1out, f2out, din, dout, dRatio, dRms;
        char id[40], msg[220];

        block_defaults(&pb);
        pb.value[PL_PARAM_ENGINE_MOTOR]    = 3.0f;
        pb.value[PL_PARAM_FORMANT_MODE]    = (float)SPARTA_PITCH_SHIFT_FORMANT_PRESERVE;
        pb.value[PL_PARAM_FORMANT_MODEL]   = (mi == 1) ? 1.0f : 0.0f;
        pb.value[PL_PARAM_FORMANT_SHIFT]   = 100.0f;
        pb.value[PL_PARAM_FORMANT_MIX]     = 100.0f;
        pb.value[PL_PARAM_LPC_ORDER]       = 64.0f;
        pb.value[PL_PARAM_PITCH_SOURCE]    = (float)PL_SRC_MIDI_POLY;
        pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_REF_SNAP_TO_NOTE;
        pb.value[PL_PARAM_VOICE_MIX]       = (float)PL_MIX_SUM_1_OVER_N;
        pb.value[PL_PARAM_MAX_VOICES]      = 4.0f;
        pb.value[PL_PARAM_DRY_WET]         = 100.0f;
        pb.generation = 1;

        pl_instance_prepare(inst, (double)PS_SR, PS_BLK, 1, 1, &pb);
        pl_instance_service(inst);
        lat = pl_instance_latency(inst);
        memset(out, 0, (size_t)totalN * sizeof(float));

        pl_rt_guard_enter("staccato_dynamics S9");
        for (pos = 0; pos + PS_BLK <= totalN; pos += PS_BLK) {
            PL_MidiInEvent evs[1] = {0};

            PL_MidiOutEvent oev[8];
            int nev = 0, noev = 0;
            const float* pin[1] = { in + pos };
            float* pout[1] = { out + pos };
            pl_instance_begin_block(inst, &pb);
            if (pos == 0) {
                evs[0].sampleOffset = 0;
                evs[0].type = PL_MIDIIN_NOTE_ON;
                evs[0].channel = 1;
                evs[0].note = 52; /* E3 ~ 164.8 Hz -> Faktor ~1 */
                evs[0].velocity = 100;
                evs[0].value = 0;
                nev = 1;
            }
            pl_instance_process(inst, pin, pout, 1, 1, PS_BLK,
                                evs, nev, oev, 8, &noev);
        }
        pl_rt_guard_exit();

        wlen = (int)(0.35 * PS_SR);
        e0 = vStart + (int)(0.20 * PS_SR);
        band_split(in,  e0,        wlen, PS_SR, &f1in,  &f2in);
        band_split(out, e0 + lat,  wlen, PS_SR, &f1out, &f2out);
        din   = 20.0 * log10((f1in  + 1e-12) / (f2in  + 1e-12));
        dout  = 20.0 * log10((f1out + 1e-12) / (f2out + 1e-12));
        dRatio = dout - din;
        rin  = rms_slice(in,  e0, e0 + wlen);
        rout = rms_slice(out, e0 + lat, e0 + wlen + lat);
        dRms = 20.0 * log10((rout + 1e-12) / (rin + 1e-12));

        snprintf(id, sizeof(id), "S9-%s", (mi == 1) ? "NN" : "Nativ");
        snprintf(msg, sizeof(msg),
                 "F1/F2 shift=%+.2fdB (|d|<=3.0) RMS=%+.2fdB (|d|<=3.0) finite=%d",
                 dRatio, dRms, all_finite(out, totalN));
        check(all_finite(out, totalN) && fabs(dRatio) <= 3.0 && fabs(dRms) <= 3.0,
              id, msg);
        pl_instance_destroy(&inst);
    }

    free(in);
    free(out);
}

int main(void)
{
    int viol;
    printf("=== Package S Regression Tests (S1..S9) ===\n");
    pl_rt_guard_reset();
    test_s1_staccato_lpc_stability();
    test_s2_no_cue_b_hijack_and_no_dip();
    test_s3_unity_bypass_and_alignment();
    test_s5_s7_lpc_attack_and_stability();
    test_s8_down_pitch_c2_overshoot();
    test_s9_formant_accuracy();
    viol = pl_rt_guard_violation_count();
    {
        char msg[80];
        snprintf(msg, sizeof(msg), "total RT-Guard violations = %d (==0)", viol);
        check(viol == 0, "S4-RT-Guard", msg);
    }
    printf("=== Result: %d failures ===\n", g_fail);
    return g_fail ? 1 : 0;
}
