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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include "DistrhoPlugin.hpp"

#include "DpfTelemetryBridge.hpp"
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
    uint32_t uiReportedLatency() const noexcept { return reportedLatency.load(std::memory_order_relaxed); }
    int uiCoreLatency() const noexcept { return (instance != nullptr) ? pl_instance_latency(instance) : 0; }
    double uiSampleRate() const noexcept { return sampleRate; }

#ifdef PL_DPF_TEST_HOOKS
    /* Deterministic hooks for tests/dpf_adapter_test.cpp. In this build the
     * background service thread is NOT started; tests drive serviceOnce()
     * explicitly. */
    void testPrepare(double sr, uint32_t block);
    void testRun(const float* const* inputs, float* const* outputs, uint32_t frames,
                 const MidiEvent* midiEvents, uint32_t midiEventCount,
                 MidiEvent* midiOut, uint32_t maxMidiOut, uint32_t* midiOutCount);
    void testService();
    void testInitParameter(uint32_t index, Parameter& parameter) { initParameter(index, parameter); }
    void testInitState(uint32_t index, State& state) { initState(index, state); }
    void testSetParameter(uint32_t index, float value) { setParameterValue(index, value); }
    float testGetParameter(uint32_t index) const { return getParameterValue(index); }
    String testGetState(const char* key) const { return getState(key); }
    void testSetState(const char* key, const char* value) { setState(key, value); }
    int  testCoreLatency() const { return uiCoreLatency(); }
#endif

protected:
    /* --- DPF information ------------------------------------------------ */
    const char* getLabel() const override { return "pitchlab"; }
    const char* getMaker() const override { return "Zoo"; }
    const char* getLicense() const override { return "proprietary"; }
    const char* getDescription() const override
    {
        return "Real-time polyphonic pitch shifter with reference input, "
               "MIDI expressivity and formant control.";
    }
    uint32_t getVersion() const override { return d_version(0, 12, 0); }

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
    void processCore(const float* const* inputs, float* const* outputs, uint32_t frames,
                     const MidiEvent* midiEvents, uint32_t midiEventCount,
                     MidiOutSink sink, void* sinkCtx);

    PL_Instance* instance = nullptr;

    std::atomic<float> paramCache[PL_PARAM_COUNT];
    std::atomic<uint32_t> paramGen{0};
    std::atomic<uint32_t> blockGen{0};
    std::atomic<uint32_t> reportedLatency{0};
    std::atomic<int> phaseLockMode{1};

    /* Control-thread serialization: prepare/release vs. service(). run() is
     * intentionally NOT part of this mutex. */
    std::mutex controlMutex;
    std::thread serviceThread;
    std::mutex serviceMutex;
    std::condition_variable serviceCv;
    std::atomic<bool> serviceStop{false};
    std::atomic<bool> serviceWake{false};
    bool serviceRunning = false;

    double sampleRate = 48000.0;
    uint32_t maxBlock = 512;
    bool prepared = false;
    /* Paket I.4b: smoothed DSP load (audio thread only). */
    float dspLoadSmoothed_ = 0.0f;
    std::vector<float> silentBuffer;

    DpfTelemetryBridge bridge;

    DISTRHO_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(PitchLabDpfPlugin)
};

END_NAMESPACE_DISTRHO

#endif /* PL_DPF_PLUGIN_HPP_INCLUDED */
