/*
 * PitchLab - DPF plugin wrapper implementation (Package I, Step 1).
 * See PitchLabDpfPlugin.hpp for the threading contract.
 */
#include "PitchLabDpfPlugin.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

START_NAMESPACE_DISTRHO

// ---------------------------------------------------------------------------
// MIDI translation helpers (audio-thread, allocation-free)
// ---------------------------------------------------------------------------

static bool translateMidiIn(const MidiEvent& me, PL_MidiInEvent& out, int offset)
{
    if (me.size < 1 || me.size > MidiEvent::kDataSize)
        return false;  // ignore empty and SysEx (>4) events

    const uint8_t* const d = me.data;
    const uint8_t status = d[0];
    const int chan = static_cast<int>(status & 0x0F) + 1;

    out.sampleOffset = offset;
    out.channel      = chan;
    out.note         = 0;
    out.velocity     = 0;
    out.value        = 0;

    switch (status & 0xF0)
    {
    case 0x90:  // Note On (velocity 0 == Note Off)
        if (me.size < 3) return false;
        if (d[2] > 0)
        {
            out.type     = PL_MIDIIN_NOTE_ON;
            out.note     = d[1] & 0x7F;
            out.velocity = d[2] & 0x7F;
        }
        else
        {
            out.type = PL_MIDIIN_NOTE_OFF;
            out.note = d[1] & 0x7F;
        }
        return true;

    case 0x80:  // Note Off
        if (me.size < 2) return false;
        out.type = PL_MIDIIN_NOTE_OFF;
        out.note = d[1] & 0x7F;
        return true;

    case 0xB0:  // Control Change
        if (me.size < 3) return false;
        switch (d[1])
        {
        case 1:
            out.type  = PL_MIDIIN_MOD_WHEEL;
            out.value = d[2] & 0x7F;
            return true;
        case 64:
            out.type  = PL_MIDIIN_SUSTAIN;
            out.value = d[2] & 0x7F;
            return true;
        case 120:
        case 123:
            out.type = PL_MIDIIN_ALL_NOTES_OFF;
            return true;
        default:
            /* WP-114: forward all other CC 0..119 as a generic control change
             * so the optional Freeze MIDI CC (and future CC mappings) work. */
            if ((d[1] & 0x7F) <= 119)
            {
                out.type  = PL_MIDIIN_CC;
                out.note  = d[1] & 0x7F;
                out.value = d[2] & 0x7F;
                return true;
            }
            return false;
        }

    case 0xE0:  // Pitch Bend
        if (me.size < 3) return false;
        out.type  = PL_MIDIIN_PITCH_BEND;
        out.value = static_cast<int>(d[1] & 0x7F) | (static_cast<int>(d[2] & 0x7F) << 7);
        return true;

    case 0xD0:  // Channel Pressure
        if (me.size < 2) return false;
        out.type  = PL_MIDIIN_CHANNEL_PRESSURE;
        out.value = d[1] & 0x7F;
        return true;

    case 0xA0:  // Polyphonic Key Pressure
        if (me.size < 3) return false;
        out.type  = PL_MIDIIN_POLY_AFTERTOUCH;
        out.note  = d[1] & 0x7F;
        out.value = d[2] & 0x7F;
        return true;

    default:
        return false;
    }
}

