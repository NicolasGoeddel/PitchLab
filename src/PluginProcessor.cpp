/*
 * PitchLab - eigenstaendiges Pitch-Shift-Plugin (P1 + P2 + P3 + P4).
 */

#include "PluginProcessor.h"
#include "gui/PluginEditor.h"
#include "dsp/pl_carrier_gain.h"

namespace
{
    /* Schema-Marker fuer die Reference-Semantik / Quellmodi.
       - States mit Schema < 2: altes 3er-Referenzschema (ABSOLUTE/RELATIVE_INPUT/
         FIXED_A4), pitchSource 0/1/2.
       - Schema 2: 4er-Referenzliste inkl. "Follow Reference", pitchSource 0/1/2.
       - Schema 3 (aktuell): "Follow Reference" ist durch pitchSource=REFERENCE
         ersetzt; pitchSource 0/1/2/3, pitchReference nur noch 0/1/2.
       Alle aelteren States werden in setStateInformation() migriert. */
    constexpr int PL_REFERENCE_SCHEMA = 3;

    /* Parameter laut Spezifikation Abschnitt H (nur die fuer P1-P4
       vorgesehenen). Bestehende Parameter bleiben unveraendert. */
    /* Liest den globalen Halbton-Offset (Parameter pitchSemitones) thread-safe. */
    float readPitchSemitones(const juce::AudioProcessorValueTreeState& state)
    {
        if (auto* p = state.getRawParameterValue("pitchSemitones"))
            return p->load();
        return 0.0f;
    }

    /* Formatierung "+7.00 st" / "-12.00 st" (Host-Anzeige). */
    juce::String formatSemitones(float v, int)
    {
        juce::String s;
        if (v > 0.0f)
            s << "+";
        s << juce::String(v, 2) << " st";
        return s;
    }

    /* Notenname + Nummer fuer die Fixed-Referenznote, z. B. "A4 (69)". */
    juce::String formatNoteName(int note)
    {
        static const char* kNames[12] = {
            "C", "C#", "D", "D#", "E", "F",
            "F#", "G", "G#", "A", "A#", "B"
        };
        const int n = juce::jlimit(0, 127, note);
        const int octave = n / 12 - 1;   /* MIDI 69 = A4, 48 = C3 */
        return juce::String(kNames[n % 12]) + juce::String(octave)
             + " (" + juce::String(n) + ")";
    }

    juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

        /* Pitch als Halbtoene (-24..+24, Schritt 0.01, Default 0).
           Intern wird 2^(semitones/12) gebildet (0.25..4.0). */
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "pitchSemitones", 1 },
            "Pitch (semitones)",
            juce::NormalisableRange<float>(-24.0f, 24.0f, 0.01f),
            0.0f,
            juce::AudioParameterFloatAttributes()
                .withLabel("st")
                .withStringFromValueFunction(formatSemitones)));

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{ "fftSize", 1 },
            "FFT Size",
            juce::StringArray{ "1024", "2048", "4096", "8192" },
            2,
            juce::AudioParameterChoiceAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{ "oversampling", 1 },
            "Oversampling",
            juce::StringArray{ "4", "8" },
            0,
            juce::AudioParameterChoiceAttributes().withAutomatable(false)));

        /* P3: Detection-Parameter (nicht automatisierbar). */
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "a4", 1 },
            "A4 Reference",
            juce::NormalisableRange<float>(400.0f, 480.0f, 0.1f),
            440.0f,
            juce::AudioParameterFloatAttributes()
                .withAutomatable(false)
                .withStringFromValueFunction([](float v, int) {
                    return juce::String(v, 1) + " Hz";
                })));

        /* Problem 3: Referenz-Note des Fixed-Modus (MIDI 0..127, Default 69 =
           A4). Nicht automatisierbar; Anzeige mit Notenname UND Nummer.
           Wirkt nur im Modus "Fixed A4" und laesst pitchSemitones unberuehrt. */
        params.push_back(std::make_unique<juce::AudioParameterInt>(
            juce::ParameterID{ "fixedReferenceNote", 1 },
            "Fixed Reference Note",
            0, 127, 69,
            juce::AudioParameterIntAttributes()
                .withAutomatable(false)
                .withStringFromValueFunction([](int v, int) {
                    return formatNoteName(v);
                })));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "confidenceGate", 1 },
            "Confidence Gate",
            juce::NormalisableRange<float>(0.0f, 1.0f, 0.01f),
            0.7f,
            juce::AudioParameterFloatAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "pitchThreshold", 1 },
            "CMNDF Threshold",
            juce::NormalisableRange<float>(0.05f, 0.5f, 0.001f),
            0.15f,
            juce::AudioParameterFloatAttributes().withAutomatable(false)));

        /* P4: MIDI-Out (midiOutEnabled automatisierbar, bendRange nicht). */
        params.push_back(std::make_unique<juce::AudioParameterBool>(
            juce::ParameterID{ "midiOutEnabled", 1 },
            "MIDI Out",
            true));

        params.push_back(std::make_unique<juce::AudioParameterInt>(
            juce::ParameterID{ "bendRange", 1 },
            "Bend Range",
            1, 24, 2,
            juce::AudioParameterIntAttributes()
                .withAutomatable(false)
                .withStringFromValueFunction([](int v, int) {
                    return juce::String(v) + " st";
                })));

        /* P5: MIDI-In monophon. pitchSource/pitchReference nicht
           automatisierbar (Moduswechsel wuerde Re-Init/Crossfade ausloesen);
           glideMs ist automatisierbar. FREE bleibt Default, damit bestehende
           Sessions unveraendert klingen. */
        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{ "pitchSource", 1 },
            "Pitch Source",
            juce::StringArray{ "FREE", "Input 2", "MIDI_MONO", "MIDI_POLY" },
            0,
            juce::AudioParameterChoiceAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{ "pitchReference", 1 },
            "Pitch Reference",
            juce::StringArray{ "Snap to Note", "Follow Input", "Fixed A4" },
            0,
            juce::AudioParameterChoiceAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "glideMs", 1 },
            "Glide",
            /* 0 = Glide aus (sofortiger Sprung); Start neuer Stimmen ist
               ohnehin immer sofort (Snap), siehe pl_voice_pool_note_on. */
            juce::NormalisableRange<float>(0.0f, 300.0f, 1.0f),
            80.0f,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float v, int) {
                    return juce::String(v, 1) + " ms";
                })));

        /* P6: Polyphonie. maxVoices 1..8 (Default 4), nicht automatisierbar;
           voiceMix (3 Modi, nicht autom.); dryWet und spread automatisierbar. */
        params.push_back(std::make_unique<juce::AudioParameterInt>(
            juce::ParameterID{ "maxVoices", 1 },
            "Max Voices",
            1, PL_MAX_VOICES, 4,
            juce::AudioParameterIntAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterChoice>(
            juce::ParameterID{ "voiceMix", 1 },
            "Voice Mix",
            juce::StringArray{ "SUM_1_OVER_N", "SUM_1_OVER_SQRT_N", "AUTO_AGC" },
            0,
            juce::AudioParameterChoiceAttributes().withAutomatable(false)));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "dryWet", 1 },
            "Dry/Wet",
            juce::NormalisableRange<float>(0.0f, 100.0f, 0.1f),
            100.0f));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "spread", 1 },
            "Spread",
            juce::NormalisableRange<float>(0.0f, 100.0f, 0.1f),
            35.0f));

        /* Carrier-Level: skaliert NUR Stimme 0 im Wet-Mix (-60..+12 dB).
           -60 dB gilt als stumm (-inf). Wirkt nach der Voice-Mix-Normierung
           als eigener Stimmpegel. Automatisierbar. */
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "carrierLevel", 1 },
            "Carrier Level",
            juce::NormalisableRange<float>(-60.0f, 12.0f, 0.1f),
            0.0f,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float v, int) {
                    if (v <= -60.0f)
                        return juce::String("-inf dB");
                    return juce::String(v, 1) + " dB";
                })));

        /* Velocity-Kennlinie aus dem Pegel (RMS ~50 ms -> dBFS -> MIDI 1..127).
           Beide automatisierbar. Intern wird ceiling <= floor sortiert. */
        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "velocityFloor", 1 },
            "Velocity Floor",
            juce::NormalisableRange<float>(-90.0f, -12.0f, 0.1f),
            -48.0f,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float v, int) {
                    return juce::String(v, 1) + " dBFS";
                })));

        params.push_back(std::make_unique<juce::AudioParameterFloat>(
            juce::ParameterID{ "velocityCeiling", 1 },
            "Velocity Ceiling",
            juce::NormalisableRange<float>(-30.0f, 0.0f, 0.1f),
            -6.0f,
            juce::AudioParameterFloatAttributes()
                .withStringFromValueFunction([](float v, int) {
                    return juce::String(v, 1) + " dBFS";
                })));

        return { params.begin(), params.end() };
    }
}

