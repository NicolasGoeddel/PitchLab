/*
 * PitchLab - duenner JUCE-Uebersetzer. Die Orchestrierung liegt host-neutral
 * in src/core/pl_instance.c; hier verbleiben nur Parameter-Deskriptor-Aufbau,
 * Buffer-/MIDI-Uebersetzung, Transport-/Bypass-Panik und die EINZIGE
 * setLatencySamples-Stelle.
 */

#include "PluginProcessor.h"
#include "gui/PluginEditor.h"
#include "core/pl_params.h"
#include "dsp/sparta_pitch_shift.h"

#include <algorithm>
#include <cmath>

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

    /* Bildet die bisherigen Host-String-Formate auf die JUCE-Attribute ab.
       Reine Anzeige; Werte/Ranges/Defaults kommen aus dem Deskriptor. */
    juce::AudioParameterFloatAttributes makeFloatAttributes(const PL_ParamDesc& d)
    {
        auto attrs = juce::AudioParameterFloatAttributes()
                         .withAutomatable(d.automatable != 0);
        const juce::String id(d.id);
        if (id == "pitchSemitones")
            attrs = attrs.withLabel("st").withStringFromValueFunction(formatSemitones);
        else if (id == "a4")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 1) + " Hz"; });
        else if (id == "glideMs")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 1) + " ms"; });
        else if (id == "velocityFloor" || id == "velocityCeiling")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 1) + " dBFS"; });
        else if (id == "velocityDepth")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 0) + " %"; });
        else if (id == "modDepthCents")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 0) + " ct"; });
        else if (id == "multiResSplitHz")
            attrs = attrs.withStringFromValueFunction([](float v, int) {
                return juce::String(v, 0) + " Hz"; });
        return attrs;
    }

    juce::AudioParameterIntAttributes makeIntAttributes(const PL_ParamDesc& d)
    {
        auto attrs = juce::AudioParameterIntAttributes()
                         .withAutomatable(d.automatable != 0);
        const juce::String id(d.id);
        if (id == "fixedReferenceNote")
            attrs = attrs.withStringFromValueFunction([](int v, int) {
                return formatNoteName(v); });
        else if (id == "bendRange" || id == "pitchWheelRange")
            attrs = attrs.withStringFromValueFunction([](int v, int) {
                return juce::String(v) + " st"; });
        else if (id == "portamentoMode")
            attrs = attrs.withStringFromValueFunction([](int v, int) {
                if (v <= -1) return juce::String("Off");
                if (v == 0)  return juce::String("Overlap (0 ms)");
                if (v <= 500) return juce::String("Legato ") + juce::String(v)
                                     + " ms";
                return juce::String("Always"); });
        return attrs;
    }

    /* Layout entsteht aus dem Parameter-Deskriptor (eine Wahrheit). */
    juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> params;

        const int count = pl_params_count();
        for (int i = 0; i < count; ++i)
        {
            const PL_ParamDesc* d = pl_params_at(i);
            if (d == nullptr)
                continue;
            const juce::ParameterID pid{ d->id, 1 };

            switch (d->type)
            {
                case PL_PARAM_FLOAT:
                    params.push_back(std::make_unique<juce::AudioParameterFloat>(
                        pid, d->label,
                        juce::NormalisableRange<float>(
                            (float) d->min, (float) d->max, (float) d->step),
                        (float) d->def,
                        makeFloatAttributes(*d)));
                    break;

                case PL_PARAM_INT:
                    params.push_back(std::make_unique<juce::AudioParameterInt>(
                        pid, d->label,
                        (int) d->min, (int) d->max, (int) d->def,
                        makeIntAttributes(*d)));
                    break;

                case PL_PARAM_CHOICE:
                {
                    juce::StringArray choices;
                    for (int c = 0; c < d->nChoices; ++c)
                        choices.add(d->choices[c]);
                    params.push_back(std::make_unique<juce::AudioParameterChoice>(
                        pid, d->label, choices, (int) d->def,
                        juce::AudioParameterChoiceAttributes()
                            .withAutomatable(d->automatable != 0)));
                    break;
                }

                case PL_PARAM_BOOL:
                    params.push_back(std::make_unique<juce::AudioParameterBool>(
                        pid, d->label, d->def != 0.0,
                        juce::AudioParameterBoolAttributes()
                            .withAutomatable(d->automatable != 0)));
                    break;
            }
        }

        return { params.begin(), params.end() };
    }
}

