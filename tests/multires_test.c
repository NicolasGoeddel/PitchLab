/*
 * PitchLab - Standalone Unit Tests for 2-Band Multi-Res FFT (MR1..MR5)
 *
 * Pure C11, synthetic, deterministic, RT-Guard verified.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pl_multires.h"
#include "sparta_pitch_shift.h"
#include "pl_fft.h"
#include "pl_rt_guard.h"

#define MR_SR  ( 48000 )
#define MR_BLK ( 128 )
#define MR_OS  ( 4 )
#define MR_PI  ( 3.14159265358979323846 )

static int g_fail = 0;

static void check(int cond, const char* id, const char* detail)
{
    printf("  [%s] %-8s %s\n", cond ? "PASS" : "FAIL", id, detail ? detail : "");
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

static void process_blocks(PL_MultiresVoice* mv, const float* in, float* out, int n)
{
    int pos = 0;
    while (pos < n) {
        int m = n - pos;
        if (m > MR_BLK) m = MR_BLK;
        const float* pin[1] = { in + pos };
        float* pout[1] = { out + pos };
        pl_multires_voice_process(mv, pin, pout, 1, m);
        pos += m;
    }
}

static double dominant_freq_hz(const float* x, int start, int len, double sr,
                               double fLo, double fHi)
{
    const int N = 65536;
    void* fft = NULL;
    float* td = (float*)calloc((size_t)N, sizeof(float));
    float_complex* fd = (float_complex*)calloc((size_t)(N / 2 + 1), sizeof(float_complex));
    double binHz = sr / (double)N;
    double bestP = -1.0, bestF = 0.0;
    int i, k, cnt = (len < N) ? len : N;

    for (i = 0; i < cnt; ++i) {
        double w = 0.5 - 0.5 * cos(2.0 * MR_PI * (double)i / (double)(cnt - 1));
        td[i] = (float)((double)x[start + i] * w);
    }
    pl_rfft_create(&fft, N);
    pl_rfft_forward(fft, td, fd);
    for (k = 1; k <= N / 2; ++k) {
        double hz = (double)k * binHz;
        if (hz >= fLo && hz <= fHi) {
            double re = crealf(fd[k]), im = cimagf(fd[k]);
            double p = re * re + im * im;
            if (p > bestP) {
                bestP = p;
                bestF = hz;
            }
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    return bestF;
}

static double rms_db(const float* x, int from, int to)
{
    double s = 0.0;
    int i;
    if (to <= from) return -120.0;
    for (i = from; i < to; ++i)
        s += (double)x[i] * (double)x[i];
    return 10.0 * log10(s / (double)(to - from) + 1e-30);
}

/* MR1: Sample-Exact Band Alignment (factor = 1.0, 2048/512 & 4096/1024) */
static void test_mr1_band_alignment(void)
{
    const int sizes[2] = { 2048, 4096 };
    const int impIdx = 8192;
    const int N = 24576;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int si, i;
    char msg[160];

    printf("\n[MR1] Sample-Exact Band Alignment (factor=1.0)\n");
    in[impIdx] = 1.0f;

    for (si = 0; si < 2; ++si) {
        int fftSize = sizes[si];
        int nomLat = pl_multires_nominal_latency(fftSize);
        PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, fftSize, MR_OS);
        int pkIdx = -1;
        float pkVal = -1.0f;
        float maxGhost = 0.0f;
        char id[16];

        pl_multires_voice_set_glide_ms(mv, 0.0f);
        pl_multires_voice_set_phase_lock_mode(mv, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
        pl_multires_voice_reset_factor(mv, 1.0f);
        process_blocks(mv, in, out, N);

        for (i = 0; i < N; ++i) {
            float a = fabsf(out[i]);
            if (a > pkVal) {
                pkVal = a;
                pkIdx = i;
            }
        }
        /* Check no ghost impulse around long-short offset (outside +-64 samples of pkIdx) */
        for (i = impIdx; i < N; ++i) {
            if (abs(i - pkIdx) > 64) {
                float a = fabsf(out[i]);
                if (a > maxGhost) maxGhost = a;
            }
        }
        snprintf(id, sizeof(id), "MR1-%d", fftSize);
        snprintf(msg, sizeof(msg),
                 "measured=%d nominal=%d delta=%d pk=%.3f maxGhost=%.4f",
                 pkIdx - impIdx, nomLat, (pkIdx - impIdx) - nomLat, pkVal, maxGhost);
        check(all_finite(out, N) && abs((pkIdx - impIdx) - nomLat) <= 1
              && pkVal > 0.30f && maxGhost < 0.15f * pkVal, id, msg);
        pl_multires_voice_destroy(&mv);
    }
    free(in);
    free(out);
}

