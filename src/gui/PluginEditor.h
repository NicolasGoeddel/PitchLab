/*
 * PitchLab - Editor (P1 + P3 + P4 + Parameter-Vollstaendigkeit).
 *
 * Zeigt die erkannte Tonhoehe (Hz + Notenname + Cents) und die Konfidenz
 * sowie einen einfachen MIDI-Out-Monitor. Das UI-Update laeuft gedrosselt
 * (30 Hz) und liest ausschliesslich atomare Werte aus dem Processor.
 *
 * Alle registrierten Parameter sind an ein Control gebunden (Abschnitte
 * "Pitch", "Voices", "MIDI", "Detection"); U1 prueft dies automatisch.
 */

#ifndef PITCHLAB_PLUGINEDITOR_H_INCLUDED
#define PITCHLAB_PLUGINEDITOR_H_INCLUDED

#include <JuceHeader.h>

#include "core/pl_params.h"   /* WP-99: PL_STACK_MAX_SLOTS */
#include "SpectrumAnalyzer.h"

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

    /* WP-75: Echtzeit-Analyzer (Input/Output-Spektrum, Source- und NN-Huelle).
     * Zeichnet im eigenen Timer, liest nur Ringpuffer/Snapshot aus dem
     * Processor - kein Zugriff auf den Audio-Thread. */
    SpectrumAnalyzer analyzer;

    /* Abschnitts-Ueberschriften. */
    juce::Label pitchSection, voicesSection, harmonySection, midiSection,
                detectionSection;

    juce::Label titleLabel;
    juce::Label pitchLabel, fftLabel, osampLabel;
    juce::Label maxVoicesLabel, voiceMixLabel, voiceUnisonLabel,
                dryWetLabel, spreadLabel;
    juce::Label motorLabel;
    juce::Label psyncWindowLabel;
    juce::Label multiResShortLabel;
    juce::Label multiResSplitLabel;
    juce::Label formantShiftLabel;
    juce::Label formantMixLabel;
    juce::Label lpcOrderLabel;
    juce::Label phaseLockLabel;
    juce::Label formantLabel;
    juce::Label formantModelLabel;
    juce::Label beatboxBypassLabel;
    /* WP-81a: diatonischer Skalen-Harmonizer. */
    juce::Label harmonyKeyLabel, harmonyScaleLabel, harmonyVoicingLabel,
                harmonyTrackLabel, harmonyPullLabel, harmonyMotionLabel;
    /* WP-82/WP-99c: Voice-Humanizing. */
    juce::Label humanizeAmountLabel, humanizeTimingLabel, humanizeDriftLabel,
                humanizeScoopLabel, humanizeDynamicsLabel,
                humanizeFormantSpreadLabel, humanizeRetriggerLabel;
    /* WP-81c/81d: acht freie Custom-Choir-Slots. */
    juce::Label harmonySlotLabels[8];
    /* WP-99: Fixed-Stack-Slots und Fill-Schalter. */
    juce::Label stackSlotLabels[PL_STACK_MAX_SLOTS];
    juce::Label stackFillLabel;
    juce::Label midiToggleLabel, bendLabel, pitchWheelLabel;
    juce::Label sourceLabel, referenceLabel;
    juce::Label fixedNoteLabel, glideLabel;
    /* WP-92: Choir Tone und Portamento. */
    juce::Label choirBassLabel, choirAirLabel, portamentoLabel;
    juce::Label velocityFloorLabel, velocityCeilingLabel;
    juce::Label velocityDepthLabel, modDepthLabel, aftertouchLabel;
    juce::Label a4Label, confidenceGateLabel, pitchThresholdLabel;
    juce::Label pitchMinLabel, pitchMaxLabel, trackingLabel;
    /* WP-95: Detection-Profil und Eingangspegel-Gate. */
    juce::Label detectionProfileLabel, levelGateLabel;
    /* WP-96: Detector Sync und Wet Attack Swell. */
    juce::Label detectorSyncModeLabel, detectorSyncLabel, wetAttackSwellLabel;
    /* WP-97: umschaltbare Detektoren + getrennte Sidechain-Erkennung. */
    juce::Label pitchDetectorLabel, refPitchDetectorLabel;
    juce::Label refDetectionProfileLabel;
    juce::Label refPitchMinLabel, refPitchMaxLabel, refLevelGateLabel;

    /* Monitoring. */
    juce::Label detectLabel, midiMonitorLabel, playedLabel, voiceListLabel;

    /* WP-45: Build-Info (Version, Commit-Hash, Zeitstempel, dirty) fuer die
       Fusszeile. Wird einmalig im Konstruktor (Message-Thread) gebaut. */
    juce::String buildInfoText;

    /* Dual-Input-Diagnose: zwei feste Monospace-Zeilen (In 1 / Ref). */
    juce::Label in1DiagLabel, refDiagLabel;

    juce::Slider pitchSlider, dryWetSlider, spreadSlider;
    juce::Slider psyncWindowSlider;
    juce::Slider multiResSplitSlider;
    juce::Slider formantShiftSlider;
    juce::Slider formantMixSlider;
    juce::Slider lpcOrderSlider;
    juce::Slider glideSlider, velocityFloorSlider, velocityCeilingSlider;
    /* WP-92: Wet-Bus-Shelves. */
    juce::Slider choirBassSlider, choirAirSlider;
    juce::Slider pitchWheelSlider, velocityDepthSlider, modDepthSlider;
    juce::Slider a4Slider, confidenceGateSlider, pitchThresholdSlider;
    juce::Slider pitchMinSlider, pitchMaxSlider, trackingSlider;
    /* WP-95: Eingangspegel-Gate (-66..-20 dBFS). */
    juce::Slider levelGateSlider;
    /* WP-96: Detector Sync (0..80 ms) und Wet Attack Swell (0..60 ms). */
    juce::Slider detectorSyncSlider, wetAttackSwellSlider;
    /* WP-97: Sidechain-Suchbereich und -Pegelgate. */
    juce::Slider refPitchMinSlider, refPitchMaxSlider, refLevelGateSlider;
    juce::Slider harmonyTrackSlider, harmonyPullSlider, harmonyMotionSlider;
    /* WP-82/WP-99c: Voice-Humanizing. */
    juce::Slider humanizeAmountSlider, humanizeTimingSlider,
                 humanizeDriftSlider, humanizeScoopSlider,
                 humanizeDynamicsSlider, humanizeFormantSpreadSlider,
                 humanizeRetriggerSlider;
    /* WP-99: acht Halbton-Offsets (-25 = Off, -24..+24 st). Einzelne
     * Member (statt Array), damit die statische UI-Bindungspruefung die
     * Control-Variablen in den make_unique-Attachments erkennt. */
    juce::Slider stackSlot1Slider, stackSlot2Slider, stackSlot3Slider,
                 stackSlot4Slider, stackSlot5Slider, stackSlot6Slider,
                 stackSlot7Slider, stackSlot8Slider;

    juce::ComboBox fftBox, osampBox, maxVoicesBox, voiceMixBox;
    /* WP-100: Voice Unison (Off 1x / 2x / 3x / 4x / Fill). */
    juce::ComboBox voiceUnisonBox;
    juce::ComboBox bendBox, aftertouchBox, sourceBox, referenceBox, fixedNoteBox;
    juce::ComboBox motorBox, multiResShortBox;
    /* WP-92/WP-100c: Portamento als stufenloser ms-Slider (-1..501). */
    juce::Slider portamentoSlider;
    /* WP-95: Detection-Profil (Vocal / Bass). */
    juce::ComboBox detectionProfileBox;
    /* WP-96b: Detector Sync (Off / Auto / Manual). */
    juce::ComboBox detectorSyncModeBox;
    /* WP-97: Detektor-Verfahren (YIN / YIN Fast / MPM) und Sidechain-Profil. */
    juce::ComboBox pitchDetectorBox, refPitchDetectorBox, refDetectionProfileBox;

    juce::ToggleButton midiToggle;
    /* WP-99: Fill to Max Voices. */
    juce::ToggleButton stackFillToggle;
    /* WP-81b: Chord Hold fuer den MIDI-Chord-Modus. */
    juce::ToggleButton harmonyChordHoldToggle;
    /* WP-81c: Avoid Lead. */
    juce::ToggleButton harmonyAvoidLeadToggle;
    juce::TextButton   multiResAutoButton;

    /* WP-45 / Paket E.3: Auswahl der Phase-Lock-Betriebsart
       (Aus / Phase-Lock / Gebiet). Absichtlich KEIN Parameter-Attachment:
       kein Preset-/State-Einfluss, keine Automatisierung, keine Parameter-ID. */
    juce::ComboBox phaseLockBox;

    /* WP-61: Betriebsart der Formant-Stufe (aus / bewahren / entfernen) als
       echter Deskriptor-Parameter `formantMode`. Die Bindung erfolgt per
       ComboAttachment (Preset-/State-Einfluss, wie die uebrigen Parameter). */
    juce::ComboBox formantBox;
    juce::ComboBox formantModelBox;
    juce::ComboBox beatboxBypassBox;
    juce::ComboBox harmonyKeyBox, harmonyScaleBox, harmonyVoicingBox;
    juce::ComboBox harmonySlot1Box, harmonySlot2Box, harmonySlot3Box,
                   harmonySlot4Box, harmonySlot5Box, harmonySlot6Box,
                   harmonySlot7Box, harmonySlot8Box;

    using SliderAttachment = juce::AudioProcessorValueTreeState::SliderAttachment;
    using ComboAttachment  = juce::AudioProcessorValueTreeState::ComboBoxAttachment;
    using ButtonAttachment = juce::AudioProcessorValueTreeState::ButtonAttachment;

    std::unique_ptr<SliderAttachment> pitchAttachment;
    std::unique_ptr<ComboAttachment>  fftAttachment;
    std::unique_ptr<ComboAttachment>  osampAttachment;
    std::unique_ptr<ComboAttachment>  maxVoicesAttachment;
    std::unique_ptr<ComboAttachment>  voiceMixAttachment;
    std::unique_ptr<ComboAttachment>  voiceUnisonAttachment;
    std::unique_ptr<ComboAttachment>  motorAttachment;
    std::unique_ptr<SliderAttachment> psyncWindowAttachment;
    std::unique_ptr<ComboAttachment>  multiResShortAttachment;
    std::unique_ptr<SliderAttachment> multiResSplitAttachment;
    std::unique_ptr<ComboAttachment>  formantModeAttachment;
    std::unique_ptr<ComboAttachment>  formantModelAttachment;
    std::unique_ptr<ComboAttachment>  beatboxBypassAttachment;
    std::unique_ptr<ComboAttachment>  harmonyKeyAttachment;
    std::unique_ptr<ComboAttachment>  harmonyScaleAttachment;
    std::unique_ptr<ComboAttachment>  harmonyVoicingAttachment;
    std::unique_ptr<SliderAttachment> harmonyTrackAttachment;
    std::unique_ptr<SliderAttachment> harmonyPullAttachment;
    std::unique_ptr<SliderAttachment> harmonyMotionAttachment;
    std::unique_ptr<ButtonAttachment> harmonyChordHoldAttachment;
    std::unique_ptr<ButtonAttachment> harmonyAvoidLeadAttachment;
    std::unique_ptr<SliderAttachment> humanizeAmountAttachment;
    std::unique_ptr<SliderAttachment> humanizeTimingAttachment;
    std::unique_ptr<SliderAttachment> humanizeDriftAttachment;
    std::unique_ptr<SliderAttachment> humanizeScoopAttachment;
    std::unique_ptr<SliderAttachment> humanizeDynamicsAttachment;
    std::unique_ptr<SliderAttachment> humanizeFormantSpreadAttachment;
    std::unique_ptr<SliderAttachment> humanizeRetriggerAttachment;
    std::unique_ptr<ComboAttachment>  harmonySlotAttachments[8];
    /* WP-99: Fixed-Stack-Bindungen. */
    std::unique_ptr<SliderAttachment> stackSlotAttachments[PL_STACK_MAX_SLOTS];
    std::unique_ptr<ButtonAttachment> stackFillAttachment;
    std::unique_ptr<SliderAttachment> formantShiftAttachment;
    std::unique_ptr<SliderAttachment> formantMixAttachment;
    std::unique_ptr<SliderAttachment> lpcOrderAttachment;
    std::unique_ptr<SliderAttachment> pitchMinAttachment;
    std::unique_ptr<SliderAttachment> pitchMaxAttachment;
    std::unique_ptr<SliderAttachment> trackingAttachment;
    std::unique_ptr<SliderAttachment> dryWetAttachment;
    std::unique_ptr<SliderAttachment> spreadAttachment;
    std::unique_ptr<ButtonAttachment> midiAttachment;
    std::unique_ptr<ComboAttachment>  bendAttachment;
    std::unique_ptr<SliderAttachment> pitchWheelAttachment;
    std::unique_ptr<SliderAttachment> velocityDepthAttachment;
    std::unique_ptr<SliderAttachment> modDepthAttachment;
    std::unique_ptr<ComboAttachment>  aftertouchAttachment;
    std::unique_ptr<ComboAttachment>  sourceAttachment;
    std::unique_ptr<ComboAttachment>  referenceAttachment;
    std::unique_ptr<ComboAttachment>  fixedNoteAttachment;
    std::unique_ptr<SliderAttachment> glideAttachment;
    std::unique_ptr<SliderAttachment> choirBassAttachment;
    std::unique_ptr<SliderAttachment> choirAirAttachment;
    std::unique_ptr<SliderAttachment> portamentoAttachment;
    std::unique_ptr<SliderAttachment> velocityFloorAttachment;
    std::unique_ptr<SliderAttachment> velocityCeilingAttachment;
    std::unique_ptr<SliderAttachment> a4Attachment;
    std::unique_ptr<SliderAttachment> confidenceGateAttachment;
    std::unique_ptr<SliderAttachment> pitchThresholdAttachment;
    /* WP-95. */
    std::unique_ptr<ComboAttachment>  detectionProfileAttachment;
    std::unique_ptr<SliderAttachment> levelGateAttachment;
    /* WP-96. */
    std::unique_ptr<ComboAttachment>  detectorSyncModeAttachment;
    std::unique_ptr<SliderAttachment> detectorSyncAttachment;
    std::unique_ptr<SliderAttachment> wetAttackSwellAttachment;
    /* WP-97. */
    std::unique_ptr<ComboAttachment>  pitchDetectorAttachment;
    std::unique_ptr<ComboAttachment>  refPitchDetectorAttachment;
    std::unique_ptr<ComboAttachment>  refDetectionProfileAttachment;
    std::unique_ptr<SliderAttachment> refPitchMinAttachment;
    std::unique_ptr<SliderAttachment> refPitchMaxAttachment;
    std::unique_ptr<SliderAttachment> refLevelGateAttachment;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginEditor)
};

#endif /* PITCHLAB_PLUGINEDITOR_H_INCLUDED */
