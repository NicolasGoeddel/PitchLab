/*
 * PitchLab - Transienten-Sonde (WP-47, nur Testhilfe)
 *
 * Implementierung der in pl_transient_probe.h beschriebenen Schnittstelle.
 * Reines C11, keine Host-Abhaengigkeit. Die Messfunktion allokiert nicht;
 * alle Puffer liegen im Aufrufer-Objekt PL_TransientWorkspace.
 */
#include "pl_transient_probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <complex.h>

#ifndef PL_TRANSIENT_PI
#define PL_TRANSIENT_PI ( 3.14159265358979323846 )
#endif

/* ms -> Samples, kaufmaennisch gerundet. Ungueltige Eingaben ergeben 0. */
static int tr_ms_to_samples(float ms, int sampleRate)
{
    if (sampleRate <= 0 || !(ms > 0.0f))
        return 0;
    return (int)((double)ms * (double)sampleRate / 1000.0 + 0.5);
}

/* dB-Wert sicher klemmen; faengt auch NaN ab (Vergleich mit NaN ist falsch). */
static double tr_clamp_db(double v)
{
    if (!(v > PL_TRANSIENT_DB_FLOOR))
        return PL_TRANSIENT_DB_FLOOR;
    if (v > PL_TRANSIENT_DB_CEIL)
        return PL_TRANSIENT_DB_CEIL;
    return v;
}

static double tr_finite_or(double v, double fallback)
{
    return isfinite(v) ? v : fallback;
}

/* Kurzzeit-RMS-Huellkurve, abgetastet an Hop-Positionen. center = f*hop;
 * RMS-Fenster [center-win/2, center+win/2), am Rand gekuerzt. Rueckgabe:
 * tatsaechliche Frame-Anzahl (<= cap). */
static int tr_compute_envelope(const float* buf, int n, int hop, int win,
                               float* env, int cap)
{
    int frames, f;

    if (buf == NULL || env == NULL || n <= 0 || cap <= 0)
        return 0;
    if (hop < 1) hop = 1;
    if (win < 1) win = 1;

    frames = (n - 1) / hop + 1;
    if (frames > cap) frames = cap;

    for (f = 0; f < frames; f++) {
        const int center = f * hop;
        const int half = win / 2;
        int start = center - half;
        int end = start + win;
        double sum = 0.0;
        int i;

        if (start < 0) start = 0;
        if (end > n) end = n;
        if (end <= start) {
            env[f] = 0.0f;
            continue;
        }
        for (i = start; i < end; i++) {
            const double x = (double)buf[i];
            sum += x * x;
        }
        env[f] = (float)sqrt(sum / (double)(end - start));
    }
    return frames;
}

/* Huellkurven-Wert am naechsten Frame zu `sample`. */
static double tr_env_at(const float* env, int frames, int hop, int sample)
{
    int f;

    if (env == NULL || frames <= 0)
        return 0.0;
    if (hop < 1) hop = 1;

    if (sample <= 0) {
        f = 0;
    } else {
        f = (sample + hop / 2) / hop;
        if (f >= frames) f = frames - 1;
    }
    if (f < 0) f = 0;
    return (double)env[f];
}

/* Erster Frame, dessen Huellkurve >= thresh ist; sonst letzter Frame. */
static int tr_first_frame_at(const float* env, int frames, double thresh)
{
    int f;

    for (f = 0; f < frames; f++) {
        if ((double)env[f] >= thresh)
            return f;
    }
    return (frames > 0) ? frames - 1 : 0;
}

/* Mittlere Leistung (mean square) in [start, end), geklemmt. */
static double tr_region_power(const float* buf, int n, int start, int end)
{
    double sum = 0.0;
    int i, len;

    if (buf == NULL || n <= 0)
        return 0.0;
    if (start < 0) start = 0;
    if (end > n) end = n;
    len = end - start;
    if (len <= 0)
        return 0.0;
    for (i = start; i < end; i++) {
        const double x = (double)buf[i];
        sum += x * x;
    }
    return sum / (double)len;
}