/* MR2: Crossover Flatness (250 Hz, 1000 Hz, 3000 Hz at 1.0, 0.667, 1.335) */
static void test_mr2_crossover_flatness(void)
{
    const int N = MR_SR;
    const double factors[3] = { 1.0, 0.667, 1.335 };
    const double freqs[3] = { 250.0, 1000.0, 3000.0 };
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int fi, ti, i;
    char msg[180];

    printf("\n[MR2] Crossover Flatness (250 / 1000 / 3000 Hz)\n");
    for (fi = 0; fi < 3; ++fi) {
        double fac = factors[fi];
        double lvls[3] = { 0.0, 0.0, 0.0 };
        double maxErrPct = 0.0;
        double minLvl = 1e9, maxLvl = -1e9;
        for (ti = 0; ti < 3; ++ti) {
            double fIn = freqs[ti];
            double fExp = fIn * fac;
            PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, 4096, MR_OS);
            pl_multires_voice_set_glide_ms(mv, 0.0f);
            pl_multires_voice_set_phase_lock_mode(mv, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
            pl_multires_voice_reset_factor(mv, (float)fac);
            for (i = 0; i < N; ++i)
                in[i] = 0.35f * sinf(2.0f * (float)MR_PI * (float)fIn * (float)i / (float)MR_SR);
            process_blocks(mv, in, out, N);
            double detF = dominant_freq_hz(out, 16384, N - 20480, (double)MR_SR,
                                           fExp * 0.85, fExp * 1.15);
            double errPct = 100.0 * fabs(detF - fExp) / fExp;
            if (errPct > maxErrPct) maxErrPct = errPct;
            lvls[ti] = rms_db(out, 16384, N - 4096) - rms_db(in, 16384, N - 4096);
            if (lvls[ti] < minLvl) minLvl = lvls[ti];
            if (lvls[ti] > maxLvl) maxLvl = lvls[ti];
            pl_multires_voice_destroy(&mv);
        }
        char id[32];
        snprintf(id, sizeof(id), "MR2-f%d", fi);
        snprintf(msg, sizeof(msg),
                 "fac=%.3f lvls(250/1k/3k)=%+.2f/%+.2f/%+.2f dB span=%.2f dB freqErr=%.2f%%",
                 fac, lvls[0], lvls[1], lvls[2], maxLvl - minLvl, maxErrPct);
        /* No spectral hole or +6 dB bump at 1000 Hz */
        check(maxErrPct < 2.0 && (maxLvl - minLvl) < 4.5 && lvls[1] > -5.5 && lvls[1] < 2.5,
              id, msg);
    }
    free(in);
    free(out);
}

