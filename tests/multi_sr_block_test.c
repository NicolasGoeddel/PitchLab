/*
 * PitchLab - Audit Paket C: Multi-SR-, Blockgroessen- und Alignment-Test
 * (C8: MS1..MS5). Reines C11, headless, deterministisch, RT-Guard-geprueft.
 *
 *   MS1  Multi-SR-Matrix 44.1/48/88.2/96 kHz ueber alle 5 Motoren,
 *        Cepstrum-LPC-Fundamental bei 96 kHz, Formant-NN-Fallback > 54 kHz,
 *        Beatbox-Trennung + exakte Latenz bei 96 kHz, Voice-Character-Hauch.
 *   MS2  Leises 3200-Hz-Pfeifen wird bei allen 4 Raten erkannt (+/-15 ct).
 *   MS3  Detektor-Frame-Zaehlung, Oktavschutz/Pausen-Reset (10,7 ms),
 *        jitternde Host-Blockgroessen auf PL_Instance, PL_Psync-Stereo-
 *        Symmetrie und Chunking > maxBlock.
 *   MS4  Click-freie Grenzfaelle: TransientBypass (delay 0, weiches Aus),
 *        Humanize-Rampe 1 -> 0 mit 20-ms-Delay, lpcShared-Ausblenden
 *        Preserve -> Off, Stereo-LPC-Hygiene (Kanal 1).
 *   MS5  Latenz-/Alignment-Matrix: pl_mix Dry/Wet bei > 16512 Samples,
 *        PSYNC 200 ms, WSOLA + Beatbox + Formant-Lookahead.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "pl_instance.h"
#include "pl_params.h"
#include "pl_midi_types.h"
#include "pl_poly_engine.h"
#include "pl_voice_pool.h"
#include "pl_lpc.h"
#include "pl_pitch_detect.h"
#include "pl_psync.h"
#include "pl_mix.h"
#include "pl_beatbox_sep.h"
#include "pl_transient_bypass.h"
#include "pl_humanize.h"
#include "pl_voice_char.h"
#include "sparta_pitch_shift.h"
#include "pl_rt_guard.h"

#define MS_PI ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-18s %s\n", cond ? "PASS" : "FAIL", id,
           detail ? detail : "");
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
    if (x == NULL || b <= a)
        return 0.0;
    for (i = a; i < b; ++i)
        s += (double)x[i] * (double)x[i];
    return sqrt(s / (double)(b - a));
}

static void default_params(PL_ParamBlock* pb)
{
    int i;
    for (i = 0; i < PL_PARAM_COUNT; ++i) {
        const PL_ParamDesc* d = pl_params_at(i);
        pb->value[i] = (d != NULL) ? (float)d->def : 0.0f;
    }
    pb->generation = 0;
}

static void make_sine(float* dst, int n, double sr, double f0, double amp)
{
    int i;
    for (i = 0; i < n; ++i)
        dst[i] = (float)(amp * sin(2.0 * MS_PI * f0 * (double)i / sr));
}

/* Maelstimmiger Vokal aus Harmonischen einer 110-Hz-Grundwelle. */
static void make_vowel(float* dst, int n, double sr, double f0, double amp)
{
    const double f1 = 730.0, f2 = 1090.0, f3 = 2440.0;
    int i, h;
    double pk = 0.0;

    memset(dst, 0, (size_t)n * sizeof(float));
    for (h = 1; h * f0 < 8000.0; ++h) {
        const double fh = (double)h * f0;
        const double e1 = 1.0 / sqrt((fh - f1) * (fh - f1) + 1600.0);
        const double e2 = 0.7 / sqrt((fh - f2) * (fh - f2) + 2500.0);
        const double e3 = 0.35 / sqrt((fh - f3) * (fh - f3) + 4225.0);
        const double w = (e1 + e2 + e3) / pow((double)h, 0.35);
        for (i = 0; i < n; ++i)
            dst[i] += (float)(w * sin(2.0 * MS_PI * fh * (double)i / sr
                                      + 0.37 * (double)h));
    }
    for (i = 0; i < n; ++i)
        if (fabs((double)dst[i]) > pk)
            pk = fabs((double)dst[i]);
    if (pk > 1e-12) {
        const double g = amp / pk;
        for (i = 0; i < n; ++i)
            dst[i] = (float)((double)dst[i] * g);
    }
}

/* ========================================================================= */
/*   MS1: Multi-SR-Matrix und 96-kHz-Haertung                                 */
/* ========================================================================= */

static int m1_instance_motor(double sr, int motor, double* rmsOut,
                             int* violOut)
{
    const int blk = 256;
    int total = ((int)(sr * 0.4) / blk) * blk;
    PL_ParamBlock pb;
    PL_Instance* inst;
    PL_MidiInEvent ev = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float* in;
    float* out;
    int pos, nOut = 0, finite = 1, viol = 0, blocks = 0;

    if (total < blk * 4)
        total = blk * 4;
    in = (float*)calloc((size_t)total, sizeof(float));
    out = (float*)calloc((size_t)total, sizeof(float));
    if (in == NULL || out == NULL) {
        free(in); free(out);
        return 0;
    }
    make_vowel(in, total, sr, 110.0, 0.4);

    default_params(&pb);
    pb.value[PL_PARAM_ENGINE_MOTOR] = (float)motor;
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_POLY_REF_SNAP_TO_NOTE;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 1.0f;
    pb.value[PL_PARAM_VOICE_UNISON] = 0.0f;
    pb.value[PL_PARAM_BEATBOX_BYPASS] = 0.0f;

    inst = pl_instance_create();
    if (inst == NULL || pl_instance_prepare(inst, sr, blk, 1, 1, &pb) != 0) {
        pl_instance_destroy(&inst);
        free(in); free(out);
        return 0;
    }
    pl_instance_service(inst);
    pl_instance_service(inst);

    memset(&ev, 0, sizeof(ev));
    ev.sampleOffset = 0;
    ev.type = PL_MIDIIN_NOTE_ON;
    ev.channel = 1;
    ev.note = 69;
    ev.velocity = 100;

    pl_rt_guard_reset();
    for (pos = 0; pos + blk <= total; pos += blk) {
        const float* inp[1];
        float* outp[1];
        inp[0] = in + pos;
        outp[0] = out + pos;
        pl_rt_guard_enter("MS1 instance");
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, blk,
                            (pos == 0) ? &ev : NULL, (pos == 0) ? 1 : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        pl_rt_guard_exit();
        blocks++;
    }
    viol = pl_rt_guard_violation_count();
    if (!all_finite(out, total))
        finite = 0;
    *rmsOut = rms_slice(out, total / 2, total);
    *violOut = viol;
    pl_instance_destroy(&inst);
    free(in);
    free(out);
    return finite && blocks == total / blk;
}

static void test_ms1_multi_sr_matrix(void)
{
    static const double srs[4] = { 44100.0, 48000.0, 88200.0, 96000.0 };
    static const char* mnames[5] = {
        "Vocoder", "PSOLA", "PSync", "WSOLA", "MultiRes"
    };
    int si, m, allOk = 1;

    printf("\n[MS1] Multi-SR-Matrix (5 Motoren x 4 Raten)\n");
    for (si = 0; si < 4; ++si) {
        for (m = 0; m < 5; ++m) {
            double rms = 0.0;
            int viol = 0;
            const int ok = m1_instance_motor(srs[si], m, &rms, &viol);
            char id[64], msg[128];
            snprintf(id, sizeof(id), "MS1-%s-%.0f", mnames[m], srs[si] / 1000.0);
            snprintf(msg, sizeof(msg), "rms=%.4f viol=%d", rms, viol);
            if (!(ok && rms > 0.005 && viol == 0))
                allOk = 0;
            check(ok && rms > 0.005 && viol == 0, id, msg);
        }
    }
    check(allOk, "MS1-matrix", "alle 20 Kombinationen endlich/nichtleer/RT-frei");
}