/* Spitzenfaktor peak/rms in [start, end), geklemmt. */
static double tr_crest(const float* buf, int n, int start, int end)
{
    double peak = 0.0, sum = 0.0, rms;
    int i, len;

    if (buf == NULL || n <= 0)
        return 0.0;
    if (start < 0) start = 0;
    if (end > n) end = n;
    len = end - start;
    if (len <= 0)
        return 0.0;
    for (i = start; i < end; i++) {
        const double x = (double)buf[i];
        const double a = fabs(x);
        if (a > peak) peak = a;
        sum += x * x;
    }
    rms = sqrt(sum / (double)len);
    return (rms > 1.0e-12) ? (peak / rms) : 0.0;
}

/* Pearson-Korrelation der beiden Huellkurven, verankert an dryOnset/wetOnset. */
static double tr_env_correlation(const float* envDry, int framesDry, int hop,
                                 int dryOnset,
                                 const float* envWet, int framesWet,
                                 int wetOnset, int corrSamples)
{
    double meanD = 0.0, meanW = 0.0, cov = 0.0, varD = 0.0, varW = 0.0;
    int k, K;

    if (hop < 1) hop = 1;
    K = corrSamples / hop;
    if (K < 2) K = 2;

    for (k = 0; k < K; k++) {
        meanD += tr_env_at(envDry, framesDry, hop, dryOnset + k * hop);
        meanW += tr_env_at(envWet, framesWet, hop, wetOnset + k * hop);
    }
    meanD /= (double)K;
    meanW /= (double)K;

    for (k = 0; k < K; k++) {
        const double d = tr_env_at(envDry, framesDry, hop, dryOnset + k * hop)
                         - meanD;
        const double w = tr_env_at(envWet, framesWet, hop, wetOnset + k * hop)
                         - meanW;
        cov += d * w;
        varD += d * d;
        varW += w * w;
    }
    if (varD <= 1.0e-20 || varW <= 1.0e-20)
        return 0.0;
    return cov / sqrt(varD * varW);
}

/* Mittlerer normierter Spektralfluss um `onset` (Hann-Fenster, ueberlappend).
 * Nutzt die vorhandene FFT aus src/dsp/pl_fft.h. */
static double tr_spectral_flux(PL_TransientWorkspace* ws, const float* buf,
                               int n, int onset, int fluxSamples, int hop)
{
    const int N = ws->fftSize;
    const int half = N / 2;
    int frameStart;
    int count = 0;
    double acc = 0.0;
    int k;

    if (buf == NULL || N < 2 || ws->fft == NULL)
        return 0.0;
    if (onset < 0) onset = 0;
    if (fluxSamples < N) fluxSamples = N;
    if (hop < 1) hop = 1;

    for (frameStart = onset;
         frameStart + N <= n && frameStart < onset + fluxSamples;
         frameStart += hop) {
        double sumMag = 0.0, sumDiff = 0.0;

        for (k = 0; k < N; k++) {
            const double x = (double)buf[frameStart + k]
                             * (double)ws->window[k];
            ws->td[k] = (float)x;   /* Imaginaerteil bleibt 0 */
        }
        pl_fft_forward(ws->fft, ws->td, ws->fd);

        for (k = 0; k <= half; k++) {
            const double re = (double)crealf(ws->fd[k]);
            const double im = (double)cimagf(ws->fd[k]);
            const double m = sqrt(re * re + im * im);
            ws->mag[k] = (float)m;
            sumMag += m;
        }
        if (count > 0) {
            for (k = 0; k <= half; k++)
                sumDiff += fabs((double)ws->mag[k]
                                - (double)ws->prevMag[k]);
            acc += sumDiff / (sumMag + 1.0e-12);
        }
        memcpy(ws->prevMag, ws->mag,
               (size_t)(half + 1) * sizeof(float));
        count++;
    }

    if (count < 2)
        return 0.0;
    return acc / (double)(count - 1);
}

/* ------------------------------------------------------------------------- */
/* Workspace                                                                 */
/* ------------------------------------------------------------------------- */

void pl_transient_workspace_destroy(PL_TransientWorkspace* ws)
{
    if (ws == NULL)
        return;
    if (ws->fft != NULL)
        pl_fft_destroy(&ws->fft);
    free(ws->envWet);
    free(ws->envDry);
    free(ws->td);
    free(ws->fd);
    free(ws->window);
    free(ws->mag);
    free(ws->prevMag);
    memset(ws, 0, sizeof(*ws));
}

