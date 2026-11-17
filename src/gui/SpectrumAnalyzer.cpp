/*
 * PitchLab - WP-75: Echtzeit-Analyzer (Etappe 1). Siehe SpectrumAnalyzer.h.
 *
 * Alle Berechnungen laufen im Timer (Message-Thread). Die FFT ist bewusst
 * selbst geschrieben (Radix-2, reell), damit der Analyzer ohne juce_dsp und
 * ohne zusaetzliche Modulabhaengigkeit baut.
 */

#include "SpectrumAnalyzer.h"
#include "PluginProcessor.h"

/* Pre-Emphasis: derselbe Wert wie die LPC-Analyse im Kern (eine Wahrheit,
 * WP-75: alpha folgt aus der Samplerate). */
#include "dsp/pl_lpc.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr float kFMin = 40.0f;
    constexpr float kFMax = 20000.0f;
    constexpr float kDbMax = 6.0f;
    constexpr float kDbMin = -96.0f;
    constexpr int   kEnvOrder = 64;      /* Netz-Domaene (NN-Kurve, WP-75) */
    constexpr int   kEnvOrderLpc = 64;   /* volle Ordnung (Source-Kurve) */

    inline juce::Colour inputColour()  { return juce::Colour(0xff4a90e2); } /* blau  */
    inline juce::Colour outputColour() { return juce::Colour(0xff7ed321); } /* gruen */
    inline juce::Colour sourceColour() { return juce::Colour(0xff00e5ff); } /* cyan  */
    inline juce::Colour nnColour()     { return juce::Colour(0xffff2d55); } /* rot   */
    inline juce::Colour f0Colour()     { return juce::Colour(0xffffd60a); } /* gelb  */
    inline juce::Colour cepColour()    { return juce::Colour(0xffe8e8f0); } /* weiss */
}

SpectrumAnalyzer::SpectrumAnalyzer(PluginProcessor& p) : proc(p)
{
    setOpaque(true);
    /* 15 Hz statt 30: weniger Flackern, weichere Nachführung. */
    startTimerHz(15);
}

SpectrumAnalyzer::~SpectrumAnalyzer()
{
    stopTimer();
}

void SpectrumAnalyzer::resized() {}

void SpectrumAnalyzer::timerCallback()
{
    analyse();
    repaint();
}

float SpectrumAnalyzer::xForHz(float hz) const
{
    auto r = getLocalBounds().reduced(4).toFloat();
    const float lf = std::log10(juce::jlimit(kFMin, kFMax, hz));
    return r.getX() + (lf - std::log10(kFMin))
           / (std::log10(kFMax) - std::log10(kFMin)) * r.getWidth();
}

float SpectrumAnalyzer::yForDb(float db) const
{
    auto r = getLocalBounds().reduced(4).toFloat();
    const float t = (juce::jlimit(kDbMin, kDbMax, db) - kDbMin)
                    / (kDbMax - kDbMin);
    return r.getBottom() - t * r.getHeight();
}