/* DFT-Magnitude in dBFS an einer Einzelfrequenz (Hann-Fenster). */
static double tone_db(const float* x, int start, int n, double sr, double hz)
{
    double re = 0.0, im = 0.0, wsum = 0.0;
    int i;
    for (i = 0; i < n; ++i) {
        const double w = 0.5 - 0.5 * cos(2.0 * MS_PI * (double)i
                                         / (double)(n - 1));
        const double ph = 2.0 * MS_PI * hz * (double)i / sr;
        re += (double)x[start + i] * w * cos(ph);
        im -= (double)x[start + i] * w * sin(ph);
        wsum += w;
    }
    if (wsum < 1e-9)
        return -200.0;
    return 20.0 * log10(2.0 * sqrt(re * re + im * im) / wsum + 1e-12);
}

static void run_lpc_cepstrum(double sr, const float* in, int total, float* out)
{
    PL_Lpc* l = pl_lpc_create(1, sr, 128);
    float* res = (float*)calloc(128, sizeof(float));
    int pos;

    if (l == NULL) {
        memset(out, 0, (size_t)total * sizeof(float));
        free(res);
        return;
    }
    pl_lpc_set_cepstrum_enabled(l, 1);
    for (pos = 0; pos + 128 <= total; pos += 128) {
        const float* pin[1];
        float* pres[1];
        const float* cres[1];
        float* pout[1];
        pin[0] = in + pos;
        pres[0] = res;
        cres[0] = res;
        pout[0] = out + pos;
        pl_lpc_analyze(l, pin, pres, 1, 128);
        pl_lpc_synthesize(l, cres, pout, 1, 128);
    }
    free(res);
    pl_lpc_destroy(&l);
}

static void test_ms1_cepstrum_96k(void)
{
    static const double srs[2] = { 48000.0, 96000.0 };
    double gainDb[2] = { 0.0, 0.0 };
    int si;

    printf("\n[MS1] Cepstrum-LPC: 110-Hz-Grundton bei 48 vs 96 kHz\n");
    for (si = 0; si < 2; ++si) {
        const double sr = srs[si];
        int total = ((int)(sr * 0.5) / 128) * 128;
        const int nw = 8192;
        float* in = (float*)calloc((size_t)total, sizeof(float));
        float* out = (float*)calloc((size_t)total, sizeof(float));
        if (in == NULL || out == NULL) {
            free(in); free(out);
            check(0, "MS1-ceps-alloc", "Allokation fehlgeschlagen");
            return;
        }
        make_vowel(in, total, sr, 110.0, 0.4);
        run_lpc_cepstrum(sr, in, total, out);
        {
            const double inDb = tone_db(in, total - nw, nw, sr, 110.0);
            const double outDb = tone_db(out, total - nw, nw, sr, 110.0);
            char id[48], msg[128];
            gainDb[si] = outDb - inDb;
            snprintf(id, sizeof(id), "MS1-ceps-%.0f", sr / 1000.0);
            snprintf(msg, sizeof(msg),
                     "in=%.2f out=%.2f delta=%+.2f dB finite=%d",
                     inDb, outDb, gainDb[si], all_finite(out, total));
            check(all_finite(out, total)
                  && gainDb[si] > -6.0 && gainDb[si] < 4.0,
                  id, msg);
        }
        free(in);
        free(out);
    }
    {
        const double diff = fabs(gainDb[1] - gainDb[0]);
        char msg[96];
        snprintf(msg, sizeof(msg), "96k vs 48k delta=%.2f dB (limit 4.0)",
                 diff);
        check(diff <= 4.0, "MS1-ceps-96vs48", msg);
    }
}

static void test_ms1_formant_nn_fallback_96k(void)
{
    const double sr = 96000.0;
    const int blk = 128;
    const int total = 48000;
    PL_PolyEngine* eng = pl_poly_engine_create();
    float* in = (float*)calloc((size_t)total, sizeof(float));
    float* out = (float*)calloc((size_t)total, sizeof(float));
    int pos, finite = 1, peakOk = 1;
    double peak = 0.0;
    char msg[160];

    printf("\n[MS1] Formant-NN bei 96 kHz (Cepstrum-Fallback)\n");
    if (eng == NULL || in == NULL || out == NULL) {
        check(0, "MS1-nn-alloc", "Allokation fehlgeschlagen");
        pl_poly_engine_destroy(&eng);
        free(in); free(out);
        return;
    }
    make_vowel(in, total, sr, 220.0, 0.35);
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    pl_poly_engine_set_formant_model(eng, 1); /* NN-Modell 0 (bzw. Ceps bei NN=0) */
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_max_voices(eng, 1);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_prepare(eng, sr, 1, blk);
    pl_poly_engine_hold_note(eng, 69);
    pl_poly_engine_set_detected_f0(eng, 220.0f, 1);

    for (pos = 0; pos + blk <= total; pos += blk) {
        const float* pin[1];
        float* pout[1];
        int i;
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_poly_engine_process(eng, pin, pout, 1, blk);
        for (i = 0; i < blk; ++i) {
            if (!isfinite(out[pos + i]))
                finite = 0;
            if (fabs((double)out[pos + i]) > peak)
                peak = fabs((double)out[pos + i]);
        }
    }
    if (!(peak < 8.0 && peak > 0.0))
        peakOk = 0;
    {
        float srcK[64], nnK[64];
        int got;
        memset(srcK, 0, sizeof(srcK));
        memset(nnK, 0, sizeof(nnK));
        got = pl_poly_engine_compute_formant_nn_diag(eng, srcK, 64, 1.0f,
                                                     1000, 1, nnK, 64);
        snprintf(msg, sizeof(msg),
                 "finite=%d peak=%.3f rms=%.4f nnDiag=%d (0=Fallback)",
                 finite, peak, rms_slice(out, total / 2, total), got);
        check(finite && peakOk && rms_slice(out, total / 2, total) > 0.002
              && got == 0, "MS1-nn-96k", msg);
    }
    pl_poly_engine_destroy(&eng);
    free(in);
    free(out);
}