static void buildMidiOut(const PL_MidiEvent& e, MidiEvent& me, uint32_t frame)
{
    me.frame   = frame;
    me.size    = 3;
    me.dataExt = nullptr;

    const int ch = (e.channel >= 1 && e.channel <= 16) ? e.channel : 1;
    int type = e.type;
    if (type == PL_MIDI_NOTE_ON && e.velocity == 0)
        type = PL_MIDI_NOTE_OFF;  // MIDI convention

    switch (type)
    {
    case PL_MIDI_NOTE_ON:
        me.data[0] = static_cast<uint8_t>(0x90 | (ch - 1));
        me.data[1] = static_cast<uint8_t>(e.note & 0x7F);
        me.data[2] = static_cast<uint8_t>(e.velocity & 0x7F);
        break;
    case PL_MIDI_NOTE_OFF:
        me.data[0] = static_cast<uint8_t>(0x80 | (ch - 1));
        me.data[1] = static_cast<uint8_t>(e.note & 0x7F);
        me.data[2] = 0;
        break;
    case PL_MIDI_PITCH_BEND:
        me.data[0] = static_cast<uint8_t>(0xE0 | (ch - 1));
        me.data[1] = static_cast<uint8_t>(e.bend14 & 0x7F);
        me.data[2] = static_cast<uint8_t>((e.bend14 >> 7) & 0x7F);
        break;
    case PL_MIDI_ALL_NOTES_OFF:
        me.data[0] = static_cast<uint8_t>(0xB0 | (ch - 1));
        me.data[1] = 123;
        me.data[2] = 0;
        break;
    case PL_MIDI_ALL_SOUND_OFF:
        me.data[0] = static_cast<uint8_t>(0xB0 | (ch - 1));
        me.data[1] = 120;
        me.data[2] = 0;
        break;
    default:
        me.size = 0;
        break;
    }
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

PitchLabDpfPlugin::PitchLabDpfPlugin()
    : Plugin(PL_PARAM_COUNT, 0, 9)  // 95 parameters, 0 programs, 9 states
{
    instance = pl_instance_create();

    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        paramCache[i].store(d != nullptr ? static_cast<float>(d->def) : 0.0f,
                            std::memory_order_relaxed);
    }

    if (instance != nullptr)
    {
        /* Live default: Phase-Lock (1), same as the JUCE live adapter. */
        pl_instance_set_phase_lock(instance, phaseLockMode.load(std::memory_order_relaxed));
    }

    bridge.bind(instance);
    silentBuffer.assign(1024u, 0.0f);
}

PitchLabDpfPlugin::~PitchLabDpfPlugin()
{
    stopServiceThread();
    {
        std::lock_guard<std::mutex> lock(controlMutex);
        releaseCore();
    }
    if (instance != nullptr)
        pl_instance_destroy(&instance);
    bridge.bind(nullptr);
}

void PitchLabDpfPlugin::uiSetPhaseLock(int mode) noexcept
{
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    phaseLockMode.store(mode, std::memory_order_relaxed);
    if (instance != nullptr)
        pl_instance_set_phase_lock(instance, mode);
    requestServiceWake();
}

void PitchLabDpfPlugin::uiSetFreezeHold(bool down) noexcept
{
    if (instance != nullptr)
        pl_instance_freeze_ui_hold(instance, down ? 1 : 0);
}

void PitchLabDpfPlugin::uiClearFreeze() noexcept
{
    if (instance != nullptr)
        pl_instance_freeze_ui_clear(instance);
}

std::string PitchLabDpfPlugin::uiActivePreset() const
{
    std::lock_guard<std::mutex> lock(activePresetMutex_);
    return activePreset_;
}

// ---------------------------------------------------------------------------
// DPF information / init
// ---------------------------------------------------------------------------

void PitchLabDpfPlugin::initAudioPort(bool input, uint32_t index, AudioPort& port)
{
    Plugin::initAudioPort(input, index, port);

    if (input)
    {
        if (index == 0)
        {
            port.name   = "input_1";
            port.symbol = "input_1";
        }
        else
        {
            port.name   = "input_2";
            port.symbol = "input_2";
        }
    }
    else
    {
        port.name   = (index == 0) ? "output_1" : "output_2";
        port.symbol = (index == 0) ? "output_1" : "output_2";
    }
}