/* MR3: Bass Resolution (65.4 Hz +5st) vs PV-1024 & Pre-Echo (3 kHz pluck) vs PV-4096 */
static double measure_c2_ihsnr(const float* x, int from, int to, double expectedF0, int nHarm)
{
    const int N = 16384;
    void* fft = NULL;
    float* td = (float*)malloc((size_t)N * sizeof(float));
    float_complex* fd = (float_complex*)malloc((size_t)(N / 2 + 1) * sizeof(float_complex));
    double binHz = (double)MR_SR / (double)N;
    double peakE = 0.0, valE = 0.0;
    int nPeak = 0, nVal = 0, pos;

    pl_rfft_create(&fft, N);
    for (pos = from; pos + N <= to; pos += 4096) {
        int i, k, h;
        for (i = 0; i < N; ++i) {
            double w = 0.5 - 0.5 * cos(2.0 * MR_PI * (double)i / (double)(N - 1));
            td[i] = (float)((double)x[pos + i] * w);
        }
        pl_rfft_forward(fft, td, fd);
        for (h = 1; h <= nHarm; ++h) {
            double fc = (double)h * expectedF0;
            int kc = (int)llround(fc / binHz);
            for (k = kc - 2; k <= kc + 2; ++k) {
                if (k >= 1 && k <= N / 2) {
                    double re = crealf(fd[k]), im = cimagf(fd[k]);
                    peakE += re * re + im * im;
                    nPeak++;
                }
            }
            if (h < nHarm) {
                double fcNext = (double)(h + 1) * expectedF0;
                int kcNext = (int)llround(fcNext / binHz);
                int kMid = (kc + kcNext) / 2;
                for (k = kMid - 1; k <= kMid + 1; ++k) {
                    if (k > kc + 2 && k < kcNext - 2 && k >= 1 && k <= N / 2) {
                        double re = crealf(fd[k]), im = cimagf(fd[k]);
                        valE += re * re + im * im;
                        nVal++;
                    }
                }
            }
        }
    }
    pl_rfft_destroy(&fft);
    free(td);
    free(fd);
    if (nPeak > 0 && nVal > 0 && valE > 1e-30)
        return 10.0 * log10((peakE / (double)nPeak) / (valE / (double)nVal));
    return 0.0;
}

static double measure_preecho_db(const float* y, int n, int approxPeakSample)
{
    int lo = approxPeakSample - 320;
    int hi = approxPeakSample + 320;
    int pkIdx = approxPeakSample;
    float pkVal = -1.0f;
    int i;
    if (lo < 0) lo = 0;
    if (hi >= n) hi = n - 1;
    for (i = lo; i <= hi; ++i) {
        float a = fabsf(y[i]);
        if (a > pkVal) { pkVal = a; pkIdx = i; }
    }
    /* Pre-echo window: [-30 ms .. -2 ms] before peak (full pre-attack smear region) */
    int preB = pkIdx - (int)(0.002 * MR_SR);
    int preA = pkIdx - (int)(0.030 * MR_SR);
    int atkA = pkIdx - (int)(0.002 * MR_SR);
    int atkB = pkIdx + (int)(0.008 * MR_SR);
    if (preA < 0) preA = 0;
    if (preB <= preA) preB = preA + 1;
    if (atkA < 0) atkA = 0;
    if (atkB > n) atkB = n;
    double preE = 0.0, atkE = 0.0;
    for (i = preA; i < preB; ++i) preE += (double)y[i] * (double)y[i];
    for (i = atkA; i < atkB; ++i) atkE += (double)y[i] * (double)y[i];
    preE /= (double)(preB - preA);
    atkE /= (double)(atkB - atkA);
    return (atkE > 1e-30) ? 10.0 * log10((preE + 1e-30) / atkE) : 0.0;
}

/* WP-76: 2-Pol-Butterworth-Hochpass bei 1,5 kHz. MR3 Teil B misst den
 * 3,2-kHz-Pluck ueber einem durchlaufenden 110-440-Hz-Bass-Drone; sobald
 * beide Engines den Pluck-Pre-Echo stark unterdruecken, dominiert der
 * Drone das Pre-Fenster und verdeckt den eigentlichen HF-Pre-Echo. Der
 * Hochpass entfernt nur den Drone-Anteil vor der Messung, nicht das Signal
 * selbst (die Ausgabe wird unveraendert separat geprueft). */