static int engine_impulse_peak(double sr, int motor, int beatboxMode,
                               int lookahead, int* peakIdxOut,
                               double* peakValOut, double* secondValOut)
{
    const int blk = 128;
    const int kImp = 4096;
    const int N = 65536;
    PL_PolyEngine* eng = pl_poly_engine_create();
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int lat, pos, i, kPeak = -1;
    double peak = -1.0, second = 0.0;

    if (eng == NULL || in == NULL || out == NULL) {
        pl_poly_engine_destroy(&eng);
        free(in); free(out);
        return 0;
    }
    pl_poly_engine_set_motor(eng, motor);
    pl_poly_engine_set_beatbox_bypass(eng, beatboxMode);
    pl_poly_engine_set_formant_lookahead(eng, lookahead);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_fixed_reference_note(eng, 69);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_max_voices(eng, 1);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_prepare(eng, sr, 1, blk);
    pl_poly_engine_hold_note(eng, 69);
    pl_poly_engine_set_detected_f0(eng, 440.0f, 1);
    lat = pl_poly_engine_get_latency(eng);
    in[kImp] = 0.5f;

    for (pos = 0; pos + blk <= N; pos += blk) {
        const float* pin[1];
        float* pout[1];
        pin[0] = in + pos;
        pout[0] = out + pos;
        pl_poly_engine_process(eng, pin, pout, 1, blk);
    }
    for (i = kImp; i < N; ++i) {
        const double a = fabs((double)out[i]);
        if (a > peak) {
            peak = a;
            kPeak = i;
        }
    }
    for (i = kImp; i < N; ++i) {
        const double a = fabs((double)out[i]);
        if (kPeak >= 0 && abs(i - kPeak) > 16 && a > second)
            second = a;
    }
    *peakIdxOut = kPeak;
    *peakValOut = peak;
    *secondValOut = second;
    {
        const int finite = all_finite(out, N);
        const int latDelta = (kPeak >= 0) ? abs(kPeak - (kImp + lat)) : 99999;
        pl_poly_engine_destroy(&eng);
        free(in);
        free(out);
        if (!finite || latDelta > 1)
            return 0;
        return lat;
    }
}

static void test_ms1_beatbox_96k(void)
{
    const double sr = 96000.0;
    const int N = 48000;
    const int blk = 128;
    int modes[2] = { 1, 2 };
    int nMod = pl_beatbox_sep_uses_nn() ? 2 : 1;
    int mi;

    printf("\n[MS1] Beatbox-Trennung + Latenz bei 96 kHz (NN=%d)\n",
           pl_beatbox_sep_uses_nn());
    check(pl_beatbox_sep_nominal_latency(sr) == 2048,
          "MS1-bb-lat", "nominal 2048 @ 96 kHz");

    for (mi = 0; mi < nMod; ++mi) {
        PL_BeatboxSep* sep = pl_beatbox_sep_create(sr, 128);
        float* in = (float*)calloc((size_t)N, sizeof(float));
        float* harm = (float*)calloc((size_t)N, sizeof(float));
        float* perc = (float*)calloc((size_t)N, sizeof(float));
        int pos, i;
        double hE, pE;
        char id[48], msg[160];

        if (sep == NULL || in == NULL || harm == NULL || perc == NULL) {
            check(0, "MS1-bb-alloc", "Allokation fehlgeschlagen");
            pl_beatbox_sep_destroy(&sep);
            free(in); free(harm); free(perc);
            continue;
        }
        pl_beatbox_sep_set_mode(sep, modes[mi]);
        for (i = 0; i < N; ++i) {
            const double t = (double)i / sr;
            in[i] = (float)(0.25 * sin(2.0 * MS_PI * 220.0 * t)
                          + 0.12 * sin(2.0 * MS_PI * 660.0 * t));
        }
        for (pos = 0; pos + blk <= N; pos += blk)
            pl_beatbox_sep_process(sep, in + pos, harm + pos, perc + pos, blk);
        hE = rms_slice(harm, N / 4, N);
        pE = rms_slice(perc, N / 4, N);

        /* Broadband-Impulse: percussiv. */
        pl_beatbox_sep_reset(sep);
        memset(in, 0, (size_t)N * sizeof(float));
        for (pos = 8000; pos < 36000; pos += 8000) {
            unsigned rng = 0x1234567u + (unsigned)pos;
            for (i = 0; i < 96 && pos + i < N; ++i) {
                rng = rng * 1664525u + 1013904223u;
                in[pos + i] = ((rng & 0x80000000u) ? 0.6f : -0.6f);
            }
        }
        for (pos = 0; pos + blk <= N; pos += blk)
            pl_beatbox_sep_process(sep, in + pos, harm + pos, perc + pos, blk);
        {
            const double pImp = rms_slice(perc, 7000, N);
            const double hImp = rms_slice(harm, 7000, N);
            snprintf(id, sizeof(id), "MS1-bb-mode%d", modes[mi]);
            snprintf(msg, sizeof(msg),
                     "harm>perc=%.4f/%.4f percImp>harmImp=%.4f/%.4f",
                     hE, pE, pImp, hImp);
            check(all_finite(harm, N) && all_finite(perc, N)
                  && hE > 1.5 * pE && pImp > 1.2 * hImp, id, msg);
        }
        pl_beatbox_sep_destroy(&sep);
        free(in); free(harm); free(perc);
    }

    /* Exakte Latenz ueber die Poly-Engine bei 96 kHz (Nativ + NN). */
    {
        static const int bbu[2] = { 1, 2 };
        static const char* bbuNames[2] = { "MS1-bb-latN", "MS1-bb-latNN" };
        int j;
        const int cnt = pl_beatbox_sep_uses_nn() ? 2 : 1;
        for (j = 0; j < cnt; ++j) {
            int pk = -1;
            double pv = 0.0, sv = 0.0;
            const int lat = engine_impulse_peak(sr, PL_VOICE_MOTOR_WSOLA,
                                                bbu[j], 0, &pk, &pv, &sv);
            char msg[128];
            const int expected = 4096 + lat;
            snprintf(msg, sizeof(msg), "lat=%d peak=%d exp=%d peakVal=%.3f",
                     lat, pk, expected, pv);
            check(lat > 0 && pk >= 0 && abs(pk - expected) <= 1 && pv > 0.1,
                  bbuNames[j], msg);
        }
    }
}

static double voicechar_breath_db(double sr)
{
    const int blk = 4096;
    const int n = ((int)(sr * 0.5) / blk) * blk;
    const int Nfft = 4096;
    PL_VoiceChar vcA, vcB;
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* a = (float*)calloc((size_t)n, sizeof(float));
    float* b = (float*)calloc((size_t)n, sizeof(float));
    int pos, i;
    double sum = 0.0;

    if (in == NULL || a == NULL || b == NULL) {
        free(in); free(a); free(b);
        return -200.0;
    }
    make_sine(in, n, sr, 200.0, 0.05);
    memcpy(a, in, (size_t)n * sizeof(float));
    memcpy(b, in, (size_t)n * sizeof(float));
    pl_voice_char_prepare(&vcA, 0, sr);
    pl_voice_char_prepare(&vcB, 0, sr);
    for (pos = 0; pos + blk <= n; pos += blk) {
        pl_voice_char_process(&vcA, a + pos, blk, 1.0f, 500.0f, 1, 1,
                              0.0f, 0.8f, 0.0f);
        pl_voice_char_process(&vcB, b + pos, blk, 1.0f, 500.0f, 1, 1,
                              0.0f, 0.0f, 0.0f);
    }
    /* Der Unterschied beider Laeufe isoliert das Hauchrauschen exakt
     * (gleicher PRNG-Zugriff, gleiche Huellkurve, nur die Hauchstaerke
     * unterscheidet sich). Gesamt-RMS ueber das letzte Fenster. */
    for (i = n - Nfft; i < n; ++i) {
        const double d = (double)a[i] - (double)b[i];
        sum += d * d;
    }
    free(in); free(a); free(b);
    if (sum <= 0.0)
        return -200.0;
    return 20.0 * log10(sqrt(sum / (double)Nfft) + 1e-30);
}

