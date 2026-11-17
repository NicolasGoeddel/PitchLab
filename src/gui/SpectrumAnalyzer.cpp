/*
 * PitchLab - WP-75: Echtzeit-Analyzer (Etappe 1). Siehe SpectrumAnalyzer.h.
 *
 * Alle Berechnungen laufen im Timer (Message-Thread). Die FFT ist bewusst
 * selbst geschrieben (Radix-2, reell), damit der Analyzer ohne juce_dsp und
 * ohne zusaetzliche Modulabhaengigkeit baut.
 */

#include "SpectrumAnalyzer.h"
#include "PluginProcessor.h"

#include <algorithm>
#include <cmath>

namespace
{
    constexpr float kFMin = 40.0f;
    constexpr float kFMax = 20000.0f;
    constexpr float kDbMax = 6.0f;
    constexpr float kDbMin = -96.0f;
    constexpr int   kEnvOrder = 12;

    inline juce::Colour inputColour()  { return juce::Colour(0xff4a90e2); } /* blau  */
    inline juce::Colour outputColour() { return juce::Colour(0xff7ed321); } /* gruen */
    inline juce::Colour sourceColour() { return juce::Colour(0xff00e5ff); } /* cyan  */
    inline juce::Colour nnColour()     { return juce::Colour(0xffff2d55); } /* rot   */
    inline juce::Colour f0Colour()     { return juce::Colour(0xffffd60a); } /* gelb  */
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

void SpectrumAnalyzer::computeEnvelope(const float* k, float* destDb)
{
    /* Step-up: Reflexions- -> Direktform A(z) = 1 - sum a_j z^-j.
     * Vorzeichen wie lpc_from_reflection() im Kern. */
    float cur[kEnvOrder + 1] {};
    float nxt[kEnvOrder + 1] {};
    cur[0] = 1.0f;
    for (int i = 1; i <= kEnvOrder; ++i)
    {
        for (int j = 0; j <= kEnvOrder; ++j)
            nxt[j] = cur[j];
        nxt[i] = k[i - 1];
        for (int j = 1; j < i; ++j)
            nxt[j] = cur[j] - k[i - 1] * cur[i - j];
        for (int j = 0; j <= kEnvOrder; ++j)
            cur[j] = nxt[j];
    }

    /* A(e^jw) = FFT von [1, -a1, ..., -a12, 0 ...]; Huelle = 1/|A| in dB. */
    std::fill(envWork.begin(), envWork.end(), 0.0f);
    envWork[0] = 1.0f;
    for (int i = 1; i <= kEnvOrder; ++i)
        envWork[(size_t) i] = -cur[i];
    forwardFft(envWork.data(), envMag.data());

    for (int b = 0; b < kBins; ++b)
    {
        const float m = juce::jmax(envMag[(size_t) b], 1.0e-12f);
        destDb[(size_t) b] = juce::jlimit(-120.0f, 60.0f,
                                          -20.0f * std::log10(m));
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

    float kSrc[12] {};
    float kNn[12] {};
    float fac = 1.0f;
    bool nnv = false;
    proc.readFormantDiag(kSrc, kNn, &fac, nnv);
    factor = fac;
    nnValid = nnv;
    haveEnv = (kSrc[0] != 0.0f || kSrc[1] != 0.0f);

    if (haveEnv)
    {
        computeEnvelope(kSrc, envSrcDb.data());
        if (nnValid)
            computeEnvelope(kNn, envNnDb.data());
    }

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
        auto legend = area.removeFromTop(14.0f).removeFromLeft(430.0f);
        struct Entry { juce::Colour c; const char* t; };
        const Entry entries[] = {
            { inputColour(),  "Input" },
            { outputColour(), "Output" },
            { sourceColour(), "Source-k" },
            { nnColour(),     "NN-k" },
            { f0Colour(),     "F0" },
        };
        g.setFont(10.0f);
        float x = legend.getX();
        for (const auto& e : entries)
        {
            g.setColour(e.c);
            g.fillRect(x, legend.getY() + 3.0f, 8.0f, 8.0f);
            g.setColour(juce::Colour(0xffc8c8d0));
            g.drawText(e.t, (int) x + 11, (int) legend.getY(), 62, 12,
                       juce::Justification::centredLeft);
            x += 84.0f;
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