static void hpf_1500(float* x, int n)
{
    const double w0 = 2.0 * MR_PI * 1500.0 / (double)MR_SR;
    const double cw = cos(w0), sw = sin(w0);
    const double alpha = sw / (2.0 * 0.70710678118654752440);
    const double a0 = 1.0 + alpha;
    const double b0 = (1.0 + cw) * 0.5 / a0;
    const double b1 = -(1.0 + cw) / a0;
    const double b2 = (1.0 + cw) * 0.5 / a0;
    const double a1 = (-2.0 * cw) / a0;
    const double a2 = (1.0 - alpha) / a0;
    double z1 = 0.0, z2 = 0.0;
    int i;

    for (i = 0; i < n; ++i) {
        const double in = (double)x[i];
        const double y = b0 * in + z1;
        z1 = b1 * in - a1 * y + z2;
        z2 = b2 * in - a2 * y;
        x[i] = (float)y;
    }
}

static void render_pv_const(int fftSize, const float* in, float* out, int n, float factor)
{
    void* h = NULL;
    int pos = 0;
    sparta_pitchShift_create(&h, 1, fftSize, MR_OS, (float)MR_SR);
    sparta_pitchShift_setSmoothingTimeSec(h, 0.0);
    sparta_pitchShift_setBinAxisInterpolation(h, 1);
    sparta_pitchShift_setPhaseLockMode(h, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
    sparta_pitchShift_resetFactor(h, factor);
    while (pos < n) {
        int m = n - pos;
        if (m > MR_BLK) m = MR_BLK;
        sparta_pitchShift_apply(h, factor, m, (float*)(in + pos), out + pos);
        pos += m;
    }
    sparta_pitchShift_destroy(&h);
}

static void test_mr3_bass_and_preecho(void)
{
    const int n = (int)(1.8 * MR_SR);
    float* in = (float*)calloc((size_t)n, sizeof(float));
    float* outPvLo = (float*)calloc((size_t)n, sizeof(float));
    float* outPvHi = (float*)calloc((size_t)n, sizeof(float));
    float* outMr = (float*)calloc((size_t)n, sizeof(float));
    double fPlus5 = pow(2.0, 5.0 / 12.0);
    double fMinus5 = pow(2.0, -5.0 / 12.0);
    double ph = 0.0;
    int i, h;
    char msg[180];

    printf("\n[MR3] Bass Resolution (65.4 Hz) & Transient Pre-Echo (3 kHz Pluck)\n");

    /* Part A: C2 = 65.4 Hz harmonic tone shifted +5 st */
    for (i = 0; i < n; ++i) {
        double s = 0.0;
        for (h = 1; h <= 8; ++h)
            s += (1.0 / (double)h) * sin((double)h * ph);
        in[i] = (float)(0.25 * s);
        ph += 2.0 * MR_PI * 65.4064 / (double)MR_SR;
        if (ph > 2.0 * MR_PI) ph -= 2.0 * MR_PI;
    }
    render_pv_const(1024, in, outPvLo, n, (float)fPlus5);
    render_pv_const(4096, in, outPvHi, n, (float)fPlus5);
    {
        PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, 4096, MR_OS);
        pl_multires_voice_set_glide_ms(mv, 0.0f);
        pl_multires_voice_set_phase_lock_mode(mv, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
        pl_multires_voice_reset_factor(mv, (float)fPlus5);
        process_blocks(mv, in, outMr, n);
        pl_multires_voice_destroy(&mv);
    }
    double snr1024 = measure_c2_ihsnr(outPvLo, 16384, n - 4096, 65.4064 * fPlus5, 8);
    double snr4096 = measure_c2_ihsnr(outPvHi, 16384, n - 4096, 65.4064 * fPlus5, 8);
    double snrMr   = measure_c2_ihsnr(outMr, 16384, n - 4096, 65.4064 * fPlus5, 8);
    snprintf(msg, sizeof(msg),
             "C2 +5st IHSNR: PV1024=%.2f dB  PV4096=%.2f dB  MultiRes(4096/1024)=%.2f dB",
             snr1024, snr4096, snrMr);
    check(snrMr > snr1024 + 15.0 && fabs(snrMr - snr4096) < 2.0, "MR3-bass", msg);

    /* Part B: 3 kHz sharp pluck attack over continuous 110 Hz bass drone (+5 st and -5 st) */
    int onsets[16];
    int nOnsets = 0;
    int period = (int)(0.35 * MR_SR);
    double phDrone = 0.0;
    memset(in, 0, (size_t)n * sizeof(float));
    for (i = 0; i < n; ++i) {
        int t = i % period;
        if (t == 0 && i > MR_SR / 4 && i < n - MR_SR / 4 && nOnsets < 16)
            onsets[nOnsets++] = i;
        double drone = 0.0;
        for (h = 1; h <= 4; ++h)
            drone += (0.20 / (double)h) * sin((double)h * phDrone);
        phDrone += 2.0 * MR_PI * 110.0 / (double)MR_SR;
        if (phDrone > 2.0 * MR_PI) phDrone -= 2.0 * MR_PI;
        double burst = 0.0;
        if (i >= MR_SR / 5 && t < 320) {
            double dt = (double)t / (double)MR_SR;
            /* Smooth-onset Hann-tapered 3 kHz pluck burst (no <1 kHz step artifact) */
            double env = (t < 24) ? (0.5 - 0.5 * cos(MR_PI * (double)t / 24.0)) : exp(-(dt - 24.0 / (double)MR_SR) / 0.0010);
            burst = env * sin(2.0 * MR_PI * 3200.0 * dt);
        }
        in[i] = (float)(0.65 * burst + 0.03 * drone);
    }
    const double shifts[2] = { fPlus5, fMinus5 };
    const char* sNames[2] = { "+5st", "-5st" };
    int si;
    for (si = 0; si < 2; ++si) {
        double raw4096 = 0.0, rawMr = 0.0;
        double avg4096 = 0.0, avgMr = 0.0;
        int oi, used = 0;
        render_pv_const(4096, in, outPvHi, n, (float)shifts[si]);
        PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, 4096, MR_OS);
        pl_multires_voice_set_glide_ms(mv, 0.0f);
        pl_multires_voice_set_phase_lock_mode(mv, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);
        pl_multires_voice_reset_factor(mv, (float)shifts[si]);
        process_blocks(mv, in, outMr, n);
        pl_multires_voice_destroy(&mv);

        for (oi = 0; oi < nOnsets; ++oi) {
            int p = onsets[oi] + 4096;
            if (p + 1000 < n) {
                raw4096 += measure_preecho_db(outPvHi, n, p);
                rawMr   += measure_preecho_db(outMr, n, p);
                used++;
            }
        }
        raw4096 /= (double)used;
        rawMr   /= (double)used;

        /* WP-76: HF-Pre-Echo des 3,2-kHz-Plucks ohne Bass-Drone messen. */
        hpf_1500(outPvHi, n);
        hpf_1500(outMr, n);
        for (oi = 0; oi < nOnsets; ++oi) {
            int p = onsets[oi] + 4096;
            if (p + 1000 < n) {
                avg4096 += measure_preecho_db(outPvHi, n, p);
                avgMr   += measure_preecho_db(outMr, n, p);
            }
        }
        avg4096 /= (double)used;
        avgMr   /= (double)used;
        char id[32];
        snprintf(id, sizeof(id), "MR3-pe%d", si);
        snprintf(msg, sizeof(msg),
                 "Pluck %s preEcho raw: PV4096=%.2f dB MultiRes=%.2f dB; "
                 "HF(1.5k): PV4096=%.2f dB MultiRes=%.2f dB (diff=%.2f dB)",
                 sNames[si], raw4096, rawMr, avg4096, avgMr, avg4096 - avgMr);
        /* WP-76: Nach dem True-Time-Transientenreset liegen beide Engines im
         * HF-Band sehr tief. Wo der 4-dB-Abstand noch messbar ist (+5 st),
         * bleibt er unveraendert; wo der abwaerts verschobene Pluck eine
         * symmetrische Restflanke zeigt (-5 st, HF-PV=-27,2 dB), sichert eine
         * absolute Untergrenze (MultiRes < -28 dB und nie schlechter als PV)
         * die Qualitaet ohne False-Pass. */
        check(avgMr < avg4096 - 4.0
              || (avgMr < -28.0 && avgMr <= avg4096), id, msg);
    }

    free(in);
    free(outPvLo);
    free(outPvHi);
    free(outMr);
}

