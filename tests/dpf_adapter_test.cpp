/*
 * PitchLab - DPF adapter tests (Package I, Step 1): DPF1..DPF4.
 *
 * Built only when PL_WITH_DPF=ON and PL_BUILD_TESTS=ON. The plugin class is
 * compiled with PL_DPF_TEST_HOOKS, which exposes deterministic prepare/run/
 * service hooks and disables the background service thread.
 */
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "PitchLabDpfPlugin.hpp"
#include "pl_params.h"
#include "pl_rt_guard.h"

// DPF globals normally set by a host before constructing a plugin instance.
START_NAMESPACE_DISTRHO
extern uint32_t d_nextBufferSize;
extern double d_nextSampleRate;
END_NAMESPACE_DISTRHO

namespace {

int g_failures = 0;

void check(bool ok, const char* what)
{
    if (ok)
    {
        std::printf("  PASS: %s\n", what);
    }
    else
    {
        std::printf("  FAIL: %s\n", what);
        ++g_failures;
    }
}

void setDefaultsForConstruction()
{
    DISTRHO_NAMESPACE::d_nextBufferSize = 256u;
    DISTRHO_NAMESPACE::d_nextSampleRate = 48000.0;
}

bool near(float a, float b)
{
    return std::fabs(a - b) < 1e-6f;
}

// ---------------------------------------------------------------------------
// DPF1 - parameter contract parity with pl_params.c
// ---------------------------------------------------------------------------
void testDpf1Parameters()
{
    std::printf("DPF1 - Parameter-Contract-Parity\n");

    PitchLabDpfPlugin plugin;

    check(pl_params_count() == PL_PARAM_COUNT && PL_PARAM_COUNT == 35,
          "PL_PARAM_COUNT == 35 == pl_params_count()");

    bool allOk = true;
    for (int i = 0; i < PL_PARAM_COUNT; ++i)
    {
        const PL_ParamDesc* const d = pl_params_at(i);
        if (d == nullptr)
        {
            allOk = false;
            break;
        }

        Parameter p;
        plugin.testInitParameter(static_cast<uint32_t>(i), p);

        if (std::strcmp(static_cast<const char*>(p.symbol), d->id) != 0) allOk = false;
        if (std::strcmp(static_cast<const char*>(p.name), d->label) != 0) allOk = false;
        if (!near(p.ranges.min, static_cast<float>(d->min))) allOk = false;
        if (!near(p.ranges.max, static_cast<float>(d->max))) allOk = false;
        if (!near(p.ranges.def, static_cast<float>(d->def))) allOk = false;
        if (p.midiCC != 0) allOk = false;

        const bool automatable = (p.hints & kParameterIsAutomatable) != 0;
        if (automatable != (d->automatable != 0)) allOk = false;

        const bool isInteger = (p.hints & kParameterIsInteger) != 0;
        if (d->type == PL_PARAM_BOOL)
        {
            if (!(p.hints & kParameterIsBoolean)) allOk = false;
            if (!isInteger) allOk = false;
        }
        else if (d->type == PL_PARAM_INT)
        {
            if (!isInteger) allOk = false;
        }
        else if (d->type == PL_PARAM_CHOICE)
        {
            if (!isInteger) allOk = false;
            if (static_cast<int>(p.enumValues.count) != d->nChoices) allOk = false;
            if (p.enumValues.count > 0)
            {
                for (int c = 0; c < d->nChoices; ++c)
                {
                    if (!near(p.enumValues.values[c].value, static_cast<float>(c))) allOk = false;
                    if (std::strcmp(static_cast<const char*>(p.enumValues.values[c].label),
                                    d->choices[c]) != 0)
                        allOk = false;
                }
            }
        }
        else
        {
            if (static_cast<int>(p.enumValues.count) != 0) allOk = false;
        }
    }
    check(allOk, "alle 35 Parameter: symbol/name/min/max/def/hints/enumValues");

    check(std::strcmp(static_cast<const char*>(plugin.testGetState("phaseLockMode")), "1") == 0,
          "State phaseLockMode default '1'");
    check(std::strcmp(static_cast<const char*>(plugin.testGetState("schemaVersion")), "1") == 0,
          "State schemaVersion '1'");
}

// ---------------------------------------------------------------------------
// Helpers for audio tests
// ---------------------------------------------------------------------------
constexpr int kBlock = 256;

void settle(PitchLabDpfPlugin& plugin, int iterations = 96)
{
    std::vector<float> inL(kBlock, 0.0f), inR(kBlock, 0.0f);
    std::vector<float> outL(kBlock, 0.0f), outR(kBlock, 0.0f);
    const float* ip[2] = { inL.data(), inR.data() };
    float* op[2] = { outL.data(), outR.data() };
    uint32_t nOut = 0;

    for (int i = 0; i < iterations; ++i)
    {
        plugin.testService();
        plugin.testRun(ip, op, kBlock, nullptr, 0, nullptr, 0, &nOut);
    }
}

// ---------------------------------------------------------------------------
// DPF2 - audio + MIDI in/out, RT-safe
// ---------------------------------------------------------------------------
void testDpf2AudioMidi()
{
    std::printf("DPF2 - Audio + MIDI End-to-End\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);

    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);  // MIDI_POLY
    plugin.testSetParameter(PL_PARAM_MIDI_OUT_ENABLED, 1.0f);
    plugin.testSetParameter(PL_PARAM_MAX_VOICES, 4.0f);
    plugin.testSetParameter(PL_PARAM_PITCH_SEMITONES, 0.0f);
    plugin.testSetParameter(PL_PARAM_DRY_WET, 100.0f);

    plugin.testService();
    plugin.testService();
    plugin.testService();

    std::vector<float> inL(kBlock), incRef(kBlock, 0.0f);
    std::vector<float> outL(kBlock), outR(kBlock);
    for (int i = 0; i < kBlock; ++i)
        inL[static_cast<size_t>(i)] = 0.35f * std::sin(2.0f * 3.14159265f * 220.0f *
                                                       static_cast<float>(i) / 48000.0f);

    const float* ip[2] = { inL.data(), incRef.data() };
    float* op[2] = { outL.data(), outR.data() };

    MidiEvent midiOut[256];
    MidiEvent collected[256];
    uint32_t totalMidiOut = 0;
    bool allFinite = true;
    float peakOut = 0.0f;

    pl_rt_guard_reset();
    pl_rt_guard_enter("dpf2 run");

    const int blocks = 220;
    for (int b = 0; b < blocks; ++b)
    {
        MidiEvent midiIn[3];
        uint32_t nMi = 0;
        if (b == 0)
        {
            midiIn[nMi].frame = 0;  midiIn[nMi].size = 3; midiIn[nMi].dataExt = nullptr;
            midiIn[nMi].data[0] = 0x90; midiIn[nMi].data[1] = 64; midiIn[nMi].data[2] = 100;  // E4
            ++nMi;

            midiIn[nMi].frame = 64; midiIn[nMi].size = 3; midiIn[nMi].dataExt = nullptr;
            midiIn[nMi].data[0] = 0xE0; midiIn[nMi].data[1] = 0x40; midiIn[nMi].data[2] = 0x40;
            ++nMi;  // pitch wheel up

            midiIn[nMi].frame = 128; midiIn[nMi].size = 3; midiIn[nMi].dataExt = nullptr;
            midiIn[nMi].data[0] = 0xB0; midiIn[nMi].data[1] = 1; midiIn[nMi].data[2] = 127;
            ++nMi;  // mod wheel
        }

        uint32_t nOut = 0;
        plugin.testRun(ip, op, kBlock, midiIn, nMi, midiOut, 256, &nOut);

        for (uint32_t k = 0; k < nOut && totalMidiOut < 256; ++k)
            collected[totalMidiOut++] = midiOut[k];

        for (int i = 0; i < kBlock; ++i)
        {
            if (!std::isfinite(outL[static_cast<size_t>(i)])) allFinite = false;
            peakOut = std::max(peakOut, std::fabs(outL[static_cast<size_t>(i)]));
        }
    }

    pl_rt_guard_exit();

    check(allFinite, "Ausgang endlich (kein NaN/Inf)");
    check(peakOut > 1e-6f, "Ausgang nicht stumm");
    check(totalMidiOut > 0, "mindestens ein MIDI-Out-Event");
    check(pl_rt_guard_violation_count() == 0,
          "0 RT-Guard-Verstoesse im Audio-Pfad");

    if (pl_rt_guard_mechanism_available() == 0)
        std::printf("  HINWEIS: RT-Guard ohne Trap gebaut (PL_RT_CHECK=OFF)\n");
}

// ---------------------------------------------------------------------------
// DPF3 - structural swap + exact latency reporting
// ---------------------------------------------------------------------------
void testDpf3Latency()
{
    std::printf("DPF3 - Motor-/Beatbox-Swap + exakte Latenz\n");

    PitchLabDpfPlugin plugin;
    plugin.testPrepare(48000.0, kBlock);
    plugin.testSetParameter(PL_PARAM_PITCH_SOURCE, 3.0f);
    settle(plugin);

    const uint32_t latVocoder = plugin.uiReportedLatency();
    check(latVocoder == static_cast<uint32_t>(plugin.testCoreLatency()),
          "gemeldete Latenz == pl_instance_latency (Vocoder)");

    /* WSOLA */
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 3.0f);
    settle(plugin);
    const uint32_t latWsola = plugin.uiReportedLatency();
    check(latWsola == static_cast<uint32_t>(plugin.testCoreLatency()),
          "gemeldete Latenz == pl_instance_latency (WSOLA)");
    check(latWsola > 0, "WSOLA-Latenz > 0");

