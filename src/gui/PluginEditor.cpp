/*
 * PitchLab - minimaler Editor (P1 + P3 + P4).
 */

#include "PluginEditor.h"
#include "PluginProcessor.h"

namespace
{
    juce::String noteName(int note)
    {
        static const char* names[12] = { "C", "C#", "D", "D#", "E", "F",
                                         "F#", "G", "G#", "A", "A#", "B" };
        if (note < 0 || note > 127)
            return "-";
        const int octave = note / 12 - 1;
        return juce::String(names[note % 12]) + juce::String(octave);
    }
}

PluginEditor::PluginEditor(PluginProcessor& p)
    : AudioProcessorEditor(&p), processorRef(p)
{
    titleLabel.setText(JucePlugin_Name, juce::dontSendNotification);
    titleLabel.setFont(juce::FontOptions(18.0f, juce::Font::bold));
    addAndMakeVisible(titleLabel);

    pitchLabel.setText("Pitch (semitones)", juce::dontSendNotification);
    addAndMakeVisible(pitchLabel);

    fftLabel.setText("FFT Size", juce::dontSendNotification);
    addAndMakeVisible(fftLabel);

    osampLabel.setText("Oversampling", juce::dontSendNotification);
    addAndMakeVisible(osampLabel);

    bendLabel.setText("Bend Range", juce::dontSendNotification);
    addAndMakeVisible(bendLabel);

    midiToggleLabel.setText("MIDI Out", juce::dontSendNotification);
    addAndMakeVisible(midiToggleLabel);

    detectLabel.setText("Detected: -", juce::dontSendNotification);
    detectLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(detectLabel);

    midiMonitorLabel.setText("MIDI: -", juce::dontSendNotification);
    midiMonitorLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(midiMonitorLabel);

    pitchSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    pitchSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 80, 22);
    addAndMakeVisible(pitchSlider);

    fftBox.addItemList(juce::StringArray{ "1024", "2048", "4096", "8192" }, 1);
    addAndMakeVisible(fftBox);

    osampBox.addItemList(juce::StringArray{ "4", "8" }, 1);
    addAndMakeVisible(osampBox);

    /* Bend-Range 1..24 Halbtoene (Default 2). */
    {
        juce::StringArray items;
        for (int i = 1; i <= 24; ++i)
            items.add(juce::String(i));
        bendBox.addItemList(items, 1);
    }
    addAndMakeVisible(bendBox);

    addAndMakeVisible(midiToggle);

    /* P5: MIDI-In-Steuerung + Glide. */
    sourceLabel.setText("Pitch Source", juce::dontSendNotification);
    addAndMakeVisible(sourceLabel);
    sourceBox.addItemList(juce::StringArray{ "FREE", "MIDI_MONO", "MIDI_POLY" }, 1);
    addAndMakeVisible(sourceBox);

    referenceLabel.setText("Reference", juce::dontSendNotification);
    addAndMakeVisible(referenceLabel);
    referenceBox.addItemList(juce::StringArray{ "Snap to Note", "Follow Input",
                                                "Follow Reference", "Fixed A4" }, 1);
    addAndMakeVisible(referenceBox);

    glideLabel.setText("Glide (ms)", juce::dontSendNotification);
    addAndMakeVisible(glideLabel);
    glideSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    glideSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 70, 22);
    addAndMakeVisible(glideSlider);

    playedLabel.setText("Played: -   Factor: 1.000", juce::dontSendNotification);
    playedLabel.setFont(juce::FontOptions(13.0f, juce::Font::plain));
    addAndMakeVisible(playedLabel);

    /* P6: Polyphonie-Steuerung + Voice-Anzeige. */
    maxVoicesLabel.setText("Max Voices", juce::dontSendNotification);
    addAndMakeVisible(maxVoicesLabel);
    {
        juce::StringArray items;
        for (int i = 1; i <= processorRef.getVoiceMax(); ++i)
            items.add(juce::String(i));
        maxVoicesBox.addItemList(items, 1);
    }
    addAndMakeVisible(maxVoicesBox);

    voiceMixLabel.setText("Voice Mix", juce::dontSendNotification);
    addAndMakeVisible(voiceMixLabel);
    voiceMixBox.addItemList(juce::StringArray{ "SUM_1_OVER_N", "SUM_1_OVER_SQRT_N", "AUTO_AGC" }, 1);
    addAndMakeVisible(voiceMixBox);

    dryWetLabel.setText("Dry/Wet (%)", juce::dontSendNotification);
    addAndMakeVisible(dryWetLabel);
    dryWetSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    dryWetSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 70, 22);
    addAndMakeVisible(dryWetSlider);

    spreadLabel.setText("Spread (%)", juce::dontSendNotification);
    addAndMakeVisible(spreadLabel);
    spreadSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    spreadSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 70, 22);
    addAndMakeVisible(spreadSlider);

    carrierLevelLabel.setText("Carrier Level (dB)", juce::dontSendNotification);
    addAndMakeVisible(carrierLevelLabel);
    carrierLevelSlider.setSliderStyle(juce::Slider::LinearHorizontal);
    carrierLevelSlider.setTextBoxStyle(juce::Slider::TextBoxRight, false, 70, 22);
    addAndMakeVisible(carrierLevelSlider);

    voiceListLabel.setText("Voices: -", juce::dontSendNotification);
    voiceListLabel.setFont(juce::FontOptions(12.0f, juce::Font::plain));
    addAndMakeVisible(voiceListLabel);

    pitchAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "pitchSemitones", pitchSlider);

    /* Anzeige mit Vorzeichen und zwei Dezimalstellen ("+7.00 st"). */
    pitchSlider.textFromValueFunction = [](double v) {
        juce::String s;
        if (v > 0.0)
            s << "+";
        s << juce::String(v, 2) << " st";
        return s;
    };
    pitchSlider.valueFromTextFunction = [](const juce::String& t) {
        return t.getDoubleValue();
    };
    pitchSlider.setNumDecimalPlacesToDisplay(2);
    pitchSlider.updateText();
    fftAttachment   = std::make_unique<ComboAttachment>(processorRef.parameters, "fftSize", fftBox);
    osampAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "oversampling", osampBox);
    bendAttachment  = std::make_unique<ComboAttachment>(processorRef.parameters, "bendRange", bendBox);
    midiAttachment  = std::make_unique<ButtonAttachment>(processorRef.parameters, "midiOutEnabled", midiToggle);
    sourceAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "pitchSource", sourceBox);
    referenceAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "pitchReference", referenceBox);
    glideAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "glideMs", glideSlider);
    maxVoicesAttachment = std::make_unique<ComboAttachment>(processorRef.parameters, "maxVoices", maxVoicesBox);
    voiceMixAttachment  = std::make_unique<ComboAttachment>(processorRef.parameters, "voiceMix", voiceMixBox);
    dryWetAttachment    = std::make_unique<SliderAttachment>(processorRef.parameters, "dryWet", dryWetSlider);
    spreadAttachment    = std::make_unique<SliderAttachment>(processorRef.parameters, "spread", spreadSlider);
    carrierLevelAttachment = std::make_unique<SliderAttachment>(processorRef.parameters, "carrierLevel", carrierLevelSlider);

    setSize(460, 600);
    startTimer(33);   /* ~30 Hz, gedrosseltes UI-Update */
}