int pl_transient_workspace_init(PL_TransientWorkspace* ws, int fftSize,
                                int maxSamples)
{
    int k;

    if (ws == NULL)
        return -1;
    memset(ws, 0, sizeof(*ws));

    if (fftSize <= 0)
        fftSize = PL_TRANSIENT_DEFAULT_FFT_SIZE;
    if (fftSize < 16 || (fftSize & (fftSize - 1)) != 0)
        return -1;
    if (maxSamples < 1)
        maxSamples = 1;

    ws->fftSize     = fftSize;
    ws->envCapacity = maxSamples + 8;

    ws->envWet = (float*)calloc((size_t)ws->envCapacity, sizeof(float));
    ws->envDry = (float*)calloc((size_t)ws->envCapacity, sizeof(float));
    ws->td     = (float_complex*)calloc((size_t)fftSize, sizeof(float_complex));
    ws->fd     = (float_complex*)calloc((size_t)fftSize, sizeof(float_complex));
    ws->window = (float*)calloc((size_t)fftSize, sizeof(float));
    ws->mag    = (float*)calloc((size_t)(fftSize / 2 + 1), sizeof(float));
    ws->prevMag= (float*)calloc((size_t)(fftSize / 2 + 1), sizeof(float));

    if (ws->envWet == NULL || ws->envDry == NULL || ws->td == NULL
        || ws->fd == NULL || ws->window == NULL || ws->mag == NULL
        || ws->prevMag == NULL) {
        pl_transient_workspace_destroy(ws);
        return -1;
    }

    if (pl_fft_create(&ws->fft, fftSize) != 1) {
        pl_transient_workspace_destroy(ws);
        return -1;
    }

    /* periodisches Hann-Fenster */
    for (k = 0; k < fftSize; k++) {
        ws->window[k] = (float)(0.5 - 0.5
            * cos(2.0 * PL_TRANSIENT_PI * (double)k / (double)fftSize));
    }

    ws->ready = 1;
    return 0;
}

void pl_transient_spec_init(PL_TransientSpec* spec, int sampleRate)
{
    if (spec == NULL)
        return;
    memset(spec, 0, sizeof(*spec));
    spec->sampleRate    = sampleRate;
    spec->trueOnsetSample = 0;
    spec->latencySamples  = 0;
    spec->hopMs           = PL_TRANSIENT_DEFAULT_HOP_MS;
    spec->envWinMs        = PL_TRANSIENT_DEFAULT_ENV_WIN_MS;
    spec->precursorMs     = PL_TRANSIENT_DEFAULT_PRECURSOR_MS;
    spec->peakWindowMs    = PL_TRANSIENT_DEFAULT_PEAK_WIN_MS;
    spec->correlationMs   = PL_TRANSIENT_DEFAULT_CORR_MS;
    spec->fluxMs          = PL_TRANSIENT_DEFAULT_FLUX_MS;
    spec->fftSize         = PL_TRANSIENT_DEFAULT_FFT_SIZE;
}

/* ------------------------------------------------------------------------- */
/* Messung                                                                   */
/* ------------------------------------------------------------------------- */