static void test_ms1_voice_char_breath(void)
{
    const double d48 = voicechar_breath_db(48000.0);
    const double d96 = voicechar_breath_db(96000.0);
    const double diff = fabs(d96 - d48);
    char msg[128];

    printf("\n[MS1] Voice-Character-Hauch 96 vs 48 kHz\n");
    snprintf(msg, sizeof(msg), "48k=%.2f dB 96k=%.2f dB diff=%.2f dB",
             d48, d96, diff);
    check(d48 > -90.0 && d96 > -90.0 && diff <= 1.5,
          "MS1-vc-breath", msg);
}

/* ========================================================================= */
/*   MS2: Leises 3200-Hz-Pfeifen ueber alle Raten                            */
/* ========================================================================= */

static void test_ms2_whistle(void)
{
    static const double srs[4] = { 44100.0, 48000.0, 88200.0, 96000.0 };
    int si;

    printf("\n[MS2] Leises 3200-Hz-Pfeifen (Pitch Max 4000)\n");
    for (si = 0; si < 4; ++si) {
        const double sr = srs[si];
        const int blk = 256;
        const int total = (int)(sr * 0.6);
        PL_PitchDetector* d = pl_pitch_detect_create();
        float* in = (float*)calloc((size_t)total, sizeof(float));
        int pos, voicedCount = 0;
        float lastF0 = 0.0f;
        char id[48], msg[160];

        if (d == NULL || in == NULL) {
            pl_pitch_detect_destroy(&d);
            free(in);
            check(0, "MS2-alloc", "Allokation fehlgeschlagen");
            continue;
        }
        make_sine(in, total, sr, 3200.0, sqrt(2.0) * 0.0316228);
        pl_pitch_detect_setMaxHz(d, 4000.0f);
        pl_pitch_detect_setRmsGateDb(d, -42.0f);
        pl_pitch_detect_prepare(d, sr);

        for (pos = 0; pos < total; pos += blk) {
            int n = total - pos;
            PL_PitchResult res;
            int fp = 0;
            memset(&res, 0, sizeof(res));
            if (n > blk)
                n = blk;
            if (pl_pitch_detect_process(d, in + pos, n, &res, &fp) > 0) {
                if (res.voiced && res.f0 > 0.0f) {
                    voicedCount++;
                    lastF0 = res.f0;
                }
            }
        }
        {
            const double cents = (lastF0 > 0.0f)
                ? 1200.0 * log2((double)lastF0 / 3200.0) : 9999.0;
            snprintf(id, sizeof(id), "MS2-%.1fk", sr / 1000.0);
            snprintf(msg, sizeof(msg),
                     "voicedFrames=%d f0=%.2f Hz cents=%+.1f",
                     voicedCount, (double)lastF0, cents);
            check(voicedCount > 0 && fabs(cents) <= 15.0, id, msg);
        }
        pl_pitch_detect_destroy(&d);
        free(in);
    }
}

/* ========================================================================= */
/*   MS3: Blockgroessen-Invarianz, Jitter, PSync                              */
/* ========================================================================= */

static void pump_engine(PL_PolyEngine* eng, int total, int block)
{
    const int maxBlk = 512;
    float sinBuf[512];
    int pos, i;

    if (block > maxBlk)
        block = maxBlk;
    for (i = 0; i < maxBlk; ++i)
        sinBuf[i] = (float)(0.25 * sin(2.0 * MS_PI * 220.0 * (double)i
                                        / 48000.0));
    for (pos = 0; pos < total; pos += block) {
        const float* pin[1];
        float* pout[1];
        int n = total - pos;
        if (n > block)
            n = block;
        pin[0] = sinBuf;
        pout[0] = sinBuf;
        pl_poly_engine_process(eng, pin, pout, 1, n);
    }
}

static int ms3_engine_sequence(int block, float* fInitOut, float* fRejOut,
                               float* fAccOut, float* fPRejOut,
                               float* fPResetOut)
{
    PL_PolyEngine* eng = pl_poly_engine_create();
    float local[512];
    int v;
    int ok = 1;

    if (eng == NULL)
        return 0;
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_PSOLA);
    pl_poly_engine_set_max_voices(eng, 1);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_SNAP_TO_NOTE);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_prepare(eng, 48000.0, 1, block);
    v = pl_poly_engine_note_on(eng, 69, 100);
    if (v < 0)
        v = 0;
    pl_poly_engine_set_detected_f0_ex(eng, 110.0f, 1, 1);
    pump_engine(eng, 1024, block);
    *fInitOut = pl_poly_engine_voice_smoothed_factor(eng, v);

    /* 1-Frame-Oktav-Glitch: verworfen. */
    pl_poly_engine_set_detected_f0_ex(eng, 220.0f, 1, 0);
    pump_engine(eng, 1024, block);
    *fRejOut = pl_poly_engine_voice_smoothed_factor(eng, v);

    /* Zweiter Frame bestaetigt den Sprung. */
    pl_poly_engine_set_detected_f0_ex(eng, 220.0f, 1, 0);
    pump_engine(eng, 1024, block);
    *fAccOut = pl_poly_engine_voice_smoothed_factor(eng, v);

    /* Zurueck auf 110 Hz mit Onset (Oktavschutz sofort umgangen). */
    pl_poly_engine_set_detected_f0_ex(eng, 110.0f, 1, 1);
    pump_engine(eng, 1024, block);

    /* Nach 1 unvoiced-Frame ist heldDetF0 noch aktiv -> 220 Hz verworfen. */
    pl_poly_engine_set_detected_f0_ex(eng, 0.0f, 0, 0);
    pl_poly_engine_set_detected_f0_ex(eng, 220.0f, 1, 0);
    pump_engine(eng, 1024, block);
    *fPRejOut = pl_poly_engine_voice_smoothed_factor(eng, v);

    /* Zwei unvoiced-Frames (2 = 10,7 ms) setzen heldDetF0 zurueck; der
     * naechste 220-Hz-Frame wird sofort uebernommen. Der verworfene
     * Oktav-Glitch zuvor hat unvoicedRun wieder auf 0 gesetzt. */
    pl_poly_engine_set_detected_f0_ex(eng, 0.0f, 0, 0);
    pl_poly_engine_set_detected_f0_ex(eng, 0.0f, 0, 0);
    pl_poly_engine_set_detected_f0_ex(eng, 220.0f, 1, 0);
    pump_engine(eng, 1024, block);
    *fPResetOut = pl_poly_engine_voice_smoothed_factor(eng, v);

    if (!(*fInitOut > 3.4f && *fInitOut < 4.6f))
        ok = 0;
    if (!(*fRejOut > 3.2f))
        ok = 0;
    if (!(*fAccOut > 1.6f && *fAccOut < 2.5f))
        ok = 0;
    if (!(fabsf(*fPRejOut - 2.0f) > 0.3f))
        ok = 0;
    if (!(*fPResetOut > 1.6f && *fPResetOut < 2.5f))
        ok = 0;
    (void)local;
    pl_poly_engine_destroy(&eng);
    return ok;
}

static int detector_frame_total(double sr, int block)
{
    const int blk = block;
    const int total = 51200; /* Vielfaches von 32,64,128,512 */
    PL_PitchDetector* d = pl_pitch_detect_create();
    float* in = (float*)calloc((size_t)total, sizeof(float));
    int pos, frames = 0;

    if (d == NULL || in == NULL) {
        pl_pitch_detect_destroy(&d);
        free(in);
        return -1;
    }
    make_sine(in, total, sr, 220.0, 0.3);
    pl_pitch_detect_prepare(d, sr);
    for (pos = 0; pos < total; pos += blk) {
        int n = total - pos;
        if (n > blk)
            n = blk;
        frames += pl_pitch_detect_process(d, in + pos, n, NULL, NULL);
    }
    pl_pitch_detect_destroy(&d);
    free(in);
    return frames;
}