void SpectrumAnalyzer::forwardFft(const float* input, float* magnitudes)
{
    const int n = kFftSize;

    std::copy(input, input + n, fftRe.begin());
    std::fill(fftIm.begin(), fftIm.end(), 0.0f);

    /* Bit-Reverse-Permutation. */
    for (int i = 1, j = 0; i < n; ++i)
    {
        int bit = n >> 1;
        for (; (j & bit) != 0; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
        {
            std::swap(fftRe[(size_t) i], fftRe[(size_t) j]);
            std::swap(fftIm[(size_t) i], fftIm[(size_t) j]);
        }
    }

    /* Iterative Radix-2-Butterflies. */
    for (int len = 2; len <= n; len <<= 1)
    {
        const float ang = -juce::MathConstants<float>::twoPi / (float) len;
        const float wr = std::cos(ang);
        const float wi = std::sin(ang);
        for (int i = 0; i < n; i += len)
        {
            float cr = 1.0f;
            float ci = 0.0f;
            const int half = len >> 1;
            for (int k = 0; k < half; ++k)
            {
                const int a = i + k;
                const int b = a + half;
                const float tr = fftRe[(size_t) b] * cr
                                 - fftIm[(size_t) b] * ci;
                const float ti = fftRe[(size_t) b] * ci
                                 + fftIm[(size_t) b] * cr;
                fftRe[(size_t) b] = fftRe[(size_t) a] - tr;
                fftIm[(size_t) b] = fftIm[(size_t) a] - ti;
                fftRe[(size_t) a] += tr;
                fftIm[(size_t) a] += ti;
                const float ncr = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = ncr;
            }
        }
    }

    for (int b = 0; b < kBins; ++b)
        magnitudes[(size_t) b] = std::sqrt(fftRe[(size_t) b] * fftRe[(size_t) b]
                                         + fftIm[(size_t) b] * fftIm[(size_t) b]);
}

void SpectrumAnalyzer::computeEnvelope(const float* k, int order, float* destDb)
{
    if (order < 1)
        order = 1;
    if (order > 64)
        order = 64;

    /* Step-up: Reflexions- -> Direktform A(z) = 1 - sum a_j z^-j.
     * Vorzeichen wie lpc_from_reflection() im Kern. */
    std::fill(envCur.begin(), envCur.end(), 0.0f);
    std::fill(envNxt.begin(), envNxt.end(), 0.0f);
    envCur[0] = 1.0f;
    for (int i = 1; i <= order; ++i)
    {
        for (int j = 0; j <= order; ++j)
            envNxt[(size_t) j] = envCur[(size_t) j];
        envNxt[(size_t) i] = k[i - 1];
        for (int j = 1; j < i; ++j)
            envNxt[(size_t) j] = envCur[(size_t) j]
                                 - k[i - 1] * envCur[(size_t) (i - j)];
        for (int j = 0; j <= order; ++j)
            envCur[(size_t) j] = envNxt[(size_t) j];
    }

    /* A(e^jw) = FFT von [1, -a1, ..., -a_order, 0 ...]; Huelle = 1/|A| in dB. */
    std::fill(envWork.begin(), envWork.end(), 0.0f);
    envWork[0] = 1.0f;
    for (int i = 1; i <= order; ++i)
        envWork[(size_t) i] = -envCur[(size_t) i];
    forwardFft(envWork.data(), envMag.data());

    /* De-Emphasis-Korrektur: Die k stammen aus der Analyse des
     * PRE-emphasierten Signals (|X| = |Y| * |1 - c e^{-jw}|, c = 0.95).
     * Die Huelle aus den k ist also die Huelle von X; um sie mit dem rohen
     * Eingangsspektrum zu vergleichen, wird auf Y zurueckgerechnet:
     *   dB_Y = dB_X - 20 log10 |1 - c e^{-jw}|.
     * Reine Anzeige-Korrektur, kein Eingriff in den DSP. */
    const float pre = (float) pl_lpc_preemphasis_alpha(
        (double) proc.getSampleRate());
    for (int b = 0; b < kBins; ++b)
    {
        const float m = juce::jmax(envMag[(size_t) b], 1.0e-12f);
        const float w = juce::MathConstants<float>::twoPi
                        * (float) b / (float) kFftSize;
        const float re = 1.0f - pre * std::cos(w);
        const float im = pre * std::sin(w);
        const float dm = juce::jmax(std::sqrt(re * re + im * im), 1.0e-6f);
        const float db = -20.0f * std::log10(m)
                         - 20.0f * std::log10(dm);
        destDb[(size_t) b] = juce::jlimit(-120.0f, 60.0f, db);
    }
}

void SpectrumAnalyzer::computeCepstrumEnvelope()
{
    const int n = kFftSize;
    const int lifterLen = 128;
    const int lifterFlat = 64;

    /* log10-Spektrum symmetrisch aufbauen (reelles Zeitsignal). */
    for (int i = 0; i < n; ++i)
        fftIm[(size_t) i] = 0.0f;
    for (int i = 0; i <= kBins; ++i)
        fftRe[(size_t) i] = specInDb[(size_t) i] * 0.05f;
    for (int i = 1; i < kBins; ++i)
        fftRe[(size_t) (n - i)] = fftRe[(size_t) i];

    std::copy(fftRe.begin(), fftRe.end(), envWork.begin());
    forwardFft(envWork.data(), envMag.data());

    /* Cepstrum c[q] = FFT(log|X|)[q] / N, dann Lifter mit Cosinus-Flanke. */
    for (int q = 0; q <= lifterLen; ++q)
    {
        float w = 1.0f;
        if (q >= lifterLen)
            w = 0.0f;
        else if (q > lifterFlat)
            w = 0.5f + 0.5f * std::cos(juce::MathConstants<float>::pi
                * (float) (q - lifterFlat) / (float) (lifterLen - lifterFlat));
        cepWork[(size_t) q] = (fftRe[(size_t) q] / (float) n) * w;
    }

    /* Ruecktransformation als Kosinus-Summe (symmetrisches Cepstrum):
     * h(k) = c0 + 2 * sum c_q cos(2*pi*q*k/N); Rekursion statt cos je Term. */
    for (int k = 0; k < kBins; ++k)
    {
        const float w = juce::MathConstants<float>::twoPi * (float) k / (float) n;
        const float cw = std::cos(w);
        float cm1 = 1.0f;   /* cos((q-1)w), Start q=1 -> cos(0) */
        float cm2 = cw;     /* cos((q-2)w), Start q=1 -> cos(-w) */
        float h = cepWork[0];
        for (int q = 1; q <= lifterLen; ++q)
        {
            const float cq = 2.0f * cw * cm1 - cm2;
            h += 2.0f * cepWork[(size_t) q] * cq;
            cm2 = cm1;
            cm1 = cq;
        }
        cepDb[(size_t) k] = h * 20.0f;
    }
}

void SpectrumAnalyzer::analyse()
{
    const int n = proc.readAnalyzerSamples(timeIn.data(), timeOut.data(),
                                           kFftSize);
    validSamples = n;
    haveSpectrum = (n > 0);

    if (n > 0)
    {
        if (n < kFftSize)
        {
            std::fill(timeIn.begin() + n, timeIn.end(), 0.0f);
            std::fill(timeOut.begin() + n, timeOut.end(), 0.0f);
        }

        const float norm = (float) (kFftSize / 4);
        for (int i = 0; i < kFftSize; ++i)
        {
            const float w = 0.5f - 0.5f * std::cos(
                juce::MathConstants<float>::twoPi * (float) i
                / (float) (kFftSize - 1));
            timeIn[(size_t) i] *= w;
            timeOut[(size_t) i] *= w;
        }

        forwardFft(timeIn.data(), envMag.data());
        for (int b = 0; b < kBins; ++b)
            specInDb[(size_t) b] = 20.0f * std::log10(
                envMag[(size_t) b] / norm + 1.0e-9f);

        forwardFft(timeOut.data(), envMag.data());
        for (int b = 0; b < kBins; ++b)
            specOutDb[(size_t) b] = 20.0f * std::log10(
                envMag[(size_t) b] / norm + 1.0e-9f);
    }
    else
    {
        specInDb.fill(kDbMin);
        specOutDb.fill(kDbMin);
    }

    float kSrc[64] {};
    float kNn[64] {};
    float fac = 1.0f;
    bool nnv = false;
    proc.readFormantDiag(kSrc, kNn, &fac, nnv);
    factor = fac;
    nnValid = nnv;
    haveEnv = (kSrc[0] != 0.0f || kSrc[1] != 0.0f);

    if (haveEnv)
    {
        /* Source: alle 64 Koeffizienten wie der Kern. NN: 12 (Modell-Domaene). */
        computeEnvelope(kSrc, kEnvOrderLpc, envSrcDb.data());
        if (nnValid)
            computeEnvelope(kNn, kEnvOrder, envNnDb.data());
    }

    /* Pegelkalibrierung der LPC-Huellen: In den k steckt keine absolute
     * Verstaerkung (nur die Form). Ohne Bezug liegt die Kurve konstant zu
     * hoch und klebt am oberen Rand. Der Median-Abstand zum Input-Spektrum
     * im Band 100..5000 Hz wird als Offset addiert; beide Huellen bekommen
     * denselben Offset, damit ihr Unterschied sichtbar bleibt. */
    if (haveEnv && haveSpectrum)
    {
        const float sr = proc.getSampleRate();
        double sum = 0.0;
        int cnt = 0;
        for (int b = 1; b < kBins; ++b)
        {
            const float f = (float) b * sr / (float) kFftSize;
            if (f < 100.0f || f > 5000.0f)
                continue;
            sum += (double) specInDb[(size_t) b]
                   - (double) envSrcDb[(size_t) b];
            ++cnt;
        }
        const float off = (cnt > 0) ? (float) (sum / cnt) : 0.0f;
        for (int b = 0; b < kBins; ++b)
        {
            envSrcDb[(size_t) b] += off;
            if (nnValid)
                envNnDb[(size_t) b] += off;
        }
    }

    /* Cepstrum-Huelle aus dem Input-Spektrum (Vergleich zur LPC-Form). */
    if (haveSpectrum)
        computeCepstrumEnvelope();

    /* Anzeige-Glaettung (Ein-Pol im dB-Raum): bei 15 Hz rund 130 ms.
     * Verhindert Flackern, ohne schnelle Vokalwechsel zu verschmieren. */
    const float a = 0.30f;
    if (haveSpectrum)
    {
        if (!specSmoothInit)
        {
            std::copy(specInDb.begin(), specInDb.end(), specInSm.begin());
            std::copy(specOutDb.begin(), specOutDb.end(), specOutSm.begin());
            specSmoothInit = true;
        }
        else
        {
            for (int b = 0; b < kBins; ++b)
            {
                specInSm[(size_t) b] += (specInDb[(size_t) b]
                                         - specInSm[(size_t) b]) * a;
                specOutSm[(size_t) b] += (specOutDb[(size_t) b]
                                          - specOutSm[(size_t) b]) * a;
            }
        }
    }
    if (haveEnv)
    {
        if (!envSmoothInit)
        {
            std::copy(envSrcDb.begin(), envSrcDb.end(), envSrcSm.begin());
            if (nnValid)
                std::copy(envNnDb.begin(), envNnDb.end(), envNnSm.begin());
            envSmoothInit = true;
        }
        else
        {
            for (int b = 0; b < kBins; ++b)
            {
                envSrcSm[(size_t) b] += (envSrcDb[(size_t) b]
                                         - envSrcSm[(size_t) b]) * a;
                if (nnValid)
                    envNnSm[(size_t) b] += (envNnDb[(size_t) b]
                                            - envNnSm[(size_t) b]) * a;
            }
        }
    }
    if (haveSpectrum)
    {
        if (!cepSmoothInit)
        {
            std::copy(cepDb.begin(), cepDb.end(), cepSm.begin());
            cepSmoothInit = true;
        }
        else
        {
            for (int b = 0; b < kBins; ++b)
                cepSm[(size_t) b] += (cepDb[(size_t) b]
                                      - cepSm[(size_t) b]) * a;
        }
    }

    f0Hz = proc.getDetectedF0();
}

void SpectrumAnalyzer::paint(juce::Graphics& g)
{
    g.fillAll(juce::Colour(0xff101014));

    auto area = getLocalBounds().reduced(4).toFloat();
    if (area.isEmpty())
        return;

    /* Raster: Frequenz (log) und Pegel. */
    g.setFont(10.0f);
    {
        const float freqs[] = { 50.0f, 100.0f, 200.0f, 500.0f, 1000.0f,
                                2000.0f, 5000.0f, 10000.0f, 20000.0f };
        for (float f : freqs)
        {
            const float x = xForHz(f);
            g.setColour(juce::Colour(0xff26262e));
            g.drawVerticalLine((int) x, area.getY(), area.getBottom());
            g.setColour(juce::Colour(0xff707078));
            g.drawText((f >= 1000.0f ? juce::String(f / 1000.0f, 0) + "k"
                                     : juce::String((int) f)),
                       (int) x - 14, (int) area.getBottom() - 12, 30, 12,
                       juce::Justification::centred);
        }
        const float dbs[] = { 0.0f, -20.0f, -40.0f, -60.0f, -80.0f };
        for (float d : dbs)
        {
            const float y = yForDb(d);
            g.setColour(juce::Colour(0xff26262e));
            g.drawHorizontalLine((int) y, area.getX(), area.getRight());
            g.setColour(juce::Colour(0xff707078));
            g.drawText(juce::String((int) d),
                       (int) area.getX() + 2, (int) y - 11, 28, 12,
                       juce::Justification::centredLeft);
        }
    }

    /* Spektren. */
    auto drawSpectrum = [&g, this](const std::array<float, kBins>& db,
                                   juce::Colour colour, float thick) {
        juce::Path p;
        bool started = false;
        const float sr = proc.getSampleRate();
        for (int b = 1; b < kBins; ++b)
        {
            const float f = (float) b * sr / (float) kFftSize;
            if (f < kFMin || f > kFMax)
                continue;
            const float x = xForHz(f);
            const float y = yForDb(db[(size_t) b]);
            if (!started) { p.startNewSubPath(x, y); started = true; }
            else          { p.lineTo(x, y); }
        }
        g.setColour(colour.withAlpha(0.85f));
        g.strokePath(p, juce::PathStrokeType(thick));
    };

    if (haveSpectrum)
    {
        drawSpectrum(specInSm, inputColour(), 1.2f);
        drawSpectrum(specOutSm, outputColour(), 1.2f);
        /* Cepstrum-Huelle aus dem Input-Spektrum: glatt, weiss, 2 px. */
        drawSpectrum(cepSm, cepColour(), 2.0f);
    }

    /* LPC-Huellen (Ordnung 12). */
    if (haveEnv)
    {
        const float sr = proc.getSampleRate();
        auto drawEnv = [&g, this, sr](const std::array<float, kBins>& db,
                                      juce::Colour colour) {
            juce::Path p;
            bool started = false;
            for (int b = 1; b < kBins; ++b)
            {
                const float f = (float) b * sr / (float) kFftSize;
                if (f < kFMin || f > kFMax)
                    continue;
                const float x = xForHz(f);
                const float y = yForDb(db[(size_t) b]);
                if (!started) { p.startNewSubPath(x, y); started = true; }
                else          { p.lineTo(x, y); }
            }
            g.setColour(colour);
            g.strokePath(p, juce::PathStrokeType(2.0f));
        };
        drawEnv(envSrcSm, sourceColour());
        if (nnValid)
            drawEnv(envNnSm, nnColour());
    }

    /* F0-Marker. */
    if (f0Hz > kFMin && f0Hz < kFMax)
    {
        const float x = xForHz(f0Hz);
        g.setColour(f0Colour().withAlpha(0.8f));
        g.drawVerticalLine((int) x, area.getY(), area.getBottom());
        g.setFont(11.0f);
        g.drawText(juce::String(f0Hz, 1) + " Hz", (int) x + 3,
                   (int) area.getY() + 2, 70, 13,
                   juce::Justification::centredLeft);
    }

    /* Legende. */
    {
        auto legend = area.removeFromTop(14.0f).removeFromLeft(480.0f);
        struct Entry { juce::Colour c; const char* t; };
        const Entry entries[] = {
            { inputColour(),  "Input" },
            { outputColour(), "Output" },
            { cepColour(),    "Cepstrum" },
            { sourceColour(), "Source-k64" },
            { nnColour(),     "NN-k64" },
            { f0Colour(),     "F0" },
        };
        g.setFont(10.0f);
        float x = legend.getX();
        for (const auto& e : entries)
        {
            g.setColour(e.c);
            g.fillRect(x, legend.getY() + 3.0f, 8.0f, 8.0f);
            g.setColour(juce::Colour(0xffc8c8d0));
            g.drawText(e.t, (int) x + 11, (int) legend.getY(), 68, 12,
                       juce::Justification::centredLeft);
            x += 78.0f;
        }
    }

    /* Zustandszeile: was gerade fehlt. */
    g.setColour(juce::Colour(0xff9098a0));
    g.setFont(10.0f);
    juce::String state;
    state << (haveSpectrum ? "Signal" : "kein Signal")
          << " | Faktor " << juce::String(factor, 3)
          << (nnValid ? " | NN aktiv" : " | NN aus")
          << " | n=" << validSamples;
    g.drawText(state, (int) area.getX() + 2, (int) area.getY() + 14,
               (int) area.getWidth() - 4, 12, juce::Justification::centredLeft);
}