    /* PSOLA */
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 1.0f);
    settle(plugin);
    const uint32_t latPsola = plugin.uiReportedLatency();
    check(latPsola == static_cast<uint32_t>(plugin.testCoreLatency()),
          "gemeldete Latenz == pl_instance_latency (PSOLA)");
    check(latPsola > 0, "PSOLA-Latenz > 0");

    /* Multi-Res FFT */
    plugin.testSetParameter(PL_PARAM_ENGINE_MOTOR, 4.0f);
    settle(plugin);
    const uint32_t latMulti = plugin.uiReportedLatency();
    check(latMulti == static_cast<uint32_t>(plugin.testCoreLatency()),
          "gemeldete Latenz == pl_instance_latency (Multi-Res)");
    check(latMulti > 0, "Multi-Res-Latenz > 0");

    /* Beatbox separation on top of Multi-Res adds its own latency. */
    plugin.testSetParameter(PL_PARAM_BEATBOX_BYPASS, 1.0f);
    settle(plugin);
    const uint32_t latBeatbox = plugin.uiReportedLatency();
    check(latBeatbox == static_cast<uint32_t>(plugin.testCoreLatency()),
          "gemeldete Latenz == pl_instance_latency (Multi-Res + Beatbox)");
    check(latBeatbox >= latMulti, "Beatbox-Latenz >= Multi-Res-Latenz");

    std::printf("  INFO: Latenzen @48k: Vocoder=%u WSOLA=%u PSOLA=%u MultiRes=%u +Beatbox=%u\n",
                latVocoder, latWsola, latPsola, latMulti, latBeatbox);

    /* Documented/measured reference values for the default 4096 FFT @ 48 kHz:
     * Vocoder = 128 + 4096, WSOLA = 128 + 1272, Multi-Res = 4224,
     * Beatbox adds 1024. The authoritative contract is equality with
     * pl_instance_latency(); these constants pin the current core values. */
    check(latVocoder == 4224u, "Vocoder-Latenz == 4224 @48k");
    check(latWsola == 1400u, "WSOLA-Latenz == 1400 @48k");
    check(latMulti == 4224u, "Multi-Res-Latenz == 4224 @48k");
    check(latBeatbox == 5248u, "Multi-Res+Beatbox-Latenz == 5248 @48k");
}