static double jitter_instance_rms(const int* pattern, int patN, int total,
                                  int maxBlock, int* finiteOut, int* violOut)
{
    PL_ParamBlock pb;
    PL_Instance* inst;
    PL_MidiInEvent ev = {0};

    PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
    float* in = (float*)calloc((size_t)total, sizeof(float));
    float* out = (float*)calloc((size_t)total, sizeof(float));
    int pos = 0, k = 0, nOut = 0, finite = 1;
    double rms;

    default_params(&pb);
    pb.value[PL_PARAM_PITCH_SOURCE] = (float)PL_SRC_MIDI_POLY;
    pb.value[PL_PARAM_PITCH_REFERENCE] = (float)PL_POLY_REF_SNAP_TO_NOTE;
    pb.value[PL_PARAM_DRY_WET] = 100.0f;
    pb.value[PL_PARAM_MAX_VOICES] = 1.0f;
    pb.value[PL_PARAM_VOICE_UNISON] = 0.0f;
    inst = pl_instance_create();
    if (inst == NULL || in == NULL || out == NULL
        || pl_instance_prepare(inst, 48000.0, maxBlock, 1, 1, &pb) != 0) {
        pl_instance_destroy(&inst);
        free(in); free(out);
        if (finiteOut) *finiteOut = 0;
        if (violOut) *violOut = 1;
        return 0.0;
    }
    pl_instance_service(inst);
    pl_instance_service(inst);
    make_vowel(in, total, 48000.0, 110.0, 0.4);
    memset(&ev, 0, sizeof(ev));
    ev.sampleOffset = 0;
    ev.type = PL_MIDIIN_NOTE_ON;
    ev.channel = 1;
    ev.note = 69;
    ev.velocity = 100;

    pl_rt_guard_reset();
    while (pos < total) {
        int n = pattern[k % patN];
        const float* inp[1];
        float* outp[1];
        if (n > total - pos)
            n = total - pos;
        inp[0] = in + pos;
        outp[0] = out + pos;
        pl_rt_guard_enter("MS3 jitter");
        pl_instance_begin_block(inst, &pb);
        pl_instance_process(inst, inp, outp, 1, 1, n,
                            (pos == 0) ? &ev : NULL, (pos == 0) ? 1 : 0,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);
        pl_rt_guard_exit();
        pos += n;
        k++;
    }
    if (!all_finite(out, total))
        finite = 0;
    rms = rms_slice(out, total / 2, total);
    if (finiteOut) *finiteOut = finite;
    if (violOut) *violOut = pl_rt_guard_violation_count();
    pl_instance_destroy(&inst);
    free(in);
    free(out);
    return rms;
}

static void test_ms3_block_invariance(void)
{
    static const int blocks[4] = { 32, 64, 128, 512 };
    int bi;

    printf("\n[MS3] Detektor-Frames, Oktavschutz/Pausen-Reset, Jitter\n");
    {
        int refFrames = -1;
        int allEqual = 1;
        int f0 = 0;
        for (bi = 0; bi < 4; ++bi) {
            int f = detector_frame_total(48000.0, blocks[bi]);
            if (bi == 0)
                refFrames = f;
            if (f <= 0 || f != refFrames)
                allEqual = 0;
            if (bi == 0)
                f0 = f;
        }
        {
            char msg[96];
            snprintf(msg, sizeof(msg), "frames=%d ueber 32/64/128/512",
                     f0);
            check(allEqual, "MS3-det-frames", msg);
        }
    }

    for (bi = 0; bi < 4; ++bi) {
        float fI = 0.0f, fR = 0.0f, fA = 0.0f, fPR = 0.0f, fPS = 0.0f;
        const int ok = ms3_engine_sequence(blocks[bi], &fI, &fR, &fA,
                                           &fPR, &fPS);
        char id[48], msg[192];
        snprintf(id, sizeof(id), "MS3-oct-b%d", blocks[bi]);
        snprintf(msg, sizeof(msg),
                 "init=%.2f glitch1=%.2f glitch2=%.2f pause1=%.2f reset2=%.2f",
                 (double)fI, (double)fR, (double)fA, (double)fPR,
                 (double)fPS);
        check(ok, id, msg);
    }

    {
        static const int jitter[6] = { 33, 127, 64, 512, 17, 256 };
        const int fixed[1] = { 128 };
        int finJ = 0, violJ = 0, finF = 0, violF = 0;
        const int total = 24000;
        const double rJ = jitter_instance_rms(jitter, 6, total, 512,
                                              &finJ, &violJ);
        const double rF = jitter_instance_rms(fixed, 1, total, 512,
                                              &finF, &violF);
        const double rel = (rF > 0.0) ? fabs(rJ - rF) / rF : 1.0;
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "rmsJ=%.4f rmsFix=%.4f rel=%.3f fin=%d/%d viol=%d/%d",
                 rJ, rF, rel, finJ, finF, violJ, violF);
        check(finJ && finF && violJ == 0 && violF == 0
              && rF > 0.01 && rel <= 0.15,
              "MS3-jitter", msg);
    }
}

