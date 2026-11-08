/*
 * PitchLab - eigenstaendiges Pitch-Shift-Plugin (P1 + P2 + P3 + P4).
 *
 * Seit WP-30.1 ist dies ein duenner JUCE-Uebersetzer. Die Orchestrierung liegt
 * host-neutral in src/core/pl_instance.c; hier verbleiben nur:
 *   - der APVTS-/Parameter-Deskriptor-Aufbau,
 *   - das Uebersetzen von Host-Buffer und juce::MidiMessage,
 *   - Transport-/Bypass-Flanken als Panik-Anforderung,
 *   - die EINZIGE setLatencySamples-Stelle.
 */

#include "PluginProcessor.h"
#include "gui/PluginEditor.h"
#include "core/pl_params.h"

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
        else if (id == "bendRange")
            attrs = attrs.withStringFromValueFunction([](int v, int) {
                return juce::String(v) + " st"; });
        return attrs;
    }

    /* WP-20: Layout entsteht aus dem Parameter-Deskriptor (eine Wahrheit).
       Reihenfolge, IDs, Labels, Ranges, Steps, Defaults und Choice-Reihenfolgen
       sind exakt wie die frueher handgeschriebene Definition. */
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

    /* WP-20 Teil B: Listener aus dem Deskriptor registrieren - eine
       vergessene Registrierung ist damit ausgeschlossen. */
    for (int i = 0; i < pl_params_count(); ++i)
        if (const PL_ParamDesc* d = pl_params_at(i))
            parameters.addParameterListener(d->id, this);

    /* WP-28: alle allokierenden/latenzmelde­nden Vorgaenge (Poly-Build,
     * Latenz-Neuberechnung, syncLatencyToHost, Codec-Re-Init, Dry-Tap-Umstellung)
     * laufen ausschliesslich hier im Message-Thread. 15 ms statt 50 ms, damit
     * ein Parameter-Wunsch zuegig greift (unter der Wahrnehmbarkeit von
     * Bedien-Latenz, aber deutlich oefter als die alten 50 ms). */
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

    /* WP-30.2: APVTS-Zeiger je Parameter genau einmal cachen. Reihenfolge
       entspricht dem Deskriptor; im Audio-Thread wird nur noch load() benutzt. */
    for (int i = 0; i < pl_params_count(); ++i)
    {
        const PL_ParamDesc* d = pl_params_at(i);
        paramCache[i] = (d != nullptr) ? parameters.getRawParameterValue(d->id)
                                       : nullptr;
    }
    blockGeneration = 0;

    wasPlaying = 0;
    wasBypassed = 0;

    syncLatencyToHost();
}

void PluginProcessor::releaseResources()
{
    /* Panik: Noten duerfen nach dem Freigeben nicht haengen bleiben. Der Kern
       setzt die Anforderung atomar; der naechste processBlock (falls noch einer
       kommt) sendet All-Notes-Off + Bend-Reset. Zusaetzlich wird der Latenz-Ring
       geleert. */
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

    /* ---- Panik-Ausloeser: Flanken von Transport-Stop und Bypass. Der Kern
       konsumiert die Anforderung im naechsten process() beim Blockanfang. ---- */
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

    /* WP-30.2: Block-Snapshot aus dem gecachten Atomik-Array - ein load() je
       Parameter, kein getRawParameterValue/String-Lookup/pl_params_index_of.
       generation++ markiert jeden neuen Block. Der Kern liest den Snapshot
       als alleinigen Parameter-Pfad. */
    PL_ParamBlock block {};
    const int nParams = pl_params_count();
    for (int i = 0; i < nParams; ++i)
    {
        if (paramCache[i] != nullptr)
        {
            block.value[i] = paramCache[i]->load(std::memory_order_relaxed);
        }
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

    pl_instance_process(instance,
                        buffer.getArrayOfReadPointers(),
                        buffer.getArrayOfWritePointers(),
                        nIn, nOut, nSamples,
                        inEvents, nInEvents,
                        outEvents, PL_INSTANCE_MAX_OUT_EVENTS, &nOutEvents);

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

void PluginProcessor::pushParametersToEngine()
{
    if (instance == nullptr)
        return;

    /* State-Restore: alle Werte spiegeln (RESYNC), Poly-Engine auf die
       Zielkonfiguration bringen. */
    const PL_ParamBlock block = currentParamBlock();
    pl_instance_resync(instance, &block);
}

int PluginProcessor::syncLatencyToHost()
{
    if (instance == nullptr)
        return getLatencySamples();

    /* Der Kern berechnet und speichert die Latenz; dies ist die EINZIGE
       setLatencySamples-Stelle im gesamten Plugin. */
    const int latency = pl_instance_latency(instance);
    if (latency != getLatencySamples()) {
        setLatencySamples(latency);
        updateHostDisplay(juce::AudioProcessor::ChangeDetails().withLatencyChanged(true));
    }
    return latency;
}

void PluginProcessor::timerCallback()
{
    if (instance == nullptr)
        return;

    /* WP-30.3: Der Kern besitzt saemtliche Reconfig-/Latenz-Hoheit. service()
       erledigt im Message-Thread Codec-Re-Init (nur ausserhalb Poly), Poly-GC +
       Build (hoechstens ein Build pro Aufruf), Dry-Tap-Update nach echtem
       Codec-Swap, Latenzberechnung, MIDI-Delay-Abgleich und Panik. Der Adapter
       ruft nur noch service() und meldet das Ergebnis an den Host. */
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
    if (instance != nullptr)
        pl_instance_request_panic(instance);

    pushParametersToEngine();
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new PluginProcessor();
}