PluginEditor::~PluginEditor()
{
    stopTimer();
}

void PluginEditor::timerCallback()
{
    /* Nur atomare Reads; keine Allokation im Audio-Pfad, kein Locking. */
    const float f0     = processorRef.getDetectedF0();
    const float conf   = processorRef.getConfidence();
    const int   note   = processorRef.getDetectedNote();
    const float cents  = processorRef.getDetectedCents();
    const int   voiced = processorRef.getDetectedVoiced();

    juce::String det;
    if (voiced && note >= 0) {
        det << "Detected: " << noteName(note)
            << " " << (cents >= 0.0f ? "+" : "") << juce::String(cents, 1) << " cents"
            << "  (" << juce::String(f0, 1) << " Hz)"
            << "   conf " << juce::String(conf, 2);
    } else {
        det << "Detected: -- (unvoiced)"
            << "   conf " << juce::String(conf, 2);
    }
    if (detectLabel.getText() != det)
        detectLabel.setText(det, juce::dontSendNotification);

    const int activeNote = processorRef.getMidiActiveNote();
    const int bend14     = processorRef.getMidiBend14();
    juce::String mon;
    if (activeNote >= 0) {
        /* Bend als Halbton-Abweichung anzeigen. */
        const int bendRange = (int)processorRef.parameters.getRawParameterValue("bendRange")->load();
        const double semis = ((double)bend14 - 8192.0) / 8192.0 * (double)bendRange;
        mon << "MIDI: note " << noteName(activeNote)
            << " (" << activeNote << ")   bend " << bend14
            << "  (" << juce::String(semis, 2) << " st)";
    } else {
        mon << "MIDI: --   bend " << bend14;
    }
    if (midiMonitorLabel.getText() != mon)
        midiMonitorLabel.setText(mon, juce::dontSendNotification);

    /* P5: gespielte Note + aktuell wirksamer (geglaetteter) Faktor. */
    const int played = processorRef.getPlayedNote();
    const float eff  = processorRef.getEffectiveFactor();
    juce::String pl;
    pl << "Played: " << (played >= 0 ? noteName(played) : juce::String("-"))
       << "   Factor: " << juce::String(eff, 3);
    if (playedLabel.getText() != pl)
        playedLabel.setText(pl, juce::dontSendNotification);

    /* P6: Voice-Liste (Note + Status je Stimme), gedrosselt, atomare Reads. */
    {
        const int nact = processorRef.getActiveVoices();
        juce::String vl = "Voices: " + juce::String(nact) + " active";
        const int nv = processorRef.getVoiceMax();
        for (int v = 0; v < nv; ++v) {
            const int st = processorRef.getVoiceState(v);
            if (st == PL_VOICE_IDLE)
                continue;
            const int nt = processorRef.getVoiceNote(v);
            vl << "  [" << v << "]";
            if (v == 0)
                vl << "Carrier";
            else if (nt >= 0)
                vl << noteName(nt);
            else
                vl << "-";
            if (st == PL_VOICE_STEALING)    vl << "~";
            else if (st == PL_VOICE_RELEASING) vl << "-";
        }
        if (voiceListLabel.getText() != vl)
            voiceListLabel.setText(vl, juce::dontSendNotification);
    }
}

