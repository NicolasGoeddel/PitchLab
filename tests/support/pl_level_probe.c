/*
 * PitchLab - Pegelmessung im eingeschwungenen Zustand (WP-46 Messpruefung)
 *
 * Implementierung der in pl_level_probe.h beschriebenen Schnittstelle.
 * Reines C11, keine Host-Abhaengigkeit.
 */
#include "pl_level_probe.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef PL_LEVEL_PI
#define PL_LEVEL_PI ( 3.14159265358979323846 )
#endif

/* ms -> Samples, kaufmaennisch gerundet. Ungueltige Eingaben ergeben 0. */
static int level_ms_to_samples(float ms, int sampleRate)
{
    if (sampleRate <= 0 || !(ms > 0.0f))
        return 0;
    return (int)((double)ms * (double)sampleRate / 1000.0 + 0.5);
}

int pl_level_settle_samples(const PL_LevelWindowSpec* spec)
{
    int onset, latency, warmup, glide, guard;

    if (spec == NULL)
        return 0;

    onset   = (spec->onsetSample > 0) ? spec->onsetSample : 0;
    latency = (spec->latencySamples > 0) ? spec->latencySamples : 0;
    warmup  = level_ms_to_samples(spec->warmupMs, spec->sampleRate);
    glide   = level_ms_to_samples(spec->glideMs, spec->sampleRate)
              * PL_LEVEL_GLIDE_TAUS;
    guard   = level_ms_to_samples((spec->guardMs > 0.0f)
                                      ? spec->guardMs
                                      : (float)PL_LEVEL_DEFAULT_GUARD_MS,
                                  spec->sampleRate);

    return onset + latency + warmup + glide + guard;
}

int pl_level_window_samples(const PL_LevelWindowSpec* spec)
{
    int ms, len;

    if (spec == NULL)
        return 0;

    ms = (spec->windowMs > 0) ? spec->windowMs : PL_LEVEL_DEFAULT_WINDOW_MS;
    if (ms < PL_LEVEL_MIN_WINDOW_MS)
        ms = PL_LEVEL_MIN_WINDOW_MS;

    len = level_ms_to_samples((float)ms, spec->sampleRate);
    return (len > 0) ? len : 1;
}

int pl_level_window_range(const PL_LevelWindowSpec* spec, int n,
                          int* outStart, int* outEnd)
{
    int start, len;

    start = pl_level_settle_samples(spec);
    len   = pl_level_window_samples(spec);

    if (n <= 0 || spec == NULL || spec->sampleRate <= 0) {
        if (outStart != NULL) *outStart = 0;
        if (outEnd != NULL)   *outEnd = 0;
        return 0;
    }
    if (start >= n) {
        if (outStart != NULL) *outStart = n;
        if (outEnd != NULL)   *outEnd = n;
        return 0;
    }
    if (start + len > n) {
        /* Kein vollstaendiges Fenster: Grenzen trotzdem melden, damit die
         * Ursache ("Puffer zu kurz") sichtbar ist. */
        if (outStart != NULL) *outStart = start;
        if (outEnd != NULL)   *outEnd = n;
        return 0;
    }

    if (outStart != NULL) *outStart = start;
    if (outEnd != NULL)   *outEnd = start + len;
    return 1;
}

void pl_level_measure_channels(const float* const* chans, int nChannels, int n,
                               const PL_LevelWindowSpec* spec,
                               PL_LevelResult* out)
{
    int start = 0, end = 0, len;
    int ch, i;
    double peak = 0.0;
    double stereoPower = 0.0;

    if (out == NULL)
        return;

    memset(out, 0, sizeof(*out));
    out->settleSamples = pl_level_settle_samples(spec);

    if (chans == NULL || nChannels <= 0)
        return;

    if (!pl_level_window_range(spec, n, &start, &end)) {
        out->windowStart = start;
        out->windowEnd   = end;
        return;
    }

    out->windowStart = start;
    out->windowEnd   = end;
    len = end - start;

    for (ch = 0; ch < nChannels; ch++) {
        double sumsq = 0.0;

        if (chans[ch] == NULL)
            continue;

        for (i = start; i < end; i++) {
            const double x = (double)chans[ch][i];
            const double a = fabs(x);
            sumsq += x * x;
            if (a > peak)
                peak = a;
        }

        stereoPower += sumsq / (double)len;
        if (ch == 0)
            out->rms = sqrt(sumsq / (double)len);
    }

    out->peak      = peak;
    out->rmsStereo = sqrt(stereoPower);
}

void pl_level_measure(const float* buf, int n,
                      const PL_LevelWindowSpec* spec, PL_LevelResult* out)
{
    const float* chans[1];

    chans[0] = buf;
    pl_level_measure_channels(chans, 1, n, spec, out);
}

