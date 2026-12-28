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

namespace pldpf {
namespace {
std::mutex g_clapBridgeMutex;
bool g_clapBridgeCapturing = false;
DISTRHO_NAMESPACE::PitchLabDpfPlugin* g_clapBridgeCaptured = nullptr;
} // namespace

void clapBridgeBeginCreate() noexcept
{
    std::lock_guard<std::mutex> lock(g_clapBridgeMutex);
    g_clapBridgeCapturing = true;
    g_clapBridgeCaptured = nullptr;
}

DISTRHO_NAMESPACE::PitchLabDpfPlugin* clapBridgeEndCreate() noexcept
{
    std::lock_guard<std::mutex> lock(g_clapBridgeMutex);
    g_clapBridgeCapturing = false;
    DISTRHO_NAMESPACE::PitchLabDpfPlugin* const plugin = g_clapBridgeCaptured;
    g_clapBridgeCaptured = nullptr;
    return plugin;
}

void clapBridgeRecordCreate(DISTRHO_NAMESPACE::PitchLabDpfPlugin* plugin) noexcept
{
    std::lock_guard<std::mutex> lock(g_clapBridgeMutex);
    if (g_clapBridgeCapturing) g_clapBridgeCaptured = plugin;
}
} // namespace pldpf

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
    out.noteId = 0;
    out.exprValue = 0.0f;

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
    case PL_MIDI_CC:
        me.data[0] = static_cast<uint8_t>(0xB0 | (ch - 1));
        me.data[1] = static_cast<uint8_t>(e.note & 0x7F);
        me.data[2] = static_cast<uint8_t>(e.velocity & 0x7F);
        break;
    case PL_MIDI_CHANNEL_PRESSURE:
        me.size = 2;
        me.data[0] = static_cast<uint8_t>(0xD0 | (ch - 1));
        me.data[1] = static_cast<uint8_t>(e.velocity & 0x7F);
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
    : Plugin(PL_PARAM_COUNT, 0, 9) // PL_PARAM_COUNT parameters, 0 programs, 9 states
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
    /* Zuerst die Telemetrie-Bruecke vom Kern loesen: jeder UI-/Service-Thread
     * sieht danach nur noch nullptr und kann den Speicher nicht mehr
     * dereferenzieren, bevor er freigegeben wird. */
    bridge.bind(nullptr);
    stopServiceThread();
    {
        std::lock_guard<std::mutex> lock(controlMutex);
        releaseCore();
    }
    if (instance != nullptr)
        pl_instance_destroy(&instance);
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

void PitchLabDpfPlugin::setClapNativePolyExpr(bool enable) noexcept
{
    clapNativePolyExpr_.store(enable, std::memory_order_release);
    if (instance != nullptr) pl_instance_set_midi_out_poly_expr_16(instance, enable ? 1 : 0);
}

bool PitchLabDpfPlugin::clapNativePolyExpr() const noexcept
{
    return clapNativePolyExpr_.load(std::memory_order_acquire);
}

void PitchLabDpfPlugin::setClapBlockInEvents(const PL_MidiInEvent* evs, uint32_t count,
                                             uint32_t dropped) noexcept
{
    clapInEvents_ = evs;
    clapInCount_ = count;
    clapInDropped_ = dropped;
}