int pl_transient_measure(const float* dry, const float* wet, int n,
                         const PL_TransientSpec* spec,
                         PL_TransientWorkspace* ws,
                         PL_TransientResult* out)
{
    int hop, win, preSamples, peakWin, corrSamples, fluxSamples, fluxHop;
    int expected, framesWet, framesDry, steady;
    double peakEnv, f10, f50, f90;

    if (out == NULL)
        return PL_TRANSIENT_ERR_ARG;

    memset(out, 0, sizeof(*out));
    out->status         = PL_TRANSIENT_ERR_ARG;
    out->precursorDb    = PL_TRANSIENT_DB_FLOOR;
    out->crestRatioDb   = 0.0;
    out->spectralFluxRatio = 0.0;

    if (dry == NULL || wet == NULL || spec == NULL || ws == NULL
        || !ws->ready || spec->sampleRate <= 0)
        return PL_TRANSIENT_ERR_ARG;

    if (spec->fftSize > 0 && spec->fftSize != ws->fftSize) {
        out->status = PL_TRANSIENT_ERR_WORKSPACE;
        return PL_TRANSIENT_ERR_WORKSPACE;
    }

    expected = spec->trueOnsetSample
               + ((spec->latencySamples > 0) ? spec->latencySamples : 0);
    out->expectedOnsetSample = expected;

    if (n <= 0) {
        out->status = PL_TRANSIENT_ERR_SHORT;
        return PL_TRANSIENT_ERR_SHORT;
    }
    if (expected < 0 || expected >= n) {
        out->status = PL_TRANSIENT_ERR_ARG;
        return PL_TRANSIENT_ERR_ARG;
    }
    if (n > ws->envCapacity) {
        out->status = PL_TRANSIENT_ERR_WORKSPACE;
        return PL_TRANSIENT_ERR_WORKSPACE;
    }

    hop = tr_ms_to_samples((spec->hopMs > 0.0f)
                               ? spec->hopMs
                               : PL_TRANSIENT_DEFAULT_HOP_MS,
                           spec->sampleRate);
    if (hop < 1) hop = 1;
    win = tr_ms_to_samples((spec->envWinMs > 0.0f)
                               ? spec->envWinMs
                               : PL_TRANSIENT_DEFAULT_ENV_WIN_MS,
                           spec->sampleRate);
    if (win < 1) win = 1;
    preSamples = tr_ms_to_samples((spec->precursorMs > 0.0f)
                                      ? spec->precursorMs
                                      : PL_TRANSIENT_DEFAULT_PRECURSOR_MS,
                                  spec->sampleRate);
    peakWin = tr_ms_to_samples((spec->peakWindowMs > 0.0f)
                                   ? spec->peakWindowMs
                                   : PL_TRANSIENT_DEFAULT_PEAK_WIN_MS,
                               spec->sampleRate);
    if (peakWin < 1) peakWin = 1;
    corrSamples = tr_ms_to_samples((spec->correlationMs > 0.0f)
                                       ? spec->correlationMs
                                       : PL_TRANSIENT_DEFAULT_CORR_MS,
                                   spec->sampleRate);
    fluxSamples = tr_ms_to_samples((spec->fluxMs > 0.0f)
                                       ? spec->fluxMs
                                       : PL_TRANSIENT_DEFAULT_FLUX_MS,
                                   spec->sampleRate);
    fluxHop = ws->fftSize / 4;
    if (fluxHop < 1) fluxHop = 1;

    /* Das Anschlagsfenster muss vollstaendig passen, sonst ist der Puffer
     * fuer diese Messung zu kurz. */
    if (expected + peakWin > n) {
        out->status = PL_TRANSIENT_ERR_SHORT;
        return PL_TRANSIENT_ERR_SHORT;
    }

    framesWet = tr_compute_envelope(wet, n, hop, win, ws->envWet,
                                    ws->envCapacity);
    framesDry = tr_compute_envelope(dry, n, hop, win, ws->envDry,
                                    ws->envCapacity);
    if (framesWet <= 0 || framesDry <= 0) {
        out->status = PL_TRANSIENT_ERR_SHORT;
        return PL_TRANSIENT_ERR_SHORT;
    }
    out->envelopeFrames = framesWet;

    /* Huellkurven-Maximum als Bezug fuer die 10/50/90-%-Schwellen. */
    peakEnv = 0.0;
    {
        int f;
        for (f = 0; f < framesWet; f++) {
            if ((double)ws->envWet[f] > peakEnv)
                peakEnv = (double)ws->envWet[f];
        }
    }
    if (peakEnv < (double)PL_TRANSIENT_SILENCE_RMS) {
        out->status = PL_TRANSIENT_ERR_SILENT;
        out->valid  = 0;
        return PL_TRANSIENT_ERR_SILENT;
    }

    /* "Kein klarer Anschlag": das Signal ist am Pufferanfang bereits fast so
     * laut wie das Maximum (Dauerklang). Wert wird gemeldet, aber markiert. */
    steady = ((double)ws->envWet[0] >= 0.85 * peakEnv) ? 1 : 0;

    /* 1. Einsatzzeiten relativ zum erwarteten Nass-Anschlag. */
    {
        const int fr10 = tr_first_frame_at(ws->envWet, framesWet,
                                           (double)PL_TRANSIENT_FRAC_10 * peakEnv);
        const int fr50 = tr_first_frame_at(ws->envWet, framesWet,
                                           (double)PL_TRANSIENT_FRAC_50 * peakEnv);
        const int fr90 = tr_first_frame_at(ws->envWet, framesWet,
                                           (double)PL_TRANSIENT_FRAC_90 * peakEnv);
        f10 = (double)(fr10 * hop);
        f50 = (double)(fr50 * hop);
        f90 = (double)(fr90 * hop);

        out->detectedOnsetSample = fr10 * hop;
        out->onset10Samples = (int)(f10) - expected;
        out->onset50Samples = (int)(f50) - expected;
        out->onset90Samples = (int)(f90) - expected;
        out->onset10Ms = 1000.0 * (double)out->onset10Samples
                         / (double)spec->sampleRate;
        out->onset50Ms = 1000.0 * (double)out->onset50Samples
                         / (double)spec->sampleRate;
        out->onset90Ms = 1000.0 * (double)out->onset90Samples
                         / (double)spec->sampleRate;
    }

    /* 2. Vorlaeufer-Energie relativ zur Anschlagsenergie. */
    out->precursorPower = tr_region_power(wet, n, expected - preSamples,
                                          expected);
    out->attackPower    = tr_region_power(wet, n, expected,
                                          expected + peakWin);
    if (out->attackPower > 1.0e-20) {
        out->precursorDb = 10.0 * log10((out->precursorPower + 1.0e-30)
                                        / out->attackPower);
    } else {
        out->precursorDb = (out->precursorPower > 1.0e-20)
                               ? PL_TRANSIENT_DB_CEIL
                               : PL_TRANSIENT_DB_FLOOR;
    }
    out->precursorDb = tr_clamp_db(out->precursorDb);

    /* 3. Spitzenfaktor (Peak-Erhalt), nass gegen trocken. */
    out->crestWet = tr_crest(wet, n, expected, expected + peakWin);
    out->crestDry = tr_crest(dry, n, spec->trueOnsetSample,
                             spec->trueOnsetSample + peakWin);
    if (out->crestDry > 1.0e-9 && out->crestWet > 0.0) {
        out->crestRatioDb = 20.0 * log10(out->crestWet / out->crestDry);
    } else {
        out->crestRatioDb = 0.0;
    }
    out->crestRatioDb = tr_clamp_db(out->crestRatioDb);

    /* 4. Huellkurven-Korrelation. */
    out->envelopeCorrelation =
        tr_env_correlation(ws->envDry, framesDry, hop, spec->trueOnsetSample,
                           ws->envWet, framesWet, expected, corrSamples);
    out->envelopeCorrelation =
        tr_finite_or(out->envelopeCorrelation, 0.0);

    /* 5. Spektralfluss. */
    out->spectralFluxWet =
        tr_spectral_flux(ws, wet, n, expected, fluxSamples, fluxHop);
    out->spectralFluxDry =
        tr_spectral_flux(ws, dry, n, spec->trueOnsetSample, fluxSamples,
                         fluxHop);
    if (out->spectralFluxDry > 1.0e-9) {
        out->spectralFluxRatio = out->spectralFluxWet
                                 / out->spectralFluxDry;
    } else {
        out->spectralFluxRatio = 0.0;
    }
    out->spectralFluxWet   = tr_finite_or(out->spectralFluxWet, 0.0);
    out->spectralFluxDry   = tr_finite_or(out->spectralFluxDry, 0.0);
    out->spectralFluxRatio = tr_finite_or(out->spectralFluxRatio, 0.0);

    /* Alle uebrigen Gleitkommafelder gegen NaN/Inf absichern. */
    out->precursorPower = tr_finite_or(out->precursorPower, 0.0);
    out->attackPower    = tr_finite_or(out->attackPower, 0.0);
    out->crestWet       = tr_finite_or(out->crestWet, 0.0);
    out->crestDry       = tr_finite_or(out->crestDry, 0.0);
    out->onset10Ms      = tr_finite_or(out->onset10Ms, 0.0);
    out->onset50Ms      = tr_finite_or(out->onset50Ms, 0.0);
    out->onset90Ms      = tr_finite_or(out->onset90Ms, 0.0);

    out->valid  = 1;
    out->status = steady ? PL_TRANSIENT_STEADY : PL_TRANSIENT_OK;
    return out->status;
}

