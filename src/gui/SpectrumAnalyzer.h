/*
 * PitchLab - WP-75: Echtzeit-Analyzer (Etappe 1, nur Diagnose)
 *
 * Zeigt vier Kurven ueber einer logarithmischen Frequenzachse:
 *   - Input-Spektrum  (FFT des rohen Eingangs)
 *   - Output-Spektrum (FFT des gepitchten Ausgangs)
 *   - Source-Huelle   (aus den k1..k12 der gemeinsamen LPC-Analyse)
 *   - NN-Huelle       (aus den geglaetteten Ziel-k des Netzes)
 * dazu einen Marker fuer die erkannte Grundfrequenz.
 *
 * Thread-Modell: Der Audio-Callback kopiert nur in Ringpuffer
 * (PluginProcessor); ALLE FFT-/Huellen-Berechnungen laufen hier im
 * Timer-Callback des Message-Threads. Keine Allokation im Timer (alle
 * Puffer sind Member), keine Sperren.
 *
 * Die Huelle wird bewusst in Ordnung 12 gerechnet - das ist die Domaene des
 * Netzes. A(z) = 1 - sum a_k z^-k, a aus den k per step-up-Rekursion; die
 * Magnitude von 1/|A| ergibt die glatte Huellkurve in dB.
 */

#ifndef PITCHLAB_SPECTRUMANALYZER_H_INCLUDED
#define PITCHLAB_SPECTRUMANALYZER_H_INCLUDED

#include <JuceHeader.h>

#include <array>

class PluginProcessor;

class SpectrumAnalyzer : public juce::Component,
                         private juce::Timer
{
public:
    explicit SpectrumAnalyzer(PluginProcessor&);
    ~SpectrumAnalyzer() override;

    void paint(juce::Graphics&) override;
    void resized() override;

private:
    static constexpr int kFftOrder = 11;
    static constexpr int kFftSize  = 1 << kFftOrder;   /* 2048 */
    static constexpr int kBins     = kFftSize / 2;

    void timerCallback() override;
    void analyse();
    void forwardFft(const float* input, float* magnitudes);
    /* Huelle aus Reflexionskoeffizienten bis zur gegebenen Ordnung
     * (Source: 64 wie der Kern, NN: 12 wie das Modell). */
    void computeEnvelope(const float* k, int order, float* destDb);
    void computeCepstrumEnvelope();
    float xForHz(float hz) const;
    float yForDb(float db) const;

    PluginProcessor& proc;

    std::array<float, kFftSize> timeIn {};
    std::array<float, kFftSize> timeOut {};
    std::array<float, kFftSize> fftRe {};
    std::array<float, kFftSize> fftIm {};
    std::array<float, kFftSize> envWork {};
    std::array<float, kBins> envMag {};
    std::array<float, 129> cepWork {};
    /* Direktform bis zur vollen LPC-Ordnung (64 + a0). */
    std::array<float, 65> envCur {};
    std::array<float, 65> envNxt {};
    std::array<float, kBins> specInDb {};
    std::array<float, kBins> specOutDb {};
    std::array<float, kBins> envSrcDb {};
    std::array<float, kBins> envNnDb {};

    /* Geglaettete Anzeigewerte (Ein-Pol, 15 Hz). Die Rohwerte bleiben fuer
     * die Diagnose erhalten; gezeichnet wird die geglaettete Kurve. */
    std::array<float, kBins> specInSm {};
    std::array<float, kBins> specOutSm {};
    std::array<float, kBins> envSrcSm {};
    std::array<float, kBins> envNnSm {};
    std::array<float, kBins> cepDb {};
    std::array<float, kBins> cepSm {};
    bool specSmoothInit = false;
    bool envSmoothInit = false;
    bool cepSmoothInit = false;

    int   validSamples = 0;
    float f0Hz = 0.0f;
    float factor = 1.0f;
    bool  nnValid = false;
    bool  haveEnv = false;
    bool  haveSpectrum = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (SpectrumAnalyzer)
};

#endif /* PITCHLAB_SPECTRUMANALYZER_H_INCLUDED */