PluginProcessor::PluginProcessor()
    : AudioProcessor(BusesProperties()
                        .withInput("Input", juce::AudioChannelSet::stereo(), true)
                        .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      parameters(*this, nullptr, "PITCHLAB_SETTINGS", createParameterLayout())
{
    /* Host-neutraler Kern: Module, Swap-Layer, Detektoren, MIDI und Mix. */
    instance = pl_instance_create();
    /* Paket E.3: Live-Plugin startet in Phase-Lock (1), waehrend der C-Kern
       fuer bit-identische Tests auf OFF (0) bleibt. */
    pl_instance_set_phase_lock(instance, SPARTA_PITCH_SHIFT_PHASE_LOCK_FULL);

    /* Listener aus dem Deskriptor registrieren - eine vergessene
       Registrierung ist damit ausgeschlossen. */
    for (int i = 0; i < pl_params_count(); ++i)
        if (const PL_ParamDesc* d = pl_params_at(i))
            parameters.addParameterListener(d->id, this);

    /* Alle allokierenden/latenzmelde­nden Vorgaenge laufen ausschliesslich hier
       im Message-Thread. 15 ms greift zuegig, ohne Bedien-Latenz zu erzeugen. */
    startTimer(15);
}

PluginProcessor::~PluginProcessor()
{
    stopTimer();
    /* Kehrseite der Deskriptor-Schleife im Konstruktor. */
    for (int i = 0; i < pl_params_count(); ++i)
        if (const PL_ParamDesc* d = pl_params_at(i))
            parameters.removeParameterListener(d->id, this);

    pl_instance_destroy(&instance);
}

PL_ParamBlock PluginProcessor::currentParamBlock() const
{
    PL_ParamBlock block {};
    const int count = pl_params_count();
    for (int i = 0; i < count; ++i)
    {
        const PL_ParamDesc* d = pl_params_at(i);
        if (d == nullptr)
            continue;
        float v = (float) d->def;
        if (auto* p = parameters.getRawParameterValue(d->id))
            v = p->load();
        block.value[i] = v;
    }
    block.generation = 0;
    return block;
}

void PluginProcessor::parameterChanged(const juce::String& parameterID, float newValue)
{
    /* Unbekannte IDs sauber ignorieren (keine Exception, kein Log in RT-Naehe). */
    const int index = pl_params_index_of(parameterID.toRawUTF8());
    if (index < 0)
        return;
    if (instance != nullptr)
        pl_instance_set_param(instance, (PL_ParamId) index, (double) newValue);
}

void PluginProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    if (instance == nullptr)
        return;

    const PL_ParamBlock block = currentParamBlock();
    pl_instance_prepare(instance, sampleRate, samplesPerBlock,
                        getTotalNumInputChannels(), getTotalNumOutputChannels(),
                        &block);

    /* APVTS-Zeiger je Parameter einmal cachen; im Audio-Thread nur load(). */
    for (int i = 0; i < pl_params_count(); ++i)
    {
        const PL_ParamDesc* d = pl_params_at(i);
        paramCache[i] = d ? parameters.getRawParameterValue(d->id) : nullptr;
    }
    blockGeneration = 0;

    /* WP-75: Analyzer-Ringe leeren (Groesse steht fest, keine Allokation). */
    analyzerFifoIn.reset();
    analyzerFifoOut.reset();

    wasPlaying = 0;
    wasBypassed = 0;

    syncLatencyToHost();
}

