/*
 * PitchLab - eigenstaendiges Pitch-Shift-Plugin (P1 + P2 + P3 + P4).
 *
 * Analyse-Parallelpfad (P3) und MIDI-Out (P4) sind additiv: die
 * Audio-Verarbeitung (Engine/Codec) bleibt unveraendert; die gemeldete
 * Audiolatenz stammt aus der zentralen Quelle pl_latency_samples().
 * Detection/MIDI erzeugen keinen Einfluss auf den Audio-Ausgang
 * (nur Steuerpfad).
 */

#ifndef PITCHLAB_PLUGINPROCESSOR_H_INCLUDED
#define PITCHLAB_PLUGINPROCESSOR_H_INCLUDED

#include <JuceHeader.h>
#include <atomic>
#include <vector>

#include "dsp/pitch_shifter_codec.h"
#include "dsp/pl_poly_swap.h"
#include "dsp/pl_mix.h"
#include "dsp/pl_latency.h"
#include "analysis/pl_pitch_detect.h"
#include "analysis/pl_reference_track.h"
#include "midi/pl_midi_out.h"
#include "midi/pl_midi_delay.h"
#include "midi/pl_factor_resolver.h"
#include "midi/pl_bend.h"
#include "core/pl_params.h"

/* WP-20 Teil B: Anwendungsmodus des einheitlichen Parameterpfads. */
enum class PL_ParamApplyMode
{
    LIVE,   /* aus parameterChanged, inkl. Reconfigure-/Panik-Seiteneffekte */
    RESYNC  /* aus prepareToPlay/pushParametersToEngine, ohne Reconfigure */
};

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

    /* Thread-sichere UI-Abfragen (nur atomare Reads, kein Locking). */
    float getDetectedF0()       const { return uiF0.load(); }
    float getConfidence()       const { return uiConfidence.load(); }
    int   getDetectedNote()     const { return uiDetectedNote.load(); }
    float getDetectedCents()    const { return uiCents.load(); }
    int   getDetectedVoiced()   const { return uiVoiced.load(); }
    int   getMidiActiveNote()   const { return uiMidiNote.load(); }
    int   getMidiBend14()       const { return uiBend14.load(); }
    int   getReportedLatency()  const { return uiLatency.load(); }
    /* P5: gespielte Note (-1 = keine) und aktuell wirksamer (geglaetteter) Faktor. */
    int   getPlayedNote()       const { return uiPlayedNote.load(); }
    float getEffectiveFactor()  const { return uiEffectiveFactor.load(); }

    /* Dual-Input-Diagnose (nur atomare Reads): input_2 (Ref) und Modusstatus. */
    float getRefF0()      const { return uiRefF0.load(); }
    int   getRefNote()    const { return uiRefNote.load(); }
    float getRefCents()   const { return uiRefCents.load(); }
    int   getRefActive()  const { return uiRefActive.load(); }   /* belegt */
    int   getRefVoiced()  const { return uiRefVoiced.load(); }   /* f0 gueltig */
    int   getRefValid()   const { return uiRefValid.load(); }    /* Faktor aktiv */
    int   getRefEver()    const { return uiRefEver.load(); }

    /* P6: Poly-Stimmen-Anzeige (nur atomare Reads). */
    int   getActiveVoices()     const { return uiActiveVoices.load(); }
    int   getVoiceNote(int v)   const { return uiVoiceNote[v].load(); }
    int   getVoiceState(int v)  const { return uiVoiceState[v].load(); }
    int   getVoiceMax()         const { return PL_MAX_VOICES; }