PluginProcessor::PluginProcessor()
    : AudioProcessor(BusesProperties()
                        .withInput("Input", juce::AudioChannelSet::stereo(), true)
                        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      parameters(*this, nullptr, "PITCHLAB_SETTINGS", createParameterLayout())
{
    pitch_shifter_create(&hPS);

    detector    = pl_pitch_detect_create();
    refDetector = pl_pitch_detect_create();
    refTrack    = pl_reference_track_create();
    midiOut   = pl_midi_out_create();
    midiDelay = pl_midi_delay_create(2048);
    resolver  = pl_factor_resolver_create();
    polySwap  = pl_poly_swap_create();
    outGate   = pl_output_gate_create();

    /* Feature 3: Bend-Glaettung initialisieren (echte Rate folgt in prepare). */
    pl_bend_init(&bend, 48000.0);

    parameters.addParameterListener("pitchSemitones", this);
    parameters.addParameterListener("fftSize", this);
    parameters.addParameterListener("oversampling", this);
    parameters.addParameterListener("a4", this);
    parameters.addParameterListener("confidenceGate", this);
    parameters.addParameterListener("pitchThreshold", this);
    parameters.addParameterListener("fixedReferenceNote", this);
    parameters.addParameterListener("midiOutEnabled", this);
    parameters.addParameterListener("bendRange", this);
    parameters.addParameterListener("pitchSource", this);
    parameters.addParameterListener("pitchReference", this);
    parameters.addParameterListener("glideMs", this);
    parameters.addParameterListener("maxVoices", this);
    parameters.addParameterListener("voiceMix", this);
    parameters.addParameterListener("dryWet", this);
    parameters.addParameterListener("spread", this);
    parameters.addParameterListener("carrierLevel", this);
    parameters.addParameterListener("velocityFloor", this);
    parameters.addParameterListener("velocityCeiling", this);

    for (int v = 0; v < PL_MAX_VOICES; ++v) {
        uiVoiceNote[v].store(-1);
        uiVoiceState[v].store(PL_VOICE_IDLE);
    }

    startTimer(50);
}

PluginProcessor::~PluginProcessor()
{
    stopTimer();
    parameters.removeParameterListener("pitchSemitones", this);
    parameters.removeParameterListener("fftSize", this);
    parameters.removeParameterListener("oversampling", this);
    parameters.removeParameterListener("a4", this);
    parameters.removeParameterListener("confidenceGate", this);
    parameters.removeParameterListener("pitchThreshold", this);
    parameters.removeParameterListener("fixedReferenceNote", this);
    parameters.removeParameterListener("midiOutEnabled", this);
    parameters.removeParameterListener("bendRange", this);
    parameters.removeParameterListener("pitchSource", this);
    parameters.removeParameterListener("pitchReference", this);
    parameters.removeParameterListener("glideMs", this);
    parameters.removeParameterListener("maxVoices", this);
    parameters.removeParameterListener("voiceMix", this);
    parameters.removeParameterListener("dryWet", this);
    parameters.removeParameterListener("spread", this);
    parameters.removeParameterListener("carrierLevel", this);
    parameters.removeParameterListener("velocityFloor", this);
    parameters.removeParameterListener("velocityCeiling", this);

    pl_pitch_detect_destroy(&detector);
    pl_pitch_detect_destroy(&refDetector);
    pl_reference_track_destroy(&refTrack);
    pl_midi_out_destroy(&midiOut);
    pl_midi_delay_destroy(&midiDelay);
    pl_factor_resolver_destroy(&resolver);
    if (polySwap != nullptr)
        pl_poly_swap_destroy(&polySwap);
    if (outGate != nullptr)
        pl_output_gate_destroy(&outGate);

    pitch_shifter_destroy(&hPS);
    hPS = nullptr;
}

void PluginProcessor::parameterChanged(const juce::String& parameterID, float newValue)
{
    /* Audio-Thread-sicher: die Setter speichern nur atomare Zielwerte. */
    if (detector != nullptr) {
        if (parameterID == "a4")
            pl_pitch_detect_setA4(detector, newValue);
        else if (parameterID == "confidenceGate")
            pl_pitch_detect_setConfidenceGate(detector, newValue);
        else if (parameterID == "pitchThreshold")
            pl_pitch_detect_setThreshold(detector, newValue);
    }
    /* Referenzdetektor identisch konfigurieren (gleiche Detection-Semantik). */
    if (refDetector != nullptr) {
        if (parameterID == "a4")
            pl_pitch_detect_setA4(refDetector, newValue);
        else if (parameterID == "confidenceGate")
            pl_pitch_detect_setConfidenceGate(refDetector, newValue);
        else if (parameterID == "pitchThreshold")
            pl_pitch_detect_setThreshold(refDetector, newValue);
    }

    if (midiOut != nullptr) {
        if (parameterID == "a4")
            pl_midi_out_setA4(midiOut, newValue);
        else if (parameterID == "confidenceGate")
            pl_midi_out_setGate(midiOut, newValue);
        else if (parameterID == "bendRange")
            pl_midi_out_setBendRange(midiOut, (int)(newValue + 0.5f));
        else if (parameterID == "velocityFloor")
            pl_midi_out_setVelocityFloorDb(midiOut, newValue);
        else if (parameterID == "velocityCeiling")
            pl_midi_out_setVelocityCeilingDb(midiOut, newValue);

        /* Panik bei Ereignissen, die Noten haengen lassen koennten:
           FFT-/Oversampling-Wechsel (Re-Init, Latenzaenderung) und
           Modus-Wechsel. Wird im Audio-Thread ausgewertet (atomarer Flag). */
        if (parameterID == "fftSize" || parameterID == "oversampling"
            || parameterID == "pitchSource")
            pl_midi_out_request_panic(midiOut);
    }

    /* P5: Resolver-Zustand spiegeln (nur plain/atomare Werte). */
    if (resolver != nullptr) {
        if (parameterID == "a4")
            pl_factor_resolver_setA4(resolver, newValue);
        else if (parameterID == "bendRange") {
            pl_factor_resolver_setBendRange(resolver, (int)(newValue + 0.5f));
            /* Bend-Glaettung nutzt denselben Bereich (Halbtoene). */
            pl_bend_set_range(&bend, (int)(newValue + 0.5f));
        }
        else if (parameterID == "fixedReferenceNote")
            pl_factor_resolver_setFixedReferenceNote(resolver, (int)(newValue + 0.5f));
        else if (parameterID == "pitchSemitones")
            pl_factor_resolver_setFreeFactor(resolver, pl_semitones_to_factor(newValue));
        else if (parameterID == "pitchSource") {
            const int src = (int)(newValue + 0.5f);
            pitchSourceMode.store(src);
            pl_factor_resolver_setSource(resolver, src);
            /* Start-Snap: beim Wechsel nach REFERENCE wird der erste gueltige
               Referenzfaktor ohne Glättung gesetzt (analog Attack-Snap). */
            refSnapPending.store(src == PL_SRC_REFERENCE ? 1 : 0);
            applyPitchSourceTarget();
            /* Teil A: Poly-Pfad nur im Modus MIDI_POLY aktiv. Beim Einschalten
               wird die (ggf. veraltete) Poly-Engine auf die Ziel-Konfiguration
               gebracht (sonst nur Latenz-Spiegel, kein Engine-Aufbau). */
            if (polySwap != nullptr)
                pl_poly_swap_set_enabled(polySwap, src == PL_SRC_MIDI_POLY);
        }
        else if (parameterID == "pitchReference") {
            pl_factor_resolver_setReference(resolver, (int)(newValue + 0.5f));
            if (polySwap != nullptr)
                pl_poly_swap_set_reference(polySwap, (int)(newValue + 0.5f));
            applyPitchSourceTarget();
        }
    }

    /* P6/Teil A: Poly-Parameter (nur atomare/plain Setter, kein Locking). */
    if (polySwap != nullptr) {
        if (parameterID == "maxVoices")
            pl_poly_swap_set_max_voices(polySwap, (int)(newValue + 0.5f));
        else if (parameterID == "voiceMix")
            pl_poly_swap_set_mix_mode(polySwap, (int)(newValue + 0.5f));
        else if (parameterID == "dryWet")
            pl_poly_swap_set_dry_wet(polySwap, newValue * 0.01f);
        else if (parameterID == "spread")
            pl_poly_swap_set_spread(polySwap, newValue * 0.01f);
        else if (parameterID == "carrierLevel")
            pl_poly_swap_set_carrier_level_db(polySwap, newValue);
        else if (parameterID == "a4")
            pl_poly_swap_set_a4(polySwap, newValue);
        else if (parameterID == "fixedReferenceNote")
            pl_poly_swap_set_fixed_reference_note(polySwap, (int)(newValue + 0.5f));
        else if (parameterID == "glideMs")
            pl_poly_swap_set_glide_ms(polySwap, newValue);
        else if (parameterID == "pitchSemitones")
            pl_poly_swap_set_pitch_offset_semitones(polySwap, newValue);
    }

    if (hPS == nullptr)
        return;

    if (parameterID == "pitchSemitones") {
        /* Im FREE-Modus wirkt der Regler direkt; im MIDI_MONO-Modus
           bestimmt die gespielte Note die Basis, der Halbton-Regler
           addiert sich als globaler Offset dazu. */
        if (pitchSourceMode.load() == PL_SRC_FREE)
            pitch_shifter_setPitchShiftFactor(hPS, pl_semitones_to_factor(newValue));
        else
            pitch_shifter_setPitchShiftFactor(hPS,
                pl_factor_apply_semitones_offset(
                    pl_factor_resolver_getTargetFactor(resolver), newValue));
    }
    else if (parameterID == "fftSize") {
        const int idx = (int)(newValue + 0.5f) + 2;
        pitch_shifter_setFFTSizeOption(hPS,
            (PITCH_SHIFTER_FFTSIZE_OPTIONS)juce::jlimit(2, 5, idx));
        /* Teil A: Poly-Engine mit derselben FFT-Groesse neu aufbauen. */
        requestPolyReconfigure();
    }
    else if (parameterID == "oversampling") {
        const int idx = (int)(newValue + 0.5f) + 2;
        pitch_shifter_setOSampOption(hPS,
            (PITCH_SHIFTER_OSAMP_OPTIONS)juce::jlimit(2, 3, idx));
        /* Teil A: Poly-Engine mit demselben Oversampling neu aufbauen. */
        requestPolyReconfigure();
    }
    else if (parameterID == "glideMs") {
        /* Glide = Zeitkonstante der bestehenden Engine-Glaettung. */
        pitch_shifter_setSmoothingTimeMs(hPS, newValue);
    }
}

void PluginProcessor::applyPitchSourceTarget()
{
    if (hPS == nullptr || resolver == nullptr)
        return;

    /* Im Poly-Modus steuert die Poly-Engine; die Codec-Engine bleibt unberuehrt. */
    if (isPolyMode())
        return;

    const float semis = readPitchSemitones(parameters);

    if (pitchSourceMode.load() == PL_SRC_FREE) {
        pitch_shifter_setPitchShiftFactor(hPS, pl_semitones_to_factor(semis));
    } else {
        pitch_shifter_setPitchShiftFactor(hPS,
            pl_factor_apply_semitones_offset(
                pl_factor_resolver_getTargetFactor(resolver), semis));
    }
}

int PluginProcessor::currentFftSize() const
{
    static const int kOpts[4] = { 1024, 2048, 4096, 8192 };
    int idx = 2; /* Default 4096 */
    if (auto* p = parameters.getRawParameterValue("fftSize"))
        idx = juce::jlimit(0, 3, (int)(p->load() + 0.5f));
    return kOpts[idx];
}

int PluginProcessor::currentOsamp() const
{
    int idx = 0; /* Default 4 */
    if (auto* p = parameters.getRawParameterValue("oversampling"))
        idx = juce::jlimit(0, 1, (int)(p->load() + 0.5f));
    return (idx == 0) ? 4 : 8;
}

void PluginProcessor::requestPolyReconfigure()
{
    if (polySwap == nullptr)
        return;
    /* Baut bei Bedarf eine neue Instanz im Message-Thread und meldet die neue
       Latenz (FRAME + FFT) sofort. Der eigentliche Austausch erfolgt atomar
       im Audio-Thread mit Crossfade. */
    pl_poly_swap_reconfigure(polySwap, currentFftSize(), currentOsamp());
    syncLatencyToHost();
}

void PluginProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    if (hPS == nullptr)
        return;

    tunedChannels = juce::jlimit(1, 2, getTotalNumInputChannels());

    pitch_shifter_init(hPS, (int)(sampleRate + 0.5));
    pitch_shifter_setNumChannels(hPS, tunedChannels);

    pushParametersToEngine();
    pitch_shifter_initCodec(hPS);

    /* Detection/MIDI vorbereiten (Allokation ausschliesslich hier). */
    if (detector != nullptr)
        pl_pitch_detect_prepare(detector, sampleRate);

    /* Dual-Input: zweiter Detektor + Referenz-Tracker fuer input_2. */
    if (refDetector != nullptr)
        pl_pitch_detect_prepare(refDetector, sampleRate);
    if (refTrack != nullptr)
        pl_reference_track_prepare(refTrack, sampleRate);

    if (monoScratch.size() < (size_t)juce::jmax(samplesPerBlock, 1024))
        monoScratch.assign((size_t)juce::jmax(samplesPerBlock, 1024), 0.0f);
    if (refScratch.size() < (size_t)juce::jmax(samplesPerBlock, 1024))
        refScratch.assign((size_t)juce::jmax(samplesPerBlock, 1024), 0.0f);

    if (midiOut != nullptr) {
        /* Panik vor Neuinitialisierung: der naechste processBlock sendet ein
           All-Notes-Off + Bend-Reset (direkt, nicht ueber den Delay-Ring). */
        pl_midi_out_request_panic(midiOut);
        pl_midi_out_reset(midiOut);
        if (auto* p = parameters.getRawParameterValue("a4"))
            pl_midi_out_setA4(midiOut, p->load());
        if (auto* p = parameters.getRawParameterValue("confidenceGate"))
            pl_midi_out_setGate(midiOut, p->load());
        if (auto* p = parameters.getRawParameterValue("bendRange"))
            pl_midi_out_setBendRange(midiOut, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("velocityFloor"))
            pl_midi_out_setVelocityFloorDb(midiOut, p->load());
        if (auto* p = parameters.getRawParameterValue("velocityCeiling"))
            pl_midi_out_setVelocityCeilingDb(midiOut, p->load());
    }
    if (midiDelay != nullptr)
        pl_midi_delay_clear(midiDelay);

    wasPlaying = 0;
    wasBypassed = 0;

    /* Problem 2: Output-Gate + Noten-Tracking initialisieren. FREE startet
       offen (bit-identisch); die MIDI-Modi starten stumm bis zur ersten Note. */
    if (outGate != nullptr) {
        pl_output_gate_prepare(outGate, sampleRate);
        pl_output_gate_reset(outGate, pitchSourceMode.load() == PL_SRC_FREE);
    }
    for (int n = 0; n < 128; ++n) {
        polyKeyDown[n]   = 0;
        polySustained[n] = 0;
    }
    polySounding = 0;
    polySustainDown = 0;

    /* P5: Resolver konfigurieren und Glide an die Engine geben. */
    if (resolver != nullptr) {
        pl_factor_resolver_reset(resolver);
        if (auto* p = parameters.getRawParameterValue("a4"))
            pl_factor_resolver_setA4(resolver, p->load());
        if (auto* p = parameters.getRawParameterValue("bendRange"))
            pl_factor_resolver_setBendRange(resolver, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("pitchSemitones"))
            pl_factor_resolver_setFreeFactor(resolver, pl_semitones_to_factor(p->load()));
        if (auto* p = parameters.getRawParameterValue("pitchSource")) {
            const int src = (int)(p->load() + 0.5f);
            pitchSourceMode.store(src);
            pl_factor_resolver_setSource(resolver, src);
            /* Start-Snap nach (Neu-)Start im REFERENCE-Modus. */
            refSnapPending.store(src == PL_SRC_REFERENCE ? 1 : 0);
        }
        if (auto* p = parameters.getRawParameterValue("pitchReference"))
            pl_factor_resolver_setReference(resolver, (int)(p->load() + 0.5f));
        /* Referenzdetektor mit denselben Detection-Parametern konfigurieren. */
        if (refDetector != nullptr) {
            if (auto* q = parameters.getRawParameterValue("a4"))
                pl_pitch_detect_setA4(refDetector, q->load());
            if (auto* q = parameters.getRawParameterValue("confidenceGate"))
                pl_pitch_detect_setConfidenceGate(refDetector, q->load());
            if (auto* q = parameters.getRawParameterValue("pitchThreshold"))
                pl_pitch_detect_setThreshold(refDetector, q->load());
        }
        if (auto* p = parameters.getRawParameterValue("fixedReferenceNote"))
            pl_factor_resolver_setFixedReferenceNote(resolver, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("glideMs"))
            pitch_shifter_setSmoothingTimeMs(hPS, p->load());
        applyPitchSourceTarget();
    }

    /* Feature 3: Bend-Glaettung mit der realen Samplerate und dem Bereich. */
    pl_bend_init(&bend, sampleRate);
    if (auto* p = parameters.getRawParameterValue("bendRange"))
        pl_bend_set_range(&bend, (int)(p->load() + 0.5f));

    /* P6/Teil A: Poly-Engine (Swap-Layer) vorbereiten. Beide Instanzen werden
       hier im Message-Thread vollallokiert; die aktive Engine erhaelt die
       aktuelle FFT-/Oversampling-Konfiguration aus den Parametern. */
    if (polySwap != nullptr) {
        polyChannels = tunedChannels;
        pl_poly_swap_prepare(polySwap, sampleRate, polyChannels, samplesPerBlock,
                             currentFftSize(), currentOsamp(),
                             (int)(parameters.getRawParameterValue("maxVoices")->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("voiceMix"))
            pl_poly_swap_set_mix_mode(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("dryWet"))
            pl_poly_swap_set_dry_wet(polySwap, p->load() * 0.01f);
        if (auto* p = parameters.getRawParameterValue("spread"))
            pl_poly_swap_set_spread(polySwap, p->load() * 0.01f);
        if (auto* p = parameters.getRawParameterValue("carrierLevel"))
            pl_poly_swap_set_carrier_level_db(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("pitchReference"))
            pl_poly_swap_set_reference(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("a4"))
            pl_poly_swap_set_a4(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("fixedReferenceNote"))
            pl_poly_swap_set_fixed_reference_note(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("glideMs"))
            pl_poly_swap_set_glide_ms(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("pitchSemitones"))
            pl_poly_swap_set_pitch_offset_semitones(polySwap, p->load());
        /* Nur im Poly-Modus wird bei FFT-/OS-Wechsel wirklich neu gebaut. */
        pl_poly_swap_set_enabled(polySwap, isPolyMode());
        polyPrepared = true;
    }

    absSample = 0;
    uiMidiNote.store(-1);
    uiBend14.store(8192);
    uiPlayedNote.store(-1);
    uiEffectiveFactor.store(1.0f);
    uiActiveVoices.store(0);
    for (int v = 0; v < PL_MAX_VOICES; ++v) {
        uiVoiceNote[v].store(-1);
        uiVoiceState[v].store(PL_VOICE_IDLE);
    }

    {
        const int lat = syncLatencyToHost();
        if (midiDelay != nullptr)
            pl_midi_delay_set_delay(midiDelay, lat);
    }
}

void PluginProcessor::releaseResources()
{
    /* Panik: Noten duerfen nach dem Freigeben nicht haengen bleiben. Da hier
       kein MidiBuffer zur Verfuegung steht, wird die Anforderung atomar
       gesetzt; der naechste processBlock (falls noch einer kommt) sendet
       All-Notes-Off + Bend-Reset. Zusaetzlich wird der Latenz-Ring geleert. */
    if (midiOut != nullptr)
        pl_midi_out_request_panic(midiOut);
    if (midiDelay != nullptr)
        pl_midi_delay_clear(midiDelay);
}

bool PluginProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    const auto& in  = layouts.getMainInputChannelSet();
    const auto& out = layouts.getMainOutputChannelSet();

    if (in != out)
        return false;

    return in == juce::AudioChannelSet::mono()
        || in == juce::AudioChannelSet::stereo();
}

void PluginProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;

    const int nSamples = buffer.getNumSamples();
    const int totalIn  = getTotalNumInputChannels();
    const int totalOut = getTotalNumOutputChannels();

    for (int ch = totalIn; ch < totalOut; ++ch)
        buffer.clear(ch, 0, nSamples);

    if (hPS == nullptr) {
        buffer.clear();
        return;
    }

    /* ---- Panik-Ausloeser: anstehende Anforderung + Flanken von
       Transport-Stop und Bypass. Nur im Audio-Thread, ohne Allokation. ----- */
    bool doPanic = false;
    if (midiOut != nullptr)
        doPanic = pl_midi_out_take_panic(midiOut) != 0;

    if (auto* ph = getPlayHead()) {
        if (auto pos = ph->getPosition()) {
            const int playing = pos->getIsPlaying() ? 1 : 0;
            if (wasPlaying && !playing)
                doPanic = true;          /* Transport-Stop -> Noten beenden */
            wasPlaying = playing;
        }
    }
    if (auto* bp = getBypassParameter()) {
        const int bypassed = (bp->getValue() > 0.5f) ? 1 : 0;
        if (bypassed && !wasBypassed)
            doPanic = true;              /* Bypass aktiv -> Noten beenden */
        wasBypassed = bypassed;
    }

    const int nCh = juce::jlimit(1, 2, totalIn);
    if (nCh != tunedChannels) {
        tunedChannels = nCh;
        pitch_shifter_setNumChannels(hPS, tunedChannels);
    }

    const int nIn  = juce::jmin(totalIn, buffer.getNumChannels());
    const int nOut = juce::jmin(totalOut, buffer.getNumChannels());

    /* ---- P3 / Dual-Input: Detection input_1, Referenz auf input_2 --------- */
    if (detector != nullptr && !monoScratch.empty() && !refScratch.empty()) {
        const int procN = juce::jmin(nSamples, (int)monoScratch.size());
        const int refN  = juce::jmin(nSamples, (int)refScratch.size());
        const float* c1 = (nIn > 1) ? buffer.getReadPointer(1) : nullptr;

        /* Belegt-Erkennung input_2 zuerst (Hysterese, allokationsfrei). */
        const int refActive = (refTrack != nullptr)
            ? pl_reference_track_update_activity(refTrack, c1, procN) : 0;

        /* Hauptsignal: IMMER ausschliesslich input_1 (Kanal 0). input_2 ist
           reines Steuersignal (Referenz) und darf weder in die Detection noch
           (siehe Audio-Pfad) in den Ausgang gelangen. */
        {
            const float* c0 = buffer.getReadPointer(0);
            for (int i = 0; i < procN; ++i)
                monoScratch[(size_t)i] = c0[i];
        }
        (void)refActive;

        PL_PitchResult res;
        int framePos = procN;
        const int produced = pl_pitch_detect_process(detector, monoScratch.data(),
                                                     procN, &res, &framePos);

        /* Zweiter, unabhaengiger Detektor fuer input_2 (Analyse-Parallelpfad). */
        if (refDetector != nullptr) {
            if (c1 != nullptr) {
                for (int i = 0; i < refN; ++i)
                    refScratch[(size_t)i] = c1[i];
            } else {
                for (int i = 0; i < refN; ++i)
                    refScratch[(size_t)i] = 0.0f;
            }
            pl_pitch_detect_process(refDetector, refScratch.data(), refN,
                                    nullptr, nullptr);
        }

        /* Referenzfaktor f0(input_2)/f0(input_1) aktualisieren (Hold/Oktavschutz
           liegt im Tracker). */
        if (refTrack != nullptr) {
            const PL_PitchResult* mres = pl_pitch_detect_last(detector);
            const PL_PitchResult* rres = (refDetector != nullptr)
                ? pl_pitch_detect_last(refDetector) : nullptr;
            pl_reference_track_set_f0(refTrack,
                (mres != nullptr) ? mres->f0Fast : 0.0f,
                (mres != nullptr) ? mres->voiced : 0,
                (rres != nullptr) ? rres->f0Fast : 0.0f,
                (rres != nullptr) ? rres->voiced : 0);
            if (resolver != nullptr)
                pl_factor_resolver_setReferenceFactor(resolver,
                    pl_reference_track_get_factor(refTrack),
                    pl_reference_track_factor_ever_valid(refTrack));

            /* Diagnose (nur atomare Stores): Belegt-Status, f0, Faktor-Status. */
            uiRefActive.store(refActive);
            uiRefValid.store(pl_reference_track_factor_valid(refTrack));
            uiRefEver.store(pl_reference_track_factor_ever_valid(refTrack));
            if (rres != nullptr) {
                uiRefF0.store(rres->f0);
                uiRefNote.store(rres->midiNote);
                uiRefCents.store(rres->cents);
                uiRefVoiced.store(rres->voiced);
            } else {
                uiRefF0.store(0.0f);
                uiRefNote.store(-1);
                uiRefCents.store(0.0f);
                uiRefVoiced.store(0);
            }
        }

        if (produced) {
            uiF0.store(res.f0);
            uiConfidence.store(res.confidence);
            uiDetectedNote.store(res.midiNote);
            uiCents.store(res.cents);
            uiVoiced.store(res.voiced);

            /* P6: letzte gueltige Detection merken (fuer Poly-Referenz). */
            lastDetF0 = res.f0;
            lastDetVoiced = res.voiced ? 1 : 0;

            /* P5: erkannte Eingangs-f0 fuer RELATIVE_INPUT bereitstellen. */
            if (resolver != nullptr)
                pl_factor_resolver_setDetectedF0(resolver, res.f0,
                                                res.voiced ? 1 : 0);

            /* ---- P4: MIDI-Erzeugung pro Analyse-Hop --------------------- */
            if (midiOut != nullptr && !doPanic) {
                const bool enabled =
                    parameters.getRawParameterValue("midiOutEnabled")->load() > 0.5f;

                PL_PitchResult mio = res;
                if (!enabled) {
                    /* Beim Abschalten laeuft die Hangover-Logik weiter und
                       beendet eine evtl. aktive Note (kein haengender Ton). */
                    mio.voiced = 0;
                    mio.midiNote = -1;
                }

                PL_MidiEvent evs[8];
                const float hopDt = pl_pitch_detect_get_hop_seconds(detector);
                const int cnt = pl_midi_out_process(midiOut, &mio, hopDt, evs, 8);

                if (midiDelay != nullptr) {
                    const long long emitSample = absSample + framePos;
                    for (int k = 0; k < cnt; ++k)
                        pl_midi_delay_push(midiDelay, emitSample, &evs[k]);
                }

                uiMidiNote.store(pl_midi_out_getActiveNote(midiOut));
                uiBend14.store(pl_midi_out_getBend14(midiOut));
            }
        }
    }

    /* P6: erkannte Eingangs-f0 an die Poly-Engine geben (Steuerpfad). */
    if (polySwap != nullptr)
        pl_poly_swap_set_detected_f0(polySwap, lastDetF0, lastDetVoiced);

    const bool polyMode = isPolyMode() && polySwap != nullptr && polyPrepared;

    /* ---- P5: MIDI-In (monophon), sample-genau ---------------------------- */
    const bool midiMono = (!polyMode && resolver != nullptr
                           && pitchSourceMode.load() == PL_SRC_MIDI_MONO);
    /* REFERENCE: reine Audio-Referenz; MIDI-Noten werden ignoriert und der
       Ausgang bleibt hoerbar (Gate offen). */
    const bool refMode = (!polyMode && resolver != nullptr
                          && pitchSourceMode.load() == PL_SRC_REFERENCE);
    PL_MidiInEvent inEvents[64];
    int nInEvents = 0;

    if (!polyMode && midiMono) {
        const int lastOff = juce::jmax(0, nSamples - 1);
        for (const auto meta : midi) {
            const auto msg = meta.getMessage();
            PL_MidiInEvent ev;

            if (nInEvents >= 64)
                break;

            ev.sampleOffset = juce::jlimit(0, lastOff, meta.samplePosition);
            ev.channel = msg.getChannel();
            ev.note = 0;
            ev.velocity = 0;
            ev.value = 0;

            if (msg.isNoteOn()) {
                ev.type = PL_MIDIIN_NOTE_ON;
                ev.note = msg.getNoteNumber();
                ev.velocity = msg.getVelocity();
            } else if (msg.isNoteOff()) {
                ev.type = PL_MIDIIN_NOTE_OFF;
                ev.note = msg.getNoteNumber();
            } else if (msg.isAllNotesOff() || msg.isAllSoundOff()) {
                ev.type = PL_MIDIIN_ALL_NOTES_OFF;
            } else if (msg.isPitchWheel()) {
                ev.type = PL_MIDIIN_PITCH_BEND;
                ev.value = msg.getPitchWheelValue();
            } else if (msg.isSustainPedalOn()) {
                ev.type = PL_MIDIIN_SUSTAIN;
                ev.value = 127;
            } else if (msg.isSustainPedalOff()) {
                ev.type = PL_MIDIIN_SUSTAIN;
                ev.value = 0;
            } else {
                continue;
            }
            inEvents[nInEvents++] = ev;
        }

        /* Ziel-Faktor gemaess aktuellem Resolver-Zustand setzen
           (zuzueglich globalem Halbton-Offset pitchSemitones). */
        pitch_shifter_setPitchShiftFactor(hPS,
            pl_factor_apply_semitones_offset(
                pl_factor_resolver_getTargetFactor(resolver),
                readPitchSemitones(parameters)));
    }

    if (polyMode) {
        /* ---- P6: Polyphonie, sample-genau an Event-Offsets aufgeteilt ---- */
        struct PolyEv { int off; int type; int note; int vel; };
        PolyEv pev[64];
        int npev = 0;
        int polyBend14 = -1;   /* letzter Pitch-Wheel-Wert im Block (-1 = keiner) */
        const int lastOff = juce::jmax(0, nSamples - 1);

        for (const auto meta : midi) {
            const auto msg = meta.getMessage();
            if (npev >= 64)
                break;
            if (msg.isNoteOn()) {
                pev[npev].off = juce::jlimit(0, lastOff, meta.samplePosition);
                pev[npev].type = 1; pev[npev].note = msg.getNoteNumber();
                pev[npev].vel = msg.getVelocity(); ++npev;
            } else if (msg.isNoteOff()) {
                pev[npev].off = juce::jlimit(0, lastOff, meta.samplePosition);
                pev[npev].type = 2; pev[npev].note = msg.getNoteNumber();
                pev[npev].vel = 0; ++npev;
            } else if (msg.isAllNotesOff() || msg.isAllSoundOff()) {
                pev[npev].off = juce::jlimit(0, lastOff, meta.samplePosition);
                pev[npev].type = 3; pev[npev].note = -1;
                pev[npev].vel = 0; ++npev;
            } else if (msg.isSustainPedalOn() || msg.isSustainPedalOff()) {
                pev[npev].off = juce::jlimit(0, lastOff, meta.samplePosition);
                pev[npev].type = 4; pev[npev].note = -1;
                pev[npev].vel = msg.isSustainPedalOn() ? 127 : 0; ++npev;
            } else if (msg.isPitchWheel()) {
                /* Feature 3: Pitch-Bend wirkt in MIDI_POLY auf alle Stimmen. */
                polyBend14 = msg.getPitchWheelValue();
            }
        }

        /* Feature 3: Bend-Offset (~10 ms geglaettet) auf den globalen
           Halbton-Offset addieren. Note + Offset werden beim Note-On gemeinsam
           gesnappt; ein aktiver Bend erzwingt einen Snap der klingenden
           Stimmen, damit die 80-ms-Glide den Bend nicht verlangsamt. */
        if (polyBend14 >= 0)
            pl_bend_set_bend14(&bend, polyBend14);
        pl_bend_advance(&bend, nSamples);
        {
            const float semis = readPitchSemitones(parameters)
                              + pl_bend_get_semis(&bend);
            pl_poly_swap_set_pitch_offset_semitones(polySwap, semis);
            if (pl_bend_is_active(&bend))
                pl_poly_swap_snap_factors(polySwap);
        }

        {
            float* const* data = buffer.getArrayOfWritePointers();
            /* Ausgangsbreite (Stereo), unabhaengig davon, wie viele Eingaenge
               tatsaechlich belegt sind -> Spread speist beide Ausgaenge. */
            const int effCh = juce::jmin(totalOut, polyChannels);
            float* segIn[2]  = { nullptr, nullptr };
            float* segOut[2] = { nullptr, nullptr };
            int pos = 0;

            /* Das Plugin ist MONO-INTERN: audio-seitig wird ausschliesslich
               input_1 (Kanal 0) verarbeitet. input_2 (Kanal 1) ist reines
               Steuersignal und darf NIE in den Ausgang gelangen (auch nicht,
               wenn nur input_2 belegt ist -> Ausgang still). Die Engine
               dupliziert Kanal 0 auf beide Ausgaenge; bei spread=0 sind beide
               bit-identisch, bei spread>0 greift das Panning pro Stimme. */
            const bool monoInput = true;

            auto processSeg = [&](int len) {
                if (len <= 0)
                    return;
                for (int ch = 0; ch < effCh; ++ch) {
                    segIn[ch]  = data[ch] + pos;
                    segOut[ch] = data[ch] + pos;
                }
                /* Bei Mono-Eingang Kanal 1 als NULL uebergeben -> Engine
                   upmixt Kanal 0 (kein separates Stereo-Signal vorhanden). */
                if (monoInput && effCh > 1)
                    segIn[1] = nullptr;
                pl_poly_swap_process(polySwap,
                    (const float* const*)segIn, segOut, effCh, len);
            };

            for (int e = 0; e < npev; ++e) {
                const int off = pev[e].off;
                if (off > pos) {
                    processSeg(off - pos);
                    pos = off;
                }
                if (pev[e].type == 1) {
                    const int n = pev[e].note;
                    if (n >= 0 && n < 128 && !polyKeyDown[n]) {
                        polyKeyDown[n] = 1;
                        if (polySustained[n])
                            polySustained[n] = 0;  /* bereits klingend, kein +1 */
                        else
                            polySounding++;
                    }
                    pl_poly_swap_note_on(polySwap, n, pev[e].vel);
                } else if (pev[e].type == 2) {
                    const int n = pev[e].note;
                    if (n >= 0 && n < 128) {
                        if (polySustainDown) {
                            /* Pedal gehalten: Note bleibt klingend. */
                            if (polyKeyDown[n]) {
                                polyKeyDown[n] = 0;
                                polySustained[n] = 1;
                            }
                        } else {
                            if (polyKeyDown[n]) {
                                polyKeyDown[n] = 0;
                                polySounding--;
                            } else if (polySustained[n]) {
                                polySustained[n] = 0;
                                polySounding--;
                            }
                            pl_poly_swap_note_off(polySwap, n);
                        }
                    }
                } else if (pev[e].type == 4) {
                    const int on = (pev[e].vel >= 64) ? 1 : 0;
                    if (polySustainDown && !on) {
                        /* Pedal geloest: gehaltene Noten jetzt freigeben. */
                        for (int n = 0; n < 128; ++n) {
                            if (polySustained[n]) {
                                polySustained[n] = 0;
                                if (polySounding > 0)
                                    polySounding--;
                                pl_poly_swap_note_off(polySwap, n);
                            }
                        }
                    }
                    polySustainDown = on;
                } else {
                    pl_poly_swap_all_notes_off(polySwap);
                    /* Feature 3: All-Notes-Off setzt den Bend auf die Mitte
                       zurueck (weiches Auslaufen ueber die Bend-Glaettung). */
                    pl_bend_reset(&bend);
                    for (int n = 0; n < 128; ++n) {
                        polyKeyDown[n] = 0;
                        polySustained[n] = 0;
                    }
                    polySounding = 0;
                }
            }
            if (pos < nSamples)
                processSeg(nSamples - pos);

            /* Nicht von der Engine bediente Kanaele leeren. */
            for (int ch = effCh; ch < totalOut; ++ch)
                buffer.clear(ch, 0, nSamples);
        }
    }
    else
    {
        /* ---- Audio-Pfad (Mono, unveraendert) ----------------------------
           Ohne MIDI-Events bleibt es der unveraenderte Einzelaufruf
           (bit-identisch zu P2). Nur bei aktiven Noten-Events im MIDI_MONO-
           Modus wird der Block an den Event-Offsets aufgeteilt. */
        float* const* data = buffer.getArrayOfWritePointers();

        /* MONO-INTERN: nur input_1 (Kanal 0) wird verarbeitet und auf ALLE
           Ausgangskanaele geschrieben (Eingangs-Duplikation). input_2 wird
           nie verarbeitet -> nie hoerbar; bei nur belegtem input_2 ist der
           Ausgang still. Beide Ausgaenge sind (bei gleichem Signal) identisch. */
        const int nSeg = juce::jmax(nIn, nOut);
        float* segIn[2]  = { nullptr, nullptr };
        float* segOut[2] = { nullptr, nullptr };

        auto runSeg = [&](int pos, int len) {
            if (len <= 0 || data[0] == nullptr)
                return;
            for (int ch = 0; ch < nSeg; ++ch) {
                segIn[ch]  = data[0] + pos;   /* nur input_1 */
                segOut[ch] = data[ch] + pos;
            }
            pitch_shifter_process(hPS,
                (const float* const*)segIn, segOut, nSeg, nOut, len);
        };

        /* Kombinierter Ziel-Faktor im Monopfad: Noten-Faktor aus dem Resolver
           (ohne Bend) + globaler Halbton-Offset pitchSemitones + geglaetteter
           Bend-Offset. */
        auto monoFactor = [&]() {
            const float semis = readPitchSemitones(parameters)
                              + pl_bend_get_semis(&bend);
            return pl_factor_apply_semitones_offset(
                       pl_factor_resolver_getTargetFactor(resolver), semis);
        };

        if (midiMono && nInEvents > 0) {
            int pos = 0;

            for (int e = 0; e < nInEvents; ++e) {
                const int off = juce::jlimit(0, juce::jmax(0, nSamples - 1),
                                             inEvents[e].sampleOffset);
                if (off > pos) {
                    /* Bend waehrend des Segments fortschreiben. */
                    pl_bend_advance(&bend, off - pos);
                    runSeg(pos, off - pos);
                    pos = off;
                }
                const int etype = inEvents[e].type;
                pl_factor_resolver_handleEvent(resolver, &inEvents[e]);
                if (etype == PL_MIDIIN_PITCH_BEND)
                    pl_bend_set_bend14(&bend, inEvents[e].value);
                else if (etype == PL_MIDIIN_NOTE_OFF
                         || etype == PL_MIDIIN_ALL_NOTES_OFF)
                    pl_bend_reset(&bend);   /* Feature 3: Bend-Offset -> 0 */

                /* Note-On = sofortiger Snap (wie MIDI_POLY). Ein aktiver Bend
                   wird ebenfalls gesnappt, weil PL_Bend ihn bereits mit 10 ms
                   glaettet (keine zusaetzliche 80-ms-Glide). Sonst Glide. */
                if (etype == PL_MIDIIN_NOTE_ON || pl_bend_is_active(&bend))
                    pitch_shifter_resetPitchShiftFactor(hPS, monoFactor());
                else
                    pitch_shifter_setPitchShiftFactor(hPS, monoFactor());
            }

            if (pos < nSamples) {
                pl_bend_advance(&bend, nSamples - pos);
                if (pl_bend_is_active(&bend))
                    pitch_shifter_resetPitchShiftFactor(hPS, monoFactor());
                runSeg(pos, nSamples - pos);
            }
        } else {
            if (midiMono) {
                /* Auch ohne Events muss ein laufender Bend weitergeglaettet
                   werden (z. B. gehaltene Note + Bend). */
                pl_bend_advance(&bend, nSamples);
                if (pl_bend_is_active(&bend))
                    pitch_shifter_resetPitchShiftFactor(hPS, monoFactor());
            }

            /* REFERENCE: faktor pro Block aus der Audio-Referenz nachfuehren.
               Der erste gueltige Wert nach einem Wechsel wird gesnappt
               (Start-Snap), danach laeuft die normale Engine-Glättung. */
            if (refMode) {
                const float f = monoFactor();
                if (refSnapPending.load() != 0
                    && pl_reference_track_factor_valid(refTrack)) {
                    pitch_shifter_resetPitchShiftFactor(hPS, f);
                    refSnapPending.store(0);
                } else {
                    pitch_shifter_setPitchShiftFactor(hPS, f);
                }
            }
            runSeg(0, nSamples);
        }
    }

    /* ---- Problem 2: Stummschaltung ohne gehaltene MIDI-Note --------------
       FREE bleibt immer hoerbar. In MIDI_MONO/MIDI_POLY wird die Ausgabe
       stumm geschaltet, solange keine Note klingt (inkl. Sustain-Pedal).
       Multiplikation mit einem linearen 10-ms-Fade (klickfrei, ohne
       Aenderung der Latenz). */
    if (outGate != nullptr) {
        int gateOpen;
        if (pitchSourceMode.load() == PL_SRC_FREE
            || pitchSourceMode.load() == PL_SRC_REFERENCE)
            gateOpen = 1;   /* FREE und REFERENCE bleiben immer hoerbar */
        else if (polyMode)
            gateOpen = (polySounding > 0);
        else
            gateOpen = (resolver != nullptr)
                && (pl_factor_resolver_getActiveNote(resolver) >= 0);
        pl_output_gate_set_open(outGate, gateOpen);

        /* Regressions-Fix R1: Im Monopfad (FREE/MIDI_MONO) IST der Ausgang der
           Carrier; hier wird `carrierLevel` als Ausgangsverstaerkung angewandt.
           Im Poly-Pfad skaliert bereits die Engine ausschliesslich Stimme 0,
           daher dort 1.0 (keine Doppelanwendung). */
        float carrierGain = 1.0f;
        if (!polyMode) {
            float carrierDb = 0.0f;
            if (auto* p = parameters.getRawParameterValue("carrierLevel"))
                carrierDb = p->load();
            carrierGain = pl_carrier_gain_db_to_linear(carrierDb);
        }

        for (int s = 0; s < nSamples; ++s) {
            const float g = pl_output_gate_next(outGate) * carrierGain;
            for (int ch = 0; ch < totalOut; ++ch)
                buffer.getWritePointer(ch)[s] *= g;
        }
    }

    /* Eingehendes MIDI wird konsumiert und NICHT durchgeschleift: das
       verhindert eine MIDI-Rueckkopplungsschleife im Host (der MIDI-Out
       speist sich ausschliesslich aus der Eingangs-Detection). */
    midi.clear();

    /* P5/P6: UI-Anzeige. */
    if (resolver != nullptr)
        uiPlayedNote.store(midiMono ? pl_factor_resolver_getActiveNote(resolver) : -1);
    if (polyMode) {
        uiEffectiveFactor.store(1.0f);
        uiActiveVoices.store(pl_poly_swap_active_voices(polySwap));
        for (int v = 0; v < PL_MAX_VOICES; ++v) {
            uiVoiceNote[v].store(pl_poly_swap_voice_note(polySwap, v));
            uiVoiceState[v].store(pl_poly_swap_voice_state(polySwap, v));
        }
        uiPlayedNote.store(-1);
    } else {
        uiEffectiveFactor.store(pitch_shifter_getSmoothedPitchShiftFactor(hPS));
    }

    /* ---- P4: Latenz-kompensierte MIDI-Events in den Host-Puffer ---------- */
    /* Wandelt ein PL_MidiEvent in eine juce::MidiMessage und haengt sie ein.
       Note-On mit Velocity 0 gilt als Note-Off (MIDI-Konvention). */
    auto addPlEvent = [&](const PL_MidiEvent& e, int offset) {
        const int etype = pl_midi_event_effective_type(&e);
        juce::MidiMessage msg;
        switch (etype) {
            case PL_MIDI_NOTE_ON:
                msg = juce::MidiMessage::noteOn(e.channel, e.note,
                                                (juce::uint8)e.velocity);
                break;
            case PL_MIDI_NOTE_OFF:
                msg = juce::MidiMessage::noteOff(e.channel, e.note);
                break;
            case PL_MIDI_PITCH_BEND:
                msg = juce::MidiMessage::pitchWheel(e.channel, e.bend14);
                break;
            case PL_MIDI_ALL_NOTES_OFF:
                msg = juce::MidiMessage::allNotesOff(e.channel);
                break;
            case PL_MIDI_ALL_SOUND_OFF:
                msg = juce::MidiMessage::allSoundOff(e.channel);
                break;
            default:
                return;
        }
        midi.addEvent(msg, juce::jlimit(0, juce::jmax(0, nSamples - 1), offset));
    };

    /* Panik ZUERST und direkt (Offset 0), nicht ueber den Delay-Ring:
       All-Notes-Off + All-Sound-Off + Bend-Reset wirken sofort. Der Ring wird
       anschliessend von ausstehenden Note-Ons befreit (Note-Offs bleiben). */
    if (doPanic && midiOut != nullptr) {
        PL_MidiEvent pev[8];
        const int np = pl_midi_out_panic(midiOut, pev, 8);
        if (midiDelay != nullptr)
            pl_midi_delay_reset(midiDelay);
        for (int k = 0; k < np; ++k)
            addPlEvent(pev[k], 0);
        uiMidiNote.store(-1);
        uiBend14.store(8192);
    }

    if (midiDelay != nullptr) {
        PL_MidiEvent outEvs[64];
        int offsets[64];
        const int nEv = pl_midi_delay_pop(midiDelay, absSample, nSamples,
                                          outEvs, offsets, 64);
        for (int k = 0; k < nEv; ++k)
            addPlEvent(outEvs[k], offsets[k]);
    }

    absSample += nSamples;
}