void PluginProcessor::releaseResources()
{
    /* Panik: Noten duerfen nach dem Freigeben nicht haengen bleiben; der Kern
       setzt die Anforderung atomar (All-Notes-Off + Bend-Reset). */
    if (instance != nullptr)
        pl_instance_release(instance);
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

    if (instance == nullptr) {
        buffer.clear();
        return;
    }

    /* Panik-Ausloeser: Flanken von Transport-Stop und Bypass. */
    if (auto* ph = getPlayHead()) {
        if (auto pos = ph->getPosition()) {
            const int playing = pos->getIsPlaying() ? 1 : 0;
            if (wasPlaying && !playing)
                pl_instance_request_panic(instance);
            wasPlaying = playing;
        }
    }
    if (auto* bp = getBypassParameter()) {
        const int bypassed = (bp->getValue() > 0.5f) ? 1 : 0;
        if (bypassed && !wasBypassed)
            pl_instance_request_panic(instance);
        wasBypassed = bypassed;
    }

    /* Block-Snapshot aus dem gecachten Atomik-Array - ein load() je Parameter,
       kein String-Lookup im Audio-Thread; generation++ markiert den Block. */
    PL_ParamBlock block {};
    const int nParams = pl_params_count();
    for (int i = 0; i < nParams; ++i)
    {
        if (paramCache[i] != nullptr)
            block.value[i] = paramCache[i]->load(std::memory_order_relaxed);
        else
        {
            const PL_ParamDesc* d = pl_params_at(i);
            block.value[i] = (d != nullptr) ? (float) d->def : 0.0f;
        }
    }
    block.generation = ++blockGeneration;
    pl_instance_begin_block(instance, &block);

    /* ---- MIDI-In: juce::MidiMessage -> PL_MidiInEvent --------------------- */
    PL_MidiInEvent inEvents[PL_INSTANCE_MAX_IN_EVENTS];
    int nInEvents = 0;
    const int lastOff = juce::jmax(0, nSamples - 1);

    for (const auto meta : midi) {
        if (nInEvents >= PL_INSTANCE_MAX_IN_EVENTS)
            break;
        const auto msg = meta.getMessage();
        PL_MidiInEvent ev;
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
        } else if (msg.isController() && msg.getControllerNumber() == 1) {
            ev.type = PL_MIDIIN_MOD_WHEEL;
            ev.value = msg.getControllerValue();
        } else if (msg.isChannelPressure()) {
            ev.type = PL_MIDIIN_CHANNEL_PRESSURE;
            ev.value = msg.getChannelPressureValue();
        } else if (msg.isAftertouch()) {
            ev.type = PL_MIDIIN_POLY_AFTERTOUCH;
            ev.note = msg.getNoteNumber();
            ev.value = msg.getAfterTouchValue();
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

    const int nIn  = juce::jmin(totalIn, buffer.getNumChannels());
    const int nOut = juce::jmin(totalOut, buffer.getNumChannels());

    PL_MidiOutEvent outEvents[PL_INSTANCE_MAX_OUT_EVENTS];
    int nOutEvents = 0;

    /* WP-75: Analyzer-Rohdaten nur bei sichtbarem Editor kopieren (sonst
     * null Audio-Thread-Overhead). */
    const bool uiOpen = editorVisible.load(std::memory_order_relaxed);
    int anaN = 0;
    if (uiOpen) {
        const int anaRoom = juce::jmin(analyzerFifoIn.getFreeSpace(),
                                       analyzerFifoOut.getFreeSpace());
        anaN = juce::jmin(nSamples, anaRoom);
        if (anaN > 0 && nIn > 0 && nOut > 0)
            pushAnalyzer(buffer.getReadPointer(0), analyzerFifoIn,
                         analyzerRingIn, anaN);
    }

    pl_instance_process(instance,
                        buffer.getArrayOfReadPointers(),
                        buffer.getArrayOfWritePointers(),
                        nIn, nOut, nSamples,
                        inEvents, nInEvents,
                        outEvents, PL_INSTANCE_MAX_OUT_EVENTS, &nOutEvents);

    if (uiOpen) {
        if (anaN > 0 && nOut > 0)
            pushAnalyzer(buffer.getReadPointer(0), analyzerFifoOut,
                         analyzerRingOut, anaN);
        publishFormantDiag();
    }

    /* Eingehendes MIDI wird konsumiert und NICHT durchgeschleift: das
       verhindert eine MIDI-Rueckkopplungsschleife im Host (der MIDI-Out
       speist sich ausschliesslich aus der Eingangs-Detection). */
    midi.clear();

    /* ---- PL_MidiOutEvent -> juce::MidiMessage ---------------------------- */
    for (int k = 0; k < nOutEvents; ++k) {
        const PL_MidiEvent& e = outEvents[k].event;
        /* MIDI-Konvention: Note-On mit Velocity 0 gilt als Note-Off. Reine
           Abbildung im Adapter, damit hier keine Modulaufrufe verbleiben. */
        int etype = e.type;
        if (etype == PL_MIDI_NOTE_ON && e.velocity == 0)
            etype = PL_MIDI_NOTE_OFF;
        juce::MidiMessage msg;
        switch (etype) {
            case PL_MIDI_NOTE_ON:
                msg = juce::MidiMessage::noteOn(e.channel, e.note,
                                                (juce::uint8) e.velocity);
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
                continue;
        }
        midi.addEvent(msg, juce::jlimit(0, juce::jmax(0, nSamples - 1),
                                        outEvents[k].sampleOffset));
    }
}

void PluginProcessor::syncLatencyToHost()
{
    if (instance == nullptr)
        return;

    /* Der Kern berechnet und speichert die Latenz; dies ist die EINZIGE
       setLatencySamples-Stelle im gesamten Plugin. */
    const int latency = pl_instance_latency(instance);
    if (latency != getLatencySamples()) {
        setLatencySamples(latency);
        updateHostDisplay(juce::AudioProcessor::ChangeDetails().withLatencyChanged(true));
    }
}

void PluginProcessor::timerCallback()
{
    if (instance == nullptr)
        return;

    /* Der Kern besitzt Reconfig-/Latenz-Hoheit; service() erledigt Codec-Re-Init,
       Poly-GC/Build, Dry-Tap, Latenz, MIDI-Delay und Panik im Message-Thread. */
    pl_instance_service(instance);

    /* Latenz an den Host melden (einzige setLatencySamples-Stelle). */
    syncLatencyToHost();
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

    /* WP-31: Der Kern-Zustand wird als eigener Blob in den XML-Baum gelegt.
       Die Spiegelung der APVTS-Werte bleibt vorerst erhalten, damit die
       JUCE-Parameter und aeltere Sessions weiter funktionieren; sie entfaellt,
       sobald WP-70 den zweiten Host-Adapter bringt. */
    if (instance != nullptr) {
        /* WP-92: 59 Parameter (vorher 56) -> Blob passt nicht mehr in 256
         * Byte. 512 Byte lassen auch kuenftige Parameter zu. */
        unsigned char blob[512];
        const size_t blobSize =
            pl_instance_state_save(instance, blob, sizeof(blob));
        if (blobSize > 0) {
            auto* node = xml->createNewChildElement("PITCHLAB_STATE");
            node->setAttribute("version", (int) pl_instance_state_version());
            node->setAttribute("encoding", "base64");
            node->addTextElement(
                juce::Base64::toBase64(blob, blobSize));
        }
    }

    copyXmlToBinary(*xml, destData);
}

void PluginProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    std::unique_ptr<juce::XmlElement> xml(getXmlFromBinary(data, sizeInBytes));
    if (xml == nullptr || !xml->hasTagName("PITCHLABSETTINGS"))
        return;

    /* WP-31: zuerst den Kern-Blob versuchen. pl_instance_state_load validiert
       vollstaendig VOR jeder Aenderung; schlaegt es fehl, bleibt der Zustand
       unberuehrt und die bestehende Legacy-Migration laeuft unveraendert. */
    if (instance != nullptr) {
        const juce::XmlElement* node = xml->getChildByName("PITCHLAB_STATE");
        if (node != nullptr) {
            juce::MemoryOutputStream decoded;
            if (juce::Base64::convertFromBase64(decoded, node->getAllSubText())
                && decoded.getDataSize() > 0
                && pl_instance_state_load(instance, decoded.getData(),
                                          decoded.getDataSize()) == PL_STATE_OK) {
                /* APVTS-Werte aus dem geladenen Kern-Zustand still ueber ValueTree
                   spiegeln (KEIN setValueNotifyingHost waehrend setStateInformation,
                   sonst kaempfen Host und ComboBoxAttachments gegeneinander), dann
                   den Kern erneut angleichen. Panik/Reconfigure hat der Kern
                   beim Laden bereits angefordert (nicht doppelt). */
                PL_InstanceState st {};
                if (pl_instance_state_get(instance, &st) == 0) {
                    /* Paket H: alte States mit formantMode == 3
                       ("bewahren (NN)") sauber migrieren. */
                    if ((int)(st.param[PL_PARAM_FORMANT_MODE] + 0.5f) == 3) {
                        st.param[PL_PARAM_FORMANT_MODE] = 1.0f;
                        if (st.param[PL_PARAM_FORMANT_MODEL] < 0.5f)
                            st.param[PL_PARAM_FORMANT_MODEL] = 1.0f;
                    }
                    juce::ValueTree newState(parameters.state.getType());
                    for (int i = 0; i < pl_params_count(); ++i) {
                        const PL_ParamDesc* d = pl_params_at(i);
                        if (d == nullptr)
                            continue;
                        double val = (double) st.param[i];
                        if (!std::isfinite(val))
                            val = d->def;
                        val = juce::jlimit(d->min, d->max, val);
                        if (d->type == PL_PARAM_CHOICE
                            || d->type == PL_PARAM_INT
                            || d->type == PL_PARAM_BOOL) {
                            val = (double) juce::roundToInt(val);
                        }
                        juce::ValueTree paramTree("PARAM");
                        paramTree.setProperty("id", d->id, nullptr);
                        paramTree.setProperty("value", (float) val, nullptr);
                        newState.addChild(paramTree, -1, nullptr);
                    }
                    parameters.replaceState(newState);
                }
                const PL_ParamBlock block = currentParamBlock();
                pl_instance_resync(instance, &block);
                return;
            }
        }
    }

    /* Migration alter States: pitchSource/pitchReference werden ueber
       pl_migrate_legacy_state() auf das aktuelle Schema 3 gehoben. */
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

    /* Paket H: Legacy-Migration fuer formantMode == 3 ("bewahren (NN)").
       Neu: formantMode = 1 (Bewahren) + formantModel = 1 (erstes NN-Modell). */
    {
        juce::XmlElement* modeChild = nullptr;
        juce::XmlElement* modelChild = nullptr;
        for (auto* child : xml->getChildIterator()) {
            if (!child->hasTagName("PARAM"))
                continue;
            const auto id = child->getStringAttribute("id");
            if (id == "formantMode")
                modeChild = child;
            else if (id == "formantModel")
                modelChild = child;
        }
        if (modeChild != nullptr
            && (int)(modeChild->getDoubleAttribute("value", 0.0) + 0.5) == 3) {
            modeChild->setAttribute("value", 1.0);
            if (modelChild == nullptr) {
                auto* added = xml->createNewChildElement("PARAM");
                added->setAttribute("id", "formantModel");
                added->setAttribute("value", 1.0);
            } else if ((int)(modelChild->getDoubleAttribute("value", 0.0) + 0.5) == 0) {
                modelChild->setAttribute("value", 1.0);
            }
        }
    }

    /* Legacy-XML-Werte strikt auf [min, max] klemmen, damit veraltete/ungueltige
       Werte keine ComboBoxAttachments korrumpieren koennen. */
    for (auto* child : xml->getChildIterator()) {
        if (!child->hasTagName("PARAM"))
            continue;
        const auto id = child->getStringAttribute("id");
        if (const PL_ParamDesc* d = pl_params_find(id.toRawUTF8())) {
            double val = child->getDoubleAttribute("value", d->def);
            if (!std::isfinite(val))
                val = d->def;
            val = juce::jlimit(d->min, d->max, val);
            if (d->type == PL_PARAM_CHOICE
                || d->type == PL_PARAM_INT
                || d->type == PL_PARAM_BOOL) {
                val = (double) juce::roundToInt(val);
            }
            child->setAttribute("value", val);
        }
    }

    parameters.replaceState(juce::ValueTree::fromXml(*xml));

    /* Preset-/State-Laden: Noten koennen haengen bleiben -> Panik anfordern,
       danach alle Werte in den Kern spiegeln (RESYNC). */
    if (instance != nullptr) {
        pl_instance_request_panic(instance);
        const PL_ParamBlock block = currentParamBlock();
        pl_instance_resync(instance, &block);
    }
}