private:
    void parameterChanged(const juce::String& parameterID, float newValue) override;
    void pushParametersToEngine();
    int  syncLatencyToHost();
    void timerCallback() override;

    /* WP-20 Teil B: einheitlicher Anwendungspfad. `applyParameter` enthaelt die
       Vereinigung aller Modul-Setter; `mode` steuert nur die Seiteneffekte
       (LIVE: Reconfigure/Panik, RESYNC: reine Werte-Spiegelung). */
    void applyParameter(PL_ParamId id, float value, PL_ParamApplyMode mode);
    void applyAllParameters(PL_ParamApplyMode mode);
    void applyParameterFromParams(PL_ParamId id, PL_ParamApplyMode mode);
    float parameterValue(PL_ParamId id) const;

    /* P5: Uebernimmt bei Modus-/Referenzwechsel den passenden Ziel-Faktor. */
    void applyPitchSourceTarget();

    /* Teil A: aktuelle FFT-/Oversampling-Zielkonfiguration aus den Parametern
       lesen (Choice-Indizes -> Samples/Faktor). Reine Message-Thread-Helfer. */
    int  currentFftSize()  const;
    int  currentOsamp()    const;
    /* Re-Init der Poly-Engine anfordern (nur Message-Thread, allokiert). */
    void requestPolyReconfigure();

    void* hPS = nullptr;           /* pitch_shifter-Handle (Codec) */
    int tunedChannels = 1;         /* zuletzt konfigurierte Kanalzahl */

    /* P6/Teil A: Poly-Engine ueber den Swap-Layer (zwei Instanzen, atomarer
       Austausch bei FFT-/Oversampling-Wechsel). Aktiv nur im Modus MIDI_POLY. */
    PL_PolySwap* polySwap = nullptr;
    int   polyChannels = 1;
    bool  polyPrepared = false;
    float lastDetF0 = 0.0f;
    int   lastDetVoiced = 0;
    bool  isPolyMode() const { return pitchSourceMode.load() == PL_SRC_MIDI_POLY; }

    /* Start-Snap im REFERENCE-Modus: beim ersten gueltigen Referenzwert nach
       einem Moduswechsel wird der Faktor ohne Glättung gesetzt (analog
       Attack-Snap). Atomar, damit kein Locking im Audio-Pfad noetig ist. */
    std::atomic<int> refSnapPending { 0 };

    /* P3/P4 Analyse-/MIDI-Pfad */
    PL_PitchDetector* detector = nullptr;
    PL_MidiOut*       midiOut = nullptr;
    PL_MidiDelay*     midiDelay = nullptr;

    /* Dual-Input: zweiter, unabhaengiger Detektor fuer input_2 (Referenz).
       Reiner Analyse-Parallelpfad, erhoeht die Audiolatenz nicht. */
    PL_PitchDetector*  refDetector = nullptr;
    PL_ReferenceTrack* refTrack = nullptr;

    /* P5: MIDI-In / Ziel-Faktor-Aufloesung (monophon). */
    PL_FactorResolver* resolver = nullptr;
    std::atomic<int> pitchSourceMode { 0 };   /* PL_PitchSource */

    /* Feature 3: Pitch-Bend-Offset mit eigener, schneller Glaettung
       (5..15 ms, getrennt von der 80-ms-Glide). Gilt in MIDI_MONO und
       MIDI_POLY; in FREE ohne Wirkung. */
    PL_Bend bend {};

    int polyKeyDown[128]   = {};  /* Taste physisch gedrueckt */

    /* WP-26: Dry/Wet-Mischung fuer den MONO-Pfad (FREE, REFERENCE,
       MIDI_MONO). Latenzausgeglichener Dry-Anteil + Wet-Gate; das Original
       wird nie gemutet. S5b: der Poly-Pfad mischt in der Poly-Engine ueber
       ihre eigene PL_Mix-Instanz (kein gemeinsamer Gate-Block mehr). */
    PL_Mix* monoMix = nullptr;
    /* Zuletzt auf den Mono-Dry-Tap angewandte, AKTIVE Codec-FFT. Der Dry-Tap
       wird erst nach dem tatsaechlichen Codec-Swap (Message-Thread) auf die
       neue Latenz gezogen - nie vorher. */
    int monoCodecActiveFft = 0;
    int polySustained[128] = {};  /* durch CC64 gehalten */
    int polySounding = 0;         /* Anzahl klingender Tasten/Pedalnoten */
    int polySustainDown = 0;      /* CC64 >= 64 */

    std::vector<float> monoScratch; /* input_1 / Mono-Summe, vorallokiert */
    std::vector<float> refScratch;  /* input_2 (Referenz), vorallokiert */
    long long absSample = 0;        /* absoluter Host-Sample-Zaehler */

    /* Panik-Ausloeser: Flankenerkennung von Transport-Stop und Bypass.
       Nur im Audio-Thread beruehrt (keine Locks/Allokation). */
    int wasPlaying = 0;
    int wasBypassed = 0;

    std::atomic<float> uiF0 { 0.0f };
    std::atomic<float> uiConfidence { 0.0f };
    std::atomic<int>   uiDetectedNote { -1 };
    std::atomic<float> uiCents { 0.0f };
    std::atomic<int>   uiVoiced { 0 };
    std::atomic<int>   uiMidiNote { -1 };
    std::atomic<int>   uiBend14 { 8192 };
    std::atomic<int>   uiLatency { 0 };
    std::atomic<int>   uiPlayedNote { -1 };
    std::atomic<float> uiEffectiveFactor { 1.0f };

    /* Dual-Input-Diagnose (Ref-Zeile im Editor). */
    std::atomic<float> uiRefF0 { 0.0f };
    std::atomic<int>   uiRefNote { -1 };
    std::atomic<float> uiRefCents { 0.0f };
    std::atomic<int>   uiRefActive { 0 };
    std::atomic<int>   uiRefVoiced { 0 };
    std::atomic<int>   uiRefValid { 0 };
    std::atomic<int>   uiRefEver { 0 };

    /* P6: Voice-Anzeige (nur atomare Reads im UI-Thread). */
    std::atomic<int> uiActiveVoices { 0 };
    std::atomic<int> uiVoiceNote[PL_MAX_VOICES];
    std::atomic<int> uiVoiceState[PL_MAX_VOICES];

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PluginProcessor)
};

#endif /* PITCHLAB_PLUGINPROCESSOR_H_INCLUDED */