int pl_level_render(const PL_ParamBlock* block, const PL_LevelRenderSpec* spec,
                    PL_LevelResult* out)
{
    PL_Instance* inst = NULL;
    PL_LevelWindowSpec win;
    float* in[PL_INSTANCE_MAX_CHANNELS];
    float* outp[PL_INSTANCE_MAX_CHANNELS];
    const float* inPtr[PL_INSTANCE_MAX_CHANNELS];
    float* outPtr[PL_INSTANCE_MAX_CHANNELS];
    PL_MidiInEvent ev[2] = {0};

    int evAbs[2];
    int nEv = 0;
    int nCh, n, bs, pos, i, j;
    int ok = -1;

    if (out != NULL)
        memset(out, 0, sizeof(*out));
    if (block == NULL || spec == NULL || out == NULL || spec->sampleRate <= 0)
        return -1;

    nCh = spec->nChannels;
    if (nCh < 1)
        nCh = 1;
    if (nCh > PL_INSTANCE_MAX_CHANNELS)
        nCh = PL_INSTANCE_MAX_CHANNELS;

    n  = spec->totalSamples;
    bs = spec->blockSize;
    if (n <= 0 || bs <= 0)
        return -1;

    for (j = 0; j < PL_INSTANCE_MAX_CHANNELS; j++) {
        in[j]   = NULL;
        outp[j] = NULL;
        inPtr[j]  = NULL;
        outPtr[j] = NULL;
    }

    for (j = 0; j < nCh; j++) {
        in[j]   = (float*)malloc((size_t)n * sizeof(float));
        outp[j] = (float*)malloc((size_t)n * sizeof(float));
        if (in[j] == NULL || outp[j] == NULL)
            goto done;
    }

    /* Derselbe Sinus auf allen Kanaelen; Stille ab signalUntil. */
    for (j = 0; j < nCh; j++) {
        for (i = 0; i < n; i++) {
            const int audible =
                (spec->signalUntil < 0 || i < spec->signalUntil);
            in[j][i] = audible
                ? spec->amplitude
                      * (float)sin(2.0 * PL_LEVEL_PI * spec->toneHz
                                   * (double)i / (double)spec->sampleRate)
                : 0.0f;
        }
    }

    inst = pl_instance_create();
    if (inst == NULL)
        goto done;
    if (pl_instance_prepare(inst, (double)spec->sampleRate, bs, nCh, nCh,
                            block) != 0)
        goto done;

    /* Fenster aus der TATSACHLICH gemeldeten Latenz, nicht aus einer
     * hartkodierten Zahl. */
    win = spec->window;
    if (win.sampleRate <= 0)
        win.sampleRate = spec->sampleRate;
    win.latencySamples = pl_instance_latency(inst);

    if (spec->noteOnAt >= 0 && spec->noteOnAt < n) {
        memset(&ev[nEv], 0, sizeof(ev[nEv]));
        ev[nEv].type = PL_MIDIIN_NOTE_ON;
        ev[nEv].channel = 1;
        ev[nEv].note = spec->note;
        ev[nEv].velocity = 100;
        evAbs[nEv] = spec->noteOnAt;
        nEv++;
    }
    if (spec->noteOffAt >= 0 && spec->noteOffAt < n) {
        memset(&ev[nEv], 0, sizeof(ev[nEv]));
        ev[nEv].type = PL_MIDIIN_NOTE_OFF;
        ev[nEv].channel = 1;
        ev[nEv].note = spec->note;
        ev[nEv].velocity = 0;
        evAbs[nEv] = spec->noteOffAt;
        nEv++;
    }

    for (pos = 0; pos < n; pos += bs) {
        const int len = (n - pos < bs) ? (n - pos) : bs;
        PL_MidiInEvent bev[2] = {0};

        PL_MidiOutEvent oev[PL_INSTANCE_MAX_OUT_EVENTS];
        int nbev = 0, no = 0, k;

        for (k = 0; k < nEv; k++) {
            if (evAbs[k] >= pos && evAbs[k] < pos + len) {
                bev[nbev] = ev[k];
                bev[nbev].sampleOffset = evAbs[k] - pos;
                nbev++;
            }
        }

        for (j = 0; j < nCh; j++) {
            inPtr[j]  = in[j] + pos;
            outPtr[j] = outp[j] + pos;
        }

        pl_instance_begin_block(inst, block);
        pl_instance_process(inst, (const float* const*)inPtr, outPtr,
                            nCh, nCh, len, (nbev > 0) ? bev : NULL, nbev,
                            oev, PL_INSTANCE_MAX_OUT_EVENTS, &no);
    }

    pl_level_measure_channels((const float* const*)outp, nCh, n, &win, out);
    ok = 0;

done:
    pl_instance_destroy(&inst);
    for (j = 0; j < nCh; j++) {
        free(in[j]);
        free(outp[j]);
    }
    return ok;
}