static void test_ms3_psync(void)
{
    const double sr = 48000.0;
    const int maxBlock = 128;

    printf("\n[MS3] PL_Psync Stereo-Symmetrie und Chunking\n");
    {
        const int total = 12800; /* 100 Bloecke a 128 */
        PL_Psync* p = pl_psync_create(2, sr, maxBlock, 20);
        float* in = (float*)calloc((size_t)total, sizeof(float));
        float* oL = (float*)calloc((size_t)total, sizeof(float));
        float* oR = (float*)calloc((size_t)total, sizeof(float));
        int pos, b = 0, fftBefore = 0, fftAfter = 0;
        double maxDiff = 0.0;
        int finite = 1;

        if (p == NULL || in == NULL || oL == NULL || oR == NULL) {
            check(0, "MS3-psync-alloc", "Allokation fehlgeschlagen");
            pl_psync_destroy(&p);
            free(in); free(oL); free(oR);
        } else {
            make_sine(in, total, sr, 220.0, 0.3);
            pl_psync_reset(p);
            pl_psync_set_glide_ms(p, 0.0f);
            pl_psync_set_period(p, 400.0f);
            for (pos = 0; pos + maxBlock <= total; pos += maxBlock, ++b) {
                const float* ip[2];
                float* op[2];
                int i;
                if (b == 8)
                    pl_psync_set_period(p, 100.0f);
                if (b == 8)
                    fftBefore = pl_psync_fft_size(p);
                ip[0] = in + pos;
                ip[1] = in + pos;
                op[0] = oL + pos;
                op[1] = oR + pos;
                pl_psync_process(p, ip, op, 2, maxBlock);
                for (i = 0; i < maxBlock; ++i) {
                    const double d = fabs((double)oL[pos + i]
                                          - (double)oR[pos + i]);
                    if (d > maxDiff)
                        maxDiff = d;
                }
                if (b > 20)
                    fftAfter = pl_psync_fft_size(p);
            }
            if (!all_finite(oL, total) || !all_finite(oR, total))
                finite = 0;
            {
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "max|L-R|=%.3g fftBefore=%d fftAfter=%d tailRms=%.4f",
                         maxDiff, fftBefore, fftAfter,
                         rms_slice(oL, total - 512, total));
                check(finite && maxDiff < 1.0e-6
                      && rms_slice(oL, total - 512, total) > 0.01
                      && fftBefore != fftAfter,
                      "MS3-psync-stereo", msg);
            }
            pl_psync_destroy(&p);
            free(in); free(oL); free(oR);
        }
    }

    {
        const int total = 6656;
        const int preBlocks = 48;
        const int chunk = maxBlock * 4;
        PL_Psync* pa = pl_psync_create(1, sr, maxBlock, 40);
        PL_Psync* pb = pl_psync_create(1, sr, maxBlock, 40);
        float* in = (float*)calloc((size_t)total, sizeof(float));
        float* oa = (float*)calloc((size_t)total, sizeof(float));
        float* ob = (float*)calloc((size_t)total, sizeof(float));
        int pos, i;
        double maxDiff = 0.0;
        int finite = 1;

        if (pa == NULL || pb == NULL || in == NULL || oa == NULL
            || ob == NULL) {
            check(0, "MS3-psync-chunk-alloc", "Allokation fehlgeschlagen");
        } else {
            make_sine(in, total, sr, 220.0, 0.3);
            pl_psync_reset(pa);
            pl_psync_reset(pb);
            pl_psync_set_glide_ms(pa, 0.0f);
            pl_psync_set_glide_ms(pb, 0.0f);
            pl_psync_set_period(pa, 218.0f);
            pl_psync_set_period(pb, 218.0f);
            for (i = 0; i < preBlocks; ++i) {
                const float* ip[1];
                float* o1[1];
                float* o2[1];
                ip[0] = in + i * maxBlock;
                o1[0] = oa + i * maxBlock;
                o2[0] = ob + i * maxBlock;
                pl_psync_process(pa, ip, o1, 1, maxBlock);
                pl_psync_process(pb, ip, o2, 1, maxBlock);
            }
            pos = preBlocks * maxBlock;
            for (i = 0; i < 4; ++i) {
                const float* ip[1];
                float* op[1];
                ip[0] = in + pos + i * maxBlock;
                op[0] = oa + pos + i * maxBlock;
                pl_psync_process(pa, ip, op, 1, maxBlock);
            }
            {
                const float* ip[1];
                float* op[1];
                ip[0] = in + pos;
                op[0] = ob + pos;
                pl_psync_process(pb, ip, op, 1, chunk);
            }
            for (i = 0; i < chunk && pos + i < total; ++i) {
                const double d = fabs((double)oa[pos + i]
                                      - (double)ob[pos + i]);
                if (d > maxDiff)
                    maxDiff = d;
            }
            if (!all_finite(oa, total) || !all_finite(ob, total))
                finite = 0;
            {
                char msg[160];
                snprintf(msg, sizeof(msg),
                         "maxDiff=%.3g tailRms=%.4f finite=%d",
                         maxDiff, rms_slice(ob, total - 512, total), finite);
                check(finite && maxDiff < 1.0e-6
                      && rms_slice(ob, total - 512, total) > 0.01,
                      "MS3-psync-chunk", msg);
            }
        }
        pl_psync_destroy(&pa);
        pl_psync_destroy(&pb);
        free(in); free(oa); free(ob);
    }
}

/* ========================================================================= */
/*   MS4: Click-freie Grenzfaelle                                            */
/* ========================================================================= */

static void test_ms4_transient_bypass(void)
{
    const int sr = 48000;
    const int blk = 128;
    PL_TransientBypass* tb = pl_transient_bypass_create(sr, blk);
    float in[128], raw[128], env[128];
    int i, ret;
    double prev, maxStep = 0.0;

    printf("\n[MS4] TransientBypass: delay=0 + weiches enabled-Aus\n");
    if (tb == NULL) {
        check(0, "MS4-tb-alloc", "Allokation fehlgeschlagen");
        return;
    }
    pl_transient_bypass_reset(tb);
    pl_transient_bypass_set_enabled(tb, 1);
    for (i = 0; i < blk; ++i)
        in[i] = (i & 1) ? 0.5f : -0.5f; /* breitbandiger HF-Burst */
    ret = pl_transient_bypass_push(tb, in, blk, 0, 0, raw, env);
    {
        char msg[96];
        snprintf(msg, sizeof(msg), "env[last]=%.3f ret=%d",
                 (double)env[blk - 1], ret);
        check(all_finite(env, blk) && ret == 1 && env[blk - 1] > 0.3,
              "MS4-tb-delay0", msg);
    }

    /* Zweiter Burst: env gegen 1 treiben, dann enabled -> 0 mitten im
     * Transienten; Ausblenden muss ueber die Release-Rampe laufen. */
    pl_transient_bypass_push(tb, in, blk, 0, 0, raw, env);
    pl_transient_bypass_set_enabled(tb, 0);
    memset(in, 0, sizeof(in));
    pl_transient_bypass_push(tb, in, blk, 0, 0, raw, env);
    prev = env[0];
    for (i = 1; i < blk; ++i) {
        const double d = fabs((double)env[i] - prev);
        if (d > maxStep)
            maxStep = d;
        prev = env[i];
    }
    {
        char msg[128];
        snprintf(msg, sizeof(msg),
                 "env0=%.3f envLast=%.3f maxStep=%.5f",
                 (double)env[0], (double)env[blk - 1], maxStep);
        check(all_finite(env, blk) && env[blk - 1] < env[0]
              && env[blk - 1] > 0.05 && maxStep < 0.01,
              "MS4-tb-softoff", msg);
    }
    pl_transient_bypass_destroy(&tb);
}

