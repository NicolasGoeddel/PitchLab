/*
 * PitchLab - WP-87a zero-submodule-edit CLAP Note Expression entry bridge.
 *
 * Includes DPF's unmodified CLAP implementation with its exported `clap_entry`
 * symbol renamed, then exposes our own clap_entry proxy that:
 *   - advertises CLAP_NOTE_DIALECT_CLAP on the OUTPUT note port (input stays
 *     MIDI | MIDI_MPE until WP-87b),
 *   - when the host supports CLAP_NOTE_DIALECT_CLAP, enables the core's
 *     16-voice poly-expression mode and translates outgoing DPF MIDI events
 *     into native CLAP_EVENT_NOTE_* / CLAP_EVENT_NOTE_EXPRESSION events.
 *
 * `ClapBridgeBox::pub` is the first member (offset 0) and `pub.plugin_data`
 * equals the inner plugin's `plugin_data` (PluginCLAP*), so every DPF
 * extension (params/state/gui/audio-ports/latency/timer-support) works
 * untouched when the host passes `&box->pub` back to it.
 */

#include "DpfClapNoteExprTranslator.hpp"
#include "PitchLabDpfPlugin.hpp"
#include "pl_params.h"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>

/* Rename DPF's exported entry symbol so this TU can provide `clap_entry`. */
#define clap_entry pl_dpf_inner_clap_entry
#include "DistrhoPluginMain.cpp"
#undef clap_entry

namespace pldpf {
namespace {

struct ClapBridgeBox
{
    clap_plugin_t pub; /* MUST be first: standard-layout, offset 0 */
    const clap_plugin_t* inner;
    const clap_host_t* host;
    const clap_plugin_note_ports_t* innerNotePorts;
    bool hostSupportsClapExpr;
    DISTRHO_NAMESPACE::PitchLabDpfPlugin* plPlugin;
    ClapNoteExprTranslator translator;