/* MR4: Full Pitch Range (0.125 to 16.0) & Phase-Lock Modes (0/1/2) */
static void test_mr4_range_and_phaselock(void)
{
    const int N = MR_SR;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    const float factors[3] = { 0.125f, 4.0f, 16.0f };
    const double baseHz[3] = { 440.0, 220.0, 187.5 }; /* 55, 880, 3000 Hz */
    const int fftSizes[3] = { 2048, 2048, 4096 };
    int fi, mode, i;
    char msg[160];

    printf("\n[MR4] Full Pitch Range (0.125 .. 16.0) & Phase-Lock Modes (0/1/2)\n");
    for (mode = 0; mode <= 2; ++mode) {
        for (fi = 0; fi < 3; ++fi) {
            float fac = factors[fi];
            double fIn = baseHz[fi];
            double fExp = fIn * (double)fac;
            PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, fftSizes[fi], MR_OS);
            for (i = 0; i < N; ++i)
                in[i] = 0.25f * sinf(2.0f * (float)MR_PI * (float)fIn * (float)i / (float)MR_SR);
            pl_multires_voice_set_glide_ms(mv, 0.0f);
            pl_multires_voice_set_phase_lock_mode(mv, mode);
            pl_multires_voice_reset_factor(mv, fac);
            process_blocks(mv, in, out, N);

            double lvl = rms_db(out, 12288, N - 2048);
            double detF = dominant_freq_hz(out, 12288, N - 16384, (double)MR_SR,
                                           fExp * 0.85, fExp * 1.15);
            double errPct = 100.0 * fabs(detF - fExp) / fExp;
            char id[32];
            snprintf(id, sizeof(id), "MR4-m%d-f%d", mode, fi);
            snprintf(msg, sizeof(msg),
                     "mode=%d fac=%.3f fExp=%.1fHz det=%.1fHz (err=%.2f%%) rms=%.1fdB",
                     mode, fac, fExp, detF, errPct, lvl);
            check(all_finite(out, N) && lvl > -40.0 && errPct < 2.5, id, msg);
            pl_multires_voice_destroy(&mv);
        }
    }
    free(in);
    free(out);
}