void PluginProcessor::pushParametersToEngine()
{
    if (hPS == nullptr)
        return;

    if (auto* p = dynamic_cast<juce::AudioParameterFloat*>(parameters.getParameter("pitchSemitones")))
        pitch_shifter_setPitchShiftFactor(hPS, pl_semitones_to_factor(p->get()));

    if (auto* c = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("fftSize")))
        pitch_shifter_setFFTSizeOption(hPS,
            (PITCH_SHIFTER_FFTSIZE_OPTIONS)juce::jlimit(2, 5, c->getIndex() + 2));

    if (auto* c = dynamic_cast<juce::AudioParameterChoice*>(parameters.getParameter("oversampling")))
        pitch_shifter_setOSampOption(hPS,
            (PITCH_SHIFTER_OSAMP_OPTIONS)juce::jlimit(2, 3, c->getIndex() + 2));

    /* P6/Teil A: Poly-Parameter aus den Parametern spiegeln (nach State-Restore).
       Anschliessend Ziel-Konfiguration anwenden (State kann FFT/OS geaendert
       haben) und den Poly-Pfad passend zum Modus aktivieren. */
    if (polySwap != nullptr) {
        if (auto* p = parameters.getRawParameterValue("maxVoices"))
            pl_poly_swap_set_max_voices(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("voiceMix"))
            pl_poly_swap_set_mix_mode(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("dryWet"))
            pl_poly_swap_set_dry_wet(polySwap, p->load() * 0.01f);
        if (auto* p = parameters.getRawParameterValue("spread"))
            pl_poly_swap_set_spread(polySwap, p->load() * 0.01f);
        if (auto* p = parameters.getRawParameterValue("carrierLevel"))
            pl_poly_swap_set_carrier_level_db(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("pitchReference"))
            pl_poly_swap_set_reference(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("a4"))
            pl_poly_swap_set_a4(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("fixedReferenceNote"))
            pl_poly_swap_set_fixed_reference_note(polySwap, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("glideMs"))
            pl_poly_swap_set_glide_ms(polySwap, p->load());
        if (auto* p = parameters.getRawParameterValue("pitchSemitones"))
            pl_poly_swap_set_pitch_offset_semitones(polySwap, p->load());
        pl_poly_swap_set_enabled(polySwap, isPolyMode());
        requestPolyReconfigure();
    }

    /* P5: Resolver-Konfiguration aus den Parametern spiegeln und den
       passenden Ziel-Faktor setzen. Wichtig nach State-Restore, damit der
       FREE-Faktor den MIDI_MONO-Zustand nicht ueberschreibt. */
    if (resolver != nullptr) {
        if (auto* p = parameters.getRawParameterValue("pitchSemitones"))
            pl_factor_resolver_setFreeFactor(resolver, pl_semitones_to_factor(p->load()));
        if (auto* p = parameters.getRawParameterValue("pitchSource")) {
            const int src = (int)(p->load() + 0.5f);
            pitchSourceMode.store(src);
            pl_factor_resolver_setSource(resolver, src);
            refSnapPending.store(src == PL_SRC_REFERENCE ? 1 : 0);
        }
        if (auto* p = parameters.getRawParameterValue("pitchReference"))
            pl_factor_resolver_setReference(resolver, (int)(p->load() + 0.5f));
        if (auto* p = parameters.getRawParameterValue("a4"))
            pl_factor_resolver_setA4(resolver, p->load());
        if (auto* p = parameters.getRawParameterValue("bendRange")) {
            pl_factor_resolver_setBendRange(resolver, (int)(p->load() + 0.5f));
            pl_bend_set_range(&bend, (int)(p->load() + 0.5f));
        }
        if (auto* p = parameters.getRawParameterValue("glideMs"))
            pitch_shifter_setSmoothingTimeMs(hPS, p->load());
        applyPitchSourceTarget();
    }

    /* Velocity-Kennlinie aus den Parametern spiegeln (nach State-Restore). */
    if (midiOut != nullptr) {
        if (auto* p = parameters.getRawParameterValue("velocityFloor"))
            pl_midi_out_setVelocityFloorDb(midiOut, p->load());
        if (auto* p = parameters.getRawParameterValue("velocityCeiling"))
            pl_midi_out_setVelocityCeilingDb(midiOut, p->load());
    }

    pitch_shifter_refreshParams(hPS);
}