    ClapBridgeBox() noexcept
        : pub{}, inner(nullptr), host(nullptr), innerNotePorts(nullptr),
          hostSupportsClapExpr(false), plPlugin(nullptr)
    {
    }
};

static_assert(offsetof(ClapBridgeBox, pub) == 0, "ClapBridgeBox::pub must be first");

ClapBridgeBox* boxFromPlugin(const clap_plugin_t* const plugin) noexcept
{
    return reinterpret_cast<ClapBridgeBox*>(const_cast<clap_plugin_t*>(plugin));
}

const ClapBridgeBox* constBoxFromPlugin(const clap_plugin_t* const plugin) noexcept
{
    return reinterpret_cast<const ClapBridgeBox*>(plugin);
}

const clap_plugin_factory_t* innerFactory() noexcept
{
    if (pl_dpf_inner_clap_entry.get_factory == nullptr) return nullptr;
    return static_cast<const clap_plugin_factory_t*>(
        pl_dpf_inner_clap_entry.get_factory(CLAP_PLUGIN_FACTORY_ID));
}

struct BridgeProxyCtx
{
    const clap_output_events_t* hostOut;
    ClapBridgeBox* box;
};

bool CLAP_ABI bridgePushToHost(void* const ctx, const clap_event_header_t* const ev)
{
    const clap_output_events_t* const hostOut = static_cast<const clap_output_events_t*>(ctx);
    if (hostOut == nullptr || hostOut->try_push == nullptr || ev == nullptr) return false;
    return hostOut->try_push(hostOut, ev);
}

bool CLAP_ABI bridgeTryPush(const clap_output_events_t* const list,
                            const clap_event_header_t* const ev)
{
    const BridgeProxyCtx* const pc =
        (list != nullptr) ? static_cast<const BridgeProxyCtx*>(list->ctx) : nullptr;
    if (pc == nullptr || pc->box == nullptr || pc->hostOut == nullptr || ev == nullptr)
        return false;

    if (ev->space_id == CLAP_CORE_EVENT_SPACE_ID && ev->type == CLAP_EVENT_MIDI &&
        ev->size >= sizeof(clap_event_midi_t) && pc->box->plPlugin != nullptr)
    {
        const clap_event_midi_t* const midi = reinterpret_cast<const clap_event_midi_t*>(ev);
        const int midiOutMode =
            static_cast<int>(pc->box->plPlugin->uiParameterValue(PL_PARAM_MIDI_OUT_MODE) + 0.5f);
        const int monoBendRange =
            static_cast<int>(pc->box->plPlugin->uiParameterValue(PL_PARAM_BEND_RANGE) + 0.5f);
        const int mpeBendRange = static_cast<int>(
            pc->box->plPlugin->uiParameterValue(PL_PARAM_MPE_OUT_BEND_RANGE) + 0.5f);
        pc->box->translator.processMidiOut(ev->time, midi->data, 3u, midiOutMode, monoBendRange,
                                           mpeBendRange, bridgePushToHost,
                                           const_cast<clap_output_events_t*>(pc->hostOut));
        return true;
    }

    return bridgePushToHost(const_cast<clap_output_events_t*>(pc->hostOut), ev);
}

/* --- note ports extension: output advertises native CLAP expressions ------ */

uint32_t CLAP_ABI bridgeNotePortsCount(const clap_plugin_t* const plugin, bool is_input)
{
    const ClapBridgeBox* const box = constBoxFromPlugin(plugin);
    if (box == nullptr || box->innerNotePorts == nullptr || box->innerNotePorts->count == nullptr)
        return 0u;
    return box->innerNotePorts->count(box->inner, is_input);
}

bool CLAP_ABI bridgeNotePortsGet(const clap_plugin_t* const plugin, uint32_t index, bool is_input,
                                 clap_note_port_info_t* const info)
{
    const ClapBridgeBox* const box = constBoxFromPlugin(plugin);
    if (box == nullptr || box->innerNotePorts == nullptr || box->innerNotePorts->get == nullptr ||
        info == nullptr)
        return false;
    if (!box->innerNotePorts->get(box->inner, index, is_input, info)) return false;
    /* WP-87b: advertise native CLAP expressions on BOTH input and output. */
    info->supported_dialects =
        CLAP_NOTE_DIALECT_CLAP | CLAP_NOTE_DIALECT_MIDI | CLAP_NOTE_DIALECT_MIDI_MPE;
    info->preferred_dialect = CLAP_NOTE_DIALECT_CLAP;
    return true;
}

const clap_plugin_note_ports_t bridgeNotePorts = {bridgeNotePortsCount, bridgeNotePortsGet};

/* --- plugin method wrappers ----------------------------------------------- */

bool CLAP_ABI bridgeInit(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr || box->inner == nullptr || box->inner->init == nullptr) return false;
    return box->inner->init(box->inner);
}

void CLAP_ABI bridgeDestroy(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr) return;
    if (box->inner != nullptr && box->inner->destroy != nullptr) box->inner->destroy(box->inner);
    delete box;
}

bool CLAP_ABI bridgeActivate(const clap_plugin_t* const plugin, double sample_rate,
                             uint32_t min_frames_count, uint32_t max_frames_count)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr || box->inner == nullptr || box->inner->activate == nullptr) return false;
    return box->inner->activate(box->inner, sample_rate, min_frames_count, max_frames_count);
}

void CLAP_ABI bridgeDeactivate(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr) return;
    box->translator.reset();
    if (box->inner != nullptr && box->inner->deactivate != nullptr)
        box->inner->deactivate(box->inner);
}

bool CLAP_ABI bridgeStartProcessing(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr || box->inner == nullptr || box->inner->start_processing == nullptr)
        return false;
    return box->inner->start_processing(box->inner);
}

void CLAP_ABI bridgeStopProcessing(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box != nullptr && box->inner != nullptr && box->inner->stop_processing != nullptr)
        box->inner->stop_processing(box->inner);
}

void CLAP_ABI bridgeReset(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr) return;
    box->translator.reset();
    if (box->inner != nullptr && box->inner->reset != nullptr) box->inner->reset(box->inner);
}

struct PassInCtx
{
    const clap_input_events_t* src;
    uint32_t idx[1024];
    uint32_t count; /* number of pass-through events when !overflow */
    uint32_t total; /* total number of pass-through events */
    int overflow;
};

uint32_t CLAP_ABI bridgePassInSize(const clap_input_events_t* const list)
{
    const PassInCtx* const pc =
        (list != nullptr) ? static_cast<const PassInCtx*>(list->ctx) : nullptr;
    return (pc != nullptr) ? pc->total : 0u;
}