void PitchLabDpfPlugin::clearClapBlockInEvents() noexcept
{
    clapInEvents_ = nullptr;
    clapInCount_ = 0u;
    clapInDropped_ = 0u;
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
        /* WP-120: clean mono main input + separate sidechain aux bus. */
        if (index == 0)
        {
            port.groupId = kPortGroupMono;
            port.name = "input_1";
            port.symbol = "input_1";
        }
        else
        {
            port.hints |= kAudioPortIsSidechain;
            port.groupId = kPortGroupNone;
            port.name = "Sidechain";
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
        state.defaultValue = "2";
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
        return String("2");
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
    /* Audit E / P1.8a: old session states ("1") load cleanly; the current
     * format is "2". Unknown future versions are clamped/ignored. */
    else if (std::strcmp(key, "schemaVersion") == 0)
    {
        const int v = (value != nullptr) ? parsed : 2;
        loadedSchemaVersion_.store(clampInt(v, 1, 2),
                                   std::memory_order_relaxed);
    }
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

    /* NaN/Inf nie in den Kern lassen: auf den Deskriptor-Default fallen. */
    float v = std::isfinite(value) ? value : static_cast<float>(d->def);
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
        sr = sampleRate.load(std::memory_order_relaxed);
    if (!(sr > 0.0))
        sr = 48000.0;
    uint32_t block = getBufferSize();
    if (block < 32u)
    {
        block = maxBlock.load(std::memory_order_relaxed);
        if (block < 32u)
            block = 1024u;
    }

    {
        std::lock_guard<std::mutex> lock(controlMutex);
        active_.store(true, std::memory_order_release);
        dspLoadReset_.store(true, std::memory_order_relaxed);
        offlineReset_.store(true, std::memory_order_relaxed);
        bridge.publishOfflineBounce(false, 0);
        prepareCore(sr, block);
    }
    startServiceThread();
}

void PitchLabDpfPlugin::deactivate()
{
    active_.store(false, std::memory_order_release);
    stopServiceThread();
    std::lock_guard<std::mutex> lock(controlMutex);
    offlineReset_.store(true, std::memory_order_relaxed);
    bridge.publishOfflineBounce(false, 0);
    releaseCore();
}

void PitchLabDpfPlugin::sampleRateChanged(double newSampleRate)
{
    if (!(newSampleRate > 0.0))
        return;
    std::lock_guard<std::mutex> lock(controlMutex);
    sampleRate.store(newSampleRate, std::memory_order_relaxed);
    dspLoadReset_.store(true, std::memory_order_relaxed);
    offlineReset_.store(true, std::memory_order_relaxed);
    if (active_.load(std::memory_order_acquire)
        && (!prepared.load(std::memory_order_relaxed)
            || newSampleRate != preparedSampleRate_))
        prepareCore(newSampleRate, maxBlock.load(std::memory_order_relaxed));
}

void PitchLabDpfPlugin::bufferSizeChanged(uint32_t newBufferSize)
{
    const uint32_t block = (newBufferSize < 32u) ? 1024u : newBufferSize;
    std::lock_guard<std::mutex> lock(controlMutex);
    maxBlock.store(block, std::memory_order_relaxed);
    if (active_.load(std::memory_order_acquire)
        && (!prepared.load(std::memory_order_relaxed)
            || block != preparedMaxBlock_))
        prepareCore(sampleRate.load(std::memory_order_relaxed), block);
}

void PitchLabDpfPlugin::prepareCore(double sr, uint32_t block)
{
    if (instance == nullptr)
        return;

    const double rate = (sr > 0.0) ? sr : 48000.0;
    const uint32_t blocks = (block < 32u) ? 1024u : block;
    sampleRate.store(rate, std::memory_order_relaxed);
    maxBlock.store(blocks, std::memory_order_relaxed);
    offlineReset_.store(true, std::memory_order_relaxed);
    preparedSampleRate_ = rate;
    preparedMaxBlock_ = blocks;
    prepareCount_.fetch_add(1u, std::memory_order_relaxed);

    if (prepared.load(std::memory_order_relaxed))
    {
        pl_instance_release(instance);
        prepared.store(false, std::memory_order_relaxed);
    }

    const uint32_t cap = std::max<uint32_t>(blocks, 1024u);
    if (silentBuffer.size() < cap)
        silentBuffer.assign(cap, 0.0f);

    PL_ParamBlock pb {};
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
        pb.value[i] = paramCache[i].load(std::memory_order_relaxed);
    pb.generation = paramGen.load(std::memory_order_relaxed);

    pl_instance_prepare(instance, rate, static_cast<int>(blocks), 2, 2, &pb);
    pl_instance_set_phase_lock(instance, phaseLockMode.load(std::memory_order_relaxed));
    prepared.store(true, std::memory_order_release);

    const uint32_t lat =
        static_cast<uint32_t>(pl_instance_latency(instance));
    uiLatency_.store(lat, std::memory_order_relaxed);
    reportedLatency.store(lat, std::memory_order_relaxed);
    setLatency(lat);
}

void PitchLabDpfPlugin::releaseCore()
{
    if (instance != nullptr && prepared.load(std::memory_order_relaxed))
    {
        pl_instance_release(instance);
        prepared.store(false, std::memory_order_relaxed);
    }
    uiLatency_.store(0u, std::memory_order_relaxed);
    reportedLatency.store(0u, std::memory_order_relaxed);
    bridge.publishOfflineBounce(false, 0);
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
    if (instance != nullptr && prepared.load(std::memory_order_acquire))
        pl_instance_service(instance);
    /* Keep the UI readout current even when no audio block is running.
     * reportedLatency is reserved for the host-visible setLatency() value
     * and is only advanced from prepareCore()/run() at a legal DPF point. */
    if (instance != nullptr)
        uiLatency_.store(static_cast<uint32_t>(pl_instance_latency(instance)),
                         std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Audio
// ---------------------------------------------------------------------------

void PitchLabDpfPlugin::sinkWriteMidi(void* ctx, const MidiEvent& ev)
{
    static_cast<PitchLabDpfPlugin*>(ctx)->writeMidiEvent(ev);
}

PL_RT_NONBLOCKING void PitchLabDpfPlugin::processCore(const float* const* inputs,
                                                      float* const* outputs, uint32_t frames,
                                                      const MidiEvent* midiEvents,
                                                      uint32_t midiEventCount, MidiOutSink sink,
                                                      void* sinkCtx, bool offlineBounce)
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

    /* WP-120: pause heavy visualization work during an offline bounce. The
     * DSP path, MIDI I/O and latency reporting below never branch on this. */
    const bool recordViz = bridge.isUiVisible() && !offlineBounce;
    float peakIn = 0.0f;
    float peakOutL = 0.0f;
    float peakOutR = 0.0f;

    const uint32_t blockSize = maxBlock.load(std::memory_order_relaxed);
    uint32_t pos = 0;
    uint32_t evIdx = 0;

    while (pos < frames)
    {
        const uint32_t n = std::min<uint32_t>(blockSize, frames - pos);
        const bool last = (pos + n >= frames);

        /* Audit D2: collect all events of this slice into the preallocated
         * 1024-slot staging buffer and pass them unchanged to the core. The
         * core then performs its own priority selection, PL_EVENT_MIDI_IN
         * accounting and overflow panic. WP-87b: when native CLAP input was
         * supplied by the bridge, slice that buffer instead of midiEvents. */
        const bool usingClap = (clapInEvents_ != nullptr);
        const int stagingCap = static_cast<int>(midiInStaging_.size());
        int nIn = 0;
        int stagingDropped = 0;

        uint32_t sliceEnd = evIdx;
        if (!usingClap) {
            while (sliceEnd < midiEventCount) {
                const MidiEvent& me = midiEvents[sliceEnd];
                if (me.frame >= pos + n && !last) break;
                ++sliceEnd;
            }
        }

        auto pushStaged = [&](const PL_MidiInEvent& ev) {
            if (nIn < stagingCap)
                midiInStaging_[static_cast<size_t>(nIn++)] = ev;
            else
                ++stagingDropped;
        };
        auto translateAt = [&](uint32_t idx, PL_MidiInEvent& ev) -> bool {
            const MidiEvent& me = midiEvents[idx];
            int offset = static_cast<int>(me.frame) - static_cast<int>(pos);
            if (offset < 0) offset = 0;
            if (offset >= static_cast<int>(n))
                offset = static_cast<int>(n) - 1;
            return translateMidiIn(me, ev, offset);
        };
        auto isPriority = [](int type) -> bool {
            return type == PL_MIDIIN_NOTE_ON || type == PL_MIDIIN_NOTE_OFF ||
                   type == PL_MIDIIN_ALL_NOTES_OFF || type == PL_MIDIIN_SUSTAIN ||
                   type == PL_MIDIIN_NOTE_CHOKE || type == PL_MIDIIN_CC;
        };
        auto pushPreview = [&]() {
            if (pos != 0) return;
            for (uint32_t pi = 0; pi < previewCount; ++pi)
            {
                PL_MidiInEvent ev {};
                ev.sampleOffset = 0;
                ev.channel      = 1;
                ev.type         = preview[pi].on ? PL_MIDIIN_NOTE_ON
                                                 : PL_MIDIIN_NOTE_OFF;
                ev.note         = preview[pi].note;
                ev.velocity     = preview[pi].on ? 100 : 0;
                ev.value        = 0;
                pushStaged(ev);
            }
        };

        if (usingClap) {
            if (pos == 0 && clapInDropped_ > 0u)
                pl_instance_note_midi_in_dropped(instance,
                                                 static_cast<unsigned long long>(clapInDropped_));
            int sliceClapCount = 0;
            for (uint32_t ci = 0u; ci < clapInCount_; ++ci) {
                int so = clapInEvents_[ci].sampleOffset;
                if (so < 0) so = 0;
                if (so >= static_cast<int>(frames)) so = static_cast<int>(frames) - 1;
                if (so >= static_cast<int>(pos) && (so < static_cast<int>(pos + n) || last))
                    ++sliceClapCount;
            }
            auto countClapExpr = [&]() -> int {
                int nExpr = 0;
                for (uint32_t ci = 0u; ci < clapInCount_; ++ci) {
                    const PL_MidiInEvent& ce = clapInEvents_[ci];
                    int so = ce.sampleOffset;
                    if (so < 0) so = 0;
                    if (so >= static_cast<int>(frames)) so = static_cast<int>(frames) - 1;
                    if (so < static_cast<int>(pos) || (so >= static_cast<int>(pos + n) && !last))
                        continue;
                    if (!isPriority(ce.type)) ++nExpr;
                }
                return nExpr;
            };
            auto pushClap = [&](int mode, int skipExpr) {
                int exprSeen = 0;
                for (uint32_t ci = 0u; ci < clapInCount_; ++ci) {
                    const PL_MidiInEvent& ce = clapInEvents_[ci];
                    int so = ce.sampleOffset;
                    int offset;
                    if (so < 0) so = 0;
                    if (so >= static_cast<int>(frames)) so = static_cast<int>(frames) - 1;
                    if (so < static_cast<int>(pos) || (so >= static_cast<int>(pos + n) && !last))
                        continue;
                    offset = so - static_cast<int>(pos);
                    if (offset < 0) offset = 0;
                    if (offset >= static_cast<int>(n)) offset = static_cast<int>(n) - 1;
                    if (mode == 1 && !isPriority(ce.type)) continue;
                    if (mode == 2 && isPriority(ce.type)) continue;
                    if (mode == 2 && exprSeen++ < skipExpr) continue;
                    PL_MidiInEvent ev = ce;
                    ev.sampleOffset = offset;
                    pushStaged(ev);
                }
            };
            pushPreview();
            if (previewCount + static_cast<uint32_t>(sliceClapCount) <=
                static_cast<uint32_t>(stagingCap))
            {
                pushClap(0, 0);
            }
            else {
                /* WP-87b polish: keep the latest expressions and stable-sort
                 * by sampleOffset before handing the slice to the core. */
                pushClap(1, 0);
                {
                    const int nExpr = countClapExpr();
                    const int rem = stagingCap - nIn;
                    const int skipExpr = (nExpr > rem) ? (nExpr - rem) : 0;
                    pushClap(2, skipExpr);
                }
                for (int si = 1; si < nIn; ++si) {
                    const PL_MidiInEvent key = midiInStaging_[static_cast<size_t>(si)];
                    int sj = si - 1;
                    while (sj >= 0 &&
                           midiInStaging_[static_cast<size_t>(sj)].sampleOffset > key.sampleOffset)
                    {
                        midiInStaging_[static_cast<size_t>(sj + 1)] =
                            midiInStaging_[static_cast<size_t>(sj)];
                        --sj;
                    }
                    midiInStaging_[static_cast<size_t>(sj + 1)] = key;
                }
            }
        }
        else
        {
            pushPreview();

            if (previewCount + (sliceEnd - evIdx) <= static_cast<uint32_t>(stagingCap)) {
                for (uint32_t ei = evIdx; ei < sliceEnd; ++ei) {
                    PL_MidiInEvent ev;
                    if (translateAt(ei, ev)) pushStaged(ev);
                }
            }
            else {
                /* WP-87b polish: keep the latest expressions and stable-sort
                 * by sampleOffset before handing the slice to the core. */
                for (uint32_t ei = evIdx; ei < sliceEnd; ++ei) {
                    PL_MidiInEvent ev;
                    if (translateAt(ei, ev) && isPriority(ev.type)) pushStaged(ev);
                }
                int nExpr = 0;
                for (uint32_t ei = evIdx; ei < sliceEnd; ++ei) {
                    PL_MidiInEvent ev;
                    if (translateAt(ei, ev) && !isPriority(ev.type)) ++nExpr;
                }
                {
                    const int rem = stagingCap - nIn;
                    const int skipExpr = (nExpr > rem) ? (nExpr - rem) : 0;
                    int exprSeen = 0;
                    for (uint32_t ei = evIdx; ei < sliceEnd; ++ei) {
                        PL_MidiInEvent ev;
                        if (!translateAt(ei, ev) || isPriority(ev.type)) continue;
                        if (exprSeen++ < skipExpr) continue;
                        pushStaged(ev);
                    }
                }
                for (int si = 1; si < nIn; ++si) {
                    const PL_MidiInEvent key = midiInStaging_[static_cast<size_t>(si)];
                    int sj = si - 1;
                    while (sj >= 0 &&
                           midiInStaging_[static_cast<size_t>(sj)].sampleOffset > key.sampleOffset)
                    {
                        midiInStaging_[static_cast<size_t>(sj + 1)] =
                            midiInStaging_[static_cast<size_t>(sj)];
                        --sj;
                    }
                    midiInStaging_[static_cast<size_t>(sj + 1)] = key;
                }
            }
            evIdx = sliceEnd;
        }

        if (stagingDropped > 0)
            pl_instance_note_midi_in_dropped(
                instance, static_cast<unsigned long long>(stagingDropped));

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

        /* Meter and analyzer input must be captured BEFORE processing: a
         * host may pass in-place buffers (inputs[0] == outputs[0]). The
         * input ring write happens per sub-slice, so the following process()
         * only overwrites exactly the slice that was just captured. */
        if (recordViz) {
            const float* const monIn = inSlice[0];
            if (monIn != nullptr)
                for (uint32_t i = 0; i < n; ++i)
                    peakIn = std::max(peakIn, std::fabs(monIn[i]));
            bridge.pushAnalysisIn(monIn, n);
        }

        PL_MidiOutEvent outEv[PL_INSTANCE_MAX_OUT_EVENTS];
        int nOut = 0;
        pl_instance_process(instance, inSlice, outSlice, 2, 2, static_cast<int>(n),
                            midiInStaging_.data(), nIn, outEv,
                            PL_INSTANCE_MAX_OUT_EVENTS, &nOut);

        if (recordViz) {
            const float* const outL = outSlice[0];
            const float* const outR = (outSlice[1] != nullptr)
                ? outSlice[1] : outSlice[0];
            if (outL != nullptr)
                for (uint32_t i = 0; i < n; ++i)
                    peakOutL = std::max(peakOutL, std::fabs(outL[i]));
            if (outR != nullptr)
                for (uint32_t i = 0; i < n; ++i)
                    peakOutR = std::max(peakOutR, std::fabs(outR[i]));
            bridge.pushAnalysisOut(outL, n);
        }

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

    if (clapInEvents_ != nullptr) clearClapBlockInEvents();

    if (recordViz) bridge.publishLevels(peakIn, peakOutL, peakOutR);
}

void PitchLabDpfPlugin::run(const float** inputs, float** outputs, uint32_t frames,
                            const MidiEvent* midiEvents, uint32_t midiEventCount)
{
    /* WP-120: one monotonic timestamp per block (vDSO on Linux, allocation-
     * and lock-free) drives both the offline-bounce detector and the DSP load
     * measurement. */
    const int64_t t0Ns = (frames > 0u) ? DpfTelemetryBridge::steadyNowNs() : 0;

    if (offlineReset_.exchange(false, std::memory_order_acq_rel)) offlineDetector_.reset();
    if (dspLoadReset_.exchange(false, std::memory_order_acq_rel))
        dspLoadSmoothed_ = 0.0f;

    bool offlineNow = false;
    if (frames > 0u) {
        const double sr = std::max(8000.0, sampleRate.load(std::memory_order_relaxed));
        offlineNow = offlineDetector_.onBlock(frames, sr, t0Ns);
        bridge.publishOfflineBounce(offlineNow, t0Ns);
    }

    const bool measure = bridge.isUiVisible() && frames > 0u && !offlineNow;

    processCore(inputs, outputs, frames, midiEvents, midiEventCount,
                &PitchLabDpfPlugin::sinkWriteMidi, this, offlineNow);

    if (measure)
    {
        const double elapsedSec =
            static_cast<double>(DpfTelemetryBridge::steadyNowNs() - t0Ns) * 1.0e-9;
        const double sr = std::max(
            8000.0, sampleRate.load(std::memory_order_relaxed));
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
     * prepareCore() reports the initial value, run() follows runtime swaps. */
    if (instance != nullptr)
    {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        uiLatency_.store(lat, std::memory_order_relaxed);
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
    processCore(inputs, outputs, frames, midiEvents, midiEventCount, &testSink, &ctx, false);
    if (midiOutCount != nullptr)
        *midiOutCount = ctx.count;

    if (instance != nullptr)
    {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        uiLatency_.store(lat, std::memory_order_relaxed);
        if (lat != reportedLatency.load(std::memory_order_relaxed))
        {
            reportedLatency.store(lat, std::memory_order_relaxed);
            setLatency(lat);
        }
    }
}

void PitchLabDpfPlugin::testRunAt(const float* const* inputs, float* const* outputs,
                                  uint32_t frames, const MidiEvent* midiEvents,
                                  uint32_t midiEventCount, MidiEvent* midiOut, uint32_t maxMidiOut,
                                  uint32_t* midiOutCount, int64_t nowNs)
{
    TestSinkCtx ctx{midiOut, maxMidiOut, 0u};

    bool offlineNow = false;
    if (frames > 0u) {
        const double sr = std::max(8000.0, sampleRate.load(std::memory_order_relaxed));
        offlineNow = offlineDetector_.onBlock(frames, sr, nowNs);
        bridge.publishOfflineBounce(offlineNow, nowNs);
    }

    processCore(inputs, outputs, frames, midiEvents, midiEventCount, &testSink, &ctx, offlineNow);
    if (midiOutCount != nullptr) *midiOutCount = ctx.count;

    if (instance != nullptr) {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        uiLatency_.store(lat, std::memory_order_relaxed);
        if (lat != reportedLatency.load(std::memory_order_relaxed)) {
            reportedLatency.store(lat, std::memory_order_relaxed);
            setLatency(lat);
        }
    }
}

void PitchLabDpfPlugin::testRunClapIn(const float* const* inputs, float* const* outputs,
                                      uint32_t frames, const PL_MidiInEvent* clapIn,
                                      uint32_t clapInCount, MidiEvent* midiOut, uint32_t maxMidiOut,
                                      uint32_t* midiOutCount)
{
    TestSinkCtx ctx{midiOut, maxMidiOut, 0u};
    setClapBlockInEvents(clapIn, clapInCount, 0u);
    processCore(inputs, outputs, frames, nullptr, 0u, &testSink, &ctx, false);
    if (midiOutCount != nullptr) *midiOutCount = ctx.count;

    if (instance != nullptr) {
        const uint32_t lat = static_cast<uint32_t>(pl_instance_latency(instance));
        uiLatency_.store(lat, std::memory_order_relaxed);
        if (lat != reportedLatency.load(std::memory_order_relaxed)) {
            reportedLatency.store(lat, std::memory_order_relaxed);
            setLatency(lat);
        }
    }
}

void PitchLabDpfPlugin::testResetOfflineDetector()
{
    offlineDetector_.reset();
    bridge.publishOfflineBounce(false, 0);
}

void PitchLabDpfPlugin::testBuildMidiOut(const PL_MidiEvent& e, MidiEvent& me)
{
    buildMidiOut(e, me, 0u);
}

#endif // PL_DPF_TEST_HOOKS

// ---------------------------------------------------------------------------
// DPF entry point
// ---------------------------------------------------------------------------

Plugin* createPlugin()
{
    PitchLabDpfPlugin* const plugin = new PitchLabDpfPlugin();
    pldpf::clapBridgeRecordCreate(plugin);
    return plugin;
}

END_NAMESPACE_DISTRHO
