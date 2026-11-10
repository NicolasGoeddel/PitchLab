/*
 * PitchLab - eigenstaendiges Pitch-Shift-Plugin (P1 + P2 + P3 + P4).
 *
 * Seit WP-30.1 ist der Prozessor ein duenner JUCE-Uebersetzer: die gesamte
 * Orchestrierung (Parameter, Moduslogik, Detection/MIDI, Mono-/Poly-Audiopfad,
 * Latenz, Service) liegt host-neutral in src/core/pl_instance.{h,c}.
 *
 * Analyse-Parallelpfad (P3) und MIDI-Out (P4) bleiben additiv; die gemeldete
 * Audiolatenz stammt aus der zentralen Quelle pl_instance_latency().
 *
 * WP-30.3: Reconfig-/Latenz-Hoheit liegt vollstaendig in pl_instance_service()
 * (GENAU EIN Control-Thread = dieser Timer). timerCallback ruft nur service()
 * und syncLatencyToHost(); processBlock ruft NIEMALS service().
 */

#ifndef PITCHLAB_PLUGINPROCESSOR_H_INCLUDED
#define PITCHLAB_PLUGINPROCESSOR_H_INCLUDED

#include <JuceHeader.h>

#include "core/pl_instance.h"
#include "core/pl_params.h"

class PluginProcessor : public juce::AudioProcessor,
                        private juce::AudioProcessorValueTreeState::Listener,
                        private juce::Timer
{
public:
    PluginProcessor();
    ~PluginProcessor() override;

    /* AudioProcessor */
    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;
    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;
    void processBlock(juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return JucePlugin_Name; }
    bool acceptsMidi() const override { return true; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    juce::AudioProcessorValueTreeState parameters;

    /* Thread-sichere UI-Abfragen: ein atomarer Kern-Snapshot, kein Locking. */
    PL_UiState uiSnapshot() const
    {
        PL_UiState u {};
        if (instance != nullptr)
            pl_instance_get_ui(instance, &u);
        return u;
    }

    float getDetectedF0()      const { return uiSnapshot().f0; }
    float getConfidence()      const { return uiSnapshot().confidence; }
    int   getDetectedNote()    const { return uiSnapshot().note; }
    float getDetectedCents()   const { return uiSnapshot().cents; }
    int   getDetectedVoiced()  const { return uiSnapshot().voiced; }
    int   getMidiActiveNote()  const { return uiSnapshot().midiNote; }
    int   getMidiBend14()      const { return uiSnapshot().bend14; }
    /* P5: gespielte Note (-1 = keine) und aktuell wirksamer (geglaetteter) Faktor. */
    int   getPlayedNote()      const { return uiSnapshot().playedNote; }
    float getEffectiveFactor() const { return uiSnapshot().effectiveFactor; }

    /* WP-45 (experimentell, NICHT im Parameter-Deskriptor):
       Betriebsart des Phase-Lock/Abbildung der Synthese:
       0 = Aus, 1 = Voll, 2 = Schmal, 3 = Traege, 4 = Gebiet,
       5 = Gradient.
       Kein Preset-/State-Einfluss, keine Automatisierung, keine Parameter-ID.
       Der Setter hinterlegt nur einen atomaren Wunsch; angewendet wird er im
       bestehenden Service-/Prepare-Pfad der Instanz. */
    void setPhaseLockMode(int mode)
    {
        if (instance != nullptr)
            pl_instance_set_phase_lock(instance, mode);
    }
    int getPhaseLockMode() const
    {
        return (instance != nullptr)
               ? pl_instance_get_phase_lock(instance) : 1;
    }

    /* WP-60 (experimentell, NICHT im Parameter-Deskriptor):
       Betriebsart der Formant-Stufe: 0 = Ignore (Default), 1 = Preserve,
       2 = Remove. Kein Preset-/State-Einfluss, keine Automatisierung, keine
       Parameter-ID. Der Setter hinterlegt nur einen atomaren Wunsch;
       angewendet wird er im Service-/Prepare-Pfad der Instanz. */
    void setFormantMode(int mode)
    {
        if (instance != nullptr)
            pl_instance_set_formant_mode(instance, mode);
    }
    int getFormantMode() const
    {
        return (instance != nullptr)
               ? pl_instance_get_formant_mode(instance) : 0;
    }

    /* Dual-Input-Diagnose (nur atomare Reads): input_2 (Ref) und Modusstatus. */
    float getRefF0()      const { return uiSnapshot().refF0; }
    int   getRefNote()    const { return uiSnapshot().refNote; }
    int   getRefActive()  const { return uiSnapshot().refActive; }   /* belegt */
    int   getRefVoiced()  const { return uiSnapshot().refVoiced; }   /* f0 gueltig */
    int   getRefValid()   const { return uiSnapshot().refValid; }    /* Faktor aktiv */

    /* P6: Poly-Stimmen-Anzeige (nur atomare Reads). */
    int   getActiveVoices()     const { return uiSnapshot().activeVoices; }
    int   getVoiceNote(int v)   const
    {
        const PL_UiState u = uiSnapshot();
        return (v >= 0 && v < PL_MAX_VOICES) ? u.voiceNote[v] : -1;
    }
    int   getVoiceState(int v)  const
    {
        const PL_UiState u = uiSnapshot();
        return (v >= 0 && v < PL_MAX_VOICES) ? u.voiceState[v] : PL_VOICE_IDLE;
    }
    int   getVoiceMax()         const { return PL_MAX_VOICES; }

private:
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void syncLatencyToHost();
    void timerCallback() override;

    /* Vollstaendiger Parameter-Snapshot aus dem APVTS (nur Message-Thread:
     * prepareToPlay/resync). Verwendet getRawParameterValue - daher NICHT im
     * processBlock benutzen. */
    PL_ParamBlock currentParamBlock() const;

    PL_Instance* instance = nullptr;

    /* WP-30.2: je PL_ParamId gecachter APVTS-Zeiger (Reihenfolge = Deskriptor).
     * In prepareToPlay gefuellt; im Audio-Thread nur noch load() je Parameter -
     * kein getRawParameterValue, kein String-Lookup, kein pl_params_index_of. */
    std::atomic<float>* paramCache[PL_PARAM_COUNT] = {};

    /* Blockzaehler fuer PL_ParamBlock.generation (nur Audio-Thread). */
    unsigned blockGeneration = 0;

    /* Panik-Ausloeser: Flankenerkennung von Transport-Stop und Bypass.
       Nur im Audio-Thread beruehrt (keine Locks/Allokation). */
    int wasPlaying = 0;
    int wasBypassed = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginProcessor)
};

#endif /* PITCHLAB_PLUGINPROCESSOR_H_INCLUDED */