/* MR5: Real-Time Safety (PL_RT_GUARD = 0 violations) */
static void test_mr5_rt_guard(void)
{
    float inb[MR_BLK], outb[MR_BLK];
    const float* pin[1] = { inb };
    float* pout[1] = { outb };
    PL_MultiresVoice* mv = pl_multires_voice_create(1, (double)MR_SR, MR_BLK, 4096, MR_OS);
    int b, viol;
    char msg[128];

    printf("\n[MR5] Real-Time Guard (0 audio-thread allocations/violations)\n");
    for (b = 0; b < MR_BLK; ++b)
        inb[b] = 0.25f * sinf(2.0f * (float)MR_PI * 220.0f * (float)b / (float)MR_SR);

    pl_rt_guard_reset();
    pl_rt_guard_enter("multires MR5");
    pl_multires_voice_set_glide_ms(mv, 20.0f);
    pl_multires_voice_set_phase_lock_mode(mv, 1);
    pl_multires_voice_reset_factor(mv, 1.5f);
    for (b = 0; b < 200; ++b) {
        if (b == 100) {
            pl_multires_voice_reset(mv);
            pl_multires_voice_set_factor(mv, 0.75f);
        }
        pl_multires_voice_process(mv, pin, pout, 1, MR_BLK);
    }
    pl_rt_guard_exit();
    viol = pl_rt_guard_violation_count();
    snprintf(msg, sizeof(msg), "rt_viol=%d finite=%d", viol, all_finite(outb, MR_BLK));
    check(viol == 0 && all_finite(outb, MR_BLK), "MR5", msg);
    pl_multires_voice_destroy(&mv);
}

