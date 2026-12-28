/*
 * PitchLab - DPF plugin wrapper (Package I, Step 1).
 *
 * Thin DPF::Plugin around the host-neutral C core (PL_Instance + PL_ParamDesc).
 * All parameter metadata comes from pl_params_at(0..PL_PARAM_COUNT-1); no
 * parameter values, ranges or choice strings are duplicated here.
 *
 * Threading contract (mirrors src/core/pl_instance.h):
 *   run()          : audio thread, 100% allocation-free / lock-free.
 *                    NEVER calls pl_instance_service().
 *   service thread : one dedicated thread (approx. 30 Hz) owns all
 *                    reconfiguration work (pl_instance_service) and shares
 *                    controlMutex with prepare/release - never with run().
 *   setParameterValue : any thread, lock-free (mirrors pl_instance_set_param).
 */
#ifndef PL_DPF_PLUGIN_HPP_INCLUDED
#define PL_DPF_PLUGIN_HPP_INCLUDED

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "DistrhoPlugin.hpp"

#include "DpfOfflineDetector.hpp"
#include "DpfTelemetryBridge.hpp"
#include "pl_buildinfo.h"
#include "pl_instance.h"

START_NAMESPACE_DISTRHO

class PitchLabDpfPlugin : public Plugin
{
public:
    PitchLabDpfPlugin();
    ~PitchLabDpfPlugin() override;

    /* --- UI / direct-access helpers (same process only, IN-PROCESS) ------ */
    DpfTelemetryBridge& telemetry() noexcept { return bridge; }
    const DpfTelemetryBridge& telemetry() const noexcept { return bridge; }
    float uiParameterValue(uint32_t index) const { return getParameterValue(index); }
    int uiPhaseLock() const noexcept { return phaseLockMode.load(std::memory_order_relaxed); }
    void uiSetPhaseLock(int mode) noexcept;
    /* WP-114b: unified hold-to-sample bridge and explicit clear button. */
    void uiSetFreezeHold(bool down) noexcept;
    void uiClearFreeze() noexcept;

    /* WP-81g: saved UI geometry / tab state. Read by the UI in its constructor
     * when direct access is available (standalone / in-process hosts) and kept
     * up to date by setState() from the host-provided session. */
    int uiSavedWidth() const noexcept { return uiWidth_.load(std::memory_order_relaxed); }
    int uiSavedHeight() const noexcept { return uiHeight_.load(std::memory_order_relaxed); }
    int uiSavedStageTab() const noexcept { return uiStageTab_.load(std::memory_order_relaxed); }
    int uiSavedDeckTab() const noexcept { return uiDeckTab_.load(std::memory_order_relaxed); }
    int uiSavedDeckCollapsed() const noexcept
    {
        return uiDeckCollapsed_.load(std::memory_order_relaxed);
    }
    /* WP-109: Piano-Roll vertical zoom mode (0 = Fit, 1..4 = 1..4 Oct,
     * 5 = Full); host-readable UI-only state, no DSP effect. */
    int uiSavedPitchZoom() const noexcept
    {
        return uiPitchZoom_.load(std::memory_order_relaxed);
    }
    uint32_t uiReportedLatency() const noexcept { return uiLatency_.load(std::memory_order_relaxed); }
    int uiCoreLatency() const noexcept { return (instance != nullptr) ? pl_instance_latency(instance) : 0; }
    double uiSampleRate() const noexcept { return sampleRate.load(std::memory_order_relaxed); }

    /* WP-94: active preset name for the UI (host-readable DPF state index 7).
     * The mutex is only ever touched by getState/setState and this helper,
     * never by run(), processCore() or serviceLoop(). */
    std::string uiActivePreset() const;

    /* WP-87a CLAP: native CLAP_NOTE_DIALECT_CLAP output (16 voices on
     * channels 1..16 without MCM/RPN CCs). Set by the CLAP entry bridge before
     * init(); never touched on the audio thread. */
    void setClapNativePolyExpr(bool enable) noexcept;
    bool clapNativePolyExpr() const noexcept;