const clap_event_header_t* CLAP_ABI bridgePassInGet(const clap_input_events_t* const list,
                                                    uint32_t index)
{
    const PassInCtx* const pc =
        (list != nullptr) ? static_cast<const PassInCtx*>(list->ctx) : nullptr;
    if (pc == nullptr || pc->src == nullptr || pc->src->get == nullptr) return nullptr;
    if (!pc->overflow) {
        if (index >= pc->count) return nullptr;
        return pc->src->get(pc->src, pc->idx[index]);
    }
    /* Extreme fallback (>1024 non-note events): scan for the index-th
     * non-consumed event without dropping anything. */
    {
        const uint32_t n = (pc->src->size != nullptr) ? pc->src->size(pc->src) : 0u;
        uint32_t found = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            const clap_event_header_t* const ev = pc->src->get(pc->src, i);
            PL_MidiInEvent tmp;
            bool produced = false;
            if (!translateClapEventToPlMidiIn(ev, tmp, produced)) {
                if (found == index) return ev;
                ++found;
            }
        }
    }
    return nullptr;
}

inline bool isExpressionPlEventType(int type) noexcept
{
    return type == PL_MIDIIN_PITCH_BEND || type == PL_MIDIIN_MOD_WHEEL ||
           type == PL_MIDIIN_CHANNEL_PRESSURE || type == PL_MIDIIN_POLY_AFTERTOUCH ||
           type == PL_MIDIIN_NOTE_TUNING || type == PL_MIDIIN_NOTE_PRESSURE ||
           type == PL_MIDIIN_NOTE_BRIGHTNESS;
}