static void test_ms4_humanize_ramp(void)
{
    const int sr = 48000;
    const int blk = 128;
    const int voice = 15;
    const uint16_t mask = (uint16_t)(1u << voice);
    PL_Humanize* h = pl_humanize_create();
    PL_HumanizeParams p;
    float prev = 0.0f, y = 0.0f, prevOut = 0.0f;
    double maxJumpOn = 0.0, maxJumpOff = 0.0;
    long idx = 0;
    int b, i, havePrev = 0, finite = 1;
    char msg[160];

    printf("\n[MS4] Humanize-Rampe 1 -> 0 (20 ms Delay, klickfrei)\n");
    if (h == NULL || pl_humanize_prepare(h, (double)sr) != 0) {
        check(0, "MS4-hum-alloc", "Allokation fehlgeschlagen");
        pl_humanize_destroy(&h);
        return;
    }
    memset(&p, 0, sizeof(p));
    p.amount = 1.0f;
    p.timingMs = 20.0f;
    pl_humanize_set_params(h, &p);
    pl_humanize_trigger_voice(h, voice);

    for (b = 0; b < 60; ++b) {
        pl_humanize_tick_frame(h, blk, mask);
        for (i = 0; i < blk; ++i) {
            const float x = 0.4f * (float)sin(2.0 * MS_PI * 220.0
                                              * (double)idx / (double)sr);
            y = pl_humanize_process_sample(h, voice, x)
              * pl_humanize_voice_gain(h, voice);
            if (!isfinite(y))
                finite = 0;
            if (havePrev && b < 20) {
                const double d = fabs((double)y - (double)prev);
                if (d > maxJumpOn)
                    maxJumpOn = d;
            }
            if (b >= 20) { /* amount bereits 0? erst ab Block 30 */
                if (b >= 30 && havePrev) {
                    const double d = fabs((double)y - (double)prev);
                    if (d > maxJumpOff)
                        maxJumpOff = d;
                }
            }
            prev = y;
            prevOut = y;
            havePrev = 1;
            idx++;
        }
        if (b == 29) {
            p.amount = 0.0f;
            pl_humanize_set_params(h, &p);
        }
    }
    snprintf(msg, sizeof(msg),
             "maxJumpOn=%.4f maxJumpOff=%.4f active=%d finite=%d",
             maxJumpOn, maxJumpOff, pl_humanize_has_active_voice(h), finite);
    check(finite && maxJumpOn < 0.05 && maxJumpOff < 0.05
          && pl_humanize_has_active_voice(h) == 0,
          "MS4-hum-ramp", msg);
    (void)prevOut;

    /* NaN/Inf-Parameter duerfen keinen UB/NaN erzeugen. */
    p.amount = (float)NAN;
    p.timingMs = (float)INFINITY;
    p.detuneCents = (float)NAN;
    p.scoop = (float)NAN;
    p.dynamics = (float)INFINITY;
    p.formantSpreadPct = (float)NAN;
    p.retriggerMs = (float)NAN;
    p.voiceCharacterPct = (float)NAN;
    pl_humanize_set_params(h, &p);
    pl_humanize_trigger_voice(h, voice);
    pl_humanize_tick_frame(h, blk, mask);
    {
        int nanOk = 1;
        for (i = 0; i < blk; ++i) {
            const float x = 0.2f * (float)sin(0.05 * (double)i);
            const float out = pl_humanize_process_sample(h, voice, x);
            if (!isfinite(out))
                nanOk = 0;
        }
        check(nanOk, "MS4-hum-nan", "NaN/Inf-Parameter sicher");
    }
    pl_humanize_destroy(&h);
}

static void test_ms4_lpc_shared_fadeout(void)
{
    const int blk = 128;
    const double sr = 48000.0;
    const int total = blk * 300;
    PL_PolyEngine* eng = pl_poly_engine_create();
    float* in = (float*)calloc((size_t)total, sizeof(float));
    float buf[128];
    int pos, b;
    long long tBefore, tAfter, tPrev, tLast;
    int advDuring = 0, endStable = 0;
    float srcK[64], factor = 1.0f;
    int act = 0;

    printf("\n[MS4] Shared-LPC-Ausblenden Preserve -> Off\n");
    if (eng == NULL || in == NULL) {
        check(0, "MS4-lpc-alloc", "Allokation fehlgeschlagen");
        pl_poly_engine_destroy(&eng);
        free(in);
        return;
    }
    make_vowel(in, total, sr, 220.0, 0.35);
    pl_poly_engine_set_motor(eng, PL_VOICE_MOTOR_WSOLA);
    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_PRESERVE);
    pl_poly_engine_set_reference(eng, PL_POLY_REF_FIXED_A4);
    pl_poly_engine_set_glide_ms(eng, 0.0f);
    pl_poly_engine_set_max_voices(eng, 1);
    pl_poly_engine_set_dry_wet(eng, 1.0f);
    pl_poly_engine_set_gate_override(eng, PL_POLY_GATE_FORCE_OPEN);
    pl_poly_engine_prepare(eng, sr, 1, blk);
    pl_poly_engine_hold_note(eng, 69);
    pl_poly_engine_set_detected_f0(eng, 220.0f, 1);

    /* 300 Bloecke = 800 ms: Vorlauf 200 ms + Einblenden + Einschwingen. */
    for (pos = 0; pos + blk <= total; pos += blk) {
        const float* pin[1];
        float* pout[1];
        pin[0] = in + pos;
        pout[0] = buf;
        pl_poly_engine_process(eng, pin, pout, 1, blk);
    }
    pl_poly_engine_get_formant_src_diag(eng, srcK, 1, &factor, &tBefore,
                                        &act);

    pl_poly_engine_set_formant_mode(eng, SPARTA_PITCH_SHIFT_FORMANT_IGNORE);
    tPrev = tBefore;
    tLast = tBefore;
    for (b = 0; b < 30; ++b) {
        const float* pin[1];
        float* pout[1];
        pin[0] = in + ((size_t)(100 + b) * blk) % (size_t)total;
        pout[0] = buf;
        pl_poly_engine_process(eng, pin, pout, 1, blk);
        pl_poly_engine_get_formant_src_diag(eng, srcK, 1, &factor, &tAfter,
                                            &act);
        if (tAfter > tPrev) {
            advDuring++;
            endStable = 0;
        } else if (b > 16) {
            endStable++;
        }
        tPrev = tAfter;
        tLast = tAfter;
    }
    {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "tBefore=%lld advBlocks=%d tEnd=%lld stableBlocks=%d",
                 tBefore, advDuring, tLast, endStable);
        check(tBefore > 0 && advDuring >= 2 && advDuring <= 40
              && endStable >= 5,
              "MS4-lpc-fadeout", msg);
    }
    pl_poly_engine_destroy(&eng);
    free(in);
}

static void test_ms4_stereo_lpc(void)
{
    const int sr = 48000;
    const int blk = 128;
    const int blocks = 200;
    const int total = blocks * blk;
    PL_Lpc* mono = pl_lpc_create(1, sr, blk);
    PL_Lpc* st = pl_lpc_create(2, sr, blk);
    float* sig = (float*)calloc((size_t)total, sizeof(float));
    float* outM = (float*)calloc((size_t)total, sizeof(float));
    float* outS0 = (float*)calloc((size_t)total, sizeof(float));
    float* outS1 = (float*)calloc((size_t)total, sizeof(float));
    float resM[128], resS0[128], resS1[128];
    int b, okC = 1;
    double maxCoefDiff = 0.0, coefScale = 0.0;

    printf("\n[MS4] Standalone-LPC mit nChannels == 2\n");
    if (mono == NULL || st == NULL || sig == NULL || outM == NULL
        || outS0 == NULL || outS1 == NULL) {
        check(0, "MS4-stlpc-alloc", "Allokation fehlgeschlagen");
        pl_lpc_destroy(&mono);
        pl_lpc_destroy(&st);
        free(sig); free(outM); free(outS0); free(outS1);
        return;
    }
    make_vowel(sig, total, (double)sr, 110.0, 0.35);
    for (b = 0; b < blocks; ++b) {
        const float* pinM[1];
        float* presM[1];
        const float* cresM[1];
        float* poutM[1];
        const float* pinS[2];
        float* presS[2];
        const float* cresS[2];
        float* poutS[2];
        float* ch0 = (float*)calloc(128, sizeof(float));
        float* ch1 = (float*)calloc(128, sizeof(float));
        int i;
        for (i = 0; i < blk; ++i)
            ch1[i] = 2.0f * sig[b * blk + i]; /* Mono-Summe == sig */
        pinM[0] = sig + b * blk;
        presM[0] = resM;
        cresM[0] = resM;
        poutM[0] = outM + b * blk;
        pl_lpc_analyze(mono, pinM, presM, 1, blk);
        pl_lpc_synthesize(mono, cresM, poutM, 1, blk);

        pinS[0] = ch0;
        pinS[1] = ch1;
        presS[0] = resS0;
        presS[1] = resS1;
        cresS[0] = resS0;
        cresS[1] = resS1;
        poutS[0] = outS0 + b * blk;
        poutS[1] = outS1 + b * blk;
        pl_lpc_analyze(st, pinS, presS, 2, blk);
        pl_lpc_synthesize(st, cresS, poutS, 2, blk);
        free(ch0);
        free(ch1);
    }
    {
        double aM[64], aS[64];
        const int nM = pl_lpc_debug_coefs(mono, aM, 64);
        const int nS = pl_lpc_debug_coefs(st, aS, 64);
        int i;
        if (nM != 64 || nS != 64)
            okC = 0;
        for (i = 0; i < 64; ++i) {
            if (fabs(aM[i]) > coefScale)
                coefScale = fabs(aM[i]);
            if (fabs(aM[i] - aS[i]) > maxCoefDiff)
                maxCoefDiff = fabs(aM[i] - aS[i]);
        }
    }
    {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "coefMaxDiff=%.3g (scale=%.3f) rmsS1=%.4f rmsM=%.4f",
                 maxCoefDiff, coefScale,
                 rms_slice(outS1, total / 2, total),
                 rms_slice(outM, total / 2, total));
        check(okC && coefScale > 0.01 && maxCoefDiff < 1.0e-4
              && all_finite(outS0, total) && all_finite(outS1, total)
              && rms_slice(outS1, total / 2, total) > 0.01,
              "MS4-stereo-lpc", msg);
    }
    pl_lpc_destroy(&mono);
    pl_lpc_destroy(&st);
    free(sig); free(outM); free(outS0); free(outS1);
}