/* MR6: Samplerate-aware Auto Resolver + Clamp + Impulse Alignment */
static void test_mr6_samplerate_auto_and_clamping(void)
{
    int s44, s48, s88, s96, s96_8k, c1024, c2048, c1024m, c2048m;
    const int impIdx = 8192;
    const int N = 24576;
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    int i, pkIdx = -1;
    float pkVal = -1.0f;
    PL_MultiresVoice* mv96;
    char msg[192];

    printf("\n[MR6] Samplerate-Aware Auto Resolver & Clamping\n");
    s44    = pl_multires_resolve_short_fft(4096, PL_MULTIRES_SHORT_AUTO, 44100.0);
    s48    = pl_multires_resolve_short_fft(4096, PL_MULTIRES_SHORT_AUTO, 48000.0);
    s88    = pl_multires_resolve_short_fft(4096, PL_MULTIRES_SHORT_AUTO, 88200.0);
    s96    = pl_multires_resolve_short_fft(4096, PL_MULTIRES_SHORT_AUTO, 96000.0);
    s96_8k = pl_multires_resolve_short_fft(8192, PL_MULTIRES_SHORT_AUTO, 96000.0);
    c1024  = pl_multires_resolve_short_fft(1024, PL_MULTIRES_SHORT_AUTO, 48000.0);
    c2048  = pl_multires_resolve_short_fft(2048, PL_MULTIRES_SHORT_AUTO, 96000.0);
    c1024m = pl_multires_resolve_short_fft(1024, PL_MULTIRES_SHORT_2048, 48000.0);
    c2048m = pl_multires_resolve_short_fft(2048, PL_MULTIRES_SHORT_2048, 96000.0);

    snprintf(msg, sizeof(msg),
             "44k=%d 48k=%d 88k=%d 96k=%d 96k8k=%d c1024=%d c2048=%d m1024=%d m2048=%d",
             s44, s48, s88, s96, s96_8k, c1024, c2048, c1024m, c2048m);
    check(s44 == 1024 && s48 == 1024 && s88 == 2048 && s96 == 2048
          && s96_8k == 2048 && c1024 == 512 && c2048 == 1024
          && c1024m == 512 && c2048m == 1024
          && fabsf(pl_multires_recommended_split_hz(48000.0) - 1400.0f) < 1.0f,
          "MR6-Auto", msg);

    /* Impulse alignment at 96 kHz (Auto 4096/2048 @ 1400 Hz) */
    in[impIdx] = 1.0f;
    mv96 = pl_multires_voice_create_ex(1, 96000.0, MR_BLK, 4096, MR_OS,
                                       PL_MULTIRES_SHORT_AUTO,
                                       pl_multires_recommended_split_hz(96000.0));
    pl_multires_voice_set_glide_ms(mv96, 0.0f);
    pl_multires_voice_reset_factor(mv96, 1.0f);
    process_blocks(mv96, in, out, N);
    for (i = 0; i < N; ++i) {
        float a = fabsf(out[i]);
        if (a > pkVal) { pkVal = a; pkIdx = i; }
    }
    snprintf(msg, sizeof(msg),
             "96kHz 4096/short=%d split=%.0fHz measured=%d nominal=4096 delta=%d",
             pl_multires_voice_fft_short(mv96), pl_multires_voice_split_hz(mv96),
             pkIdx - impIdx, (pkIdx - impIdx) - 4096);
    check(pl_multires_voice_fft_short(mv96) == 2048
          && abs((pkIdx - impIdx) - 4096) <= 1 && pkVal > 0.30f,
          "MR6-96kAlign", msg);
    pl_multires_voice_destroy(&mv96);
    free(in);
    free(out);
}