/* ------------------------------------------------------------------------- */
/* Deterministische Testsignale                                              */
/* ------------------------------------------------------------------------- */

static unsigned tr_lcg_next(unsigned* s)
{
    *s = (*s) * 1664525u + 1013904223u;
    return *s;
}

/* Deterministisches Rauschen in [-1, 1). */
static float tr_noise(unsigned* s)
{
    return ((float)((tr_lcg_next(s) >> 8) & 0xFFFFFFu) / 8388608.0f) - 1.0f;
}

void pl_signal_burst(float* out, int n, int sampleRate, int start,
                     float durationMs, float amplitude, unsigned seed)
{
    int len, i;
    unsigned s = (seed != 0u) ? seed : 1u;

    if (out == NULL || n <= 0)
        return;

    len = tr_ms_to_samples(durationMs, sampleRate);
    if (len < 1) len = 1;

    for (i = 0; i < n; i++)
        out[i] = 0.0f;
    for (i = 0; i < len; i++) {
        const int idx = start + i;
        if (idx < 0 || idx >= n)
            continue;
        out[idx] = amplitude * tr_noise(&s);
    }
}

/* Formantgewicht fuer das Vokal-Testsignal (zwei Hoecker). */
static double tr_formant_gain(double f)
{
    const double g1 = exp(-pow((f - 700.0) / 150.0, 2.0));
    const double g2 = exp(-pow((f - 1200.0) / 200.0, 2.0));
    return 1.0 + 2.0 * g1 + 1.5 * g2;
}

