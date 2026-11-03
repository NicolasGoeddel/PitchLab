/*
 * PitchLab - minimaler Editor (P1 + P3 + P4).
 *
 * Zeigt die erkannte Tonhoehe (Hz + Notenname + Cents) und die Konfidenz
 * sowie einen einfachen MIDI-Out-Monitor. Das UI-Update laeuft gedrosselt
 * (30 Hz) und liest ausschliesslich atomare Werte aus dem Processor.
 */

#ifndef PITCHLAB_PLUGINEDITOR_H_INCLUDED
#define PITCHLAB_PLUGINEDITOR_H_INCLUDED

#include <JuceHeader.h>

class PluginProcessor;

class PluginEditor : public juce::AudioProcessorEditor,
                     private juce::Timer
{
public:
    explicit PluginEditor(PluginProcessor&);
    ~PluginEditor() override;

    void paint(juce::Graphics&) override;
    void resized() override;

private:
    void timerCallback() override;

    PluginProcessor& processorRef;

    juce::Label titleLabel, pitchLabel, fftLabel, osampLabel;
    juce::Label bendLabel, detectLabel, midiMonitorLabel;
    juce::Label sourceLabel, referenceLabel, glideLabel, playedLabel;
    juce::Label maxVoicesLabel, voiceMixLabel, dryWetLabel, spreadLabel, voiceListLabel;
    juce::Label carrierLevelLabel;
    juce::Slider pitchSlider, glideSlider, dryWetSlider, spreadSlider, carrierLevelSlider;
    juce::ComboBox fftBox, osampBox, bendBox, sourceBox, referenceBox;
    juce::ComboBox maxVoicesBox, voiceMixBox;
    juce::ToggleButton midiToggle;

    juce::Label midiToggleLabel;

    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ComboAttachment  = juce::AudioProcessorValueTreeState::ComboBoxAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;

    std::unique_ptr<SliderAttachment> pitchAttachment;
    std::unique_ptr<SliderAttachment> glideAttachment;
    std::unique_ptr<ComboAttachment>  fftAttachment;
    std::unique_ptr<ComboAttachment>  osampAttachment;
    std::unique_ptr<ComboAttachment>  bendAttachment;
    std::unique_ptr<ComboAttachment>  sourceAttachment;
    std::unique_ptr<ComboAttachment>  referenceAttachment;
    std::unique_ptr<ButtonAttachment> midiAttachment;
    std::unique_ptr<ComboAttachment>  maxVoicesAttachment;
    std::unique_ptr<ComboAttachment>  voiceMixAttachment;
    std::unique_ptr<SliderAttachment> dryWetAttachment;
    std::unique_ptr<SliderAttachment> spreadAttachment;
    std::unique_ptr<SliderAttachment> carrierLevelAttachment;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginEditor)
};

#endif /* PITCHLAB_PLUGINEDITOR_H_INCLUDED */