int PluginProcessor::syncLatencyToHost()
{
    if (hPS == nullptr)
        return getLatencySamples();

    /* Latenz des jeweils aktiven Pfads = TATSAECHLICHE Gruppenlaufzeit
       (FRAME + FFT): Poly = FRAME + gewaehlte FFT (Teil A, sofort gemeldet),
       Mono = Codec-Latenz (pro angefragter FFT-Konfiguration). Damit
       kompensiert der Host exakt. */
    const int latency = (isPolyMode() && polySwap != nullptr)
        ? pl_poly_swap_get_latency(polySwap)
        : pitch_shifter_getProcessingDelay(hPS);
    uiLatency.store(latency);
    if (latency != getLatencySamples()) {
        setLatencySamples(latency);
        updateHostDisplay(juce::AudioProcessor::ChangeDetails().withLatencyChanged(true));
    }
    return latency;
}

void PluginProcessor::timerCallback()
{
    if (hPS == nullptr)
        return;

    pitch_shifter_initCodec(hPS);

    /* Teil A: ausgemusterte Poly-Instanz freigeben und aufgeschobene
       Rekonfiguration ausfuehren (alles im Message-Thread, nie im Audio-Pfad). */
    if (polySwap != nullptr)
        pl_poly_swap_collect_garbage(polySwap);

    const int lat = syncLatencyToHost();

    /* MIDI-Latenzausgleich an die gemeldete Latenz nachziehen (nur bei
       Aenderung; die Neuplanung ausstehender Events erfolgt im Audio-Thread). */
    if (midiDelay != nullptr) {
        if (lat != pl_midi_delay_get_delay(midiDelay)) {
            pl_midi_delay_set_delay(midiDelay, lat);
            /* Latenzaenderung (FFT-/Oversampling-Wechsel): Panik, damit keine
               Note haengen bleibt. Wird im Audio-Thread ausgewertet. */
            if (midiOut != nullptr)
                pl_midi_out_request_panic(midiOut);
        }
    }
}