void PitchLabDpfPlugin::initParameter(uint32_t index, Parameter& parameter)
{
    if (index >= static_cast<uint32_t>(PL_PARAM_COUNT))
        return;

    const PL_ParamDesc* const d = pl_params_at(static_cast<int>(index));
    if (d == nullptr)
        return;

    parameter.name        = d->label;
    parameter.shortName   = d->label;
    parameter.symbol      = d->id;
    parameter.unit        = (d->unit != nullptr && d->unit[0] != '\0') ? d->unit : "";
    parameter.description = (d->doc != nullptr) ? d->doc : "";
    parameter.midiCC      = 0;  // no fake MIDI-CC parameters

    parameter.ranges.min = static_cast<float>(d->min);
    parameter.ranges.max = static_cast<float>(d->max);
    parameter.ranges.def = static_cast<float>(d->def);
    parameter.ranges.fixDefault();

    uint32_t hints = 0;
    if (d->automatable)
        hints |= kParameterIsAutomatable;
    if (d->type == PL_PARAM_BOOL)
        hints |= kParameterIsBoolean | kParameterIsInteger;
    else if (d->type == PL_PARAM_INT)
        hints |= kParameterIsInteger;
    parameter.hints = hints;

    if (d->type == PL_PARAM_CHOICE && d->nChoices > 0 && d->choices != nullptr)
    {
        ParameterEnumerationValue* const values =
            new ParameterEnumerationValue[static_cast<size_t>(d->nChoices)];
        for (int c = 0; c < d->nChoices; ++c)
            values[c] = ParameterEnumerationValue(static_cast<float>(c), d->choices[c]);

        parameter.hints |= kParameterIsInteger;
        parameter.enumValues.count          = static_cast<uint8_t>(d->nChoices);
        parameter.enumValues.restrictedMode = true;
        parameter.enumValues.values         = values;
        parameter.enumValues.deleteLater    = true;
    }
}