clap_process_status CLAP_ABI bridgeProcess(const clap_plugin_t* const plugin,
                                           const clap_process_t* const process)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box == nullptr || box->inner == nullptr || box->inner->process == nullptr ||
        process == nullptr)
        return CLAP_PROCESS_ERROR;

    const bool useOutProxy =
        box->hostSupportsClapExpr && box->plPlugin != nullptr && process->out_events != nullptr;
    const bool useInProxy = box->plPlugin != nullptr && process->in_events != nullptr;

    if (!useOutProxy && !useInProxy) return box->inner->process(box->inner, process);

    BridgeProxyCtx ctx;
    ctx.hostOut = process->out_events;
    ctx.box = box;
    clap_output_events_t proxyOut;
    proxyOut.ctx = &ctx;
    proxyOut.try_push = bridgeTryPush;

    PL_MidiInEvent clapInBuf[1024];
    int clapInCount = 0;
    int clapInDropped = 0;
    PassInCtx passCtx{};
    clap_input_events_t proxyIn;
    proxyIn.ctx = &passCtx;
    proxyIn.size = bridgePassInSize;
    proxyIn.get = bridgePassInGet;

    clap_process_t proxyProc = *process;
    if (useOutProxy) proxyProc.out_events = &proxyOut;

    if (useInProxy) {
        const clap_input_events_t* const src = process->in_events;
        const uint32_t nIn = (src != nullptr && src->size != nullptr) ? src->size(src) : 0u;
        int totalProduced = 0;
        int totalPass = 0;

        passCtx.src = src;
        passCtx.count = 0u;
        passCtx.total = 0u;
        passCtx.overflow = 0;

        /* Pass 1: count produced events and collect pass-through indices. */
        for (uint32_t i = 0u; i < nIn; ++i) {
            const clap_event_header_t* const ev =
                (src->get != nullptr) ? src->get(src, i) : nullptr;
            if (ev == nullptr) continue;
            PL_MidiInEvent plEv;
            bool produced = false;
            const bool consumed = translateClapEventToPlMidiIn(ev, plEv, produced);
            if (consumed) {
                if (produced) ++totalProduced;
            }
            else {
                if (passCtx.count < 1024u)
                    passCtx.idx[passCtx.count++] = i;
                else
                    passCtx.overflow = 1;
                ++totalPass;
            }
        }
        passCtx.total = static_cast<uint32_t>(totalPass);

        /* Pass 2: fill clapInBuf (priority for Note/Sustain/CC on overflow).
         * mode 0 = all events, 1 = non-expression (high priority), 2 = expr.
         * WP-87b polish: overflow keeps the LATEST expressions and restores
         * ascending sampleOffset order before the buffer is passed downstream. */
        auto countExpressions = [&]() {
            int n = 0;
            for (uint32_t i = 0u; i < nIn; ++i) {
                const clap_event_header_t* const ev =
                    (src->get != nullptr) ? src->get(src, i) : nullptr;
                if (ev == nullptr) continue;
                PL_MidiInEvent plEv;
                bool produced = false;
                if (!translateClapEventToPlMidiIn(ev, plEv, produced) || !produced) continue;
                if (isExpressionPlEventType(plEv.type)) ++n;
            }
            return n;
        };
        auto collectPass = [&](int mode, int skipExpr) {
            int exprSeen = 0;
            for (uint32_t i = 0u; i < nIn; ++i) {
                const clap_event_header_t* const ev =
                    (src->get != nullptr) ? src->get(src, i) : nullptr;
                if (ev == nullptr) continue;
                PL_MidiInEvent plEv;
                bool produced = false;
                if (!translateClapEventToPlMidiIn(ev, plEv, produced) || !produced) continue;
                const bool isExpr = isExpressionPlEventType(plEv.type);
                if (mode == 1 && isExpr) continue;
                if (mode == 2 && !isExpr) continue;
                if (mode == 2 && exprSeen++ < skipExpr) continue;
                if (clapInCount < 1024)
                    clapInBuf[clapInCount++] = plEv;
                else
                    ++clapInDropped;
            }
        };
        if (totalProduced <= 1024) {
            collectPass(0, 0);
        }
        else {
            collectPass(1, 0); /* non-expression priority */
            const int nExpr = countExpressions();
            const int rem = 1024 - clapInCount;
            const int skipExpr = (nExpr > rem) ? (nExpr - rem) : 0;
            collectPass(2, skipExpr); /* latest expressions */
            for (int si = 1; si < clapInCount; ++si) {
                const PL_MidiInEvent key = clapInBuf[si];
                int sj = si - 1;
                while (sj >= 0 && clapInBuf[sj].sampleOffset > key.sampleOffset) {
                    clapInBuf[sj + 1] = clapInBuf[sj];
                    --sj;
                }
                clapInBuf[sj + 1] = key;
            }
        }

        proxyProc.in_events = &proxyIn;
        box->plPlugin->setClapBlockInEvents(clapInBuf, static_cast<uint32_t>(clapInCount),
                                            static_cast<uint32_t>(clapInDropped));
    }

    const clap_process_status status = box->inner->process(box->inner, &proxyProc);
    if (useInProxy) box->plPlugin->clearClapBlockInEvents();
    return status;
}

const void* CLAP_ABI bridgeGetExtension(const clap_plugin_t* const plugin, const char* const id)
{
    const ClapBridgeBox* const box = constBoxFromPlugin(plugin);
    if (box == nullptr || id == nullptr) return nullptr;
    if (std::strcmp(id, CLAP_EXT_NOTE_PORTS) == 0) return &bridgeNotePorts;
    if (box->inner != nullptr && box->inner->get_extension != nullptr)
        return box->inner->get_extension(box->inner, id);
    return nullptr;
}

void CLAP_ABI bridgeOnMainThread(const clap_plugin_t* const plugin)
{
    ClapBridgeBox* const box = boxFromPlugin(plugin);
    if (box != nullptr && box->inner != nullptr && box->inner->on_main_thread != nullptr)
        box->inner->on_main_thread(box->inner);
}

/* --- plugin factory proxy -------------------------------------------------- */

uint32_t CLAP_ABI bridgeGetPluginCount(const clap_plugin_factory_t* const)
{
    const clap_plugin_factory_t* const inner = innerFactory();
    return (inner != nullptr && inner->get_plugin_count != nullptr) ? inner->get_plugin_count(inner)
                                                                    : 0u;
}

const clap_plugin_descriptor_t* CLAP_ABI bridgeGetPluginDescriptor(const clap_plugin_factory_t*,
                                                                   uint32_t index)
{
    const clap_plugin_factory_t* const inner = innerFactory();
    return (inner != nullptr && inner->get_plugin_descriptor != nullptr)
               ? inner->get_plugin_descriptor(inner, index)
               : nullptr;
}