void PluginProcessor::pushAnalyzer(const float* src, juce::AbstractFifo& fifo,
                                   std::array<float, kAnalyzerRing>& ring, int n)
{
    if (src == nullptr || n <= 0)
        return;

    int s1 = 0, sz1 = 0, s2 = 0, sz2 = 0;
    fifo.prepareToWrite(n, s1, sz1, s2, sz2);
    if (sz1 > 0)
        std::copy(src, src + sz1, ring.begin() + s1);
    if (sz2 > 0)
        std::copy(src + sz1, src + sz1 + sz2, ring.begin() + s2);
    fifo.finishedWrite(sz1 + sz2);
}

void PluginProcessor::publishFormantDiag()
{
    if (instance == nullptr)
        return;

    float kSrc[kDiagKSrc] {};
    float factor = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;
    const int got = pl_instance_get_formant_src_diag(instance, kSrc,
                                                     kDiagKSrc, &factor,
                                                     &lpcTime, &lpcActive);

    const uint32_t s = diagSeq.load(std::memory_order_relaxed);
    diagSeq.store(s + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    for (int i = 0; i < kDiagKSrc; ++i)
        diagKSrc[(size_t) i] = (i < got) ? kSrc[i] : 0.0f;
    diagGot = got;
    diagFactor = factor;
    diagLpcTime = lpcTime;
    diagLpcActive = lpcActive;
    diagSeq.store(s + 2u, std::memory_order_release);
}

int PluginProcessor::readAnalyzerSamples(float* dstIn, float* dstOut, int n)
{
    if (dstIn == nullptr || dstOut == nullptr || n <= 0)
        return 0;

    int ready = juce::jmin(analyzerFifoIn.getNumReady(),
                           analyzerFifoOut.getNumReady());
    /* Erst lesen, wenn ein VOLLES Fenster vorliegt; sonst sammelt der Ring
     * ueber mehrere Timer-Ticks. Sonst entstuende eine FFT auf 128 Samples
     * (fast leer) - genau der Effekt, der die Anzeige zuvor leer liess. */
    if (ready < n)
        return 0;

    /* Aeltere Samples verwerfen: die Anzeige zeigt das aktuellste Fenster. */
    const int drop = ready - n;
    if (drop > 0)
    {
        int d1 = 0, dsz1 = 0, d2 = 0, dsz2 = 0;
        analyzerFifoIn.prepareToRead(drop, d1, dsz1, d2, dsz2);
        analyzerFifoIn.finishedRead(dsz1 + dsz2);
        analyzerFifoOut.prepareToRead(drop, d1, dsz1, d2, dsz2);
        analyzerFifoOut.finishedRead(dsz1 + dsz2);
        ready -= drop;
    }

    const int want = n;
    if (want <= 0)
        return 0;

    int s1 = 0, sz1 = 0, s2 = 0, sz2 = 0;
    analyzerFifoIn.prepareToRead(want, s1, sz1, s2, sz2);
    if (sz1 > 0)
        std::copy(analyzerRingIn.begin() + s1,
                  analyzerRingIn.begin() + s1 + sz1, dstIn);
    if (sz2 > 0)
        std::copy(analyzerRingIn.begin() + s2,
                  analyzerRingIn.begin() + s2 + sz2, dstIn + sz1);
    analyzerFifoIn.finishedRead(sz1 + sz2);

    int o1 = 0, osz1 = 0, o2 = 0, osz2 = 0;
    analyzerFifoOut.prepareToRead(want, o1, osz1, o2, osz2);
    if (osz1 > 0)
        std::copy(analyzerRingOut.begin() + o1,
                  analyzerRingOut.begin() + o1 + osz1, dstOut);
    if (osz2 > 0)
        std::copy(analyzerRingOut.begin() + o2,
                  analyzerRingOut.begin() + o2 + osz2, dstOut + osz1);
    analyzerFifoOut.finishedRead(osz1 + osz2);

    return sz1 + sz2;
}

void PluginProcessor::readFormantDiag(float* kSrc, float* kNn, float* factor,
                                      bool& nnValid)
{
    if (kSrc == nullptr || kNn == nullptr || factor == nullptr)
        return;

    int got = 0;
    float fac = 1.0f;
    long long lpcTime = 0;
    int lpcActive = 0;
    bool ok = false;

    for (int attempt = 0; attempt < 8; ++attempt)
    {
        const uint32_t s1 = diagSeq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0u)
            continue;
        for (int i = 0; i < kDiagKSrc; ++i)
            kSrc[i] = diagKSrc[(size_t) i];
        got = diagGot;
        fac = diagFactor;
        lpcTime = diagLpcTime;
        lpcActive = diagLpcActive;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (diagSeq.load(std::memory_order_relaxed) == s1) {
            ok = true;
            break;
        }
    }

    for (int i = 0; i < kDiagKNn; ++i)
        kNn[i] = 0.0f;
    *factor = fac;
    nnValid = false;

    if (ok && lpcActive != 0 && got >= kDiagKNn && instance != nullptr) {
        const int nnGot = pl_instance_compute_formant_nn_diag(
            instance, kSrc, got, fac, lpcTime, lpcActive, kNn, kDiagKNn);
        nnValid = (nnGot > 0);
    }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PluginProcessor();
}