void PitchLabDpfPlugin::initState(uint32_t index, State& state)
{
    switch (index)
    {
    case 0:
        state.key          = "phaseLockMode";
        state.defaultValue = "1";
        state.label        = "Phase-Lock Mode";
        state.description  = "0 = off, 1 = phase lock, 2 = region";
        state.hints        = kStateIsHostReadable;
        break;
    case 1:
        state.key          = "schemaVersion";
        state.defaultValue = "1";
        state.label        = "State Schema";
        state.description  = "PitchLab DPF state schema version";
        state.hints        = kStateIsHostReadable;
        break;
    /* WP-81g: UI-only payload, but host-readable/writable so the DAW saves and
     * restores window size and tab selection with the session preset. */
    case 2:
        state.key          = "uiWidth";
        state.defaultValue = "1140";
        state.label        = "UI Width";
        state.description  = "Editor width in px (760..3840)";
        state.hints        = kStateIsHostReadable;
        break;
    case 3:
        state.key          = "uiHeight";
        state.defaultValue = "800";
        state.label        = "UI Height";
        state.description  = "Editor height in px (640..2160)";
        state.hints        = kStateIsHostReadable;
        break;
    case 4:
        state.key          = "uiStageTab";
        state.defaultValue = "1";
        state.label        = "UI Stage Tab";
        state.description  = "Visualization tab (0 = Pitch, 1 = Spectrum, "
                             "2 = Waterfall, 3 = X-Ray)";
        state.hints        = kStateIsHostReadable;
        break;
    case 5:
        state.key          = "uiDeckTab";
        state.defaultValue = "0";
        state.label        = "UI Deck Tab";
        state.description  = "Parameter deck tab (0..7)";
        state.hints        = kStateIsHostReadable;
        break;
    case 6:
        state.key          = "uiDeckCollapsed";
        state.defaultValue = "0";
        state.label        = "UI Deck Collapsed";
        state.description  = "Parameter deck collapsed to its tab strip";
        state.hints        = kStateIsHostReadable;
        break;
    case 7:
        state.key          = "activePreset";
        state.defaultValue = "";
        state.label        = "Active Preset";
        state.description  = "Currently selected preset name";
        state.hints        = kStateIsHostReadable;
        break;
    /* WP-109: UI-only piano-roll zoom mode, host-readable/writable so the
     * DAW restores the vertical zoom with the session. */
    case 8:
        state.key          = "uiPitchZoom";
        state.defaultValue = "0";
        state.label        = "UI Pitch Zoom";
        state.description  = "Piano-Roll vertical zoom (0 = Fit, 1..4 = 1..4 Oct, 5 = Full)";
        state.hints        = kStateIsHostReadable;
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

namespace {

int clampInt(int v, int lo, int hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

bool isPresetSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r'
        || c == '\v' || c == '\f';
}

std::string trimPresetName(const char* value)
{
    if (value == nullptr)
        return std::string();

    std::string text(value);
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && isPresetSpace(text[begin]))
        ++begin;
    while (end > begin && isPresetSpace(text[end - 1]))
        --end;
    text = text.substr(begin, end - begin);
    if (text.size() > 255u)
        text.resize(255u);
    return text;
}

} // namespace

String PitchLabDpfPlugin::getState(const char* key) const
{
    if (key == nullptr)
        return String();

    int value = 0;
    if (std::strcmp(key, "phaseLockMode") == 0)
        value = phaseLockMode.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "schemaVersion") == 0)
        return String("1");
    else if (std::strcmp(key, "activePreset") == 0)
    {
        std::lock_guard<std::mutex> lock(activePresetMutex_);
        return String(activePreset_.c_str());
    }
    else if (std::strcmp(key, "uiWidth") == 0)
        value = uiWidth_.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "uiHeight") == 0)
        value = uiHeight_.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "uiStageTab") == 0)
        value = uiStageTab_.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "uiDeckTab") == 0)
        value = uiDeckTab_.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "uiDeckCollapsed") == 0)
        value = uiDeckCollapsed_.load(std::memory_order_relaxed);
    else if (std::strcmp(key, "uiPitchZoom") == 0)
        value = uiPitchZoom_.load(std::memory_order_relaxed);
    else
        return String();

    char buf[16];
    std::snprintf(buf, sizeof(buf), "%d", value);
    return String(buf);
}

void PitchLabDpfPlugin::setState(const char* key, const char* value)
{
    if (key == nullptr)
        return;

    const int parsed = (value != nullptr) ? std::atoi(value) : 0;

    if (std::strcmp(key, "phaseLockMode") == 0)
    {
        const int mode = clampInt((value != nullptr) ? parsed : 1, 0, 2);
        phaseLockMode.store(mode, std::memory_order_relaxed);
        if (instance != nullptr)
            pl_instance_set_phase_lock(instance, mode);
        requestServiceWake();
    }
    else if (std::strcmp(key, "activePreset") == 0)
    {
        /* WP-94: host-readable name only. No service wake-up, no DSP effect;
         * the mutex is never taken by the audio or service thread. */
        std::lock_guard<std::mutex> lock(activePresetMutex_);
        activePreset_ = trimPresetName(value);
    }
    /* WP-81g: UI payload only - no service wake-up, no DSP effect. */
    else if (std::strcmp(key, "uiWidth") == 0)
        uiWidth_.store(clampInt(parsed, 760, 3840), std::memory_order_relaxed);
    else if (std::strcmp(key, "uiHeight") == 0)
        uiHeight_.store(clampInt(parsed, 640, 2160), std::memory_order_relaxed);
    else if (std::strcmp(key, "uiStageTab") == 0)
        uiStageTab_.store(clampInt(parsed, 0, 3), std::memory_order_relaxed);
    else if (std::strcmp(key, "uiDeckTab") == 0)
        uiDeckTab_.store(clampInt(parsed, 0, 7), std::memory_order_relaxed);
    else if (std::strcmp(key, "uiDeckCollapsed") == 0)
        uiDeckCollapsed_.store(clampInt(parsed, 0, 1), std::memory_order_relaxed);
    /* WP-109: piano-roll zoom (0 = Fit, 1..4 = 1..4 Oct, 5 = Full). UI-only,
     * no service wake-up, no DSP effect. */
    else if (std::strcmp(key, "uiPitchZoom") == 0)
        uiPitchZoom_.store(clampInt(parsed, 0, 5), std::memory_order_relaxed);
    /* schemaVersion is informational; unknown keys are ignored. */
}