/* ========================================================================= */
/*   MS5: Latenz- und Alignment-Matrix                                       */
/* ========================================================================= */

static int mix_impulse_align(double sr, int latency, int* peakIdxOut)
{
    const int N = latency + 2048;
    PL_Mix* m = pl_mix_create();
    int i, pk = -1;
    double peak = -1.0, other = 0.0;

    if (m == NULL)
        return 0;
    pl_mix_prepare(m, sr, 1, 128, latency);
    pl_mix_set_dry_wet(m, 0.5f);
    pl_mix_reset(m);
    for (i = 0; i < N; ++i) {
        const float dry = (i == 0) ? 0.4f : 0.0f;
        const float wet = (i == latency) ? 0.4f : 0.0f;
        float y;
        pl_mix_push(m, dry);
        pl_mix_tick(m, 1);
        y = pl_mix_mix_ch(m, 0, wet);
        if (fabs((double)y) > peak) {
            peak = fabs((double)y);
            pk = i;
        }
    }
    (void)other;
    pl_mix_destroy(&m);
    *peakIdxOut = pk;
    return (pk >= 0 && abs(pk - latency) <= 1 && peak > 0.2) ? 1 : 0;
}

static int mix_second_peak(double sr, int latency)
{
    const int N = latency + 1024;
    PL_Mix* m = pl_mix_create();
    float* buf = (float*)calloc((size_t)N, sizeof(float));
    int i;
    double peak = 0.0;

    if (m == NULL || buf == NULL) {
        pl_mix_destroy(&m);
        free(buf);
        return 0;
    }
    pl_mix_prepare(m, sr, 1, 128, latency);
    pl_mix_set_dry_wet(m, 0.5f);
    pl_mix_reset(m);
    for (i = 0; i < N; ++i) {
        pl_mix_push(m, (i == 0) ? 0.4f : 0.0f);
        pl_mix_tick(m, 1);
        buf[i] = pl_mix_mix_ch(m, 0, (i == latency) ? 0.4f : 0.0f);
        if (fabs((double)buf[i]) > peak)
            peak = fabs((double)buf[i]);
    }
    {
        double other = 0.0;
        for (i = 0; i < N; ++i) {
            if (abs(i - latency) > 2 && fabs((double)buf[i]) > other)
                other = fabs((double)buf[i]);
        }
        pl_mix_destroy(&m);
        free(buf);
        return (peak > 0.2 && other < 0.05 * peak) ? 1 : 0;
    }
}

static void test_ms5_mix_alignment(void)
{
    static const double srs[4] = { 44100.0, 48000.0, 88200.0, 96000.0 };
    int i;

    printf("\n[MS5] pl_mix Dry/Wet-Impulsausrichtung\n");
    for (i = 0; i < 4; ++i) {
        const double sr = srs[i];
        const int lat = 128 + 16384
            + pl_beatbox_sep_nominal_latency(sr)
            + pl_lpc_lookahead_samples(sr);
        int pk = -1;
        const int ok = mix_impulse_align(sr, lat, &pk)
                     && mix_second_peak(sr, lat);
        char id[48], msg[128];
        snprintf(id, sizeof(id), "MS5-mix-%.1fk", sr / 1000.0);
        snprintf(msg, sizeof(msg), "lat=%d peak=%d", lat, pk);
        check(ok, id, msg);
    }
    {
        static const double psr[2] = { 48000.0, 96000.0 };
        int j;
        for (j = 0; j < 2; ++j) {
            const int lat = pl_psync_nominal_latency(200, psr[j]);
            int pk = -1;
            const int ok = mix_impulse_align(psr[j], lat, &pk)
                         && mix_second_peak(psr[j], lat);
            char id[48], msg[128];
            snprintf(id, sizeof(id), "MS5-mix-psync-%.1fk", psr[j] / 1000.0);
            snprintf(msg, sizeof(msg), "lat=%d peak=%d (>16512)", lat, pk);
            check(ok && lat > 16512, id, msg);
        }
    }
}

static void test_ms5_wsola_beatbox_lookahead(void)
{
    static const double srs[2] = { 48000.0, 96000.0 };
    int i;

    printf("\n[MS5] WSOLA + Beatbox + Formant-Lookahead (Impuls)\n");
    for (i = 0; i < 2; ++i) {
        const double sr = srs[i];
        int pk = -1;
        double pv = 0.0, sv = 0.0;
        const int lat = engine_impulse_peak(sr, PL_VOICE_MOTOR_WSOLA, 1, 1,
                                            &pk, &pv, &sv);
        const int expected = 4096 + lat;
        char id[48], msg[160];
        snprintf(id, sizeof(id), "MS5-wsola-bb-la-%.0fk", sr / 1000.0);
        snprintf(msg, sizeof(msg),
                 "lat=%d peak=%d exp=%d peakVal=%.3f second=%.3f",
                 lat, pk, expected, pv, sv);
        check(lat > 0 && pk >= 0 && abs(pk - expected) <= 1
              && pv > 0.1 && sv < 0.35 * pv,
              id, msg);
    }
}

int main(void)
{
    printf("multi_sr_block_test: Start (Audit Paket C8, MS1..MS5)\n");
    test_ms1_multi_sr_matrix();
    test_ms1_cepstrum_96k();
    test_ms1_formant_nn_fallback_96k();
    test_ms1_beatbox_96k();
    test_ms1_voice_char_breath();
    test_ms2_whistle();
    test_ms3_block_invariance();
    test_ms3_psync();
    test_ms4_transient_bypass();
    test_ms4_humanize_ramp();
    test_ms4_lpc_shared_fadeout();
    test_ms4_stereo_lpc();
    test_ms5_mix_alignment();
    test_ms5_wsola_beatbox_lookahead();
    printf("%s (%d Fehler)\n",
           (g_fail == 0) ? "MS1..MS5 BESTANDEN" : "FEHLER", g_fail);
    return (g_fail == 0) ? 0 : 1;
}