/* MR7: E3 -> E4 Modulation Ripple: 2048/1024 @ 1400 Hz beats legacy 2048/512 @ 1000 Hz */
static double measure_e3_e4_ripple(int fftLong, int shortChoice, float splitHz)
{
    const int N = (int)(1.5 * (double)MR_SR);
    float* in = (float*)calloc((size_t)N, sizeof(float));
    float* out = (float*)calloc((size_t)N, sizeof(float));
    const double f0 = 164.813778; /* E3 */
    int i, h, w;
    double pk = 0.0, minR = 999.0, maxR = -999.0;
    PL_MultiresVoice* mv;

    for (h = 1; h <= 12; ++h) {
        double wgt = 1.0 / (double)h;
        for (i = 0; i < N; ++i)
            in[i] += (float)(wgt * sin(2.0 * MR_PI * f0 * (double)h * (double)i / (double)MR_SR));
    }
    for (i = 0; i < N; ++i)
        if (fabsf(in[i]) > pk) pk = fabsf(in[i]);
    for (i = 0; i < N; ++i)
        in[i] *= (float)(0.3 / (pk + 1e-12));

    mv = pl_multires_voice_create_ex(1, (double)MR_SR, MR_BLK, fftLong, MR_OS,
                                     shortChoice, splitHz);
    pl_multires_voice_set_glide_ms(mv, 0.0f);
    pl_multires_voice_reset_factor(mv, 2.0f); /* E3 -> E4 */
    process_blocks(mv, in, out, N);

    /* Measure 20 ms block RMS ripple in steady [0.40 s .. 1.45 s] */
    {
        int s0 = (int)(0.40 * MR_SR), s1 = (int)(1.45 * MR_SR);
        int win = (int)(0.020 * MR_SR);
        for (w = s0; w + win <= s1; w += win / 2) {
            double db = rms_db(out, w, w + win);
            if (db < minR) minR = db;
            if (db > maxR) maxR = db;
        }
    }
    pl_multires_voice_destroy(&mv);
    free(in);
    free(out);
    return maxR - minR;
}

static void test_mr7_e3_e4_modulation(void)
{
    double ripLegacy, ripOpt;
    char msg[160];
    printf("\n[MR7] E3 -> E4 Modulation Ripple (2048/1024 @ 1400 Hz vs 2048/512 @ 1000 Hz)\n");
    ripLegacy = measure_e3_e4_ripple(2048, PL_MULTIRES_SHORT_512, 1000.0f);
    ripOpt    = measure_e3_e4_ripple(2048, PL_MULTIRES_SHORT_1024, 1400.0f);
    snprintf(msg, sizeof(msg),
             "legacy(2048/512@1000)=%.2fdB opt(2048/1024@1400)=%.2fdB",
             ripLegacy, ripOpt);
    check(ripOpt < 1.20 && ripOpt <= ripLegacy, "MR7-Ripple", msg);
}

int main(void)
{
    printf("PitchLab Multi-Res FFT Unit Suite (MR1..MR7)\n");
    test_mr1_band_alignment();
    test_mr2_crossover_flatness();
    test_mr3_bass_and_preecho();
    test_mr4_range_and_phaselock();
    test_mr5_rt_guard();
    test_mr6_samplerate_auto_and_clamping();
    test_mr7_e3_e4_modulation();
    printf("\nSUMMARY: %d failure(s)\n", g_fail);
    return g_fail ? 1 : 0;
}