juce::AudioProcessorEditor* PluginProcessor::createEditor()
{
    return new PluginEditor(*this);
}

void PluginProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    auto state = parameters.copyState();
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    xml->setTagName("PITCHLABSETTINGS");
    xml->setAttribute("VersionCode", JucePlugin_VersionCode);
    xml->setAttribute("ReferenceSchema", PL_REFERENCE_SCHEMA);

    copyXmlToBinary(*xml, destData);
}

void PluginProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(data, sizeInBytes));
    if (xml == nullptr || !xml->hasTagName("PITCHLABSETTINGS"))
        return;

    /* Migration alter States. Die PARAM-Knoten speichern den unnormalisierten
       Choice-Index als "value". Aenderungen gegenueber dem alten Schema:
         - pitchSource: 0 FREE, 1 MIDI_MONO, 2 MIDI_POLY -> 0 FREE, 1 REFERENCE,
           2 MIDI_MONO, 3 MIDI_POLY (REFERENCE ist neu auf Index 1).
         - pitchReference: 4er-Liste -> 3er-Liste; "Follow Reference" entfaellt,
           "Fixed A4" wandert von 3 auf 2.
         - Ein gespeichertes "Follow Reference" (in beliebigem pitchSource)
           wird zu pitchSource = REFERENCE. */
    if (xml->getIntAttribute("ReferenceSchema", 0) < PL_REFERENCE_SCHEMA) {
        const int legacySchema = xml->getIntAttribute("ReferenceSchema", 0);
        int oldSrc = 0, oldRef = 0;
        bool haveSrc = false, haveRef = false;

        /* Alte Werte zuerst lesen (nicht waehrend des Schreibens). */
        for (auto* child : xml->getChildIterator()) {
            if (!child->hasTagName("PARAM"))
                continue;
            const auto id = child->getStringAttribute("id");
            if (id == "pitchSource") {
                oldSrc = (int)(child->getDoubleAttribute("value", 0.0) + 0.5);
                haveSrc = true;
            } else if (id == "pitchReference") {
                oldRef = (int)(child->getDoubleAttribute("value", 0.0) + 0.5);
                haveRef = true;
            }
        }

        if (haveSrc || haveRef) {
            int newSrc = oldSrc, newRef = oldRef;
            pl_migrate_legacy_state(legacySchema, oldSrc, oldRef,
                                    &newSrc, &newRef);
            for (auto* child : xml->getChildIterator()) {
                if (!child->hasTagName("PARAM"))
                    continue;
                const auto id = child->getStringAttribute("id");
                if (id == "pitchSource")
                    child->setAttribute("value", (double)newSrc);
                else if (id == "pitchReference")
                    child->setAttribute("value", (double)newRef);
            }
        }
        xml->setAttribute("ReferenceSchema", PL_REFERENCE_SCHEMA);
    }

    parameters.replaceState(juce::ValueTree::fromXml(*xml));

    /* Preset-/State-Laden: Noten koennen haengen bleiben -> Panik anfordern. */
    if (midiOut != nullptr)
        pl_midi_out_request_panic(midiOut);

    pushParametersToEngine();
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PluginProcessor();
}