// ---------------------------------------------------------------------------
// Parameters
// ---------------------------------------------------------------------------

float PitchLabDpfPlugin::getParameterValue(uint32_t index) const
{
    if (index >= static_cast<uint32_t>(PL_PARAM_COUNT))
        return 0.0f;
    return paramCache[index].load(std::memory_order_relaxed);
}

void PitchLabDpfPlugin::setParameterValue(uint32_t index, float value)
{
    if (index >= static_cast<uint32_t>(PL_PARAM_COUNT))
        return;

    const PL_ParamDesc* const d = pl_params_at(static_cast<int>(index));
    if (d == nullptr)
        return;

    float v = value;
    if (v < static_cast<float>(d->min)) v = static_cast<float>(d->min);
    if (v > static_cast<float>(d->max)) v = static_cast<float>(d->max);

    paramCache[index].store(v, std::memory_order_relaxed);
    paramGen.fetch_add(1u, std::memory_order_relaxed);

    if (instance != nullptr)
        pl_instance_set_param(instance, static_cast<PL_ParamId>(index), static_cast<double>(v));

    /* No condition-variable notify here: setParameterValue may run on the
     * audio thread. The service thread polls this flag at ~30 Hz. */
    requestServiceWake();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

void PitchLabDpfPlugin::activate()
{
    double sr = getSampleRate();
    if (!(sr > 0.0))
        sr = 48000.0;
    uint32_t block = getBufferSize();
    if (block < 32u)
        block = 1024u;

    {
        std::lock_guard<std::mutex> lock(controlMutex);
        dspLoadSmoothed_ = 0.0f;
        prepareCore(sr, block);
    }
    startServiceThread();
}

void PitchLabDpfPlugin::deactivate()
{
    stopServiceThread();
    std::lock_guard<std::mutex> lock(controlMutex);
    releaseCore();
}

void PitchLabDpfPlugin::sampleRateChanged(double newSampleRate)
{
    if (!(newSampleRate > 0.0))
        return;
    std::lock_guard<std::mutex> lock(controlMutex);
    dspLoadSmoothed_ = 0.0f;
    sampleRate = newSampleRate;
    prepareCore(sampleRate, maxBlock);
}

void PitchLabDpfPlugin::bufferSizeChanged(uint32_t newBufferSize)
{
    std::lock_guard<std::mutex> lock(controlMutex);
    maxBlock = (newBufferSize < 32u) ? 1024u : newBufferSize;
    prepareCore(sampleRate, maxBlock);
}

void PitchLabDpfPlugin::prepareCore(double sr, uint32_t block)
{
    if (instance == nullptr)
        return;

    sampleRate = (sr > 0.0) ? sr : 48000.0;
    maxBlock   = (block < 32u) ? 1024u : block;

    if (prepared)
    {
        pl_instance_release(instance);
        prepared = false;
    }

    const uint32_t cap = std::max<uint32_t>(maxBlock, 1024u);
    if (silentBuffer.size() < cap)
        silentBuffer.assign(cap, 0.0f);

    PL_ParamBlock pb {};
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        pb.value[i] = paramCache[i].load(std::memory_order_relaxed);
    pb.generation = paramGen.load(std::memory_order_relaxed);

    pl_instance_prepare(instance, sampleRate, static_cast<int>(maxBlock), 2, 2, &pb);
    pl_instance_set_phase_lock(instance, phaseLockMode.load(std::memory_order_relaxed));
    prepared = true;

    reportedLatency.store(static_cast<uint32_t>(pl_instance_latency(instance)),
                          std::memory_order_relaxed);
}

void PitchLabDpfPlugin::releaseCore()
{
    if (instance != nullptr && prepared)
    {
        pl_instance_release(instance);
        prepared = false;
    }
    reportedLatency.store(0u, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Service thread
// ---------------------------------------------------------------------------

void PitchLabDpfPlugin::requestServiceWake() noexcept
{
    serviceWake.store(true, std::memory_order_relaxed);
}

void PitchLabDpfPlugin::startServiceThread()
{
#ifdef PL_DPF_TEST_HOOKS
    /* Deterministic test builds drive service explicitly. */
    return;
#else
    std::lock_guard<std::mutex> lock(serviceMutex);
    if (serviceRunning)
        return;
    serviceStop.store(false, std::memory_order_relaxed);
    serviceRunning = true;
    serviceThread  = std::thread(&PitchLabDpfPlugin::serviceLoop, this);
#endif
}

void PitchLabDpfPlugin::stopServiceThread()
{
    {
        std::lock_guard<std::mutex> lock(serviceMutex);
        if (!serviceRunning)
            return;
        serviceStop.store(true, std::memory_order_relaxed);
    }
    serviceCv.notify_all();
    if (serviceThread.joinable())
        serviceThread.join();
    std::lock_guard<std::mutex> lock(serviceMutex);
    serviceRunning = false;
}

void PitchLabDpfPlugin::serviceLoop()
{
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(serviceMutex);
            serviceCv.wait_for(lock, std::chrono::milliseconds(33),
                               [this] {
                                   return serviceStop.load(std::memory_order_relaxed)
                                       || serviceWake.load(std::memory_order_relaxed);
                               });
            if (serviceStop.load(std::memory_order_relaxed))
                break;
            serviceWake.store(false, std::memory_order_relaxed);
        }
        serviceOnceLocked();
    }
}

void PitchLabDpfPlugin::serviceOnceLocked()
{
    std::lock_guard<std::mutex> lock(controlMutex);
    if (instance != nullptr && prepared)
        pl_instance_service(instance);
    /* Keep the UI readout current even when no audio block is running.
     * Host latency is reported from run() (see handleLatency()). */
    if (instance != nullptr)
        reportedLatency.store(static_cast<uint32_t>(pl_instance_latency(instance)),
                              std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------

void PitchLabDpfPlugin::sinkWriteMidi(void* ctx, const MidiEvent& ev)
{
    static_cast<PitchLabDpfPlugin*>(ctx)->writeMidiEvent(ev);
}

void PitchLabDpfPlugin::processCore(const float* const* inputs, float* const* outputs,
                                    uint32_t frames, const MidiEvent* midiEvents,
                                    uint32_t midiEventCount, MidiOutSink sink, void* sinkCtx)
{
    if (instance == nullptr || frames == 0)
        return;

    if (outputs == nullptr || outputs[0] == nullptr)
        return;  // nothing to write into

    /* UI preview keyboard: drain lock-free Note-On/Off events once per host
     * block and inject them at sample offset 0. No allocation, no lock. */
    DpfTelemetryBridge::PreviewEvent preview[16];
    const uint32_t previewCount = bridge.popPreviewNotes(preview, 16u);

    /* One block snapshot per host block (allocation-free). */
    PL_ParamBlock pb {};
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        pb.value[i] = paramCache[i].load(std::memory_order_relaxed);
    pb.generation = blockGen.fetch_add(1u, std::memory_order_relaxed) + 1u;
    pl_instance_begin_block(instance, &pb);

    const float* inCh[2];
    float* outCh[2];
    for (int c = 0; c < 2; ++c)
    {
        inCh[c]  = (inputs != nullptr) ? inputs[c] : nullptr;  // may be null
        outCh[c] = (outputs[c] != nullptr) ? outputs[c] : nullptr;
    }

    uint32_t pos = 0;
    uint32_t evIdx = 0;

    while (pos < frames)
    {
        const uint32_t n = std::min<uint32_t>(maxBlock, frames - pos);
        const bool last = (pos + n >= frames);

        PL_MidiInEvent inEv[PL_INSTANCE_MAX_IN_EVENTS];
        int nIn = 0;
        if (pos == 0)
        {
            for (uint32_t pi = 0; pi < previewCount
                                  && nIn < PL_INSTANCE_MAX_IN_EVENTS; ++pi)
            {
                PL_MidiInEvent ev {};
                ev.sampleOffset = 0;
                ev.channel      = 1;
                ev.type         = preview[pi].on ? PL_MIDIIN_NOTE_ON
                                                 : PL_MIDIIN_NOTE_OFF;
                ev.note         = preview[pi].note;
                ev.velocity     = preview[pi].on ? 100 : 0;
                ev.value        = 0;
                inEv[nIn++] = ev;
            }
        }
        while (evIdx < midiEventCount && nIn < PL_INSTANCE_MAX_IN_EVENTS)
        {
            const MidiEvent& me = midiEvents[evIdx];
            if (me.frame >= pos + n && !last)
                break;

            int offset = static_cast<int>(me.frame) - static_cast<int>(pos);
            if (offset < 0) offset = 0;
            if (offset >= static_cast<int>(n)) offset = static_cast<int>(n) - 1;

            PL_MidiInEvent ev;
            if (translateMidiIn(me, ev, offset))
                inEv[nIn++] = ev;
            ++evIdx;
        }

        /* Missing input channels use the preallocated silent buffer without
         * an offset (it only needs to cover one sub-slice). */
        const float* inSlice[2] = {
            (inCh[0] != nullptr) ? inCh[0] + pos : silentBuffer.data(),
            (inCh[1] != nullptr) ? inCh[1] + pos : silentBuffer.data()
        };
        float* outSlice[2] = {
            (outCh[0] != nullptr) ? outCh[0] + pos : nullptr,
            (outCh[1] != nullptr) ? outCh[1] + pos : nullptr
        };

        PL_MidiOutEvent outEv[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOut = 0;
        pl_instance_process(instance, inSlice, outSlice, 2, 2, static_cast<int>(n),
                            inEv, nIn, outEv, PL_INSTANCE_MAX_OUT_EVENTS, &nOut);

        for (int k = 0; k < nOut; ++k)
        {
            int off = outEv[k].sampleOffset;
            if (off < 0) off = 0;
            if (off >= static_cast<int>(n)) off = static_cast<int>(n) - 1;

            MidiEvent me;
            buildMidiOut(outEv[k].event, me, pos + static_cast<uint32_t>(off));
            if (me.size > 0 && sink != nullptr)
                sink(sinkCtx, me);
        }

        pos += n;
    }

    if (bridge.isUiVisible())
    {
        float peakIn = 0.0f;
        float peakOut = 0.0f;
        if (inputs != nullptr && inputs[0] != nullptr)
            for (uint32_t i = 0; i < frames; ++i)
                peakIn = std::max(peakIn, std::fabs(inputs[0][i]));
        if (outputs[0] != nullptr)
            for (uint32_t i = 0; i < frames; ++i)
                peakOut = std::max(peakOut, std::fabs(outputs[0][i]));
        bridge.publishLevels(peakIn, peakOut);
        bridge.pushAnalysis((inputs != nullptr) ? inputs[0] : nullptr,
                            outputs[0], frames);
    }
}

void PitchLabDpfPlugin::run(const float** inputs, float** outputs, uint32_t frames,
                            const MidiEvent* midiEvents, uint32_t midiEventCount)
{
    /* Paket I.4b: realtime-safe DSP load measurement, only while the editor is
     * visible (zero overhead when closed). steady_clock uses the Linux vDSO
     * (CLOCK_MONOTONIC), so this is allocation- and lock-free. */
    const bool measure = bridge.isUiVisible() && frames > 0u;
    const auto t0 = measure ? std::chrono::steady_clock::now()
                            : std::chrono::steady_clock::time_point{};

    processCore(inputs, outputs, frames, midiEvents, midiEventCount,
                &PitchLabDpfPlugin::sinkWriteMidi, this);

    if (measure)
    {
        const auto t1 = std::chrono::steady_clock::now();
        const double elapsedSec =
            std::chrono::duration<double>(t1 - t0).count();
        const double sr = std::max(8000.0, getSampleRate());
        const double budgetSec = static_cast<double>(frames) / sr;
        const float instPct = (budgetSec > 0.0)
            ? static_cast<float>(
                  std::min(200.0, 100.0 * elapsedSec / budgetSec))
            : 0.0f;
        /* WP-85: instant peak attack, calm 450 ms release. A single block
         * that exceeds the deadline (the one that actually causes a JACK /
         * PipeWire Xrun) is visible immediately, while the release keeps the
         * readout steady and flicker-free. */
        if (instPct >= dspLoadSmoothed_)
        {
            dspLoadSmoothed_ = instPct;
        }
        else
        {
            const float alpha = static_cast<float>(
                1.0 - std::exp(-budgetSec / 0.45));
            dspLoadSmoothed_ += (instPct - dspLoadSmoothed_) * alpha;
        }
        bridge.publishDspLoad(dspLoadSmoothed_);
    }

    /* DPF documents setLatency() for the constructor, activate() and run();
     * run() is therefore the single reporting point. */
    if (instance != nullptr)
    {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        if (lat != reportedLatency.load(std::memory_order_relaxed))
        {
            reportedLatency.store(lat, std::memory_order_relaxed);
            setLatency(lat);
        }
    }
}

// ---------------------------------------------------------------------------
// Deterministic test hooks
// ---------------------------------------------------------------------------

#ifdef PL_DPF_TEST_HOOKS

namespace {
struct TestSinkCtx
{
    MidiEvent* out;
    uint32_t   max;
    uint32_t   count;
};

void testSink(void* ctx, const MidiEvent& ev)
{
    TestSinkCtx* const c = static_cast<TestSinkCtx*>(ctx);
    if (c->count < c->max)
        c->out[c->count++] = ev;
}
} // namespace

void PitchLabDpfPlugin::testPrepare(double sr, uint32_t block)
{
    std::lock_guard<std::mutex> lock(controlMutex);
    prepareCore(sr, block);
}

void PitchLabDpfPlugin::testService()
{
    serviceOnceLocked();
}

void PitchLabDpfPlugin::testRun(const float* const* inputs, float* const* outputs,
                                uint32_t frames, const MidiEvent* midiEvents,
                                uint32_t midiEventCount, MidiEvent* midiOut,
                                uint32_t maxMidiOut, uint32_t* midiOutCount)
{
    TestSinkCtx ctx { midiOut, maxMidiOut, 0u };
    processCore(inputs, outputs, frames, midiEvents, midiEventCount, &testSink, &ctx);
    if (midiOutCount != nullptr)
        *midiOutCount = ctx.count;

    if (instance != nullptr)
    {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        if (lat != reportedLatency.load(std::memory_order_relaxed))
        {
            reportedLatency.store(lat, std::memory_order_relaxed);
            setLatency(lat);
        }
    }
}

#endif // PL_DPF_TEST_HOOKS

// ---------------------------------------------------------------------------
// DPF entry point
// ---------------------------------------------------------------------------

Plugin* createPlugin()
{
    return new PitchLabDpfPlugin();
}

END_NAMESPACE_DISTRHO