void pl_signal_plosive(float* out, int n, int sampleRate, int burstStart,
                       float burstMs, float vowelHz, float totalMs)
{
    int i, len, total;
    unsigned s = 12345u;
    const double attackSec = 0.005;

    if (out == NULL || n <= 0 || sampleRate <= 0)
        return;

    for (i = 0; i < n; i++)
        out[i] = 0.0f;

    len = tr_ms_to_samples(burstMs, sampleRate);
    if (len < 1) len = 1;
    for (i = 0; i < len; i++) {
        const int idx = burstStart + i;
        if (idx < 0 || idx >= n)
            continue;
        out[idx] = 0.8f * tr_noise(&s);
    }

    total = tr_ms_to_samples(totalMs, sampleRate);
    if (total <= 0) total = n - burstStart;
    for (i = 0; i < total; i++) {
        const int idx = burstStart + i;
        double t, env, sum;
        int h;

        if (idx < 0 || idx >= n)
            continue;
        t = (double)i / (double)sampleRate;
        env = 1.0 - exp(-t / attackSec);

        sum = 0.0;
        for (h = 1; h <= 12; h++) {
            const double f = (double)vowelHz * (double)h;
            if (f >= 0.45 * (double)sampleRate)
                break;
            sum += (tr_formant_gain(f) / (double)h)
                   * sin(2.0 * PL_TRANSIENT_PI * f * t);
        }
        out[idx] += (float)(0.06 * env * sum);
    }
}

void pl_signal_percussive(float* out, int n, int sampleRate,
                          float decayMs, unsigned seed)
{
    double tau;
    unsigned s = (seed != 0u) ? seed : 1u;
    int i;

    if (out == NULL || n <= 0)
        return;

    tau = (double)tr_ms_to_samples(decayMs, sampleRate);
    if (tau < 1.0) tau = 1.0;

    for (i = 0; i < n; i++) {
        const double env = exp(-(double)i / tau);
        out[i] = (float)(0.8 * env * (double)tr_noise(&s));
    }
}

void pl_signal_pluck(float* out, int n, int sampleRate, float f0,
                     float damping, unsigned seed)
{
    enum { PLUCK_MAX_D = 8192 };
    float line[PLUCK_MAX_D];
    unsigned s = (seed != 0u) ? seed : 1u;
    int D, i, idx;

    if (out == NULL || n <= 0 || sampleRate <= 0 || !(f0 > 0.0f))
        return;

    D = (int)((double)sampleRate / (double)f0 + 0.5);
    if (D < 2) D = 2;
    if (D > PLUCK_MAX_D) D = PLUCK_MAX_D;

    for (i = 0; i < D; i++)
        line[i] = tr_noise(&s);

    idx = 0;
    for (i = 0; i < n; i++) {
        const float cur = line[idx];
        float next;
        const int nextIdx = (idx + 1 < D) ? (idx + 1) : 0;
        out[i] = cur;
        next = damping * 0.5f * (cur + line[nextIdx]);
        line[idx] = next;
        idx = nextIdx;
    }
}