void PluginEditor::paint(juce::Graphics& g)
{
    g.fillAll(getLookAndFeel().findColour(juce::ResizableWindow::backgroundColourId));

    g.setColour(juce::Colours::white);
    g.setFont(juce::FontOptions(11.0f, juce::Font::plain));
    g.drawText(juce::String("Ver ") + JucePlugin_VersionString,
               12, getHeight() - 24, getWidth() - 24, 18,
               juce::Justification::centredLeft, true);
}

void PluginEditor::resized()
{
    auto area = getLocalBounds().reduced(12);

    titleLabel.setBounds(area.removeFromTop(26));
    area.removeFromTop(6);

    auto row1 = area.removeFromTop(30);
    pitchLabel.setBounds(row1.removeFromLeft(120));
    pitchSlider.setBounds(row1);

    area.removeFromTop(6);
    auto row2 = area.removeFromTop(26);
    fftLabel.setBounds(row2.removeFromLeft(120));
    fftBox.setBounds(row2.removeFromLeft(120));

    area.removeFromTop(6);
    auto row3 = area.removeFromTop(26);
    osampLabel.setBounds(row3.removeFromLeft(120));
    osampBox.setBounds(row3.removeFromLeft(120));

    area.removeFromTop(6);
    auto row4 = area.removeFromTop(26);
    bendLabel.setBounds(row4.removeFromLeft(120));
    bendBox.setBounds(row4.removeFromLeft(120));

    area.removeFromTop(6);
    auto row5 = area.removeFromTop(26);
    midiToggleLabel.setBounds(row5.removeFromLeft(120));
    midiToggle.setBounds(row5.removeFromLeft(60));

    area.removeFromTop(6);
    auto row6 = area.removeFromTop(26);
    sourceLabel.setBounds(row6.removeFromLeft(120));
    sourceBox.setBounds(row6.removeFromLeft(140));

    area.removeFromTop(6);
    auto row7 = area.removeFromTop(26);
    referenceLabel.setBounds(row7.removeFromLeft(120));
    referenceBox.setBounds(row7.removeFromLeft(160));

    area.removeFromTop(6);
    auto row8 = area.removeFromTop(30);
    glideLabel.setBounds(row8.removeFromLeft(120));
    glideSlider.setBounds(row8);

    area.removeFromTop(6);
    auto row9 = area.removeFromTop(26);
    maxVoicesLabel.setBounds(row9.removeFromLeft(120));
    maxVoicesBox.setBounds(row9.removeFromLeft(80));

    area.removeFromTop(6);
    auto row10 = area.removeFromTop(26);
    voiceMixLabel.setBounds(row10.removeFromLeft(120));
    voiceMixBox.setBounds(row10.removeFromLeft(160));

    area.removeFromTop(6);
    auto row11 = area.removeFromTop(30);
    dryWetLabel.setBounds(row11.removeFromLeft(120));
    dryWetSlider.setBounds(row11);

    area.removeFromTop(6);
    auto row12 = area.removeFromTop(30);
    spreadLabel.setBounds(row12.removeFromLeft(120));
    spreadSlider.setBounds(row12);

    area.removeFromTop(6);
    auto rowCarrier = area.removeFromTop(30);
    carrierLevelLabel.setBounds(rowCarrier.removeFromLeft(120));
    carrierLevelSlider.setBounds(rowCarrier);

    area.removeFromTop(10);
    voiceListLabel.setBounds(area.removeFromTop(24));
    area.removeFromTop(4);
    playedLabel.setBounds(area.removeFromTop(24));
    area.removeFromTop(4);
    detectLabel.setBounds(area.removeFromTop(24));
    area.removeFromTop(4);
    midiMonitorLabel.setBounds(area.removeFromTop(24));
}