const clap_plugin_t* CLAP_ABI bridgeCreatePlugin(const clap_plugin_factory_t* const,
                                                 const clap_host_t* const host,
                                                 const char* const plugin_id)
{
    const clap_plugin_factory_t* const inner = innerFactory();
    if (inner == nullptr || inner->create_plugin == nullptr) return nullptr;

    pldpf::clapBridgeBeginCreate();
    const clap_plugin_t* const innerPlugin = inner->create_plugin(inner, host, plugin_id);
    DISTRHO_NAMESPACE::PitchLabDpfPlugin* const plPlugin = pldpf::clapBridgeEndCreate();
    if (innerPlugin == nullptr) return nullptr;

    ClapBridgeBox* const box = new (std::nothrow) ClapBridgeBox();
    if (box == nullptr) {
        if (innerPlugin->destroy != nullptr) innerPlugin->destroy(innerPlugin);
        return nullptr;
    }

    box->inner = innerPlugin;
    box->host = host;
    box->plPlugin = plPlugin;
    box->innerNotePorts = static_cast<const clap_plugin_note_ports_t*>(
        (innerPlugin->get_extension != nullptr)
            ? innerPlugin->get_extension(innerPlugin, CLAP_EXT_NOTE_PORTS)
            : nullptr);

    /* Standard CLAP default: hosts normally support native CLAP note events
     * unless they explicitly advertise a dialect mask without it. */
    box->hostSupportsClapExpr = true;
    if (host != nullptr && host->get_extension != nullptr) {
        const clap_host_note_ports_t* const hostNotePorts =
            static_cast<const clap_host_note_ports_t*>(
                host->get_extension(host, CLAP_EXT_NOTE_PORTS));
        if (hostNotePorts != nullptr && hostNotePorts->supported_dialects != nullptr) {
            box->hostSupportsClapExpr =
                (hostNotePorts->supported_dialects(host) & CLAP_NOTE_DIALECT_CLAP) != 0;
        }
    }
    if (plPlugin != nullptr)
        plPlugin->setClapNativePolyExpr(box->hostSupportsClapExpr);
    else
        box->hostSupportsClapExpr = false;

    box->pub = *innerPlugin;
    box->pub.init = bridgeInit;
    box->pub.destroy = bridgeDestroy;
    box->pub.activate = bridgeActivate;
    box->pub.deactivate = bridgeDeactivate;
    box->pub.start_processing = bridgeStartProcessing;
    box->pub.stop_processing = bridgeStopProcessing;
    box->pub.reset = bridgeReset;
    box->pub.process = bridgeProcess;
    box->pub.get_extension = bridgeGetExtension;
    box->pub.on_main_thread = bridgeOnMainThread;
    return &box->pub;
}

const clap_plugin_factory_t bridgeFactory = {bridgeGetPluginCount, bridgeGetPluginDescriptor,
                                             bridgeCreatePlugin};

/* --- clap_entry proxy ------------------------------------------------------ */

bool CLAP_ABI bridgeEntryInit(const char* const plugin_path)
{
    return pl_dpf_inner_clap_entry.init != nullptr && pl_dpf_inner_clap_entry.init(plugin_path);
}

void CLAP_ABI bridgeEntryDeinit(void)
{
    if (pl_dpf_inner_clap_entry.deinit != nullptr) pl_dpf_inner_clap_entry.deinit();
}

const void* CLAP_ABI bridgeEntryGetFactory(const char* const factory_id)
{
    if (factory_id != nullptr && std::strcmp(factory_id, CLAP_PLUGIN_FACTORY_ID) == 0)
        return &bridgeFactory;
    if (pl_dpf_inner_clap_entry.get_factory != nullptr)
        return pl_dpf_inner_clap_entry.get_factory(factory_id);
    return nullptr;
}

} // namespace
} // namespace pldpf

DISTRHO_PLUGIN_EXPORT
const clap_plugin_entry_t clap_entry = {CLAP_VERSION, pldpf::bridgeEntryInit,
                                        pldpf::bridgeEntryDeinit, pldpf::bridgeEntryGetFactory};