    /* WP-87b CLAP input bridge: per-block native CLAP note/expression events.
     * Audio thread only; zero allocation. The bridge sets these immediately
     * before inner->process() and clears them immediately after. */
    void setClapBlockInEvents(const PL_MidiInEvent* evs, uint32_t count, uint32_t dropped) noexcept;
    void clearClapBlockInEvents() noexcept;

#ifdef PL_DPF_TEST_HOOKS
    /* Deterministic hooks for tests/dpf_adapter_test.cpp. In this build the
     * background service thread is NOT started; tests drive serviceOnce()
     * explicitly. */
    void testPrepare(double sr, uint32_t block);
    void testActivate() { activate(); }
    void testDeactivate() { deactivate(); }
    void testSampleRateChanged(double sr) { sampleRateChanged(sr); }
    void testBufferSizeChanged(uint32_t block) { bufferSizeChanged(block); }
    uint32_t testPrepareCount() const noexcept
    {
        return prepareCount_.load(std::memory_order_relaxed);
    }
    void testRun(const float* const* inputs, float* const* outputs, uint32_t frames,
                 const MidiEvent* midiEvents, uint32_t midiEventCount,
                 MidiEvent* midiOut, uint32_t maxMidiOut, uint32_t* midiOutCount);
    void testRunAt(const float* const* inputs, float* const* outputs, uint32_t frames,
                   const MidiEvent* midiEvents, uint32_t midiEventCount, MidiEvent* midiOut,
                   uint32_t maxMidiOut, uint32_t* midiOutCount, int64_t nowNs);
    void testRunClapIn(const float* const* inputs, float* const* outputs, uint32_t frames,
                       const PL_MidiInEvent* clapIn, uint32_t clapInCount, MidiEvent* midiOut,
                       uint32_t maxMidiOut, uint32_t* midiOutCount);
    void testResetOfflineDetector();
    void testBuildMidiOut(const PL_MidiEvent& e, MidiEvent& me);
    void testInitAudioPort(bool input, uint32_t index, AudioPort& port)
    {
        initAudioPort(input, index, port);
    }
    void testService();
    void testInitParameter(uint32_t index, Parameter& parameter) { initParameter(index, parameter); }
    void testInitState(uint32_t index, State& state) { initState(index, state); }
    void testSetParameter(uint32_t index, float value) { setParameterValue(index, value); }
    float testGetParameter(uint32_t index) const { return getParameterValue(index); }
    String testGetState(const char* key) const { return getState(key); }
    void testSetState(const char* key, const char* value) { setState(key, value); }
    int  testCoreLatency() const { return uiCoreLatency(); }
    uint32_t testHostLatency() const
    {
        return reportedLatency.load(std::memory_order_relaxed);
    }
    const char* testGetMaker() const { return getMaker(); }
    const char* testGetLicense() const { return getLicense(); }
    const char* testGetHomePage() const { return getHomePage(); }
#endif

protected:
    /* --- DPF information ------------------------------------------------ */
    const char* getLabel() const override { return "pitchlab"; }
    const char* getMaker() const override { return "Nicolas Göddel"; }
    const char* getHomePage() const override
    {
        return "https://goeddel.net/plugins/pitchlab";
    }
    const char* getLicense() const override { return "AGPL-3.0-or-later"; }
    const char* getDescription() const override
    {
        return "Real-time polyphonic pitch shifter with reference input, "
               "MIDI expressivity and formant control.";
    }
    uint32_t getVersion() const override
    {
        return d_version(PL_BUILD_VERSION_MAJOR,
                         PL_BUILD_VERSION_MINOR,
                         PL_BUILD_VERSION_PATCH);
    }

    /* --- DPF init ------------------------------------------------------- */
    void initAudioPort(bool input, uint32_t index, AudioPort& port) override;
    void initParameter(uint32_t index, Parameter& parameter) override;
    void initState(uint32_t index, State& state) override;

    /* --- DPF state ------------------------------------------------------ */
    String getState(const char* key) const override;
    void setState(const char* key, const char* value) override;

    /* --- DPF parameters ------------------------------------------------- */
    float getParameterValue(uint32_t index) const override;
    void setParameterValue(uint32_t index, float value) override;

    /* --- DPF audio lifecycle ------------------------------------------- */
    void activate() override;
    void deactivate() override;
    void sampleRateChanged(double newSampleRate) override;
    void bufferSizeChanged(uint32_t newBufferSize) override;

    /* --- DPF audio thread (allocation/lock free) ------------------------ */
    void run(const float** inputs, float** outputs, uint32_t frames,
             const MidiEvent* midiEvents, uint32_t midiEventCount) override;

private:
    typedef void (*MidiOutSink)(void* ctx, const MidiEvent& ev);

    static void sinkWriteMidi(void* ctx, const MidiEvent& ev);

    void prepareCore(double sr, uint32_t block);
    void releaseCore();
    void startServiceThread();
    void stopServiceThread();
    void serviceLoop();
    void serviceOnceLocked();
    void requestServiceWake() noexcept;

    /* Shared audio path used by run() and the deterministic test hook.
     * The sink abstraction keeps writeMidiEvent() out of the shared code
     * so tests can capture events without a host callback. */
    PL_RT_NONBLOCKING void processCore(const float* const* inputs, float* const* outputs,
                                       uint32_t frames, const MidiEvent* midiEvents,
                                       uint32_t midiEventCount, MidiOutSink sink, void* sinkCtx,
                                       bool offlineBounce = false);