// ---------------------------------------------------------------------------
// DPF4 - state save/restore + lifecycle (ASan-clean)
// ---------------------------------------------------------------------------
void testDpf4StateLifecycle()
{
    std::printf("DPF4 - State + Lifecycle\n");

    {
        PitchLabDpfPlugin plugin;

        State s0;
        plugin.testInitState(0, s0);
        check(std::strcmp(static_cast<const char*>(s0.key), "phaseLockMode") == 0,
              "initState(0) key == phaseLockMode");
        check(std::strcmp(static_cast<const char*>(s0.defaultValue), "1") == 0,
              "initState(0) default == 1");

        State s1;
        plugin.testInitState(1, s1);
        check(std::strcmp(static_cast<const char*>(s1.key), "schemaVersion") == 0,
              "initState(1) key == schemaVersion");

        plugin.uiSetPhaseLock(2);
        check(std::strcmp(static_cast<const char*>(plugin.testGetState("phaseLockMode")), "2") == 0,
              "getState nach uiSetPhaseLock(2) == '2'");

        plugin.testSetState("phaseLockMode", "0");
        check(std::strcmp(static_cast<const char*>(plugin.testGetState("phaseLockMode")), "0") == 0,
              "setState '0' wird gespeichert");

        plugin.testSetState("phaseLockMode", "99");
        check(std::strcmp(static_cast<const char*>(plugin.testGetState("phaseLockMode")), "2") == 0,
              "setState klemmt auf 0..2");

        /* Repeated prepare/release must be leak- and crash-free. */
        plugin.testPrepare(44100.0, 128);
        plugin.testPrepare(48000.0, 512);
        plugin.testPrepare(96000.0, 1024);
        plugin.testPrepare(48000.0, kBlock);
        settle(plugin, 2);
    }

    check(true, "Plugin-Erzeugung/Abbau ohne Absturz (ASan im CI-Lauf)");
}

} // namespace

int main()
{
    std::printf("PitchLab DPF-Adapter-Tests (DPF1..DPF4)\n\n");

    setDefaultsForConstruction();

    testDpf1Parameters();
    testDpf2AudioMidi();
    testDpf3Latency();
    testDpf4StateLifecycle();

    std::printf("\n%s (%d Fehler)\n", (g_failures == 0) ? "ALLE TESTS BESTANDEN" : "FEHLER",
                g_failures);
    return (g_failures == 0) ? 0 : 1;
}