    PL_Instance* instance = nullptr;

    /* Audit D2: preallocated staging buffer so the adapter can pass >64 MIDI
     * events in one slice to pl_instance_process() (core priority filter and
     * overflow accounting). WP-87b: 1024 slots; buffer stays off the stack. */
    std::array<PL_MidiInEvent, 1024> midiInStaging_;

    /* WP-87b: per-block native CLAP input events (audio thread only). */
    const PL_MidiInEvent* clapInEvents_ = nullptr;
    uint32_t clapInCount_ = 0;
    uint32_t clapInDropped_ = 0;

    std::atomic<float> paramCache[PL_PARAM_COUNT];
    std::atomic<uint32_t> paramGen{0};
    std::atomic<uint32_t> blockGen{0};
    /* reportedLatency = zuletzt per setLatency() an den Host gemeldet.
     * uiLatency_ = aktuelle Kern-Latenz fuer die UI-Anzeige (darf auch im
     * Service-/inaktiven Zustand nachgefuehrt werden). */
    std::atomic<uint32_t> reportedLatency{0};
    std::atomic<uint32_t> uiLatency_{0};
    std::atomic<int> phaseLockMode{1};
    std::atomic<bool> clapNativePolyExpr_{false};
    /* Audit E / P1.8a: zuletzt vom Host geladene State-Schema-Version.
     * Akzeptiert 1 und 2 sauber; getState meldet immer die aktuelle "2". */
    std::atomic<int> loadedSchemaVersion_{2};

    /* WP-94: host-readable active preset name, guarded independently from the
     * control/service mutexes. UI/message thread only. */
    mutable std::mutex activePresetMutex_;
    std::string activePreset_;

    /* WP-81g UI state (host-readable, UI-only payload; no DSP effect). */
    std::atomic<int> uiWidth_{1140};
    std::atomic<int> uiHeight_{800};
    std::atomic<int> uiStageTab_{1};       /* DpfVizStage::TabSpectrum */
    std::atomic<int> uiDeckTab_{0};        /* DeckEngine */
    std::atomic<int> uiDeckCollapsed_{0};
    std::atomic<int> uiPitchZoom_{0};      /* DpfVizStage::PitchZoomFit */

    /* Control-thread serialization: prepare/release vs. service(). run() is
     * intentionally NOT part of this mutex. */
    std::mutex controlMutex;
    std::thread serviceThread;
    std::mutex serviceMutex;
    std::condition_variable serviceCv;
    std::atomic<bool> serviceStop{false};
    std::atomic<bool> serviceWake{false};
    bool serviceRunning = false;

    std::atomic<double> sampleRate{48000.0};
    std::atomic<uint32_t> maxBlock{512u};
    std::atomic<bool> prepared{false};
    /* Audit E / P1.5: Hosts rufen sampleRateChanged(), bufferSizeChanged()
     * und activate() nacheinander auf. Vor dem Aktivieren wird nur der
     * Wunsch gespeichert; gebaut wird EINMAL beim ersten noetigen Schritt. */
    std::atomic<bool> active_{false};
    std::atomic<uint32_t> prepareCount_{0};
    double preparedSampleRate_ = 0.0;
    uint32_t preparedMaxBlock_ = 0u;
    /* Paket I.4b: smoothed DSP load (audio thread only). activate()/
     * sampleRateChanged() setzen nur dspLoadReset_, run() uebernimmt beim
     * naechsten Block. */
    float dspLoadSmoothed_ = 0.0f;
    std::atomic<bool> dspLoadReset_{true};
    /* WP-120: offline-bounce detector (audio thread only) and its reset
     * hand-off, mirroring the dspLoadReset_ pattern. */
    DpfOfflineDetector offlineDetector_;
    std::atomic<bool> offlineReset_{true};
    std::vector<float> silentBuffer;

    DpfTelemetryBridge bridge;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PitchLabDpfPlugin)
};

END_NAMESPACE_DISTRHO

namespace pldpf {
/* WP-87a CLAP: main-thread capture hooks used by DpfClapNoteExprBridge.cpp.
 * The bridge brackets inner clap_create_plugin() so createPlugin() can hand
 * the freshly constructed PitchLabDpfPlugin to the CLAP entry bridge. */
void clapBridgeBeginCreate() noexcept;
DISTRHO_NAMESPACE::PitchLabDpfPlugin* clapBridgeEndCreate() noexcept;
} // namespace pldpf

#endif /* PL_DPF_PLUGIN_HPP_INCLUDED */
